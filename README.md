# 聲音事件感知智慧家庭節點

電工實驗（嵌入式系統）期末專題　康逸豪（R14525049）、汪伯翰（R13631051）

在 STM32 B-L475E-IOT01A 上即時辨識**玻璃破裂、嬰兒哭聲、敲門聲**：板上 MEMS 麥克風收音，以 CMSIS-DSP 算出 log-Mel 頻譜，交給 int8 量化的 CNN 推論。FreeRTOS 以 3 個 task 分工，偵測到事件時驅動 LED 與蜂鳴器，並透過 ISM43362 Wi-Fi 以自行組裝的 MQTT 封包回報筆電上的 Mosquitto 與 Node-RED 儀表板。

- ESC-50 測試集 int8 準確率 90.7%，板子實機測試 88.6%
- 每秒：log-Mel 77 ms、CNN 推論 136 ms；權重 32.5 KB（Flash）、運算暫存 18.9 KB（SRAM2）

- 期末報告：[report/期末報告.pdf](report/期末報告.pdf)
- 期末簡報：[report/期末簡報.pdf](report/期末簡報.pdf)
- Demo 影片：https://youtu.be/MBO7AWsZHJM

## 資料夾

| 路徑 | 內容 |
| --- | --- |
| `firmware/LogMelTest/` | STM32CubeIDE 專案（FreeRTOS、log-Mel、X-CUBE-AI 模型、Wi-Fi/MQTT） |
| `training/` | 模型訓練與資料收集腳本 |
| `training/model/` | 最終模型 `sound_cnn_int8.tflite`、`model_config.h`、訓練報告與混淆矩陣 |
| `gateway/flows.json` | Node-RED 流程（匯入後儀表板在 `/dashboard/sound`） |
| `report/` | 期末報告與期末簡報 |

## 主要程式

| 檔案 | 說明 |
| --- | --- |
| `firmware/LogMelTest/Core/Src/app_tasks.c` | aiTask（收音、推論、後處理）與 alarmTask |
| `firmware/LogMelTest/Core/Src/Logmel.c` | 預強調、分幀、Hamming、FFT、Mel 濾波、log |
| `firmware/LogMelTest/Core/Src/sound_ai.c` | 正規化、int8 量化、呼叫 X-CUBE-AI 推論 |
| `firmware/LogMelTest/Core/Src/wifi_task.c` | Wi-Fi 連線與 MQTT 封包（CONNECT、SUBSCRIBE、PUBLISH） |
| `firmware/LogMelTest/Core/Inc/app_config.h` | Wi-Fi、broker IP、MQTT topic、腳位設定 |
| `training/train_sound_cnn_v4.py` | 訓練最終模型（Colab），輸出 tflite 與 model_config.h；`training/model/` 即由此腳本產生 |
| `training/collect_board_data.py` | 經 UART 收集板子錄音 |

> 開發過程中另有一版實驗用的 `train_sound_cnn_v5.py`（調整資料增強參數），最終未採用，已從本 repository 移除。

## 使用方式

1. **設定 Wi-Fi**：在 `firmware/LogMelTest/Core/Inc/app_config.h` 填入 `WIFI_SSID`、`WIFI_PASSWORD`（ISM43362 只支援 2.4 GHz），並把 `BROKER_IP` 改成筆電的 IP。
2. **燒錄**：以 STM32CubeIDE 開啟 `firmware/LogMelTest`，Build 後燒錄。上電即自動執行、自動連網。
3. **閘道**：筆電安裝 Mosquitto（port 1883）與 Node-RED + `@flowfuse/node-red-dashboard`，匯入 `gateway/flows.json`。
4. **查看輸出**：Tera Term 開啟 ST-LINK 的 COM port，921600 baud、8N1。

## 硬體接線

| 腳位 | 元件 |
| --- | --- |
| D2（PD14） | 警報 LED |
| D3（PB0） | 有源蜂鳴器模組（低電位觸發） |
| D4（PA3） | 狀態 LED（MQTT 連上時亮） |
| D5（PB4） | 遠端燈（儀表板控制） |

## 參考

- K. J. Piczak, "ESC: Dataset for Environmental Sound Classification," ACM Multimedia 2015.
- STMicroelectronics, X-CUBE-AI；ARM CMSIS-DSP；FreeRTOS；MQTT 3.1.1（OASIS）。
