"""Decode CTK-TIME LED packets from video using a camera calibration profile."""

import argparse
import csv
import json
import subprocess
from collections import Counter
from datetime import timedelta
from pathlib import Path

import cv2
import numpy as np

from reconstruct_utc import EPOCH


VALID_TICKS_MS = (20, 50, 100, 200)


def crc8(payload: bytes) -> int:
    crc = 0
    for byte in payload:
        crc ^= byte
        for _ in range(8):
            crc = ((crc << 1) ^ (0x07 if crc & 0x80 else 0)) & 0xFF
    return crc


def extract_channel(centers: np.ndarray, channel: str = "g") -> np.ndarray:
    """Extract an 8x8 intensity grid from (8, 8, H, W, 3) BGR center samples."""
    if channel == "g":
        return centers[..., 1].mean(axis=(2, 3))
    if channel == "r":
        return centers[..., 2].mean(axis=(2, 3))
    if channel == "b":
        return centers[..., 0].mean(axis=(2, 3))
    if channel == "luma":
        b = centers[..., 0]
        g = centers[..., 1]
        r = centers[..., 2]
        return (0.114 * b + 0.587 * g + 0.299 * r).mean(axis=(2, 3))
    raise ValueError(f"Unsupported channel: {channel}")


def infer_tick_ms(raw_ms_values: list[int]) -> int:
    """Infer tick spacing (20, 50, 100, or 200 ms) from decoded raw_utc_ms values."""
    if not raw_ms_values:
        return 100
    n = len(raw_ms_values)
    # Check exact slot-boundary modulo alignment first (immune to frame-skipping when fps < clapper_hz)
    if n >= 4:
        if (
            sum(1 for ms in raw_ms_values if (ms % 20) == 0) / n >= 0.90
            and sum(1 for ms in raw_ms_values if (ms % 100) in (20, 40, 60, 80)) / n >= 0.20
        ):
            return 20
        if (
            sum(1 for ms in raw_ms_values if (ms % 50) == 0) / n >= 0.90
            and sum(1 for ms in raw_ms_values if (ms % 100) == 50) / n >= 0.20
        ):
            return 50
        if (
            sum(1 for ms in raw_ms_values if (ms % 100) == 0) / n >= 0.90
            and sum(1 for ms in raw_ms_values if (ms % 200) == 100) / n >= 0.20
        ):
            return 100
        if sum(1 for ms in raw_ms_values if (ms % 200) == 0) / n >= 0.90:
            return 200
    diffs = []
    prev = None
    for ms in raw_ms_values:
        if prev is not None and 0 < (ms - prev) <= 400:
            diffs.append(ms - prev)
        prev = ms
    if not diffs:
        if sum(1 for ms in raw_ms_values if (ms % 100) in (20, 40, 60, 80)) > n // 4:
            return 20
        if sum(1 for ms in raw_ms_values if (ms % 100) == 50) > n // 4:
            return 50
        return 100
    counts = Counter(min(VALID_TICKS_MS, key=lambda t: abs(d - t)) for d in diffs)
    return counts.most_common(1)[0][0]


def packet(frame: np.ndarray, corners: np.ndarray, channel: str = "g", tick_ms: int | None = 100):
    """Perspective-normalize the 4 corner LEDs and decode the 64-bit CTK-TIME packet."""
    target = np.float32([[8, 8], [120, 8], [120, 120], [8, 120]])
    transform = cv2.getPerspectiveTransform(corners, target)
    panel = cv2.warpPerspective(frame, transform, (128, 128))
    cells = panel.reshape(8, 16, 8, 16, 3).transpose(0, 2, 1, 3, 4)
    centers = cells[:, :, 4:12, 4:12, :].astype(np.float32)
    levels = extract_channel(centers, channel)
    ordered = np.sort(levels.ravel())
    breaks = np.diff(ordered)
    split = 8 + int(np.argmax(breaks[8:-8]))
    threshold = (ordered[split] + ordered[split + 1]) / 2
    data = np.packbits(levels.ravel() > threshold).tobytes()
    word = int.from_bytes(data, "big")
    raw_ms = word >> 20
    if crc8(data[:7]) != data[7]:
        return "crc_fail", "", "", ""
    if raw_ms < 1704067200000:
        return "invalid_timestamp", "", "", ""
    snap_ms = tick_ms if tick_ms is not None else 1
    slot = EPOCH + timedelta(milliseconds=raw_ms - (raw_ms % snap_ms))
    return "ok", slot.isoformat(timespec="milliseconds"), raw_ms, (word >> 8) & 0xFFF


def read_pts(video: Path) -> list[float]:
    result = subprocess.check_output([
        "ffprobe", "-v", "error", "-select_streams", "v:0",
        "-show_entries", "frame=best_effort_timestamp_time", "-of", "json", str(video),
    ])
    return [float(frame["best_effort_timestamp_time"]) for frame in json.loads(result)["frames"]]


def track(reference: np.ndarray, corners: np.ndarray, roi: list[int]):
    x0, y0, x1, y1 = roi
    height, width = reference.shape
    if not (0 <= x0 < x1 <= width and 0 <= y0 < y1 <= height):
        raise ValueError("Tracking ROI must lie inside the reference image")
    mask = np.zeros_like(reference)
    mask[y0:y1, x0:x1] = 255
    center = corners.mean(axis=0)
    cv2.fillConvexPoly(mask, np.rint(center + 1.25 * (corners - center)).astype(np.int32), 0)
    points = cv2.goodFeaturesToTrack(reference, 180, 0.01, 6, mask=mask)
    if points is None or len(points) < 8:
        raise ValueError("The reference ROI needs at least eight tracking features")

    def locate(frame):
        gray = cv2.cvtColor(frame, cv2.COLOR_BGR2GRAY)
        params = {"winSize": (25, 25), "maxLevel": 3}
        moved, status, _ = cv2.calcOpticalFlowPyrLK(reference, gray, points, None, **params)
        returned, back_status, _ = cv2.calcOpticalFlowPyrLK(gray, reference, moved, None, **params)
        good = (status.ravel() > 0) & (back_status.ravel() > 0)
        good &= np.linalg.norm((returned - points)[:, 0], axis=1) < 1.5
        if good.sum() < 8:
            return None
        matrix, inliers = cv2.estimateAffinePartial2D(points[good], moved[good], ransacReprojThreshold=2)
        if matrix is None or inliers.sum() < 8:
            return None
        return cv2.transform(corners[None, ...], matrix)[0]

    return locate


def decode(video: Path, profile: dict, channel: str = "g", tick_ms: int | None = None):
    pts = read_pts(video)
    start, seed = profile["first_frame"], profile["reference_frame"]
    if not 0 <= start <= seed < len(pts):
        raise ValueError("The profile's first and reference frames must lie within the video")
    corners = np.float32(profile["corners"])
    if corners.shape != (4, 2) or not np.isfinite(corners).all():
        raise ValueError("Provide four LED centers in TL, TR, BR, BL order")
    cap = cv2.VideoCapture(str(video))
    try:
        cap.set(cv2.CAP_PROP_POS_FRAMES, seed)
        ok, reference = cap.read()
        if not ok:
            raise ValueError("Could not read the reference frame")
        locate = track(cv2.cvtColor(reference, cv2.COLOR_BGR2GRAY), corners, profile["tracking_roi"])
        cap.set(cv2.CAP_PROP_POS_FRAMES, 0)
        raw_rows = []
        raw_ms_ok = []
        for index, timestamp in enumerate(pts):
            ok, frame = cap.read()
            if not ok:
                raise ValueError(f"Video stopped at frame {index}, expected {len(pts)} frames")
            result = ("out_of_frame", "", "", "")
            if index >= start:
                location = locate(frame)
                if location is None:
                    result = ("tracking_fail", "", "", "")
                elif (location >= 0).all() and (location < [frame.shape[1], frame.shape[0]]).all():
                    result = packet(frame, location, channel=channel, tick_ms=tick_ms)
                    if result[0] == "ok":
                        raw_ms_ok.append(result[2])
            raw_rows.append([index, timestamp, *result])
        if cap.read()[0]:
            raise ValueError("Video contains more images than the PTS list")

        resolved_tick = tick_ms if tick_ms is not None else infer_tick_ms(raw_ms_ok)
        # Filter 1-in-256 CRC-8 false positives on V1.1 exact slot-boundary recordings (D2).
        exact_aligned = sum(1 for ms in raw_ms_ok if (ms % resolved_tick) == 0)
        enforce_exact_slot = len(raw_ms_ok) >= 10 and (exact_aligned / len(raw_ms_ok)) >= 0.90

        rows = []
        for row in raw_rows:
            if row[2] == "ok":
                raw_ms = row[4]
                if enforce_exact_slot and (raw_ms % resolved_tick) != 0:
                    row[2:] = ["invalid_slot_boundary", "", "", ""]
                elif tick_ms is None:
                    slot = EPOCH + timedelta(milliseconds=raw_ms - (raw_ms % resolved_tick))
                    row[3] = slot.isoformat(timespec="milliseconds")
            rows.append(tuple(row))
        return rows
    finally:
        cap.release()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("video", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--profile", type=Path, required=True)
    parser.add_argument(
        "--channel",
        choices=("g", "r", "b", "luma"),
        default="g",
        help="Color channel or luma used to threshold LED cells (default: g)",
    )
    parser.add_argument(
        "--tick-ms",
        type=int,
        choices=VALID_TICKS_MS,
        default=None,
        help="Timecode slot period in ms (20, 50, 100, or 200). Auto-inferred if omitted.",
    )
    args = parser.parse_args()
    try:
        if args.output.resolve() in {args.video.resolve(), args.profile.resolve()}:
            raise ValueError("Output must be different from the input video and profile")
        profile = json.loads(args.profile.read_text(encoding="utf-8"))
        rows = decode(args.video, profile, channel=args.channel, tick_ms=args.tick_ms)
        with args.output.open("w", encoding="utf-8", newline="") as stream:
            writer = csv.writer(stream)
            writer.writerow(("frame", "pts_s", "decode_status", "led_utc", "raw_utc_ms", "counter"))
            writer.writerows(rows)
    except (OSError, ValueError, KeyError, subprocess.CalledProcessError, cv2.error) as error:
        parser.exit(1, f"{error}\n")
    print(f"{len(rows)} frames, {dict(Counter(row[2] for row in rows))}")


if __name__ == "__main__":
    main()
