"""Python binding for the Siberia Bus reference library (ctypes over libsiberia_bus.dylib).

    bus = Bus("videomancer", "Simulator", port=47800)
    bus.param_add("level", writable=True)
    for ev in bus.events(100): ...
    bus.beat()  -> dict or None
"""
import ctypes as C
import json
import os

_HERE = os.path.dirname(os.path.abspath(__file__))
_LIB = os.environ.get("SIBERIA_BUS_LIB") or os.path.join(_HERE, "..", "..", "build", "libsiberia_bus.dylib")

ROLE_CLOCK_SOURCE, ROLE_CLOCK_FOLLOWER, ROLE_CUE_SENDER, ROLE_CUE_RECEIVER = 1, 2, 4, 8
ROLE_PARAM_PUBLISHER, ROLE_PARAM_CONTROLLER, ROLE_FEED_PUBLISHER, ROLE_FEED_SUBSCRIBER = 16, 32, 64, 128
CUE_GO = 0x0401


class _Config(C.Structure):
    _fields_ = [("app", C.c_char_p), ("name", C.c_char_p), ("project", C.c_char_p), ("tag", C.c_char_p),
                ("iface", C.c_char_p), ("group", C.c_char_p), ("port", C.c_uint16), ("clock_rank", C.c_uint8),
                ("roles", C.c_uint32), ("output_latency_us", C.c_uint32), ("host_id", C.c_uint64), ("auto_ack", C.c_int)]


class _Beat(C.Structure):
    _fields_ = [("have", C.c_int), ("is_master", C.c_int), ("master", C.c_uint64), ("playing", C.c_int),
                ("tempo", C.c_double), ("beat", C.c_double), ("phase", C.c_double),
                ("bar", C.c_uint32), ("beat_in_bar", C.c_uint32), ("timeline", C.c_uint32)]


class _Port(C.Structure):
    _fields_ = [("direction", C.c_uint8), ("kind", C.c_uint8), ("raw_kind", C.c_uint8), ("status", C.c_uint8),
                ("name", C.c_char * 64), ("project", C.c_char * 64), ("tag", C.c_char * 64)]


MAX_PORTS = 64

# sbus_event is large and only read through sbus_event_json; oversize buffer is safe.
_EV_SIZE = 4096
_STATE_MAX = 65536  # SBUS_STATE_MAX_JSON


def _lib():
    lib = C.CDLL(_LIB)
    lib.sbus_open.restype = C.c_void_p
    lib.sbus_open.argtypes = [C.POINTER(_Config)]
    lib.sbus_close.argtypes = [C.c_void_p]
    lib.sbus_now_ns.restype = C.c_uint64
    lib.sbus_sender_id.restype = C.c_uint64
    lib.sbus_sender_id.argtypes = [C.c_void_p]
    lib.sbus_poll.argtypes = [C.c_void_p, C.c_void_p, C.c_int]
    lib.sbus_event_json.argtypes = [C.c_void_p, C.c_char_p, C.c_size_t]
    lib.sbus_event_free.argtypes = [C.c_void_p]
    lib.sbus_state_publish.argtypes = [C.c_void_p, C.c_char_p, C.c_char_p, C.c_size_t]
    lib.sbus_state_subscribe.argtypes = [C.c_void_p, C.c_char_p]
    lib.sbus_state_get.argtypes = [C.c_void_p, C.c_uint64, C.c_char_p, C.c_char_p, C.c_size_t, C.c_void_p]
    lib.sbus_peers_json.argtypes = [C.c_void_p, C.c_char_p, C.c_size_t]
    lib.sbus_map_json.argtypes = [C.c_void_p, C.c_char_p, C.c_size_t]
    lib.sbus_map_own.argtypes = [C.c_void_p, C.c_int, C.c_uint32]
    lib.sbus_map_remote_edits.argtypes = [C.c_void_p, C.c_int]
    lib.sbus_map_apply_text.argtypes = [C.c_void_p, C.c_char_p, C.POINTER(C.c_uint32)]
    lib.sbus_map_send_text.argtypes = [C.c_void_p, C.c_uint64, C.c_char_p]
    lib.sbus_beat_at.argtypes = [C.c_void_p, C.c_uint64, C.POINTER(_Beat)]
    lib.sbus_clock_set.argtypes = [C.c_void_p, C.c_double, C.c_double, C.c_int, C.c_int, C.c_int, C.c_char_p]
    lib.sbus_param_add.argtypes = [C.c_void_p, C.c_char_p, C.c_char_p, C.c_char_p, C.c_char_p, C.c_int, C.c_int,
                                   C.c_float, C.c_float, C.c_float]
    lib.sbus_param_publish.argtypes = [C.c_void_p, C.c_int, C.c_float]
    lib.sbus_param_subscribe.argtypes = [C.c_void_p, C.c_uint64, C.c_int]
    lib.sbus_param_set.argtypes = [C.c_void_p, C.c_uint64, C.c_char_p, C.c_float, C.c_uint32, C.c_int]
    lib.sbus_peer_param.argtypes = [C.c_void_p, C.c_uint64, C.c_char_p, C.POINTER(C.c_float)]
    lib.sbus_cue_send.argtypes = [C.c_void_p, C.c_int, C.c_uint64, C.c_char_p, C.c_char_p, C.c_double, C.c_uint64,
                                  C.c_uint32, C.c_uint32, C.c_int, C.c_int, C.c_int, C.c_int]
    lib.sbus_ports_from_json.argtypes = [C.c_char_p, C.POINTER(C.c_uint32), C.POINTER(C.c_int), C.POINTER(C.c_int),
                                         C.c_char_p, C.POINTER(_Port), C.c_int]
    lib.sbus_ports.argtypes = [C.c_void_p, C.POINTER(_Port), C.c_int, C.c_char_p]
    lib.sbus_peer_ports_json.argtypes = [C.c_void_p, C.c_uint64, C.c_char_p, C.c_size_t]
    return lib


class Bus:
    def __init__(self, app, name="", project="", tag="", port=0, clock_rank=0, roles=0, auto_ack=1, host_id=0):
        self._l = _lib()
        cfg = _Config(app.encode(), name.encode(), project.encode(), tag.encode(), None, None, port, clock_rank,
                      roles, 0, host_id, auto_ack)
        self._b = self._l.sbus_open(C.byref(cfg))
        if not self._b:
            raise OSError("cannot open the Siberia Bus")
        self._ev = C.create_string_buffer(_EV_SIZE)
        self._ports_cbs = []
        self._out = C.create_string_buffer(6 * _STATE_MAX + 4096)  # a STATE payload can be escaped up to 6x

    @property
    def sender_id(self):
        return self._l.sbus_sender_id(self._b)

    def now_ns(self):
        return self._l.sbus_now_ns()

    def poll(self, timeout_ms=0):
        """Next event as a dict (spec JSON form) or None."""
        if not self._l.sbus_poll(self._b, self._ev, timeout_ms):
            return None
        try:
            self._l.sbus_event_json(self._ev, self._out, len(self._out))
            ev = json.loads(self._out.value.decode(errors="replace"))  # wire strings are not checked UTF-8
        finally:
            self._l.sbus_event_free(self._ev)  # a STATE event owns its payload
        if ev.get("type") == "PORTS" and self._ports_cbs:
            sender = int(ev["from"], 16)
            info = self.peer_ports(sender)
            if info:
                for cb in list(self._ports_cbs):
                    cb(sender, info)
        return ev

    def state_publish(self, topic, payload):
        """Publish named JSON state (retained, re-sent to peers that join). payload: str, bytes or a JSON-able object.
        Returns the revision, or -1 when refused (bad topic, not UTF-8, empty, over 64 KB)."""
        if not isinstance(payload, (str, bytes)):
            payload = json.dumps(payload)
        data = payload.encode() if isinstance(payload, str) else payload
        return self._l.sbus_state_publish(self._b, topic.encode(), data, len(data))

    def state_subscribe(self, prefix=""):
        return self._l.sbus_state_subscribe(self._b, prefix.encode())

    def state_get(self, sender, topic):
        """Latest cached JSON text of (sender, topic), or None."""
        buf = C.create_string_buffer(_STATE_MAX + 1)
        n = self._l.sbus_state_get(self._b, sender, topic.encode(), buf, len(buf), None)
        return buf.raw[:n].decode(errors="replace") if n >= 0 else None

    def events(self, timeout_ms=0):
        while True:
            ev = self.poll(timeout_ms)
            if ev is None:
                return
            yield ev

    def peers(self):
        out = C.create_string_buffer(81920)
        self._l.sbus_peers_json(self._b, out, len(out))
        peers = json.loads(out.value.decode(errors="replace") or "[]")
        for p in peers:
            p["sender_id"] = int(p["sender"], 16)  # JSON carries ids as hex strings
        return peers

    def map_table(self):
        """The mapping table as a dict: owner, generation, owner_away, mappings (owner or viewer view)."""
        out = C.create_string_buffer(262144)
        self._l.sbus_map_json(self._b, out, len(out))
        return json.loads(out.value.decode(errors="replace"))

    def map_own(self, remote_edits=True, generation=0):
        """Become the mapping owner (the console). Returns False if another owner is on the bus (stay a viewer)."""
        return self._l.sbus_map_own(self._b, int(remote_edits), generation) == 0

    def map_remote_edits(self, on):
        self._l.sbus_map_remote_edits(self._b, int(on))

    def map_set(self, text, owner=0):
        """Acknowledged MAP_SET to the owner, e.g. 'op=add src=param|show|a|x dst=param|vrs|b|y gain=1'.
        Returns the seq (the ACK arrives as an ACK event), or None."""
        seq = self._l.sbus_map_send_text(self._b, owner, text.encode())
        return None if seq < 0 else seq

    def map_apply(self, text):
        """The owner's own edit, same text as map_set. Returns (status, id): status is an ACK status
        (1 done, 2 unknown, 5 malformed), -1 if this app is not the owner."""
        rid = C.c_uint32(0)
        st = self._l.sbus_map_apply_text(self._b, text.encode(), C.byref(rid))
        return st, rid.value

    def beat(self, local_ns=None):
        bt = _Beat()
        if not self._l.sbus_beat_at(self._b, local_ns or self.now_ns(), C.byref(bt)) or not bt.have:
            return None
        return {f: getattr(bt, f) for f, _ in _Beat._fields_}

    def clock_set(self, tempo, beat=0.0, playing=True, new_timeline=False, source=1, source_name="python"):
        self._l.sbus_clock_set(self._b, tempo, beat, int(playing), int(new_timeline), source, source_name.encode())

    def param_add(self, key, label="", group="", unit="", kind=0, writable=False, lo=0.0, hi=1.0, default=0.0):
        return self._l.sbus_param_add(self._b, key.encode(), (label or key).encode(), group.encode(), unit.encode(),
                                      kind, 1 if writable else 0, lo, hi, default)

    def param_publish(self, index, value):
        return self._l.sbus_param_publish(self._b, index, value)

    def param_subscribe(self, target, rate_hz=10):
        return self._l.sbus_param_subscribe(self._b, target, rate_hz)

    def param_set(self, target, key, value, ramp_ms=0, discrete=False):
        return self._l.sbus_param_set(self._b, target, key.encode(), value, ramp_ms, int(discrete))

    def peer_param(self, sender, key):
        v = C.c_float()
        return v.value if self._l.sbus_peer_param(self._b, sender, key.encode(), C.byref(v)) == 0 else None

    def cue_go(self, key, target=0, target_app="", at_beat=0.0, at_ns=0, timeline=0, fade_ms=0):
        return self._l.sbus_cue_send(self._b, CUE_GO, target, key.encode(), target_app.encode(), at_beat, at_ns,
                                     timeline, fade_ms, 0, 0, 0, 0)

    def ports(self, entries, state=""):
        """Publish this app's ports (spec PORTS). Each entry is a dict
        {direction: 'in'|'out', kind: 'stream'|'bank'|'param'|'display'|'universe'|'audio'|'midi'|'osc'|'camera'|'other' (or a number),
         name, project='', tag='', status: 'live'|'stale'|'missing'}. An unchanged list is not sent again."""
        body = [dict({"project": "", "tag": "", "status": "live"}, **e) for e in entries]
        buf = (_Port * MAX_PORTS)()
        gen, page, pages, st = C.c_uint32(), C.c_int(), C.c_int(), C.create_string_buffer(64)
        n = self._l.sbus_ports_from_json(json.dumps({"ports": body}, ensure_ascii=False).encode(), C.byref(gen), C.byref(page), C.byref(pages),
                                         st, buf, MAX_PORTS)
        if n < 0:
            raise ValueError("ports: not a list of ports, or more than %d" % MAX_PORTS)
        return self._l.sbus_ports(self._b, buf, n, state.encode())

    def on_ports(self, callback):
        """callback(sender_id, {'generation', 'state', 'ports': [...]}) when a peer's complete list arrives (from poll/events)."""
        self._ports_cbs.append(callback)

    def peer_ports(self, sender=0):
        """A peer's last complete list as {'generation', 'state', 'ports'}, or None. sender 0 = this app's own."""
        out = C.create_string_buffer(81920)
        if self._l.sbus_peer_ports_json(self._b, sender, out, len(out)) < 0:
            return None
        o = json.loads(out.value.decode(errors="replace"))
        return {"generation": o["generation"], "state": o["state"], "ports": o["ports"]}

    def close(self):
        if self._b:
            self._l.sbus_close(self._b)
            self._b = None
