// Siberia Audio tests. Runs as several real processes, so crashes and timing are the real thing.
#include "siberia_audio.h"
#include <mach/mach.h>
#include <signal.h>
#include <pthread.h>
#include <spawn.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;
static const char *self;
static int failures, checks;
#define CHECK(c) do { checks++; if (!(c)) { failures++; printf("  FAILED %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)
#define EQ(a, b) do { long long eq_a = (a), eq_b = (b); checks++; if (eq_a != eq_b) { failures++; printf("  FAILED %s:%d: %s is %lld, expected %lld\n", __FILE__, __LINE__, #a, eq_a, eq_b); } } while (0)

enum { CHANNELS = 2, FRAMES = 128, BLOCKS = 64 };

static char *unique(void) { static char n[64]; static int c; snprintf(n, sizeof n, "audio test %d.%d", getpid(), c++); return n; }
static void wait_ms(int ms) { usleep((useconds_t)ms * 1000); }

static pid_t spawn_child(const char *role, const char *name, const char *arg, int *out) {
  int fds[2]; pipe(fds);
  posix_spawn_file_actions_t fa; posix_spawn_file_actions_init(&fa); posix_spawn_file_actions_adddup2(&fa, fds[1], 1); posix_spawn_file_actions_addclose(&fa, fds[0]);
  char *argv[] = { (char *)self, "child", (char *)role, (char *)name, (char *)arg, NULL };
  pid_t pid; posix_spawn(&pid, self, &fa, NULL, argv, environ);
  posix_spawn_file_actions_destroy(&fa); close(fds[1]); *out = fds[0];
  return pid;
}
static int read_line(int fd, char *buf, int size) { int n = 0; char c; while (n < size - 1 && read(fd, &c, 1) == 1 && c != '\n') buf[n++] = c; buf[n] = 0; return n; }

// The counting pattern: sample c of frame f is f + c / 2, exact in a float for every frame we use.
static void fill(float *b, uint64_t first_frame) {
  for (int f = 0; f < FRAMES; f++) for (int c = 0; c < CHANNELS; c++) b[f * CHANNELS + c] = (float)(first_frame + (uint64_t)f) + 0.5f * (float)c;
}

static siberia_audio_format format(void) { siberia_audio_format f = { 48000, CHANNELS, FRAMES, BLOCKS }; return f; }

// The stress pattern is a function of the block's sequence, so a reader can check any block it gets.
// Integers below 2^24 are exact in a float.
static float stress_sample(uint64_t seq, int f, int c) { return (float)((seq * 7 + (uint64_t)f * 3 + (uint64_t)c) & 0xFFFFF); }
static void fill_stress(float *b, uint64_t seq) { for (int f = 0; f < FRAMES; f++) for (int c = 0; c < CHANNELS; c++) b[f * CHANNELS + c] = stress_sample(seq, f, c); }
static int stress_bad(const float *b, uint64_t seq) { for (int f = 0; f < FRAMES; f++) for (int c = 0; c < CHANNELS; c++) if (b[f * CHANNELS + c] != stress_sample(seq, f, c)) return 1; return 0; }

// A stress reader: checks every block it gets, then reports what it saw on one line.
//   fast    reads as often as it can
//   sleepy  sleeps 200 ms after every 300 ms of reading
// It stops once the publisher has been quiet for 300 ms after it had read something.
static int stress_reader(const char *role, const char *name, const char *arg) {
  siberia_audio_reader *r = NULL; siberia_audio_block info; float out[FRAMES * CHANNELS];
  for (int i = 0; i < 100 && siberia_audio_connect(name, &r); i++) wait_ms(20);
  if (!r) { puts("no-connect"); return 2; }
  puts("connected");
  uint64_t limit = siberia_now_ns() + (uint64_t)atoi(arg) * 1000000000ull, idle_since = 0, burst = siberia_now_ns(), next = 0;
  long torn = 0, unexplained = 0, naps = 0; int sleepy = !strcmp(role, "sleepy");
  while (siberia_now_ns() < limit) {
    int st = siberia_audio_read(r, out, FRAMES, &info);
    if (st == SIBERIA_NO_NEW_FRAME) {
      if (!idle_since) idle_since = siberia_now_ns();
      if (next && siberia_now_ns() - idle_since > 300000000ull) break;
      usleep(200); continue;
    }
    if (st != SIBERIA_OK) break;
    idle_since = 0;
    torn += stress_bad(out, info.sequence);
    unexplained += next && info.sequence != next + info.skipped;
    next = info.sequence + 1;
    if (sleepy && siberia_now_ns() - burst > 300000000ull) { wait_ms(200); naps++; burst = siberia_now_ns(); }
  }
  siberia_audio_counts s; siberia_audio_stats(r, &s);
  printf("%llu %llu %llu %ld %ld %llu %llu %llu %llu %ld\n", (unsigned long long)s.read, (unsigned long long)s.skipped, (unsigned long long)s.late, torn, unexplained,
         (unsigned long long)s.first_sequence, (unsigned long long)s.last_sequence, (unsigned long long)s.published, (unsigned long long)s.read + s.skipped, naps);
  siberia_audio_close(r);
  return 0;
}

static int child(const char *role, const char *name, const char *arg) {
  setvbuf(stdout, NULL, _IONBF, 0);
  if (!strcmp(role, "fast") || !strcmp(role, "sleepy")) return stress_reader(role, name, arg);
  if (!strcmp(role, "hold")) { // connects and waits to be killed
    siberia_audio_reader *r = NULL;
    for (int i = 0; i < 100 && siberia_audio_connect(name, &r); i++) wait_ms(20);
    if (!r) return 2;
    puts("ready");
    for (;;) pause();
  }
  siberia_audio_format f = format(); siberia_audio_publisher *p;
  if (siberia_audio_create(name, &f, &p)) return 2;
  puts("ready");
  if (!strcmp(role, "flood")) { // writes as fast as it can until it is killed
    float b[FRAMES * CHANNELS];
    for (uint64_t n = 1;; n++) { fill_stress(b, n); siberia_audio_write(p, b, FRAMES, siberia_now_ns()); }
  }
  if (!strcmp(role, "idle")) { // writes one block now and then until it is killed
    float b[FRAMES * CHANNELS]; uint64_t n = 0;
    for (;; n++) { fill(b, n * FRAMES); siberia_audio_write(p, b, FRAMES, siberia_now_ns()); wait_ms(2); }
  }
  // "pub": waits for the reader, then writes the pattern paced at 48 kHz
  for (int i = 0; i < 1000 && !siberia_audio_readers(p); i++) wait_ms(5);
  float b[FRAMES * CHANNELS]; long blocks = atol(arg) * 48000 / FRAMES; uint64_t start = siberia_now_ns(), per = 1000000000ull * FRAMES / 48000;
  for (long n = 0; n < blocks; n++) {
    uint64_t due = start + (uint64_t)n * per;
    while (siberia_now_ns() < due) usleep(200);
    fill(b, (uint64_t)n * FRAMES);
    siberia_audio_write(p, b, FRAMES, due);
  }
  puts("done");
  wait_ms(300);
  siberia_audio_destroy(p);
  return 0;
}

static void test_arguments(void) {
  siberia_audio_publisher *p, *q; siberia_audio_reader *r; siberia_audio_format f = format(); float b[FRAMES * CHANNELS] = { 0 };
  EQ(siberia_audio_connect(unique(), &r), SIBERIA_ERR_NOT_FOUND);
  EQ(siberia_audio_create("", &f, &p), SIBERIA_ERR_ARGUMENT);
  siberia_audio_format bad = f; bad.channels = 9; EQ(siberia_audio_create(unique(), &bad, &p), SIBERIA_ERR_ARGUMENT);
  bad = f; bad.frames_per_block = 16; EQ(siberia_audio_create(unique(), &bad, &p), SIBERIA_ERR_ARGUMENT);
  bad = f; bad.frames_per_block = 2048; EQ(siberia_audio_create(unique(), &bad, &p), SIBERIA_ERR_ARGUMENT);
  bad = f; bad.blocks = 8; EQ(siberia_audio_create(unique(), &bad, &p), SIBERIA_ERR_ARGUMENT);
  char *name = unique();
  EQ(siberia_audio_create(name, NULL, &p), SIBERIA_OK); // the defaults
  EQ(siberia_audio_create(name, &f, &q), SIBERIA_ERR_NAME_TAKEN);
  EQ(siberia_audio_connect(name, &r), SIBERIA_OK);
  siberia_audio_format got; siberia_audio_format_of(r, &got);
  EQ(got.sample_rate, 48000); EQ(got.channels, 2); EQ(got.frames_per_block, 128); EQ(got.blocks, SIBERIA_AUDIO_BLOCKS_DEFAULT);
  EQ(siberia_audio_write(p, b, 64, 0), SIBERIA_ERR_ARGUMENT); // not a whole block
  float out[FRAMES * CHANNELS]; siberia_audio_block info;
  EQ(siberia_audio_read(r, out, 10, &info), SIBERIA_ERR_ARGUMENT); // too small a buffer
  EQ(siberia_audio_read(r, out, FRAMES, &info), SIBERIA_NO_NEW_FRAME);
  siberia_audio_stream_info list[16]; int n = siberia_audio_list(list, 16), seen = 0;
  for (int i = 0; i < n; i++) seen += !strcmp(list[i].name, name);
  EQ(seen, 1);
  siberia_audio_close(r); siberia_audio_destroy(p);
}

// Blocks come back in order with their times; a reader that is a ring behind is moved on and told.
static void test_cursor(void) {
  char *name = unique(); siberia_audio_publisher *p; siberia_audio_reader *r; siberia_audio_format f = format();
  float b[FRAMES * CHANNELS], out[FRAMES * CHANNELS]; siberia_audio_block info;
  siberia_audio_create(name, &f, &p); siberia_audio_connect(name, &r);
  EQ(siberia_audio_readers(p), 1);
  for (uint64_t n = 0; n < 10; n++) { fill(b, n * FRAMES); siberia_audio_write(p, b, FRAMES, 1000 + n); }
  for (uint64_t n = 0; n < 10; n++) {
    EQ(siberia_audio_read(r, out, FRAMES, &info), SIBERIA_OK);
    EQ(info.sequence, n + 1); EQ(info.time_ns, 1000 + n); EQ(info.skipped, 0); EQ(info.frames, FRAMES);
    EQ(out[0], n * FRAMES); EQ(out[FRAMES * CHANNELS - 1], n * FRAMES + FRAMES - 1 + 0.5);
  }
  EQ(siberia_audio_read(r, out, FRAMES, &info), SIBERIA_NO_NEW_FRAME);
  // Fill the ring exactly: nothing lost. One more than it can hold: the reader jumps to the newest.
  for (uint64_t n = 10; n < 10 + BLOCKS - 1; n++) { fill(b, n * FRAMES); siberia_audio_write(p, b, FRAMES, n); }
  EQ(siberia_audio_read(r, out, FRAMES, &info), SIBERIA_OK); EQ(info.sequence, 11); EQ(info.skipped, 0);
  for (uint64_t n = 10 + BLOCKS - 1; n < 10 + 3 * BLOCKS; n++) { fill(b, n * FRAMES); siberia_audio_write(p, b, FRAMES, n); }
  EQ(siberia_audio_read(r, out, FRAMES, &info), SIBERIA_OK);
  EQ(info.sequence, 10 + 3 * BLOCKS); EQ(info.skipped, 10 + 3 * BLOCKS - 12); // 12 was next
  EQ(out[0], (10 + 3 * BLOCKS - 1) * FRAMES);
  EQ(siberia_audio_read(r, out, FRAMES, &info), SIBERIA_NO_NEW_FRAME);
  fill(b, 0); siberia_audio_write(p, b, FRAMES, 0);
  EQ(siberia_audio_read(r, out, FRAMES, &info), SIBERIA_OK); EQ(info.skipped, 0); // back to normal after a jump
  // A reader that connects late starts inside the ring without calling that a skip.
  siberia_audio_reader *late; siberia_audio_connect(name, &late);
  EQ(siberia_audio_read(late, out, FRAMES, &info), SIBERIA_OK); EQ(info.skipped, 0); EQ(info.sequence, 10 + 3 * BLOCKS + 1 - (BLOCKS - 2));
  siberia_audio_close(late);
  siberia_audio_close(r);
  for (int i = 0; i < 200 && siberia_audio_readers(p); i++) wait_ms(5);
  EQ(siberia_audio_readers(p), 0);
  siberia_audio_destroy(p);
}

static void test_continuity(void) { // 3 seconds at 48 kHz, every sample checked
  char *name = unique(), line[64]; int fd; siberia_audio_reader *r = NULL; siberia_audio_block info;
  pid_t c = spawn_child("pub", name, "3", &fd);
  read_line(fd, line, sizeof line);
  for (int i = 0; i < 100 && siberia_audio_connect(name, &r); i++) wait_ms(20);
  CHECK(r != NULL); if (!r) { kill(c, SIGKILL); waitpid(c, NULL, 0); close(fd); return; }
  float out[FRAMES * CHANNELS]; long blocks = 0, gaps = 0, skips = 0, bad_samples = 0, bad_times = 0; uint64_t next = 1, last_time = 0, deadline = siberia_now_ns() + 6000000000ull;
  while (blocks < 3 * 48000 / FRAMES && siberia_now_ns() < deadline) {
    int st = siberia_audio_read(r, out, FRAMES, &info);
    if (st == SIBERIA_NO_NEW_FRAME) { usleep(500); continue; }
    if (st != SIBERIA_OK) break;
    gaps += info.sequence != next; skips += (long)info.skipped; next = info.sequence + 1;
    for (int f = 0; f < FRAMES; f++) for (int ch = 0; ch < CHANNELS; ch++) bad_samples += out[f * CHANNELS + ch] != (float)((uint64_t)blocks * FRAMES + (uint64_t)f) + 0.5f * (float)ch;
    bad_times += info.time_ns <= last_time; last_time = info.time_ns;
    blocks++;
  }
  printf("  %ld blocks, %ld gaps, %ld skips, %ld bad samples\n", blocks, gaps, skips, bad_samples);
  EQ(blocks, 3 * 48000 / FRAMES); EQ(gaps, 0); EQ(skips, 0); EQ(bad_samples, 0); EQ(bad_times, 0);
  siberia_audio_close(r);
  read_line(fd, line, sizeof line);
  waitpid(c, NULL, 0); close(fd);
}

static void test_publisher_crash(void) {
  char *name = unique(), line[64]; int fd; siberia_audio_reader *r; siberia_audio_publisher *p; float out[FRAMES * CHANNELS]; siberia_audio_block info;
  pid_t c = spawn_child("idle", name, "0", &fd);
  read_line(fd, line, sizeof line);
  EQ(siberia_audio_connect(name, &r), SIBERIA_OK);
  int got = SIBERIA_NO_NEW_FRAME; for (int i = 0; i < 200 && got != SIBERIA_OK; i++) { wait_ms(5); got = siberia_audio_read(r, out, FRAMES, &info); }
  EQ(got, SIBERIA_OK);
  kill(c, SIGKILL); waitpid(c, NULL, 0); close(fd);
  uint64_t t0 = siberia_now_ns(); got = SIBERIA_OK;
  while (got != SIBERIA_CLOSED && siberia_now_ns() - t0 < 2000000000ull) { wait_ms(2); got = siberia_audio_read(r, out, FRAMES, &info); }
  uint64_t ms = (siberia_now_ns() - t0) / 1000000;
  printf("  the reader saw SIBERIA_CLOSED after %llu ms\n", ms);
  EQ(got, SIBERIA_CLOSED); CHECK(ms < 1000);
  siberia_audio_close(r);
  siberia_audio_format f = format(); EQ(siberia_audio_create(name, &f, &p), SIBERIA_OK); // the name can be claimed again
  siberia_audio_destroy(p);
}

static void test_graceful_close(void) {
  char *name = unique(); siberia_audio_publisher *p; siberia_audio_reader *r; siberia_audio_format f = format(); float out[FRAMES * CHANNELS]; siberia_audio_block info;
  siberia_audio_create(name, &f, &p); siberia_audio_connect(name, &r);
  siberia_audio_destroy(p);
  EQ(siberia_audio_read(r, out, FRAMES, &info), SIBERIA_CLOSED);
  siberia_audio_close(r);
  EQ(siberia_audio_connect(name, &r), SIBERIA_ERR_NOT_FOUND);
}

static void test_no_system_calls(void) { // the claim that a write costs no kernel work
  char *name = unique(); siberia_audio_publisher *p; siberia_audio_reader *r; siberia_audio_format f = format(); float b[FRAMES * CHANNELS] = { 0 }, out[FRAMES * CHANNELS]; siberia_audio_block info;
  siberia_audio_create(name, &f, &p); siberia_audio_connect(name, &r);
  task_events_info_data_t x, y; mach_msg_type_number_t n = TASK_EVENTS_INFO_COUNT; enum { WRITES = 100000 };
  task_info(mach_task_self(), TASK_EVENTS_INFO, (task_info_t)&x, &n);
  for (int i = 0; i < WRITES; i++) siberia_audio_write(p, b, FRAMES, (uint64_t)i);
  n = TASK_EVENTS_INFO_COUNT; task_info(mach_task_self(), TASK_EVENTS_INFO, (task_info_t)&y, &n);
  int calls = (y.syscalls_mach - x.syscalls_mach) + (y.syscalls_unix - x.syscalls_unix);
  printf("  %d writes made %d system calls\n", WRITES, calls);
  CHECK(calls < 50);
  siberia_audio_read(r, out, FRAMES, &info);
  siberia_audio_close(r); siberia_audio_destroy(p);
}

// Eight readers fit and the ninth is refused; a closed reader's slot is free again.
static void test_many_readers(void) {
  char *name = unique(); siberia_audio_publisher *p; siberia_audio_reader *r[SIBERIA_MAX_SUBSCRIBERS + 1]; siberia_audio_format f = format();
  float b[FRAMES * CHANNELS], out[FRAMES * CHANNELS]; siberia_audio_block info;
  siberia_audio_create(name, &f, &p);
  for (int i = 0; i < SIBERIA_MAX_SUBSCRIBERS; i++) EQ(siberia_audio_connect(name, &r[i]), SIBERIA_OK);
  EQ(siberia_audio_readers(p), SIBERIA_MAX_SUBSCRIBERS);
  EQ(siberia_audio_connect(name, &r[SIBERIA_MAX_SUBSCRIBERS]), SIBERIA_ERR_FULL);
  for (uint64_t n = 1; n <= 20; n++) { fill_stress(b, n); siberia_audio_write(p, b, FRAMES, n * 1000); }
  // Each reader goes at its own pace: reader i reads i + 1 blocks, and the others do not notice.
  for (int i = 0; i < SIBERIA_MAX_SUBSCRIBERS; i++) for (int k = 0; k <= i; k++) { EQ(siberia_audio_read(r[i], out, FRAMES, &info), SIBERIA_OK); EQ(info.sequence, k + 1); CHECK(!stress_bad(out, info.sequence)); }
  siberia_audio_publisher_counts s; siberia_audio_publisher_stats(p, &s);
  EQ(s.readers, SIBERIA_MAX_SUBSCRIBERS); EQ(s.blocks_written, 20); EQ(s.read, 36); EQ(s.skipped, 0);
  siberia_audio_counts mine; siberia_audio_stats(r[3], &mine); EQ(mine.read, 4); EQ(mine.published, 20);
  siberia_audio_close(r[2]);
  int got = SIBERIA_ERR_FULL; for (int i = 0; i < 200 && got != SIBERIA_OK; i++) { wait_ms(5); got = siberia_audio_connect(name, &r[SIBERIA_MAX_SUBSCRIBERS]); }
  EQ(got, SIBERIA_OK);
  for (int i = 0; i <= SIBERIA_MAX_SUBSCRIBERS; i++) if (i != 2) siberia_audio_close(r[i]);
  siberia_audio_destroy(p);
}

// kill -9 of a reader: its slot is free within a second, and a new reader gets it.
static void test_reader_crash(void) {
  char *name = unique(), line[64]; int fds[SIBERIA_MAX_SUBSCRIBERS]; pid_t pids[SIBERIA_MAX_SUBSCRIBERS]; siberia_audio_publisher *p; siberia_audio_reader *extra; siberia_audio_format f = format();
  siberia_audio_create(name, &f, &p);
  for (int i = 0; i < SIBERIA_MAX_SUBSCRIBERS; i++) { pids[i] = spawn_child("hold", name, "0", &fds[i]); read_line(fds[i], line, sizeof line); }
  EQ(siberia_audio_readers(p), SIBERIA_MAX_SUBSCRIBERS);
  EQ(siberia_audio_connect(name, &extra), SIBERIA_ERR_FULL);
  kill(pids[3], SIGKILL); waitpid(pids[3], NULL, 0); close(fds[3]);
  uint64_t t0 = siberia_now_ns(); while (siberia_audio_readers(p) == SIBERIA_MAX_SUBSCRIBERS && siberia_now_ns() - t0 < 2000000000ull) wait_ms(2);
  uint64_t ms = (siberia_now_ns() - t0) / 1000000;
  printf("  the slot of a killed reader was free after %llu ms\n", (unsigned long long)ms);
  EQ(siberia_audio_readers(p), SIBERIA_MAX_SUBSCRIBERS - 1); CHECK(ms < 1000);
  EQ(siberia_audio_connect(name, &extra), SIBERIA_OK);
  EQ(siberia_audio_readers(p), SIBERIA_MAX_SUBSCRIBERS);
  siberia_audio_close(extra);
  for (int i = 0; i < SIBERIA_MAX_SUBSCRIBERS; i++) if (i != 3) { kill(pids[i], SIGKILL); waitpid(pids[i], NULL, 0); close(fds[i]); }
  for (int i = 0; i < 200 && siberia_audio_readers(p); i++) wait_ms(5);
  EQ(siberia_audio_readers(p), 0);
  siberia_audio_destroy(p);
}

// A reader that sleeps 200 ms comes back at the newest block with its skips counted; a reader that
// kept up sees none. The publisher is paced at 48 kHz in a thread, so the ring holds 170 ms.
static _Atomic int paced_stop;
static siberia_audio_publisher *paced_pub;
static void *paced_writer(void *arg) {
  (void)arg; float b[FRAMES * CHANNELS]; uint64_t start = siberia_now_ns(), per = 1000000000ull * FRAMES / 48000;
  for (uint64_t n = 1; !atomic_load(&paced_stop); n++) {
    uint64_t due = start + (n - 1) * per;
    while (siberia_now_ns() < due) usleep(100);
    fill_stress(b, n); siberia_audio_write(paced_pub, b, FRAMES, due);
  }
  return NULL;
}
static siberia_audio_reader *steady_reader;
static long steady_skips;
static void *steady_thread(void *arg) {
  (void)arg; float out[FRAMES * CHANNELS]; siberia_audio_block info;
  while (!atomic_load(&paced_stop)) { if (siberia_audio_read(steady_reader, out, FRAMES, &info) == SIBERIA_OK) steady_skips += (long)info.skipped; else usleep(300); }
  return NULL;
}
static void test_sleeper(void) {
  char *name = unique(); siberia_audio_reader *sleeper; siberia_audio_format f = format(); float out[FRAMES * CHANNELS]; siberia_audio_block info; pthread_t w, s_t;
  siberia_audio_create(name, &f, &paced_pub); siberia_audio_connect(name, &steady_reader); siberia_audio_connect(name, &sleeper);
  atomic_store(&paced_stop, 0); steady_skips = 0; pthread_create(&w, NULL, paced_writer, NULL); pthread_create(&s_t, NULL, steady_thread, NULL);
  long before = 0; uint64_t end = siberia_now_ns() + 200000000ull;
  while (siberia_now_ns() < end) { if (siberia_audio_read(sleeper, out, FRAMES, &info) == SIBERIA_OK) before += (long)info.skipped; else usleep(300); }
  wait_ms(200); // the ring holds 170 ms
  EQ(siberia_audio_read(sleeper, out, FRAMES, &info), SIBERIA_OK);
  uint64_t resumed = info.sequence, skipped = info.skipped;
  siberia_audio_publisher_counts s; siberia_audio_publisher_stats(paced_pub, &s);
  printf("  after 200 ms asleep: skipped %llu, resumed at block %llu of %llu written\n", (unsigned long long)skipped, (unsigned long long)resumed, (unsigned long long)s.blocks_written);
  CHECK(skipped > 0); CHECK(!stress_bad(out, resumed)); CHECK(resumed + 2 >= s.blocks_written - 1 && resumed <= s.blocks_written); // the newest block, give or take a write
  wait_ms(100);
  atomic_store(&paced_stop, 1); pthread_join(w, NULL); pthread_join(s_t, NULL);
  siberia_audio_counts a, b; siberia_audio_stats(steady_reader, &a); siberia_audio_stats(sleeper, &b);
  EQ(steady_skips, 0); EQ(a.skipped, 0); EQ(before, 0); EQ(b.skipped, skipped);
  siberia_audio_publisher_stats(paced_pub, &s); EQ(s.skipped, skipped);
  siberia_audio_close(steady_reader); siberia_audio_close(sleeper); siberia_audio_destroy(paced_pub);
}

// Late blocks: a gap in time_ns of more than one and a half blocks is counted, by the publisher and by each reader.
static void test_late(void) {
  char *name = unique(); siberia_audio_publisher *p; siberia_audio_reader *r; siberia_audio_format f = format(); float b[FRAMES * CHANNELS] = { 0 }, out[FRAMES * CHANNELS]; siberia_audio_block info;
  uint64_t per = 1000000000ull * FRAMES / 48000;
  siberia_audio_create(name, &f, &p); siberia_audio_connect(name, &r);
  uint64_t t = 5000;
  for (int n = 0; n < 10; n++) { siberia_audio_write(p, b, FRAMES, t); t += per; if (n == 3) t += per / 4; if (n == 6) t += 3 * per; } // a slip of a quarter block, then of three blocks
  for (int n = 0; n < 10; n++) siberia_audio_read(r, out, FRAMES, &info);
  siberia_audio_counts c; siberia_audio_stats(r, &c); siberia_audio_publisher_counts s; siberia_audio_publisher_stats(p, &s);
  EQ(s.late_blocks, 1); EQ(c.late, 1); // only the three-block slip is over one and a half blocks
  EQ(c.read, 10); EQ(c.first_sequence, 1); EQ(c.last_sequence, 10); EQ(s.reader[0].late, 1);
  siberia_audio_close(r); siberia_audio_destroy(p);
}

// The stress run: the publisher writes as fast as it can for `seconds`, three readers in their own
// processes check every block (one sleeps in bursts), and a fourth is killed in the middle.
static siberia_audio_publisher *stress_pub;
static _Atomic int stress_stop;
static long stress_written;
static void *flood_writer(void *arg) {
  (void)arg; float b[FRAMES * CHANNELS];
  for (uint64_t n = 1; !atomic_load(&stress_stop); n++) { fill_stress(b, n); siberia_audio_write(stress_pub, b, FRAMES, siberia_now_ns()); stress_written++; }
  return NULL;
}

typedef struct { unsigned long long read, skipped, late, first, last, published, total; long torn, unexplained, naps; } report;

static void stress(int seconds, report out[3], long *kill_ms) {
  char *name = unique(), secs[8], line[160]; enum { READERS = 3 }; int fds[READERS + 1]; pid_t pids[READERS + 1]; pthread_t w; siberia_audio_format f = format();
  const char *roles[READERS] = { "fast", "fast", "sleepy" };
  snprintf(secs, sizeof secs, "%d", seconds + 6);
  siberia_audio_create(name, &f, &stress_pub);
  for (int i = 0; i < READERS; i++) pids[i] = spawn_child(roles[i], name, secs, &fds[i]);
  pids[READERS] = spawn_child("hold", name, "0", &fds[READERS]);
  for (int i = 0; i <= READERS; i++) read_line(fds[i], line, sizeof line);
  for (int i = 0; i < 500 && siberia_audio_readers(stress_pub) < READERS + 1; i++) wait_ms(10);
  atomic_store(&stress_stop, 0); stress_written = 0;
  pthread_create(&w, NULL, flood_writer, NULL);
  wait_ms(seconds * 500);
  kill(pids[READERS], SIGKILL); waitpid(pids[READERS], NULL, 0); close(fds[READERS]);
  uint64_t t0 = siberia_now_ns(); while (siberia_audio_readers(stress_pub) > READERS && siberia_now_ns() - t0 < 3000000000ull) wait_ms(1);
  *kill_ms = (long)((siberia_now_ns() - t0) / 1000000);
  wait_ms(seconds * 500);
  atomic_store(&stress_stop, 1); pthread_join(w, NULL);
  for (int i = 0; i < READERS; i++) {
    memset(&out[i], 0, sizeof out[i]); read_line(fds[i], line, sizeof line); // "connected" is already read; this is the report
    sscanf(line, "%llu %llu %llu %ld %ld %llu %llu %llu %llu %ld", &out[i].read, &out[i].skipped, &out[i].late, &out[i].torn, &out[i].unexplained, &out[i].first, &out[i].last, &out[i].published, &out[i].total, &out[i].naps);
    waitpid(pids[i], NULL, 0); close(fds[i]);
  }
  siberia_audio_destroy(stress_pub);
}

// A flooding publisher in its own process is killed: the reader sees every block intact up to then, and SIBERIA_CLOSED.
static void test_flood_crash(void) {
  char *name = unique(), line[64]; int fd; siberia_audio_reader *r; siberia_audio_block info; float out[FRAMES * CHANNELS];
  pid_t c = spawn_child("flood", name, "0", &fd); read_line(fd, line, sizeof line);
  EQ(siberia_audio_connect(name, &r), SIBERIA_OK);
  long torn = 0, blocks = 0; uint64_t t0 = siberia_now_ns(), killed = 0; int st = SIBERIA_OK;
  while (siberia_now_ns() - t0 < 4000000000ull) {
    st = siberia_audio_read(r, out, FRAMES, &info);
    if (st == SIBERIA_OK) { torn += stress_bad(out, info.sequence); blocks++; }
    else if (st == SIBERIA_CLOSED) break;
    if (!killed && siberia_now_ns() - t0 > 500000000ull) { kill(c, SIGKILL); killed = siberia_now_ns(); }
  }
  waitpid(c, NULL, 0); close(fd);
  uint64_t ms = killed ? (siberia_now_ns() - killed) / 1000000 : 0;
  printf("  %ld blocks, %ld torn; SIBERIA_CLOSED %llu ms after kill -9 of the publisher\n", blocks, torn, (unsigned long long)ms);
  EQ(st, SIBERIA_CLOSED); EQ(torn, 0); CHECK(blocks > 1000); CHECK(ms < 1000);
  siberia_audio_close(r);
}

// 0: pass; with expect_tears, the run must find torn blocks instead (the broken build).
static int run_stress(int expect_tears) {
  report rep[3]; long kill_ms; stress(3, rep, &kill_ms);
  long torn = 0, bad = 0, reads = 0;
  for (int i = 0; i < 3; i++) {
    printf("  reader %d%s: read %llu, skipped %llu, late %llu, torn %ld, unexplained gaps %ld, blocks %llu..%llu of %llu published since its first\n", i, i == 2 ? " (sleepy)" : "",
           rep[i].read, rep[i].skipped, rep[i].late, rep[i].torn, rep[i].unexplained, rep[i].first, rep[i].last, rep[i].published);
    torn += rep[i].torn; bad += rep[i].unexplained; reads += (long)rep[i].read;
  }
  printf("  the killed reader's slot was free after %ld ms; the publisher wrote %ld blocks\n", kill_ms, stress_written);
  if (expect_tears) { if (torn > 0 && reads > 0) { puts("OK: the stress test catches the broken build"); return 0; } puts("FAILED: the broken build produced no torn blocks, so this test proves nothing"); return 1; }
  CHECK(reads > 10000); EQ(torn, 0); EQ(bad, 0); CHECK(kill_ms < 1000);
  for (int i = 0; i < 3; i++) { EQ(rep[i].read + rep[i].skipped, rep[i].published); EQ(rep[i].total, rep[i].published); EQ(rep[i].last, rep[i].first + rep[i].read + rep[i].skipped - 1); }
  CHECK(rep[2].skipped > 0); CHECK(rep[2].naps > 0);
  return failures != 0;
}

// Identity: project, tag, ready and layout, in the list without connecting and in the header.
static siberia_audio_stream_info *find(siberia_audio_stream_info *l, int n, const char *name) { for (int i = 0; i < n; i++) if (!strcmp(l[i].name, name)) return &l[i]; return NULL; }
static void test_identity(void) {
  char a[64], b[64], tag[SIBERIA_AUDIO_LABEL_MAX + 1];
  snprintf(a, sizeof a, "audio id A %d", getpid()); snprintf(b, sizeof b, "audio id B %d", getpid());
  siberia_audio_publisher *pa, *pb; siberia_audio_format f = format(); f.channels = 4;
  EQ(siberia_audio_create(a, &f, &pa), SIBERIA_OK);
  EQ(siberia_audio_create(b, NULL, &pb), SIBERIA_OK);
  siberia_audio_stream_info l[16], *x; int n = siberia_audio_list(l, 16);
  x = find(l, n, a);
  CHECK(x != NULL);
  if (x) { CHECK(!strcmp(x->project, a)); CHECK(!x->tag[0]); CHECK(!x->ready); EQ(x->pid, getpid()); EQ(x->channels, 4); EQ(x->sample_rate, 48000); EQ(x->frames_per_block, FRAMES); EQ(x->readers, 0); CHECK(!strcmp(x->layout, "quad")); }
  x = find(l, n, b);
  if (x) { EQ(x->channels, 2); CHECK(!strcmp(x->layout, "stereo")); }
  // Two streams of one project: the second is tagged 2.
  EQ(siberia_audio_project(pa, "Night set", NULL, tag), SIBERIA_OK); CHECK(!tag[0]);
  EQ(siberia_audio_project(pb, "Night set", NULL, tag), SIBERIA_OK); CHECK(!strcmp(tag, "2"));
  n = siberia_audio_list(l, 16); x = find(l, n, b);
  if (x) { CHECK(!strcmp(x->project, "Night set")); CHECK(!strcmp(x->tag, "2")); CHECK(!x->ready); }
  siberia_audio_ready(pb);
  n = siberia_audio_list(l, 16); x = find(l, n, b);
  if (x) CHECK(x->ready);
  x = find(l, n, a);
  if (x) CHECK(!x->ready); // cleared by project(), and a has not said ready yet
  EQ(siberia_audio_project(pb, "Night set", "left", tag), SIBERIA_OK); CHECK(!strcmp(tag, "left"));
  EQ(siberia_audio_project(pb, "Night set", NULL, tag), SIBERIA_OK); CHECK(!strcmp(tag, "2")); // its own entry does not count
  EQ(siberia_audio_project(pa, "", NULL, NULL), SIBERIA_ERR_ARGUMENT);
  EQ(siberia_audio_layout(pa, "Kick,Snare,Hat,Room"), SIBERIA_OK);
  // A reader sees the same through the header, and counts in the list.
  siberia_audio_reader *r; EQ(siberia_audio_connect(a, &r), SIBERIA_OK);
  siberia_audio_stream_info s; EQ(siberia_audio_reader_stream(r, &s), SIBERIA_OK);
  CHECK(!strcmp(s.project, "Night set")); CHECK(!strcmp(s.layout, "Kick,Snare,Hat,Room")); EQ(s.readers, 1); EQ(s.pid, getpid()); EQ(s.channels, 4);
  wait_ms(50);
  n = siberia_audio_list(l, 16); x = find(l, n, a);
  if (x) { EQ(x->readers, 1); CHECK(!strcmp(x->layout, "Kick,Snare,Hat,Room")); }
  siberia_audio_close(r);
  wait_ms(50);
  n = siberia_audio_list(l, 16); x = find(l, n, a);
  if (x) EQ(x->readers, 0);
  siberia_audio_destroy(pa); siberia_audio_destroy(pb);
  n = siberia_audio_list(l, 16);
  CHECK(!find(l, n, a) && !find(l, n, b));
}

#ifdef SIBERIA_AUDIO_TEST_YIELD
void siberia_audio_test_header(siberia_audio_publisher *p, const char *field, uint32_t value);
// SIB-28: a publisher that writes an out-of-range header must be refused, not trusted.
static void test_hostile_header(void) {
  struct { const char *field; uint32_t value; } bad[] = {
    { "channels", 9 }, { "channels", 0 }, { "channels", 100000 }, { "frames", 16 }, { "frames", 1000000 }, { "blocks", 8 }, { "blocks", 1u << 30 }, { "stride", 64 },
  };
  for (size_t i = 0; i < sizeof bad / sizeof *bad; i++) {
    siberia_audio_publisher *p; siberia_audio_reader *r = NULL; siberia_audio_format f = format();
    char *name = unique();
    EQ(siberia_audio_create(name, &f, &p), SIBERIA_OK);
    siberia_audio_test_header(p, bad[i].field, bad[i].value);
    EQ(siberia_audio_connect(name, &r), SIBERIA_ERR_VERSION);
    CHECK(r == NULL);
    siberia_audio_destroy(p);
  }
}

// SIB-33: a slots_offset rewritten after connect must not move the reader's slot addresses.
static void test_slots_offset_rewrite(void) {
  siberia_audio_publisher *p; siberia_audio_reader *r = NULL; siberia_audio_format f = format();
  float b[FRAMES * CHANNELS], out[FRAMES * CHANNELS]; siberia_audio_block info;
  char *name = unique();
  EQ(siberia_audio_create(name, &f, &p), SIBERIA_OK);
  EQ(siberia_audio_connect(name, &r), SIBERIA_OK);
  siberia_audio_test_header(p, "slots_offset", 0x40000000u);
  fill(b, 0);
  EQ(siberia_audio_write(p, b, FRAMES, siberia_now_ns()), SIBERIA_OK);
  int got = SIBERIA_NO_NEW_FRAME; for (int i = 0; i < 200 && got != SIBERIA_OK; i++) { wait_ms(5); got = siberia_audio_read(r, out, FRAMES, &info); }
  EQ(got, SIBERIA_OK);
  CHECK(!memcmp(b, out, sizeof b));
  siberia_audio_close(r);
  siberia_audio_destroy(p);
}
#endif

int main(int argc, char **argv) {
  self = argv[0];
  setvbuf(stdout, NULL, _IOLBF, 0);
  if (argc >= 5 && !strcmp(argv[1], "child")) return child(argv[2], argv[3], argv[4]);
  const char *mode = argc > 1 ? argv[1] : "all";
#ifdef SIBERIA_AUDIO_TEST_YIELD
  if (!strcmp(mode, "header")) { test_hostile_header(); test_slots_offset_rewrite(); printf("%d checks, %d failures\n", checks, failures); return failures != 0; }
#endif
  if (!strcmp(mode, "stress")) { int bad = run_stress(0); printf("%d checks, %d failures\n", checks, failures); return bad; }
  if (!strcmp(mode, "expect-tears")) return run_stress(1);
  struct { const char *name; void (*fn)(void); } tests[] = {
    { "arguments", test_arguments }, { "cursor and drops", test_cursor }, { "3 s continuity", test_continuity },
    { "publisher crash", test_publisher_crash }, { "graceful close", test_graceful_close }, { "no system calls", test_no_system_calls },
    { "many readers", test_many_readers }, { "reader crash", test_reader_crash }, { "sleeping reader", test_sleeper }, { "late blocks", test_late }, { "identity", test_identity },
    { "publisher crash under load", test_flood_crash },
  };
  for (size_t i = 0; i < sizeof tests / sizeof *tests; i++) { int before = failures; tests[i].fn(); printf("%s %s\n", failures == before ? "ok  " : "FAIL", tests[i].name); }
  printf("3 s stress, three readers\n");
  run_stress(0);
  printf("%d checks, %d failures\n", checks, failures);
  return failures != 0;
}
