// MAP family: 200 mappings paged by an owner and rebuilt identically by a viewer (pages
// arriving out of order), MAP_SET apply and ACK statuses, generation handling, owner away.
#include "siberia_map.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;
#define CHECK(c) do { if (!(c)) { failures++; printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)

static void fill(sbm_mapping* m, int i) {
    memset(m, 0, sizeof *m);
    m->enabled = i % 3 != 0;
    m->when_lost = i % 3;
    m->gain = 0.5f + i * 0.01f; m->centre = -1.0f + i * 0.005f; m->range = (float)(i % 7);
    m->smooth_ms = (uint32_t)(i * 10);
    m->src.kind = i % 4;
    snprintf(m->src.project, sizeof m->src.project, "Night set %d", i % 5);
    snprintf(m->src.tag, sizeof m->src.tag, i % 2 ? "window B" : "");
    snprintf(m->src.key, sizeof m->src.key, "rack1/scroll%d.speed", i);
    m->dst.kind = SBM_KIND_PARAM;
    snprintf(m->dst.project, sizeof m->dst.project, "Lights show with a long project name number %d", i);
    snprintf(m->dst.key, sizeof m->dst.key, "fixture%d/dimmer", i);
}

static int same(const sbm_mapping* a, const sbm_mapping* b) {
    return a->id == b->id && a->state == b->state && a->enabled == b->enabled && a->when_lost == b->when_lost &&
           a->gain == b->gain && a->centre == b->centre && a->range == b->range && a->smooth_ms == b->smooth_ms &&
           !memcmp(&a->src, &b->src, sizeof a->src) && !memcmp(&a->dst, &b->dst, sizeof a->dst);
}

// Encodes every page of t and feeds them to v in a shuffled order; returns the page count.
static int publish(const sbm_table* t, sbm_view* v) {
    int pages = sbm_pages(t, SBM_PAYLOAD_MAX);
    int order[256];
    for (int i = 0; i < pages; i++) order[i] = i;
    for (int i = pages - 1; i > 0; i--) { int j = rand() % (i + 1); int x = order[i]; order[i] = order[j]; order[j] = x; }
    for (int i = 0; i < pages; i++) {
        uint8_t buf[SBM_PAYLOAD_MAX];
        int n = sbm_encode_page(t, order[i], SBM_PAYLOAD_MAX, buf, sizeof buf);
        CHECK(n > 8 && n <= SBM_PAYLOAD_MAX);
        int r = sbm_view_page(v, buf, (size_t)n);
        CHECK(r == (i == pages - 1 ? 1 : 0));
    }
    return pages;
}

static void check_equal(const sbm_table* t, const sbm_view* v) {
    CHECK(v->complete);
    CHECK(v->table.generation == t->generation);
    CHECK(v->table.count == t->count);
    for (int i = 0; i < t->count && i < v->table.count; i++) CHECK(same(&t->entries[i], &v->table.entries[i]));
}

int main(void) {
    srand(7);
    static sbm_table owner;
    static sbm_view viewer;
    sbm_table_init(&owner, 0x1000);
    sbm_view_init(&viewer);
    for (int i = 0; i < 200; i++) { sbm_mapping m; fill(&m, i); CHECK(sbm_table_add(&owner, &m) == i + 1); }
    CHECK(owner.count == 200);

    // 1. Paged round trip, pages out of order.
    int pages = publish(&owner, &viewer);
    CHECK(pages > 1);
    check_equal(&owner, &viewer);
    printf("200 mappings in %d pages, rebuilt identically\n", pages);

    // A duplicate page and an old generation change nothing.
    uint8_t buf[SBM_PAYLOAD_MAX];
    int n = sbm_encode_page(&owner, 0, SBM_PAYLOAD_MAX, buf, sizeof buf);
    CHECK(sbm_view_page(&viewer, buf, (size_t)n) == 0);
    check_equal(&owner, &viewer);

    // 2. MAP_SET from a viewer: add, change, enable, remove, then the next MAP_DESCRIBE shows it.
    sbm_set s, d;
    uint8_t sbuf[SBM_SET_MIN + 2 * SBM_ENTRY_MAX];
    uint32_t id = 0, gen = owner.generation;
    memset(&s, 0, sizeof s);
    s.target = 0xA1B2C3D4E5F60718ull; s.generation = gen; s.op = SBM_OP_ADD;
    fill(&s.m, 999); s.m.id = 0;
    n = sbm_encode_set(&s, sbuf, sizeof sbuf);
    CHECK(n >= SBM_SET_MIN);
    CHECK(sbm_decode_set(sbuf, (size_t)n, &d) == 0);
    CHECK(d.target == s.target && d.op == SBM_OP_ADD && !memcmp(&d.m.src, &s.m.src, sizeof s.m.src));
    CHECK(sbm_apply_set(&owner, &d, &id) == SBM_ACK_DONE);
    CHECK(id == 201 && owner.generation == gen + 1 && owner.count == 201);
    publish(&owner, &viewer);
    check_equal(&owner, &viewer);
    CHECK(sbm_table_find(&viewer.table, 201) && sbm_table_find(&viewer.table, 201)->state == SBM_LIVE);

    s.op = SBM_OP_CHANGE; s.id = 201; s.m.gain = 2.0f; s.m.enabled = 0;
    n = sbm_encode_set(&s, sbuf, sizeof sbuf);
    CHECK(sbm_decode_set(sbuf, (size_t)n, &d) == 0);
    CHECK(sbm_apply_set(&owner, &d, &id) == SBM_ACK_DONE && id == 201);
    CHECK(sbm_table_find(&owner, 201)->gain == 2.0f && !sbm_table_find(&owner, 201)->enabled);

    s.op = SBM_OP_ENABLE; s.id = 0; s.m.enabled = 1;  // named by identities, stale id
    n = sbm_encode_set(&s, sbuf, sizeof sbuf);
    CHECK(sbm_decode_set(sbuf, (size_t)n, &d) == 0);
    CHECK(sbm_apply_set(&owner, &d, &id) == SBM_ACK_DONE && id == 201);
    CHECK(sbm_table_find(&owner, 201)->enabled);

    s.op = SBM_OP_REMOVE; s.id = 201;
    n = sbm_encode_set(&s, sbuf, sizeof sbuf);
    CHECK(sbm_decode_set(sbuf, (size_t)n, &d) == 0);
    CHECK(sbm_apply_set(&owner, &d, &id) == SBM_ACK_DONE);
    CHECK(sbm_table_find(&owner, 201)->state == SBM_REMOVED);
    publish(&owner, &viewer);
    check_equal(&owner, &viewer);
    CHECK(sbm_table_find(&viewer.table, 201)->state == SBM_REMOVED);
    CHECK(sbm_apply_set(&owner, &d, &id) == SBM_ACK_UNKNOWN);  // already removed
    sbm_table_compact(&owner);
    CHECK(owner.count == 200 && !sbm_table_find(&owner, 201));

    // Statuses: unknown id, refused when remote edits are off, malformed when truncated.
    s.op = SBM_OP_CHANGE; s.id = 4242; strcpy(s.m.src.key, "nope");
    n = sbm_encode_set(&s, sbuf, sizeof sbuf);
    CHECK(sbm_decode_set(sbuf, (size_t)n, &d) == 0);
    CHECK(sbm_apply_set(&owner, &d, &id) == SBM_ACK_UNKNOWN);
    owner.remote_edits = 0;
    CHECK(sbm_apply_set(&owner, &d, &id) == SBM_ACK_REFUSED);
    owner.remote_edits = 1;
    CHECK(sbm_decode_set(sbuf, (size_t)n - 3, &d) == -1);
    CHECK(sbm_decode_set(sbuf, SBM_SET_MIN - 1, &d) == -1);
    sbuf[16] = 9;
    CHECK(sbm_decode_set(sbuf, (size_t)n, &d) == -1);

    // 3. Owner restart: viewers show the old table as away, then take the new generation.
    sbm_view_owner_away(&viewer, 1);
    CHECK(viewer.owner_away && viewer.table.entries[0].state == SBM_AWAY);
    static sbm_table owner2;
    sbm_table_init(&owner2, 0x2000);
    for (int i = 0; i < 50; i++) { sbm_mapping m; fill(&m, i); sbm_table_add(&owner2, &m); }
    publish(&owner2, &viewer);
    check_equal(&owner2, &viewer);
    CHECK(!viewer.owner_away && viewer.table.entries[0].state == SBM_LIVE);

    // A newer generation's page discards a half-collected one.
    static sbm_table owner3;
    sbm_table_init(&owner3, 0x3000);
    for (int i = 0; i < 20; i++) { sbm_mapping m; fill(&m, i); sbm_table_add(&owner3, &m); }
    n = sbm_encode_page(&owner3, 0, SBM_PAYLOAD_MAX, buf, sizeof buf);
    CHECK(sbm_view_page(&viewer, buf, (size_t)n) == 0 && viewer.collecting == 0x3000);
    owner3.generation = 0x3001;
    publish(&owner3, &viewer);
    check_equal(&owner3, &viewer);

    // Malformed page: bad page index, truncated entry.
    n = sbm_encode_page(&owner3, 0, SBM_PAYLOAD_MAX, buf, sizeof buf);
    buf[4] = buf[5];
    CHECK(sbm_view_page(&viewer, buf, (size_t)n) == -1);
    owner3.generation = 0x3002;
    n = sbm_encode_page(&owner3, 0, SBM_PAYLOAD_MAX, buf, sizeof buf);
    CHECK(sbm_view_page(&viewer, buf, (size_t)n - 5) == -1);
    CHECK(viewer.table.generation == 0x3001);

    // Empty table: one page, zero entries.
    static sbm_table empty;
    sbm_table_init(&empty, 0x4000);
    CHECK(sbm_pages(&empty, SBM_PAYLOAD_MAX) == 1);
    n = sbm_encode_page(&empty, 0, SBM_PAYLOAD_MAX, buf, sizeof buf);
    CHECK(n == 8 && sbm_view_page(&viewer, buf, 8) == 1 && viewer.table.count == 0);

    printf(failures ? "test_map: %d failures\n" : "test_map: ok\n", failures);
    return failures ? 1 : 0;
}
