import csv
from datetime import datetime, timedelta, timezone
from pathlib import Path

import pytest

from reconstruct_utc import EPOCH, read_events, read_frames, reconstruct


REPO_ROOT = Path(__file__).resolve().parents[2]


def _write_decoded_csv(path: Path, rows: list[tuple[int, float, str, str]]) -> None:
    with path.open("w", encoding="utf-8", newline="") as f:
        w = csv.writer(f)
        w.writerow(["frame", "pts_s", "decode_status", "led_utc", "raw_utc_ms", "counter"])
        for idx, pts, status, iso in rows:
            w.writerow([idx, f"{pts:.6f}", status, iso, "", ""])


def test_7828_regression_fixed_and_free():
    decoded_path = REPO_ROOT / "results" / "7828" / "decoded.csv"
    ref_fixed_path = REPO_ROOT / "results" / "7828" / "frame_utc.csv"

    frames, tick_ms = read_frames(decoded_path)
    assert tick_ms == 100
    rows, anchors, rates = reconstruct(frames, tick_ms=tick_ms, model="fixed")

    assert len(rows) == 591
    assert len(anchors) == 182
    assert len(rates) == 1
    assert sum(r["extrapolated"] for r in rows) == 44
    assert all(r["segment"] == 0 for r in rows)
    assert all(r["slewing"] == 0 for r in rows)

    with ref_fixed_path.open(encoding="utf-8-sig", newline="") as f:
        ref_rows = list(csv.DictReader(f))
    assert len(ref_rows) == len(rows)
    for got, ref in zip(rows, ref_rows):
        assert got["utc_estimate"] == datetime.fromisoformat(ref["utc_estimate"]).isoformat(timespec="microseconds")
        assert got["utc_lower"] == datetime.fromisoformat(ref["utc_lower"]).isoformat(timespec="microseconds")
        assert got["utc_upper"] == datetime.fromisoformat(ref["utc_upper"]).isoformat(timespec="microseconds")
        assert str(got["extrapolated"]) == ref["extrapolated"]

    # Free-rate model also matches 182 anchors and 44 extrapolated frames
    rows_free, anchors_free, rates_free = reconstruct(frames, tick_ms=tick_ms, model="free")
    assert len(rows_free) == 591
    assert len(anchors_free) == 182
    assert sum(r["extrapolated"] for r in rows_free) == 44
    assert abs(rates_free[0] - 1.0) < 1e-3


@pytest.mark.parametrize("tick_ms", [20, 50, 100, 200])
def test_reconstruct_5_10_20hz_auto_infer(tmp_path: Path, tick_ms: int):
    # 60 fps camera (dt = 1/60 s) observing tick_ms slots over 2 seconds
    t0 = datetime(2026, 12, 3, 10, 0, 0, tzinfo=timezone.utc)
    fps = 60.0
    offset_s = 0.012
    csv_rows = []
    for idx in range(120):
        pts = idx / fps
        true_utc = t0 + timedelta(seconds=pts + offset_s)
        slot_ms = int((true_utc - EPOCH).total_seconds() * 1000)
        slot_ms -= slot_ms % tick_ms
        slot_dt = EPOCH + timedelta(milliseconds=slot_ms)
        csv_rows.append((idx, pts, "ok", slot_dt.isoformat(timespec="milliseconds")))

    p = tmp_path / "decoded.csv"
    _write_decoded_csv(p, csv_rows)
    frames, inferred_tick = read_frames(p)
    assert inferred_tick == tick_ms
    rows, anchors, _ = reconstruct(frames, tick_ms=inferred_tick, model="fixed")
    assert len(anchors) >= 5
    # Verify middle frame estimate matches true_utc within tick bracket (< 17 ms)
    mid = rows[60]
    est = datetime.fromisoformat(mid["utc_estimate"])
    expected = t0 + timedelta(seconds=(60 / fps) + offset_s)
    assert abs((est - expected).total_seconds()) < 0.017


@pytest.mark.parametrize("jump_ms", [50, -50])
def test_auto_split_on_clock_step_and_blanking_gap(tmp_path: Path, jump_ms: int):
    """Simulate a +50ms or -50ms step with 1s blanking (D9/D22/D29/D30)."""
    t0 = datetime(2026, 12, 3, 12, 0, 0, tzinfo=timezone.utc)
    fps = 30.0
    rows_in = []
    for idx in range(150):
        pts = idx / fps
        if idx < 45:
            true_utc = t0 + timedelta(seconds=pts)
            slot_ms = int((true_utc - EPOCH).total_seconds() * 1000)
            slot_ms -= slot_ms % 100
            rows_in.append((idx, pts, "ok", (EPOCH + timedelta(milliseconds=slot_ms)).isoformat(timespec="milliseconds")))
        elif idx < 75:
            # 1 second blanking window (STEP_BLANKING -> crc_fail / blank)
            rows_in.append((idx, pts, "crc_fail", ""))
        else:
            true_utc = t0 + timedelta(seconds=pts) + timedelta(milliseconds=jump_ms)
            slot_ms = int((true_utc - EPOCH).total_seconds() * 1000)
            slot_ms -= slot_ms % 100
            rows_in.append((idx, pts, "ok", (EPOCH + timedelta(milliseconds=slot_ms)).isoformat(timespec="milliseconds")))

    p = tmp_path / "step.csv"
    _write_decoded_csv(p, rows_in)
    frames, tick_ms = read_frames(p)
    rows_out, anchors_out, rates = reconstruct(frames, tick_ms=tick_ms, model="fixed")

    assert len(rates) == 2
    assert {r["segment"] for r in rows_out if r["segment"] != ""} == {0, 1}
    assert rows_out[0]["segment"] == 0
    assert rows_out[60]["segment"] == ""  # Inside blanking gap
    assert rows_out[60]["extrapolated"] == 1
    assert rows_out[100]["segment"] == 1

    # Check reconstructed UTC matches each segment's true offset within 1 frame (33 ms)
    est_seg0 = datetime.fromisoformat(rows_out[20]["utc_estimate"])
    exp_seg0 = t0 + timedelta(seconds=20 / fps)
    assert abs((est_seg0 - exp_seg0).total_seconds()) < 0.034

    est_seg1 = datetime.fromisoformat(rows_out[100]["utc_estimate"])
    exp_seg1 = t0 + timedelta(seconds=100 / fps) + timedelta(milliseconds=jump_ms)
    assert abs((est_seg1 - exp_seg1).total_seconds()) < 0.034
    assert len({a["segment"] for a in anchors_out}) == 2


def test_events_csv_splits_clock_step_and_flags_slew_windows(tmp_path: Path):
    t0 = datetime(2026, 12, 3, 13, 0, 0, tzinfo=timezone.utc)
    fps = 30.0
    rows_in = []
    for idx in range(180):
        pts = idx / fps
        true_utc = t0 + timedelta(seconds=pts)
        slot_ms = int((true_utc - EPOCH).total_seconds() * 1000)
        slot_ms -= slot_ms % 100
        rows_in.append((idx, pts, "ok", (EPOCH + timedelta(milliseconds=slot_ms)).isoformat(timespec="milliseconds")))

    dec_path = tmp_path / "decoded.csv"
    _write_decoded_csv(dec_path, rows_in)

    # Create device_log.csv with a SLEW window from +1.0s to +3.0s
    slew_start = t0 + timedelta(seconds=1.0)
    slew_end = t0 + timedelta(seconds=3.0)
    ev_path = tmp_path / "device_log.csv"
    with ev_path.open("w", encoding="utf-8", newline="") as f:
        w = csv.writer(f)
        w.writerow(["seq", "boot_id", "uptime_us", "utc_iso", "utc_ms", "segment_id", "event_type", "param1", "param2", "detail"])
        w.writerow([1, 1, 1000000, slew_start.isoformat().replace("+00:00", "Z"), int((slew_start - EPOCH).total_seconds() * 1000), 1, "SLEW_START", 15000, 2000000, "NTP"])
        w.writerow([2, 1, 3000000, slew_end.isoformat().replace("+00:00", "Z"), int((slew_end - EPOCH).total_seconds() * 1000), 1, "SLEW_END", 15000, 15000, "done"])

    frames, tick_ms = read_frames(dec_path)
    events = read_events(ev_path)
    rows_out, _, _ = reconstruct(frames, tick_ms=tick_ms, model="fixed", events=events)

    # Frames before 1.0s (idx < 25) should have slewing == 0; frames around 2.0s (idx 60) -> slewing == 1; after 3.0s (idx 120) -> 0
    assert rows_out[10]["slewing"] == 0
    assert rows_out[60]["slewing"] == 1
    assert rows_out[120]["slewing"] == 0


def test_50hz_at_30fps_auto_infers_20ms_and_keeps_single_segment_across_crc_fails(tmp_path: Path):
    t0 = datetime(2026, 12, 8, 7, 33, 10, tzinfo=timezone.utc)
    fps = 30.0
    rows_in = []
    for idx in range(180):
        pts = idx / fps
        if idx % 7 == 3:
            rows_in.append((idx, pts, "crc_fail", ""))
            continue
        true_utc = t0 + timedelta(seconds=pts)
        slot_ms = int((true_utc - EPOCH).total_seconds() * 1000)
        slot_ms -= slot_ms % 20
        rows_in.append((idx, pts, "ok", (EPOCH + timedelta(milliseconds=slot_ms)).isoformat(timespec="milliseconds")))

    p = tmp_path / "50hz_30fps.csv"
    _write_decoded_csv(p, rows_in)
    frames, tick_ms = read_frames(p)
    assert tick_ms == 20
    rows_out, anchors_out, rates = reconstruct(frames, tick_ms=tick_ms, model="fixed")
    assert len(rates) == 1
    assert len(anchors_out) >= 10
