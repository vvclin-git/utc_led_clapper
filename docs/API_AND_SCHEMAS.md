# CTK-TIME V1.1 API, Configuration & Log Schemas

## 1. Authentication & Recording Lock Semantics

- **Default Credentials (D27)**:
  - SoftAP SSID: `LED-Clapper-XXXX` (last 2 bytes of STA MAC), default password: `clapper123`
  - Admin password: `clapper-admin`
  - Web UI displays a persistent amber warning banner until both default passwords are changed.
- **Admin Authentication (D14/D15/D27)**:
  - All `GET` endpoints (`/api/status`, `/api/time`, `/api/led`, `/api/config`, `/api/wifi/profiles`, `/api/wifi/scan`, `/api/logs`) are open and strip all Wi-Fi passwords and admin hashes.
  - All mutating `POST` / `DELETE` endpoints on **both AP and STA** require admin auth via either:
    - `Authorization: Bearer <32-hex-token>` (obtained from `POST /api/auth/login`), or
    - `Authorization: Basic base64("admin:<password>")`.
  - Unauthenticated mutating requests return `401 Unauthorized` (`{"ok":false,"error":"unauthorized"}`).
- **Recording Lock (D26)**:
  - Toggled via `POST /api/lock` or USB `LOCK ON|OFF`. Persists across reboot.
  - While locked, LED/time/Wi-Fi config changes, scans, config imports, restarts, and factory resets return `423 Locked` (`{"ok":false,"error":"recording_locked"}`).
  - Flash erases/rotations and NVS config writes are deferred while locked (D24).

---

## 2. REST API Reference

| Method & Path | Auth | Lock Blocked | Description |
|---|---|---|---|
| `GET /`, `/style.css`, `/app.js` | Open | No | Gzipped vanilla JS Device Manager from PROGMEM |
| `GET /api/status` | Open | No | Full device, time, uncertainty, LED, Wi-Fi & diagnostic snapshot |
| `GET /api/time` | Open | No | Clock state, UTC, segment ID, slewing, `u_sync`/`u_drift`/`u_total`, SNTP stats |
| `GET /api/led` | Open | No | LED settings, live 64-pixel preview, estimated mA, lateness percentiles |
| `GET /api/config` | Open | No | Export non-sensitive JSON configuration |
| `GET /api/wifi/profiles` | Open | No | List saved Wi-Fi STA profiles (passwords omitted) & AP SSID |
| `GET /api/wifi/scan` | Open | No | Return latest Wi-Fi scan results (`deferred_locked` if locked) |
| `GET /api/logs?format=json\|csv&limit=N` | Open | No | Export event logs as JSON (RAM ring) or full LittleFS+RAM CSV |
| `POST /api/auth/login` | Public | No | Body `{"password":"..."}` -> returns `{"ok":true,"token":"..."}` |
| `POST /api/auth/password` | Admin | No | Body `{"old_password":"...","new_password":"..."}` |
| `POST /api/lock` | Admin | No | Body `{"locked":true\|false}` |
| `POST /api/time/sync` | Admin | No | Trigger asynchronous 4-sample SNTP burst |
| `POST /api/time/config` | Admin | **423** | Update `source_mode`, NTP servers, interval, ppm, drift budget, `max_u_sync_ms` |
| `POST /api/wifi/scan` | Admin | **423** | Start asynchronous Wi-Fi scan |
| `POST /api/wifi/profiles` | Admin | **423** | Add/update STA profile `{"ssid":"...","password":"...","priority":0}` |
| `POST /api/wifi/profiles/reorder` | Admin | **423** | Body `{"order":["ssid1","ssid2"]}` |
| `DELETE /api/wifi/profiles?ssid=...` or `/api/wifi/profiles/{ssid}` | Admin | **423** | Delete saved STA profile |
| `POST /api/wifi/connect` | Admin | **423** | Body `{"ssid":"..."}` |
| `POST /api/wifi/disconnect` | Admin | **423** | Disconnect STA |
| `POST /api/wifi/ap` | Admin | **423** | Body `{"ap_enabled":true,"ap_ssid":"...","ap_password":"..."}` |
| `POST /api/led` / `POST /api/led/test` | Admin | **423** | Update LED mode, brightness (0–64), color, rate (5/10/20/50 Hz), orientation |
| `POST /api/logs/flush` | Admin | **423** | Manually flush unpersisted RAM ring events (including RAM-only warnings) to LittleFS |
| `POST /api/logs/clear` | Admin | **423** | Clear persisted LittleFS log files |
| `POST /api/config` | Admin | **423** | Import validated non-sensitive JSON config |
| `POST /api/system/restart` | Admin | **423** | Reboot ESP32-S3 |
| `POST /api/system/reset` | Admin | **423** | Body `{"confirm":true}` -> factory reset NVS & logs |

---

## 3. Configuration Schema (NVS `clapper_v1`, Version 1)

- **LED**: `brightness` (`16`, `0..64`), `color` (`green` | `red` | `blue` | `white`), `rate_hz` (`10`, `5|10|20|50`), `serpentine` (`false`, row-major default), `rotation_deg` (`0`, `0|90|180|270`), `mirror_x` (`false`), `mirror_y` (`false`), `mode` (`utc`), `max_current_ma` (`500`, `64..500`).
- **Time**: `source_mode` (`NTP_PREFERRED`), `ntp_server_1` (`pool.ntp.org`), `ntp_server_2` (`time.google.com`), `ntp_interval_s` (`60`), `assumed_ppm` (`20`), `holdover_drift_budget_ms` (`10`), `max_u_sync_ms` (`25`).
  - **D25 Invariant**: `ntp_interval_s >= 10` and `ntp_interval_s * 2 < (holdover_drift_budget_ms * 1000) / assumed_ppm`.
- **Network**: `ap_enabled` (`true`), `ap_ssid`, `ap_password` (`8..63` chars), up to 5 `WifiProfile` entries (`ssid`, `password`, `priority`).
- **Security & Lock**: `admin_pw_salt`, `admin_pw_hash` (salted SHA-256), `default_admin_pw_in_use`, `default_ap_pw_in_use`, `recording_lock` (`false`).

---

## 4. Persistent Binary Event Log (`LogRecord`, 64 bytes)

Stored in two rotating 32 KB LittleFS files (`/log_a.bin` and `/log_b.bin`, 512 records each) plus a 256-record RAM ring.

| Offset | Size | Field | Description |
|---|---:|---|---|
| 0 | 4 | `magic` | `0x43544B4C` (`CTKL`) |
| 4 | 4 | `seq` | Monotonic sequence number across boots |
| 8 | 4 | `boot_id` | Boot counter from NVS |
| 12 | 8 | `uptime_us` | `esp_timer_get_time()` µs |
| 20 | 8 | `utc_us` | Disciplined UTC µs (if `flags & 1`), else 0 |
| 28 | 4 | `segment_id` | Current clock segment ID |
| 32 | 2 | `event_type` | Enum (`BOOT`, `WIFI_CONNECTED`, `WIFI_DISCONNECTED`, `NTP_SYNC_OK`, `NTP_SYNC_FAIL`, `USB_SYNC_OK`, `USB_SYNC_FAIL`, `SLEW_START`, `SLEW_END`, `CLOCK_STEP`, `SEGMENT_CHANGE`, `HOLDOVER_START`, `HOLDOVER_EXPIRED`, `CONFIG_CHANGED`, `LOCK_CHANGED`, `UPDATE_MISSED`, `FLASH_STALL`) |
| 34 | 1 | `flags` | Bit 0: `utc_valid` |
| 35 | 1 | `reserved` | `0` |
| 36 | 8 | `param1` | Event-specific 64-bit integer (e.g., `before_utc_us`, slew `err_us`) |
| 44 | 8 | `param2` | Event-specific 64-bit integer (e.g., `after_utc_us`, `u_sync_us`) |
| 52 | 8 | `detail` | Null-padded ASCII tag (e.g., `"NTP"`, `"usb"`, `"flash"`) |
| 60 | 4 | `crc32` | Standard IEEE CRC-32 (`0xEDB88320`) over bytes `0..59` |

---

## 5. USB Serial JSON-Line Protocol (115200 baud)

Quiet by default. Accepts JSON lines (`{"id":1,"cmd":"PING"}`) or plain-text commands:
- `PING` -> returns `rx_mono_us` / `tx_mono_us` for RTT characterization
- `GET_TIME` / `GET_STATUS` / `GET_CONFIG`
- `SET_TIME <epoch_ms> [u_sync_us]` (or JSON `{"cmd":"SET_TIME","epoch_us":...,"u_sync_us":...}`)
- `SYNC_NTP`
- `LOCK ON|OFF` (or JSON `{"cmd":"LOCK","locked":true}`)
- `TEST_OFFSET <delta_ms>` (D29 fault injection: `+5`, `+15`, `+50`, `-50`)
- `GET_LOGS [csv|json] [limit]`
- `STREAM ON|OFF` (1 Hz telemetry)
- `RESET_WIFI` / `RESTART` / `FACTORY_RESET CONFIRM`
