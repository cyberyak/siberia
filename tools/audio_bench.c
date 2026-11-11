// Audio latency and dropout benchmark.
//   audio-bench run  [--block n] [--readers n] [--secs n] [--clock coreaudio|timer] [--load] [--no-rt]
//   audio-bench matrix [--secs n] [--clock ...]   blocks 32..1024 x readers 1, 4, 8, one table
//   audio-bench soak [--secs n]                   4 readers, block 128, CPU load alongside, default 600 s
//
// The publisher writes a block each time the output clock of the default output device asks for
// one (a CoreAudio render callback; --clock timer uses a nanosleep loop instead, for machines with
// no output). Every sample of block n holds n, so a reader checks each block it reads for tears.
// Readers are separate processes. Latency is the time from a block's time_ns (the moment the
// publisher wrote it) to the moment a reader had it, both on siberia_now_ns's clock.
#include "siberia_audio.h"
#include <AudioToolbox/AudioToolbox.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/thread_policy.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define RATE 48000
#define CHANNELS 2

typedef struct {
  uint64_t read, skipped, late, torn, median_ns, p99_ns, max_ns, max_at_ms;
} result;

static int cmp_u64(const void *a, const void *b) {
  uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
  return x < y ? -1 : x > y;
}

// ---- reader process ----

// A reader in a live set is an audio thread, so it asks for real-time scheduling, once per block.
static int g_rt = 1;
static void make_realtime(uint32_t frames) {
  if (!g_rt) return;
  mach_timebase_info_data_t tb;
  mach_timebase_info(&tb);
  double ns_to_abs = (double)tb.denom / tb.numer;
  uint32_t period = (uint32_t)(frames * 1e9 / RATE * ns_to_abs);
  thread_time_constraint_policy_data_t p = { period, period / 4, period / 2, 1 };
  thread_policy_set(mach_thread_self(), THREAD_TIME_CONSTRAINT_POLICY, (thread_policy_t)&p, THREAD_TIME_CONSTRAINT_POLICY_COUNT);
}

static void reader_main(const char *name, uint32_t frames, int fd) {
  make_realtime(frames);
  siberia_audio_reader *r = NULL;
  for (int i = 0; i < 500 && siberia_audio_connect(name, &r); i++) usleep(10000);
  result res;
  memset(&res, 0, sizeof res);
  if (!r) { write(fd, &res, sizeof res); _exit(2); }
  size_t cap = 1 << 16, n = 0;
  uint64_t *lat = malloc(cap * sizeof *lat);
  float *buf = malloc((size_t)frames * CHANNELS * sizeof(float));
  siberia_audio_block b;
  uint64_t t_first = 0, worst = 0;
  for (;;) {
    int got = siberia_audio_read(r, buf, frames, &b);
    if (got == SIBERIA_CLOSED) break;
    if (got != SIBERIA_OK) { usleep(20); continue; }
    uint64_t now = siberia_now_ns();
    for (uint32_t i = 0; i < frames * CHANNELS; i++)
      if (buf[i] != (float)b.sequence) { res.torn++; break; }
    if (n == cap) lat = realloc(lat, (cap *= 2) * sizeof *lat);
    if (!t_first) t_first = now;
    uint64_t l = now > b.time_ns ? now - b.time_ns : 0;
    if (l > worst) { worst = l; res.max_at_ms = (now - t_first) / 1000000; }
    lat[n++] = l;
  }
  siberia_audio_counts c;
  siberia_audio_stats(r, &c);
  res.read = c.read; res.skipped = c.skipped; res.late = c.late;
  if (n) {
    qsort(lat, n, sizeof *lat, cmp_u64);
    res.median_ns = lat[n / 2]; res.p99_ns = lat[n * 99 / 100]; res.max_ns = lat[n - 1];
  }
  write(fd, &res, sizeof res);
  siberia_audio_close(r);
  _exit(0);
}

// ---- publisher clock ----

typedef struct {
  siberia_audio_publisher *pub;
  uint32_t frames, pending;
  uint64_t n;
  float *block;
  _Atomic int run;
} source;

static void emit(source *s, uint64_t count) {
  s->pending += (uint32_t)count;
  while (s->pending >= s->frames) {
    s->pending -= s->frames;
    float v = (float)(s->n + 1);
    for (uint32_t i = 0; i < s->frames * CHANNELS; i++) s->block[i] = v;
    siberia_audio_write(s->pub, s->block, s->frames, siberia_now_ns());
    s->n++;
  }
}

static OSStatus render(void *ref, AudioUnitRenderActionFlags *flags, const AudioTimeStamp *ts, UInt32 bus, UInt32 count, AudioBufferList *io) {
  (void)flags; (void)ts; (void)bus;
  source *s = ref;
  memset(io->mBuffers[0].mData, 0, io->mBuffers[0].mDataByteSize); // the device plays silence
  if (atomic_load_explicit(&s->run, memory_order_relaxed)) emit(s, count);
  return noErr;
}

static AudioUnit start_output(source *s, uint32_t frames, UInt32 *device_frames) {
  AudioComponentDescription desc = { kAudioUnitType_Output, kAudioUnitSubType_DefaultOutput, kAudioUnitManufacturer_Apple, 0, 0 };
  AudioComponent comp = AudioComponentFindNext(NULL, &desc);
  AudioUnit unit = NULL;
  if (!comp || AudioComponentInstanceNew(comp, &unit)) return NULL;
  AudioStreamBasicDescription fmt = { 0 };
  fmt.mSampleRate = RATE; fmt.mFormatID = kAudioFormatLinearPCM;
  fmt.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked;
  fmt.mChannelsPerFrame = CHANNELS; fmt.mBitsPerChannel = 32; fmt.mBytesPerFrame = 8; fmt.mFramesPerPacket = 1; fmt.mBytesPerPacket = 8;
  AURenderCallbackStruct cb = { render, s };
  UInt32 want = frames, size = sizeof want;
  AudioUnitSetProperty(unit, kAudioDevicePropertyBufferFrameSize, kAudioUnitScope_Global, 0, &want, sizeof want);
  if (AudioUnitSetProperty(unit, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Input, 0, &fmt, sizeof fmt) ||
      AudioUnitSetProperty(unit, kAudioUnitProperty_SetRenderCallback, kAudioUnitScope_Input, 0, &cb, sizeof cb) || AudioUnitInitialize(unit) || AudioOutputUnitStart(unit)) {
    AudioComponentInstanceDispose(unit);
    return NULL;
  }
  *device_frames = 0;
  AudioUnitGetProperty(unit, kAudioDevicePropertyBufferFrameSize, kAudioUnitScope_Global, 0, device_frames, &size);
  return unit;
}

// ---- one run ----

static int ncpu(void) { long n = sysconf(_SC_NPROCESSORS_ONLN); return n > 0 ? (int)n : 4; }

// Returns 0 and fills out[] (one per reader), or -1.
static int run_once(uint32_t frames, int readers, double secs, int use_timer, int load, result *out, UInt32 *device_frames) {
  char name[64];
  snprintf(name, sizeof name, "audio-bench-%d-%u", getpid(), frames);
  int fds[8];
  pid_t kids[8], burners[64];
  int nburn = 0;
  for (int i = 0; i < readers; i++) {
    int p[2];
    if (pipe(p)) return -1;
    if (!(kids[i] = fork())) { close(p[0]); reader_main(name, frames, p[1]); }
    close(p[1]); fds[i] = p[0];
  }
  siberia_audio_format f = { RATE, CHANNELS, frames, 0 };
  siberia_audio_publisher *pub;
  if (siberia_audio_create(name, &f, &pub)) return -1;
  siberia_audio_ready(pub);
  for (int i = 0; i < 1000 && siberia_audio_readers(pub) < readers; i++) usleep(10000);
  if (load) for (int i = 0; i < ncpu() && nburn < 64; i++) if (!(burners[nburn++] = fork())) { volatile double x = 1; for (;;) x = x * 1.0000001 + 1e-9; }
  source s = { .pub = pub, .frames = frames };
  s.block = malloc((size_t)frames * CHANNELS * sizeof(float));
  AudioUnit unit = NULL;
  *device_frames = 0;
  if (!use_timer) unit = start_output(&s, frames, device_frames);
  uint64_t t0 = siberia_now_ns(), end = t0 + (uint64_t)(secs * 1e9);
  if (unit) {
    atomic_store(&s.run, 1);
    while (siberia_now_ns() < end) usleep(10000);
    atomic_store(&s.run, 0);
    AudioOutputUnitStop(unit); AudioUnitUninitialize(unit); AudioComponentInstanceDispose(unit);
  } else {
    if (!use_timer) fprintf(stderr, "no output device: using the timer clock\n");
    uint64_t block_ns = (uint64_t)frames * 1000000000ull / RATE;
    for (uint64_t k = 0; siberia_now_ns() < end; k++) {
      uint64_t due = t0 + k * block_ns, now = siberia_now_ns();
      if (due > now) { struct timespec t = { 0, (long)(due - now) }; nanosleep(&t, NULL); }
      emit(&s, frames);
    }
  }
  siberia_audio_destroy(pub);
  for (int i = 0; i < nburn; i++) { kill(burners[i], SIGKILL); waitpid(burners[i], NULL, 0); }
  int status = 0;
  for (int i = 0; i < readers; i++) {
    if (read(fds[i], &out[i], sizeof out[i]) != (ssize_t)sizeof out[i]) status = -1;
    close(fds[i]);
    waitpid(kids[i], NULL, 0);
  }
  free(s.block);
  return status;
}

typedef struct { double median_ms, p99_ms, max_ms; uint64_t skipped, late, torn, read, max_at_ms; } summary;

static summary summarize(const result *r, int n) {
  summary s = { 0 };
  for (int i = 0; i < n; i++) {
    if (r[i].median_ns / 1e6 > s.median_ms) s.median_ms = r[i].median_ns / 1e6;
    if (r[i].p99_ns / 1e6 > s.p99_ms) s.p99_ms = r[i].p99_ns / 1e6;
    if (r[i].max_ns / 1e6 > s.max_ms) { s.max_ms = r[i].max_ns / 1e6; s.max_at_ms = r[i].max_at_ms; }
    s.skipped += r[i].skipped; s.late += r[i].late; s.torn += r[i].torn; s.read += r[i].read;
  }
  return s;
}

static void header(void) {
  puts("block  readers  ms/block  median ms  p99 ms  worst ms  skipped  late  torn  blocks read  worst at (ms into read)");
}

static void row(uint32_t frames, int readers, const summary *s, UInt32 dev) {
  printf("%5u  %7d  %8.2f  %9.3f  %6.3f  %8.3f  %7llu  %4llu  %4llu  %llu  %llu%s\n", frames, readers, frames * 1000.0 / RATE, s->median_ms, s->p99_ms, s->max_ms,
         (unsigned long long)s->skipped, (unsigned long long)s->late, (unsigned long long)s->torn, (unsigned long long)s->read, (unsigned long long)s->max_at_ms, dev && dev != frames ? "  (device buffer differs)" : "");
  fflush(stdout);
}

int main(int argc, char **argv) {
  setvbuf(stdout, NULL, _IOLBF, 0);
  const char *mode = argc > 1 ? argv[1] : "";
  uint32_t block = 128;
  int readers = 4, timer = 0, load = 0;
  double secs = -1;
  for (int i = 2; i < argc; i++) {
    if (!strcmp(argv[i], "--load")) load = 1;
    else if (!strcmp(argv[i], "--no-rt")) g_rt = 0;
    else if (i + 1 >= argc) { fprintf(stderr, "%s needs a value\n", argv[i]); return 1; }
    else if (!strcmp(argv[i], "--block")) block = (uint32_t)atoi(argv[++i]);
    else if (!strcmp(argv[i], "--readers")) readers = atoi(argv[++i]);
    else if (!strcmp(argv[i], "--secs")) secs = atof(argv[++i]);
    else if (!strcmp(argv[i], "--clock")) timer = !strcmp(argv[++i], "timer");
    else { fprintf(stderr, "unknown option %s\n", argv[i]); return 1; }
  }
  if (readers < 1 || readers > 8 || block < SIBERIA_AUDIO_FRAMES_MIN || block > SIBERIA_AUDIO_FRAMES_MAX) { fprintf(stderr, "readers 1 to 8, block 32 to 1024\n"); return 1; }
  result res[8];
  UInt32 dev;
  if (!strcmp(mode, "run") || !strcmp(mode, "soak")) {
    int soak = mode[0] == 's';
    if (soak) { block = 128; readers = 4; load = 1; if (secs < 0) secs = 600; }
    if (secs < 0) secs = 60;
    printf("%s: block %u (%.2f ms), %d readers, %.0f s, clock %s%s\n", mode, block, block * 1000.0 / RATE, readers, secs, timer ? "timer" : "CoreAudio output", load ? ", CPU load on every core" : "");
    if (run_once(block, readers, secs, timer, load, res, &dev)) { fprintf(stderr, "run failed\n"); return 2; }
    header();
    summary s = summarize(res, readers);
    row(block, readers, &s, dev);
    double blk = block * 1000.0 / RATE;
    int ok = s.median_ms < blk && s.max_ms < 2 * blk;
    if (soak) ok = s.skipped == 0 && s.torn == 0;
    printf("%s\n", ok ? "PASS" : "FAIL");
    return ok ? 0 : 3;
  }
  if (!strcmp(mode, "matrix")) {
    if (secs < 0) secs = 10;
    printf("matrix: %.0f s per cell, clock %s\n", secs, timer ? "timer" : "CoreAudio output");
    header();
    int bad = 0;
    for (uint32_t b = 32; b <= 1024; b *= 2) for (int n = 1; n <= 8; n = n == 1 ? 4 : n + 4) {
      if (run_once(b, n, secs, timer, 0, res, &dev)) { fprintf(stderr, "run failed\n"); return 2; }
      summary s = summarize(res, n);
      row(b, n, &s, dev);
      bad += s.torn != 0;
    }
    return bad ? 3 : 0;
  }
  fprintf(stderr, "usage: audio-bench run|matrix|soak [--block n] [--readers n] [--secs n] [--clock coreaudio|timer] [--load] [--no-rt]\n");
  return 1;
}
