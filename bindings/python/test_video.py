"""Python binding check: a child process publishes a 1080p test pattern, this one reads it back.
Also a resize 1080p -> 4K while subscribed. Run: make test-python-video"""
import os
import statistics
import subprocess
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import siberia_video as sv

NAME = sys.argv[2] if len(sys.argv) > 2 else "pytest %d" % os.getpid()


def publish_child():
    pub = sv.Publisher(NAME, 1920, 1080, max_subscribers=1)
    pub.set_meta(color_space=1, alpha=0, fps_milli=60000, app="pytest", tag="pattern")
    print("ready", flush=True)
    end = time.time() + 12
    n = 0
    while time.time() < end:
        f = pub.begin()
        if f is None:
            continue
        px = f.pixels()
        n += 1
        px[0:4] = (n & 0xFFFFFFFF).to_bytes(4, "little")
        px[-4:] = (n & 0xFFFFFFFF).to_bytes(4, "little")
        f.time_ns = sv.now_ns()
        f._raw.time_ns = f.time_ns
        pub.commit(f)
        time.sleep(0.004)
        if n == 400:  # switch to 4K part way through
            pub.resize(3840, 2160)
    pub.close()


def main():
    child = subprocess.Popen([sys.executable, os.path.abspath(__file__), "child", NAME], stdout=subprocess.PIPE, text=True)
    assert child.stdout.readline().strip() == "ready"
    sub = err = None
    for _ in range(100):
        try:
            sub = sv.Subscriber(NAME)
            break
        except sv.Error as e:
            err = e
            time.sleep(0.02)
    assert sub, "could not connect: %s" % err
    assert sub.format()[:2] == (1920, 1080), sub.format()
    meta = sub.meta()
    assert meta["app"] == "pytest" and meta["tag"] == "pattern" and meta["color_space"] == 1, meta
    lat, seen, torn = [], 0, 0
    resized = False
    end = time.time() + 10
    while time.time() < end and not (resized and seen > 20 and sub.format()[0] == 3840):
        try:
            f = sub.acquire()
        except sv.Resized:
            resized = True
            t0 = time.time()
            sub.reconnect()
            continue
        if f is None:
            continue
        now = sv.now_ns()
        px = f.pixels()
        first, last = bytes(px[0:4]), bytes(px[-4:])
        sub.release()
        if first != last:
            torn += 1
        if not resized:
            lat.append((now - f.time_ns) / 1e6)
            seen += 1
        elif sub.format()[0] == 3840:
            seen += 1
    child.kill()
    med = statistics.median(lat)
    print("1080p frames %d, torn %d, median publish->read %.3f ms, resized %s, now %s" % (len(lat), torn, med, resized, sub.format()))
    assert torn == 0 and resized and sub.format()[:2] == (3840, 2160)
    assert len(lat) > 50 and med < 2.0, "round trip %.3f ms" % med
    print("OK")


if __name__ == "__main__":
    publish_child() if len(sys.argv) > 1 and sys.argv[1] == "child" else main()
