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
/* PORTS: codec for every kind, an unknown kind, paging, the JSON form, and two peers seeing each other's changes within 1 s. */
static sbus_port mkport(int dir, int kind, const char *name, const char *project, const char *tag, int status) {
  sbus_port p; memset(&p, 0, sizeof p); p.direction = (uint8_t)dir; p.kind = (uint8_t)kind; p.status = (uint8_t)status;
  snprintf(p.name, 64, "%s", name); snprintf(p.project, 64, "%s", project); snprintf(p.tag, 64, "%s", tag); return p;
}
static int same_port(const sbus_port *a, const sbus_port *b) {
  return a->direction == b->direction && a->kind == b->kind && a->raw_kind == b->raw_kind && a->status == b->status &&
         !strcmp(a->name, b->name) && !strcmp(a->project, b->project) && !strcmp(a->tag, b->tag);
}
static int wait_ports(sbus *a, uint64_t from, int n, int dir, int status, int ms, double *took_ms) {
  uint64_t t0 = sbus_now_ns();
  while ((sbus_now_ns() - t0) / 1000000 < (uint64_t)ms) {
    sbus_event ev; sbus_poll(a, &ev, 5);
    sbus_port l[SBUS_MAX_PORTS]; char st[64];
    int c = sbus_peer_ports(a, from, l, SBUS_MAX_PORTS, st, sizeof st);
    if (c == n && (n == 0 || (l[0].direction == dir && l[0].status == status))) { *took_ms = (double)(sbus_now_ns() - t0) / 1e6; return 1; }
  }
  return 0;
}
static void test_ports(uint16_t port) {
  const char *names[] = {"other", "stream", "bank", "param", "display", "universe", "audio", "midi", "osc", "camera"};
  sbus_port in[12]; int n = 0;
  for (int k = 0; k <= 9; k++) in[n++] = mkport(k & 1, k, names[k], k < 4 ? "Night set" : "", k == 2 ? "Left wall" : "", k % 3);
  in[n] = mkport(1, 0, "future", "p \"q\" é", "", 1); in[n].raw_kind = 23; n++; /* a kind from a later draft */
  static uint8_t pages[16][SBUS_MAX_PAYLOAD]; size_t lens[16];
  int np = sbus_ports_encode(7, "Night set · cue 12", in, n, pages, lens, 16);
  CHECK(np == 1, "ports encode: %d page(s)", np);
  sbus_port out[SBUS_MAX_PORTS]; char st[64]; uint32_t gen; int pg, pgs;
  int c = sbus_ports_decode(pages[0], lens[0], &gen, &pg, &pgs, st, out, SBUS_MAX_PORTS);
  CHECK(c == n && gen == 7 && pg == 0 && pgs == 1 && !strcmp(st, "Night set · cue 12"), "ports decode header: c=%d gen=%u", c, gen);
  for (int i = 0; i < c && i < n; i++) {
    sbus_port want = in[i]; if (want.raw_kind == 0) want.raw_kind = want.kind; else want.kind = 0;
    CHECK(same_port(&out[i], &want), "ports round trip entry %d (%s)", i, i < 10 ? names[i] : "unknown kind");
  }
  CHECK(out[10].kind == SBUS_KIND_OTHER && out[10].raw_kind == 23, "unknown kind decodes as other, keeps byte 23");
  CHECK(!strcmp(sbus_kind_name(out[10].kind), "other") && !strcmp(sbus_kind_name(3), "param"), "kind names");
  /* JSON round trip, including the unknown kind and escapes */
  static char js[16384]; sbus_port back[SBUS_MAX_PORTS]; char st2[64]; uint32_t g2; int p2, ps2;
  sbus_ports_to_json(7, 0, 1, st, out, c, js, sizeof js);
  CHECK(strstr(js, "\"kind\":23") != NULL && strstr(js, "\"kind\":\"universe\"") != NULL, "ports json kinds: %s", js);
  int c2 = sbus_ports_from_json(js, &g2, &p2, &ps2, st2, back, SBUS_MAX_PORTS);
  CHECK(c2 == c && g2 == 7 && ps2 == 1 && !strcmp(st2, st), "ports json header: c2=%d", c2);
  for (int i = 0; i < c2 && i < c; i++) CHECK(same_port(&back[i], &out[i]), "ports json round trip entry %d", i);
  static char js2[16384]; sbus_ports_to_json(g2, p2, ps2, st2, back, c2, js2, sizeof js2);
  CHECK(!strcmp(js, js2), "ports json encodes the same after a round trip");
  /* hostile JSON must end, not loop; a too small buffer reports -1; \u escapes become UTF-8 */
  CHECK(sbus_ports_from_json("{\"ports\":[{\"name\":]}]}", &g2, &p2, &ps2, st2, back, SBUS_MAX_PORTS) >= -1, "stray close bracket ends");
  CHECK(sbus_ports_from_json("{\"ports\":[{\"name\":\"a\\u00b7b\\u20ac\"}]}", &g2, &p2, &ps2, st2, back, SBUS_MAX_PORTS) == 1 &&
        !strcmp(back[0].name, "a\xc2\xb7" "b\xe2\x82\xac"), "\\u escapes decode to UTF-8");
  { char tiny[64]; CHECK(sbus_ports_to_json(7, 0, 1, st, out, c, tiny, sizeof tiny) < 0, "ports json too long for the buffer returns -1"); }
  /* paging: long names fill the pages, every page within the limit, nothing lost */
  sbus_port many[40]; char long_name[64]; memset(long_name, 'x', 60); long_name[60] = 0;
  for (int i = 0; i < 40; i++) { many[i] = mkport(i & 1, 1 + i % 9, long_name, long_name, long_name, 0); many[i].name[0] = (char)('A' + i % 26); many[i].name[1] = (char)('a' + i / 26); }
  np = sbus_ports_encode(9, "s", many, 40, pages, lens, 16);
  CHECK(np > 1 && np <= 16, "ports paging: %d pages", np);
  int total = 0;
  for (int i = 0; i < np; i++) {
    CHECK(lens[i] <= SBUS_MAX_PAYLOAD, "page %d length %zu", i, lens[i]);
    c = sbus_ports_decode(pages[i], lens[i], &gen, &pg, &pgs, st, out, SBUS_MAX_PORTS);
    CHECK(c > 0 && pg == i && pgs == np && gen == 9, "page %d header", i);
    for (int k = 0; k < c; k++) CHECK(!strcmp(out[k].name, many[total + k].name), "paged entry %d", total + k);
    total += c;
  }
  CHECK(total == 40, "paging keeps all entries: %d", total);
  CHECK(sbus_ports_decode(pages[0], 5, &gen, &pg, &pgs, st, out, SBUS_MAX_PORTS) < 0, "short payload is refused");

  /* two peers on the bus */
  sbus_config ca = {.app = "vrs", .name = "VRS", .project = "Night set", .port = port, .roles = SBUS_ROLE_FEED_PUBLISHER};
  sbus_config cb = {.app = "lights", .name = "Lights", .project = "Night set", .port = port, .roles = SBUS_ROLE_FEED_SUBSCRIBER};
  sbus *a = sbus_open(&ca), *b = sbus_open(&cb);
  CHECK(a && b, "ports: open two peers");
  if (!a || !b) return;
  double took = 0; sbus_port la[2], lb[2];
  la[0] = mkport(SBUS_PORT_OUT, SBUS_KIND_STREAM, "main", "Night set", "", SBUS_PORT_LIVE);
  lb[0] = mkport(SBUS_PORT_IN, SBUS_KIND_STREAM, "main", "Night set", "", SBUS_PORT_LIVE);
  lb[1] = mkport(SBUS_PORT_OUT, SBUS_KIND_UNIVERSE, "sACN 1", "", "", SBUS_PORT_LIVE);
  sbus_ports(a, la, 1, "Show A · cue 3"); sbus_ports(b, lb, 2, "Show B");
  CHECK(wait_ports(b, sbus_sender_id(a), 1, SBUS_PORT_OUT, SBUS_PORT_LIVE, 1000, &took), "Lights sees VRS's ports within 1 s");
  CHECK(wait_ports(a, sbus_sender_id(b), 2, SBUS_PORT_IN, SBUS_PORT_LIVE, 1000, &took), "VRS sees Lights' ports within 1 s");
  char pst[64]; sbus_port seen[SBUS_MAX_PORTS]; sbus_peer_ports(a, sbus_sender_id(b), seen, SBUS_MAX_PORTS, pst, sizeof pst);
  CHECK(!strcmp(pst, "Show B") && same_port(&seen[0], &(sbus_port){.direction = 0, .kind = 1, .raw_kind = 1, .name = "main", .project = "Night set"}), "peer ports content, state '%s'", pst);
  CHECK(seen[0].kind == la[0].kind && !strcmp(seen[0].name, la[0].name) && !strcmp(seen[0].project, la[0].project), "an in and an out share one identity");
  /* a status change is a list change: the reader sees it within 1 s */
  lb[0].status = SBUS_PORT_STALE; sbus_ports(b, lb, 2, "Show B");
  uint64_t t0 = sbus_now_ns(); int saw = 0;
  while ((sbus_now_ns() - t0) < 1000000000ull && !saw) {
    sbus_event ev; sbus_poll(a, &ev, 5); sbus_peer_ports(a, sbus_sender_id(b), seen, SBUS_MAX_PORTS, pst, sizeof pst); saw = seen[0].status == SBUS_PORT_STALE;
  }
  CHECK(saw, "a status change reaches the other peer within 1 s");
  /* a late joiner learns the list from the answers to its HELLO */
  sbus_config cc = {.app = "late", .name = "Late", .project = "", .port = port};
  sbus *l = sbus_open(&cc); CHECK(l != NULL, "late joiner opens");
  if (l) {
    CHECK(wait_ports(l, sbus_sender_id(a), 1, SBUS_PORT_OUT, SBUS_PORT_LIVE, 1500, &took), "a late joiner learns VRS's ports");
    sbus_close(l);
  }
  sbus_close(a); sbus_close(b);
}

int main(int argc, char **argv) {
  test_lan_filter();
  test_ports((uint16_t)(48000 + getpid() % 90));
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
