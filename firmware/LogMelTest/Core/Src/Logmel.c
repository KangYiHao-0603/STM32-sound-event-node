/*
 * Logmel.c
 *
 *  Created on: 2026年11月24日
 *      Author: KANGYIHAO
 */
/*
 * logmel.c — log-Mel 特徵計算，步驟和 Python 版一一對應
 *   Step 0 預強調   y[n] = x[n] - 0.97 x[n-1]
 *   Step 1 加窗     arm_mult_f32（Hamming）
 *   Step 2 FFT      arm_rfft_fast_f32 → arm_cmplx_mag_squared_f32 取功率
 *   Step 3 Mel 濾波 三角形濾波器，每個只算它覆蓋的那一小段
 *   Step 4 log      logf(x + eps)
 */
#include "logmel.h"
#include "arm_math.h"
#include <math.h>

#define N_BINS (LM_N_FFT / 2 + 1)          /* 257 個頻率點 */

static float window[LM_N_FFT];             /* Hamming 窗 */
static float buf[LM_N_FFT];                /* 預強調 + 加窗後的幀（rfft 會改寫它） */
static float fft_out[LM_N_FFT];            /* rfft 輸出（打包格式） */
static float power[N_BINS];                /* 功率譜 */
static uint16_t mel_bin[LM_N_MELS + 2];    /* 每個三角形的 左 / 中 / 右 頻率點 */
static arm_rfft_fast_instance_f32 rfft;

static double hz_to_mel(double f) { return 2595.0 * log10(1.0 + f / 700.0); }
static double mel_to_hz(double m) { return 700.0 * (pow(10.0, m / 2595.0) - 1.0); }

void logmel_init(void)
{
    /* Hamming 窗：和 numpy.hamming(512) 相同 */
    for (int n = 0; n < LM_N_FFT; n++)
        window[n] = 0.54f - 0.46f * cosf(2.0f * PI * n / (LM_N_FFT - 1));

    /* Mel 濾波器的頻率點位置：在 Mel 刻度上等距取 42 個點（只在開機算一次，用 double 才會和 Python 一致） */
    double mel_max = hz_to_mel(LM_FS / 2.0);
    for (int i = 0; i < LM_N_MELS + 2; i++) {
        double mel = mel_max * i / (LM_N_MELS + 1);
        mel_bin[i] = (uint16_t)floor((LM_N_FFT + 1) * mel_to_hz(mel) / LM_FS);
    }

    arm_rfft_fast_init_f32(&rfft, LM_N_FFT);
}

void logmel_frame(const int16_t *frame, int16_t prev, int first, float *out)
{
    /* Step 0：int16 → float（除以 32768，和 Python 相同）並做預強調 */
    const float k = 1.0f / 32768.0f;
    float last = first ? 0.0f : prev * k;
    for (int n = 0; n < LM_N_FFT; n++) {
        float x = frame[n] * k;
        buf[n] = (first && n == 0) ? x : x - LM_PRE_EMPH * last;
        last = x;
    }

    /* Step 1：加窗 */
    arm_mult_f32(buf, window, buf, LM_N_FFT);

    /* Step 2：實數 FFT → 功率譜
       arm_rfft_fast_f32 的輸出格式：out[0]=DC、out[1]=Nyquist（都是實數），
       之後每兩個一組是第 1..255 個頻率點的（實部, 虛部） */
    arm_rfft_fast_f32(&rfft, buf, fft_out, 0);
    power[0]          = fft_out[0] * fft_out[0];
    power[N_BINS - 1] = fft_out[1] * fft_out[1];
    arm_cmplx_mag_squared_f32(&fft_out[2], &power[1], N_BINS - 2);

    /* Step 3 + 4：三角形 Mel 濾波器（只算有覆蓋到的頻率點）→ log */
    for (int m = 1; m <= LM_N_MELS; m++) {
        int l = mel_bin[m - 1], c = mel_bin[m], r = mel_bin[m + 1];
        float up   = (c - l) > 0 ? 1.0f / (c - l) : 1.0f;
        float down = (r - c) > 0 ? 1.0f / (r - c) : 1.0f;
        float sum = 0.0f;
        for (int b = l; b < c; b++) sum += (b - l) * up   * power[b];
        for (int b = c; b < r; b++) sum += (r - b) * down * power[b];
        out[m - 1] = logf(sum + LM_EPS);
    }
}


