"""
聲音事件辨識：從 ESC-50 一路做到 int8 TFLite（給 X-CUBE-AI）
在 Google Colab 執行：新增筆記本 → 把整個檔案貼進一格 → 執行
（建議：執行階段 → 變更執行階段類型 → T4 GPU，訓練會快很多）

輸出（都在 /content/out/）：
  sound_cnn_int8.tflite   給 X-CUBE-AI 的模型
  model_config.h          STM32 端需要的常數（正規化、量化參數、類別名稱）
  confusion_matrix.png    測試集混淆矩陣
  report.txt              準確率等數據

v4 更新（正規化不再減掉每段自己的平均）：
  · 改成減掉「訓練集的固定平均」MC_GLOBAL_MEAN，模型看得到絕對音量，
    安靜時的小雜音不會再被放大成像事件的樣子
  · model_config.h 多一行 MC_GLOBAL_MEAN；STM32 的 sound_ai.c 看到它就自動改用固定平均
  · 注意：之後板子的 GAIN_SHIFT 不能再改，改了等於整體音量變了，要重新訓練
  · CNN 從 3 層卷積改成 4 層：在第二次池化後加一層 Conv2D(64)
    （權重約 14 KB → 33 KB，RAM 預估不變，推論約 +15%；以 X-CUBE-AI Analyze 為準）

v3 更新（解決「聲音要靠近麥克風才辨識得到」）：
  · 新增「遠距離模擬」擴增 far_augment()：加房間回音，再把事件縮小到只比板子底噪大 2~10 倍，
    疊在板子錄的背景上（對應板子上 VAD 門檻 = 底噪 2 倍）
  · 每個事件窗口（ESC-50 訓練 fold + 板子錄音）多產生 FAR_COPIES 份遠距離版本
  · 報告新增「模擬遠距離測試」：ESC-50 測試 fold 的事件 + 實機測試用的板子背景，
    分成 近 / 中 / 遠 三種距離，看各類別召回率
"""
import os, glob, zipfile, urllib.request, random
import numpy as np
import pandas as pd
from scipy.io import wavfile
from scipy.signal import resample_poly, fftconvolve

SEED = 42
random.seed(SEED); np.random.seed(SEED)

# ============================================================
# 實驗開關：只改這裡，比較不同設定（每次跑完把 out/ 整包存起來，report.txt 第一行會寫設定）
# ============================================================
NORM   = "fixed"   # "fixed"  = v4 減訓練集固定平均（保留音量，誤報少）
                   # "window" = v3 每段減自己的平均（不看音量，小聲事件抓得到）
N_CONV = 4         # 卷積層數：3 或 4
# 各類別在訓練時的額外權重（> 1 = 答錯罰更重，召回率通常會上升、但誤報也可能變多）
CLASS_BOOST = {"glass_break": 1.5}
# 事件額外產生幾份「小聲 / 遠距離」版本（原本 2；玻璃常漏判可加大）
FAR_COPIES_BY_CLASS = {"glass_break": 4, "crying_baby": 2, "door_knock": 2}

# ============================================================
# 0. 參數：log-Mel 參數必須和 STM32 的 logmel.h 完全一致
# ============================================================
FS, N_FFT, HOP, N_MELS = 16000, 512, 256, 40
PRE_EMPH, EPS = 0.97, 1e-10
WIN = FS                                   # 1 秒窗口
N_FRAMES = 1 + (WIN - N_FFT) // HOP        # = 61

CLASSES = ["background", "glass_break", "crying_baby", "door_knock"]
TARGET = {"glass_breaking": 1, "crying_baby": 2, "door_wood_knock": 3}
# 室內常見、容易和警報聲搞混的聲音 → 歸為 background（教模型「這些不是警報」）
BACKGROUND = ["clapping", "footsteps", "laughing", "coughing", "sneezing", "breathing",
              "door_wood_creaks", "keyboard_typing", "mouse_click", "can_opening",
              "pouring_water", "water_drops", "toilet_flush", "vacuum_cleaner",
              "washing_machine", "clock_tick", "clock_alarm", "dog", "cat",
              "drinking_sipping", "brushing_teeth", "snoring", "rain"]

TRAIN_FOLDS, VAL_FOLDS, TEST_FOLDS = [1, 2, 3], [4], [5]   # 以原始音檔切分，避免資料洩漏
OUT = "/content/out" if os.path.isdir("/content") else "out"
DATA = "/content/ESC-50-master" if os.path.isdir("/content") else "ESC-50-master"
BOARD_DIR = "/content/board_data"   # 板子錄的音檔：board_data/<類別名稱>/*.wav（選用）
os.makedirs(OUT, exist_ok=True)

# ============================================================
# 1. log-Mel（和 STM32 / compare_logmel.py 相同的算法）
# ============================================================
_h2m = lambda f: 2595 * np.log10(1 + f / 700)
_m2h = lambda m: 700 * (10 ** (m / 2595) - 1)
_bins = np.floor((N_FFT + 1) * _m2h(np.linspace(0, _h2m(FS / 2), N_MELS + 2)) / FS).astype(int)
MEL_FB = np.zeros((N_MELS, N_FFT // 2 + 1))
for m in range(1, N_MELS + 1):
    l, c, r = _bins[m - 1], _bins[m], _bins[m + 1]
    for k in range(l, c): MEL_FB[m - 1, k] = (k - l) / max(c - l, 1)
    for k in range(c, r): MEL_FB[m - 1, k] = (r - k) / max(r - c, 1)
HAMMING = np.hamming(N_FFT)

def logmel(x):
    """x: float，範圍約 -1~1（= int16 / 32768）→ (幀數, 40)"""
    x = np.append(x[0], x[1:] - PRE_EMPH * x[:-1])
    nf = 1 + (len(x) - N_FFT) // HOP
    idx = np.arange(N_FFT)[None, :] + HOP * np.arange(nf)[:, None]
    power = np.abs(np.fft.rfft(x[idx] * HAMMING, N_FFT)) ** 2
    return np.log(power @ MEL_FB.T + EPS).astype(np.float32)

# ============================================================
# 2. 下載 ESC-50 並讀檔
# ============================================================
if not os.path.isdir(DATA):
    print("下載 ESC-50（約 600 MB）……")
    urllib.request.urlretrieve("https://github.com/karoldvl/ESC-50/archive/master.zip", "esc50.zip")
    zipfile.ZipFile("esc50.zip").extractall(os.path.dirname(DATA) or ".")

meta = pd.read_csv(os.path.join(DATA, "meta", "esc50.csv"))
meta = meta[meta.category.isin(list(TARGET) + BACKGROUND)].reset_index(drop=True)

def load(path):
    sr, x = wavfile.read(path)
    x = x.astype(np.float32) / 32768.0 if x.dtype == np.int16 else x.astype(np.float32)
    if x.ndim > 1: x = x.mean(axis=1)
    if sr != FS:
        g = np.gcd(sr, FS); x = resample_poly(x, FS // g, sr // g).astype(np.float32)
    return x

print("讀取並轉成 16 kHz……")
audio = {r.filename: load(os.path.join(DATA, "audio", r.filename)) for r in meta.itertuples()}
bg_pool = [audio[r.filename] for r in meta.itertuples()
           if r.category in BACKGROUND and r.fold in TRAIN_FOLDS]   # 混噪音用（只用訓練 fold）

def board_bg(test):
    """板子錄的背景音：test=False 給訓練擴增用，test=True 是留做實機測試的那幾個（每 5 個取 1）"""
    fs_ = sorted(glob.glob(os.path.join(BOARD_DIR, "background", "*.wav")))
    return [load(f) for k, f in enumerate(fs_) if (k % 5 == 4) == test]
board_bg_train = board_bg(False) if os.path.isdir(BOARD_DIR) else []
board_bg_test = board_bg(True) if os.path.isdir(BOARD_DIR) else []
print(f"板子背景：訓練擴增用 {len(board_bg_train)} 個、測試用 {len(board_bg_test)} 個")

# ============================================================
# 3. 切成 1 秒窗口 + 資料增強
# ============================================================
def windows(x, hop, keep_ratio):
    """切 1 秒窗口；目標類別只留「有聲音」的窗口（ESC-50 很多音檔後面是靜音）"""
    if len(x) < WIN: x = np.pad(x, (0, WIN - len(x)))
    ws = [x[s:s + WIN] for s in range(0, len(x) - WIN + 1, hop)]
    rms = np.array([np.sqrt(np.mean(w ** 2)) for w in ws])
    return [w for w, e in zip(ws, rms) if e >= keep_ratio * rms.max() and e > 1e-4]

def augment(w):
    """在波形上做增強，再算 log-Mel"""
    w = np.roll(w, np.random.randint(-FS // 10, FS // 10))         # 時間平移 ±0.1 秒
    if bg_pool and np.random.rand() < 0.7:                          # 混入背景聲
        n = random.choice(bg_pool); s = np.random.randint(0, max(1, len(n) - WIN))
        n = n[s:s + WIN]; n = np.pad(n, (0, WIN - len(n)))
        snr = np.random.uniform(5, 20)
        ps, pn = np.mean(w ** 2) + 1e-12, np.mean(n ** 2) + 1e-12
        w = w + n * np.sqrt(ps / (pn * 10 ** (snr / 10)))
    w = w * 10 ** (np.random.uniform(-30, 6) / 20)                  # 音量 -30~+6 dB（板子錄音偏小聲）
    w = w + np.random.randn(WIN) * 10 ** np.random.uniform(-5, -3.5)  # 麥克風底噪
    return np.clip(w, -1, 1)

# ---------- 遠距離模擬 ----------
FAR_COPIES = 2              # 預設值；各類別的實際份數見最上面的 FAR_COPIES_BY_CLASS
FAR_RATIO = (2.0, 10.0)     # 事件最大聲的 32 ms 音量 ÷ 板子底噪 的範圍（2 倍 = 剛好過 VAD 門檻）

def frame_rms(x, n=512):
    """每 32 ms（512 點）一段的 RMS，和韌體算 level 的方式相同"""
    k = len(x) // n
    return np.sqrt(np.mean(x[:k * n].reshape(k, n) ** 2, axis=1) + 1e-12)

def rand_win(pool):
    n = random.choice(pool); s = np.random.randint(0, max(1, len(n) - WIN + 1))
    n = n[s:s + WIN]; return np.pad(n, (0, WIN - len(n)))

def reverb(w):
    """簡單的房間回音：直達聲 + 指數衰減的雜訊（RT60 0.2~0.6 秒）；離越遠回音佔比越大"""
    rt60 = np.random.uniform(0.2, 0.6)
    t = np.arange(int(rt60 * FS)) / FS
    h = np.random.randn(len(t)) * np.exp(-6.9 * t / rt60)
    h *= np.random.uniform(0.3, 1.5) / np.sqrt(np.sum(h ** 2))   # 回音能量 / 直達聲能量
    h[0] = 1.0
    return fftconvolve(w, h)[:WIN].astype(np.float32)

def far_augment(w, pool, ratio=None):
    """模擬「事件離麥克風遠」：加回音 → 縮小到只比底噪大 ratio 倍 → 疊在板子背景上"""
    w = np.roll(w, np.random.randint(-FS // 10, FS // 10))
    if np.random.rand() < 0.7: w = reverb(w)
    n = rand_win(pool)
    if ratio is None: ratio = np.exp(np.random.uniform(*np.log(FAR_RATIO)))
    w = w * (ratio * np.median(frame_rms(n)) / frame_rms(w).max())
    return np.clip((w + n) * 10 ** (np.random.uniform(-6, 6) / 20), -1, 1)

def build(folds, aug_copies):
    X, y = [], []
    for r in meta[meta.fold.isin(folds)].itertuples():
        x = audio[r.filename]
        if r.category in TARGET:
            label, ws = TARGET[r.category], windows(x, FS // 4, 0.3)
        else:
            label, ws = 0, windows(x, FS // 2, 0.1)
            ws = random.sample(ws, min(len(ws), 3))                 # 背景每檔最多 3 段，避免數量過多
        for w in ws:
            X.append(logmel(w)); y.append(label)
            for _ in range(aug_copies if label else aug_copies // 2):
                X.append(logmel(augment(w))); y.append(label)
            if label and aug_copies and board_bg_train:               # 只在訓練集做遠距離模擬
                for _ in range(FAR_COPIES_BY_CLASS.get(CLASSES[label], FAR_COPIES)):
                    X.append(logmel(far_augment(w, board_bg_train))); y.append(label)
    # 額外的「安靜」樣本：只有底噪
    for _ in range(len(X) // 10):
        X.append(logmel(np.random.randn(WIN).astype(np.float32) * 10 ** np.random.uniform(-5, -3)))
        y.append(0)
    return np.stack(X), np.array(y)

BOARD_TEST = ([], [])   # 每 5 個板子錄音留 1 個當「實機測試集」，不參與訓練

def add_board_recordings(X, y, aug_copies=5):
    """把板子錄的 WAV（16 kHz）加進訓練集；每段再做 aug_copies 次增強，讓它在訓練中有足夠份量"""
    if not os.path.isdir(BOARD_DIR): return X, y
    add_X, add_y = [], []
    for ci, name in enumerate(CLASSES):
        files_ = sorted(glob.glob(os.path.join(BOARD_DIR, name, "*.wav")))
        for k, f in enumerate(files_):
            for w in windows(load(f), FS // 4, 0.3 if ci else 0.0):
                if k % 5 == 4:                       # 留做實機測試
                    BOARD_TEST[0].append(logmel(w)); BOARD_TEST[1].append(ci); continue
                add_X.append(logmel(w)); add_y.append(ci)
                for _ in range(aug_copies):
                    add_X.append(logmel(augment(w))); add_y.append(ci)
                if ci and board_bg_train:                    # 板子錄的事件也做遠距離版本
                    for _ in range(FAR_COPIES_BY_CLASS.get(name, FAR_COPIES)):
                        add_X.append(logmel(far_augment(w, board_bg_train))); add_y.append(ci)
        if files_: print(f"  板子錄音 {name}: {len(files_)} 個檔案")
    if add_X:
        print(f"加入板子錄音（含增強）{len(add_X)} 段，保留 {len(BOARD_TEST[1])} 段當實機測試")
        X = np.concatenate([X, np.stack(add_X)]); y = np.concatenate([y, add_y])
    return X, y

print("建立資料集（含增強）……")
X_tr, y_tr = build(TRAIN_FOLDS, aug_copies=4)
X_tr, y_tr = add_board_recordings(X_tr, y_tr)
X_va, y_va = build(VAL_FOLDS, aug_copies=0)
X_te, y_te = build(TEST_FOLDS, aug_copies=0)
# 模擬遠距離測試集：ESC-50 測試 fold 的事件 + 留做測試的板子背景（都沒參與訓練）
FAR_LEVELS = [("近（底噪 6~10 倍）", (6, 10)), ("中（3~6 倍）", (3, 6)), ("遠（2~3 倍）", (2, 3))]
FAR_TEST = []
if board_bg_test:
    st = np.random.get_state(); np.random.seed(123); random.seed(123)
    for name_, (lo, hi) in FAR_LEVELS:
        Xf, yf = [], []
        for r in meta[meta.fold.isin(TEST_FOLDS) & meta.category.isin(list(TARGET))].itertuples():
            for w in windows(audio[r.filename], FS // 4, 0.3):
                Xf.append(logmel(far_augment(w, board_bg_test, np.random.uniform(lo, hi))))
                yf.append(TARGET[r.category])
        FAR_TEST.append((name_, np.stack(Xf), np.array(yf)))
    np.random.set_state(st)

for n, yy in [("訓練", y_tr), ("驗證", y_va), ("測試", y_te)]:
    print(f"{n}集：{len(yy)} 段，各類數量 {np.bincount(yy, minlength=len(CLASSES))}")

# ============================================================
# 4. 正規化（v4）：減掉「訓練集的固定平均」，再除以整體標準差
#    不再減每段自己的平均 → 保留音量資訊，安靜的雜音不會被放大
#    兩個常數都只用訓練集算；STM32 上也要做一模一樣的事 → 寫進 model_config.h
# ============================================================
if NORM == "fixed":
    GLOBAL_MEAN = float(X_tr.mean())
    GLOBAL_STD = float((X_tr - GLOBAL_MEAN).std())
    prep = lambda X: ((X - GLOBAL_MEAN) / GLOBAL_STD)[..., None].astype(np.float32)
else:   # "window"：v3 的做法
    center = lambda X: X - X.mean(axis=(1, 2), keepdims=True)
    GLOBAL_MEAN = None
    GLOBAL_STD = float(center(X_tr).std())
    prep = lambda X: (center(X) / GLOBAL_STD)[..., None].astype(np.float32)
print(f"正規化 {NORM}：GLOBAL_MEAN = {GLOBAL_MEAN}, GLOBAL_STD = {GLOBAL_STD:.6f}")
X_tr, X_va, X_te = prep(X_tr), prep(X_va), prep(X_te)

# ============================================================
# 5. 訓練
# ============================================================
import tensorflow as tf
tf.random.set_seed(SEED)

def build_model():
    inp = tf.keras.Input(shape=(N_FRAMES, N_MELS, 1), name="logmel")
    x = tf.keras.layers.Conv2D(16, 3, strides=2, padding="same", use_bias=False)(inp)
    x = tf.keras.layers.BatchNormalization()(x); x = tf.keras.layers.ReLU()(x)
    x = tf.keras.layers.Conv2D(32, 3, padding="same", use_bias=False)(x)
    x = tf.keras.layers.BatchNormalization()(x); x = tf.keras.layers.ReLU()(x)
    x = tf.keras.layers.MaxPooling2D(2)(x)
    x = tf.keras.layers.Conv2D(32, 3, padding="same", use_bias=False)(x)
    x = tf.keras.layers.BatchNormalization()(x); x = tf.keras.layers.ReLU()(x)
    x = tf.keras.layers.MaxPooling2D(2)(x)
    # 第 4 層（v4 新增）：放在兩次池化之後，特徵圖只剩 7x5，
    # 多學一層更抽象的特徵，但 RAM 幾乎不增加（最大的中間結果仍是前兩層）
    if N_CONV >= 4:
        x = tf.keras.layers.Conv2D(64, 3, padding="same", use_bias=False)(x)
        x = tf.keras.layers.BatchNormalization()(x); x = tf.keras.layers.ReLU()(x)
    x = tf.keras.layers.GlobalAveragePooling2D()(x)
    x = tf.keras.layers.Dropout(0.3)(x)
    out = tf.keras.layers.Dense(len(CLASSES), activation="softmax", name="probs")(x)
    return tf.keras.Model(inp, out)

model = build_model()
model.summary()
model.compile(optimizer=tf.keras.optimizers.Adam(1e-3),
              loss="sparse_categorical_crossentropy", metrics=["accuracy"])
counts = np.bincount(y_tr, minlength=len(CLASSES))
class_weight = {i: len(y_tr) / (len(CLASSES) * c) * CLASS_BOOST.get(CLASSES[i], 1.0)
                for i, c in enumerate(counts)}   # 類別不平衡補償 × 額外權重
print("class_weight：", {CLASSES[i]: round(w, 2) for i, w in class_weight.items()})
model.fit(X_tr, y_tr, validation_data=(X_va, y_va), epochs=60, batch_size=64,
          class_weight=class_weight, verbose=2,
          callbacks=[tf.keras.callbacks.EarlyStopping(monitor="val_accuracy", patience=10,
                                                      restore_best_weights=True),
                     tf.keras.callbacks.ReduceLROnPlateau(patience=4, factor=0.5)])

# ============================================================
# 6. 轉 int8 TFLite
# ============================================================
def rep_data():
    for i in np.random.choice(len(X_tr), 300, replace=False):
        yield [X_tr[i:i + 1]]
conv = tf.lite.TFLiteConverter.from_keras_model(model)
conv.optimizations = [tf.lite.Optimize.DEFAULT]
conv.representative_dataset = rep_data
conv.target_spec.supported_ops = [tf.lite.OpsSet.TFLITE_BUILTINS_INT8]
conv.inference_input_type = tf.int8
conv.inference_output_type = tf.int8
tfl = conv.convert()
open(os.path.join(OUT, "sound_cnn_int8.tflite"), "wb").write(tfl)

# ============================================================
# 7. 評估：float 模型 vs int8 模型（STM32 上跑的就是 int8）
# ============================================================
interp = tf.lite.Interpreter(model_content=tfl); interp.allocate_tensors()
inp_d, out_d = interp.get_input_details()[0], interp.get_output_details()[0]
IN_SCALE, IN_ZP = inp_d["quantization"]
def predict_int8(X):
    preds = []
    for x in X:
        q = np.clip(np.round(x / IN_SCALE + IN_ZP), -128, 127).astype(np.int8)
        interp.set_tensor(inp_d["index"], q[None]); interp.invoke()
        preds.append(np.argmax(interp.get_tensor(out_d["index"])[0]))
    return np.array(preds)

p_float = np.argmax(model.predict(X_te, verbose=0), axis=1)
p_int8 = predict_int8(X_te)
acc_f, acc_q = (p_float == y_te).mean(), (p_int8 == y_te).mean()

cm = np.zeros((len(CLASSES), len(CLASSES)), int)
for t, p in zip(y_te, p_int8): cm[t, p] += 1

lines = [f"設定：NORM={NORM}, N_CONV={N_CONV}, CLASS_BOOST={CLASS_BOOST}, FAR_COPIES={FAR_COPIES_BY_CLASS}",
         f"測試集（fold {TEST_FOLDS}）{len(y_te)} 段",
         f"float 準確率：{acc_f * 100:.1f}%",
         f"int8  準確率：{acc_q * 100:.1f}%（量化損失 {(acc_f - acc_q) * 100:.1f}%）",
         f"模型大小：{len(tfl) / 1024:.1f} KB", "", "各類別（int8）："]
for i, c in enumerate(CLASSES):
    tp = cm[i, i]; rec = tp / max(cm[i].sum(), 1); pre = tp / max(cm[:, i].sum(), 1)
    lines.append(f"  {c:12s} 召回率 {rec * 100:5.1f}%　精確率 {pre * 100:5.1f}%")
lines += ["", "混淆矩陣（列 = 真實，欄 = 預測）：", "             " + " ".join(f"{c[:8]:>9s}" for c in CLASSES)]
lines += [f"  {c[:10]:10s} " + " ".join(f"{v:9d}" for v in cm[i]) for i, c in enumerate(CLASSES)]
if BOARD_TEST[1]:
    Xb, yb = prep(np.stack(BOARD_TEST[0])), np.array(BOARD_TEST[1])
    pb = predict_int8(Xb)
    lines += ["", f"實機測試（板子錄音，未參與訓練）{len(yb)} 段：int8 準確率 {(pb == yb).mean() * 100:.1f}%"]
    for i, c in enumerate(CLASSES):
        m = yb == i
        if m.any(): lines.append(f"  {c:12s} {int((pb[m] == i).sum())}/{int(m.sum())} 正確")
if FAR_TEST:
    lines += ["", "模擬遠距離測試（ESC-50 測試 fold 事件 + 測試用板子背景；只看事件召回率，判成背景 = 漏掉）："]
    for name_, Xf, yf in FAR_TEST:
        pf = predict_int8(prep(Xf))
        per = "  ".join(f"{CLASSES[i]} {int((pf[yf == i] == i).sum())}/{int((yf == i).sum())}"
                        for i in range(1, len(CLASSES)) if (yf == i).any())
        lines.append(f"  {name_:14s} 整體 {(pf == yf).mean() * 100:5.1f}%  |  {per}  |  判成背景 {int((pf == 0).sum())}")
report = "\n".join(lines); print("\n" + report)
open(os.path.join(OUT, "report.txt"), "w", encoding="utf-8").write(report)

import matplotlib.pyplot as plt
fig, ax = plt.subplots(figsize=(5.5, 4.5))
ax.imshow(cm / cm.sum(axis=1, keepdims=True), cmap="Blues", vmin=0, vmax=1)
ax.set_xticks(range(len(CLASSES))); ax.set_xticklabels(CLASSES, rotation=30, ha="right")
ax.set_yticks(range(len(CLASSES))); ax.set_yticklabels(CLASSES)
for i in range(len(CLASSES)):
    for j in range(len(CLASSES)):
        ax.text(j, i, cm[i, j], ha="center", va="center",
                color="white" if cm[i, j] > cm[i].sum() / 2 else "black")
ax.set_xlabel("Predicted"); ax.set_ylabel("True")
ax.set_title(f"int8 test accuracy {acc_q * 100:.1f}%")
fig.tight_layout(); fig.savefig(os.path.join(OUT, "confusion_matrix.png"), dpi=130)

# ============================================================
# 8. 給 STM32 的常數
# ============================================================
if NORM == "fixed":
    NORM_LINES = ("/* 正規化（fixed）：x = (logmel - MC_GLOBAL_MEAN) / MC_GLOBAL_STD，兩個都是訓練集的固定值 */\n"
                  f"#define MC_GLOBAL_MEAN {GLOBAL_MEAN:.6f}f")
else:
    NORM_LINES = "/* 正規化（window）：x = (logmel - 這一段 61x40 的平均) / MC_GLOBAL_STD；沒有 MC_GLOBAL_MEAN */"
h = f"""/* 由 train_sound_cnn_v4.py 自動產生，請勿手動修改 */
#ifndef MODEL_CONFIG_H
#define MODEL_CONFIG_H

#define MC_N_FRAMES   {N_FRAMES}
#define MC_N_MELS     {N_MELS}
#define MC_N_CLASSES  {len(CLASSES)}

{NORM_LINES}
#define MC_GLOBAL_STD  {GLOBAL_STD:.6f}f

/* int8 量化：q = round(x / MC_IN_SCALE) + MC_IN_ZP，再夾在 -128~127 */
#define MC_IN_SCALE   {IN_SCALE:.8f}f
#define MC_IN_ZP      ({int(IN_ZP)})
#define MC_OUT_SCALE  {out_d["quantization"][0]:.8f}f
#define MC_OUT_ZP     ({int(out_d["quantization"][1])})

static const char *const MC_CLASS_NAMES[MC_N_CLASSES] = {{ {", ".join(f'"{c}"' for c in CLASSES)} }};

#endif
"""
open(os.path.join(OUT, "model_config.h"), "w").write(h)
print("\n輸出完成：", sorted(os.listdir(OUT)))

if os.path.isdir("/content"):   # Colab：打包下載
    import shutil; shutil.make_archive("/content/sound_model", "zip", OUT)
    try:
        from google.colab import files; files.download("/content/sound_model.zip")
    except Exception:
        print("請從左側檔案面板下載 /content/sound_model.zip")

# 存一份到 Google Drive，避免 Colab 斷線後檔案消失
if os.path.isdir("/content"):
    try:
        from google.colab import drive
        drive.mount("/content/drive")
        import shutil; shutil.copytree(OUT, "/content/drive/MyDrive/sound_model", dirs_exist_ok=True)
        print("已存到 Google Drive：我的雲端硬碟/sound_model")
    except Exception as e:
        print("（存到 Google Drive 失敗，請手動下載）", e)
