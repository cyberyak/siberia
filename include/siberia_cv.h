/* Siberia CV: live control voltages shared between apps on one Mac. Design: docs/cv.md.
 *
 * A publisher owns a bank of named values. Readers connect to it and read any value at any rate,
 * with no messages: a value is one atomic word in shared memory. Connecting uses Mach messages,
 * as for video streams.
 *
 * A bank's catalogue calls (add, remove, set_shared, project, ready) must come from one thread at
 * a time. siberia_cv_write, siberia_cv_write_many and siberia_cv_edge never block and are safe
 * from an audio thread, as long as only one thread writes each CV and nothing writes a CV after
 * removing it. A reader's calls must come from one thread at a time.
 */
#pragma once
#include "siberia.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SIBERIA_CV_VERSION 1
#define SIBERIA_CV_KEY_MAX 47
#define SIBERIA_CV_LABEL_MAX 47
#define SIBERIA_CV_MAX 256
#define SIBERIA_CV_GROUPS_MAX 64
#define SIBERIA_CV_READERS_MAX 8

typedef enum { SIBERIA_CV_UNIPOLAR = 0, SIBERIA_CV_BIPOLAR = 1 } siberia_cv_range;
/* Gates and triggers count rising edges past 0.5, so a reader never misses a short pulse. */
typedef enum { SIBERIA_CV_CONTINUOUS = 0, SIBERIA_CV_GATE = 1, SIBERIA_CV_TRIGGER = 2 } siberia_cv_kind;

typedef struct {
  char key[SIBERIA_CV_KEY_MAX + 1];          /* stable within its project; saved mappings use it */
  char label[SIBERIA_CV_LABEL_MAX + 1];      /* shown to people; may change */
  char group[SIBERIA_CV_LABEL_MAX + 1];      /* such as one VRS module; empty for none */
  char group_type[SIBERIA_CV_LABEL_MAX + 1]; /* such as "audioin", for Relink suggestions */
  uint8_t range, kind;
  uint8_t shared;                            /* the sender's checkbox */
  uint8_t relayed;                           /* the value came from another bank */
  uint32_t rate_milli;                       /* typical updates per 1000 s, 60000 being 60 Hz; 0 if unknown */
  int32_t index;                             /* filled in by siberia_cv_catalogue; ignored by siberia_cv_add */
} siberia_cv_info;

typedef struct {
  float value;       /* in its range: 0 to 1 or -1 to 1 */
  uint32_t sequence; /* increases by one per write; 0 if never written */
  uint32_t edges;    /* rising edges so far; gates and triggers only */
  uint64_t time_ns;  /* of the last write, on siberia_now_ns's clock */
} siberia_cv_sample;

typedef struct {
  char name[SIBERIA_NAME_MAX + 1];           /* the bank, such as "VRS 2"; can change between runs */
  char project[SIBERIA_CV_LABEL_MAX + 1];    /* such as "Night set"; saved mappings use it */
  char tag[SIBERIA_CV_LABEL_MAX + 1];        /* empty unless the project is open in several banks */
  int pid;
  int ready;                                 /* the project has fully loaded */
} siberia_cv_bank_info;

typedef struct siberia_cv_bank siberia_cv_bank;
typedef struct siberia_cv_reader siberia_cv_reader;

/* Banks on this Mac, for this user, without connecting. Returns how many were written. */
int siberia_cv_list(siberia_cv_bank_info *out, int max);

/* ---- Publishing ---- */

/* The bank starts with the project set to its own name and ready, which suits an app with no
 * projects. An app with projects calls siberia_cv_bank_project before adding its CVs. */
int siberia_cv_bank_create(const char *name, siberia_cv_bank **out);
void siberia_cv_bank_destroy(siberia_cv_bank *b);
/* Starts loading a project and clears ready. An empty or NULL tag asks for one only if another
 * bank already has this project open: "2", "3" and so on. The tag used is copied to tag_out when
 * it isn't NULL, which must hold SIBERIA_CV_LABEL_MAX + 1 bytes. */
int siberia_cv_bank_project(siberia_cv_bank *b, const char *project, const char *tag, char *tag_out);
/* The project has fully loaded: readers may now treat a missing CV as removed. */
void siberia_cv_bank_ready(siberia_cv_bank *b);
/* Adds a CV, or updates its details if the key exists. Returns its index, or an error. */
int siberia_cv_add(siberia_cv_bank *b, const siberia_cv_info *info);
int siberia_cv_remove(siberia_cv_bank *b, int index);
int siberia_cv_set_shared(siberia_cv_bank *b, int index, int shared);
/* Never blocks. The value is clamped to the CV's range. */
void siberia_cv_write(siberia_cv_bank *b, int index, float value, uint64_t time_ns);
void siberia_cv_write_many(siberia_cv_bank *b, int first, const float *values, int count, uint64_t time_ns);
/* Counts one rising edge on a gate or trigger, for a pulse too short to write as a value. */
void siberia_cv_edge(siberia_cv_bank *b, int index);
/* Whether any reader uses this CV, for skipping work nobody needs. */
int siberia_cv_wanted(const siberia_cv_bank *b, int index);
/* How many readers are connected. */
int siberia_cv_readers(const siberia_cv_bank *b);

/* ---- Reading ---- */

int siberia_cv_connect(const char *name, siberia_cv_reader **out);
void siberia_cv_close(siberia_cv_reader *r);
/* The bank's project, tag and readiness as they are now. */
void siberia_cv_reader_bank(siberia_cv_reader *r, siberia_cv_bank_info *out);
/* One atomic load. When it changes, call siberia_cv_catalogue and look keys up again. */
uint32_t siberia_cv_generation(const siberia_cv_reader *r);
/* Copies every CV's details, unticked ones included with shared = 0, and sets *generation to
 * match them when it isn't NULL. Returns how many, SIBERIA_CLOSED, or SIBERIA_BUSY if the catalogue
 * kept changing while it was copied. */
int siberia_cv_catalogue(siberia_cv_reader *r, siberia_cv_info *out, int max, uint32_t *generation);
/* The index of a key, or SIBERIA_ERR_NOT_FOUND. Unticked CVs are found too. */
int siberia_cv_find(siberia_cv_reader *r, const char *key);
/* SIBERIA_OK, SIBERIA_NO_NEW_FRAME if nothing was written since last_sequence (the sample is still
 * filled in), SIBERIA_ERR_NOT_FOUND if there's no such CV or it's unticked, or SIBERIA_CLOSED if
 * the publisher has gone. */
int siberia_cv_read(siberia_cv_reader *r, int index, uint32_t last_sequence, siberia_cv_sample *out);
/* Every value at once, for bindings. Returns how many entries were filled, counting from index 0;
 * unused and unticked entries read as zero with sequence 0. Or SIBERIA_CLOSED. */
int siberia_cv_read_all(siberia_cv_reader *r, siberia_cv_sample *out, int max);
/* Tells the publisher which CVs this reader uses. */
void siberia_cv_want(siberia_cv_reader *r, int index, int wanted);

#ifdef __cplusplus
}
#endif
