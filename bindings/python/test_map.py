"""Python binding test for MAP owner-side apply and matrix rows (SIB-39): two handles in one process.
Run via `make test-bus` (needs build/libsiberia_bus.dylib)."""
import os
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from siberia_bus import Bus

PORT = 48000 + 200 + os.getpid() % 80
VIEWER = 512


def until(bus, fn, ms):
    end = time.time() + ms / 1000
    while time.time() < end:
        list(bus.events(5))
        r = fn()
        if r:
            return r
    return None


def wait_ack(sender, owner, seq, ms=1000):
    end = time.time() + ms / 1000
    while time.time() < end:
        list(owner.events(0))
        for ev in sender.events(5):
            if ev["type"] == "ACK" and ev.get("acked_seq") == seq:
                return ev
    return None


def main():
    owner, viewer = Bus("pmo", "pmo", "t", port=PORT), Bus("pmv", "pmv", "t", port=PORT, roles=VIEWER)
    assert until(viewer, lambda: any(p["sender_id"] == owner.sender_id for p in viewer.peers()), 5000), "discovery"
    assert owner.map_own()
    assert viewer.map_apply("op=add src=channel|s|m|a dst=channel|s|m|b")[0] == -1, "a viewer cannot apply"

    t0 = time.time()
    st, rid = owner.map_apply("op=add gain=0.5 src=channel|studio|main|in1 dst=channel|studio|main|out2")
    assert st == 1 and rid > 0, (st, rid)
    assert owner.map_apply("op=add gain=1 src=channel|studio|main|in2 dst=channel|studio|main|out1")[0] == 1
    seen = until(viewer, lambda: (lambda t: t if t["count"] == 2 else None)(viewer.map_table()), 1000)
    assert seen and time.time() - t0 < 1.0, "viewer sees matrix rows within 1 s"
    row = next(m for m in seen["mappings"] if m["id"] == rid)
    assert row["src"]["kind"] == 4 and row["dst"]["kind"] == 4 and row["gain"] == 0.5 and row["dst"]["key"] == "out2", row

    seq = viewer.map_set("op=change gain=0.25 src=channel|studio|main|in1 dst=channel|studio|main|out2")
    ack = wait_ack(viewer, owner, seq)
    assert ack and ack["status"] == 1, ack
    assert owner.map_table()["mappings"][0]["gain"] == 0.25

    gen = owner.map_table()["generation"]
    for bad in ["op=add gain=99 src=channel|s|m|a dst=channel|s|m|b", "op=add gain=1 src=channel|s|m|a dst=param|s|m|b",
                "op=add gain=nan src=param|s|m|a dst=param|s|m|b", "op=add gain=1 src=channel|s|m| dst=channel|s|m|b", "op=bogus"]:
        assert owner.map_apply(bad)[0] == 5, bad
    nack = wait_ack(viewer, owner, viewer.map_set("op=add gain=99 src=channel|s|m|a dst=channel|s|m|b"))
    assert nack and nack["status"] == 5, nack
    after = owner.map_table()
    assert after["generation"] == gen and after["count"] == 2, "malformed edits changed nothing"
    print("test_map.py: ok")


main()
