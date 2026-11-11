"""Python binding test for the Bus STATE message: two handles in one process.
Run via `make test-bus` (needs build/libsiberia_bus.dylib)."""
import json
import os
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from siberia_bus import Bus

PORT = 47900 + 100 + os.getpid() % 80


def wait_state(bus, topic, ms):
    end = time.time() + ms / 1000
    while time.time() < end:
        ev = bus.poll(5)
        if ev and ev["type"] == "state" and ev["topic"] == topic:
            return ev
    return None


def wait_peer(bus, sender):
    end = time.time() + 5
    while time.time() < end:
        list(bus.events(20))
        if any(p["sender_id"] == sender for p in bus.peers()):
            return
    raise AssertionError("discovery")


def main():
    a, b = Bus("psa", "psa", "t", port=PORT), Bus("psb", "psb", "t", port=PORT)
    wait_peer(a, b.sender_id)
    wait_peer(b, a.sender_id)
    assert b.state_subscribe("studio.") == 0

    t0 = time.time()
    assert a.state_publish("studio.health", {"ok": True, "name": "héllo"}) > 0
    ev = wait_state(b, "studio.health", 1000)
    assert ev, "state event"
    assert time.time() - t0 < 0.05, "delivered in %.1f ms" % ((time.time() - t0) * 1000)
    assert ev["from"] == "%016x" % a.sender_id and ev["sender"] == ev["from"]
    assert json.loads(ev["json"]) == {"ok": True, "name": "héllo"}, ev
    assert isinstance(ev["ts"], int)
    assert json.loads(b.state_get(a.sender_id, "studio.health"))["ok"] is True
    assert b.state_get(a.sender_id, "studio.nope") is None

    big = json.dumps({"log": 'xé\n"q"' * 2500})
    assert len(big) > 15000 and a.state_publish("studio.night", big) > 0
    evb = wait_state(b, "studio.night", 1000)
    assert evb and evb["json"] == big, "20 KB rebuilt"

    assert a.state_publish("bad topic", "{}") < 0
    assert a.state_publish("x.y", b"{\"a\":\"\xff\"}") < 0, "non-UTF-8"
    assert a.state_publish("x.y", "") < 0
    assert a.state_publish("x" * 64, "{}") < 0
    assert a.state_publish("x.y", "a" * 65537) < 0

    c = Bus("psc", "psc", "t", port=PORT)
    c.state_subscribe("")
    t1 = time.time()
    assert wait_state(c, "studio.health", 1000), "late joiner"
    assert time.time() - t1 < 1.0
    assert wait_state(c, "studio.night", 1000)["json"] == big
    for x in (a, b, c):
        x.close()
    print("python state test passed")


main()
