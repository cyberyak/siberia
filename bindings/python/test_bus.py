"""Python binding test: a Python master process and a Python follower/controller over loopback multicast.
Run via `make test-bus` (needs build/libsiberia_bus.dylib)."""
import os
import subprocess
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from siberia_bus import Bus, ROLE_CLOCK_SOURCE, ROLE_CUE_RECEIVER, ROLE_PARAM_PUBLISHER, ROLE_CLOCK_FOLLOWER, ROLE_CUE_SENDER, ROLE_PARAM_CONTROLLER

# The master child must use the follower's port: the follower picks it and passes it down.
PORT = int(os.environ.get("SBUS_TEST_PORT") or 47950 + os.getpid() % 40)
os.environ["SBUS_TEST_PORT"] = str(PORT)


def master():
    b = Bus("pymaster", "Py master", "t", port=PORT, clock_rank=2,
            roles=ROLE_CLOCK_SOURCE | ROLE_CUE_RECEIVER | ROLE_PARAM_PUBLISHER)
    b.param_add("level", writable=True)
    b.clock_set(120.0, 0.0, True, True)
    b.ports([{"direction": "out", "kind": "stream", "name": "main", "project": "t"},
             {"direction": "out", "kind": 23, "name": "future"}], "Py master · cue 1")
    end = time.time() + 12
    while time.time() < end:
        for _ in b.events(20):
            pass
    b.close()


def follower():
    child = subprocess.Popen([sys.executable, "-I", os.path.abspath(__file__), "master"])
    try:
        b = Bus("pyfollower", "Py follower", "t", port=PORT,
                roles=ROLE_CLOCK_FOLLOWER | ROLE_CUE_SENDER | ROLE_PARAM_CONTROLLER)
        peer = None
        got = []  # PORTS callbacks may fire during discovery already
        b.on_ports(lambda sender, info: got.append((sender, info)))
        end = time.time() + 6
        while time.time() < end and not peer:
            list(b.events(50))
            peer = next((p for p in b.peers() if p["app"] == "pymaster"), None)
        assert peer, "discovery of the python master"
        # PORTS: the master's list arrives through on_ports, with the unknown kind kept as a number in JSON
        b.ports([{"direction": "in", "kind": "stream", "name": "main", "project": "t", "status": "stale"}], "Py follower")
        end = time.time() + 3
        # the master first announces an empty list (after HELLO), then the real one: a change is a new event
        while time.time() < end and not any(i["ports"] for _, i in got):
            list(b.events(50))
        full = [(s, i) for s, i in got if i["ports"]]
        assert full and full[0][0] == peer["sender_id"], got
        info = full[0][1]
        assert info["state"] == "Py master · cue 1", info
        assert info["ports"][0] == {"direction": "out", "kind": "stream", "name": "main", "project": "t", "tag": "", "status": "live"}, info
        assert info["ports"][1]["kind"] == 23, info
        assert b.peer_ports(peer["sender_id"])["ports"] == info["ports"]
        own = b.peer_ports(0)
        assert own["state"] == "Py follower" and own["ports"][0]["status"] == "stale", own
        time.sleep(2)
        beat = b.beat()
        assert beat and beat["have"] and abs(beat["tempo"] - 120.0) < 0.01, beat
        b.param_set(peer["sender_id"], "level", 0.5, 0, True)
        b.cue_go("go", peer["sender_id"])
        list(b.events(300))
        b.close()
        print("python binding test passed")
    finally:
        child.terminate()
        child.wait()


if __name__ == "__main__":
    master() if len(sys.argv) > 1 and sys.argv[1] == "master" else follower()
