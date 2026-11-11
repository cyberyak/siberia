"""SIB-40: bad UTF-8 from a LAN peer must not make poll()/peers()/peer_ports() raise.
A peer whose HELLO name carries byte 0x9B, and a peer whose ports carry an emoji (a surrogate pair in JSON)."""
import ctypes as C
import os
import subprocess
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import siberia_bus as sb
from siberia_bus import Bus

PORT = int(os.environ.get("SBUS_TEST_PORT") or 47910 + os.getpid() % 40)


def raw_bus(app, name):
    """A Bus whose HELLO name is raw bytes (not valid UTF-8), as any LAN host could send."""
    b = Bus.__new__(Bus)
    b._l = sb._lib()
    cfg = sb._Config(app, name, b"t", b"", None, None, PORT, 0, 0, 0, 0, 1)
    b._b = b._l.sbus_open(C.byref(cfg))
    assert b._b, "open"
    b._ev = C.create_string_buffer(sb._EV_SIZE)
    b._ports_cbs = []
    b._out = C.create_string_buffer(6 * sb._STATE_MAX + 4096)
    return b


class _FakeLib:
    """Stands in for the C library: hands back JSON with a raw 0x9B byte, as the C side copies wire strings byte for byte."""
    def __init__(self, json_bytes):
        self.j = json_bytes

    def _put(self, out):
        C.memmove(out, self.j + b"\0", len(self.j) + 1)

    def sbus_poll(self, b, ev, t): return 1
    def sbus_event_json(self, ev, out, n): self._put(out)
    def sbus_event_free(self, ev): pass
    def sbus_peers_json(self, b, out, n): self._put(out)
    def sbus_peer_ports_json(self, b, s, out, n): self._put(out); return 0


def offline():
    """No network needed: the decode paths and the C JSON reader."""
    b = Bus.__new__(Bus)
    b._ev, b._ports_cbs, b._b = C.create_string_buffer(16), [], None
    b._out = C.create_string_buffer(4096)
    b._l = _FakeLib(b'[{"sender":"0000000000000001","app":"x","name":"bad \x9b name"}]')
    assert b.peers()[0]["name"] == "bad � name"
    b._l = _FakeLib(b'{"type":"CUE_GO","from":"01","key":"k\x9b"}')
    assert b.poll()["key"] == "k�"
    b._l = _FakeLib(b'{"generation":1,"state":"s\x9b","ports":[]}')
    assert b.peer_ports(1)["state"] == "s�"
    # the C reader: a \u surrogate pair becomes one 4-byte UTF-8 sequence, a lone surrogate is dropped
    lib = sb._lib()
    buf = (sb._Port * 2)()
    gen, page, pages, st = C.c_uint32(), C.c_int(), C.c_int(), C.create_string_buffer(64)
    js = b'{"ports":[{"direction":"out","kind":"stream","name":"cue \\ud83c\\udf9b"},{"direction":"out","kind":"stream","name":"a\\ud83cb\\udf9bc"}]}'
    assert lib.sbus_ports_from_json(js, C.byref(gen), C.byref(page), C.byref(pages), st, buf, 2) == 2
    assert buf[0].name == "cue \U0001F39B".encode(), buf[0].name
    assert buf[1].name == b"abc", buf[1].name
    print("ok utf8 offline")


def child(kind):
    if kind == "bad":
        b = raw_bus(b"pybad", b"bad \x9b name")
    else:
        b = Bus("pyemoji", "Py emoji", "t", port=PORT)
        b.ports([{"direction": "out", "kind": "stream", "name": "cue \U0001F39B"}], "cue \U0001F39B")
    end = time.time() + 8
    while time.time() < end:
        list(b.events(20))
    b.close()


def main():
    os.environ["SBUS_TEST_PORT"] = str(PORT)
    kids = [subprocess.Popen([sys.executable, "-I", os.path.abspath(__file__), k]) for k in ("bad", "emoji")]
    try:
        me = Bus("pyreader", "Py reader", "t", port=PORT)
        got = []
        me.on_ports(lambda s, i: got.append(i))
        end = time.time() + 6
        seen = {}
        while time.time() < end and not (len(seen) == 2 and any(i["ports"] for i in got)):
            list(me.events(20))
            seen = {p["app"]: p for p in me.peers() if p["app"] in ("pybad", "pyemoji")}
        assert "pybad" in seen and "pyemoji" in seen, seen
        assert seen["pybad"]["name"] == "bad � name", seen["pybad"]
        full = [i for i in got if i["ports"]]
        assert full, got
        assert full[0]["ports"][0]["name"] == "cue \U0001F39B", full[0]
        assert full[0]["state"] == "cue \U0001F39B", full[0]
        me.close()
    finally:
        for k in kids:
            k.kill()
    print("ok utf8")


if __name__ == "__main__":
    if len(sys.argv) > 1 and sys.argv[1] in ("bad", "emoji"):
        child(sys.argv[1])
    else:
        offline()
        if "offline" not in sys.argv:
            main()
