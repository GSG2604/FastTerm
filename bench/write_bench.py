"""How fast the terminal swallows plain text, by write size. Run it INSIDE the terminal to test.

Writes ~TOTAL MB of plain text lines (scrolling, like a cat) with WriteFile in chunks of each size, and prints
MB/s and microseconds per write. Small chunks show the cost of each call; big ones the terminal's ceiling.
Usage:  python bench\\write_bench.py [MB per size, default 50]
"""
import ctypes
import sys
import time
from ctypes import wintypes

k32 = ctypes.windll.kernel32
k32.WriteFile.argtypes = [wintypes.HANDLE, ctypes.c_void_p, wintypes.DWORD, ctypes.POINTER(wintypes.DWORD), ctypes.c_void_p]
h = k32.GetStdHandle(-11)
mode = wintypes.DWORD()
k32.GetConsoleMode(h, ctypes.byref(mode))
k32.SetConsoleMode(h, mode.value | 0x4)
k32.SetConsoleOutputCP(65001)

TOTAL = int(float(sys.argv[1]) * 1e6) if len(sys.argv) > 1 else 50_000_000
LINE = b"La humanidad es asombrosa, 0123456789 abcdefghijklmnopqrstuvwxyz\r\n"
data = LINE * ((1 << 20) // len(LINE) + 1)
results = []
for chunk in (256, 4096, 65536, 1 << 20):
    piece = data[:chunk]  # the same lines each time (a chunk may end mid-line: still plain text)
    buf = ctypes.create_string_buffer(piece, len(piece))
    n = wrote = 0
    done = wintypes.DWORD()
    t = time.perf_counter()
    while wrote < TOTAL:
        k32.WriteFile(h, buf, chunk, ctypes.byref(done), None)
        wrote += chunk
        n += 1
    dt = time.perf_counter() - t
    results.append((chunk, wrote / dt / 1e6, dt / n * 1e6, n))
k32.SetConsoleMode(h, mode.value)
sys.stdout.write("\x1b[0m\r\n")
print(f"{'escritura':>10} {'MB/s':>8} {'µs/escritura':>13} {'escrituras':>11}")
for chunk, mbs, us, n in results:
    print(f"{chunk:>10} {mbs:>8.1f} {us:>13.1f} {n:>11}")
