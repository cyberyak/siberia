// The OS2L and MIDI clock bridge for Siberia Bus. Design: docs/dj-sync.md.
//
//   build/bus-dj --os2l 9995 --midi-in --midi-out --map dj.map
//
// OS2L: a TCP server that VirtualDJ (and others) find through Bonjour `_os2l._tcp` and send JSON to.
// MIDI clock in: a CoreMIDI destination "Siberia DJ Clock In"; point Traktor, a controller or any
// app that sends clock at it. MIDI clock out: a CoreMIDI source "Siberia DJ Clock Out".
#include <CoreMIDI/CoreMIDI.h>
#include <arpa/inet.h>
#include <dns_sd.h>
#include <fcntl.h>
#include <mach/mach_time.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "siberia_dj.h"

static sbj *dj;
static MIDIClientRef client;
static MIDIEndpointRef midi_src, midi_dst;

static void midi_send(void *user, const uint8_t *d, size_t n) {
  (void)user;
  Byte buf[64];
  MIDIPacketList *list = (MIDIPacketList *)buf;
  MIDIPacket *p = MIDIPacketListInit(list);
  MIDIPacketListAdd(list, sizeof buf, p, 0, n, d);
  MIDIReceived(midi_src, list);
}

static uint64_t host_to_ns(uint64_t t) {
  static mach_timebase_info_data_t tb;
  if (!tb.denom) mach_timebase_info(&tb);
  return t * tb.numer / tb.denom;
}

static void midi_read(const MIDIPacketList *list, void *ref, void *src) {
  (void)ref; (void)src;
  const MIDIPacket *p = &list->packet[0];
  for (UInt32 i = 0; i < list->numPackets; i++) {
    uint64_t t = p->timeStamp ? host_to_ns(p->timeStamp) : sbus_now_ns();
    for (UInt16 k = 0; k < p->length; k++)  // real-time bytes can sit anywhere in a packet
      if (p->data[k] >= 0xF8 && p->data[k] <= 0xFC) sbj_midi_in(dj, &p->data[k], 1, t);
    p = MIDIPacketNext(p);
  }
}

typedef struct { int fd; char buf[4096]; size_t have; } conn;

// Feed every complete {...} object in the buffer; OS2L sends them back to back with no delimiter.
static void split(conn *c) {
  size_t start = 0;
  int depth = 0, in_str = 0;
  for (size_t i = 0; i < c->have; i++) {
    char ch = c->buf[i];
    if (in_str) { if (ch == '\\') i++; else if (ch == '"') in_str = 0; continue; }
    if (ch == '"') in_str = 1;
    else if (ch == '{') { if (depth++ == 0) start = i; }
    else if (ch == '}' && depth > 0 && --depth == 0) {
      sbj_os2l_in(dj, c->buf + start, i - start + 1, sbus_now_ns());
      start = i + 1;
    }
  }
  if (depth == 0) start = c->have;  // nothing half-read: drop what was consumed or is noise
  memmove(c->buf, c->buf + start, c->have - start);
  c->have -= start;
  if (c->have == sizeof c->buf) c->have = 0;  // an object bigger than the buffer is not OS2L
}

int main(int argc, char **argv) {
  int os2l_port = 0, midi_in = 0, midi_out = 0;
  char os2l_host[64] = "";
  const char *map = NULL, *name = "DJ", *iface = NULL;
  double in_ms = 0, out_ms = 0;
  uint16_t bus_port = 0;
  double secs = 0;
  for (int i = 1; i < argc; i++) {
    if (!strcmp(argv[i], "--os2l") && i + 1 < argc) {
      const char *v = argv[++i], *colon = strrchr(v, ':');
      if (colon) { snprintf(os2l_host, sizeof os2l_host, "%.*s", (int)(colon - v), v); v = colon + 1; }
      os2l_port = atoi(v);
    }
    else if (!strcmp(argv[i], "--midi-in")) midi_in = 1;
    else if (!strcmp(argv[i], "--midi-out")) midi_out = 1;
    else if (!strcmp(argv[i], "--map") && i + 1 < argc) map = argv[++i];
    else if (!strcmp(argv[i], "--latency-in-ms") && i + 1 < argc) in_ms = atof(argv[++i]);
    else if (!strcmp(argv[i], "--latency-out-ms") && i + 1 < argc) out_ms = atof(argv[++i]);
    else if (!strcmp(argv[i], "--name") && i + 1 < argc) name = argv[++i];
    else if (!strcmp(argv[i], "--iface") && i + 1 < argc) iface = argv[++i];
    else if (!strcmp(argv[i], "--bus-port") && i + 1 < argc) bus_port = (uint16_t)atoi(argv[++i]);
    else if (!strcmp(argv[i], "--secs") && i + 1 < argc) secs = atof(argv[++i]);
    else { fprintf(stderr, "usage: bus-dj [--os2l [host:]port] [--midi-in] [--midi-out] [--map file] [--latency-in-ms n] [--latency-out-ms n] [--name n] [--iface a] [--bus-port p] [--secs s]\n"); return 2; }
  }
  sbus_config cfg = {.app = "bridge.dj", .project = "default", .tag = "", .port = bus_port, .clock_rank = 3,
                     .roles = SBUS_ROLE_CLOCK_SOURCE | SBUS_ROLE_CUE_SENDER | SBUS_ROLE_PARAM_CONTROLLER | SBUS_ROLE_PARAM_PUBLISHER};
  cfg.name = name;
  cfg.iface = iface;
  sbus *bus = sbus_open(&cfg);
  if (!bus) { fprintf(stderr, "cannot open the bus\n"); return 1; }
  dj = sbj_create(bus);
  char err[200];
  if (map && sbj_load(dj, map, err, sizeof err) < 0) { fprintf(stderr, "%s\n", err); return 2; }
  sbj_set_latency(dj, (int64_t)(in_ms * 1e6), (int64_t)(out_ms * 1e6));

  if (midi_in || midi_out) {
    if (MIDIClientCreate(CFSTR("Siberia DJ"), NULL, NULL, &client)) { fprintf(stderr, "no CoreMIDI\n"); return 2; }
    if (midi_in && MIDIDestinationCreate(client, CFSTR("Siberia DJ Clock In"), midi_read, NULL, &midi_dst)) return 2;
    if (midi_out) {
      if (MIDISourceCreate(client, CFSTR("Siberia DJ Clock Out"), &midi_src)) return 2;
      sbj_set_midi_clock_out(dj, midi_send, NULL);
    }
  }

  int lfd = -1;
  DNSServiceRef bonjour = NULL;
  conn conns[8];
  int nconn = 0;
  if (os2l_port) {
    lfd = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons((uint16_t)os2l_port), .sin_addr.s_addr = htonl(INADDR_ANY)};
    if (os2l_host[0] && inet_pton(AF_INET, os2l_host, &a.sin_addr) != 1) { fprintf(stderr, "bad --os2l address %s\n", os2l_host); return 2; }
    if (bind(lfd, (struct sockaddr *)&a, sizeof a) < 0 || listen(lfd, 4) < 0) { perror("os2l listen"); return 1; }
    if (DNSServiceRegister(&bonjour, 0, 0, "Siberia", "_os2l._tcp", NULL, NULL, htons((uint16_t)os2l_port), 0, NULL, NULL, NULL) != kDNSServiceErr_NoError) {
      fprintf(stderr, "Bonjour registration failed: point the DJ software at port %d by hand\n", os2l_port);
      bonjour = NULL;
    }
    fprintf(stderr, "OS2L on TCP %d\n", os2l_port);
  }

  uint64_t start = sbus_now_ns(), last_log = 0;
  for (;;) {
    struct pollfd p[9];
    int np = 0;
    if (lfd >= 0) p[np++] = (struct pollfd){.fd = lfd, .events = POLLIN};
    for (int i = 0; i < nconn; i++) p[np++] = (struct pollfd){.fd = conns[i].fd, .events = POLLIN};
    poll(p, (nfds_t)np, 5);
    int k = 0;
    if (lfd >= 0) {
      if (p[k++].revents & POLLIN) {
        struct sockaddr_in from;
        socklen_t flen = sizeof from;
        int fd = accept(lfd, (struct sockaddr *)&from, &flen);
        if (fd >= 0 && !(from.sin_family == AF_INET && sbus_addr_is_lan(from.sin_addr.s_addr))) {
          fprintf(stderr, "OS2L: dropped a connection from outside the LAN\n");  // spec Security: LAN sources only
          close(fd);
        } else if (fd >= 0 && nconn < 8) { conns[nconn].fd = fd; conns[nconn++].have = 0; fprintf(stderr, "OS2L client connected\n"); }
        else if (fd >= 0) close(fd);
      }
    }
    for (int i = 0; i < nconn; i++, k++) {
      if (!(p[k].revents & (POLLIN | POLLHUP))) continue;
      ssize_t r = read(conns[i].fd, conns[i].buf + conns[i].have, sizeof conns[i].buf - conns[i].have);
      if (r <= 0) { close(conns[i].fd); conns[i].fd = -1; fprintf(stderr, "OS2L client left\n"); continue; }
      conns[i].have += (size_t)r;
      split(&conns[i]);
    }
    for (int i = 0; i < nconn;)
      if (conns[i].fd < 0) conns[i] = conns[--nconn];
      else i++;
    uint64_t t = sbus_now_ns();
    sbus_event ev;
    while (sbus_poll(bus, &ev, 0)) {}
    sbj_tick(dj, t);
    if (t - last_log > 2000000000ull) {
      sbj_stats s;
      sbj_stats_get(dj, &s);
      fprintf(stderr, "tempo %.1f source %d os2l %ld beats %ld buttons %ld midi ticks in %ld out %ld unresolved %ld\n",
              s.tempo, s.source, s.os2l_in, s.beats, s.buttons, s.midi_ticks, s.midi_out, s.unresolved);
      last_log = t;
    }
    if (secs > 0 && (double)(t - start) / 1e9 > secs) break;
  }
  if (bonjour) DNSServiceRefDeallocate(bonjour);
  sbj_destroy(dj);
  sbus_close(bus);
  return 0;
}
