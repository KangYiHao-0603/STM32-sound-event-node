/*
 * wifi_task.c — Wi-Fi ＋ MQTT 通訊 task
 *
 *   ISM43362 Wi-Fi 模組（透過 SPI3）只提供 TCP 收發，
 *   MQTT 3.1.1 的封包（CONNECT / SUBSCRIBE / PUBLISH）由本檔自己組，全部使用 QoS 0。
 *
 *   發布：iot/sound/event（事件）、iot/sound/status（online / alive）、home/light/state（燈號）
 *   訂閱：home/light/set（儀表板開關燈：on / off / toggle）
 *
 *   MQTT 的 2 byte 數字一律「高位元組在前」（big-endian）；
 *   STM32 是 little-endian，所以不能直接 memcpy 數字，要用 >> 8、& 0xFF 拆開。
 */
#include <stdio.h>             /* snprintf：組 JSON 字串 */
#include <string.h>            /* strlen、memcpy、memcmp */
#include "app_config.h"        /* Wi-Fi 帳密、broker IP、topic 名稱、LED 腳位 */
#include "app_tasks.h"         /* SoundEvent 結構、netQueue、App_Log */
#include "wifi.h"            /* ST es_wifi 驅動 */
#include "model_config.h"    /* MC_CLASS_NAMES */

#define SOCK          0       /* 使用 Wi-Fi 模組的第 0 個 socket（模組最多同時 4 個連線） */
#define IO_TIMEOUT    5000    /* 送資料、等 CONNACK / SUBACK 最多等 5000 ms */
#define POLL_MS       50      /* 每次向 Wi-Fi 模組問「有沒有收到資料」最多等多久 */
#define HEARTBEAT_MS  10000   /* 閒置時多久送一次 alive (也當作 MQTT keepalive) */
#define MAX_RX_ERR    3       /* 連續收資料失敗幾次才判定斷線 */

void SPI_WIFI_ISR(void);      /* es_wifi_io.c 提供：Wi-Fi 模組說「資料準備好了」時要呼叫 */

/* SPI3 由 CubeMX 初始化 (hspi3),SPI3_IRQHandler 由 CubeMX 產生在 stm32l4xx_it.c */
/* PE1 (DATARDY) 的 EXTI1_IRQHandler 在 stm32l4xx_it.c 的 USER CODE 1,最後會呼叫這裡 */
void HAL_GPIO_EXTI_Callback(uint16_t pin)      /* HAL 的外部中斷回呼：任何 EXTI 腳位觸發都會進來 */
{
    if (pin == GPIO_PIN_1) SPI_WIFI_ISR();      /* PE1 = DATARDY */
}

/* ================= 儀表板控制的燈 ================= */
static int lightOn;           /* 目前燈的狀態：1 = 亮、0 = 滅 */
static int lightChanged;      /* 1 = 狀態有變,要回報給儀表板 */

static void lightSet(int on)                   /* 開或關 D5 的燈，並標記要回報 */
{
    lightOn = on;                              /* 記住新狀態 */
    HAL_GPIO_WritePin(LED_LIGHT_PORT, LED_LIGHT_PIN, on ? GPIO_PIN_SET : GPIO_PIN_RESET);  /* 實際輸出到 GPIO */
    lightChanged = 1;                          /* 通知 WifiTask 主迴圈：要發布 home/light/state */
}

/* ================= 最小 MQTT 3.1.1 (QoS 0) ================= */
static int tcpSend(uint8_t *buf, uint16_t len) /* 用 TCP 送出 len 個 byte；成功回傳 0 */
{
    uint16_t sent = 0;                         /* 模組實際送出的 byte 數 */
    if (WIFI_SendData(SOCK, buf, len, &sent, IO_TIMEOUT) != WIFI_STATUS_OK) return -1;  /* 驅動回報失敗 */
    return (sent == len) ? 0 : -1;             /* 全部送出才算成功 */
}

static uint16_t putStr(uint8_t *p, const char *s)  /* 寫入 MQTT 字串：2 byte 長度 ＋ 內容 */
{
    uint16_t n = (uint16_t)strlen(s);          /* 字串長度（不含結尾的 '\0'） */
    p[0] = n >> 8;                             /* 長度的高位元組放前面（big-endian） */
    p[1] = n & 0xFF;                           /* 長度的低位元組放後面 */
    memcpy(p + 2, s, n);                       /* 接著放字串內容，不放 '\0' */
    return n + 2;                              /* 回傳總共寫了幾個 byte，讓呼叫端往後推 */
}

static int mqttConnect(void)                   /* 送 CONNECT 登入 broker，等 CONNACK；成功回傳 0 */
{
    uint8_t pkt[64];                           /*.封包緩衝區64 bytes，CONNECT 約 30 byte */
    uint16_t i = 2;                            /* 先空出 pkt[0]、pkt[1] 給固定標頭，最後再填 */

    i += putStr(&pkt[i], "MQTT");              /* 可變標頭：協定名稱 00 04 'M' 'Q' 'T' 'T' */
    pkt[i++] = 4;                 /* protocol level 3.1.1 */
    pkt[i++] = 0x02;              /* clean session */
    pkt[i++] = 0; pkt[i++] = 60;  /* keepalive 60 s */
    i += putStr(&pkt[i], MQTT_CLIENT_ID);      /* payload：client ID（沒有帳號密碼） */
    pkt[0] = 0x10;                             /* 固定標頭第 1 byte：類型 1（CONNECT）<< 4 */
    pkt[1] = (uint8_t)(i - 2);                 /* 剩餘長度 = 總長度 − 固定標頭 2 byte（< 128，1 byte 就夠） */
    if (tcpSend(pkt, i) != 0) return -1;       /* 送出 CONNECT */

    uint8_t  ack[4];                           /* CONNACK 固定 4 byte：20 02 旗標 回應碼 */
    uint16_t got = 0;                          /* 實際收到的 byte 數 */
    if (WIFI_ReceiveData(SOCK, ack, sizeof(ack), &got, IO_TIMEOUT) != WIFI_STATUS_OK) return -1;  /* 等 broker 回覆 */
    return (got == 4 && ack[0] == 0x20 && ack[3] == 0x00) ? 0 : -1;  /* 是 CONNACK（0x20）且回應碼 0 = 接受 */
}

/* SUBSCRIBE (QoS 0),等 SUBACK */
static int mqttSubscribe(const char *topic)
{
    uint8_t  pkt[64];                          /* 封包緩衝區 */
    uint16_t i = 2;                            /* 一樣先空出固定標頭 */

    pkt[i++] = 0x00; pkt[i++] = 0x01;   /* packet id = 1 */
    i += putStr(&pkt[i], topic);               /* payload：要訂閱的 topic（2 byte 長度 ＋ 字串） */
    pkt[i++] = 0x00;                    /* 要求 QoS 0 */
    pkt[0] = 0x82;                             /* 類型 8（SUBSCRIBE）<< 4，旗標規定必須是 0010 */
    pkt[1] = (uint8_t)(i - 2);                 /* 剩餘長度 */
    if (tcpSend(pkt, i) != 0) return -1;       /* 送出 SUBSCRIBE */

    uint8_t  ack[5];                           /* SUBACK 5 byte：90 03 packet id(2) 回應碼 */
    uint16_t got = 0;                          /* 實際收到的 byte 數 */
    if (WIFI_ReceiveData(SOCK, ack, sizeof(ack), &got, IO_TIMEOUT) != WIFI_STATUS_OK) return -1;  /* 等 broker 回覆 */
    return (got == 5 && ack[0] == 0x90 && ack[4] != 0x80) ? 0 : -1;   /* 0x80 = 訂閱被拒 */
}

static int mqttPublish(const char *topic, const char *msg)  /* 送 PUBLISH（QoS 0，broker 不回覆）；成功回傳 0 */
{
    uint8_t  pkt[160];                         /* 封包緩衝區：事件 JSON 約 50 byte，夠用 */
    size_t   tl = strlen(topic), ml = strlen(msg);  /* topic 長度、payload 長度 */
    size_t   rem = 2 + tl + ml;                /* 剩餘長度 = topic 長度欄位 2 ＋ topic ＋ payload */
    uint16_t i = 0;                            /* PUBLISH 長度事先算得出來，直接從頭填 */

    if (rem + 3 > sizeof(pkt)) return -1;      /* 加上固定標頭最多 3 byte，放不下就不送 */
    pkt[i++] = 0x30;                           /* 類型 3（PUBLISH）<< 4，旗標 0 = QoS 0、不保留 */
    if (rem < 128) {                           /* 剩餘長度 < 128：可變長度編碼只要 1 byte */
        pkt[i++] = (uint8_t)rem;               /* 直接放數值，bit 7 = 0 表示結束 */
    } else {                                   /* 128 以上要 2 byte（低位 7 bit 在前） */
        pkt[i++] = (uint8_t)((rem % 128) | 0x80);  /* 第 1 byte：低 7 bit，bit 7 = 1 表示「後面還有」 */
        pkt[i++] = (uint8_t)(rem / 128);       /* 第 2 byte：剩下的高位部分 */
    }
    i += putStr(&pkt[i], topic);               /* 可變標頭：topic（QoS 0 沒有 packet id） */
    memcpy(&pkt[i], msg, ml);                  /* payload：直接放內容，不加長度 */
    return tcpSend(pkt, (uint16_t)(i + ml));   /* 送出整個封包 */
}

/* 收到的 payload 是不是 on / off */
static int payloadIs(const uint8_t *p, uint16_t n, const char *word)
{
    size_t wl = strlen(word);                  /* 要比對的字的長度 */
    return n == wl && memcmp(p, word, wl) == 0;  /* 長度一樣且每個 byte 都相同（payload 沒有 '\0'，不能用 strcmp） */
}

/* 解析收到的資料:裡面可能有一個或多個 MQTT 封包,只處理燈的 PUBLISH */
static void handleIncoming(const uint8_t *buf, uint16_t n)
{
    uint16_t i = 0;                            /* 目前封包的開頭位置 */
    while (i + 2 <= n) {                       /* 至少還有固定標頭的 2 byte 才繼續 */
        uint8_t  type = buf[i] >> 4;           /* 高 4 bit = 封包類型（3 = PUBLISH） */
        uint8_t  qos  = (buf[i] >> 1) & 0x03;  /* PUBLISH 的 bit 2～1 = QoS */
        uint32_t rem = 0, mul = 1;             /* 剩餘長度、目前這個 byte 的權重（1、128、128²…） */
        uint16_t j = i + 1;                    /* 從第 2 個 byte 開始讀剩餘長度 */
        do {                                  /* remaining length (可變長度) */
            if (j >= n) return;                /* 資料在長度欄位中間就斷了，放棄 */
            rem += (buf[j] & 0x7F) * mul;      /* 取低 7 bit，乘上權重加進去 */
            mul *= 128;                        /* 下一個 byte 的權重是 128 倍 */
        } while (buf[j++] & 0x80);             /* bit 7 = 1 表示後面還有長度 byte */
        if (j + rem > n) return;              /* 封包不完整,丟掉 */

        if (type == 3 && rem >= 2) {          /* PUBLISH */
            uint16_t tl = (uint16_t)((buf[j] << 8) | buf[j + 1]);  /* topic 長度：高位元組在前，組回 16 bit */
            uint16_t k  = j + 2 + tl;          /* payload 開頭 */
            if (qos > 0) k += 2;              /* 跳過 packet id */
            if (k <= j + rem) {                /* payload 開頭沒有超出這個封包才處理 */
                const uint8_t *topic = &buf[j + 2];   /* topic 內容的起點 */
                const uint8_t *pl = &buf[k];          /* payload 的起點 */
                uint16_t pn = (uint16_t)(j + rem - k);  /* payload 長度 = 封包結尾 − payload 開頭 */
                if (tl == strlen(TOPIC_LIGHT_SET) && memcmp(topic, TOPIC_LIGHT_SET, tl) == 0) {  /* 是開關燈的 topic */
                    if (payloadIs(pl, pn, "on") || payloadIs(pl, pn, "1")) lightSet(1);          /* 開燈 */
                    else if (payloadIs(pl, pn, "off") || payloadIs(pl, pn, "0")) lightSet(0);    /* 關燈 */
                    else if (payloadIs(pl, pn, "toggle")) lightSet(!lightOn);                    /* 切換 */
                }
            }
        }
        i = (uint16_t)(j + rem);               /* 跳到下一個封包的開頭（TCP 可能把多個封包黏在一起） */
    }
}

static void statusLed(int on)                  /* D4 狀態燈：亮 = MQTT 已連上 */
{
    HAL_GPIO_WritePin(LED_STATUS_PORT, LED_STATUS_PIN, on ? GPIO_PIN_SET : GPIO_PIN_RESET);  /* 輸出到 GPIO */
}

static int linkUp(void)                        /* 從連 Wi-Fi 到訂閱完成，全部成功回傳 0 */
{
    static const uint8_t ip[4] = BROKER_IP;    /* 筆電（broker）的 IP，寫在 app_config.h */
    uint8_t addr[4];                           /* 驅動的參數不是 const，複製一份給它 */
    memcpy(addr, ip, sizeof(addr));            /* 複製 4 byte 的 IP */

    if (WIFI_Connect(WIFI_SSID, WIFI_PASSWORD, WIFI_ECN_WPA2_PSK) != WIFI_STATUS_OK) return -1;  /* 1. 連上 Wi-Fi（WPA2） */
    if (WIFI_OpenClientConnection(SOCK, WIFI_TCP_PROTOCOL, "mqtt",
                                  addr, BROKER_PORT, 0) != WIFI_STATUS_OK) return -1;  /* 2. 建立 TCP 連線到 broker:1883 */
    if (mqttConnect() != 0) return -1;         /* 3. MQTT 登入 */
    return mqttSubscribe(TOPIC_LIGHT_SET);     /* 4. 訂閱開關燈的 topic */
}

static void linkDown(void)                     /* 斷線後清乾淨，下次重新連 */
{
    WIFI_CloseClientConnection(SOCK);          /* 關閉 TCP 連線 */
    WIFI_Disconnect();                         /* 離開 Wi-Fi 網路 */
}

/* ================= WifiTask ================= */
/* 所有 WIFI_* 只在這個 task 呼叫,所以不需要 mutex
   每一輪:送出待傳的事件 → 看有沒有收到指令 → 需要時回報燈號 / 送心跳 */
void WifiTask(void *arg)
{
    (void)arg;                                 /* 沒用到參數，避免編譯警告 */
    int connected = 0, rxErr = 0;              /* 是否已連上 MQTT、連續收資料失敗次數 */
    TickType_t lastTx = 0;                     /* 最後一次送出資料的時間（判斷要不要送心跳） */

    lightSet(0);                               /* 開機先把燈關掉 */
    while (WIFI_Init() != WIFI_STATUS_OK) vTaskDelay(pdMS_TO_TICKS(2000));  /* 初始化 Wi-Fi 模組，失敗就每 2 秒重試 */

    for (;;) {                                 /* task 的主迴圈，永不結束 */
        if (!connected) {                      /* ---- 還沒連上：先建立連線 ---- */
            statusLed(0);                      /* 狀態燈熄滅 */
            if (linkUp() != 0) {               /* 連線失敗 */
                App_Log("[wifi] connect failed, retry\r\n");  /* 經 UART 印訊息（有 mutex 保護） */
                linkDown();                    /* 清掉做到一半的連線 */
                vTaskDelay(pdMS_TO_TICKS(3000));  /* 等 3 秒再試，期間讓出 CPU */
                continue;                      /* 回到迴圈開頭重試 */
            }
            connected = 1; rxErr = 0;          /* 連線成功，失敗次數歸零 */
            statusLed(1);                      /* 狀態燈亮起 */
            App_Log("[wifi] mqtt connected, subscribed " TOPIC_LIGHT_SET "\r\n");  /* 印出已訂閱 */
            if (mqttPublish(TOPIC_STATUS, "online") != 0) connected = 0;  /* 告訴儀表板「上線了」，失敗就當斷線 */
            lightChanged = 1;                 /* 連線後回報目前燈號,讓儀表板同步 */
            lastTx = xTaskGetTickCount();      /* 記錄送出時間 */
            continue;                          /* 回到迴圈開頭，進入正常流程 */
        }

        /* 1. 送出事件 (先 peek,送成功才移除,斷線時事件不會不見) */
        SoundEvent e;                          /* 從 queue 取出的事件：類別、機率、時間 */
        if (xQueuePeek(netQueue, &e, 0) == pdTRUE) {   /* 偷看 queue 最前面有沒有事件（不移除、不等待） */
            char json[96];                     /* 事件的 JSON 字串 */
            /* score 用整數百分比,避免要開 printf float */
            snprintf(json, sizeof(json), "{\"event\":\"%s\",\"score\":%d,\"ms\":%lu}",
                     MC_CLASS_NAMES[e.cls], (int)(e.score * 100.0f),
                     (unsigned long)(e.tick * portTICK_PERIOD_MS));   /* 例：{"event":"glass_break","score":87,"ms":12345} */
            if (mqttPublish(TOPIC_EVENT, json) == 0) { xQueueReceive(netQueue, &e, 0); lastTx = xTaskGetTickCount(); }  /* 送成功才從 queue 移除 */
            else connected = 0;                /* 送失敗：當作斷線，事件留在 queue 等重連後再送 */
        }

        /* 2. 收儀表板送來的指令 */
        if (connected) {
            uint8_t  rx[128];                  /* 接收緩衝區 */
            uint16_t got = 0;                  /* 收到的 byte 數 */
            if (WIFI_ReceiveData(SOCK, rx, sizeof(rx), &got, POLL_MS) == WIFI_STATUS_OK) {  /* 最多等 50 ms */
                rxErr = 0;                     /* 收資料正常，失敗次數歸零 */
                if (got) handleIncoming(rx, got);  /* 有收到資料才解析（got = 0 代表這段時間沒有資料） */
            } else if (++rxErr >= MAX_RX_ERR) {    /* 收資料失敗，累計次數 */
                connected = 0;                 /* 連續失敗 3 次判定斷線 */
            }
        }

        /* 3. 燈號有變就回報 */
        if (connected && lightChanged) {
            if (mqttPublish(TOPIC_LIGHT_STATE, lightOn ? "on" : "off") == 0) {  /* 發布目前燈號 */
                lightChanged = 0;              /* 回報完成，清除標記 */
                lastTx = xTaskGetTickCount();  /* 記錄送出時間 */
                App_Log(lightOn ? "[wifi] light on\r\n" : "[wifi] light off\r\n");  /* 經 UART 印出燈號 */
            } else connected = 0;              /* 送失敗當作斷線，lightChanged 保留，重連後再報 */
        }

        /* 4. 閒置太久送心跳 */
        if (connected && xTaskGetTickCount() - lastTx >= pdMS_TO_TICKS(HEARTBEAT_MS)) {  /* 超過 10 秒沒送任何東西 */
            if (mqttPublish(TOPIC_STATUS, "alive") == 0) lastTx = xTaskGetTickCount();  /* 送 alive，讓 broker 和儀表板知道板子還在 */
            else connected = 0;                /* 送失敗當作斷線 */
        }

        if (!connected) { App_Log("[wifi] disconnected\r\n"); linkDown(); }  /* 這一輪發現斷線：印訊息並清掉連線，下一輪重連 */
        vTaskDelay(pdMS_TO_TICKS(50));         /* 休息 50 ms 讓出 CPU 給其他 task */
    }
}
