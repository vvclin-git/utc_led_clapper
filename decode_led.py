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


def crc8(payload):
    crc = 0
    for byte in payload:
        crc ^= byte
        for _ in range(8):
            crc = ((crc << 1) ^ (0x07 if crc & 0x80 else 0)) & 0xff
    return crc


def packet(frame, corners):
    # Perspective-normalize the centers of the four corner LEDs.
    target = np.float32([[8, 8], [120, 8], [120, 120], [8, 120]])
    transform = cv2.getPerspectiveTransform(corners, target)
    panel = cv2.warpPerspective(frame, transform, (128, 128))
    cells = panel.reshape(8, 16, 8, 16, 3).transpose(0, 2, 1, 3, 4)
    centers = cells[:, :, 4:12, 4:12, :].astype(np.float32)
    # Bright LED cores can clip in all channels. Use green intensity instead
    # of requiring green to exceed red and blue at the center.
    levels = centers[..., 1].mean(axis=(2, 3))
    ordered = np.sort(levels.ravel())
    # The timestamp prefix contains both lit and unlit cells.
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
    slot = EPOCH + timedelta(milliseconds=raw_ms - raw_ms % 100)
    return "ok", slot.isoformat(timespec="milliseconds"), raw_ms, (word >> 8) & 0xfff


def read_pts(video):
    result = subprocess.check_output([
        "ffprobe", "-v", "error", "-select_streams", "v:0",
        "-show_entries", "frame=best_effort_timestamp_time", "-of", "json", str(video),
    ])
    return [frame["best_effort_timestamp_time"] for frame in json.loads(result)["frames"]]


def track(reference, corners, roi):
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


def decode(video, profile):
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
        rows = []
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
                    result = packet(frame, location)
            rows.append((index, timestamp, *result))
        if cap.read()[0]:
            raise ValueError("Video contains more images than the PTS list")
        return rows
    finally:
        cap.release()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("video", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--profile", type=Path, required=True)
    args = parser.parse_args()
    try:
        if args.output.resolve() in {args.video.resolve(), args.profile.resolve()}:
            raise ValueError("Output must be different from the input video and profile")
        profile = json.loads(args.profile.read_text(encoding="utf-8"))
        rows = decode(args.video, profile)
        with args.output.open("w", encoding="utf-8", newline="") as stream:
            writer = csv.writer(stream)
            writer.writerow(("frame", "pts_s", "decode_status", "led_utc", "raw_utc_ms", "counter"))
            writer.writerows(rows)
    except (OSError, ValueError, KeyError, subprocess.CalledProcessError, cv2.error) as error:
        parser.exit(1, f"{error}\n")
    print(f"{len(rows)} frames, {dict(Counter(row[2] for row in rows))}")


if __name__ == "__main__":
    main()
