/* Siberia Bus reference library (docs/bus-spec.md, draft 1).
 *
 * One bus handle per app. It runs its own thread: discovery, clock election and
 * following, parameters, cues and feeds. Everything an app has to react to
 * (cues, parameter sets, onsets, feeds, acks, peers coming and going) comes out
 * of sbus_poll() as an event; sbus_event_json() prints it in the spec's JSON
 * debug form so bindings stay thin.
 *
 * Transports: UDP multicast (spec "UDP multicast, on the LAN") and, between peers on
 * the same Mac, shared memory (src/siberia_bus_shm.h). Both are used at once: a peer
 * on this Mac is reached through its shared-memory ring, anything else through UDP,
 * and UDP stays the fallback when shared memory is off or fails. */
#pragma once
#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SBUS_MAX_MSG 1200
#define SBUS_HEADER 32
#define SBUS_MAX_PAYLOAD (SBUS_MAX_MSG - SBUS_HEADER)
#define SBUS_MAX_PORTS 64
#define SBUS_PORT 47800
#define SBUS_GROUP "239.255.83.66"
#define SBUS_NAME_MAX 63
#define SBUS_KEY_MAX 47

enum {
  SBUS_HELLO = 0x0101, SBUS_BYE = 0x0102, SBUS_PRESENCE = 0x0103, SBUS_CAPABILITIES = 0x0104,
  SBUS_TIME_PING = 0x0105, SBUS_TIME_PONG = 0x0106, SBUS_ACK = 0x0107, SBUS_QUERY = 0x0108, SBUS_PORTS = 0x0109,
  SBUS_CLOCK = 0x0201,
  SBUS_PARAM_DESCRIBE = 0x0301, SBUS_PARAM_VALUES = 0x0302, SBUS_PARAM_SET = 0x0303, SBUS_PARAM_SUBSCRIBE = 0x0304,
  SBUS_CUE_GO = 0x0401, SBUS_SCENE_GO = 0x0402,
  SBUS_COLOURS = 0x0501, SBUS_LEVELS = 0x0502, SBUS_ONSET = 0x0503, SBUS_DECK = 0x0504,
  /* Pseudo types delivered only as events, never on the wire. */
  SBUS_EV_PEER_UP = 0x7001, SBUS_EV_PEER_DOWN = 0x7002, SBUS_EV_MASTER = 0x7003
};
enum { SBUS_FLAG_ACK_REQ = 1, SBUS_FLAG_AUTH = 2, SBUS_FLAG_RESEND = 4, SBUS_FLAG_UNICAST = 8 };
enum { SBUS_ROLE_CLOCK_SOURCE = 1, SBUS_ROLE_CLOCK_FOLLOWER = 2, SBUS_ROLE_CUE_SENDER = 4, SBUS_ROLE_CUE_RECEIVER = 8,
       SBUS_ROLE_PARAM_PUBLISHER = 16, SBUS_ROLE_PARAM_CONTROLLER = 32, SBUS_ROLE_FEED_PUBLISHER = 64, SBUS_ROLE_FEED_SUBSCRIBER = 128 };
enum { SBUS_ACK_ACCEPTED = 0, SBUS_ACK_DONE = 1, SBUS_ACK_UNKNOWN_KEY = 2, SBUS_ACK_REFUSED = 3, SBUS_ACK_STALE = 4, SBUS_ACK_MALFORMED = 5 };
enum { SBUS_PARAM_FLOAT = 0, SBUS_PARAM_INT = 1, SBUS_PARAM_BOOL = 2, SBUS_PARAM_ENUM = 3, SBUS_PARAM_TRIGGER = 4, SBUS_PARAM_COLOUR = 5 };
enum { SBUS_PF_WRITABLE = 1, SBUS_PF_BIPOLAR = 2 };

typedef struct sbus sbus;

typedef struct {
  const char *app, *name, *project, *tag; /* app id (`vrs`), instance name, project, tag */
  const char *iface;      /* IPv4 of the interface for multicast; NULL = system default */
  const char *group;      /* NULL = SBUS_GROUP */
  uint16_t port;          /* 0 = SBUS_PORT */
  uint8_t clock_rank;     /* 0 never master, 1 own clock, 2 transport/beat tracking, 3 bridge */
  uint32_t roles;         /* SBUS_ROLE_* */
  uint32_t output_latency_us;
  uint64_t host_id;       /* 0 = this Mac. Tests set it to pretend to be another Mac */
  int auto_ack;           /* 1 = answer cues with `accepted` by itself */
  int no_shm;             /* 1 = UDP only (also: environment SBUS_NO_SHM). Default: shared memory between peers on this Mac */
} sbus_config;

typedef struct {
  uint64_t sender, host_id;
  uint32_t pid;
  uint8_t state;
  char app[64], name[64], project[64], tag[64];
  uint32_t roles, output_latency_us;
  uint8_t clock_rank;
  int incompatible;       /* another major version: shown, not used */
  int offset_valid;       /* time offset to this peer known */
  int64_t offset_ns;      /* peer clock - local clock */
  uint64_t last_seen_ns;
  int param_count;        /* parameters described (complete generation only) */
  int ports_count;        /* ports listed (complete PORTS generation only) */
} sbus_peer_info;

typedef struct {
  double tempo, beat;
  uint64_t anchor_ns;
  uint32_t timeline;
  uint8_t beats_per_bar, flags, source, rank;
  uint32_t pin_seq;
  char source_name[64];
} sbus_clock_msg;
enum { SBUS_CLK_PLAYING = 1, SBUS_CLK_MASTER = 2, SBUS_CLK_CANDIDATE = 4, SBUS_CLK_PINNED = 8 };

typedef struct {
  int have;               /* a clock is known */
  int is_master;          /* this peer is the master */
  uint64_t master;        /* sender id of the master (own id if is_master) */
  int playing;
  double tempo, beat;     /* beat as shown (with slew applied) at the asked time */
  double phase;           /* 0..1 */
  uint32_t bar, beat_in_bar, timeline;
} sbus_beat;

typedef struct {
  uint16_t type; uint32_t seq; uint8_t flags;
  uint64_t from, time_ns /* sender clock */, rx_ns /* local clock */;
  union {
    struct { uint64_t target; double at_beat; uint64_t at_ns, at_local_ns; uint32_t timeline, fade_ms;
             uint8_t quantise, quantise_n, curve, action; char key[64], target_app[64]; } cue;
    struct { uint64_t target; uint32_t generation, ramp_ms; uint16_t index; float value; char key[64]; } pset;
    struct { uint32_t acked_seq; uint16_t acked_type; uint8_t status; char detail[64]; } ack;
    struct { uint64_t onset_ns, onset_local_ns; double beat; float strength; uint8_t kind; char feed[64]; } onset;
    struct { uint64_t frame_ns, frame_local_ns; uint8_t layout, w, h, format; char feed[64]; uint16_t nbytes; uint8_t data[1100]; } colours;
    struct { uint32_t generation; int count; } ports; /* a peer's complete PORTS list arrived: sbus_peer_ports() */
    struct { uint64_t block_ns; uint8_t count, flags; float rms, peak, bands[32]; char feed[64]; } levels;
  } u;
} sbus_event;

uint64_t sbus_now_ns(void);
int sbus_addr_is_lan(uint32_t addr_net_order); /* 1 for loopback, 10/8, 172.16/12, 192.168/16, 169.254/16 */
/* Bus key (HKDF/HMAC, AUTH flag): not in draft 1. Messages with AUTH are dropped. */
sbus *sbus_open(const sbus_config *cfg);   /* NULL on failure (socket errors) */
void sbus_close(sbus *b);                  /* sends BYE */
uint64_t sbus_sender_id(const sbus *b);
int sbus_shm_active(const sbus *b);                    /* 1 when the shared-memory transport is set up (else UDP only) */
int sbus_peer_transport(sbus *b, uint64_t sender);     /* 1 = shared memory, 0 = UDP, -1 unknown peer */
uint64_t sbus_host_id(const sbus *b);

/* Events. timeout_ms 0 = do not wait. Returns 1 when `ev` was filled. */
int sbus_poll(sbus *b, sbus_event *ev, int timeout_ms);
int sbus_event_json(const sbus_event *ev, char *out, size_t size);

/* Peers. */
int sbus_peers(sbus *b, sbus_peer_info *out, int max);
int sbus_peers_json(sbus *b, char *out, size_t size);
int64_t sbus_peer_offset(sbus *b, uint64_t sender, int *valid);
uint64_t sbus_peer_to_local(sbus *b, uint64_t sender, uint64_t t); /* 0 if unknown peer */

/* Ports (spec PORTS 0x0109): what this app reads and writes, and what other peers do. */
enum { SBUS_PORT_IN = 0, SBUS_PORT_OUT = 1 };
enum { SBUS_KIND_OTHER = 0, SBUS_KIND_STREAM, SBUS_KIND_BANK, SBUS_KIND_PARAM, SBUS_KIND_DISPLAY, SBUS_KIND_UNIVERSE,
       SBUS_KIND_AUDIO, SBUS_KIND_MIDI, SBUS_KIND_OSC, SBUS_KIND_CAMERA };
enum { SBUS_PORT_LIVE = 0, SBUS_PORT_STALE = 1, SBUS_PORT_MISSING = 2 };
typedef struct {
  uint8_t direction;      /* SBUS_PORT_IN / OUT */
  uint8_t kind;           /* SBUS_KIND_*; a kind this library does not know reads as SBUS_KIND_OTHER */
  uint8_t raw_kind;       /* the byte on the wire; when sending, 0 = use `kind` */
  uint8_t status;         /* SBUS_PORT_* */
  char name[64], project[64], tag[64];
} sbus_port;
/* Publish own ports and the one-line state ("Night set · cue 12"). Sent at once, merged to one message per 100 ms.
 * Returns 0, or -1 for more than SBUS_MAX_PORTS. An unchanged list is not sent again. */
int sbus_ports(sbus *b, const sbus_port *list, int n, const char *state);
/* A peer's last complete list (sender 0 or own id = own). Returns the count, -1 when none is known yet. */
int sbus_peer_ports(sbus *b, uint64_t sender, sbus_port *out, int max, char *state, size_t state_size);
int sbus_peer_ports_json(sbus *b, uint64_t sender, char *out, size_t size); /* spec JSON form, one page with all ports */
/* Codec, exposed for tests and bridges. encode fills pages (each up to SBUS_MAX_PAYLOAD bytes); returns the page count or -1. */
int sbus_ports_encode(uint32_t generation, const char *state, const sbus_port *ports, int n,
                      uint8_t pages[][SBUS_MAX_PAYLOAD], size_t *lens, int max_pages);
/* decode one page payload; returns the entry count or -1 */
int sbus_ports_decode(const uint8_t *payload, size_t len, uint32_t *generation, int *page, int *pages,
                      char state[64], sbus_port *out, int max);
int sbus_ports_to_json(uint32_t generation, int page, int pages, const char *state, const sbus_port *ports, int n, char *out, size_t size);
/* parse the JSON form back; returns the entry count or -1 */
int sbus_ports_from_json(const char *json, uint32_t *generation, int *page, int *pages, char state[64], sbus_port *out, int max);
const char *sbus_kind_name(int kind);

/* Clock. beat_at() answers for a local time (add the output latency yourself). */
int sbus_beat_at(sbus *b, uint64_t local_ns, sbus_beat *out);
/* Set own clock: beat is the beat right now. new_timeline raises `timeline` (a jump). */
void sbus_clock_set(sbus *b, double tempo, double beat, int playing, int new_timeline, int source, const char *source_name);
void sbus_clock_pin(sbus *b, int pinned);
int sbus_clock_msg_get(sbus *b, uint64_t sender, sbus_clock_msg *out); /* last CLOCK heard; sender 0 = master */

/* Parameters. */
int sbus_param_add(sbus *b, const char *key, const char *label, const char *group, const char *unit,
                   int kind, int flags, float min, float max, float def); /* returns index or -1 */
int sbus_param_publish(sbus *b, int index, float value);
int sbus_param_value(sbus *b, int index, float *value);
int sbus_param_subscribe(sbus *b, uint64_t target, int rate_hz); /* lease; renewed for you */
int sbus_param_unsubscribe(sbus *b, uint64_t target);
int sbus_peer_param(sbus *b, uint64_t sender, const char *key, float *value); /* 0 ok, -1 unknown */
int sbus_param_set(sbus *b, uint64_t target, const char *key, float value, uint32_t ramp_ms, int discrete); /* seq or -1 */

/* Cues. Return the seq. sbus_cue_state tells how many of the expected peers confirmed. */
int sbus_cue_send(sbus *b, int type, uint64_t target, const char *key, const char *target_app,
                  double at_beat, uint64_t at_ns, uint32_t timeline, uint32_t fade_ms,
                  int quantise, int quantise_n, int curve, int action);
/* *expected / *confirmed / *refused counts; returns 1 once finished (all acked or retries over), 0 running, -1 unknown. */
int sbus_cue_state(sbus *b, uint32_t seq, int *expected, int *confirmed, int *refused);
int sbus_ack(sbus *b, const sbus_event *ev, int status, const char *detail);

/* Feeds. */
int sbus_send_colours(sbus *b, const char *feed, int layout, int w, int h, int format, uint64_t frame_ns, const uint8_t *entries, size_t nbytes);
int sbus_send_levels(sbus *b, const char *feed, uint64_t block_ns, int count, const float *bands, float rms, float peak, int flags);
int sbus_send_onset(sbus *b, const char *feed, uint64_t onset_ns, float strength, int kind);

/* Test hook: drop the next n messages of this type on send (simulated loss). */
void sbus_test_drop(sbus *b, int type, int n);

#ifdef __cplusplus
}
#endif
