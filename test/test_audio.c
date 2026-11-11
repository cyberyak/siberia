// Siberia Audio tests. Runs as several real processes, so crashes and timing are the real thing.
#include "siberia_audio.h"
#include <mach/mach.h>
#include <signal.h>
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
#define EQ(a, b) do { long long x = (a), y = (b); checks++; if (x != y) { failures++; printf("  FAILED %s:%d: %s is %lld, expected %lld\n", __FILE__, __LINE__, #a, x, y); } } while (0)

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

static int child(const char *role, const char *name, const char *arg) {
  setvbuf(stdout, NULL, _IONBF, 0);
  siberia_audio_format f = format(); siberia_audio_publisher *p;
  if (siberia_audio_create(name, &f, &p)) return 2;
  puts("ready");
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
  siberia_stream_info list[16]; int n = siberia_audio_list(list, 16), seen = 0;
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

int main(int argc, char **argv) {
  self = argv[0];
  if (argc >= 5 && !strcmp(argv[1], "child")) return child(argv[2], argv[3], argv[4]);
  struct { const char *name; void (*fn)(void); } tests[] = {
    { "arguments", test_arguments }, { "cursor and drops", test_cursor }, { "3 s continuity", test_continuity },
    { "publisher crash", test_publisher_crash }, { "graceful close", test_graceful_close }, { "no system calls", test_no_system_calls },
  };
  for (size_t i = 0; i < sizeof tests / sizeof *tests; i++) { int before = failures; tests[i].fn(); printf("%s %s\n", failures == before ? "ok  " : "FAIL", tests[i].name); }
  printf("%d checks, %d failures\n", checks, failures);
  return failures != 0;
}
