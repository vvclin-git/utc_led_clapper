import numpy as np
import pytest

from decode_led import crc8, infer_tick_ms, packet


def _render_synthetic_panel(grid_bits: list[list[int]], bgr_on: tuple[int, int, int]) -> tuple[np.ndarray, np.ndarray]:
    """Create a 128x128 BGR image of an 8x8 LED panel with corner centers at [8,8]..[8,120]."""
    img = np.zeros((128, 128, 3), dtype=np.uint8)
    for r in range(8):
        for c in range(8):
            if grid_bits[r][c]:
                y0, y1 = r * 16 + 2, r * 16 + 14
                x0, x1 = c * 16 + 2, c * 16 + 14
                img[y0:y1, x0:x1] = bgr_on
    corners = np.float32([[8, 8], [120, 8], [120, 120], [8, 120]])
    return img, corners


def _encode_grid(utc_ms: int, counter: int) -> list[list[int]]:
    payload = ((utc_ms & ((1 << 44) - 1)) << 12) | (counter & 0xFFF)
    pbytes = payload.to_bytes(7, "big")
    word = (payload << 8) | crc8(pbytes)
    return [[(word >> (63 - (r * 8 + c))) & 1 for c in range(8)] for r in range(8)]


@pytest.mark.parametrize(
    "channel,bgr_on",
    [
        ("g", (0, 200, 0)),
        ("r", (0, 0, 200)),
        ("b", (200, 0, 0)),
        ("luma", (200, 200, 200)),
    ],
)
@pytest.mark.parametrize(
    "tick_ms,utc_ms,expected_iso",
    [
        (100, 1795766968900, "2026-11-27T08:09:28.900+00:00"),
        (50, 1795766970050, "2026-11-27T08:09:30.050+00:00"),
        (20, 1795766970020, "2026-11-27T08:09:30.020+00:00"),
        (200, 1795766970200, "2026-11-27T08:09:30.200+00:00"),
    ],
)
def test_decode_channels_and_rates(channel, bgr_on, tick_ms, utc_ms, expected_iso):
    grid = _encode_grid(utc_ms, 42)
    frame, corners = _render_synthetic_panel(grid, bgr_on)
    status, iso, raw_ms, cnt = packet(frame, corners, channel=channel, tick_ms=tick_ms)
    assert status == "ok"
    assert iso == expected_iso
    assert raw_ms == utc_ms
    assert cnt == 42


def test_infer_tick_ms():
    assert infer_tick_ms([1795766968900, 1795766969000, 1795766969100]) == 100
    assert infer_tick_ms([1795766970000, 1795766970050, 1795766970100]) == 50
    assert infer_tick_ms([1795766970000, 1795766970020, 1795766970040]) == 20
    assert infer_tick_ms([1795766970000, 1795766970200, 1795766970400]) == 200


def test_non_timecode_state_glyphs_never_decode_ok():
    # UNSYNCED center 2x2
    unsynced = [[1 if (r in (3, 4) and c in (3, 4)) else 0 for c in range(8)] for r in range(8)]
    # EXPIRED 4 corners
    expired = [[1 if (r in (0, 7) and c in (0, 7)) else 0 for c in range(8)] for r in range(8)]
    # STEP_BLANK all off
    blank = [[0 for _ in range(8)] for _ in range(8)]

    for grid, bgr in [
        (unsynced, (0, 80, 160)),
        (expired, (0, 0, 160)),
        (blank, (0, 0, 0)),
    ]:
        frame, corners = _render_synthetic_panel(grid, bgr)
        for ch in ("g", "r", "b", "luma"):
            status, _, _, _ = packet(frame, corners, channel=ch, tick_ms=100)
            assert status != "ok"

    # SYNCING 28-step perimeter chase
    perim = (
        [(0, c) for c in range(8)]
        + [(r, 7) for r in range(1, 8)]
        + [(7, c) for c in range(6, -1, -1)]
        + [(r, 0) for r in range(6, 0, -1)]
    )
    for i in range(len(perim)):
        grid = [[0] * 8 for _ in range(8)]
        r1, c1 = perim[i]
        r2, c2 = perim[(i + 1) % len(perim)]
        grid[r1][c1] = 1
        grid[r2][c2] = 1
        frame, corners = _render_synthetic_panel(grid, (20, 80, 120))
        for ch in ("g", "r", "b", "luma"):
            status, _, _, _ = packet(frame, corners, channel=ch, tick_ms=100)
            assert status != "ok"


def test_infer_tick_ms_50hz_with_30fps_skipped_slots():
    # 30 fps camera recording a 50 Hz (20 ms) clapper skips slots (+40/+60 ms diffs)
    base = 1796715200000
    raw_ms = [base + k * 40 for k in range(15)] + [base + 600 + k * 60 for k in range(10)]
    assert infer_tick_ms(raw_ms) == 20
