#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Compare Progressive payloads at fixed cadence with 2x2 chroma smoothing.

Run with the path to the built libfreerdp3.so. Uses NumPy, Pillow and
the same deterministic moving scene as TestShadowPredictive.py.
"""
import ctypes as c
from pathlib import Path
import statistics
import sys

import numpy as np

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parents[3] / "server/shadow/test"))
from TestShadowPredictive import movie_frame, still_image

W, H = 512, 320
BGRX32 = 0x20040888


def smooth(rgb):
    # Average chroma inside each block, then add back each pixel's luma.
    rgb = rgb.astype(np.int32)
    avg = (rgb.reshape(H//2, 2, W//2, 2, 3).sum(axis=(1, 3)) + 2) // 4
    avg = avg.repeat(2, 0).repeat(2, 1)
    delta = ((rgb - avg) @ [77, 150, 29] + 128) // 256
    return np.clip(avg + delta[:, :, None], 0, 255).astype(np.uint8)


def encode(lib, frames, level):
    ctx = lib.progressive_context_new(1)
    if not ctx:
        raise RuntimeError("encoder unavailable")
    try:
        if not (lib.progressive_context_set_refinement(ctx, 1, 1)
                and lib.progressive_context_set_compression(ctx, level)):
            raise RuntimeError("compression configuration failed")
        buf = np.full((H, W, 4), 255, np.uint8)
        total = 0
        for rgb in frames:
            buf[:, :, :3] = rgb[:, :, ::-1]
            out, length = c.c_void_p(), c.c_uint32()
            if lib.progressive_compress(ctx, c.c_void_p(buf.ctypes.data), buf.nbytes, BGRX32,
                                        W, H, 4*W, None, c.byref(out), c.byref(length)) != 1:
                raise RuntimeError("compression failed")
            total += length.value
        return total
    finally:
        lib.progressive_context_free(ctx)


def main():
    lib = c.CDLL(sys.argv[1])
    lib.progressive_context_new.restype = c.c_void_p
    for name in ("context_set_refinement", "context_set_compression", "compress", "context_free"):
        getattr(lib, "progressive_" + name).argtypes = [c.c_void_p]
    lib.progressive_context_free.restype = None
    source = np.asarray(still_image(960, 480))
    motion = [np.asarray(movie_frame(i, W, H)) for i in range(30)]
    pan = [source[i:i+H, 7*i:7*i+W] for i in range(30)]
    blend = [np.uint8(a * .65 + b * .35) for a, b in zip(motion, pan)]
    changes = []
    print("scene,level,original_bytes,filtered_bytes,saved_pct")
    for scene, frames in (("motion", motion), ("pan", pan), ("blend", blend)):
        filtered = [smooth(f) for f in frames]
        for level in (1, 2, 4):
            orig = encode(lib, frames, level)
            test = encode(lib, filtered, level)
            saved = (1 - test/orig) * 100
            print(f"{scene},{level},{orig},{test},{saved:.2f}")
            changes.append(saved)
    print(f"median saving {statistics.median(changes):.2f}%", file=sys.stderr)


if __name__ == "__main__":
    main()
