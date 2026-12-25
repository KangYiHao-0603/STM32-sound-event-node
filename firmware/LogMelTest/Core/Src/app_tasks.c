/*
 * 錄音 → VAD → log-Mel → 推論 → 後處理 (流程和參數照原本的 main.c),
 * 再把事件丟給警報 task 和 Wi-Fi task。
 */
#include <math.h>
#include <stdio.h>
#include <string.h>
#include "app_config.h"
#include "app_tasks.h"
#include "dfsdm.h"
#include "usart.h"
#include "Logmel.h"
#include "sound_ai.h"

#if BUZZER_PASSIVE
#include "tim.h"
#endif

#define FS_HZ        16000
#define REC_SAMPLES  FS_HZ
#define N_FRAMES     (1 + (REC_SAMPLES - LM_N_FFT) / LM_HOP)   /* 61 */
#define DMA_LEN      512
#define SKIP_SAMPLES 800
#define GAIN_SHIFT   6
/* 音量閘門 (VAD):1 = 太安靜就不跑模型 (原版);0 = 每一次都推論 */
#define USE_VAD      1
#define VAD_FACTOR   0          /* 門檻 = 開機量的底噪 × 這個倍數;0 = 不量底噪,固定用 VAD_MIN */
#define VAD_MIN      40         /* level 低於這個值 = 太安靜,不跑模型直接印 quiet
                                   (訓練資料最安靜的背景約 48,更安靜時模型會亂猜成敲門) */
#define COOLDOWN_WIN 1            /* 同一類別觸發後,接下來 1 個視窗(約 1.2 秒)不再觸發 */

/* 觸發條件:這一次判斷的最高類別是事件,而且機率 >= ALARM_TH (不看前幾次的平均)
   索引 = model_config.h 的類別編號;0 = background 不觸發
   誤報太多就把那個類別調高,漏判太多就調低 */
//背景 玻璃碎裂 嬰兒哭聲 敲門聲
static const float ALARM_TH[4] = { 2.0f, 0.60f, 0.60f, 0.90f };
/* 觸發的最低音量 (level = 最大聲那 32 ms 的 RMS):小聲的喀一聲常被誤判成敲門或玻璃
   先量真實事件的 level,把門檻設在「真實事件最小值」和「誤判最大值」中間 */
static const uint32_t MIN_LEVEL[4] = { 0, 40, 40, 40 };
/* 要連續幾個視窗 (每個約 1.2 秒) 都判成同一類才響
   glass_break、door_knock 很短 → 1 次就響
   crying_baby 會持續好幾秒,狗叫、說話通常撐不過 2 秒 → 要連續 2 次 */
static const int   NEED_HITS[4] = { 0, 1, 1, 3 };
/* 單次機率超過這個值就直接響,不必等連續 (2.0 = 不使用)
   door_knock:實測真的敲門會連續 2 個視窗,而且至少一次 >= 97%;
              誤判幾乎都是單獨一次、機率 55~89% → 要連續 2 次 >= 0.75,或單次 >= 0.95 */
static const float SINGLE_TH[4] = { 2.0f, 0.5f, 0.90f, 0.93f };

QueueHandle_t alarmQueue;
QueueHandle_t netQueue;
static SemaphoreHandle_t uartMutex;
static volatile uint8_t alarmBusy;

static int32_t dma_buf[DMA_LEN];
static int16_t rec_buf[REC_SAMPLES];
static float   mel_buf[N_FRAMES][LM_N_MELS];
static volatile uint32_t rec_idx, skipped;
static volatile uint8_t  rec_done;
/* 收資料模式 (collect_board_data.py 送 'R'):邊錄邊傳約 3 秒原始 PCM,格式和舊韌體相同
   'PCM3' + 樣本數(uint32) + PCM(int16) ... + 'END!' + 是否溢位(uint32)
   環形緩衝區直接借用 rec_buf 的前 8 x 256 個樣本,不多用 RAM */
#define HALF          (DMA_LEN / 2)       /* 256 樣本 = 16 ms */
#define RING_HALVES   8
#define STREAM_HALVES 188                 /* 188 x 256 = 48128 樣本,約 3 秒 */
#define STREAM_SKIP   4                   /* 開頭丟 64 ms,等濾波器穩定 */
static volatile uint8_t  stream_mode;
static volatile uint32_t ring_w, stream_skip;
static int   cooldown[MC_N_CLASSES], hits[MC_N_CLASSES];

void App_Log(const char *s)
{
    xSemaphoreTake(uartMutex, portMAX_DELAY);
    HAL_UART_Transmit(&huart1, (uint8_t *)s, strlen(s), 200);
    xSemaphoreGive(uartMutex);
}

/* ================= 錄音 ================= */
static void store_half(const int32_t *src)
{
    if (stream_mode) {                  /* 收資料模式:整個半邊轉成 int16 放進 ring */
        if (stream_skip) { stream_skip--; return; }
        int16_t *dst = &rec_buf[(ring_w % RING_HALVES) * HALF];
        for (int i = 0; i < HALF; i++) {
            int32_t v = (src[i] >> 8) >> GAIN_SHIFT;
            if (v >  32767) v =  32767;
            if (v < -32768) v = -32768;
            dst[i] = (int16_t)v;
        }
        ring_w++;
        BaseType_t woken = pdFALSE;
        vTaskNotifyGiveFromISR((TaskHandle_t)aiTaskHandle, &woken);
        portYIELD_FROM_ISR(woken);
        return;
    }
    if (rec_done) return;
    for (int i = 0; i < DMA_LEN / 2 && !rec_done; i++) {
        int32_t v = (src[i] >> 8) >> GAIN_SHIFT;
        if (v >  32767) v =  32767;
        if (v < -32768) v = -32768;
        if (skipped < SKIP_SAMPLES) { skipped++; continue; }
        rec_buf[rec_idx++] = (int16_t)v;
        if (rec_idx >= REC_SAMPLES) rec_done = 1;
    }
    if (rec_done) {                     /* 剛錄滿,叫醒 AI task */
        BaseType_t woken = pdFALSE;
        vTaskNotifyGiveFromISR((TaskHandle_t)aiTaskHandle, &woken);
        portYIELD_FROM_ISR(woken);
    }
}

void HAL_DFSDM_FilterRegConvHalfCpltCallback(DFSDM_Filter_HandleTypeDef *h) { (void)h; store_half(&dma_buf[0]); }
void HAL_DFSDM_FilterRegConvCpltCallback(DFSDM_Filter_HandleTypeDef *h)     { (void)h; store_half(&dma_buf[DMA_LEN / 2]); }

static int record_1s(void)
{
    ulTaskNotifyTake(pdTRUE, 0);        /* 清掉舊通知 */
    rec_idx = 0; skipped = 0; rec_done = 0;
    if (HAL_DFSDM_FilterRegularStart_DMA(&hdfsdm1_filter0, dma_buf, DMA_LEN) != HAL_OK) return -1;
    uint32_t got = ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(2000));   /* 等待時讓出 CPU */
    HAL_DFSDM_FilterRegularStop_DMA(&hdfsdm1_filter0);
    return got ? 0 : -1;
}

/* 收資料模式:佔住 UART,其他 task 的訊息會等傳完才印,不會混進二進位資料 */
static void stream_record(void)
{
    uint32_t n_samples = STREAM_HALVES * HALF, overflow = 0, ring_r = 0;

    xSemaphoreTake(uartMutex, portMAX_DELAY);
    HAL_UART_Transmit(&huart1, (uint8_t *)"PCM3", 4, 100);
    HAL_UART_Transmit(&huart1, (uint8_t *)&n_samples, 4, 100);

    ulTaskNotifyTake(pdTRUE, 0);
    ring_w = 0; stream_skip = STREAM_SKIP; stream_mode = 1;
    if (HAL_DFSDM_FilterRegularStart_DMA(&hdfsdm1_filter0, dma_buf, DMA_LEN) != HAL_OK) overflow = 1;

    while (!overflow && ring_r < STREAM_HALVES) {
        if (ring_w - ring_r >= RING_HALVES) { overflow = 1; break; }   /* 傳得比錄得慢 */
        if (ring_r < ring_w) {
            HAL_UART_Transmit(&huart1, (uint8_t *)&rec_buf[(ring_r % RING_HALVES) * HALF], HALF * 2, 100);
            ring_r++;
        } else if (ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(100)) == 0) {
            overflow = 1;                                             /* DMA 沒在跑 */
        }
    }
    HAL_DFSDM_FilterRegularStop_DMA(&hdfsdm1_filter0);
    stream_mode = 0;

    if (overflow) {                       /* 補齊資料長度,讓電腦端不會卡住等資料 */
        static const int16_t zero[HALF] = {0};
        for (; ring_r < STREAM_HALVES; ring_r++)
            HAL_UART_Transmit(&huart1, (uint8_t *)zero, HALF * 2, 100);
    }
    HAL_UART_Transmit(&huart1, (uint8_t *)"END!", 4, 100);
    HAL_UART_Transmit(&huart1, (uint8_t *)&overflow, 4, 100);
    xSemaphoreGive(uartMutex);
}

/* 電腦送來 'R' 就回傳 1 */
static int collect_requested(void)
{
    __HAL_UART_CLEAR_OREFLAG(&huart1);
    if (__HAL_UART_GET_FLAG(&huart1, UART_FLAG_RXNE))
        return (uint8_t)(huart1.Instance->RDR & 0xFF) == 'R';
    return 0;
}

static uint32_t peak_frame_rms(void)
{
    int64_t sum = 0;
    for (int i = 0; i < REC_SAMPLES; i++) sum += rec_buf[i];
    int32_t dc = (int32_t)(sum / REC_SAMPLES);

    uint64_t best = 0;
    for (int f = 0; f < N_FRAMES; f++) {
        uint64_t e = 0;
        const int16_t *p = &rec_buf[f * LM_HOP];
        for (int i = 0; i < LM_N_FFT; i++) { int32_t v = p[i] - dc; e += (uint64_t)((int64_t)v * v); }
        if (e > best) best = e;
    }
    return (uint32_t)sqrtf((float)best / LM_N_FFT);
}

/* ================= 後處理 ================= */
static void post_process(const float *p, uint32_t level)
{
    /* 找這次機率最高的類別 */
    int best = 0;
    for (int c = 1; c < MC_N_CLASSES; c++) if (p[c] > p[best]) best = c;

    /* 連續判成同一類的次數:這次是它就 +1,不是就歸零 */
    for (int c = 1; c < MC_N_CLASSES; c++)
        hits[c] = (c == best && p[c] >= ALARM_TH[c] && level >= MIN_LEVEL[c]) ? hits[c] + 1 : 0;

    int hit = -1;
    if (best > 0 && cooldown[best] == 0 &&
        (hits[best] >= NEED_HITS[best] ||                        /* 連續夠多次 */
         (hits[best] >= 1 && p[best] >= SINGLE_TH[best]))) {     /* 或單次非常有把握 */
        hit = best;
        hits[best] = 0;                   /* 響過就重新計數 */
    }

    /* 冷卻倒數放在檢查之後、設定之前:COOLDOWN_WIN = N 時,觸發後的 N 個窗口都不會再響
       (原本放在函式開頭先減再檢查,實際只擋 N - 1 個窗口) */
    for (int c = 1; c < MC_N_CLASSES; c++) if (cooldown[c] > 0) cooldown[c]--;

    if (hit > 0) {
        char msg[80];
        snprintf(msg, sizeof(msg), ">>> ALARM: %s (%d%%)\r\n",
                 MC_CLASS_NAMES[hit], (int)(p[hit] * 100 + 0.5f));
        App_Log(msg);
        cooldown[hit] = COOLDOWN_WIN;

        SoundEvent e = { hit, p[hit], xTaskGetTickCount() };
        alarmBusy = 1;
        xQueueSend(alarmQueue, &e, 0);
        xQueueSend(netQueue, &e, 0);
    }
}

/* ================= AITask ================= */
void AITask(void *arg)
{
    (void)arg;
    static char  line[160];
    static float prob[MC_N_CLASSES];
#if USE_VAD
    static const float QUIET_PROB[MC_N_CLASSES] = { 1.0f };
#endif

    logmel_init();
    if (sound_ai_init() != 0) {
        App_Log("[ERROR] sound_ai_init failed\r\n");
        vTaskSuspend(NULL);
    }

#if USE_VAD && (VAD_FACTOR > 0)
    App_Log("Calibrating noise floor... stay quiet for 3 s\r\n");
    uint32_t lv[3];
    for (int k = 0; k < 3; k++) {
        if (record_1s() != 0) { App_Log("[ERROR] DFSDM timeout\r\n"); vTaskSuspend(NULL); }
        lv[k] = peak_frame_rms();
    }
    uint32_t a = lv[0], b = lv[1], c = lv[2];
    uint32_t floor_lv = (a > b) ? ((b > c) ? b : (a > c ? c : a)) : ((a > c) ? a : (b > c ? c : b));
    uint32_t vad_th = floor_lv * VAD_FACTOR;
    if (vad_th < VAD_MIN) vad_th = VAD_MIN;
    snprintf(line, sizeof(line), "Noise floor = %lu, VAD threshold = %lu\r\n",
             (unsigned long)floor_lv, (unsigned long)vad_th);
    App_Log(line);
#elif USE_VAD
    uint32_t vad_th = VAD_MIN;            /* 固定門檻,開機不用等 3 秒量底噪 */
    snprintf(line, sizeof(line), "VAD fixed threshold = %lu\r\n", (unsigned long)vad_th);
    App_Log(line);
#else
    App_Log("VAD off: every window goes through the model\r\n");
#endif


    uint32_t win = 0;
    for (;;) {
        while (alarmBusy) vTaskDelay(pdMS_TO_TICKS(50));   /* 不要錄到自己的蜂鳴器 */

        if (collect_requested()) { stream_record(); continue; }   /* 收訓練資料 */

        /* [診斷] 每 10 個視窗印一次記憶體狀態 */
        if (++win % 10 == 0) {
            snprintf(line, sizeof(line), "[diag] heap min free %u B | ai stack free %lu words\r\n",
                     (unsigned)xPortGetMinimumEverFreeHeapSize(),
                     (unsigned long)uxTaskGetStackHighWaterMark(NULL));
            App_Log(line);
        }

        uint32_t tr = xTaskGetTickCount();
        if (record_1s() != 0) { App_Log("[ERROR] DFSDM timeout\r\n"); continue; }
        tr = xTaskGetTickCount() - tr;

        uint32_t level = peak_frame_rms();   /* 給 VAD 和 MIN_LEVEL 用,也會印出來 */
#if USE_VAD
        if (level < vad_th) {
            snprintf(line, sizeof(line), "level %5lu quiet (rec %lu ms)\r\n",
                     (unsigned long)level, (unsigned long)tr);
            App_Log(line);
            post_process(QUIET_PROB, 0);
            continue;
        }
#endif
        uint32_t t0 = DWT->CYCCNT;

        for (int f = 0; f < N_FRAMES; f++) {
            int s = f * LM_HOP;
            logmel_frame(&rec_buf[s], s ? rec_buf[s - 1] : 0, s == 0, mel_buf[f]);
        }

        uint32_t t1 = DWT->CYCCNT;
        int best = sound_ai_run((const float (*)[MC_N_MELS])mel_buf, prob);
        uint32_t t2 = DWT->CYCCNT;
        if (best < 0) { App_Log("[ERROR] inference failed\r\n"); continue; }

        snprintf(line, sizeof(line), "level %5lu -> %s (%d%%) | rec %lu ms, logmel %lu ms, infer %lu ms\r\n",
                 (unsigned long)level, MC_CLASS_NAMES[best], (int)(prob[best] * 100 + 0.5f),
                 (unsigned long)tr, (unsigned long)((t1 - t0) / 80000), (unsigned long)((t2 - t1) / 80000));
        App_Log(line);
        post_process(prob, level);
    }
}

/* ================= AlarmTask ================= */
static void buzzer(int on)
{
#if BUZZER_PASSIVE
    __HAL_TIM_SET_COMPARE(&htim3, TIM_CHANNEL_3, on ? 185 : 0);
#else
    HAL_GPIO_WritePin(BUZZER_PORT, BUZZER_PIN,
                      (on != BUZZER_ACTIVE_LOW) ? GPIO_PIN_SET : GPIO_PIN_RESET);
#endif
}

void AlarmTask(void *arg)
{
    (void)arg;
    SoundEvent e;

    /* 開機自我測試:警報燈和蜂鳴器各動作 0.5 秒,用來確認接線 */
    App_Log("[self-test] alarm LED (D2) on\r\n");
    HAL_GPIO_WritePin(LED_ALARM_PORT, LED_ALARM_PIN, GPIO_PIN_SET);
    vTaskDelay(pdMS_TO_TICKS(500));
    HAL_GPIO_WritePin(LED_ALARM_PORT, LED_ALARM_PIN, GPIO_PIN_RESET);
    App_Log("[self-test] buzzer (D3) on\r\n");
    buzzer(1);
    vTaskDelay(pdMS_TO_TICKS(500));
    buzzer(0);

    for (;;) {
        xQueueReceive(alarmQueue, &e, portMAX_DELAY);

        int times = 2, half_ms = 150;                       /* door_knock */
        if (e.cls == 1)      { times = 10; half_ms = 100; } /* glass_break */
        else if (e.cls == 2) { times = 3;  half_ms = 500; } /* crying_baby */

        for (int i = 0; i < times; i++) {
            HAL_GPIO_WritePin(LED_ALARM_PORT, LED_ALARM_PIN, GPIO_PIN_SET);
            buzzer(1);
            vTaskDelay(pdMS_TO_TICKS(half_ms));
            HAL_GPIO_WritePin(LED_ALARM_PORT, LED_ALARM_PIN, GPIO_PIN_RESET);
            buzzer(0);
            vTaskDelay(pdMS_TO_TICKS(half_ms));
        }
        if (uxQueueMessagesWaiting(alarmQueue) == 0) alarmBusy = 0;
    }
}

/* ================= 建立 queue / mutex ================= */
/* task 本身由 CubeMX 建立;這個函式必須在 task 開始執行前呼叫 */
void App_TasksCreate(void)
{
#if BUZZER_PASSIVE
    HAL_TIM_PWM_Start(&htim3, TIM_CHANNEL_3);
#endif
    buzzer(0);

    uartMutex  = xSemaphoreCreateMutex();
    alarmQueue = xQueueCreate(4, sizeof(SoundEvent));
    netQueue   = xQueueCreate(8, sizeof(SoundEvent));
    configASSERT(uartMutex && alarmQueue && netQueue);
}
