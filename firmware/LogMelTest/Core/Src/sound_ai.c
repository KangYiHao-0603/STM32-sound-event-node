/*
 * sound_ai.c — 正規化 → 量化成 int8 → 執行推論 → 把輸出換算成機率
 * 每一步都和 train_sound_cnn.py 裡訓練時的處理完全相同
 *
 * 正規化有兩種,由 model_config.h 決定:
 *   有定義 MC_GLOBAL_MEAN : x = (logmel - MC_GLOBAL_MEAN) / MC_GLOBAL_STD   (固定平均,保留音量資訊)
 *   沒有定義              : x = (logmel - 這一段的平均) / MC_GLOBAL_STD     (舊模型)
 * 新的 model_config.h 由訓練腳本產生,換模型時會自動切換,不用改這個檔案。
 */
#include "sound_ai.h"
#include "main.h"          /* HAL：開 CRC 時脈用 */
#include "network.h"
#include "network_data.h"
#include <math.h>

static ai_handle network = AI_HANDLE_NULL;
static ai_buffer *ai_in, *ai_out;
/* 推論時的暫存記憶體；輸入資料也放在這塊裡面。放在 RAM2 (32 KB),主 RAM 留給 FreeRTOS */
AI_ALIGNED(32) __attribute__((section(".ram2"))) static ai_u8 activations[AI_NETWORK_DATA_ACTIVATIONS_SIZE];

int sound_ai_init(void)
{
    __HAL_RCC_CRC_CLK_ENABLE();   /* ST 的 AI 執行函式庫要求 CRC 周邊開著 */
    const ai_handle acts[] = { activations };
    ai_error err = ai_network_create_and_init(&network, acts, NULL);
    if (err.type != AI_ERROR_NONE) return -1;
    ai_in  = ai_network_inputs_get(network, NULL);
    ai_out = ai_network_outputs_get(network, NULL);
    return (ai_in && ai_out) ? 0 : -1;
}

int sound_ai_run(const float logmel[MC_N_FRAMES][MC_N_MELS], float prob[MC_N_CLASSES])
{
    const int N = MC_N_FRAMES * MC_N_MELS;               /* 2440 */
    const float *x = &logmel[0][0];

    /* 1. 決定要減掉的平均 */
#ifdef MC_GLOBAL_MEAN
    const float mean = MC_GLOBAL_MEAN;                   /* 訓練集的固定平均:大聲小聲不再一樣 */
#else
    float sum = 0.0f;                                    /* 舊模型:這一段自己的平均 */
    for (int i = 0; i < N; i++) sum += x[i];
    const float mean = sum / N;
#endif

    /* 2+3. 正規化 (v - mean) / STD，再量化 q = round(x / SCALE) + ZP
            兩個除法合併成一個乘法：k = 1 / (STD * SCALE) */
    const float k = 1.0f / (MC_GLOBAL_STD * MC_IN_SCALE);
    int8_t *in = (int8_t *)ai_in[0].data;                /* 輸入緩衝區（在 activations 裡） */
    for (int i = 0; i < N; i++) {
        int32_t q = (int32_t)lroundf((x[i] - mean) * k) + MC_IN_ZP;
        if (q >  127) q =  127;                           /* 超出 int8 範圍就夾住 */
        if (q < -128) q = -128;
        in[i] = (int8_t)q;
    }

    /* 4. 推論 */
    if (ai_network_run(network, ai_in, ai_out) != 1) return -1;

    /* 5. 輸出反量化：機率 = (q - ZP) * SCALE */
    const int8_t *out = (const int8_t *)ai_out[0].data;
    int best = 0;
    for (int c = 0; c < MC_N_CLASSES; c++) {
        prob[c] = (out[c] - MC_OUT_ZP) * MC_OUT_SCALE;
        if (prob[c] > prob[best]) best = c;
    }
    return best;
}
