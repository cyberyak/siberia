// The OSC bridge: Siberia CVs out to OSC, and OSC in as a Siberia CV bank. Design: docs/cv.md.
//   cv-osc [--send host:port] [--listen port] [--bank name] [--rate hz] [--only bank,bank] [--secs n]
//
// Out: every shared CV of every bank (or only those named) goes to /siberia/<bank>/<key> as one
// float, at --rate (60 by default) and only when it changes. Relayed CVs and the bridge's own bank
// are skipped, so nothing echoes.
// In: each new OSC address becomes a CV in a bank named "OSC" (or --bank), from 0 to 1. Floats,
// ints, doubles and true/false are taken; bundles are opened.
#include "siberia_cv.h"
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define MAX_BANKS 32

typedef struct {
  char name[SIBERIA_NAME_MAX + 1];
  siberia_cv_reader *r;
  uint32_t generation;
  siberia_cv_info info[SIBERIA_CV_MAX];
  int count;
  uint32_t sent[SIBERIA_CV_MAX]; /* the sequence last sent, by index */
} source;

static source sources[MAX_BANKS];
static int out_sock = -1, in_sock = -1;
static struct sockaddr_storage dest;
static socklen_t dest_len;
static siberia_cv_bank *in_bank;
static char in_name[SIBERIA_NAME_MAX + 1] = "OSC";
static char only[512];
static long sent_count, received_count;

static void sleep_until(uint64_t ns) {
  uint64_t now = siberia_now_ns();
  if (ns > now) { struct timespec t = { (time_t)((ns - now) / 1000000000ull), (long)((ns - now) % 1000000000ull) }; nanosleep(&t, NULL); }
}

/* ---- OSC encoding ---- */

static int pad4(int n) { return (n + 4) & ~3; } /* a string's length with its terminator, padded */

static int put_string(char *buf, int at, int size, const char *s) {
  int n = (int)strlen(s), total = pad4(n);
  if (at + total > size) return -1;
  memcpy(buf + at, s, (size_t)n);
  memset(buf + at + n, 0, (size_t)(total - n));
  return at + total;
}

/* Characters OSC reserves become '_', and spaces too, so names from apps are safe as addresses. */
static void address_part(char *out, size_t size, const char *in) {
  size_t n = 0;
  for (; *in && n + 1 < size; in++) out[n++] = strchr(" #*,?[]{}", *in) ? '_' : *in;
  out[n] = 0;
}

static void send_float(const char *bank, const char *key, float v) {
  char addr[256], b[96], k[96], buf[512];
  address_part(b, sizeof b, bank);
  address_part(k, sizeof k, key);
  snprintf(addr, sizeof addr, "/siberia/%s/%s", b, k);
  int at = put_string(buf, 0, sizeof buf, addr);
  if (at < 0 || (at = put_string(buf, at, sizeof buf, ",f")) < 0 || at + 4 > (int)sizeof buf) return;
  uint32_t bits;
  memcpy(&bits, &v, 4);
  bits = htonl(bits);
  memcpy(buf + at, &bits, 4);
  if (sendto(out_sock, buf, (size_t)at + 4, 0, (struct sockaddr *)&dest, dest_len) > 0) sent_count++;
}

/* ---- Out ---- */

static int wanted_bank(const char *name) {
  if (!strcmp(name, in_name) && in_bank) return 0;
  if (!only[0]) return 1;
  char list[512];
  snprintf(list, sizeof list, "%s", only);
  for (char *t = strtok(list, ","); t; t = strtok(NULL, ",")) if (!strcmp(t, name)) return 1;
  return 0;
}

static void refresh_sources(void) {
  siberia_cv_bank_info banks[64];
  int n = siberia_cv_list(banks, 64);
  for (int i = 0; i < n; i++) {
    if (!wanted_bank(banks[i].name)) continue;
    int known = 0, slot = -1;
    for (int s = 0; s < MAX_BANKS; s++) { if (sources[s].r && !strcmp(sources[s].name, banks[i].name)) known = 1; if (!sources[s].r && slot < 0) slot = s; }
    if (known || slot < 0) continue;
    source *s = &sources[slot];
    memset(s, 0, sizeof *s);
    if (siberia_cv_connect(banks[i].name, &s->r)) { s->r = NULL; continue; }
    snprintf(s->name, sizeof s->name, "%s", banks[i].name);
    s->generation = ~0u;
    fprintf(stderr, "sending %s\n", s->name);
  }
}

static void pump_out(void) {
  for (int i = 0; i < MAX_BANKS; i++) {
    source *s = &sources[i];
    if (!s->r) continue;
    if (siberia_cv_generation(s->r) != s->generation) {
      int n = siberia_cv_catalogue(s->r, s->info, SIBERIA_CV_MAX, &s->generation);
      if (n == SIBERIA_CLOSED) { fprintf(stderr, "%s closed\n", s->name); siberia_cv_close(s->r); s->r = NULL; continue; }
      if (n < 0) continue;
      s->count = n;
      for (int c = 0; c < n; c++) siberia_cv_want(s->r, s->info[c].index, s->info[c].shared && !s->info[c].relayed);
    }
    for (int c = 0; c < s->count; c++) {
      const siberia_cv_info *info = &s->info[c];
      if (!info->shared || info->relayed) continue;
      siberia_cv_sample v;
      int got = siberia_cv_read(s->r, info->index, s->sent[info->index], &v);
      if (got == SIBERIA_CLOSED) break;
      if (got != SIBERIA_OK) continue;
      s->sent[info->index] = v.sequence;
      send_float(s->name, info->key, v.value);
    }
  }
}

/* ---- In ---- */

static int read_string(const char *buf, int at, int size, const char **out) {
  int end = at;
  while (end < size && buf[end]) end++;
  if (end >= size) return -1;
  *out = buf + at;
  return at + pad4(end - at);
}

static void receive_value(const char *address, float v) {
  siberia_cv_info info;
  memset(&info, 0, sizeof info);
  snprintf(info.key, sizeof info.key, "%s", address);
  const char *last = strrchr(address, '/');
  snprintf(info.label, sizeof info.label, "%s", last && last[1] ? last + 1 : address);
  snprintf(info.group, sizeof info.group, "OSC");
  snprintf(info.group_type, sizeof info.group_type, "osc");
  info.shared = 1;
  info.relayed = 1; /* from outside Siberia, so the bridge never sends it back out */
  int index = siberia_cv_add(in_bank, &info); /* finds the existing one by key */
  if (index < 0) return;
  siberia_cv_write(in_bank, index, v, siberia_now_ns());
  received_count++;
}

static void parse_packet(const char *buf, int size) {
  if (size >= 16 && !memcmp(buf, "#bundle", 8)) {
    for (int at = 16; at + 4 <= size;) {
      uint32_t len;
      memcpy(&len, buf + at, 4);
      len = ntohl(len);
      at += 4;
      if (len > (uint32_t)(size - at)) return;
      parse_packet(buf + at, (int)len);
      at += (int)len;
    }
    return;
  }
  const char *address, *types;
  int at = read_string(buf, 0, size, &address);
  if (at < 0 || address[0] != '/' || (at = read_string(buf, at, size, &types)) < 0 || types[0] != ',') return;
  char t = types[1];
  float v;
  if (t == 'f' || t == 'i') {
    if (at + 4 > size) return;
    uint32_t raw;
    memcpy(&raw, buf + at, 4);
    raw = ntohl(raw);
    if (t == 'f') memcpy(&v, &raw, 4);
    else v = (float)(int32_t)raw;
  } else if (t == 'd') {
    if (at + 8 > size) return;
    uint64_t raw;
    memcpy(&raw, buf + at, 8);
    raw = ntohll(raw);
    double d;
    memcpy(&d, &raw, 8);
    v = (float)d;
  } else if (t == 'T') v = 1;
  else if (t == 'F') v = 0;
  else return;
  receive_value(address, v);
}

static void pump_in(void) {
  char buf[65536];
  for (;;) {
    ssize_t n = recv(in_sock, buf, sizeof buf, 0);
    if (n <= 0) return;
    parse_packet(buf, (int)n);
  }
}

/* ---- Setup ---- */

static int open_send(const char *target) {
  char host[256];
  snprintf(host, sizeof host, "%s", target);
  char *colon = strrchr(host, ':');
  if (!colon) return -1;
  *colon = 0;
  struct addrinfo hints = { 0 }, *res;
  hints.ai_socktype = SOCK_DGRAM;
  if (getaddrinfo(host[0] ? host : "127.0.0.1", colon + 1, &hints, &res)) return -1;
  out_sock = socket(res->ai_family, SOCK_DGRAM, 0);
  memcpy(&dest, res->ai_addr, res->ai_addrlen);
  dest_len = res->ai_addrlen;
  freeaddrinfo(res);
  return out_sock < 0 ? -1 : 0;
}

static int open_listen(int port) {
  struct sockaddr_in a = { 0 };
  a.sin_family = AF_INET;
  a.sin_port = htons((uint16_t)port);
  a.sin_addr.s_addr = htonl(INADDR_ANY);
  in_sock = socket(AF_INET, SOCK_DGRAM, 0);
  if (in_sock < 0 || bind(in_sock, (struct sockaddr *)&a, sizeof a)) return -1;
  fcntl(in_sock, F_SETFL, O_NONBLOCK);
  return 0;
}

int main(int argc, char **argv) {
  const char *send_to = NULL;
  int listen_port = 0;
  double rate = 60, secs = 0;
  for (int i = 1; i < argc; i++) {
    const char *a = argv[i], *v = i + 1 < argc ? argv[i + 1] : NULL;
    if (!strcmp(a, "--send") && v) { send_to = v; i++; }
    else if (!strcmp(a, "--listen") && v) { listen_port = atoi(v); i++; }
    else if (!strcmp(a, "--bank") && v) { snprintf(in_name, sizeof in_name, "%s", v); i++; }
    else if (!strcmp(a, "--rate") && v) { rate = atof(v); i++; }
    else if (!strcmp(a, "--only") && v) { snprintf(only, sizeof only, "%s", v); i++; }
    else if (!strcmp(a, "--secs") && v) { secs = atof(v); i++; }
    else { fprintf(stderr, "usage: cv-osc [--send host:port] [--listen port] [--bank name] [--rate hz] [--only bank,bank] [--secs n]\n"); return 1; }
  }
  if (!send_to && !listen_port) { fprintf(stderr, "cv-osc needs --send, --listen or both\n"); return 1; }
  if (rate <= 0) rate = 60;
  if (send_to && open_send(send_to)) { fprintf(stderr, "can't send to %s\n", send_to); return 2; }
  if (listen_port) {
    if (open_listen(listen_port)) { fprintf(stderr, "can't listen on port %d: %s\n", listen_port, strerror(errno)); return 2; }
    int r = siberia_cv_bank_create(in_name, &in_bank);
    if (r) { fprintf(stderr, "bank %s: %s\n", in_name, siberia_status_text(r)); return 2; }
    fprintf(stderr, "listening on %d as bank %s\n", listen_port, in_name);
  }
  if (send_to) fprintf(stderr, "sending to %s at %g Hz\n", send_to, rate);
  uint64_t period = (uint64_t)(1e9 / rate), next = siberia_now_ns(), start = next, refresh = 0;
  while (secs <= 0 || siberia_now_ns() - start < (uint64_t)(secs * 1e9)) {
    if (in_bank) pump_in();
    if (out_sock >= 0) {
      if (siberia_now_ns() >= refresh) { refresh_sources(); refresh = siberia_now_ns() + 1000000000ull; }
      pump_out();
    }
    next += period;
    sleep_until(next);
  }
  fprintf(stderr, "sent %ld, received %ld\n", sent_count, received_count);
  for (int i = 0; i < MAX_BANKS; i++) if (sources[i].r) siberia_cv_close(sources[i].r);
  if (in_bank) siberia_cv_bank_destroy(in_bank);
  return 0;
}
