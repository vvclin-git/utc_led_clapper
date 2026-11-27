"""Reconstruct frame UTC from decoded CTK-TIME transitions and video PTS."""

import argparse
import csv
from dataclasses import dataclass
from datetime import datetime, timedelta, timezone
from math import isfinite
from pathlib import Path


TICK = timedelta(milliseconds=100)
EPOCH = datetime(1970, 1, 1, tzinfo=timezone.utc)


@dataclass(frozen=True)
class Frame:
    index: int
    pts: float
    status: str
    led_utc: datetime | None


def read_frames(path):
    frames = []
    with path.open(encoding="utf-8-sig", newline="") as source:
        reader = csv.DictReader(source)
        columns = {"frame", "pts_s", "decode_status", "led_utc"}
        if not columns.issubset(reader.fieldnames or []):
            raise ValueError("Required input columns: frame, pts_s, decode_status, led_utc")
        for row in reader:
            try:
                index = int(row["frame"])
                pts = float(row["pts_s"])
                status = row["decode_status"].strip()
                if index < 0 or not isfinite(pts) or not status:
                    raise ValueError("Invalid frame index, PTS or decode status")
                if frames and (index <= frames[-1].index or pts <= frames[-1].pts):
                    raise ValueError("Frame indices and PTS must strictly increase")
                stamp = None
                if status == "ok":
                    stamp = datetime.fromisoformat(row["led_utc"].strip())
                    if stamp.utcoffset() != timedelta(0) or stamp.microsecond % 100_000:
                        raise ValueError("Expected a UTC timestamp on a 100 ms boundary")
                frames.append(Frame(index, pts, status, stamp))
            except (TypeError, ValueError, AttributeError) as error:
                raise ValueError(f"CSV line {reader.line_num}: {error}") from error
    return frames


def transitions(frames):
    previous = None
    anchors = []
    for frame in frames:
        if frame.led_utc is None:
            continue
        if previous is not None:
            step = frame.led_utc - previous.led_utc
            if step < timedelta(0):
                raise ValueError(f"UTC moved backward at frame {frame.index}; split the recording")
            if step == TICK:
                anchors.append((previous, frame))
        previous = frame
    if not anchors:
        raise ValueError("No transitions between consecutive 100 ms timecodes")
    return anchors


def fit(anchors, model):
    epoch = anchors[0][1].led_utc
    pts_origin = anchors[0][0].pts
    old_pts = [old.pts - pts_origin for old, _ in anchors]
    new_pts = [new.pts - pts_origin for _, new in anchors]
    utc = [(new.led_utc - epoch).total_seconds() for _, new in anchors]

    def offset_bounds(rate):
        return (max(t - rate * p for t, p in zip(utc, new_pts)),
                min(t - rate * p for t, p in zip(utc, old_pts)))

    if model == "fixed":
        rate = 1.0
        lower, upper = offset_bounds(rate)
        if lower > upper:
            raise ValueError("Fixed-rate constraints are infeasible; check anchors or try --model free")

        def bounds(pts):
            return lower + pts, upper + pts
    else:
        from scipy.optimize import linprog

        matrix = [(1, p) for p in old_pts] + [(-1, -p) for p in new_pts]
        limits = utc + [-t for t in utc]

        def solve(objective):
            result = linprog(objective, A_ub=matrix, b_ub=limits,
                             bounds=[(None, None), (0, None)], method="highs")
            if not result.success:
                raise ValueError(f"Free-rate constraints: {result.message}")
            return result.fun

        rate = (solve((0, 1)) - solve((0, -1))) / 2
        if rate <= 0:
            raise ValueError("Free-rate model requires a positive clock rate")
        lower, upper = offset_bounds(rate)

        def bounds(pts):
            return solve((1, pts)), -solve((-1, -pts))

    offset = (lower + upper) / 2
    return epoch, pts_origin, offset, rate, bounds


def reconstruct(frames, anchors, model):
    epoch, pts_origin, offset, rate, bounds = fit(anchors, model)
    first_pts = anchors[0][0].pts
    last_pts = anchors[-1][1].pts

    def stamp(seconds):
        return (epoch + timedelta(seconds=seconds)).isoformat(timespec="microseconds")

    rows = []
    for frame in frames:
        pts = frame.pts - pts_origin
        lower, upper = bounds(pts)
        rows.append({
            "frame": frame.index,
            "pts_s": frame.pts,
            "decode_status": frame.status,
            "led_utc": frame.led_utc.isoformat() if frame.led_utc else "",
            "utc_estimate": stamp(offset + rate * pts),
            "utc_lower": stamp(lower),
            "utc_upper": stamp(upper),
            "extrapolated": int(not first_pts <= frame.pts <= last_pts),
        })
    anchor_rows = [{
        "old_frame": old.index,
        "new_frame": new.index,
        "old_pts_s": old.pts,
        "new_pts_s": new.pts,
        "transition_utc": new.led_utc.isoformat(),
        "bracket_ms": (new.pts - old.pts) * 1000,
    } for old, new in anchors]
    return rows, anchor_rows, rate


def write_csv(path, rows):
    with path.open("w", encoding="utf-8", newline="") as target:
        writer = csv.DictWriter(target, fieldnames=list(rows[0]))
        writer.writeheader()
        writer.writerows(rows)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("input", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--anchors", type=Path, help="Optional transition CSV output")
    parser.add_argument("--model", choices=("fixed", "free"), default="fixed")
    args = parser.parse_args()
    try:
        paths = [p.resolve() for p in (args.input, args.output, args.anchors) if p is not None]
        if len(paths) != len(set(paths)):
            raise ValueError("Input and output paths must be distinct")
        frames = read_frames(args.input)
        anchors = transitions(frames)
        rows, anchor_rows, rate = reconstruct(frames, anchors, args.model)
        write_csv(args.output, rows)
        if args.anchors:
            write_csv(args.anchors, anchor_rows)
    except ImportError:
        parser.exit(1, "The free-rate model requires SciPy. Install with python -m pip install scipy\n")
    except (OSError, ValueError, OverflowError, csv.Error) as error:
        parser.exit(1, f"{error}\n")
    print(f"{len(rows)} frames, {len(anchors)} transitions, "
          f"{sum(row['extrapolated'] for row in rows)} extrapolated, "
          f"rate={rate:.9f} ({(rate - 1) * 1e6:+.1f} ppm)")


if __name__ == "__main__":
    main()
