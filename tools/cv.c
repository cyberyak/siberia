// Siberia CV from the command line, for trying banks out and checking real rates.
//   cv list                                     every bank, with its project and tag
//   cv pub <bank> [secs] [project]              a test bank: a sine, a ramp and a kick, at 100 Hz
//   cv watch <bank> [secs]                      prints the catalogue, then each CV's value and rate
#include "siberia_cv.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static void sleep_until(uint64_t ns) {
  uint64_t now = siberia_now_ns();
  if (ns > now) { struct timespec t = { (time_t)((ns - now) / 1000000000ull), (long)((ns - now) % 1000000000ull) }; nanosleep(&t, NULL); }
}
static const char *kinds[] = { "continuous", "gate", "trigger" };

static int list(void) {
  siberia_cv_bank_info b[64];
  int n = siberia_cv_list(b, 64);
  if (!n) puts("no banks");
  for (int i = 0; i < n; i++) printf("%-24s project \"%s\"%s%s%s  pid %d%s\n", b[i].name, b[i].project, b[i].tag[0] ? "  tag \"" : "", b[i].tag, b[i].tag[0] ? "\"" : "", b[i].pid, b[i].ready ? "" : "  loading");
  return 0;
}

static int pub(const char *name, double secs, const char *project) {
  siberia_cv_bank *k;
  int r = siberia_cv_bank_create(name, &k);
  if (r) { fprintf(stderr, "%s\n", siberia_status_text(r)); return 2; }
  if (project) {
    char tag[SIBERIA_CV_LABEL_MAX + 1];
    siberia_cv_bank_project(k, project, NULL, tag);
    if (tag[0]) printf("tagged \"%s\"\n", tag);
  }
  siberia_cv_info info[3] = {
    { "test.sine", "Sine", "Test", "test", SIBERIA_CV_BIPOLAR, SIBERIA_CV_CONTINUOUS, 1, 0, 100000, 0 },
    { "test.ramp", "Ramp", "Test", "test", SIBERIA_CV_UNIPOLAR, SIBERIA_CV_CONTINUOUS, 1, 0, 100000, 0 },
    { "test.kick", "Kick", "Test", "test", SIBERIA_CV_UNIPOLAR, SIBERIA_CV_TRIGGER, 1, 0, 100000, 0 },
  };
  int idx[3];
  for (int i = 0; i < 3; i++) idx[i] = siberia_cv_add(k, &info[i]);
  siberia_cv_bank_ready(k);
  printf("publishing %s\n", name);
  fflush(stdout);
  uint64_t start = siberia_now_ns(), next = start, end = start + (uint64_t)(secs * 1e9);
  while (secs <= 0 || siberia_now_ns() < end) {
    double t = (double)(next - start) / 1e9, beat = t * 2 - floor(t * 2);
    float v[3] = { (float)sin(t * 2 * M_PI * 0.5), (float)(t / 4 - floor(t / 4)), beat < 0.05 ? 1.0f : 0.0f };
    for (int i = 0; i < 3; i++) siberia_cv_write(k, idx[i], v[i], next);
    next += 10000000ull;
    sleep_until(next);
  }
  siberia_cv_bank_destroy(k);
  return 0;
}

static int watch(const char *name, double secs) {
  siberia_cv_reader *r = NULL;
  int s = SIBERIA_ERR_NOT_FOUND;
  for (int i = 0; i < 100 && (s = siberia_cv_connect(name, &r)); i++) usleep(20000);
  if (s) { fprintf(stderr, "%s\n", siberia_status_text(s)); return 2; }
  siberia_cv_bank_info bank;
  siberia_cv_reader_bank(r, &bank);
  printf("%s: project \"%s\"%s%s%s%s\n", bank.name, bank.project, bank.tag[0] ? " tag \"" : "", bank.tag, bank.tag[0] ? "\"" : "", bank.ready ? "" : " (loading)");
  siberia_cv_info info[SIBERIA_CV_MAX];
  uint32_t gen = 0;
  int n = siberia_cv_catalogue(r, info, SIBERIA_CV_MAX, &gen);
  for (int i = 0; i < n; i++) {
    printf("  [%d] %-24s %-20s %-12s %s %s%s\n", info[i].index, info[i].key, info[i].label, info[i].group, info[i].range ? "-1..1" : " 0..1", kinds[info[i].kind], info[i].shared ? "" : " (hidden)");
    siberia_cv_want(r, info[i].index, 1);
  }
  uint32_t last[SIBERIA_CV_MAX] = { 0 }, edges0[SIBERIA_CV_MAX] = { 0 };
  long updates[SIBERIA_CV_MAX] = { 0 };
  siberia_cv_sample now;
  for (int i = 0; i < n; i++) if (siberia_cv_read(r, info[i].index, 0, &now) >= 0) { last[info[i].index] = now.sequence; edges0[info[i].index] = now.edges; }
  uint64_t start = siberia_now_ns(), end = start + (uint64_t)(secs * 1e9), report = start + 1000000000ull;
  while (secs <= 0 || siberia_now_ns() < end) {
    if (siberia_cv_generation(r) != gen) {
      n = siberia_cv_catalogue(r, info, SIBERIA_CV_MAX, &gen);
      if (n < 0) break;
      printf("catalogue changed: %d CVs\n", n);
    }
    for (int i = 0; i < n; i++) {
      int x = info[i].index, got = siberia_cv_read(r, x, last[x], &now);
      if (got == SIBERIA_CLOSED) { puts("closed"); goto done; }
      if (got == SIBERIA_OK) { updates[x] += (long)(now.sequence - last[x]); last[x] = now.sequence; }
    }
    if (siberia_now_ns() >= report) {
      for (int i = 0; i < n; i++) {
        int x = info[i].index;
        if (siberia_cv_read(r, x, 0, &now) < 0) continue;
        printf("  %-20s %+.3f  %3ld/s  edges %u\n", info[i].label, now.value, updates[x], now.edges - edges0[x]);
        updates[x] = 0;
        edges0[x] = now.edges;
      }
      fflush(stdout);
      report += 1000000000ull;
    }
    usleep(1000);
  }
done:
  siberia_cv_close(r);
  return 0;
}

int main(int argc, char **argv) {
  setvbuf(stdout, NULL, _IOLBF, 0);
  if (argc >= 2 && !strcmp(argv[1], "list")) return list();
  if (argc >= 3 && !strcmp(argv[1], "pub")) return pub(argv[2], argc > 3 ? atof(argv[3]) : 0, argc > 4 ? argv[4] : NULL);
  if (argc >= 3 && !strcmp(argv[1], "watch")) return watch(argv[2], argc > 3 ? atof(argv[3]) : 0);
  fprintf(stderr, "usage: cv list | cv pub <bank> [secs] [project] | cv watch <bank> [secs]\n");
  return 1;
}
