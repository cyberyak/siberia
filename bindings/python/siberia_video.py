"""Siberia Video for Python (ctypes over build/libsiberia.dylib): publish and subscribe to GPU frames.

    pub = Publisher("sim", 1920, 1080, max_subscribers=2)
    f = pub.begin()                    # None if no buffer is free
    f.pixels()[:4] = b"\\x00\\x00\\xff\\xff"
    pub.commit(f)
    sub = Subscriber("sim")
    f = sub.acquire()                  # a Frame, or None if nothing new; raises Resized/Closed
    ...; sub.release()
"""
import ctypes
import os

_here = os.path.dirname(os.path.abspath(__file__))
_lib = ctypes.CDLL(os.environ.get("SIBERIA_LIB", os.path.join(_here, "..", "..", "build", "libsiberia.dylib")))
_io = ctypes.CDLL("/System/Library/Frameworks/IOSurface.framework/IOSurface")

OK, NO_NEW_FRAME, NO_FREE_SLOT, BUSY, CLOSED, RESIZED = 0, 1, 2, 3, 4, 5
vp = ctypes.c_void_p


class _Frame(ctypes.Structure):
    _fields_ = [("surface", vp), ("slot", ctypes.c_uint32), ("sequence", ctypes.c_uint64), ("time_ns", ctypes.c_uint64)]


class _Format(ctypes.Structure):
    _fields_ = [("width", ctypes.c_uint32), ("height", ctypes.c_uint32), ("pixel_format", ctypes.c_uint32),
                ("bytes_per_pixel", ctypes.c_uint32), ("color_space", ctypes.c_uint32)]


class _Meta(ctypes.Structure):
    _fields_ = [("color_space", ctypes.c_uint32), ("alpha", ctypes.c_uint32), ("fps_milli", ctypes.c_uint32),
                ("app", ctypes.c_char * 32), ("tag", ctypes.c_char * 64)]


_lib.siberia_now_ns.restype = ctypes.c_uint64
for n, a in {
    "siberia_publisher_create": [ctypes.c_char_p, ctypes.POINTER(_Format), ctypes.c_int, ctypes.POINTER(vp)],
    "siberia_publisher_replace": [vp, ctypes.POINTER(_Format), ctypes.c_int, ctypes.POINTER(vp)],
    "siberia_publisher_destroy": [vp],
    "siberia_publisher_begin": [vp, ctypes.POINTER(_Frame)],
    "siberia_publisher_commit": [vp, ctypes.POINTER(_Frame)],
    "siberia_publisher_cancel": [vp, ctypes.POINTER(_Frame)],
    "siberia_publisher_set_meta": [vp, ctypes.POINTER(_Meta)],
    "siberia_subscriber_connect": [ctypes.c_char_p, ctypes.POINTER(vp)],
    "siberia_subscriber_close": [vp],
    "siberia_subscriber_reconnect": [vp],
    "siberia_subscriber_format": [vp, ctypes.POINTER(_Format)],
    "siberia_subscriber_meta": [vp, ctypes.POINTER(_Meta)],
    "siberia_subscriber_acquire": [vp, ctypes.POINTER(_Frame)],
    "siberia_subscriber_release": [vp],
}.items():
    getattr(_lib, n).argtypes = a
_io.IOSurfaceLock.argtypes = [vp, ctypes.c_uint32, vp]
_io.IOSurfaceUnlock.argtypes = [vp, ctypes.c_uint32, vp]
_io.IOSurfaceGetBaseAddress.argtypes = [vp]
_io.IOSurfaceGetBaseAddress.restype = vp
_io.IOSurfaceGetBytesPerRow.argtypes = [vp]
_io.IOSurfaceGetBytesPerRow.restype = ctypes.c_size_t
_io.IOSurfaceGetHeight.argtypes = [vp]
_io.IOSurfaceGetHeight.restype = ctypes.c_size_t


class Error(Exception):
    pass


class Closed(Error):
    pass


class Resized(Error):
    """The publisher recreated the stream: call Subscriber.reconnect()."""


def now_ns():
    return _lib.siberia_now_ns()


def _check(status):
    if status < 0:
        raise Error("siberia error %d" % status)
    return status


class Frame:
    """One frame; pixels() is a writable memoryview over the IOSurface (zero copy)."""

    def __init__(self, raw):
        self._raw, self.slot, self.sequence, self.time_ns = raw, raw.slot, raw.sequence, raw.time_ns

    def pixels(self):
        s = self._raw.surface
        _io.IOSurfaceLock(s, 0, None)
        size = _io.IOSurfaceGetBytesPerRow(s) * _io.IOSurfaceGetHeight(s)
        buf = (ctypes.c_char * size).from_address(_io.IOSurfaceGetBaseAddress(s))
        return memoryview(buf).cast("B")

    def unlock(self):
        _io.IOSurfaceUnlock(self._raw.surface, 0, None)


class Publisher:
    def __init__(self, name, width, height, max_subscribers=1, pixel_format=0x42475241, bytes_per_pixel=4):
        """pixel_format is a four-character code: 'BGRA' (default) or 'R10k' (0x52313069) for 10-bit."""
        self._name = name.encode()
        self._h = vp()
        f = _Format(width, height, pixel_format, bytes_per_pixel, 0)
        _check(_lib.siberia_publisher_create(self._name, ctypes.byref(f), max_subscribers, ctypes.byref(self._h)))
        self._max = max_subscribers

    def set_meta(self, color_space=0, alpha=0, fps_milli=0, app="", tag=""):
        m = _Meta(color_space, alpha, fps_milli, app.encode()[:31], tag.encode()[:63])
        _check(_lib.siberia_publisher_set_meta(self._h, ctypes.byref(m)))

    def resize(self, width, height, pixel_format=0x42475241, bytes_per_pixel=4):
        f = _Format(width, height, pixel_format, bytes_per_pixel, 0)
        _check(_lib.siberia_publisher_replace(self._h, ctypes.byref(f), self._max, ctypes.byref(self._h)))

    def begin(self):
        raw = _Frame()
        st = _lib.siberia_publisher_begin(self._h, ctypes.byref(raw))
        return Frame(raw) if st == OK else None

    def commit(self, frame):
        frame.unlock()
        _check(_lib.siberia_publisher_commit(self._h, ctypes.byref(frame._raw)))

    def close(self):
        if self._h:
            _lib.siberia_publisher_destroy(self._h)
            self._h = vp()

    def __del__(self):
        self.close()


class Subscriber:
    def __init__(self, name):
        self._name = name.encode()
        self._h = vp()
        _check(_lib.siberia_subscriber_connect(self._name, ctypes.byref(self._h)))
        self._held = None

    def format(self):
        f = _Format()
        _lib.siberia_subscriber_format(self._h, ctypes.byref(f))
        return f.width, f.height, f.pixel_format

    def meta(self):
        m = _Meta()
        _check(_lib.siberia_subscriber_meta(self._h, ctypes.byref(m)))
        return {"color_space": m.color_space, "alpha": m.alpha, "fps_milli": m.fps_milli,
                "app": m.app.decode(errors="replace"), "tag": m.tag.decode(errors="replace")}

    def acquire(self):
        raw = _Frame()
        st = _lib.siberia_subscriber_acquire(self._h, ctypes.byref(raw))
        if st == NO_NEW_FRAME:
            return None
        if st == CLOSED:
            raise Closed()
        if st == RESIZED:
            raise Resized()
        _check(st)
        self._held = Frame(raw)
        return self._held

    def release(self):
        if self._held:
            self._held.unlock()
            self._held = None
        _lib.siberia_subscriber_release(self._h)

    def reconnect(self):
        self._held = None
        _check(_lib.siberia_subscriber_reconnect(self._h))

    def close(self):
        if self._h:
            _lib.siberia_subscriber_close(self._h)
            self._h = vp()

    def __del__(self):
        self.close()
