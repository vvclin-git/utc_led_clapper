# CTK-TIME｜LED 時間碼與逐影格 UTC (V1.1)

CTK-TIME 以 ESP32-S3 與 8×8 WS2812B 燈板提供可追溯不確定度的 UTC 光學時間碼，並透過攝影機端解碼與分段重建工具將影片每一張影格的 PTS 對齊至 UTC。

V1.1 遵循 [v1_1_design_decisions.md](v1_1_design_decisions.md) 與 [LED_Clapper_V1.1_Development_Specification.docx](LED_Clapper_V1.1_Development_Specification.docx)，以**授時完整性優先**：

- **獨立軟體授時時鐘（Disciplined Clock）**：LED UTC = `esp_timer` µs + 韌體偏移，SNTP 絕不呼叫 `settimeofday`。≤ 20 ms 誤差以 ≤ 500 ppm 平滑追趕（slew）；> 20 ms 先熄滅 1 秒再跳躍（step）、遞增 `segment_id` 並寫入事件紀錄。
- **不確定度模型**：`u_total = u_sync + u_drift`（自訂 4-sample UDP SNTP 測 RTT/2；拒絕 `u_sync > 25 ms`；預設 20 ppm 飄移預算 10 ms 即進入 `EXPIRED` 並停止輸出時間碼）。
- **Core 1 專屬 LED 排程器**：無鎖讀取時鐘快照，於 slot 邊界精準呼叫 `show()`，並輸出 `GPIO15` 硬體邏輯分析儀脈波；Flash 寫入僅在 `show()` 後安全視窗執行。
- **裝置管理介面與安全控制**：AP+STA、NVS 儲存設定、管理員驗證、Recording Lock（鎖定時回傳 HTTP 423 並延遲 Flash 抹除與 Wi-Fi 掃描）、非時間碼狀態圖示（經測試保證不通過 CRC-8）。

---

## 目錄結構

- [firmware/](firmware/) — PlatformIO ESP32-S3 韌體、內嵌網頁介面與 C++17 核心單元測試
  - [firmware/lib/clapper_core/](firmware/lib/clapper_core/) — 跨平台 C++17 核心（協定、電力預算、圖示、NTP 數學、授時時鐘、日誌格式、設定驗證）
  - [firmware/src/](firmware/src/) — FreeRTOS 雙核排程、LittleFS 環形二進位日誌、NVS、自訂 SNTP、Wi-Fi、USB JSON-line、ESPAsyncWebServer
  - [firmware/web/](firmware/web/) — 無外部 CDN 相依之原生 HTML/CSS/JS 管理介面
- [host/](host/) — Python 後處理與 USB 工具
  - [host/decode_led.py](host/decode_led.py) — 影片光流追蹤與解碼器（支援 `--channel g|r|b|luma` 與 `--tick-ms`）
  - [host/reconstruct_utc.py](host/reconstruct_utc.py) — 分段式影格 UTC 重建（自動切段與 `--events device_log.csv` 整合）
  - [host/clapper_cli.py](host/clapper_cli.py) — USB Serial JSON-line 工具（RTT 補償校時、鎖定、日誌匯出、故障注入與壓測）
  - [host/golden_vectors.json](host/golden_vectors.json) — 協定黃金測試向量
- [docs/API_AND_SCHEMAS.md](docs/API_AND_SCHEMAS.md) — REST API、NVS 設定結構、64-byte 二進位日誌與 USB 協定文件
- [legacy/](legacy/) — v0.1 原始 Arduino sketch 留存（[clapper_test](legacy/clapper_test/clapper_test.ino)、[esp32_serial_test](legacy/esp32_serial_test/esp32_serial_test.ino)、[ws2812b_gpio14_test](legacy/ws2812b_gpio14_test/ws2812b_gpio14_test.ino)）
- [profiles/](profiles/) 與 [results/7828/](results/7828/) — 7828 基準資料與驗證輸出

---

## 韌體建置與分階段驗證（PlatformIO）

若使用本專案 `.venv`：

```powershell
# 1. 重新產生內嵌網頁標頭檔 firmware/src/web_assets.h
.venv\Scripts\python.exe firmware\scripts\build_web_assets.py

# 2. 編譯三個階段的韌體 (D21)
.venv\Scripts\pio.exe run -d firmware -e esp32s3_baseline   # Stage 1: 無網路基準測試
.venv\Scripts\pio.exe run -d firmware -e esp32s3_network    # Stage 2: Wi-Fi + SNTP + LittleFS 日誌
.venv\Scripts\pio.exe run -d firmware -e esp32s3            # Stage 3: 完整 V1.1 含 Web UI

# 燒錄完整版至 ESP32-S3
.venv\Scripts\pio.exe run -d firmware -e esp32s3 -t upload
```

### 預設密碼與實體恢復

- **AP Wi-Fi**：`LED-Clapper-XXXX`，預設密碼 `clapper123`，預設網址 `http://192.168.4.1`
- **管理員密碼**：`clapper-admin`（修改設定與鎖定前須登入；網頁上方會持續顯示警告直到更換預設密碼）
- **實體恢復**：長按 ESP32-S3 `BOOT` 鍵（GPIO0）5 秒可強制重設 Wi-Fi 設定並重新開啟 AP。

---

## 主機端 Python 工具與測試

```powershell
# 安裝或確認環境後執行自動化測試
.venv\Scripts\pytest.exe host/tests -v

# USB 校時與診斷
.venv\Scripts\python.exe host/clapper_cli.py ping --port COM5
.venv\Scripts\python.exe host/clapper_cli.py set-time --port COM5
.venv\Scripts\python.exe host/clapper_cli.py lock --port COM5 on
.venv\Scripts\python.exe host/clapper_cli.py logs --port COM5 --format csv --output device_log.csv

# 故障注入驗證 (D29: +5, +15, +50, -50 ms)
.venv\Scripts\python.exe host/clapper_cli.py test-offset --port COM5 50

# 影片解碼與分段 UTC 重建 (D3, D6, D30)
.venv\Scripts\python.exe host/decode_led.py 1000047828.mp4 results/7828/decoded.csv --profile profiles/7828.json --channel g
.venv\Scripts\python.exe host/reconstruct_utc.py results/7828/decoded.csv results/7828/frame_utc.csv --anchors results/7828/transition_anchors.csv
.venv\Scripts\python.exe host/reconstruct_utc.py decoded.csv frame_utc.csv --events device_log.csv --model free
```

---

## 硬體接線與規格摘要

- **控制器**：ESP32-S3-N16R8，LED 資料腳 `GPIO14`（經 `SN74AHCT125N` 位準轉換與 330 Ω 電阻），硬體時序標記腳 `GPIO15`。
- **燈板預設**：8×8 WS2812B **row-major** 排列（非 serpentine）、綠光、亮度 `16/255`（上限 `64`）、軟體電流上限 `500 mA`、10 Hz（100 ms slot，另支援 5 Hz / 20 Hz）。
- **參考文件**：[ws2812b_wiring.svg](ws2812b_wiring.svg)、[PROCUREMENT.md](PROCUREMENT.md)、[docs/API_AND_SCHEMAS.md](docs/API_AND_SCHEMAS.md)。
