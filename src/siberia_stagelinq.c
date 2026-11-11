#include "siberia_stagelinq.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}
static uint64_t rd64(const uint8_t *p) { return (uint64_t)rd32(p) << 32 | rd32(p + 4); }
static double rdf64(const uint8_t *p) {
    uint64_t u = rd64(p);
    double d;
    memcpy(&d, &u, sizeof d);
    return d;
}

// A length-prefixed UTF-16BE string; non-ASCII becomes '?'. Advances *off. 0 on overrun.
static int rdstr(const uint8_t *p, size_t len, size_t *off, char *out, size_t cap) {
    if (*off + 4 > len) return 0;
    uint32_t n = rd32(p + *off);
    *off += 4;
    if (n % 2 || n > len - *off) return 0;
    size_t chars = n / 2, w = 0;
    for (size_t i = 0; i < chars; i++) {
        unsigned c = (unsigned)p[*off + 2 * i] << 8 | p[*off + 2 * i + 1];
        if (w + 1 < cap) out[w++] = c < 0x80 ? (char)c : '?';
    }
    if (cap) out[w] = 0;
    *off += n;
    return 1;
}

int slq_decode_discovery(const uint8_t *p, size_t len, slq_discovery *o) {
    memset(o, 0, sizeof *o);
    if (len < 20 || memcmp(p, "airD", 4) != 0) return 0;
    memcpy(o->token, p + 4, 16);
    size_t off = 20;
    if (!rdstr(p, len, &off, o->device, sizeof o->device)) return 0;
    if (!rdstr(p, len, &off, o->action, sizeof o->action)) return 0;
    if (!rdstr(p, len, &off, o->software, sizeof o->software)) return 0;
    if (!rdstr(p, len, &off, o->version, sizeof o->version)) return 0;
    if (off + 2 > len) return 0;
    o->port = (uint16_t)(p[off] << 8 | p[off + 1]);
    return 1;
}

int slq_decode_beatinfo(const uint8_t *p, size_t len, slq_beatinfo *o) {
    memset(o, 0, sizeof *o);
    if (len < 16) return 0;
    if (rd32(p) != 0) return 0;  // message id 0: stream data
    o->clock_ns = rd64(p + 4);
    uint32_t n = rd32(p + 12);
    if (n == 0 || n > SLQ_MAX_PLAYERS) return 0;
    if (len < 16 + (size_t)n * 24) return 0;
    o->players = n;
    for (uint32_t i = 0; i < n; i++) {
        const uint8_t *q = p + 16 + i * 24;
        o->beat[i] = rdf64(q);
        o->total_beats[i] = rdf64(q + 8);
        o->bpm[i] = rdf64(q + 16);
    }
    return 1;
}

int slq_decode_state(const uint8_t *p, size_t len, slq_state *o) {
    memset(o, 0, sizeof *o);
    if (len < 8 || memcmp(p, "smaa", 4) != 0) return 0;
    if (rd32(p + 4) != 0x000007d2) return 0;  // value emitted
    size_t off = 8;
    if (!rdstr(p, len, &off, o->name, sizeof o->name)) return 0;
    if (!rdstr(p, len, &off, o->json, sizeof o->json)) return 0;
    return 1;
}

// Finds `"key":` and returns a pointer to the value, or NULL.
static const char *find_key(const char *json, const char *key) {
    char pat[40];
    size_t kl = strlen(key);
    if (kl + 4 > sizeof pat) return NULL;
    pat[0] = '"';
    memcpy(pat + 1, key, kl);
    pat[kl + 1] = '"';
    pat[kl + 2] = ':';
    pat[kl + 3] = 0;
    const char *s = strstr(json, pat);
    if (!s) return NULL;
    s += kl + 3;
    while (*s == ' ') s++;
    return s;
}

int slq_json_number(const char *json, const char *key, double *out) {
    const char *s = find_key(json, key);
    if (!s) return 0;
    char *end;
    double v = strtod(s, &end);
    if (end == s) return 0;
    *out = v;
    return 1;
}

int slq_json_bool(const char *json, const char *key, int *out) {
    const char *s = find_key(json, key);
    if (!s) return 0;
    if (strncmp(s, "true", 4) == 0) { *out = 1; return 1; }
    if (strncmp(s, "false", 5) == 0) { *out = 0; return 1; }
    return 0;
}

int slq_json_string(const char *json, const char *key, char *out, size_t cap) {
    const char *s = find_key(json, key);
    if (!s || *s != '"' || !cap) return 0;
    s++;
    size_t w = 0;
    while (*s && *s != '"') {
        if (*s == '\\' && s[1]) s++;
        if (w + 1 < cap) out[w++] = *s;
        s++;
    }
    if (*s != '"') return 0;
    out[w] = 0;
    return 1;
}

void slq_bridge_init(slq_bridge *b) { memset(b, 0, sizeof *b); }

static void publish(slq_bridge *b, sbd_model *m, int i, uint64_t now_ns) {
    sbd_deck *d = &b->decks[i];
    d->id = (uint8_t)(i + 1);
    d->source = SLQ_SOURCE_CODE;
    if (!d->beats_per_bar) d->beats_per_bar = 4;
    d->has_downbeat = 1;
    if (!d->pitch) d->pitch = 1.0f;
    sbd_deck_update(m, d, now_ns);
}

void slq_bridge_feed_beat(slq_bridge *b, sbd_model *m, const slq_beatinfo *bi, uint64_t now_ns) {
    uint64_t delay = (uint64_t)(b->input_delay_ms * 1e6);
    uint64_t at = now_ns > delay ? now_ns - delay : 0;
    for (uint32_t i = 0; i < bi->players && i < SLQ_MAX_PLAYERS; i++) {
        sbd_deck *d = &b->decks[i];
        // A player with no track reports a zero BPM: keep the grid, publish it unloaded.
        d->beat = bi->beat[i];
        d->anchor_ns = at;
        if (bi->bpm[i] > 0) {
            double base = b->track_bpm[i] > 0 ? b->track_bpm[i] : bi->bpm[i];
            d->track_bpm = (float)base;
            d->pitch = (float)(bi->bpm[i] / base);
        }
        b->seen[i] = 1;
        publish(b, m, i, now_ns);
    }
}

static void setflag(sbd_deck *d, unsigned bit, int on) {
    if (on) d->flags = (uint8_t)(d->flags | bit);
    else d->flags = (uint8_t)(d->flags & ~bit);
}

void slq_bridge_feed_state(slq_bridge *b, sbd_model *m, const slq_state *st, uint64_t now_ns) {
    int n = 0;
    if (strncmp(st->name, "/Engine/Deck", 12) != 0 || st->name[12] < '1' || st->name[12] > '4' ||
        st->name[13] != '/')
        return;
    n = st->name[12] - '1';
    const char *field = st->name + 14;
    sbd_deck *d = &b->decks[n];
    int flag;
    double num;
    char str[64];
    if (strcmp(field, "Play") == 0 && slq_json_bool(st->json, "state", &flag)) {
        setflag(d, SBD_PLAYING, flag);
    } else if (strcmp(field, "DeckIsMaster") == 0 && slq_json_bool(st->json, "state", &flag)) {
        setflag(d, SBD_MASTER, flag);
    } else if (strcmp(field, "Track/SongLoaded") == 0 && slq_json_bool(st->json, "state", &flag)) {
        setflag(d, SBD_LOADED, flag);
        if (!flag) {  // the track left: stale metadata goes with it
            d->title[0] = d->artist[0] = d->track_id[0] = d->musical_key[0] = 0;
            b->track_bpm[n] = 0;
        }
    } else if (strcmp(field, "ExternalMixerVolume") == 0 && slq_json_number(st->json, "value", &num)) {
        setflag(d, SBD_ON_AIR, num > 0.01);
    } else if (strcmp(field, "SyncMode") == 0 && slq_json_number(st->json, "value", &num)) {
        setflag(d, SBD_SYNCED, num > 0.5);
    } else if (strcmp(field, "Track/CurrentBPM") == 0 && slq_json_number(st->json, "value", &num)) {
        b->track_bpm[n] = num;
        if (num > 0 && b->seen[n]) {  // keep the effective tempo, split into base and pitch
            double eff = sbd_deck_tempo(d);
            d->track_bpm = (float)num;
            if (eff > 0) d->pitch = (float)(eff / num);
        }
    } else if (strcmp(field, "Track/SongName") == 0 && slq_json_string(st->json, "string", str, sizeof str)) {
        snprintf(d->title, sizeof d->title, "%s", str);
    } else if (strcmp(field, "Track/ArtistName") == 0 && slq_json_string(st->json, "string", str, sizeof str)) {
        snprintf(d->artist, sizeof d->artist, "%s", str);
    } else if (strcmp(field, "Track/TrackNetworkPath") == 0 && slq_json_string(st->json, "string", str, sizeof str)) {
        snprintf(d->track_id, sizeof d->track_id, "%s", str);
    } else {
        return;
    }
    if (b->seen[n]) publish(b, m, n, now_ns);
}
