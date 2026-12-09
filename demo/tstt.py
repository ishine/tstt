"""ctypes binding for libtstt (build it with `make shared`).

Only what the demo needs: load / transcribe / info / free. ctypes.CDLL releases the GIL during each call, so a
transcription running in a worker thread does not block the asyncio event loop.
"""
import ctypes
import os
import sys

import numpy as np

ENGINE_DIR = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
LIB_NAME = "libtstt.dylib" if sys.platform == "darwin" else "libtstt.so"
LIB_PATH = os.environ.get("TSTT_LIB", os.path.join(ENGINE_DIR, "build", LIB_NAME))

_lib = None


def lib():
    global _lib
    if _lib is None:
        if not os.path.exists(LIB_PATH):
            raise FileNotFoundError(f"{LIB_PATH} not found: run `make shared` in {ENGINE_DIR}")
        L = ctypes.CDLL(LIB_PATH)
        # restype c_void_p matters: the ctypes default (c_int) would truncate the 64-bit model pointer.
        L.tstt_load_ex.argtypes = [ctypes.c_char_p, ctypes.c_int]
        L.tstt_load_ex.restype = ctypes.c_void_p
        L.tstt_free.argtypes = [ctypes.c_void_p]
        L.tstt_free.restype = None
        L.tstt_info.argtypes = [ctypes.c_void_p]
        L.tstt_info.restype = ctypes.c_char_p
        L.tstt_transcribe.argtypes = [ctypes.c_void_p, ctypes.POINTER(ctypes.c_float), ctypes.c_int,
                                      ctypes.c_char_p, ctypes.c_size_t]
        L.tstt_transcribe.restype = ctypes.c_int
        L.tstt_set_language.argtypes = [ctypes.c_void_p, ctypes.c_char_p]
        L.tstt_set_language.restype = ctypes.c_int
        _lib = L
    return _lib


MAX_SAMPLES = 16000 * 3600


class Model:
    """One loaded .tstt model. Not thread-safe (the engine owns scratch state): call it from one thread at a time."""

    def __init__(self, path, flags=0):
        self.path = path
        self.name = os.path.basename(path)
        self._h = lib().tstt_load_ex(path.encode(), flags)
        if not self._h:
            raise RuntimeError(f"tstt_load_ex failed for {path} (see stderr)")
        self.info = lib().tstt_info(self._h).decode()
        self._out = ctypes.create_string_buffer(1 << 16)

    def transcribe(self, audio):
        """audio: 1-D float32 array of 16 kHz samples in [-1, 1]. Returns the lowercase transcript."""
        a = np.ascontiguousarray(audio, dtype=np.float32)
        if a.ndim != 1 or len(a) > MAX_SAMPLES:
            raise ValueError("audio must be 1-D and at most 1 hour")
        n = lib().tstt_transcribe(self._h, a.ctypes.data_as(ctypes.POINTER(ctypes.c_float)), len(a),
                                  self._out, len(self._out))
        if n < 0:
            raise RuntimeError("tstt_transcribe failed (NaN/Inf input or out of memory)")
        return self._out.value.decode("utf-8", "replace")

    def set_language(self, lang):
        """Cohere Transcribe 2 models: "en", "de", ... or "auto" (detect). Other models ignore it."""
        if lib().tstt_set_language(self._h, (lang or "auto").encode()) != 0:
            raise ValueError(f"unsupported language {lang!r}")

    def close(self):
        if self._h:
            lib().tstt_free(self._h)
            self._h = None

    def __del__(self):
        try:
            self.close()
        except Exception:
            pass
