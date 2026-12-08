"""Frames as TermBrowser sends them, saved to disk for parse_bench: the same patterns as TermBrowser's
bench\\stress.html (noise, plasma, half, bars) and a few seconds of each, encoded by TermRender with
TermBrowser's settings (1916x482 cells, 24-bit, blocks, two colors per cell, no budget).

    python bench\\make_frames.py         ->  bench\\frames\\<mode>.bin + <mode>.idx (uint32 length of each frame)
"""
import os
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "..", "TermRender"))

import numpy as np  # noqa: E402

from termrender import Renderer  # noqa: E402

COLS, ROWS = 1916, 482
W, H = 1920, 966      # the page, as Electron renders it
FRAMES = 40           # per mode (the first one draws everything)
Y, X = np.mgrid[0:H, 0:W].astype(np.float32)
U, V = X / W, Y / H


def plasma(t):
    v = (np.sin(U * 9 + t * 2.1) + np.sin(V * 7 - t * 1.7) + np.sin((U + V) * 6 + t * 1.3)
         + np.sin(np.hypot(U - 0.5, V - 0.5) * 14 - t * 2.5))
    return np.stack([(0.5 + 0.5 * np.sin(v * 1.7 + k)) * 255 for k in (0.0, 2.1, 4.2)], -1).astype(np.uint8)


def frame(mode, k, rng):
    t = k / 60
    if mode == "noise":
        return rng.integers(0, 256, (H, W, 3), dtype=np.uint8)
    if mode == "plasma":
        return plasma(t)
    if mode == "half":
        f = plasma(t)
        f[:, W // 2:] = (31, 36, 51)
        return f
    if mode == "bars":
        b = np.floor(U * 24 + t * 3)
        return np.stack([(0.5 + 0.5 * np.sin(b * 0.9 + k2)) * 255 for k2 in (0.0, 2.0, 4.0)], -1).astype(np.uint8)
    raise ValueError(mode)


def main():
    out_dir = os.path.join(HERE, "frames")
    os.makedirs(out_dir, exist_ok=True)
    rng = np.random.default_rng(1)
    for mode in ("noise", "plasma", "half", "bars"):
        r = Renderer(COLS, ROWS, color="24bit", charset="blocks", dual=True, quant=8, thr=8, budget=0, gap=4,
                     fit="stretch", native=False, levels=True, dither=True, boost=0.5)
        t0 = time.perf_counter()
        sizes = []
        with open(os.path.join(out_dir, mode + ".bin"), "wb") as f:
            for k in range(FRAMES):
                data = r.render(frame(mode, k, rng))
                f.write(data)
                sizes.append(len(data))
        np.array(sizes, np.uint32).tofile(os.path.join(out_dir, mode + ".idx"))
        print(f"{mode:7} {FRAMES} frames, {sum(sizes) / 1e6:7.1f} MB, {np.mean(sizes[1:]) / 1e6:5.2f} MB/frame "
              f"(after the first), {time.perf_counter() - t0:5.1f} s, backend {r.backend.name}")


if __name__ == "__main__":
    main()
