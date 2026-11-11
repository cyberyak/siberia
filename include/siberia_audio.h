/* Siberia Audio: live audio blocks between apps on one Mac. Design: docs/audio.md.
 *
 * A publisher writes fixed-size blocks of float32 interleaved samples into a ring in shared
 * memory. A reader keeps its own cursor and sees every block in order, unless it falls a whole
 * ring behind, in which case it is moved to the newest block and told how many it missed.
 * Connecting uses Mach messages, as for video streams and CV banks.
 *
 * siberia_audio_write never blocks, makes no system call and is safe from an audio thread, as
 * long as one thread writes. A reader's calls must come from one thread at a time.
 */
#pragma once
#include "siberia.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SIBERIA_AUDIO_VERSION 1
#define SIBERIA_AUDIO_RATE_DEFAULT 48000
#define SIBERIA_AUDIO_CHANNELS_MAX 8
#define SIBERIA_AUDIO_FRAMES_MIN 32
#define SIBERIA_AUDIO_FRAMES_MAX 1024
#define SIBERIA_AUDIO_FRAMES_DEFAULT 128
#define SIBERIA_AUDIO_BLOCKS_MIN 16
#define SIBERIA_AUDIO_BLOCKS_MAX 1024
#define SIBERIA_AUDIO_BLOCKS_DEFAULT 64
#define SIBERIA_AUDIO_LABEL_MAX 47  /* project and tag text */
#define SIBERIA_AUDIO_LAYOUT_MAX 95 /* layout text */
#define SIBERIA_AUDIO_READERS_MAX SIBERIA_MAX_SUBSCRIBERS /* readers per stream; the next gets SIBERIA_ERR_FULL */

/* Fixed when the stream is created. A zero field takes its default. */
typedef struct {
  uint32_t sample_rate;       /* Hz */
  uint32_t channels;          /* 1 to 8; 0 means 2 */
  uint32_t frames_per_block;  /* 32 to 1024 */
  uint32_t blocks;            /* blocks the ring holds, 16 to 1024 */
} siberia_audio_format;

/* What a read tells about the block it returned. */
typedef struct {
  uint64_t sequence;  /* 1 for the first block ever written, then +1 per block */
  uint64_t time_ns;   /* of the block's first frame, on siberia_now_ns's clock */
  uint32_t frames;    /* frames in this block: frames_per_block */
  uint64_t skipped;   /* blocks missed since the previous read; 0 unless the reader fell behind */
} siberia_audio_block;

/* What one reader has seen. A block the publisher wrote late is one whose time_ns is more than
 * one and a half block durations after the block before it. */
typedef struct {
  uint64_t read;            /* blocks returned */
  uint64_t skipped;         /* blocks missed because the reader was a ring behind */
  uint64_t late;            /* blocks read that the publisher wrote late */
  uint64_t first_sequence;  /* the first block this reader was due, where its first read began; 0 before any read */
  uint64_t last_sequence;   /* the newest block returned */
  uint64_t published;       /* blocks written from first_sequence up to now: read + skipped + still unread */
} siberia_audio_counts;

/* One reader as the publisher sees it. */
typedef struct {
  uint32_t pid;
  uint64_t cursor;        /* the sequence it wants next */
  uint64_t last_read_ns;  /* siberia_now_ns of its last successful read; 0 if none */
  uint64_t read, skipped, late;
} siberia_audio_reader_counts;

typedef struct {
  uint64_t blocks_written;
  uint64_t late_blocks;  /* blocks written with a time_ns gap over one and a half blocks */
  int readers;           /* how many entries of reader[] are filled */
  uint64_t read, skipped; /* summed over the connected readers */
  siberia_audio_reader_counts reader[SIBERIA_AUDIO_READERS_MAX];
} siberia_audio_publisher_counts;

/* Who a stream belongs to and what it carries, the same fields as a CV bank plus the format.
 * siberia_audio_list fills everything except blocks_written and late_blocks (0 there). */
typedef struct {
  char name[SIBERIA_NAME_MAX + 1];
  char project[SIBERIA_AUDIO_LABEL_MAX + 1];  /* such as "Night set"; the stream's own name until set */
  char tag[SIBERIA_AUDIO_LABEL_MAX + 1];      /* empty unless the project is open in several streams */
  char layout[SIBERIA_AUDIO_LAYOUT_MAX + 1];  /* "mono", "stereo", "quad", "7.1", or comma-separated channel names such as "Kick,Snare" */
  int pid;                                    /* the publisher's */
  int ready;                                  /* the publisher has said the stream is set up; 0 until then */
  uint32_t sample_rate, channels, frames_per_block, blocks;
  int readers;                                /* connected now; a lister sees it change within a few milliseconds */
  uint64_t blocks_written, late_blocks;       /* from siberia_audio_reader_stream only */
} siberia_audio_stream_info;

typedef struct siberia_audio_publisher siberia_audio_publisher;
typedef struct siberia_audio_reader siberia_audio_reader;

/* ---- Publishing ---- */

/* Audio streams have their own namespace, apart from video streams and CV banks. Returns
 * SIBERIA_ERR_NAME_TAKEN if a live process has the name. format may be NULL for the defaults. */
int siberia_audio_create(const char *name, const siberia_audio_format *format, siberia_audio_publisher **out);
void siberia_audio_destroy(siberia_audio_publisher *p);
/* Writes one block of exactly frames_per_block frames (count * channels floats). Never waits,
 * allocates or makes a system call. Returns SIBERIA_ERR_ARGUMENT for the wrong count. */
int siberia_audio_write(siberia_audio_publisher *p, const float *frames, uint32_t count, uint64_t time_ns);
/* How many readers are connected. */
int siberia_audio_readers(const siberia_audio_publisher *p);
/* Counts for the whole stream and for each connected reader. Reads shared memory only. */
void siberia_audio_publisher_stats(const siberia_audio_publisher *p, siberia_audio_publisher_counts *out);

/* The stream's project, as for siberia_cv_bank_project: clears ready. An empty or NULL tag asks for
 * one only if another stream already has this project open: "2", "3" and so on. The tag used is
 * copied to tag_out when it isn't NULL, which must hold SIBERIA_AUDIO_LABEL_MAX + 1 bytes. A new
 * stream's project is its own name. Not for an audio thread. */
int siberia_audio_project(siberia_audio_publisher *p, const char *project, const char *tag, char *tag_out);
/* The publisher has finished setting up (a stream starts not ready). Not for an audio thread. */
void siberia_audio_ready(siberia_audio_publisher *p);
/* Names the channels: "mono", "stereo", "quad", "7.1" or custom names separated by commas. NULL or
 * empty restores the default for the channel count. Not for an audio thread. */
int siberia_audio_layout(siberia_audio_publisher *p, const char *layout);

/* ---- Reading ---- */

int siberia_audio_connect(const char *name, siberia_audio_reader **out);
void siberia_audio_close(siberia_audio_reader *r);
void siberia_audio_format_of(const siberia_audio_reader *r, siberia_audio_format *out);
/* Copies the next block into out, which holds capacity_frames frames (at least frames_per_block).
 * SIBERIA_OK with *info filled in; SIBERIA_NO_NEW_FRAME when caught up; SIBERIA_CLOSED if the
 * publisher has gone. The first read starts at the oldest block still in the ring. */
int siberia_audio_read(siberia_audio_reader *r, float *out, uint32_t capacity_frames, siberia_audio_block *info);

/* This reader's counts since it connected. */
int siberia_audio_stats(const siberia_audio_reader *r, siberia_audio_counts *out);

/* The stream's identity, format, reader count and block counts as they are now. */
int siberia_audio_reader_stream(siberia_audio_reader *r, siberia_audio_stream_info *out);

/* Streams on this Mac, for this user, without connecting. Returns how many were written. */
int siberia_audio_list(siberia_audio_stream_info *out, int max);

#ifdef __cplusplus
}
#endif
