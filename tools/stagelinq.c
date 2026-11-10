// StageLinQ bridge tool: finds Denon/Engine DJ players, follows their decks and prints DECK and
// CLOCK records as JSON lines (docs/bus-spec.md, "JSON debug form"), one per line on stdout.
// The suite bus library is not in C yet (SIB-4); this is the record stream a bus publisher takes.
//
//   build/stagelinq                 live: announce on UDP 51337, connect to every player heard
//   build/stagelinq replay FILE     replay a capture: lines "<ms> S|B <hex>" (StateMap, BeatInfo payloads)
//
// Unverified on hardware: see docs/stagelinq.md.
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "siberia_stagelinq.h"

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static slq_bridge bridge;
static sbd_model model;

static const char *const STATE_PATHS[] = {
    "/Engine/Deck%d/Play", "/Engine/Deck%d/DeckIsMaster", "/Engine/Deck%d/Track/SongLoaded",
    "/Engine/Deck%d/ExternalMixerVolume", "/Engine/Deck%d/SyncMode", "/Engine/Deck%d/Track/CurrentBPM",
    "/Engine/Deck%d/Track/SongName", "/Engine/Deck%d/Track/ArtistName", "/Engine/Deck%d/Track/TrackNetworkPath",
};

static void print_decks(uint64_t t) {
    char line[1024];
    for (int i = 0; i < SLQ_MAX_PLAYERS; i++)
        if (bridge.seen[i] && slq_json_deck(&bridge.decks[i], t, line, sizeof line)) puts(line);
}

static void print_clock(uint64_t t) {
    char line[512];
    const sbd_clock *c = sbd_tick(&model, t);
    if (c->source >= 0 && slq_json_clock(c, t, line, sizeof line)) puts(line);
}

// ---- replay ----

static int hex(const char *s, uint8_t *out, size_t cap) {
    size_t n = 0;
    while (s[0] && s[1] && s[0] != '\n' && n < cap) {
        char b[3] = {s[0], s[1], 0}, *end;
        out[n++] = (uint8_t)strtoul(b, &end, 16);
        if (*end) return -1;
        s += 2;
    }
    return (int)n;
}

static int replay(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) { perror(path); return 1; }
    char line[4096];
    uint8_t buf[2048];
    unsigned long ms = 0;
    int bad = 0;
    while (fgets(line, sizeof line, f)) {
        char kind;
        int off = 0;
        if (line[0] == '#' || line[0] == '\n') continue;
        if (sscanf(line, "%lu %c %n", &ms, &kind, &off) < 2 || off == 0) { bad++; continue; }
        int n = hex(line + off, buf, sizeof buf);
        int svc = kind == 'S' ? SLQ_SVC_STATEMAP : kind == 'B' ? SLQ_SVC_BEATINFO : 0;
        uint64_t t = (uint64_t)ms * 1000000ull;
        if (n < 0 || !svc || !slq_bridge_feed_frame(&bridge, &model, svc, buf, (size_t)n, t)) { bad++; continue; }
        print_decks(t);
        print_clock(t);
    }
    fclose(f);
    if (bad) fprintf(stderr, "%d lines skipped\n", bad);
    return 0;
}

// ---- live ----

typedef struct {
    int fd;
    int service;  // SLQ_SVC_*
    uint8_t buf[4096];
    size_t have;
} conn;

static int tcp_connect(struct in_addr ip, uint16_t port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons(port), .sin_addr = ip};
    struct timeval tv = {3, 0};
    if (fd < 0) return -1;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    if (connect(fd, (struct sockaddr *)&a, sizeof a) < 0) { close(fd); return -1; }
    return fd;
}

static int send_frame(int fd, const uint8_t *p, size_t n) {
    uint8_t hdr[4] = {(uint8_t)(n >> 24), (uint8_t)(n >> 16), (uint8_t)(n >> 8), (uint8_t)n};
    return write(fd, hdr, 4) == 4 && write(fd, p, n) == (ssize_t)n ? 0 : -1;
}

// Services request on the directory port; returns the ports of StateMap and BeatInfo (0 if absent).
static int ask_services(struct in_addr ip, uint16_t port, const uint8_t token[16], uint16_t *state_port,
                        uint16_t *beat_port) {
    int fd = tcp_connect(ip, port);
    uint8_t msg[64], buf[4096];
    size_t have = 0;
    *state_port = *beat_port = 0;
    if (fd < 0) return -1;
    size_t n = slq_encode_services_request(msg, sizeof msg, token);
    if (send_frame(fd, msg, n) < 0) { close(fd); return -1; }
    // Frames: 4-byte length, then a service announce, until a quiet second or the buffer is full.
    for (int spins = 0; spins < 20; spins++) {
        struct pollfd p = {.fd = fd, .events = POLLIN};
        if (poll(&p, 1, 1000) <= 0) break;
        ssize_t r = read(fd, buf + have, sizeof buf - have);
        if (r <= 0) break;
        have += (size_t)r;
        size_t o = 0;
        while (have - o >= 4) {
            size_t len = (size_t)buf[o] << 24 | (size_t)buf[o + 1] << 16 | (size_t)buf[o + 2] << 8 | buf[o + 3];
            if (len > sizeof buf - 4) { close(fd); return -1; }
            if (have - o < 4 + len) break;
            slq_service sv;
            if (slq_decode_service(buf + o + 4, len, &sv)) {
                if (strcmp(sv.name, "StateMap") == 0) *state_port = sv.port;
                if (strcmp(sv.name, "BeatInfo") == 0) *beat_port = sv.port;
            }
            o += 4 + len;
        }
        memmove(buf, buf + o, have - o);
        have -= o;
        if (*state_port && *beat_port) break;
    }
    close(fd);
    return *state_port || *beat_port ? 0 : -1;
}

static int open_service(struct in_addr ip, uint16_t port, const uint8_t token[16], const char *name, int svc,
                        conn *c) {
    uint8_t msg[256];
    int fd = tcp_connect(ip, port);
    if (fd < 0) return -1;
    size_t n = slq_encode_service_announce(msg, sizeof msg, token, name, 0);
    if (send_frame(fd, msg, n) < 0) { close(fd); return -1; }
    if (svc == SLQ_SVC_BEATINFO) {
        n = slq_encode_beat_start(msg, sizeof msg);
        if (send_frame(fd, msg, n) < 0) { close(fd); return -1; }
    } else {
        for (int d = 1; d <= SLQ_MAX_PLAYERS; d++)
            for (size_t k = 0; k < sizeof STATE_PATHS / sizeof *STATE_PATHS; k++) {
                char path[96];
                snprintf(path, sizeof path, STATE_PATHS[k], d);
                n = slq_encode_state_subscribe(msg, sizeof msg, path);
                if (send_frame(fd, msg, n) < 0) { close(fd); return -1; }
            }
    }
    c->fd = fd;
    c->service = svc;
    c->have = 0;
    return 0;
}

static void pump(conn *c) {
    ssize_t r = read(c->fd, c->buf + c->have, sizeof c->buf - c->have);
    if (r <= 0) { close(c->fd); c->fd = -1; fprintf(stderr, "service %d closed\n", c->service); return; }
    c->have += (size_t)r;
    size_t o = 0;
    while (c->have - o >= 4) {
        size_t len = (size_t)c->buf[o] << 24 | (size_t)c->buf[o + 1] << 16 | (size_t)c->buf[o + 2] << 8 | c->buf[o + 3];
        if (len > sizeof c->buf - 4) { close(c->fd); c->fd = -1; return; }  // desynced: drop the link
        if (c->have - o < 4 + len) break;
        slq_bridge_feed_frame(&bridge, &model, c->service, c->buf + o + 4, len, now_ns());
        o += 4 + len;
    }
    memmove(c->buf, c->buf + o, c->have - o);
    c->have -= o;
}

static int live(void) {
    int u = socket(AF_INET, SOCK_DGRAM, 0);
    int one = 1;
    setsockopt(u, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    setsockopt(u, SOL_SOCKET, SO_REUSEPORT, &one, sizeof one);
    setsockopt(u, SOL_SOCKET, SO_BROADCAST, &one, sizeof one);
    struct sockaddr_in any = {.sin_family = AF_INET, .sin_port = htons(SLQ_DISCOVERY_PORT)};
    if (u < 0 || bind(u, (struct sockaddr *)&any, sizeof any) < 0) { perror("udp 51337"); return 1; }

    slq_discovery me = {.port = 0};
    srand((unsigned)now_ns());
    for (int i = 0; i < 16; i++) me.token[i] = (uint8_t)rand();
    me.token[0] &= 0x7f;  // a token the players read as a plain client
    snprintf(me.device, sizeof me.device, "siberia");
    snprintf(me.action, sizeof me.action, "DISCOVERER_HOWDY_");
    snprintf(me.software, sizeof me.software, "siberia-stagelinq");
    snprintf(me.version, sizeof me.version, "0.1");

    conn conns[2 * 4];
    int nconn = 0;
    uint64_t last_howdy = 0, last_clock = 0, last_deck = 0;
    struct in_addr known[8];
    int nknown = 0;
    for (;;) {
        uint64_t t = now_ns();
        if (t - last_howdy > 1000000000ull) {
            uint8_t msg[256];
            size_t n = slq_encode_discovery(msg, sizeof msg, &me);
            struct sockaddr_in bc = {.sin_family = AF_INET, .sin_port = htons(SLQ_DISCOVERY_PORT)};
            bc.sin_addr.s_addr = htonl(INADDR_BROADCAST);
            if (n) sendto(u, msg, n, 0, (struct sockaddr *)&bc, sizeof bc);
            last_howdy = t;
        }
        struct pollfd p[1 + 8];
        int np = 0;
        p[np++] = (struct pollfd){.fd = u, .events = POLLIN};
        for (int i = 0; i < nconn; i++) p[np++] = (struct pollfd){.fd = conns[i].fd, .events = POLLIN};
        poll(p, (nfds_t)np, 20);
        if (p[0].revents & POLLIN) {
            uint8_t buf[1024];
            struct sockaddr_in from;
            socklen_t fl = sizeof from;
            ssize_t r = recvfrom(u, buf, sizeof buf, 0, (struct sockaddr *)&from, &fl);
            slq_discovery d;
            if (r > 0 && slq_decode_discovery(buf, (size_t)r, &d) && memcmp(d.token, me.token, 16) != 0 &&
                strcmp(d.action, "DISCOVERER_HOWDY_") == 0 && d.port) {
                int seen = 0;
                for (int i = 0; i < nknown; i++) seen |= known[i].s_addr == from.sin_addr.s_addr;
                if (!seen && nknown < 8 && nconn + 2 <= 8) {
                    uint16_t sp, bp;
                    fprintf(stderr, "found %s (%s %s) at %s:%u\n", d.device, d.software, d.version,
                            inet_ntoa(from.sin_addr), d.port);
                    if (ask_services(from.sin_addr, d.port, me.token, &sp, &bp) == 0) {
                        known[nknown++] = from.sin_addr;
                        if (sp && open_service(from.sin_addr, sp, me.token, "StateMap", SLQ_SVC_STATEMAP, &conns[nconn]) == 0) nconn++;
                        if (bp && open_service(from.sin_addr, bp, me.token, "BeatInfo", SLQ_SVC_BEATINFO, &conns[nconn]) == 0) nconn++;
                    } else {
                        fprintf(stderr, "no services from %s\n", inet_ntoa(from.sin_addr));
                    }
                }
            }
        }
        for (int i = 0; i < nconn; i++)
            if (p[1 + i].revents & (POLLIN | POLLHUP)) pump(&conns[i]);
        for (int i = 0; i < nconn;)  // drop closed links (the player is rediscovered by restart)
            if (conns[i].fd < 0) conns[i] = conns[--nconn];
            else i++;
        t = now_ns();
        if (t - last_clock >= 50000000ull) { print_clock(t); last_clock = t; }
        if (t - last_deck >= 500000000ull) { print_decks(t); last_deck = t; }
        fflush(stdout);
    }
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    slq_bridge_init(&bridge);
    sbd_init(&model);
    if (argc == 3 && strcmp(argv[1], "replay") == 0) return replay(argv[2]);
    if (argc != 1) { fprintf(stderr, "usage: stagelinq [replay FILE]\n"); return 2; }
    return live();
}
