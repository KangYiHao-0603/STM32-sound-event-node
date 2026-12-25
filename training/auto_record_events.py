"""
自動錄事件聲：筆電喇叭播放 ESC-50 音檔 → 同時讓板子錄 1 秒 → 存進 board_data/<類別>/
（Windows 專用；搭配新韌體：收到 'R' 會邊錄邊傳約 3 秒原始聲音，UART 921600）

用法：python auto_record_events.py COM4 glass_break
      python auto_record_events.py COM4 crying_baby
      python auto_record_events.py COM4 door_knock
選項：--folds 1,2,3,4   用哪些 fold 的音檔（預設 1~4；fold 5 是測試集，不要用）
      --max 32          最多錄幾段

準備：
  1. 板子燒錄辨識韌體、關掉 Tera Term
  2. 板子放在筆電喇叭旁邊約 20~40 cm，喇叭音量開到中等以上
  3. 錄音期間房間保持安靜
需要：pip install pyserial numpy scipy
"""
import argparse, csv, io, os, struct, sys, time, urllib.request, winsound
import numpy as np
import serial
from scipy.io import wavfile

FS, BAUD = 16000, 921600
ESC_RAW = "https://raw.githubusercontent.com/karolpiczak/ESC-50/master"
CATEGORY = {"glass_break": "glass_breaking", "crying_baby": "crying_baby", "door_knock": "door_wood_knock"}
MIN_LEVEL = 200          # 板子量到的音量低於這個值，視為沒錄到事件
RETRIES = 3              # 同一個音檔最多重錄幾次

ap = argparse.ArgumentParser()
ap.add_argument("port"); ap.add_argument("label", choices=list(CATEGORY))
ap.add_argument("--folds", default="1,2,3,4"); ap.add_argument("--max", type=int, default=32)
args = ap.parse_args()
folds = {int(f) for f in args.folds.split(",")}
if 5 in folds:
    sys.exit("fold 5 是測試集，不要拿來錄訓練資料")

cache = os.path.join("esc_cache", args.label); os.makedirs(cache, exist_ok=True)
out_dir = os.path.join("board_data", args.label); os.makedirs(out_dir, exist_ok=True)

# ---------- 1. 下載需要的 ESC-50 音檔（只下載這個類別，不用下載整包 600 MB） ----------
print("讀取 ESC-50 清單……")
meta = list(csv.DictReader(io.StringIO(urllib.request.urlopen(f"{ESC_RAW}/meta/esc50.csv").read().decode())))
clips = [r["filename"] for r in meta if r["category"] == CATEGORY[args.label] and int(r["fold"]) in folds]
clips = sorted(clips)[: args.max]
print(f"{CATEGORY[args.label]}：fold {sorted(folds)} 共 {len(clips)} 個音檔")
for f in clips:
    p = os.path.join(cache, f)
    if not os.path.exists(p):
        urllib.request.urlretrieve(f"{ESC_RAW}/audio/{f}", p)
print("下載完成\n")

# ---------- 2. 播放 + 錄音 ----------
def level(x):
    x = x.astype(np.float64) - x.mean()
    return max(np.sqrt(np.mean(x[s:s + 512] ** 2)) for s in range(0, len(x) - 512 + 1, 256))

def wait_for(ser, tag, limit=6.0):
    """等到收到 tag 為止；最多等 limit 秒（板子一直送別的資料時也不會卡住）"""
    buf, t_end = b"", time.time() + limit
    while tag not in buf:
        if time.time() > t_end:
            return False
        ch = ser.read(1)
        if not ch:
            return False
        buf = (buf + ch)[-len(tag):]
    return True

def record_once(ser):
    ser.reset_input_buffer()
    ser.write(b"R")
    if not wait_for(ser, b"PCM3"):
        return None
    n = struct.unpack("<I", ser.read(4))[0]
    raw = ser.read(n * 2)
    if len(raw) != n * 2 or not wait_for(ser, b"END!"):
        return None
    if struct.unpack("<I", ser.read(4))[0]:      # 溢位
        return None
    return np.frombuffer(raw, dtype="<i2")

saved, skipped = 0, []
with serial.Serial(args.port, BAUD, timeout=5) as ser:
    time.sleep(0.5)
    for i, f in enumerate(clips, 1):
        out = os.path.join(out_dir, f"{args.label}_esc_{f[:-4]}.wav")   # 檔名保留來源，方便追查
        if os.path.exists(out):
            print(f"[{i:2d}/{len(clips)}] {f}  已錄過，略過"); saved += 1; continue
        best = None
        for t in range(RETRIES):
            winsound.PlaySound(os.path.join(cache, f), winsound.SND_FILENAME | winsound.SND_ASYNC)
            time.sleep(0.1)                       # 讓聲音先開始，再叫板子錄（約 3 秒）
            x = record_once(ser)
            winsound.PlaySound(None, 0)           # 停止播放
            if x is None:
                sys.exit("沒收到板子的資料：確認韌體是辨識版本、COM 埠正確、Tera Term 已關閉")
            lv = level(x)
            if best is None or lv > best[1]:
                best = (x, lv)
            if lv >= MIN_LEVEL:
                break
            time.sleep(0.5)
        x, lv = best
        if lv >= MIN_LEVEL:
            wavfile.write(out, FS, x); saved += 1
            print(f"[{i:2d}/{len(clips)}] {f}  ✓ 音量 {lv:.0f}")
        else:
            skipped.append(f)
            print(f"[{i:2d}/{len(clips)}] {f}  ✗ 音量只有 {lv:.0f}，沒錄到事件，略過")
        time.sleep(0.5)

print(f"\n完成：{out_dir} 存了 {saved} 段，略過 {len(skipped)} 段")
if len(skipped) > len(clips) // 3:
    print("略過的很多：把喇叭音量開大、板子靠近喇叭一點，再執行一次（已錄好的會自動跳過）")
