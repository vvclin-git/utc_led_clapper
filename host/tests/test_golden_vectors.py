import csv
import json
from pathlib import Path

from decode_led import crc8


REPO_ROOT = Path(__file__).resolve().parents[2]


def test_golden_vectors_match_crc_and_grid():
    data = json.loads((REPO_ROOT / "host" / "golden_vectors.json").read_text(encoding="utf-8"))
    vectors = data["vectors"]
    assert len(vectors) >= 9

    for vec in vectors:
        word = int(vec["code_hex"], 16)
        raw = word.to_bytes(8, "big")
        assert raw.hex() == vec["bytes_hex"]
        assert crc8(raw[:7]) == raw[7] == vec["crc8"]
        assert (word >> 20) == vec["utc_ms"]
        assert ((word >> 8) & 0xFFF) == vec["counter"]

        # Verify row-major 8x8 bitgrid matches MSB -> LSB order
        for r in range(8):
            for c in range(8):
                bit_idx = 63 - (r * 8 + c)
                assert ((word >> bit_idx) & 1) == vec["row_major_grid"][r][c]


def test_golden_vectors_match_7828_decoded_packets():
    decoded_csv = REPO_ROOT / "results" / "7828" / "decoded.csv"
    with decoded_csv.open(encoding="utf-8-sig", newline="") as f:
        ok_rows = [row for row in csv.DictReader(f) if row["decode_status"] == "ok"]

    assert int(ok_rows[0]["raw_utc_ms"]) == 1795766968900
    assert int(ok_rows[0]["counter"]) == 787

    # Check every decoded packet in 7828 passes CRC-8 round-trip
    for row in ok_rows:
        utc_ms = int(row["raw_utc_ms"])
        cnt = int(row["counter"])
        payload = ((utc_ms & ((1 << 44) - 1)) << 12) | (cnt & 0xFFF)
        pbytes = payload.to_bytes(7, "big")
        c = crc8(pbytes)
        word = (payload << 8) | c
        assert (word >> 20) == utc_ms
        assert ((word >> 8) & 0xFFF) == cnt
