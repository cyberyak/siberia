/* Shared-memory transport test: two processes on one Mac (docs/bus-spec.md, "Shared memory, on one Mac").
 * usage: test_bus_shm shm|udp|nodir
 *  shm   both ends use shared memory: clock, parameters and cues arrive, and a UDP sniffer on the bus group
 *        sees none of them; parameter set to delivery median must be under 0.2 ms
 *  udp   SBUS_NO_SHM=1: same exchange over UDP (the fallback), the sniffer sees the traffic
 *  nodir shared memory cannot be set up (unusable directory): the bus falls back to UDP by itself */
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include "siberia_bus.h"

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL %s: ", #c); printf(__VA_ARGS__); printf("\n"); fails++; } } while (0)
#define SETS 300

static void child(int fd, uint16_t port, double secs) {
  sbus_config cfg = {.app = "master", .name = "Master", .project = "t", .tag = "", .port = port, .clock_rank = 2,
                     .roles = SBUS_ROLE_CLOCK_SOURCE | SBUS_ROLE_PARAM_PUBLISHER | SBUS_ROLE_CUE_RECEIVER, .auto_ack = 1};
  sbus *b = sbus_open(&cfg);
  if (!b) _exit(3);
  sbus_param_add(b, "level", "Level", "", "", SBUS_PARAM_FLOAT, SBUS_PF_WRITABLE, 0, 1, 0);
  sbus_clock_set(b, 128.0, 0.0, 1, 1, 1, "master");
  double lat[SETS]; int n = 0, cues = 0;
  uint64_t t0 = sbus_now_ns();
  while ((sbus_now_ns() - t0) / 1e9 < secs) {
    sbus_event ev;
    while (sbus_poll(b, &ev, 5)) {
      if (ev.type == SBUS_PARAM_SET && n < SETS) lat[n++] = (double)(ev.rx_ns - ev.time_ns) / 1e6;
      if (ev.type == SBUS_CUE_GO) cues++;
    }
  }
  int rep[3] = {n, cues, sbus_shm_active(b)};
  if (write(fd, rep, sizeof rep) < 0 || write(fd, lat, sizeof(double) * (size_t)n) < 0) _exit(4);
  sbus_close(b);
  _exit(0);
}

static int sniffer(uint16_t port) {
  int s = socket(AF_INET, SOCK_DGRAM, 0), one = 1;
  setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one); setsockopt(s, SOL_SOCKET, SO_REUSEPORT, &one, sizeof one);
  struct sockaddr_in a = {0}; a.sin_family = AF_INET; a.sin_port = htons(port); a.sin_addr.s_addr = htonl(INADDR_ANY);
  bind(s, (struct sockaddr *)&a, sizeof a);
  struct ip_mreq mr; inet_pton(AF_INET, SBUS_GROUP, &mr.imr_multiaddr); mr.imr_interface.s_addr = htonl(INADDR_ANY);
  setsockopt(s, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mr, sizeof mr);
  return s;
}
static int cmp(const void *a, const void *b) { double x = *(const double *)a, y = *(const double *)b; return (x > y) - (x < y); }

int main(int argc, char **argv) {
  const char *mode = argc > 1 ? argv[1] : "shm";
  int want_shm = !strcmp(mode, "shm");
  if (!strcmp(mode, "udp")) setenv("SBUS_NO_SHM", "1", 1);
  if (!strcmp(mode, "nodir")) setenv("SBUS_SHM_DIR", "/nonexistent/sbus-test", 1);
  char dir[128]; snprintf(dir, sizeof dir, "%s/sbus-shm-test-%d", getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp", (int)getpid());
  if (want_shm) { mkdir(dir, 0700); setenv("SBUS_SHM_DIR", dir, 1); }
  uint16_t port = (uint16_t)(48000 + getpid() % 900);
  int sn = sniffer(port), p[2]; if (pipe(p)) return 2;
  pid_t pid = fork();
  if (pid == 0) { close(p[0]); child(p[1], port, 8); }
  close(p[1]);

  sbus_config cfg = {.app = "follower", .name = "Follower", .project = "t", .tag = "", .port = port,
                     .roles = SBUS_ROLE_CLOCK_FOLLOWER | SBUS_ROLE_PARAM_CONTROLLER | SBUS_ROLE_CUE_SENDER};
  sbus *b = sbus_open(&cfg);
  CHECK(b != NULL, "open");
  if (!b) return 1;
  CHECK(sbus_shm_active(b) == want_shm, "shm active %d, wanted %d", sbus_shm_active(b), want_shm);

  uint64_t master = 0; sbus_peer_info pi[8];
  for (int i = 0; i < 100 && !master; i++) {
    sbus_event ev; while (sbus_poll(b, &ev, 50)) {}
    int n = sbus_peers(b, pi, 8);
    for (int k = 0; k < n; k++) if (!strcmp(pi[k].app, "master")) master = pi[k].sender;
  }
  CHECK(master != 0, "discovery of master");
  if (!master) { kill(pid, 9); return 1; }
  /* wait until the peer is reached through the wanted transport and the clock is followed */
  uint64_t t0 = sbus_now_ns(); sbus_beat bt = {0};
  while ((sbus_now_ns() - t0) / 1e9 < 3 && !(bt.have && (!want_shm || sbus_peer_transport(b, master) == 1))) {
    sbus_event ev; while (sbus_poll(b, &ev, 20)) {}
    sbus_beat_at(b, sbus_now_ns(), &bt);
  }
  CHECK(bt.have, "clock followed");
  CHECK(sbus_peer_transport(b, master) == want_shm, "peer transport %d, wanted %d", sbus_peer_transport(b, master), want_shm);

  /* drop what the sniffer heard so far (discovery is allowed on UDP); count clock, parameter and cue types from here */
  uint8_t buf[2048]; while (recv(sn, buf, sizeof buf, MSG_DONTWAIT) > 0) {}
  int udp_data = 0, udp_clock = 0;
  uint64_t tn = sbus_now_ns(); int sent = 0, cue_seq = -1;
  while (sent < SETS) {
    sbus_event ev; while (sbus_poll(b, &ev, 0)) {}
    if (sbus_now_ns() - tn >= 10000000ull) { tn = sbus_now_ns(); sbus_param_set(b, master, "level", (float)(sent % 10) / 10, 0, 1); sent++; }
    if (sent == SETS / 2 && cue_seq < 0) cue_seq = sbus_cue_send(b, SBUS_CUE_GO, master, "go", "", 0, 0, 0, 0, 0, 0, 0, 0);
    while (recv(sn, buf, sizeof buf, MSG_DONTWAIT) > 0) {
      int type = buf[6] | (buf[7] << 8);
      if (type == SBUS_CLOCK) udp_clock++;
      if (type == SBUS_PARAM_SET || type == SBUS_CUE_GO || type == SBUS_ACK) udp_data++;
    }
    usleep(500);
  }
  for (int i = 0; i < 40; i++) { sbus_event ev; while (sbus_poll(b, &ev, 20)) {} }
  int exp = 0, conf = 0, ref = 0; sbus_cue_state(b, (uint32_t)cue_seq, &exp, &conf, &ref);
  while (recv(sn, buf, sizeof buf, MSG_DONTWAIT) > 0) {
    int type = buf[6] | (buf[7] << 8);
    if (type == SBUS_CLOCK) udp_clock++;
    if (type == SBUS_PARAM_SET || type == SBUS_CUE_GO || type == SBUS_ACK) udp_data++;
  }
  sbus_close(b);

  int rep[3] = {0}; double lat[SETS];
  if (read(p[0], rep, sizeof rep) == sizeof rep && rep[0] > 0) { size_t want = sizeof(double) * (size_t)rep[0], got = 0;
    while (got < want) { ssize_t r = read(p[0], (char *)lat + got, want - got); if (r <= 0) break; got += (size_t)r; } }
  int st; waitpid(pid, &st, 0);
  qsort(lat, (size_t)rep[0], sizeof(double), cmp);
  double med = rep[0] ? lat[rep[0] / 2] : 0, p99 = rep[0] ? lat[(int)((rep[0] - 1) * 0.99 + 0.5)] : 0;
  printf("mode %s: %d/%d parameter sets delivered, latency median %.3f ms, p99 %.3f ms, max %.3f ms\n", mode, rep[0], sent, med, p99, rep[0] ? lat[rep[0] - 1] : 0);
  printf("mode %s: cue delivered %d, confirmed %d of %d; UDP seen by sniffer: %d clock, %d param/cue/ack\n", mode, rep[1], conf, exp, udp_clock, udp_data);
  CHECK(rep[0] >= SETS * 95 / 100, "parameter sets delivered");
  CHECK(rep[1] == 1, "cue delivered once, got %d", rep[1]);
  CHECK(rep[2] == want_shm, "child shm active %d", rep[2]);
  CHECK(conf == 1, "cue confirmed (ack) %d", conf);
  if (want_shm) {
    CHECK(udp_data == 0, "no UDP parameter, cue or ack traffic, saw %d", udp_data);
    CHECK(udp_clock == 0, "no UDP clock traffic, saw %d", udp_clock);
    CHECK(med < 0.2, "parameter latency median %.3f ms >= 0.2 ms", med);
  } else {
    CHECK(udp_data > 0 && udp_clock > 0, "UDP carries the traffic in fallback");
    CHECK(med < 1.0, "UDP latency median %.3f ms >= 1 ms", med);
  }
  if (want_shm) { char q[300]; snprintf(q, sizeof q, "%s/sbus-%u/registry", dir, port); unlink(q); snprintf(q, sizeof q, "%s/sbus-%u", dir, port); rmdir(q); rmdir(dir); }
  printf(fails ? "FAILED\n" : "OK\n");
  return fails ? 1 : 0;
}
