"""The compiled encoder (native/codec.c). LIB is None when there is none for this computer; reelds.py
then uses its own, much slower, NumPy encoder. REELDS_NATIVE=0 forces that."""
import ctypes as C
import os
import sys
from pathlib import Path

import numpy as np

VERSION = 1


def _load():
    if os.environ.get("REELDS_NATIVE") == "0":
        return None
    ext = {"win32": "dll", "darwin": "dylib"}.get(sys.platform, "so")
    try:
        lib = C.CDLL(str(Path(__file__).resolve().with_name(f"reelds_codec.{ext}")))
        if lib.rds_version() != VERSION:
            return None
    except (OSError, AttributeError):
        return None
    lib.rds_new.restype = C.c_void_p
    lib.rds_new.argtypes = [C.c_int, C.c_double, C.c_double, C.c_void_p]
    lib.rds_free.argtypes = [C.c_void_p]
    lib.rds_palette.argtypes = [C.c_void_p, C.c_void_p]
    lib.rds_bound.argtypes = [C.c_void_p]
    lib.rds_gop.restype = C.c_int64
    lib.rds_gop.argtypes = [C.c_void_p, C.c_void_p, C.c_int, C.c_double, C.c_void_p]
    lib.rds_build_palette.argtypes = [C.c_void_p, C.c_int, C.c_int, C.c_void_p]
    lib.rds_simd(1)
    return lib


LIB = _load()


class NativeEncoder:
    def __init__(self, height, lam, skip_max, pattern):
        """pattern: 4x4 dither offsets"""
        self.H = height
        # no offset lands on a half, so rounding it first is the same as rounding pixel + offset
        d = np.round(np.asarray(pattern)).astype(np.int32).reshape(16)
        self.ptr = LIB.rds_new(height, lam, skip_max, d.ctypes.data)
        if not self.ptr:
            raise MemoryError("encoder")
        self.bound = LIB.rds_bound(self.ptr)
        self.out = np.empty(0, np.uint8)

    def __del__(self):
        if getattr(self, "ptr", None):
            LIB.rds_free(self.ptr)
            self.ptr = None

    def build_palette(self, frames):
        c5 = np.empty((256, 3), np.uint8)
        if LIB.rds_build_palette(frames.ctypes.data, len(frames), self.H, c5.ctypes.data) < 0:
            raise MemoryError("palette")
        return c5

    def set_palette(self, c5):
        c5 = np.ascontiguousarray(c5, np.uint8)
        LIB.rds_palette(self.ptr, c5.ctypes.data)

    def encode_gop(self, frames, budget):
        """frames: contiguous (n, H, 256, 3) uint8. Returns the bytes for the file, valid until the next call."""
        if len(self.out) < self.bound * len(frames):
            self.out = np.empty(self.bound * len(frames), np.uint8)
        n = LIB.rds_gop(self.ptr, frames.ctypes.data, len(frames), budget, self.out.ctypes.data)
        return memoryview(self.out)[:n]
