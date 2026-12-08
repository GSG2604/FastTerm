"""Asks the terminal for another size (CSI 8 ; rows ; cols t) and shows what it got.
   python tests\resize_request.py 40 200        (rows cols)
   python tests\resize_request.py 0 0 12        (font size only, OSC 50)"""
import msvcrt
import sys
import time


def w(s):
    sys.stdout.write(s)
    sys.stdout.flush()


def size():
    w("\x1b[18t\x1b[16t")
    end, buf = time.time() + 0.5, ""
    while time.time() < end:
        while msvcrt.kbhit():
            buf += msvcrt.getwch()
        time.sleep(0.02)
    return buf.replace("\x1b", "ESC")


rows, cols = int(sys.argv[1]), int(sys.argv[2])
pt = sys.argv[3] if len(sys.argv) > 3 else ""
print("antes:", size())
if pt:
    w(f"\x1b]50;{pt}\x07")
if rows or cols:
    w(f"\x1b[8;{rows};{cols}t")
print("pedido; contesta el aviso. Esperando 15 s...")
time.sleep(15)
print("despues:", size())
