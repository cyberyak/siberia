// Siberia Audio from the command line, for making, watching and hearing a stream.
//   audio list                                   every audio stream, with project, tag, ready, pid, format and readers
//   audio pub <name> [options]                   a test stream: a sine or noise generator on a timer
//        --tone <Hz>       sine frequency, default 440 (0 for silence)
//        --noise           white noise instead of a tone
//        --channels <n>    1 to 8, default 2
//        --block <frames>  frames per block, 32 to 1024, default 128
//        --rate <Hz>       sample rate, default 48000
//        --project <name> [--tag <tag>]   identity, as for CV banks
//        --layout <label>  mono, stereo, quad, 7.1 or comma-separated channel names
//        --secs <n>        stop after n seconds (default: until interrupted)
//   audio watch <name> [--secs n]                once a second: level per channel, measured block rate, readers, skips, late
//   audio play <name> [--secs n]                 plays the stream on the default output through an AudioUnit
#include "siberia_audio.h"
#include <AudioToolbox/AudioToolbox.h>
#include <math.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static volatile sig_atomic_t stop;
static void on_signal(int s) { (void)s; stop = 1; }

static void sleep_until(uint64_t ns) {
  uint64_t now = siberia_now_ns();
  if (ns > now) { struct timespec t = { (time_t)((ns - now) / 1000000000ull), (long)((ns - now) % 1000000000ull) }; nanosleep(&t, NULL); }
}

static int connect_wait(const char *name, siberia_audio_reader **r) {
  int s = SIBERIA_ERR_NOT_FOUND;
  for (int i = 0; i < 100 && !stop && (s = siberia_audio_connect(name, r)); i++) usleep(20000);
  if (s) fprintf(stderr, "%s: %s\n", name, siberia_status_text(s));
  return s;
}

// ---- list ----

static int list(void) {
  siberia_audio_stream_info s[64];
  int n = siberia_audio_list(s, 64);
  if (!n) { puts("no audio streams"); return 0; }
  for (int i = 0; i < n; i++)
    printf("%-24s project \"%s\" tag \"%s\"  %s  pid %d  %u ch (%s) %u Hz  block %u  readers %d\n", s[i].name, s[i].project, s[i].tag, s[i].ready ? "ready" : "loading",
           s[i].pid, s[i].channels, s[i].layout, s[i].sample_rate, s[i].frames_per_block, s[i].readers);
  return 0;
}

// ---- pub ----

static int pub(const char *name, int argc, char **argv) {
  siberia_audio_format f = { 48000, 2, 128, 0 };
  double tone = 440, secs = 0;
  int noise = 0;
  const char *project = NULL, *tag = NULL, *layout = NULL;
  for (int i = 0; i < argc; i++) {
    if (!strcmp(argv[i], "--noise")) noise = 1;
    else if (i + 1 >= argc) { fprintf(stderr, "%s needs a value\n", argv[i]); return 1; }
    else if (!strcmp(argv[i], "--tone")) tone = atof(argv[++i]);
    else if (!strcmp(argv[i], "--channels")) f.channels = (uint32_t)atoi(argv[++i]);
    else if (!strcmp(argv[i], "--block")) f.frames_per_block = (uint32_t)atoi(argv[++i]);
    else if (!strcmp(argv[i], "--rate")) f.sample_rate = (uint32_t)atoi(argv[++i]);
    else if (!strcmp(argv[i], "--project")) project = argv[++i];
    else if (!strcmp(argv[i], "--tag")) tag = argv[++i];
    else if (!strcmp(argv[i], "--layout")) layout = argv[++i];
    else if (!strcmp(argv[i], "--secs")) secs = atof(argv[++i]);
    else { fprintf(stderr, "unknown option %s\n", argv[i]); return 1; }
  }
  siberia_audio_publisher *p;
  int s = siberia_audio_create(name, &f, &p);
  if (s) { fprintf(stderr, "%s\n", siberia_status_text(s)); return 2; }
  if (project) {
    char chosen[SIBERIA_AUDIO_LABEL_MAX + 1];
    if ((s = siberia_audio_project(p, project, tag, chosen))) { fprintf(stderr, "project: %s\n", siberia_status_text(s)); siberia_audio_destroy(p); return 2; }
    if (chosen[0]) printf("tagged \"%s\"\n", chosen);
  }
  if (layout && (s = siberia_audio_layout(p, layout))) { fprintf(stderr, "layout: %s\n", siberia_status_text(s)); siberia_audio_destroy(p); return 2; }
  siberia_audio_ready(p);
  uint32_t rate = f.sample_rate, frames = f.frames_per_block, channels = f.channels;
  float *block = malloc((size_t)frames * channels * sizeof(float));
  signal(SIGINT, on_signal);
  signal(SIGTERM, on_signal);
  printf("publishing %s: %u ch, %u Hz, block %u, %s\n", name, channels, rate, frames, noise ? "noise" : "tone");
  fflush(stdout);
  uint64_t start = siberia_now_ns(), end = start + (uint64_t)(secs * 1e9), n = 0, rng = 88172645463325252ull;
  double step = 2 * M_PI * tone / rate, phase = 0;
  // Blocks are written on their own schedule: block n is due at start + n * duration, and any
  // that are overdue after a sleep are written at once, so the average rate is exact.
  while (!stop && (secs <= 0 || siberia_now_ns() < end)) {
    uint64_t due = start + n * frames * 1000000000ull / rate;
    if (siberia_now_ns() < due) { sleep_until(due); continue; }
    for (uint32_t i = 0; i < frames; i++) {
      float v;
      if (noise) { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; v = 0.2f * ((float)(rng >> 40) / 8388608.0f - 1.0f); }
      else { v = 0.2f * (float)sin(phase); phase += step; if (phase > 2 * M_PI) phase -= 2 * M_PI; }
      for (uint32_t c = 0; c < channels; c++) block[i * channels + c] = v;
    }
    siberia_audio_write(p, block, frames, due);
    n++;
  }
  siberia_audio_publisher_counts pc;
  siberia_audio_publisher_stats(p, &pc);
  printf("wrote %llu blocks, %d reader%s at the end\n", (unsigned long long)pc.blocks_written, pc.readers, pc.readers == 1 ? "" : "s");
  free(block);
  siberia_audio_destroy(p);
  return 0;
}

// ---- watch ----

// Channel names for display: the layout's own when it lists one per channel, else L R or "ch n".
static void channel_label(const char *layout, uint32_t channels, uint32_t c, char *out, size_t size) {
  char copy[SIBERIA_AUDIO_LAYOUT_MAX + 1];
  snprintf(copy, sizeof copy, "%s", layout);
  uint32_t parts = 1;
  for (char *q = copy; *q; q++) parts += *q == ',';
  if (parts == channels && channels > 1) {
    char *save = NULL, *tok = strtok_r(copy, ",", &save);
    for (uint32_t i = 0; tok && i < c; i++) tok = strtok_r(NULL, ",", &save);
    if (tok) { snprintf(out, size, "%s", tok); return; }
  }
  if (channels == 2) snprintf(out, size, "%s", c ? "R" : "L");
  else snprintf(out, size, "ch%u", c + 1);
}

static double db(double x) { return x <= 1e-9 ? -99.9 : 20 * log10(x); }

static int watch(const char *name, double secs) {
  siberia_audio_reader *r;
  signal(SIGINT, on_signal);
  signal(SIGTERM, on_signal);
  if (connect_wait(name, &r)) return 2;
  siberia_audio_stream_info info;
  siberia_audio_reader_stream(r, &info);
  uint32_t channels = info.channels, frames = info.frames_per_block;
  printf("%s: project \"%s\"%s%s%s%s, %u ch (%s), %u Hz, block %u\n", name, info.project, info.tag[0] ? " tag \"" : "", info.tag, info.tag[0] ? "\"" : "",
         info.ready ? "" : " (loading)", channels, info.layout, info.sample_rate, frames);
  float *buf = malloc((size_t)frames * channels * sizeof(float));
  double peak[SIBERIA_AUDIO_CHANNELS_MAX] = { 0 }, sum[SIBERIA_AUDIO_CHANNELS_MAX] = { 0 };
  siberia_audio_block b;
  // Skip what was in the ring when we connected: the rate is measured from here on.
  while (siberia_audio_read(r, buf, frames, &b) == SIBERIA_OK) {}
  siberia_audio_counts c0;
  siberia_audio_stats(r, &c0);
  uint64_t t0 = siberia_now_ns(), first = c0.last_sequence, report = t0 + 1000000000ull, end = t0 + (uint64_t)(secs * 1e9);
  uint64_t last_report_seq = first, last_report_ns = t0, frames_in_second = 0;
  int status = 0;
  while (!stop && (secs <= 0 || siberia_now_ns() < end)) {
    int got = siberia_audio_read(r, buf, frames, &b);
    if (got == SIBERIA_CLOSED) { puts("closed"); status = 0; break; }
    if (got == SIBERIA_OK) {
      for (uint32_t i = 0; i < frames; i++) for (uint32_t c = 0; c < channels; c++) {
        double v = fabs(buf[i * channels + c]);
        if (v > peak[c]) peak[c] = v;
        sum[c] += v * v;
      }
      frames_in_second += frames;
      continue; // catch up before looking at the clock
    }
    uint64_t now = siberia_now_ns();
    if (now >= report) {
      siberia_audio_counts c;
      siberia_audio_stats(r, &c);
      siberia_audio_reader_stream(r, &info);
      double dt = (double)(now - last_report_ns) / 1e9;
      double blocks = (double)(c.last_sequence - last_report_seq) / dt;
      printf("%s:", name);
      for (uint32_t k = 0; k < channels; k++) {
        char label[32];
        channel_label(info.layout, channels, k, label, sizeof label);
        printf(" %s %.1f/%.1f dB", label, db(peak[k]), db(sqrt(sum[k] / (frames_in_second ? (double)frames_in_second : 1))));
      }
      printf("  | %.1f blocks/s (%.0f frames/s)  readers %d  skipped %llu  late %llu (stream late %llu)\n", blocks, blocks * frames, info.readers, (unsigned long long)c.skipped,
             (unsigned long long)c.late, (unsigned long long)info.late_blocks);
      fflush(stdout);
      memset(peak, 0, sizeof peak); memset(sum, 0, sizeof sum);
      frames_in_second = 0;
      last_report_seq = c.last_sequence; last_report_ns = now;
      report += 1000000000ull;
      if (report < now) report = now + 1000000000ull;
    }
    usleep(500);
  }
  siberia_audio_counts c;
  siberia_audio_stats(r, &c);
  double dt = (double)(siberia_now_ns() - t0) / 1e9;
  double fps = dt > 0 ? (double)(c.last_sequence - first) * frames / dt : 0;
  printf("summary: %.1f s, %.1f frames/s (%+.3f%% of %u), read %llu, skipped %llu, late %llu\n", dt, fps, (fps / info.sample_rate - 1) * 100, info.sample_rate,
         (unsigned long long)c.read, (unsigned long long)c.skipped, (unsigned long long)c.late);
  free(buf);
  siberia_audio_close(r);
  return status;
}

// ---- play ----

typedef struct {
  siberia_audio_reader *reader;
  uint32_t channels, frames;
  float *block;          // the block being played
  uint32_t used;         // frames of it already played
  int have;              // block holds unplayed frames
  _Atomic uint64_t callbacks, underruns, resyncs;
  _Atomic uint32_t peak_milli;
  _Atomic int closed;
} player;

#define MAX_BACKLOG 6 // blocks; more than this and the oldest are dropped to keep the delay short

// Mixes a block of the stream's channels down to the stereo the output is given.
static void to_stereo(const float *in, uint32_t channels, float *out, uint32_t frames, uint32_t out_at) {
  for (uint32_t i = 0; i < frames; i++) {
    const float *s = in + i * channels;
    float l = 0, r = 0;
    uint32_t nl = 0, nr = 0;
    for (uint32_t c = 0; c < channels; c++) { if (c & 1) { r += s[c]; nr++; } else { l += s[c]; nl++; } }
    if (channels == 1) r = l;
    else { l /= nl ? nl : 1; r /= nr ? nr : 1; }
    out[(out_at + i) * 2] = l; out[(out_at + i) * 2 + 1] = r;
  }
}

static OSStatus render(void *ref, AudioUnitRenderActionFlags *flags, const AudioTimeStamp *ts, UInt32 bus, UInt32 count, AudioBufferList *io) {
  (void)flags; (void)ts; (void)bus;
  player *p = ref;
  float *out = io->mBuffers[0].mData;
  uint32_t done = 0;
  atomic_fetch_add_explicit(&p->callbacks, 1, memory_order_relaxed);
  // Too far behind (the output clock is slower than the publisher's): drop the oldest blocks.
  siberia_audio_counts c;
  if (siberia_audio_stats(p->reader, &c) == SIBERIA_OK && c.published > c.read + c.skipped + MAX_BACKLOG) {
    siberia_audio_block b;
    uint64_t excess = c.published - c.read - c.skipped - MAX_BACKLOG;
    for (uint64_t i = 0; i < excess && siberia_audio_read(p->reader, p->block, p->frames, &b) == SIBERIA_OK; i++) {}
    p->have = 0;
    atomic_fetch_add_explicit(&p->resyncs, 1, memory_order_relaxed);
  }
  while (done < count) {
    if (!p->have) {
      siberia_audio_block b;
      int got = siberia_audio_read(p->reader, p->block, p->frames, &b);
      if (got == SIBERIA_CLOSED) atomic_store(&p->closed, 1);
      if (got != SIBERIA_OK) break;
      p->have = 1; p->used = 0;
    }
    uint32_t n = p->frames - p->used;
    if (n > count - done) n = count - done;
    to_stereo(p->block + (size_t)p->used * p->channels, p->channels, out, n, done);
    p->used += n; done += n;
    if (p->used == p->frames) p->have = 0;
  }
  if (done < count) {
    memset(out + (size_t)done * 2, 0, (size_t)(count - done) * 2 * sizeof(float));
    atomic_fetch_add_explicit(&p->underruns, 1, memory_order_relaxed);
  }
  float pk = 0;
  for (uint32_t i = 0; i < count * 2; i++) { float v = fabsf(out[i]); if (v > pk) pk = v; }
  atomic_store_explicit(&p->peak_milli, (uint32_t)(pk * 1000), memory_order_relaxed);
  return noErr;
}

static int play(const char *name, double secs) {
  signal(SIGINT, on_signal);
  signal(SIGTERM, on_signal);
  player p;
  memset(&p, 0, sizeof p);
  if (connect_wait(name, &p.reader)) return 2;
  siberia_audio_stream_info info;
  siberia_audio_reader_stream(p.reader, &info);
  p.channels = info.channels; p.frames = info.frames_per_block;
  p.block = malloc((size_t)p.frames * p.channels * sizeof(float));
  siberia_audio_block b;
  while (siberia_audio_read(p.reader, p.block, p.frames, &b) == SIBERIA_OK) {} // start at the newest block, not the oldest in the ring

  AudioComponentDescription desc = { kAudioUnitType_Output, kAudioUnitSubType_DefaultOutput, kAudioUnitManufacturer_Apple, 0, 0 };
  AudioComponent comp = AudioComponentFindNext(NULL, &desc);
  AudioUnit unit = NULL;
  if (!comp || AudioComponentInstanceNew(comp, &unit)) { fprintf(stderr, "no default output\n"); return 2; }
  AudioStreamBasicDescription fmt = { 0 };
  fmt.mSampleRate = info.sample_rate;
  fmt.mFormatID = kAudioFormatLinearPCM;
  fmt.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked;
  fmt.mChannelsPerFrame = 2;
  fmt.mBitsPerChannel = 32;
  fmt.mBytesPerFrame = 8;
  fmt.mFramesPerPacket = 1;
  fmt.mBytesPerPacket = 8;
  AURenderCallbackStruct cb = { render, &p };
  OSStatus e;
  if ((e = AudioUnitSetProperty(unit, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Input, 0, &fmt, sizeof fmt)) ||
      (e = AudioUnitSetProperty(unit, kAudioUnitProperty_SetRenderCallback, kAudioUnitScope_Input, 0, &cb, sizeof cb)) || (e = AudioUnitInitialize(unit)) ||
      (e = AudioOutputUnitStart(unit))) {
    fprintf(stderr, "AudioUnit error %d\n", (int)e);
    return 2;
  }
  printf("playing %s on the default output (%u ch mixed to stereo, %u Hz)\n", name, p.channels, info.sample_rate);
  fflush(stdout);
  uint64_t start = siberia_now_ns();
  while (!stop && (secs <= 0 || (double)(siberia_now_ns() - start) / 1e9 < secs)) {
    sleep(1);
    siberia_audio_counts c;
    siberia_audio_stats(p.reader, &c);
    printf("level %.2f  callbacks %llu  underruns %llu  resyncs %llu  skipped %llu\n", atomic_load(&p.peak_milli) / 1000.0, (unsigned long long)atomic_load(&p.callbacks),
           (unsigned long long)atomic_load(&p.underruns), (unsigned long long)atomic_load(&p.resyncs), (unsigned long long)c.skipped);
    fflush(stdout);
    if (atomic_load(&p.closed)) { puts("closed"); break; }
  }
  AudioOutputUnitStop(unit);
  AudioUnitUninitialize(unit);
  AudioComponentInstanceDispose(unit);
  siberia_audio_close(p.reader);
  free(p.block);
  return 0;
}

static double secs_option(int argc, char **argv) { return argc >= 2 && !strcmp(argv[0], "--secs") ? atof(argv[1]) : (argc == 1 ? atof(argv[0]) : 0); }

int main(int argc, char **argv) {
  setvbuf(stdout, NULL, _IOLBF, 0);
  if (argc >= 2 && !strcmp(argv[1], "list")) return list();
  if (argc >= 3 && !strcmp(argv[1], "pub")) return pub(argv[2], argc - 3, argv + 3);
  if (argc >= 3 && !strcmp(argv[1], "watch")) return watch(argv[2], secs_option(argc - 3, argv + 3));
  if (argc >= 3 && !strcmp(argv[1], "play")) return play(argv[2], secs_option(argc - 3, argv + 3));
  fprintf(stderr, "usage: audio list | audio pub <name> [--tone Hz] [--noise] [--channels n] [--block frames] [--project p [--tag t]] [--layout l] [--secs n]\n"
                  "       audio watch <name> [--secs n] | audio play <name> [--secs n]\n");
  return 1;
}
