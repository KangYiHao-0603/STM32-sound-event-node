/*
 * sound_ai.h — 把 log-Mel 送進 X-CUBE-AI 模型，得到 4 個類別的機率
 */
#ifndef SOUND_AI_H
#define SOUND_AI_H

#include <stdint.h>
#include "model_config.h"

/* 開機時呼叫一次：建立網路、配置 activations。回傳 0 = 成功 */
int sound_ai_init(void);

/*
 * 執行一次辨識
 *   logmel : 61 x 40 的 log-Mel（logmel_frame 算出來的原始值）
 *   prob   : 輸出 4 個機率（0.0 ~ 1.0）
 *   回傳   : 機率最高的類別編號（0=background 1=glass_break 2=crying_baby 3=door_knock），失敗回傳 -1
 */
int sound_ai_run(const float logmel[MC_N_FRAMES][MC_N_MELS], float prob[MC_N_CLASSES]);

#endif
