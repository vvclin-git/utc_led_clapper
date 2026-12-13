"""Generate deterministic golden protocol test vectors for CTK-TIME V1.1."""

import json
from pathlib import Path


def crc8(payload: bytes) -> int:
    crc = 0x00
    for byte in payload:
        crc ^= byte
        for _ in range(8):
            crc = ((crc << 1) ^ (0x07 if (crc & 0x80) else 0x00)) & 0xFF
    return crc


def encode_packet(utc_ms: int, counter: int) -> dict:
    payload = ((utc_ms & ((1 << 44) - 1)) << 12) | (counter & 0xFFF)
    payload_bytes = payload.to_bytes(7, "big")
    c = crc8(payload_bytes)
    word = (payload << 8) | c
    full_bytes = word.to_bytes(8, "big")
    rows = []
    for r in range(8):
        row_bits = []
        for col in range(8):
            bit_idx = 63 - (r * 8 + col)
            row_bits.append((word >> bit_idx) & 1)
        rows.append(row_bits)
    return {
        "utc_ms": utc_ms,
        "counter": counter,
        "crc8": c,
        "code_hex": f"{word:016X}",
        "bytes_hex": full_bytes.hex(),
        "row_major_grid": rows,
    }


def main() -> None:
    cases = [
        ("7828_first_ok", 1795766968900, 787),
        ("7828_second_ok", 1795766969000, 788),
        ("7828_third_ok", 1795766969100, 789),
        ("min_valid_utc", 1704067200000, 0),
        ("counter_rollover_pre", 1795766969900, 4095),
        ("counter_rollover_post", 1795766970000, 0),
        ("rate_20hz_slot_050", 1795766970050, 1),
        ("rate_5hz_slot_200", 1795766970200, 2),
        ("high_44bit_boundary", (1 << 43) + 123400, 2048),
    ]
    vectors = [{"name": name, **encode_packet(ms, cnt)} for name, ms, cnt in cases]
    out_path = Path(__file__).resolve().parent / "golden_vectors.json"
    out_path.write_text(json.dumps({"vectors": vectors}, indent=2) + "\n", encoding="utf-8")
    print(f"Wrote {len(vectors)} golden vectors to {out_path}")


if __name__ == "__main__":
    main()
