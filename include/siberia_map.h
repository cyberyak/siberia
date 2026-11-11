// Bus MAP family (docs/bus-spec.md, "Mappings"): MAP_DESCRIBE 0x0601 paged state and
// MAP_SET 0x0602 acknowledged edit requests.
//
// Pure codec and tables, no transport: the mapping owner (the console) keeps an sbm_table,
// encodes it as pages and applies decoded MAP_SETs, answering with an ACK status; a viewer
// feeds MAP_DESCRIBE payloads into an sbm_view and reads the rebuilt table out.
#ifndef SIBERIA_MAP_H
#define SIBERIA_MAP_H

#include <stddef.h>
#include <stdint.h>

#define SBM_MAP_DESCRIBE 0x0601
#define SBM_MAP_SET 0x0602
#define SBM_ROLE_OWNER (1u << 8)   // CAPABILITIES roles bit 8: mapping owner
#define SBM_ROLE_VIEWER (1u << 9)  // bit 9: mapping viewer

#define SBM_NAME_MAX 63    // project, tag
#define SBM_KEY_MAX 47     // key or stream name
#define SBM_PAYLOAD_MAX 1152  // page payload limit with a bus key; safe without one too
#define SBM_MAX_ENTRIES 512
#define SBM_ENTRY_MAX (24 + 2 * (1 + 1 + SBM_NAME_MAX + 1 + SBM_NAME_MAX + 1 + SBM_KEY_MAX))  // 378
#define SBM_SET_MIN 36
#define SBM_LEVEL_MAX 16.0f  // a matrix level above this is malformed

enum { SBM_KIND_PARAM = 0, SBM_KIND_CV = 1, SBM_KIND_FEED = 2, SBM_KIND_CUE = 3,
       SBM_KIND_CHANNEL = 4 };  // matrix row: src and dst are both channels, gain is the level
enum { SBM_LIVE = 0, SBM_AWAY = 1, SBM_HIDDEN = 2, SBM_REMOVED = 3 };
enum { SBM_LOST_HOLD = 0, SBM_LOST_CENTRE = 1, SBM_LOST_ZERO = 2 };
enum { SBM_OP_ADD = 0, SBM_OP_CHANGE = 1, SBM_OP_REMOVE = 2, SBM_OP_ENABLE = 3 };
enum {  // ACK statuses, as the spec's ACK message
    SBM_ACK_ACCEPTED = 0, SBM_ACK_DONE = 1, SBM_ACK_UNKNOWN = 2,
    SBM_ACK_REFUSED = 3, SBM_ACK_STALE = 4, SBM_ACK_MALFORMED = 5,
};

typedef struct {
    uint8_t kind;
    char project[SBM_NAME_MAX + 1];
    char tag[SBM_NAME_MAX + 1];
    char key[SBM_KEY_MAX + 1];
} sbm_identity;

typedef struct {
    uint32_t id;         // stable while the owner runs; 0 only in an add request
    uint8_t state;       // SBM_LIVE ..
    uint8_t enabled;
    uint8_t when_lost;   // SBM_LOST_*
    float gain, centre, range;
    uint32_t smooth_ms;
    sbm_identity src, dst;
} sbm_mapping;

typedef struct {  // the owner's table, sorted by id
    uint32_t generation;
    uint32_t next_id;
    int remote_edits;    // 0: MAP_SET is refused with status 3
    int count;
    sbm_mapping entries[SBM_MAX_ENTRIES];
} sbm_table;

typedef struct {  // a MAP_SET
    uint64_t target;     // owner's sender id
    uint32_t generation; // the generation the sender saw; 0 if unknown
    uint32_t id;         // 0 for add, or when the sender names the mapping by identities
    uint8_t op;          // SBM_OP_*
    sbm_mapping m;       // id and state ignored; identities always sent so a stale id still lands
} sbm_set;

typedef struct {  // a viewer's copy
    sbm_table table;     // last complete generation
    int complete;        // table holds a complete generation
    int owner_away;
    uint32_t collecting; // generation being collected
    uint8_t pages;
    uint8_t have[32];    // bitmap of pages received
    int partial_count;
    sbm_mapping partial[SBM_MAX_ENTRIES];
} sbm_view;

// Owner side
void sbm_table_init(sbm_table* t, uint32_t generation);
int sbm_table_add(sbm_table* t, const sbm_mapping* m);  // returns the new id, 0 if full
const sbm_mapping* sbm_table_find(const sbm_table* t, uint32_t id);
int sbm_pages(const sbm_table* t, size_t payload_max);  // pages the table takes; 0 entries is 1 page
// Encodes one page; returns the payload length, 0 if no such page, -1 if cap is too small.
int sbm_encode_page(const sbm_table* t, int page, size_t payload_max, uint8_t* out, size_t cap);
// Applies a decoded MAP_SET and returns the ACK status; on success the generation is bumped
// and *id_out is the mapping's id. Entries are hidden or removed by state, never deleted,
// so viewers can show "removed" until the next generation; sbm_table_compact drops them.
int sbm_apply_set(sbm_table* t, const sbm_set* s, uint32_t* id_out);
int sbm_valid_mapping(const sbm_mapping* m);  // 1 if the identities are UTF-8, numbers finite, a matrix row well formed
void sbm_table_compact(sbm_table* t);

// MAP_SET codec; decode returns 0, or -1 when malformed.
int sbm_encode_set(const sbm_set* s, uint8_t* out, size_t cap);
int sbm_decode_set(const uint8_t* payload, size_t len, sbm_set* s);

// Viewer side. sbm_view_page returns 1 when a generation became complete, 0 when more pages
// are needed or the page was old, -1 when malformed.
void sbm_view_init(sbm_view* v);
int sbm_view_page(sbm_view* v, const uint8_t* payload, size_t len);
void sbm_view_owner_away(sbm_view* v, int away);  // marks every entry SBM_AWAY (or back to live)

#endif
