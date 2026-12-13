# CTK-TIME V1.1 — Hardware Bring-Up Handoff

**Date:** 2026-12-08  
**Device:** ESP32-S3 (`LED-Clapper-7598`, MAC `d8:85:ac:d4:75:98`), flashed with Stage 3 (`esp32s3`, fw `1.1.0`)  
**Network:** STA connected to `NETGEAR63` (`http://10.0.0.8`, `-58 dBm`); SoftAP `LED-Clapper-7598` (`http://192.168.4.1`)

## Verified on Hardware (Bare ESP32-S3)
- **Stage 1 (`esp32s3_baseline`)**: 12 s soak (122 frames), lateness `P50/P99/max = 1/1/1 µs`, `missed = 0`. Fault injection (`+5`, `+15`, `+50`, `-50 ms`) verified `SLEW_START`/`SLEW_END`, 1 s `STEP_BLANKING`, `CLOCK_STEP`, and `segment_id` increments.
- **Stage 2 (`esp32s3_network`)**: 12 s soak (135 frames), lateness `P50/P99/max = 1/1/28 µs`, `missed = 0`, `flash_stalls = 0` (`max 21.8 ms` write). LittleFS log persistence across reboot verified; stale UTC not restored.
- **Stage 3 (`esp32s3`, full V1.1)**:
  - Embedded gzipped Web UI (`/`, `/style.css`, `/app.js`) verified.
  - Auth (`401` without credentials; Bearer + Basic auth OK), secret stripping, validation (`400`), Recording Lock (`423` + persistence across reboot) verified.
  - 20 s HTTP UI-load soak (74 requests): lateness `P50/P99/max = 1/1/1 µs`, `missed = 0`, `flash_stalls = 0` during UTC soak.
  - Overnight holdover verified from LittleFS log: `HOLDOVER_START` at `90.01 s` (`u_drift = 1.800 ms`), `HOLDOVER_EXPIRED` at `500.01 s` (`u_drift = 10.000 ms`).
  - Live STA + custom 4-sample SNTP verified against `time.google.com` (`7` OK / `0` fail, `RTT = 13.19 ms`, `u_sync = 6.60 ms`, `u_total = 7.02 ms`, 20 Hz lateness `P99 = 1 µs`, `max = 65 µs`).

## Resolved Fixes & 50 Hz Update (Verified on Hardware 2026-12-08)
- **50 Hz (`20 ms`) support**: Added across `config_model.cpp`, Web UI (`index.html` / `web_assets.h`), `decode_led.py`, and `reconstruct_utc.py`. Verified live on `COM3`/`192.168.4.1`: `50 Hz` locked soak ran `251` frames in 5 s with `delta_missed = 0`, `delta_stalls = 0`, and `lateness P99 = 1 µs`.
- **Rate/mode switch slot reset** (`led_scheduler.cpp`): Switching `10 → 20 → 50 → 10 Hz` verified live with zero freeze and zero wrap.
- **LittleFS write deferral while Recording Lock is ON** (`log_manager.cpp`): Queue depth increased to `128`, all LittleFS appends deferred to RAM while locked and flushed automatically on unlock (`delta_stalls = 0` verified at 50 Hz).
- **LittleFS `FLASH_STALL` loop fix & manual flush** (`log_manager.cpp`, `web_server.cpp`, Web UI): Made `FLASH_STALL` and `UPDATE_MISSED` RAM-only by default (breaking the self-sustaining 50 Hz flash-write loop), raised automatic flash-write headroom to `40 ms` (protecting 50 Hz / 20 ms slots even when Recording Lock is OFF), deduplicated `forEachAllRecords()` by `seq`, and added batched `POST /api/logs/flush` + **Save RAM Logs** Web UI button (`POST /api/logs/clear` also added). Verified live on `COM3`/`192.168.4.1`: `50 Hz` **unlocked** 8 s soak emitted `402` frames with `missed = 0`, `stalls = 0`, `P99 = 1 µs`; `POST /api/logs/flush` returned `423` while locked and flushed `87` RAM records cleanly when unlocked.
- **Decoder & Reconstructor hardening** (`decode_led.py`, `reconstruct_utc.py`): Modulo-first `infer_tick_ms()` (immune to skipped slots when `camera_fps < clapper_hz`), D2 `raw_utc_ms % tick_ms == 0` CRC-8 false-positive filter (`invalid_slot_boundary`), blanking-gated fallback `split_segments()` (`ΔPTS >= 0.8 s`) without `--events`, and continuous single-segment reconstruction when `--events device_log.csv` confirms no `CLOCK_STEP`. Verified on `20261208_153306.mp4` (`30 fps` vs `50 Hz`) with zero manual flags (`tick = 20 ms`, `561` OK, `1` `invalid_slot_boundary`, `1` segment). Kept 4-DOF `estimateAffinePartial2D` tracker after testing showed 8-DOF homography degraded on single-sided desk features (`3,127` vs `1,433` OK frames).

## Remaining Optional Checks
- Change default AP (`clapper123`) and admin (`clapper-admin`) passwords before field use.
- Optional fault-injection camera clip (`TEST_OFFSET ±50 ms`) + `reconstruct_utc.py --events device_log.csv` end-to-end verification.
- Optional logic-analyzer check on `GPIO15` marker pulse vs. device lateness stats.

## Findings from 4-Minute Live Recording (`test_data/20261208_124248.mp4`, 10 Hz, Recording Lock ON)
- **Oscillator drift characterized**: Across 17 consecutive SNTP syncs (`0` failures, median `u_sync = 6.59 ms`), mean 60 s correction was `+764.3 µs` (**`+12.7 ppm`**), safely within the `20 ppm` holdover budget.
- **3-minute continuous UTC reconstruction (`1,261` transitions)**:
  - Fixed-rate fit: **`2.334 ms`** bracket width (`rate = 1.000000000`)
  - Free-rate fit: **`2.875 ms`** bracket width (`rate = +5.7 ppm`)
- **Additional follow-up items to fix next**:
  1. **Defer LittleFS appends while Recording Lock is ON** (`firmware/src/log_manager.cpp`): Even without file rotation, LittleFS `close()` occasionally triggered 4 KB metadata compaction (`132–141 ms`, `4` `FLASH_STALL` events, `1` `lateness_max = 17.1 ms` spike across `10,033` frames; `P99` stayed `1 µs`, `missed = 0`). Deferring LittleFS flushes to RAM while locked eliminates flash stalls completely during recording.
  2. **Reject `raw_utc_ms % tick_ms != 0` in `host/decode_led.py`**: `4` corrupted frames out of `5,429` hit 1-in-256 CRC-8 collisions with non-100 ms remainders (`92`, `36`). Enforcing exact `D2` slot-boundary alignment eliminates ~99% of CRC-8 false positives.
  3. **Use `cv2.findHomography` (or periodic corner re-centering) in `host/decode_led.py`**: Slow 13 px phone tilt over 3 minutes caused `estimateAffinePartial2D` to drift ~1–2 px off the oblique panel (`96.2%` OK in first 26 s → `57.6%` overall).
