/* 由 train_sound_cnn_v4.py 自動產生，請勿手動修改 */
#ifndef MODEL_CONFIG_H
#define MODEL_CONFIG_H

#define MC_N_FRAMES   61
#define MC_N_MELS     40
#define MC_N_CLASSES  4

/* 正規化（v4）：x = (logmel - MC_GLOBAL_MEAN) / MC_GLOBAL_STD，兩個都是訓練集的固定值 */
#define MC_GLOBAL_MEAN -8.617022f
#define MC_GLOBAL_STD  5.102021f

/* int8 量化：q = round(x / MC_IN_SCALE) + MC_IN_ZP，再夾在 -128~127 */
#define MC_IN_SCALE   0.02587375f
#define MC_IN_ZP      (-19)
#define MC_OUT_SCALE  0.00390625f
#define MC_OUT_ZP     (-128)

static const char *const MC_CLASS_NAMES[MC_N_CLASSES] = { "background", "glass_break", "crying_baby", "door_knock" };

#endif
