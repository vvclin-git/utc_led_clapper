"""Reconstruct frame UTC from decoded CTK-TIME transitions and video PTS."""

import argparse
import csv
from dataclasses import dataclass
from datetime import datetime, timedelta, timezone
from math import isfinite
from pathlib import Path


VALID_TICKS_MS = (20, 50, 100, 200)
EPOCH = datetime(1970, 1, 1, tzinfo=timezone.utc)


@dataclass(frozen=True)
class Frame:
    index: int
    pts: float
    status: str
    led_utc: datetime | None


@dataclass(frozen=True)
class DeviceEvents:
    clock_steps: list[tuple[datetime, datetime]]  # (before_utc, after_utc)
    slew_windows: list[tuple[datetime, datetime]]  # (start_utc, end_utc)


def parse_utc_from_event_row(row: dict[str, str]) -> datetime | None:
    utc_ms_str = (row.get("utc_ms") or "").strip()
    if utc_ms_str:
        return EPOCH + timedelta(milliseconds=int(utc_ms_str))
    iso_str = (row.get("utc_iso") or "").strip()
    if iso_str:
        dt = datetime.fromisoformat(iso_str.replace("Z", "+00:00"))
        if dt.tzinfo is None:
            dt = dt.replace(tzinfo=timezone.utc)
        return dt
    return None


def read_events(path: Path) -> DeviceEvents:
    clock_steps: list[tuple[datetime, datetime]] = []
    slew_windows: list[tuple[datetime, datetime]] = []
    active_slew_start: datetime | None = None
    active_slew_dur_us: int = 0

    with path.open(encoding="utf-8-sig", newline="") as source:
        reader = csv.DictReader(source)
        for row in reader:
            ev_type = (row.get("event_type") or "").strip()
            detail = (row.get("detail") or "").strip()
            if ev_type == "CLOCK_STEP":
                if detail == "init":
                    continue
                p1 = (row.get("param1") or "").strip()
                p2 = (row.get("param2") or "").strip()
                if p1 and p2 and int(p1) > 0 and int(p2) > 0:
                    before_dt = EPOCH + timedelta(microseconds=int(p1))
                    after_dt = EPOCH + timedelta(microseconds=int(p2))
                    clock_steps.append((before_dt, after_dt))
                else:
                    dt = parse_utc_from_event_row(row)
                    if dt is not None:
                        clock_steps.append((dt, dt))
            elif ev_type == "SLEW_START":
                dt = parse_utc_from_event_row(row)
                if dt is not None:
                    active_slew_start = dt
                    p2 = (row.get("param2") or "").strip()
                    active_slew_dur_us = int(p2) if p2 else 0
            elif ev_type == "SLEW_END":
                dt = parse_utc_from_event_row(row)
                if active_slew_start is not None and dt is not None:
                    slew_windows.append((active_slew_start, dt))
                    active_slew_start = None
                    active_slew_dur_us = 0

    if active_slew_start is not None:
        end_dt = active_slew_start + timedelta(microseconds=max(0, active_slew_dur_us))
        slew_windows.append((active_slew_start, end_dt))

    return DeviceEvents(clock_steps=clock_steps, slew_windows=slew_windows)


def infer_tick_ms(stamps: list[datetime]) -> int:
    if not stamps:
        return 100
    ms_values = [round(s.microsecond / 1000) for s in stamps]
    n = len(ms_values)
    # Check exact slot-boundary modulo alignment first (immune to frame-skipping when fps < clapper_hz)
    if n >= 4:
        if (
            sum(1 for ms in ms_values if (ms % 20) == 0) / n >= 0.90
            and sum(1 for ms in ms_values if (ms % 100) in (20, 40, 60, 80)) / n >= 0.20
        ):
            return 20
        if (
            sum(1 for ms in ms_values if (ms % 50) == 0) / n >= 0.90
            and sum(1 for ms in ms_values if (ms % 100) == 50) / n >= 0.20
        ):
            return 50
        if (
            sum(1 for ms in ms_values if (ms % 100) == 0) / n >= 0.90
            and sum(1 for ms in ms_values if (ms % 200) == 100) / n >= 0.20
        ):
            return 100
        if sum(1 for ms in ms_values if (ms % 200) == 0) / n >= 0.90:
            return 200
    diffs_ms: list[int] = []
    prev = None
    for s in stamps:
        if prev is not None:
            d = round((s - prev).total_seconds() * 1000)
            if 0 < d <= 400:
                diffs_ms.append(d)
        prev = s
    if not diffs_ms:
        if sum(1 for ms in ms_values if (ms % 100) in (20, 40, 60, 80)) > n // 4:
            return 20
        half_step = sum(1 for ms in ms_values if (ms % 100) == 50)
        return 50 if half_step > n // 4 else 100
    from collections import Counter
    counts = Counter(min(VALID_TICKS_MS, key=lambda t: abs(d - t)) for d in diffs_ms)
    return counts.most_common(1)[0][0]


def read_frames(path: Path, tick_ms: int | None = None) -> tuple[list[Frame], int]:
    raw_entries = []
    stamps: list[datetime] = []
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
                if raw_entries and (index <= raw_entries[-1][0] or pts <= raw_entries[-1][1]):
                    raise ValueError("Frame indices and PTS must strictly increase")
                stamp = None
                if status == "ok":
                    stamp = datetime.fromisoformat(row["led_utc"].strip())
                    if stamp.utcoffset() != timedelta(0):
                        raise ValueError("Expected a UTC timestamp with zero offset")
                    stamps.append(stamp)
                raw_entries.append((index, pts, status, stamp))
            except (TypeError, ValueError, AttributeError) as error:
                raise ValueError(f"CSV line {reader.line_num}: {error}") from error

    resolved_tick_ms = tick_ms if tick_ms is not None else infer_tick_ms(stamps)
    tick_us = resolved_tick_ms * 1000
    frames: list[Frame] = []
    for index, pts, status, stamp in raw_entries:
        if stamp is not None and (stamp.microsecond % tick_us) != 0:
            raise ValueError(f"Expected a UTC timestamp on a {resolved_tick_ms} ms boundary at frame {index}")
        frames.append(Frame(index, pts, status, stamp))
    return frames, resolved_tick_ms


def _event_step_between(
    prev: Frame,
    curr: Frame,
    events: DeviceEvents | None,
) -> bool:
    if events is None or prev.led_utc is None or curr.led_utc is None:
        return False
    for before_dt, after_dt in events.clock_steps:
        if prev.led_utc <= before_dt <= curr.led_utc or prev.led_utc <= after_dt <= curr.led_utc:
            return True
    return False


def split_segments(
    frames: list[Frame],
    tick_ms: int,
    events: DeviceEvents | None = None,
) -> list[tuple[list[Frame], list[tuple[Frame, Frame]]]]:
    """Split decoded frames into contiguous clock segments and extract transition anchors."""
    tick = timedelta(milliseconds=tick_ms)
    tick_s = tick_ms / 1000.0

    ok_frames = [f for f in frames if f.led_utc is not None]
    if not ok_frames:
        raise ValueError(f"No transitions between consecutive {tick_ms} ms timecodes")

    # Group ok_frames into segments
    groups: list[list[Frame]] = [[ok_frames[0]]]
    for curr in ok_frames[1:]:
        prev = groups[-1][-1]
        assert prev.led_utc is not None and curr.led_utc is not None
        step = curr.led_utc - prev.led_utc
        d_pts = curr.pts - prev.pts

        should_split = (
            step < timedelta(0)
            or (events is None and d_pts >= 0.8 and curr.index > prev.index + 1)
            or abs(step.total_seconds() - d_pts) > (2.0 * tick_s)
            or _event_step_between(prev, curr, events)
        )
        if should_split:
            groups.append([curr])
        else:
            groups[-1].append(curr)

    segments: list[tuple[list[Frame], list[tuple[Frame, Frame]]]] = []
    for seg_idx, group in enumerate(groups):
        anchors: list[tuple[Frame, Frame]] = []
        for prev, curr in zip(group, group[1:]):
            assert prev.led_utc is not None and curr.led_utc is not None
            if (curr.led_utc - prev.led_utc) == tick:
                anchors.append((prev, curr))
        if not anchors:
            continue

        start_idx = 0 if not segments else group[0].index
        end_idx = frames[-1].index if seg_idx == len(groups) - 1 else group[-1].index
        seg_frames = [f for f in frames if start_idx <= f.index <= end_idx]
        segments.append((seg_frames, anchors))

    if not segments:
        raise ValueError(f"No transitions between consecutive {tick_ms} ms timecodes")

    return segments


def fit(anchors: list[tuple[Frame, Frame]], model: str):
    epoch = anchors[0][1].led_utc
    assert epoch is not None
    pts_origin = anchors[0][0].pts
    old_pts = [old.pts - pts_origin for old, _ in anchors]
    new_pts = [new.pts - pts_origin for _, new in anchors]
    utc = [(new.led_utc - epoch).total_seconds() for _, new in anchors if new.led_utc is not None]

    def offset_bounds(rate):
        return (
            max(t - rate * p for t, p in zip(utc, new_pts)),
            min(t - rate * p for t, p in zip(utc, old_pts)),
        )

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
            result = linprog(
                objective,
                A_ub=matrix,
                b_ub=limits,
                bounds=[(None, None), (0, None)],
                method="highs",
            )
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


def _is_slewing(utc_dt: datetime, events: DeviceEvents | None) -> int:
    if events is None:
        return 0
    for start_dt, end_dt in events.slew_windows:
        if start_dt <= utc_dt <= end_dt:
            return 1
    return 0


def reconstruct(
    frames: list[Frame],
    tick_ms: int = 100,
    model: str = "fixed",
    events: DeviceEvents | None = None,
):
    segments = split_segments(frames, tick_ms, events)
    frame_rows_by_idx: dict[int, dict] = {}
    anchor_rows: list[dict] = []
    segment_rates: list[float] = []

    for seg_idx, (seg_frames, anchors) in enumerate(segments):
        epoch, pts_origin, offset, rate, bounds = fit(anchors, model)
        segment_rates.append(rate)
        first_pts = anchors[0][0].pts
        last_pts = anchors[-1][1].pts

        def dt_at(seconds: float) -> datetime:
            return epoch + timedelta(seconds=seconds)

        for frame in seg_frames:
            pts = frame.pts - pts_origin
            lower, upper = bounds(pts)
            est_dt = dt_at(offset + rate * pts)
            frame_rows_by_idx[frame.index] = {
                "frame": frame.index,
                "pts_s": frame.pts,
                "decode_status": frame.status,
                "led_utc": frame.led_utc.isoformat() if frame.led_utc else "",
                "utc_estimate": est_dt.isoformat(timespec="microseconds"),
                "utc_lower": dt_at(lower).isoformat(timespec="microseconds"),
                "utc_upper": dt_at(upper).isoformat(timespec="microseconds"),
                "extrapolated": int(not first_pts <= frame.pts <= last_pts),
                "segment": seg_idx,
                "slewing": _is_slewing(est_dt, events),
            }

        for old, new in anchors:
            assert new.led_utc is not None
            anchor_rows.append({
                "segment": seg_idx,
                "old_frame": old.index,
                "new_frame": new.index,
                "old_pts_s": old.pts,
                "new_pts_s": new.pts,
                "transition_utc": new.led_utc.isoformat(),
                "bracket_ms": (new.pts - old.pts) * 1000,
            })

    rows: list[dict] = []
    for frame in frames:
        if frame.index in frame_rows_by_idx:
            rows.append(frame_rows_by_idx[frame.index])
        else:
            # Frame inside an inter-segment blanking/step gap
            rows.append({
                "frame": frame.index,
                "pts_s": frame.pts,
                "decode_status": frame.status,
                "led_utc": frame.led_utc.isoformat() if frame.led_utc else "",
                "utc_estimate": "",
                "utc_lower": "",
                "utc_upper": "",
                "extrapolated": 1,
                "segment": "",
                "slewing": 0,
            })

    return rows, anchor_rows, segment_rates


def write_csv(path: Path, rows: list[dict]):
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
    parser.add_argument(
        "--tick-ms",
        type=int,
        choices=VALID_TICKS_MS,
        default=None,
        help="Timecode slot period in ms (20, 50, 100, or 200). Auto-inferred if omitted.",
    )
    parser.add_argument(
        "--events",
        type=Path,
        default=None,
        help="Optional device_log.csv exported from ESP32 for CLOCK_STEP splitting and SLEW flagging",
    )
    args = parser.parse_args()
    try:
        paths = [p.resolve() for p in (args.input, args.output, args.anchors, args.events) if p is not None]
        if len(paths) != len(set(paths)):
            raise ValueError("Input and output paths must be distinct")
        frames, tick_ms = read_frames(args.input, tick_ms=args.tick_ms)
        events = read_events(args.events) if args.events else None
        rows, anchor_rows, rates = reconstruct(frames, tick_ms=tick_ms, model=args.model, events=events)
        write_csv(args.output, rows)
        if args.anchors:
            write_csv(args.anchors, anchor_rows)
    except ImportError:
        parser.exit(1, "The free-rate model requires SciPy. Install with python -m pip install scipy\n")
    except (OSError, ValueError, OverflowError, csv.Error) as error:
        parser.exit(1, f"{error}\n")
    rate = rates[0]
    print(
        f"{len(rows)} frames, {len(anchor_rows)} transitions, {len(rates)} segment(s), "
        f"tick={tick_ms} ms, {sum(row['extrapolated'] for row in rows)} extrapolated, "
        f"rate={rate:.9f} ({(rate - 1) * 1e6:+.1f} ppm)"
    )


if __name__ == "__main__":
    main()
