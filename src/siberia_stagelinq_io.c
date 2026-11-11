// StageLinQ messages we send, frame dispatch and the JSON debug form. See siberia_stagelinq.h.
#include <stdio.h>
#include <string.h>

#include "siberia_stagelinq.h"

static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}
static size_t wr32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
    return 4;
}
// A UTF-16BE string with its length prefix; 0 if it does not fit in `cap` bytes.
static int wrstr(uint8_t *p, size_t cap, size_t *o, const char *s) {
    size_t n = strlen(s);
    if (*o + 4 + n * 2 > cap) return 0;
    *o += wr32(p + *o, (uint32_t)(n * 2));
    for (size_t i = 0; i < n; i++) {
        p[(*o)++] = 0;
        p[(*o)++] = (uint8_t)s[i];
    }
    return 1;
}

size_t slq_encode_discovery(uint8_t *out, size_t cap, const slq_discovery *d) {
    size_t o = 20;
    if (cap < 20) return 0;
    memcpy(out, "airD", 4);
    memcpy(out + 4, d->token, 16);
    if (!wrstr(out, cap, &o, d->device) || !wrstr(out, cap, &o, d->action) ||
        !wrstr(out, cap, &o, d->software) || !wrstr(out, cap, &o, d->version) || o + 2 > cap)
        return 0;
    out[o++] = (uint8_t)(d->port >> 8);
    out[o++] = (uint8_t)d->port;
    return o;
}

size_t slq_encode_services_request(uint8_t *out, size_t cap, const uint8_t token[16]) {
    if (cap < 20) return 0;
    wr32(out, SLQ_MSG_SERVICES_REQUEST);
    memcpy(out + 4, token, 16);
    return 20;
}

size_t slq_encode_service_announce(uint8_t *out, size_t cap, const uint8_t token[16], const char *service,
                                   uint16_t port) {
    size_t o = 20;
    if (cap < 20) return 0;
    wr32(out, SLQ_MSG_SERVICE_ANNOUNCE);
    memcpy(out + 4, token, 16);
    if (!wrstr(out, cap, &o, service) || o + 2 > cap) return 0;
    out[o++] = (uint8_t)(port >> 8);
    out[o++] = (uint8_t)port;
    return o;
}

size_t slq_encode_state_subscribe(uint8_t *out, size_t cap, const char *name) {
    size_t o = 8;
    if (cap < 8) return 0;
    memcpy(out, "smaa", 4);
    wr32(out + 4, SLQ_STATE_SUBSCRIBE);
    if (!wrstr(out, cap, &o, name) || o + 4 > cap) return 0;
    o += wr32(out + o, 0);  // interval: on change
    return o;
}

size_t slq_encode_beat_start(uint8_t *out, size_t cap) {
    if (cap < 8) return 0;
    wr32(out, SLQ_BEAT_START);
    wr32(out + 4, 0);
    return 8;
}

int slq_decode_service(const uint8_t *p, size_t len, slq_service *o) {
    memset(o, 0, sizeof *o);
    if (len < 24 || rd32(p) != SLQ_MSG_SERVICE_ANNOUNCE) return 0;
    uint32_t n = rd32(p + 20);
    if (n % 2 || n > len - 24 || len - 24 - n < 2) return 0;
    for (uint32_t i = 0; i < n / 2 && i + 1 < sizeof o->name; i++) o->name[i] = (char)p[25 + 2 * i];
    o->port = (uint16_t)(p[24 + n] << 8 | p[25 + n]);
    return 1;
}

int slq_bridge_feed_frame(slq_bridge *b, sbd_model *m, int service, const uint8_t *p, size_t len,
                          uint64_t now_ns) {
    if (service == SLQ_SVC_BEATINFO) {
        slq_beatinfo bi;
        if (!slq_decode_beatinfo(p, len, &bi)) return 0;
        slq_bridge_feed_beat(b, m, &bi, now_ns);
        return 1;
    }
    if (service == SLQ_SVC_STATEMAP) {
        slq_state st;
        if (!slq_decode_state(p, len, &st)) return 0;
        slq_bridge_feed_state(b, m, &st, now_ns);
        return 1;
    }
    return 0;
}

// Appends a JSON string (escaped, control characters become spaces) to out[*o..cap).
static int json_str(char *out, size_t cap, size_t *o, const char *s) {
    if (*o + 1 >= cap) return 0;
    out[(*o)++] = '"';
    for (; *s; s++) {
        if (*o + 3 >= cap) return 0;
        if (*s == '"' || *s == '\\') out[(*o)++] = '\\';
        out[(*o)++] = (unsigned char)*s < 0x20 ? ' ' : *s;
    }
    out[(*o)++] = '"';
    return 1;
}

static const char *tf(int x) { return x ? "true" : "false"; }

int slq_json_deck(const sbd_deck *d, uint64_t t_ns, char *out, size_t cap) {
    int n = snprintf(out, cap,
                     "{\"v\":\"1.0\",\"type\":\"DECK\",\"t\":%llu,\"deck\":%u,\"source\":%u,"
                     "\"source_name\":\"Denon\",\"playing\":%s,\"on_air\":%s,\"master\":%s,\"synced\":%s,"
                     "\"loaded\":%s,\"track_bpm\":%.3f,\"pitch\":%.4f,\"beat\":%.4f,\"anchor_ns\":%llu,"
                     "\"beats_per_bar\":%u,\"track_id\":",
                     (unsigned long long)t_ns, d->id, d->source, tf(d->flags & SBD_PLAYING),
                     tf(d->flags & SBD_ON_AIR), tf(d->flags & SBD_MASTER), tf(d->flags & SBD_SYNCED),
                     tf(d->flags & SBD_LOADED), (double)d->track_bpm, (double)d->pitch, d->beat,
                     (unsigned long long)d->anchor_ns, d->beats_per_bar);
    if (n < 0 || (size_t)n >= cap) return 0;
    size_t o = (size_t)n;
    if (!json_str(out, cap, &o, d->track_id)) return 0;
    if (o + 10 >= cap) return 0;
    memcpy(out + o, ",\"title\":", 9);
    o += 9;
    if (!json_str(out, cap, &o, d->title)) return 0;
    if (o + 11 >= cap) return 0;
    memcpy(out + o, ",\"artist\":", 10);
    o += 10;
    if (!json_str(out, cap, &o, d->artist) || o + 2 > cap) return 0;
    out[o++] = '}';
    out[o] = 0;
    return 1;
}

int slq_json_clock(const sbd_clock *c, uint64_t t_ns, char *out, size_t cap) {
    int n = snprintf(out, cap,
                     "{\"v\":\"1.0\",\"type\":\"CLOCK\",\"t\":%llu,\"tempo\":%.3f,\"beat\":%.4f,"
                     "\"anchor_ns\":%llu,\"timeline\":%u,\"beats_per_bar\":%u,\"source\":%u,\"deck\":%d,"
                     "\"handing_over\":%s}",
                     (unsigned long long)t_ns, c->tempo, c->beat, (unsigned long long)c->anchor_ns,
                     c->timeline, c->beats_per_bar, c->source < 0 ? 0u : (unsigned)SLQ_SOURCE_CODE, c->deck,
                     tf(c->handing_over));
    return n > 0 && (size_t)n < cap;
}
