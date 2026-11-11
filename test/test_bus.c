/* Conformance test: two processes on one machine over loopback multicast.
 * Child = clock master + parameter publisher. Parent = follower + controller.
 * Measures clock phase error (follower vs master, same host clock) and param/cue latency.
 * usage: test_bus [clock_seconds] */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <math.h>
#include <signal.h>
#include <sys/select.h>
#include <sys/wait.h>
#include <arpa/inet.h>
#include "siberia_bus.h"

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL %s: ", #c); printf(__VA_ARGS__); printf("\n"); fails++; } } while (0)

typedef struct { int kind; double a, b; } report; /* 0 clock sample (a=beat, b=time), 1 param latency ms, 2 cue latency ms */

static void child(int fd, uint16_t port, double secs) {
  sbus_config cfg = {.app = "master", .name = "Master", .project = "t", .tag = "", .port = port, .clock_rank = 2,
                     .roles = SBUS_ROLE_CLOCK_SOURCE | SBUS_ROLE_PARAM_PUBLISHER | SBUS_ROLE_CUE_RECEIVER, .auto_ack = 1};
  sbus *b = sbus_open(&cfg);
  if (!b) _exit(3);
  sbus_param_add(b, "level", "Level", "", "", SBUS_PARAM_FLOAT, SBUS_PF_WRITABLE, 0, 1, 0);
  sbus_clock_set(b, 128.0, 0.0, 1, 1, 1, "master");
  uint64_t t0 = sbus_now_ns(), last = 0;
  while ((sbus_now_ns() - t0) / 1e9 < secs + 6) {
    sbus_event ev;
    while (sbus_poll(b, &ev, 5)) {
      report r = {0};
      if (ev.type == SBUS_PARAM_SET) { r.kind = 1; r.a = (double)(ev.rx_ns - ev.time_ns) / 1e6; write(fd, &r, sizeof r); }
      if (ev.type == SBUS_CUE_GO) { r.kind = 2; r.a = (double)(ev.rx_ns - ev.time_ns) / 1e6; write(fd, &r, sizeof r); }
    }
    uint64_t now = sbus_now_ns();
    if (now - last > 100000000ull) {
      last = now; sbus_beat bt;
      if (sbus_beat_at(b, now, &bt)) { report r = {0, bt.beat, (double)now}; write(fd, &r, sizeof r); }
    }
  }
  sbus_close(b);
  _exit(0);
}

static void test_lan_filter(void) {
  struct { const char *ip; int ok; } c[] = {{"127.0.0.1",1},{"10.1.2.3",1},{"172.16.0.1",1},{"172.31.255.1",1},{"172.32.0.1",0},{"172.15.0.1",0},
    {"192.168.5.5",1},{"192.169.0.1",0},{"169.254.1.1",1},{"169.255.0.1",0},{"8.8.8.8",0},{"11.0.0.1",0},{"203.0.113.9",0}};
  for (unsigned i = 0; i < sizeof c / sizeof *c; i++) {
    struct in_addr a; inet_pton(AF_INET, c[i].ip, &a);
    CHECK(sbus_addr_is_lan(a.s_addr) == c[i].ok, "LAN filter %s expected %d", c[i].ip, c[i].ok);
  }
}
int main(int argc, char **argv) {
  test_lan_filter();
  double secs = argc > 1 ? atof(argv[1]) : 20;
  uint16_t port = (uint16_t)(47900 + getpid() % 90);
  int p[2]; if (pipe(p)) return 2;
  pid_t pid = fork();
  if (pid == 0) { close(p[0]); child(p[1], port, secs); }
  close(p[1]);

  sbus_config cfg = {.app = "follower", .name = "Follower", .project = "t", .tag = "", .port = port,
                     .roles = SBUS_ROLE_CLOCK_FOLLOWER | SBUS_ROLE_PARAM_CONTROLLER | SBUS_ROLE_CUE_SENDER};
  sbus *b = sbus_open(&cfg);
  CHECK(b != NULL, "open");
  if (!b) return 1;

  /* discovery */
  uint64_t master = 0; sbus_peer_info pi[8];
  for (int i = 0; i < 100 && !master; i++) {
    sbus_event ev; while (sbus_poll(b, &ev, 50)) {}
    int n = sbus_peers(b, pi, 8);
    for (int k = 0; k < n; k++) if (!strcmp(pi[k].app, "master")) master = pi[k].sender;
  }
  CHECK(master != 0, "discovery of master");
  if (!master) { kill(pid, 9); return 1; }

  /* let the clock settle, then sample for secs seconds */
  uint64_t t0 = sbus_now_ns();
  double maxerr = 0, sumerr = 0, maxlat = 0; int nerr = 0, nlat = 0, cues = 0, sent_params = 0, sent_cue = 0;
  double lat_cue = 0, lats[256];
  sbus_param_subscribe(b, master, 10);
  while ((sbus_now_ns() - t0) / 1e9 < secs + 4) {
    sbus_event ev; while (sbus_poll(b, &ev, 5)) {}
    double el = (double)(sbus_now_ns() - t0) / 1e9;
    if (el > 2 && el < secs + 2 && sent_params < 50 && (int)(el * 4) > sent_params) {
      sbus_param_set(b, master, "level", (float)(sent_params % 10) / 10, 0, 1); sent_params++;
    }
    if (el > 3 && !sent_cue) { sbus_cue_send(b, SBUS_CUE_GO, master, "go", "", 0, 0, 0, 0, 0, 0, 0, 0); sent_cue = 1; }
    struct { int fd; } x = {p[0]}; (void)x;
    fd_set fs; FD_ZERO(&fs); FD_SET(p[0], &fs); struct timeval tv = {0, 0};
    while (select(p[0] + 1, &fs, NULL, NULL, &tv) > 0) {
      report r; if (read(p[0], &r, sizeof r) != sizeof r) break;
      if (r.kind == 0 && el > 3 && el < secs + 3) {
        sbus_beat bt;
        if (sbus_beat_at(b, (uint64_t)r.b, &bt) && bt.have) {
          double d = fabs(bt.beat - r.a) / 128.0 * 60.0 * 1000.0; /* beats -> ms */
          if (d > maxerr) maxerr = d; sumerr += d; nerr++;
        }
      } else if (r.kind == 1) { if (nlat < 256) lats[nlat] = r.a; nlat++; if (r.a > maxlat) maxlat = r.a; }
      else if (r.kind == 2) { cues++; lat_cue = r.a; }
      FD_ZERO(&fs); FD_SET(p[0], &fs);
    }
  }
  int exp = 0, conf = 0, ref = 0; int fin = sbus_cue_state(b, 1, &exp, &conf, &ref); (void)fin;
  printf("clock phase error: max %.3f ms, mean %.3f ms over %d samples\n", maxerr, nerr ? sumerr / nerr : 0, nerr);
  /* median and p99 (worst case of the sorted sample for under 100 sets): a single scheduler
     hiccup on a loaded machine must not fail the run, but sustained slowness must. */
  int ln = nlat < 256 ? nlat : 256;
  for (int i = 1; i < ln; i++) { double v = lats[i]; int j = i - 1; while (j >= 0 && lats[j] > v) { lats[j + 1] = lats[j]; j--; } lats[j + 1] = v; }
  double med = ln ? lats[ln / 2] : 0, p99 = ln ? lats[(int)((ln - 1) * 0.99 + 0.5)] : 0;
  printf("param set latency: median %.3f ms, p99 %.3f ms, max %.3f ms over %d sets\n", med, p99, maxlat, nlat);
  printf("cue latency: %.3f ms (%d cue received)\n", lat_cue, cues);
  CHECK(nerr > 10, "enough clock samples");
  CHECK(maxerr < 1.0, "clock phase error %.3f ms >= 1 ms", maxerr);
  CHECK(nlat > 0, "param sets delivered");
  CHECK(med < 1.0, "param latency median %.3f ms >= 1 ms", med);
  CHECK(p99 < 20.0, "param latency p99 %.3f ms >= 20 ms", p99); /* loose: one scheduler outlier must not fail; the median check is the real bound */
  CHECK(cues == 1, "cue delivered once, got %d", cues);
  float v; CHECK(sbus_peer_param(b, master, "level", &v) == 0, "peer param readable");
  sbus_close(b);
  kill(pid, 15); waitpid(pid, NULL, 0);
  printf(fails ? "bus tests FAILED\n" : "bus tests passed\n");
  return fails ? 1 : 0;
}
