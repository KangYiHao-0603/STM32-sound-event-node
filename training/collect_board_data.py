"""
用板子收集訓練資料（搭配新韌體：收到 'R' 會「邊錄邊傳」約 3 秒原始聲音，UART 921600）

用法：python collect_board_data.py COM4 <類別>
  類別：background / glass_break / crying_baby / door_knock
  檔案存到 board_data/<類別>/<類別>_001.wav、_002.wav ……（會接續既有編號）

操作：
  Enter      錄 1 段（約 3 秒）
  a 20       自動連續錄 20 段
  q          離開
事件類別（glass_break / crying_baby / door_knock）音量低於 150 的不會存檔（底噪約 100，遠處的事件也能存），會提示你重錄
需要：pip install pyserial numpy scipy
"""
import os, sys, glob, struct, time
import numpy as np
import serial
from scipy.io import wavfile

FS = 16000
BAUD = 921600               # 必須和韌體的 UART_BAUD 一致
MIN_LEVEL = 150             # 事件類別的最低音量（原本 200，會把遠處的事件擋掉）
CLASSES = ["background", "glass_break", "crying_baby", "door_knock"]

if len(sys.argv) < 3 or sys.argv[2] not in CLASSES:
    sys.exit(f"用法：python collect_board_data.py COM4 <類別>\n類別：{' / '.join(CLASSES)}")
port, label = sys.argv[1], sys.argv[2]
out_dir = os.path.join("board_data", label)
os.makedirs(out_dir, exist_ok=True)

def next_index():
    nums = [int(os.path.basename(f)[len(label) + 1:-4]) for f in glob.glob(os.path.join(out_dir, f"{label}_*.wav"))
            if os.path.basename(f)[len(label) + 1:-4].isdigit()]
    return max(nums, default=0) + 1

def level(x):
    """和韌體相同的音量指標：扣直流後，所有 32 ms 短窗中最大的 RMS"""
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
        return None, "6 秒內沒收到資料：確認已 Build 並燒錄新韌體（UART 921600）、Tera Term 已關閉"
    n = struct.unpack("<I", ser.read(4))[0]
    raw = ser.read(n * 2)
    if len(raw) != n * 2:
        return None, f"資料不完整：{len(raw)} / {n * 2} bytes"
    if not wait_for(ser, b"END!"):
        return None, "沒收到結尾"
    overflow = struct.unpack("<I", ser.read(4))[0]
    if overflow:
        return None, "傳輸跟不上錄音（溢位），這段不存"
    return np.frombuffer(raw, dtype="<i2"), None

with serial.Serial(port, BAUD, timeout=5) as ser:
    print(f"類別：{label}　存到：{out_dir}　目前已有 {len(glob.glob(os.path.join(out_dir, '*.wav')))} 段")
    print("提示：事件類請先讓聲音開始，再按 Enter；每段錄約 3 秒")
    while True:
        cmd = input("\nEnter 錄 1 段 / a N 連續錄 N 段 / q 離開：").strip().lower()
        if cmd == "q":
            break
        count = int(cmd.split()[1]) if cmd.startswith("a") and len(cmd.split()) == 2 else 1
        for _ in range(count):
            x, err = record_once(ser)
            if err:
                print("  ✗", err)
                break
            lv = level(x)
            if label != "background" and lv < MIN_LEVEL:
                print(f"  ✗ 音量只有 {lv:.0f}（低於 {MIN_LEVEL}），沒錄到事件，不存檔，請重錄")
                continue
            path = os.path.join(out_dir, f"{label}_{next_index():03d}.wav")
            wavfile.write(path, FS, x)
            print(f"  ✓ {path}　{len(x) / FS:.1f} 秒　音量 {lv:.0f}")
    print(f"\n完成：{out_dir} 共 {len(glob.glob(os.path.join(out_dir, '*.wav')))} 段")
