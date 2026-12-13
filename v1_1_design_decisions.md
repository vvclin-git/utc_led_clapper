# LED Clapper V1.1 — Design Decisions (rev 2)

**Guiding principle:** a timestamp that decodes successfully must also be trustworthy. Timing integrity comes before UI features and hardware expansion.

Rev 2 adopts the external priority review and resolves the follow-up questions (Q22–Q30).

## Spec corrections against the codebase

| Spec says | Decision |
|---|---|
| "Existing serpentine" mapping | **Row-major** (each row runs left→right), matching the v0.1 firmware |
| Brightness 40/255 | **16/255** default. It is the only level validated on camera |
| NTP interval 15 min | **60 s** |
| 5/20 Hz candidates | Supported, but the decoder and reconstructor must change too (D3) |
| Holdover "configurable, TBD" | Drift budget of 10 ms, kept separate from sync uncertainty (D7, D25) |

## P0 — Timing integrity

| # | Topic | Decision |
|---|---|---|
| D2 | Payload timestamp | Encode the **slot boundary**. Layout, CRC and counter unchanged |
| D9 / D22 | Clock discipline | **Disciplined software clock:** LED UTC = `esp_timer` µs + firmware-owned offset. SNTP does not touch the system time. Offsets **≤ 20 ms** are slewed at ≤ 500 ppm with `SLEW_START`/`SLEW_END` logged. Offsets **> 20 ms** blank the timecode for 1 s, then step, increment the **segment ID**, and log `CLOCK_STEP` with before/after values |
| D9b | Monotonic emission | Emit only when `slot > lastSlot` |
| D18 / D23 | Hybrid logging | RAM ring for high-rate diagnostics. **LittleFS persistent log:** 2 × 32 KB rotating files of fixed-size binary records (seq, boot ID, uptime µs, UTC if valid, segment ID, type, details, CRC). Persisted: BOOT, sync ok/fail, SLEW, CLOCK_STEP, segment change, holdover start/expire, config/lock changes, per-minute UPDATE_MISSED summary |
| D24 | Flash vs LED timing | A writer task writes only in the window just after `show()`. Erases, rotation and NVS saves are deferred while Recording Lock is on (pre-erase while unlocked). Each write is timed, and a `FLASH_STALL` is logged if it overlaps a slot |
| D7 / D8 / D25 | Uncertainty model | `u_total = u_sync + u_drift`. `u_sync` = RTT/2 of the best sample in a 4-sample NTP burst, or RTT/2 for USB. `u_drift` = ppm × elapsed. Holdover expires when **`u_drift` ≥ 10 ms**. A sync is **rejected if `u_sync` > 25 ms**. NTP interval is 60 s, validated to stay below ½ of the holdover limit. All values are shown in the UI, API and log. *Needs a custom SNTP client: the Arduino SNTP API doesn't expose RTT* |
| D10 | Non-timecode display | Dim state glyphs (amber, chase, red corners). Tests prove no glyph passes CRC |
| D12 | LED scheduler | High-priority task on core 1 that sleeps, spins to the boundary, then calls `show()`. Config arrives by queue. Lock-free stats. GPIO marker pulse at `show()` start |
| D21 | Sequencing | Hardware timing test after **every** major feature (see sequence below) |

## P1 — Operational reliability

| # | Topic | Decision |
|---|---|---|
| D17 | Source arbitration | Modes: NTP Only / USB Only / **NTP Preferred (default)** / USB Preferred |
| D14 / D15 / D27 | Auth | Admin auth for **all config changes on both AP and STA**. Shared default AP password and shared default admin password, with a nag banner until changed. Status GETs open. USB trusted |
| D26 | Recording Lock | Toggle in the web UI (auth) or over USB (`LOCK ON/OFF`). While on: LED, time-source, NTP and Wi-Fi config changes are rejected with **423**, and scans and flash erases are deferred. Clock discipline keeps running and logging. The lock persists across reboot. Red RECORDING banner |
| D3 / D6 | Decoder compatibility | Firmware 5/10/20 Hz and G/R/B/W. Decoder gets `--tick-ms` (or infers it) and `--channel g\|r\|b\|luma` |
| D30 | Segments in post-processing | `reconstruct_utc.py` auto-splits on multi-tick jumps across undecodable gaps, plus optional `--events device_log.csv` (split at CLOCK_STEP, flag SLEW windows). New `segment` and `slewing` columns. Each segment is fitted separately |
| D4 / D5 | Brightness / current | 16 default, 0–64 range. 500 mA software budget with frame scaling |
| D11 / D13 / D16 / D20 | Platform | PlatformIO; ESPAsyncWebServer + vanilla JS; quiet JSON-line USB protocol with PING/RTT; layout `firmware/`, `host/`, `legacy/` |

## Acceptance criteria (proposed engineering targets)

| Metric | Target | Method (D29) |
|---|---|---|
| LED scheduling lateness P99 | ≤ 2 ms | Device stats (show() start − boundary), cross-checked with a logic analyzer on the marker pulse |
| Max lateness | ≤ 5 ms | Same, over a 30-min soak with 1 s UI polling and periodic scans |
| Missed slots (normal operation) | 0 | Device counter |
| Unreported clock discontinuities | 0 | Fault injection of +5, +15, +50 and −50 ms via test NTP or USB `TEST_OFFSET`. Each must produce SLEW/CLOCK_STEP, and the camera recording, reconstructed per segment, shows no unexplained gap or backward step |
| Controlled decode success | ≥ 99% | (D28) Tripod, panel ≥ 80 px, ≤ 1/240 s, 10 Hz, brightness 16, indoor, 5-min clip. CRC-ok / tracking-ok frames. Field rate reported separately (baseline 94%) |
| Holdover drift budget | 10 ms | `u_drift` model, re-tuned after oscillator characterization |
| Absolute UTC accuracy | TBD | After measurement |

## Implementation sequence

```mermaid
flowchart LR
  A["1. Timing core: disciplined clock, correction policy, LED scheduler, golden vectors"] --> B["2. HW baseline: lateness and jitter, no network"]
  B --> C["3. Network: Wi-Fi, custom SNTP, holdover, persistent log"]
  C --> C2["HW timing re-test"]
  C2 --> D["4. Device Manager: web UI, config, auth, Recording Lock"]
  D --> D2["HW timing re-test under UI load"]
  D2 --> E["5. End-to-end: camera, decode, segmented reconstruction, fault injection, stress"]
```

## Residual risks

> [!WARNING]
> **Shared default admin password (D27):** every unit ships with the same admin credential. The nag banner helps, but anyone on any unit's AP can change its config until the password is changed. Consider at least making the Recording Lock toggle require the changed password.

- **Slewing at 500 ppm** is visible to the free-rate fit for up to ~40 s per event. D30's SLEW flagging mitigates it, but only if the device log is exported.
- **Custom SNTP client** adds scope to step 3 (burst sampling, RTT, server failover).
- **Flash stalls (D24)** are mitigated by scheduling, not eliminated. The step 3 and step 4 re-tests must include log-heavy scenarios.
- The **≥ 99% decode** target is untested. 7828 reached 94% in the field, and the controlled condition has not been recorded yet.
