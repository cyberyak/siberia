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
#define SIBERIA_AUDIO_READERS_MAX 8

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

/* ---- Reading ---- */

int siberia_audio_connect(const char *name, siberia_audio_reader **out);
void siberia_audio_close(siberia_audio_reader *r);
void siberia_audio_format_of(const siberia_audio_reader *r, siberia_audio_format *out);
/* Copies the next block into out, which holds capacity_frames frames (at least frames_per_block).
 * SIBERIA_OK with *info filled in; SIBERIA_NO_NEW_FRAME when caught up; SIBERIA_CLOSED if the
 * publisher has gone. The first read starts at the oldest block still in the ring. */
int siberia_audio_read(siberia_audio_reader *r, float *out, uint32_t capacity_frames, siberia_audio_block *info);

/* Streams on this Mac, for this user. Returns how many names were written. */
int siberia_audio_list(siberia_stream_info *out, int max);

#ifdef __cplusplus
}
#endif
