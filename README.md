# CTK-TIME｜LED 時間碼與逐影格 UTC

CTK-TIME 以 ESP32-S3 和 8×8 WS2812B 燈板在畫面中提供 UTC 時間碼。後處理將影片的 PTS（呈現時間戳）映射到 UTC。每台相機各自擬合，再以影格 UTC 對齊其他相機與具 UTC 時間戳的航儀資料。

## 硬體測試

ESP32-S3 使用 GPIO14 驅動 64 顆 WS2812B，Arduino 測試 sketch 使用 Adafruit NeoPixel。接線與電源配置見[接線圖](ws2812b_wiring.svg)和[採購清單](PROCUREMENT.md)。可用[單顆測試](ws2812b_gpio14_test/ws2812b_gpio14_test.ino)依序確認 RGB，再用 [ESP32 串列測試](esp32_serial_test/esp32_serial_test.ino)確認序列輸出。

## ESP32-S3 韌體

[CTK-TIME v0.1](clapper_test/clapper_test.ino) 使用 SNTP 校時。首次同步之前燈板維持熄滅，校時後依 UTC 的 100 ms 刻度更新，並以 115200 baud 輸出時間碼、序號、LED 更新耗時及上次同步時間。

在 Arduino IDE 選擇 ESP32S3 Dev Module，安裝 ESP32 開發板套件與 Adafruit NeoPixel。將 `clapper_test/wifi_config.example.h` 複製成同目錄的 `wifi_config.h`，填入本機 Wi-Fi 設定後編譯及燒錄。`wifi_config.h` 已由 Git 忽略。

燈板以 row-major 排列，從視覺方位的左上到右下對應封包的最高位到最低位。綠燈亮代表 1。64 位元依序為 44 位元 Unix UTC 毫秒、12 位元循環計數器、8 位元 CRC。CRC 對前七個 big-endian 位元組計算，使用多項式 `0x07`、初值 `0x00`、MSB first，且無反射與最終 XOR。

## 影片解碼

解碼器需要 Python 3.11 以上、OpenCV、NumPy，以及 PATH 上的 `ffprobe`。自由速率 UTC 重建另需 SciPy。

```powershell
python -m pip install opencv-python numpy scipy
New-Item -ItemType Directory -Force results/7828 | Out-Null
python decode_led.py 1000047828.mp4 results/7828/decoded.csv --profile profiles/7828.json
python reconstruct_utc.py results/7828/decoded.csv results/7828/frame_utc.csv --anchors results/7828/transition_anchors.csv
python reconstruct_utc.py results/7828/decoded.csv results/7828/frame_utc_free.csv --model free
```

[7828 取像設定](profiles/7828.json)記錄第一張板面可讀影格、參考影格、四角 LED 中心（依左上、右上、右下、左下排序）與鄰近靜態特徵的追蹤區域。其他影片需提供各自的取像設定。解碼器使用光流追蹤與透視校正，逐影格從亮度分組讀取 64 個位元。CRC 通過時輸出封包的 `raw_utc_ms`、`counter`，並將 `led_utc` 向下對齊至 100 ms 刻度，供切換邊界重建使用。

## 逐影格重建

使用 Python 3.11 以上版本。先由影片逐影格解碼並驗證 CRC，再匯出 CSV。每張影格都要有一列，包含 CRC 失敗與燈板出畫的影格。PTS 取自影片時間戳，保留原有起點與每張影格的時間差。

```csv
frame,pts_s,decode_status,led_utc
0,0.018000,out_of_frame,
1,0.051245,ok,2026-11-27T08:09:28.900Z
2,0.084490,crc_fail,
3,0.117735,ok,2026-11-27T08:09:29.000Z
```

`ok` 代表通過 CRC，這類影格需填入完整 UTC 日期與時間，並落在 100 ms 刻度上。其他狀態保留於輸出，時間碼欄可留白。以上列為格式示例。

```powershell
python reconstruct_utc.py decoded_frames.csv frame_utc.csv --anchors transition_anchors.csv
```

每次時間碼前進一個刻度時，用舊碼最後一張有效影格與新碼第一張有效影格夾住切換時刻。中間的 CRC 失敗影格會使區間變寬。若跳過整個時間碼，該對影格不形成約束。

對於每次切換，模型要求 `a + b * P_old <= T_transition <= a + b * P_new`。預設固定速率 `b = 1`，取全部偏移可行區間的交集，以中點作估計。要讓速率隨資料調整，可安裝 SciPy 並在命令末尾加上 `--model free`。自由速率模型用線性規劃找出可行速率與逐影格時間上下界，點估計採可行速率區間中點及該速率下的偏移中點。至少需要兩個分離的切換區間來約束自由速率。偵測到 UTC 倒退或約束無解時，工具會報錯。遇到重新校時或 PTS 不連續時，依錄影事件切段後各自擬合。

輸出包含 `utc_estimate`、`utc_lower`、`utc_upper` 與 `extrapolated`。第一組切換的左端與最後一組切換的右端之間為約束涵蓋範圍。範圍外的影格標為外推，範圍內 CRC 失敗的影格仍可由 PTS 估算。切換 CSV 保留新舊影格、PTS、切換 UTC 與區間寬度。

## 7828 原型紀錄

對話記錄的基準為快門 **1/240 s**、LED 更新 **10 Hz**。以 7828 原片重新執行上列流程後，591 張影格中有 43 張燈板出畫、31 張 CRC 失敗、517 張解碼成功。有效取像解碼率為 94.34%。183 組時間碼連續讀出，計數器從 787 到 969，形成 182 次切換。兩種模型均重建 591 張影格，其中 44 張標為外推。在約束涵蓋範圍內，固定速率的可行區間寬 4.067 ms，自由速率最大寬 6.998 ms。

這些寬度量化模型中各次切換共同約束出的範圍。絕對 UTC 誤差另受 ESP32 SNTP 校時、LED 發光延遲、曝光與 rolling shutter，以及相機 PTS 與實際曝光時刻的偏移影響。CamTestKit 畫面時鐘可作輔助比對，原分析也記錄了 Windows 校時狀態與其不確定度。長錄影需檢查時鐘速率變化和重新校時事件。

重跑結果收錄於 [results/7828](results/7828)。輸入 `1000047828.mp4` 的 SHA-256 為 `cca5ad2c086e29effa13e52828d69837e5602e8fce5ea5b0f0a02cbafb2609aa`。原片需自行放入工作目錄。解碼 CLI 整理自對話中的分析片段，韌體取自 Arduino IDE 留存的 v0.1 草稿。
