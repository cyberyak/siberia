// Bus MAP family codec and tables. See include/siberia_map.h and docs/bus-spec.md.
#include "siberia_map.h"

#include <math.h>
#include <string.h>

// ---- little-endian helpers ----
static void put32(uint8_t* p, uint32_t v) { p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24; }
static void put64(uint8_t* p, uint64_t v) { put32(p, (uint32_t)v); put32(p + 4, (uint32_t)(v >> 32)); }
static void putf(uint8_t* p, float f) { uint32_t v; memcpy(&v, &f, 4); put32(p, v); }
static uint32_t get32(const uint8_t* p) { return p[0] | (p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }
static uint64_t get64(const uint8_t* p) { return get32(p) | ((uint64_t)get32(p + 4) << 32); }
static float getf(const uint8_t* p) { uint32_t v = get32(p); float f; memcpy(&f, &v, 4); return f; }

static size_t str_len(const char* s, size_t max) { size_t n = strlen(s); return n > max ? max : n; }
static size_t str_size(const char* s, size_t max) { return 1 + str_len(s, max); }
static size_t put_str(uint8_t* p, const char* s, size_t max) {
    size_t n = str_len(s, max);
    p[0] = (uint8_t)n;
    memcpy(p + 1, s, n);
    return 1 + n;
}
// Returns bytes consumed, 0 if the string overruns the message or its limit.
static size_t get_str(const uint8_t* p, size_t avail, char* out, size_t max) {
    if (avail < 1) return 0;
    size_t n = p[0];
    if (n > max || avail < 1 + n) return 0;
    memcpy(out, p + 1, n);
    out[n] = 0;
    return 1 + n;
}

static size_t identity_size(const sbm_identity* i) {
    return 1 + str_size(i->project, SBM_NAME_MAX) + str_size(i->tag, SBM_NAME_MAX) + str_size(i->key, SBM_KEY_MAX);
}
static size_t put_identity(uint8_t* p, const sbm_identity* i) {
    size_t n = 0;
    p[n++] = i->kind;
    n += put_str(p + n, i->project, SBM_NAME_MAX);
    n += put_str(p + n, i->tag, SBM_NAME_MAX);
    n += put_str(p + n, i->key, SBM_KEY_MAX);
    return n;
}
static size_t get_identity(const uint8_t* p, size_t avail, sbm_identity* i) {
    size_t n = 0, k;
    if (avail < 1) return 0;
    memset(i, 0, sizeof *i);
    i->kind = p[n++];
    if (!(k = get_str(p + n, avail - n, i->project, SBM_NAME_MAX))) return 0; n += k;
    if (!(k = get_str(p + n, avail - n, i->tag, SBM_NAME_MAX))) return 0; n += k;
    if (!(k = get_str(p + n, avail - n, i->key, SBM_KEY_MAX))) return 0; n += k;
    return n;
}

static size_t entry_size(const sbm_mapping* m) { return 24 + identity_size(&m->src) + identity_size(&m->dst); }
static size_t put_entry(uint8_t* p, const sbm_mapping* m) {
    put32(p, m->id);
    p[4] = m->state; p[5] = m->enabled ? 1 : 0; p[6] = m->when_lost; p[7] = 0;
    putf(p + 8, m->gain); putf(p + 12, m->centre); putf(p + 16, m->range);
    put32(p + 20, m->smooth_ms);
    size_t n = 24;
    n += put_identity(p + n, &m->src);
    n += put_identity(p + n, &m->dst);
    return n;
}
static size_t get_entry(const uint8_t* p, size_t avail, sbm_mapping* m) {
    if (avail < 24) return 0;
    memset(m, 0, sizeof *m);
    m->id = get32(p);
    m->state = p[4]; m->enabled = p[5] & 1; m->when_lost = p[6];
    m->gain = getf(p + 8); m->centre = getf(p + 12); m->range = getf(p + 16);
    m->smooth_ms = get32(p + 20);
    size_t n = 24, k;
    if (!(k = get_identity(p + n, avail - n, &m->src))) return 0; n += k;
    if (!(k = get_identity(p + n, avail - n, &m->dst))) return 0; n += k;
    return n;
}

// Canonical form of the fields a sender may not set: unknown enums become "other".
static void normalise(sbm_mapping* m) {
    if (m->state > SBM_REMOVED) m->state = SBM_LIVE;
    if (m->when_lost > SBM_LOST_ZERO) m->when_lost = SBM_LOST_HOLD;
    m->enabled = m->enabled ? 1 : 0;
    m->src.project[SBM_NAME_MAX] = m->src.tag[SBM_NAME_MAX] = m->src.key[SBM_KEY_MAX] = 0;
    m->dst.project[SBM_NAME_MAX] = m->dst.tag[SBM_NAME_MAX] = m->dst.key[SBM_KEY_MAX] = 0;
}


// Untrusted input: strict UTF-8 (no overlongs, surrogates or > U+10FFFF), finite numbers, sane level.
static int sbm_utf8_ok(const char* s) {
    const uint8_t* p = (const uint8_t*)s;
    while (*p) {
        if (*p < 0x80) { p++; continue; }
        int n = *p >= 0xF0 ? 3 : *p >= 0xE0 ? 2 : *p >= 0xC2 ? 1 : -1;
        if (n < 0 || *p > 0xF4) return 0;
        uint32_t c = *p & (0x3F >> n);
        for (int i = 1; i <= n; i++) { if ((p[i] & 0xC0) != 0x80) return 0; c = (c << 6) | (p[i] & 0x3F); }
        if ((n == 2 && c < 0x800) || (n == 3 && (c < 0x10000 || c > 0x10FFFF)) || (c >= 0xD800 && c <= 0xDFFF)) return 0;
        p += n + 1;
    }
    return 1;
}
int sbm_valid_mapping(const sbm_mapping* m) {
    const sbm_identity* ids[2] = { &m->src, &m->dst };
    for (int i = 0; i < 2; i++) {
        if (ids[i]->kind > SBM_KIND_CHANNEL) return 0;
        if (!sbm_utf8_ok(ids[i]->project) || !sbm_utf8_ok(ids[i]->tag) || !sbm_utf8_ok(ids[i]->key)) return 0;
    }
    if (!isfinite(m->gain) || !isfinite(m->centre) || !isfinite(m->range)) return 0;
    if ((m->src.kind == SBM_KIND_CHANNEL) != (m->dst.kind == SBM_KIND_CHANNEL)) return 0;  // a matrix row joins two channels
    if (m->src.kind == SBM_KIND_CHANNEL && (!m->src.key[0] || !m->dst.key[0] || m->gain < 0.f || m->gain > SBM_LEVEL_MAX)) return 0;
    return 1;
}

// ---- owner ----
void sbm_table_init(sbm_table* t, uint32_t generation) {
    memset(t, 0, sizeof *t);
    t->generation = generation ? generation : 1;
    t->next_id = 1;
    t->remote_edits = 1;
}

int sbm_table_add(sbm_table* t, const sbm_mapping* m) {
    if (t->count >= SBM_MAX_ENTRIES) return 0;
    sbm_mapping* e = &t->entries[t->count++];
    *e = *m;
    e->id = t->next_id++;
    if (e->state == SBM_REMOVED) e->state = SBM_LIVE;
    normalise(e);
    return (int)e->id;
}

static sbm_mapping* find_mut(sbm_table* t, uint32_t id) {
    for (int i = 0; i < t->count; i++) if (t->entries[i].id == id) return &t->entries[i];
    return NULL;
}
const sbm_mapping* sbm_table_find(const sbm_table* t, uint32_t id) { return find_mut((sbm_table*)t, id); }

static int same_identity(const sbm_identity* a, const sbm_identity* b) {
    return a->kind == b->kind && !strcmp(a->project, b->project) && !strcmp(a->tag, b->tag) && !strcmp(a->key, b->key);
}

// Greedy fill: entries [first, last) of `page`. Returns 0 if the page doesn't exist.
static int page_bounds(const sbm_table* t, size_t payload_max, int page, int* first, int* last) {
    int i = 0, p = 0;
    if (payload_max > SBM_PAYLOAD_MAX) payload_max = SBM_PAYLOAD_MAX;
    do {
        int start = i;
        size_t used = 8;
        while (i < t->count) {
            size_t n = entry_size(&t->entries[i]);
            if (used + n > payload_max && i > start) break;
            used += n;  // an entry never exceeds 378 bytes, so it always fits an empty page
            i++;
        }
        if (p == page) { *first = start; *last = i; return 1; }
        p++;
    } while (i < t->count && p < 255);
    return 0;
}

int sbm_pages(const sbm_table* t, size_t payload_max) {
    int first, last, p = 0;
    while (p < 255 && page_bounds(t, payload_max, p, &first, &last)) p++;
    return p;
}

int sbm_encode_page(const sbm_table* t, int page, size_t payload_max, uint8_t* out, size_t cap) {
    int first, last;
    if (page < 0 || page > 254 || !page_bounds(t, payload_max, page, &first, &last)) return 0;
    int pages = sbm_pages(t, payload_max);
    if (cap < 8) return -1;
    put32(out, t->generation);
    out[4] = (uint8_t)page;
    out[5] = (uint8_t)pages;
    out[6] = (uint8_t)(last - first);
    out[7] = (uint8_t)((last - first) >> 8);
    size_t n = 8;
    for (int i = first; i < last; i++) {
        if (n + entry_size(&t->entries[i]) > cap) return -1;
        n += put_entry(out + n, &t->entries[i]);
    }
    return (int)n;
}

int sbm_apply_set(sbm_table* t, const sbm_set* s, uint32_t* id_out) {
    if (!t->remote_edits) return SBM_ACK_REFUSED;
    if (s->op > SBM_OP_ENABLE) return SBM_ACK_MALFORMED;
    if ((s->op == SBM_OP_ADD || s->op == SBM_OP_CHANGE) && !sbm_valid_mapping(&s->m)) return SBM_ACK_MALFORMED;
    if (s->op == SBM_OP_ADD) {
        sbm_mapping m = s->m;
        m.state = SBM_LIVE;
        int id = sbm_table_add(t, &m);
        if (!id) return SBM_ACK_REFUSED;
        t->generation++;
        if (id_out) *id_out = (uint32_t)id;
        return SBM_ACK_DONE;
    }
    sbm_mapping* e = s->id ? find_mut(t, s->id) : NULL;
    if (!e) {  // name it by identities instead, so a stale id or generation still lands
        for (int i = 0; i < t->count; i++) {
            sbm_mapping* c = &t->entries[i];
            if (c->state != SBM_REMOVED && same_identity(&c->src, &s->m.src) && same_identity(&c->dst, &s->m.dst)) { e = c; break; }
        }
    }
    if (!e || e->state == SBM_REMOVED) return SBM_ACK_UNKNOWN;
    switch (s->op) {
    case SBM_OP_CHANGE:
        e->gain = s->m.gain; e->centre = s->m.centre; e->range = s->m.range;
        e->smooth_ms = s->m.smooth_ms; e->when_lost = s->m.when_lost; e->enabled = s->m.enabled;
        break;
    case SBM_OP_REMOVE: e->state = SBM_REMOVED; break;
    case SBM_OP_ENABLE: e->enabled = s->m.enabled; break;
    }
    normalise(e);
    t->generation++;
    if (id_out) *id_out = e->id;
    return SBM_ACK_DONE;
}

void sbm_table_compact(sbm_table* t) {
    int w = 0;
    for (int i = 0; i < t->count; i++) if (t->entries[i].state != SBM_REMOVED) t->entries[w++] = t->entries[i];
    if (w != t->count) { t->count = w; t->generation++; }
}

// ---- MAP_SET ----
int sbm_encode_set(const sbm_set* s, uint8_t* out, size_t cap) {
    size_t need = SBM_SET_MIN + identity_size(&s->m.src) + identity_size(&s->m.dst);
    if (cap < need) return -1;
    put64(out, s->target);
    put32(out + 8, s->generation);
    put32(out + 12, s->id);
    out[16] = s->op; out[17] = s->m.enabled ? 1 : 0; out[18] = s->m.when_lost; out[19] = 0;
    putf(out + 20, s->m.gain); putf(out + 24, s->m.centre); putf(out + 28, s->m.range);
    put32(out + 32, s->m.smooth_ms);
    size_t n = 36;
    n += put_identity(out + n, &s->m.src);
    n += put_identity(out + n, &s->m.dst);
    return (int)n;
}

int sbm_decode_set(const uint8_t* p, size_t len, sbm_set* s) {
    if (len < SBM_SET_MIN) return -1;
    memset(s, 0, sizeof *s);
    s->target = get64(p);
    s->generation = get32(p + 8);
    s->id = get32(p + 12);
    s->op = p[16];
    s->m.enabled = p[17] & 1; s->m.when_lost = p[18];
    s->m.gain = getf(p + 20); s->m.centre = getf(p + 24); s->m.range = getf(p + 28);
    s->m.smooth_ms = get32(p + 32);
    size_t n = 36, k;
    if (!(k = get_identity(p + n, len - n, &s->m.src))) return -1; n += k;
    if (!(k = get_identity(p + n, len - n, &s->m.dst))) return -1; n += k;
    if (s->op > SBM_OP_ENABLE) return -1;
    if (s->op <= SBM_OP_CHANGE && !sbm_valid_mapping(&s->m)) return -1;
    normalise(&s->m);
    return 0;
}

// ---- viewer ----
void sbm_view_init(sbm_view* v) {
    memset(v, 0, sizeof *v);
    sbm_table_init(&v->table, 0);
    v->table.count = 0;
}

static int newer(uint32_t a, uint32_t b) { return (int32_t)(a - b) > 0; }

static void sort_by_id(sbm_mapping* e, int n) {  // insertion sort; pages are nearly in order
    for (int i = 1; i < n; i++) {
        sbm_mapping m = e[i];
        int j = i - 1;
        while (j >= 0 && newer(e[j].id, m.id)) { e[j + 1] = e[j]; j--; }
        e[j + 1] = m;
    }
}

int sbm_view_page(sbm_view* v, const uint8_t* p, size_t len) {
    if (len < 8) return -1;
    uint32_t gen = get32(p);
    uint8_t page = p[4], pages = p[5];
    unsigned count = p[6] | (p[7] << 8);
    if (pages == 0 || page >= pages) return -1;
    if (v->complete && !newer(gen, v->table.generation)) return 0;  // old generation
    if (!v->pages || gen != v->collecting) {  // first page of a generation
        if (v->pages && !newer(gen, v->collecting)) return 0;
        v->collecting = gen; v->pages = pages; v->partial_count = 0;
        memset(v->have, 0, sizeof v->have);
    }
    if (pages != v->pages) return -1;
    if (v->have[page >> 3] & (1u << (page & 7))) return 0;  // duplicate page
    size_t n = 8;
    int start = v->partial_count;
    for (unsigned i = 0; i < count; i++) {
        if (v->partial_count >= SBM_MAX_ENTRIES) { v->partial_count = start; return -1; }
        size_t k = get_entry(p + n, len - n, &v->partial[v->partial_count]);
        if (!k) { v->partial_count = start; return -1; }
        normalise(&v->partial[v->partial_count]);
        v->partial_count++;
        n += k;
    }
    v->have[page >> 3] |= (uint8_t)(1u << (page & 7));
    for (unsigned i = 0; i < pages; i++) if (!(v->have[i >> 3] & (1u << (i & 7)))) return 0;
    sort_by_id(v->partial, v->partial_count);
    v->table.generation = gen;
    v->table.count = v->partial_count;
    memcpy(v->table.entries, v->partial, sizeof(sbm_mapping) * (size_t)v->partial_count);
    v->complete = 1;
    v->owner_away = 0;
    v->pages = 0;
    return 1;
}

void sbm_view_owner_away(sbm_view* v, int away) {
    v->owner_away = away ? 1 : 0;
    for (int i = 0; i < v->table.count; i++) {
        sbm_mapping* e = &v->table.entries[i];
        if (away && e->state == SBM_LIVE) e->state = SBM_AWAY;
        else if (!away && e->state == SBM_AWAY) e->state = SBM_LIVE;
    }
}
