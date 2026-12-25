/*
 * Logmel.h
 *
 *  Created on: 2026年11月24日
 *      Author: KANGYIHAO
 */


/*
 * logmel.h — 在 STM32 上計算 log-Mel 特徵（float 版，使用 CMSIS-DSP）
 * 參數必須和 Python（mfcc_steps.py / 訓練腳本）完全一致
 */
#ifndef LOGMEL_H
#define LOGMEL_H

#include <stdint.h>

#define LM_FS        16000
#define LM_N_FFT     512      /* 幀長 = FFT 點數（32 ms） */
#define LM_HOP       256      /* 每次前進（16 ms） */
#define LM_N_MELS    40       /* Mel 濾波器數量 */
#define LM_PRE_EMPH  0.97f
#define LM_EPS       1e-10f

/* 開機時呼叫一次：建立 Hamming 窗、Mel 濾波器、FFT 設定 */
void logmel_init(void);

/*
 * 計算一幀的 log-Mel
 *   frame     : 指向這一幀第一個樣本（int16 PCM），需要連續 LM_N_FFT 個
 *   prev      : 這一幀第一個樣本「前一個」樣本，給預強調用；整段的第一幀傳 0 並設 first=1
 *   first     : 1 = 整段訊號的第一幀（第 0 點不做預強調，和 Python 相同）
 *   out       : 輸出 LM_N_MELS 個 float
 */
void logmel_frame(const int16_t *frame, int16_t prev, int first, float *out);

#endif




