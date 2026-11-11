// The OSC and MIDI bridge for Siberia Bus. Design: docs/bridge.md.
//   bus-bridge --map file [--osc-listen port] [--osc-send host:port] [--midi] [--learn "param app key [lo hi]"]
//              [--save] [--name n] [--app id] [--iface ip] [--bus-port p] [--secs n]
// OSC arrives on --osc-listen (UDP) and leaves for --osc-send. --midi makes a CoreMIDI virtual source and
// destination named "Siberia Bridge" that other software connects to. Rules come from --map; with --save,
// learned rules are appended to it. Lines on stdin of the form `learn param <app> <key> [lo hi]` or
// `learn cue <app> <key>` arm learn while running. The bridge shows on the bus as app `bridge.io`
// (or --app) with its counters as parameters, so bus-monitor lists it.
#include "siberia_bridge.h"
#include <CoreMIDI/CoreMIDI.h>
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>

static int out_sock = -1, in_sock = -1;
static struct sockaddr_storage dest;
static socklen_t dest_len;
static MIDIClientRef client;
static MIDIEndpointRef midi_src, midi_dst;
static sbr *bridge;

static void osc_send(void *user, const uint8_t *d, size_t n) {
  (void)user;
  sendto(out_sock, d, n, 0, (struct sockaddr *)&dest, dest_len);
}

static void midi_send(void *user, const uint8_t *d, size_t n) {
  (void)user;
  Byte buf[256];
  MIDIPacketList *list = (MIDIPacketList *)buf;
  MIDIPacket *p = MIDIPacketListInit(list);
  MIDIPacketListAdd(list, sizeof buf, p, 0, n, d);
  MIDIReceived(midi_src, list);
}

static void midi_read(const MIDIPacketList *list, void *ref, void *src) {
  (void)ref; (void)src;
  const MIDIPacket *p = &list->packet[0];
  for (UInt32 i = 0; i < list->numPackets; i++) {
    /* Split the packet into channel messages: running status is not used by CoreMIDI, but several messages can share a packet. */
    for (UInt16 at = 0; at < p->length;) {
      Byte s = p->data[at];
      int len = (s & 0xF0) == 0xC0 || (s & 0xF0) == 0xD0 ? 2 : (s >= 0xF0 ? 1 : 3);
      if (s < 0x80) break;
      if (at + len > p->length) break;
      if (len == 3) sbr_midi_in(bridge, &p->data[at], 3);
      at = (UInt16)(at + len);
    }
    p = MIDIPacketNext(p);
  }
}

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

static void usage(void) {
  fprintf(stderr, "usage: bus-bridge --map file [--osc-listen port] [--osc-send host:port] [--midi] [--learn spec] [--save]\n"
                  "                  [--name n] [--app id] [--iface ip] [--bus-port p] [--secs n]\n");
}

static void arm_learn(const char *spec) {
  char err[200];
  if (sbr_learn(bridge, spec, err, sizeof err)) fprintf(stderr, "learn: %s\n", err);
  else fprintf(stderr, "learning %s: move a control or send an OSC message\n", spec);
}

int main(int argc, char **argv) {
  const char *map = NULL, *send_to = NULL, *learn = NULL, *name = "Bridge", *app = "bridge.io", *iface = NULL;
  int listen_port = 0, use_midi = 0, save = 0, bus_port = 0;
  double secs = 0;
  for (int i = 1; i < argc; i++) {
    const char *a = argv[i], *v = i + 1 < argc ? argv[i + 1] : NULL;
    if (!strcmp(a, "--map") && v) { map = v; i++; }
    else if (!strcmp(a, "--osc-listen") && v) { listen_port = atoi(v); i++; }
    else if (!strcmp(a, "--osc-send") && v) { send_to = v; i++; }
    else if (!strcmp(a, "--midi")) use_midi = 1;
    else if (!strcmp(a, "--learn") && v) { learn = v; i++; }
    else if (!strcmp(a, "--save")) save = 1;
    else if (!strcmp(a, "--name") && v) { name = v; i++; }
    else if (!strcmp(a, "--app") && v) { app = v; i++; }
    else if (!strcmp(a, "--iface") && v) { iface = v; i++; }
    else if (!strcmp(a, "--bus-port") && v) { bus_port = atoi(v); i++; }
    else if (!strcmp(a, "--secs") && v) { secs = atof(v); i++; }
    else { usage(); return 1; }
  }
  if (!listen_port && !send_to && !use_midi) { fprintf(stderr, "bus-bridge needs --osc-listen, --osc-send or --midi\n"); usage(); return 1; }
  if (save && !map) { fprintf(stderr, "--save needs --map\n"); return 1; }

  sbus_config cfg = { .app = app, .name = name, .project = "", .tag = "", .iface = iface, .port = (uint16_t)bus_port,
                      .roles = SBUS_ROLE_PARAM_PUBLISHER | SBUS_ROLE_PARAM_CONTROLLER | SBUS_ROLE_CUE_SENDER };
  sbus *bus = sbus_open(&cfg);
  if (!bus) { fprintf(stderr, "can't open the bus\n"); return 2; }
  bridge = sbr_create(bus);
  char err[300];
  if (map && access(map, R_OK) == 0 && sbr_load(bridge, map, err, sizeof err)) { fprintf(stderr, "%s\n", err); return 2; }
  if (send_to) {
    if (open_send(send_to)) { fprintf(stderr, "can't send to %s\n", send_to); return 2; }
    sbr_set_osc_out(bridge, osc_send, NULL);
    fprintf(stderr, "OSC out to %s\n", send_to);
  }
  if (listen_port) {
    if (open_listen(listen_port)) { fprintf(stderr, "can't listen on port %d: %s\n", listen_port, strerror(errno)); return 2; }
    fprintf(stderr, "OSC in on %d\n", listen_port);
  }
  if (use_midi) {
    if (MIDIClientCreate(CFSTR("Siberia Bridge"), NULL, NULL, &client) || MIDISourceCreate(client, CFSTR("Siberia Bridge"), &midi_src) ||
        MIDIDestinationCreate(client, CFSTR("Siberia Bridge"), midi_read, NULL, &midi_dst)) { fprintf(stderr, "can't create the MIDI endpoints\n"); return 2; }
    sbr_set_midi_out(bridge, midi_send, NULL);
    fprintf(stderr, "MIDI endpoints \"Siberia Bridge\" ready\n");
  }
  fprintf(stderr, "%d rules, bus peer %s\n", sbr_rule_count(bridge), app);
  if (learn) arm_learn(learn);

  int stdin_open = !isatty(0) || 1;
  fcntl(0, F_SETFL, O_NONBLOCK);
  char inbuf[512];
  size_t inlen = 0;
  uint64_t start = sbus_now_ns();
  while (secs <= 0 || (double)(sbus_now_ns() - start) < secs * 1e9) {
    if (in_sock >= 0) {
      uint8_t buf[65536];
      ssize_t n;
      while ((n = recv(in_sock, buf, sizeof buf, 0)) > 0) sbr_osc_in(bridge, buf, (size_t)n);
    }
    if (stdin_open) {
      ssize_t n = read(0, inbuf + inlen, sizeof inbuf - inlen - 1);
      if (n == 0) stdin_open = 0;
      if (n > 0) {
        inlen += (size_t)n;
        char *nl;
        inbuf[inlen] = 0;
        while ((nl = strchr(inbuf, '\n'))) {
          *nl = 0;
          if (!strncmp(inbuf, "learn ", 6)) arm_learn(inbuf + 6);
          size_t rest = inlen - (size_t)(nl + 1 - inbuf);
          memmove(inbuf, nl + 1, rest + 1);
          inlen = rest;
        }
        if (inlen >= sizeof inbuf - 1) inlen = 0;
      }
    }
    char line[256];
    while (sbr_take_learned(bridge, line, sizeof line)) {
      printf("learned: %s\n", line);
      fflush(stdout);
      if (save) {
        FILE *f = fopen(map, "a");
        if (f) { fprintf(f, "%s\n", line); fclose(f); } else fprintf(stderr, "can't append to %s\n", map);
      }
    }
    sbr_tick(bridge);
    usleep(2000);
  }
  sbr_stats st;
  sbr_stats_get(bridge, &st);
  fprintf(stderr, "osc in %ld out %ld, midi in %ld out %ld, applied %ld, unresolved %ld\n", st.osc_in, st.osc_out, st.midi_in, st.midi_out, st.applied, st.unresolved);
  sbr_destroy(bridge);
  sbus_close(bus);
  return 0;
}
