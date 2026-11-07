// Siberia CV tests. Runs as several real processes, so crashes and races are the real thing.
//   test_cv                everything
//   test_cv stress         only the stress test; any torn catalogue or bad value fails
//   test_cv expect-tears   stress test on the broken build; it must find torn catalogues
#include "siberia_cv.h"
#include <mach/mach.h>
#include <math.h>
#include <pthread.h>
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
#define FEQ(a, b) do { double x = (a), y = (b); checks++; if (fabs(x - y) > 1e-6) { failures++; printf("  FAILED %s:%d: %s is %g, expected %g\n", __FILE__, __LINE__, #a, x, y); } } while (0)
#define STREQ(a, b) do { checks++; if (strcmp((a), (b))) { failures++; printf("  FAILED %s:%d: %s is \"%s\", expected \"%s\"\n", __FILE__, __LINE__, #a, (a), (b)); } } while (0)

static char *unique(void) { static char n[64]; static int c; snprintf(n, sizeof n, "cv test %d.%d", getpid(), c++); return n; }
static void wait_ms(int ms) { usleep((useconds_t)ms * 1000); }

static siberia_cv_info cv(const char *key, const char *label, int range, int kind) {
  siberia_cv_info i; memset(&i, 0, sizeof i);
  snprintf(i.key, sizeof i.key, "%s", key); snprintf(i.label, sizeof i.label, "%s", label);
  snprintf(i.group, sizeof i.group, "Audio In 1"); snprintf(i.group_type, sizeof i.group_type, "audioin");
  i.range = (uint8_t)range; i.kind = (uint8_t)kind; i.shared = 1; i.rate_milli = 60000;
  return i;
}

static pid_t spawn_child(const char *role, const char *name, const char *arg, int *out) {
  int fds[2]; pipe(fds);
  posix_spawn_file_actions_t fa; posix_spawn_file_actions_init(&fa); posix_spawn_file_actions_adddup2(&fa, fds[1], 1); posix_spawn_file_actions_addclose(&fa, fds[0]);
  char *argv[] = { (char *)self, "child", (char *)role, (char *)name, (char *)arg, NULL };
  pid_t pid; posix_spawn(&pid, self, &fa, NULL, argv, environ);
  posix_spawn_file_actions_destroy(&fa); close(fds[1]); *out = fds[0];
  return pid;
}
static int read_line(int fd, char *buf, int size) { int n = 0; char c; while (n < size - 1 && read(fd, &c, 1) == 1 && c != '\n') buf[n++] = c; buf[n] = 0; return n; }

static int number_after(const char *s, char c) { const char *p = strchr(s, c); return p ? atoi(p + 1) : -1; }

static int child(const char *role, const char *name, const char *arg) {
  setvbuf(stdout, NULL, _IONBF, 0);
  if (!strcmp(role, "bank")) {
    siberia_cv_bank *k; if (siberia_cv_bank_create(name, &k)) return 2;
    siberia_cv_info i = cv("a", "A", 0, 0); siberia_cv_write(k, siberia_cv_add(k, &i), 0.5f, 1);
    puts("ready"); for (;;) pause();
  }
  siberia_cv_reader *r = NULL;
  for (int i = 0; i < 100 && siberia_cv_connect(name, &r); i++) wait_ms(20);
  if (!r) { puts("no-connect"); return 2; }
  if (!strcmp(role, "want")) { siberia_cv_want(r, 0, 1); puts("wanting"); for (;;) pause(); }
  // stress reader: every catalogue copy must be whole, and every value must match its sequence
  uint64_t end = siberia_now_ns() + (uint64_t)atoi(arg) * 1000000000ull;
  long reads = 0, torn = 0, bad = 0; uint32_t last = 0; siberia_cv_info info[4]; siberia_cv_bank_info bank; siberia_cv_sample s;
  while (siberia_now_ns() < end) {
    int n = siberia_cv_catalogue(r, info, 4, NULL);
    if (n < 0) break;
    for (int i = 0; i < n; i++) if (!strcmp(info[i].key, "tear")) {
      int l = number_after(info[i].label, 'L'), g = number_after(info[i].group, 'G'), t = number_after(info[i].group_type, 'T');
      torn += l != g || g != t;
    }
    siberia_cv_reader_bank(r, &bank);
    if (bank.project[0] == 'P') torn += number_after(bank.project, 'P') != number_after(bank.tag, 'Q');
    int x = siberia_cv_find(r, "fast");
    if (x >= 0 && siberia_cv_read(r, x, 0, &s) >= 0) {
      bad += s.value != (float)(s.sequence % 4096) / 4096.0f; // the value and its sequence came from one write
      bad += s.sequence < last; last = s.sequence;           // and sequences never go back
    }
    reads++;
  }
  printf("%ld %ld %ld %u\n", reads, torn, bad, last);
  siberia_cv_close(r);
  return 0;
}

static void test_arguments(void) {
  siberia_cv_bank *k; siberia_cv_reader *r; char longname[100]; memset(longname, 'a', 99); longname[99] = 0;
  EQ(siberia_cv_bank_create("", &k), SIBERIA_ERR_ARGUMENT);
  EQ(siberia_cv_bank_create(longname, &k), SIBERIA_ERR_ARGUMENT);
  EQ(siberia_cv_connect(unique(), &r), SIBERIA_ERR_NOT_FOUND);
  EQ(siberia_cv_bank_create(unique(), &k), SIBERIA_OK);
  siberia_cv_info i = cv("", "x", 0, 0); EQ(siberia_cv_add(k, &i), SIBERIA_ERR_ARGUMENT);
  i = cv("x", "x", 2, 0); EQ(siberia_cv_add(k, &i), SIBERIA_ERR_ARGUMENT);
  i = cv("x", "x", 0, 3); EQ(siberia_cv_add(k, &i), SIBERIA_ERR_ARGUMENT);
  i = cv("x", "x", 0, 0); memset(i.key, 'k', sizeof i.key); EQ(siberia_cv_add(k, &i), SIBERIA_ERR_ARGUMENT); // no terminator
  EQ(siberia_cv_remove(k, 0), SIBERIA_ERR_ARGUMENT);
  EQ(siberia_cv_bank_project(k, "", NULL, NULL), SIBERIA_ERR_ARGUMENT);
  siberia_cv_write(k, -1, 1, 0); siberia_cv_write(k, 9999, 1, 0); // ignored, not a crash
  siberia_cv_bank_destroy(k);
}

static void test_catalogue(void) {
  char *name = unique(); siberia_cv_bank *k; siberia_cv_reader *r; siberia_cv_info out[8]; siberia_cv_sample s; uint32_t g0, g1;
  EQ(siberia_cv_bank_create(name, &k), SIBERIA_OK);
  siberia_cv_info a = cv("audioin1.bass", "Bass", 0, 0), b = cv("audioin1.kick", "Kick", 0, 2), c = cv("scrolls1.lfo", "LFO", 1, 0);
  snprintf(c.group, sizeof c.group, "Scrolls 1"); snprintf(c.group_type, sizeof c.group_type, "scrolls");
  EQ(siberia_cv_add(k, &a), 0); EQ(siberia_cv_add(k, &b), 1); EQ(siberia_cv_add(k, &c), 2);
  EQ(siberia_cv_connect(name, &r), SIBERIA_OK);
  EQ(siberia_cv_catalogue(r, out, 8, &g0), 3);
  STREQ(out[0].key, "audioin1.bass"); STREQ(out[0].label, "Bass"); STREQ(out[0].group, "Audio In 1"); STREQ(out[0].group_type, "audioin");
  EQ(out[1].kind, SIBERIA_CV_TRIGGER); EQ(out[2].range, SIBERIA_CV_BIPOLAR); STREQ(out[2].group, "Scrolls 1"); EQ(out[2].index, 2); EQ(out[0].rate_milli, 60000);
  CHECK(!(g0 & 1)); EQ(siberia_cv_generation(r), g0);
  EQ(siberia_cv_find(r, "audioin1.kick"), 1); EQ(siberia_cv_find(r, "nope"), SIBERIA_ERR_NOT_FOUND);
  EQ(siberia_cv_catalogue(r, out, 1, NULL), 1); // a short buffer gets the first ones

  // Adding a CV again unchanged tells readers nothing.
  EQ(siberia_cv_add(k, &a), 0); EQ(siberia_cv_generation(r), g0);
  // Relabelling keeps the index; the generation tells readers.
  snprintf(a.label, sizeof a.label, "Low end"); EQ(siberia_cv_add(k, &a), 0);
  g1 = siberia_cv_generation(r); CHECK(g1 != g0);
  siberia_cv_catalogue(r, out, 8, NULL); STREQ(out[0].label, "Low end");

  // Unticked: still listed, so a reader can tell hidden from removed, but no values.
  siberia_cv_write(k, 0, 0.25f, 5);
  EQ(siberia_cv_read(r, 0, 0, &s), SIBERIA_OK);
  EQ(siberia_cv_set_shared(k, 0, 0), SIBERIA_OK);
  EQ(siberia_cv_catalogue(r, out, 8, NULL), 3); EQ(out[0].shared, 0); EQ(out[1].shared, 1);
  EQ(siberia_cv_read(r, 0, 0, &s), SIBERIA_ERR_NOT_FOUND); EQ(siberia_cv_find(r, "audioin1.bass"), 0);
  siberia_cv_set_shared(k, 0, 1); EQ(siberia_cv_read(r, 0, 0, &s), SIBERIA_OK); FEQ(s.value, 0.25);

  // Removed: gone from the catalogue, and its slot isn't reused while new ones are free.
  EQ(siberia_cv_remove(k, 1), SIBERIA_OK);
  EQ(siberia_cv_catalogue(r, out, 8, NULL), 2); STREQ(out[1].key, "scrolls1.lfo");
  EQ(siberia_cv_read(r, 1, 0, &s), SIBERIA_ERR_NOT_FOUND); EQ(siberia_cv_find(r, "audioin1.kick"), SIBERIA_ERR_NOT_FOUND);
  EQ(siberia_cv_add(k, &b), 3);
  EQ(siberia_cv_read(r, 3, 0, &s), SIBERIA_NO_NEW_FRAME); // never written, so nothing new

  // A full bank reuses removed slots, and their sequences keep rising.
  siberia_cv_info f;
  for (int i = 4; i < SIBERIA_CV_MAX; i++) { char key[16]; snprintf(key, sizeof key, "fill%d", i); f = cv(key, key, 0, 0); EQ(siberia_cv_add(k, &f), i); }
  f = cv("one more", "x", 0, 0); EQ(siberia_cv_add(k, &f), 1);
  f = cv("too many", "x", 0, 0); EQ(siberia_cv_add(k, &f), SIBERIA_ERR_FULL);
  siberia_cv_write(k, 0, 0.5f, 6); siberia_cv_read(r, 0, 0, &s); uint32_t before = s.sequence;
  siberia_cv_remove(k, 0); f = cv("reused", "x", 0, 0); EQ(siberia_cv_add(k, &f), 0);
  siberia_cv_read(r, 0, 0, &s); FEQ(s.value, 0); EQ(s.sequence, before); // starts at zero
  siberia_cv_write(k, 0, 0.5f, 7); siberia_cv_read(r, 0, 0, &s); EQ(s.sequence, before + 1);

  // Groups are reclaimed once nothing uses them.
  for (int i = 0; i < SIBERIA_CV_GROUPS_MAX + 10; i++) { f = cv("fill10", "x", 0, 0); snprintf(f.group, sizeof f.group, "Module %d", i); EQ(siberia_cv_add(k, &f), 10); }
  EQ(siberia_cv_find(r, "fill10"), 10);
  siberia_cv_close(r); siberia_cv_bank_destroy(k);
}

static void test_values(void) {
  char *name = unique(); siberia_cv_bank *k; siberia_cv_reader *r; siberia_cv_sample s, all[8];
  siberia_cv_bank_create(name, &k);
  siberia_cv_info u = cv("u", "U", 0, 0), bi = cv("b", "B", 1, 0), gate = cv("g", "G", 0, 1), trig = cv("t", "T", 0, 2);
  siberia_cv_add(k, &u); siberia_cv_add(k, &bi); siberia_cv_add(k, &gate); siberia_cv_add(k, &trig);
  siberia_cv_connect(name, &r);
  siberia_cv_write(k, 0, 0.75f, 1234);
  EQ(siberia_cv_read(r, 0, 0, &s), SIBERIA_OK); FEQ(s.value, 0.75); EQ(s.sequence, 1); EQ(s.time_ns, 1234);
  EQ(siberia_cv_read(r, 0, s.sequence, &s), SIBERIA_NO_NEW_FRAME); FEQ(s.value, 0.75); // still filled in
  // Clamped to the range, NaN included.
  siberia_cv_write(k, 0, -0.5f, 0); siberia_cv_read(r, 0, 0, &s); FEQ(s.value, 0);
  siberia_cv_write(k, 0, 2.0f, 0); siberia_cv_read(r, 0, 0, &s); FEQ(s.value, 1);
  siberia_cv_write(k, 0, NAN, 0); siberia_cv_read(r, 0, 0, &s); FEQ(s.value, 0);
  siberia_cv_write(k, 1, -3.0f, 0); siberia_cv_read(r, 1, 0, &s); FEQ(s.value, -1);
  siberia_cv_write(k, 1, -0.5f, 0); siberia_cv_read(r, 1, 0, &s); FEQ(s.value, -0.5);
  // A gate counts rising edges past 0.5; a continuous CV doesn't.
  float pattern[] = { 0, 1, 1, 0.2f, 0.6f, 0.4f, 0.5f };
  for (int i = 0; i < 7; i++) { siberia_cv_write(k, 2, pattern[i], 0); siberia_cv_write(k, 0, pattern[i], 0); }
  siberia_cv_read(r, 2, 0, &s); EQ(s.edges, 3);
  siberia_cv_read(r, 0, 0, &s); EQ(s.edges, 0);
  // A trigger's edge is seen even with no value written, and counts as something new.
  siberia_cv_read(r, 3, 0, &s); uint32_t seq = s.sequence;
  siberia_cv_edge(k, 3); siberia_cv_edge(k, 3);
  EQ(siberia_cv_read(r, 3, seq, &s), SIBERIA_OK); EQ(s.edges, 2);
  float many[2] = { 0.1f, 0.2f }; siberia_cv_write_many(k, 0, many, 2, 9);
  EQ(siberia_cv_read_all(r, all, 8), 4); FEQ(all[0].value, 0.1); FEQ(all[1].value, 0.2); EQ(all[1].time_ns, 9); EQ(all[2].edges, 3);
  siberia_cv_set_shared(k, 1, 0); siberia_cv_read_all(r, all, 8); EQ(all[1].sequence, 0); // unticked reads as zero
  EQ(siberia_cv_read_all(r, all, 2), 2);
  siberia_cv_close(r); siberia_cv_bank_destroy(k);
}

static int listed(const char *name, siberia_cv_bank_info *out) {
  siberia_cv_bank_info list[64]; int n = siberia_cv_list(list, 64), found = 0;
  for (int i = 0; i < n; i++) if (!strcmp(list[i].name, name)) { found++; if (out) *out = list[i]; }
  return found;
}

static void test_projects(void) {
  char a[64], b[64], c[64], project[64], tag[SIBERIA_CV_LABEL_MAX + 1]; siberia_cv_bank *ka, *kb, *kc; siberia_cv_reader *r; siberia_cv_bank_info info;
  snprintf(a, sizeof a, "%s", unique()); snprintf(b, sizeof b, "%s", unique()); snprintf(c, sizeof c, "%s", unique()); snprintf(project, sizeof project, "Night set %d", getpid());
  EQ(siberia_cv_bank_create(a, &ka), SIBERIA_OK);
  EQ(listed(a, &info), 1); STREQ(info.project, a); STREQ(info.tag, ""); EQ(info.ready, 1); EQ(info.pid, getpid()); // an app with no projects is its own
  EQ(siberia_cv_bank_create(a, &kb), SIBERIA_ERR_NAME_TAKEN);
  EQ(siberia_cv_connect(a, &r), SIBERIA_OK);
  EQ(siberia_cv_bank_project(ka, project, NULL, tag), SIBERIA_OK); STREQ(tag, "");
  siberia_cv_reader_bank(r, &info); STREQ(info.name, a); STREQ(info.project, project); EQ(info.ready, 0);
  EQ(listed(a, &info), 1); STREQ(info.project, project); EQ(info.ready, 0);
  siberia_cv_bank_ready(ka);
  siberia_cv_reader_bank(r, &info); EQ(info.ready, 1); EQ(listed(a, &info), 1); EQ(info.ready, 1);
  // A second and third window with the same project are tagged.
  siberia_cv_bank_create(b, &kb); siberia_cv_bank_create(c, &kc);
  siberia_cv_bank_project(kb, project, NULL, tag); STREQ(tag, "2");
  siberia_cv_bank_project(kc, project, "", tag); STREQ(tag, "3");
  EQ(listed(b, &info), 1); STREQ(info.tag, "2");
  // A tag the user gave is kept, and frees its number.
  siberia_cv_bank_project(kb, project, "Left wall", tag); STREQ(tag, "Left wall");
  // Once the first window closes, its untagged place is free again.
  siberia_cv_close(r); siberia_cv_bank_destroy(ka);
  siberia_cv_bank_create(a, &ka); siberia_cv_bank_project(ka, project, NULL, tag); STREQ(tag, "");
  siberia_cv_bank_project(kc, "Other", NULL, tag); STREQ(tag, ""); // a different project needs no tag
  siberia_cv_bank_destroy(ka); siberia_cv_bank_destroy(kb); siberia_cv_bank_destroy(kc);
  EQ(listed(a, NULL), 0); EQ(listed(b, NULL), 0);
}

static void test_demand(void) {
  char *name = unique(); siberia_cv_bank *k; siberia_cv_reader *r1, *r2;
  siberia_cv_bank_create(name, &k);
  siberia_cv_info a = cv("a", "A", 0, 0), b = cv("b", "B", 0, 0); siberia_cv_add(k, &a); siberia_cv_add(k, &b);
  EQ(siberia_cv_readers(k), 0); EQ(siberia_cv_wanted(k, 0), 0);
  siberia_cv_connect(name, &r1); siberia_cv_connect(name, &r2);
  EQ(siberia_cv_readers(k), 2);
  siberia_cv_want(r1, 1, 1); EQ(siberia_cv_wanted(k, 1), 1); EQ(siberia_cv_wanted(k, 0), 0);
  siberia_cv_want(r2, 1, 1); siberia_cv_want(r1, 1, 0); EQ(siberia_cv_wanted(k, 1), 1);
  siberia_cv_close(r2);
  for (int i = 0; i < 200 && siberia_cv_wanted(k, 1); i++) wait_ms(5);
  EQ(siberia_cv_wanted(k, 1), 0); EQ(siberia_cv_readers(k), 1); // a closed reader stops wanting
  // A removed CV drops out of a reader's wants once it next reads the catalogue.
  siberia_cv_want(r1, 0, 1); siberia_cv_remove(k, 0); siberia_cv_info out[4]; siberia_cv_catalogue(r1, out, 4, NULL);
  EQ(siberia_cv_wanted(k, 0), 0);
  siberia_cv_close(r1); siberia_cv_bank_destroy(k);
}

static void test_full(void) {
  char *name = unique(); siberia_cv_bank *k; siberia_cv_reader *r[SIBERIA_CV_READERS_MAX + 1];
  siberia_cv_bank_create(name, &k);
  for (int i = 0; i < SIBERIA_CV_READERS_MAX; i++) EQ(siberia_cv_connect(name, &r[i]), SIBERIA_OK);
  EQ(siberia_cv_connect(name, &r[SIBERIA_CV_READERS_MAX]), SIBERIA_ERR_FULL);
  siberia_cv_close(r[0]);
  int got = SIBERIA_ERR_FULL; for (int i = 0; i < 100 && got == SIBERIA_ERR_FULL; i++) { wait_ms(5); got = siberia_cv_connect(name, &r[0]); }
  EQ(got, SIBERIA_OK);
  for (int i = 0; i < SIBERIA_CV_READERS_MAX; i++) siberia_cv_close(r[i]);
  siberia_cv_bank_destroy(k);
}

static void test_reader_crash(void) {
  char *name = unique(), line[64]; siberia_cv_bank *k; int fd;
  siberia_cv_bank_create(name, &k); siberia_cv_info a = cv("a", "A", 0, 0); siberia_cv_add(k, &a);
  pid_t c = spawn_child("want", name, "0", &fd);
  read_line(fd, line, sizeof line); STREQ(line, "wanting");
  EQ(siberia_cv_wanted(k, 0), 1); EQ(siberia_cv_readers(k), 1);
  kill(c, SIGKILL); waitpid(c, NULL, 0); close(fd);
  for (int i = 0; i < 200 && siberia_cv_readers(k); i++) wait_ms(5);
  EQ(siberia_cv_readers(k), 0); EQ(siberia_cv_wanted(k, 0), 0);
  siberia_cv_bank_destroy(k);
}

static void test_publisher_crash(void) {
  char *name = unique(), line[64]; int fd; siberia_cv_reader *r; siberia_cv_sample s; siberia_cv_bank *k;
  pid_t c = spawn_child("bank", name, "0", &fd);
  read_line(fd, line, sizeof line); STREQ(line, "ready");
  EQ(siberia_cv_connect(name, &r), SIBERIA_OK);
  EQ(siberia_cv_read(r, 0, 0, &s), SIBERIA_OK); FEQ(s.value, 0.5);
  kill(c, SIGKILL); waitpid(c, NULL, 0); close(fd);
  int got = SIBERIA_OK; for (int i = 0; i < 200 && got != SIBERIA_CLOSED; i++) { wait_ms(5); got = siberia_cv_read(r, 0, 0, &s); }
  EQ(got, SIBERIA_CLOSED); // a reader finds out
  siberia_cv_info out[2]; EQ(siberia_cv_catalogue(r, out, 2, NULL), SIBERIA_CLOSED);
  siberia_cv_close(r);
  EQ(listed(name, NULL), 0); // a dead bank isn't listed
  EQ(siberia_cv_bank_create(name, &k), SIBERIA_OK); // and its name can be taken over
  siberia_cv_bank_destroy(k);
}

static void test_graceful_close(void) {
  char *name = unique(); siberia_cv_bank *k; siberia_cv_reader *r; siberia_cv_sample s, all[2];
  siberia_cv_bank_create(name, &k); siberia_cv_info a = cv("a", "A", 0, 0); siberia_cv_add(k, &a);
  siberia_cv_connect(name, &r);
  siberia_cv_bank_destroy(k);
  EQ(siberia_cv_read(r, 0, 0, &s), SIBERIA_CLOSED); EQ(siberia_cv_read_all(r, all, 2), SIBERIA_CLOSED);
  siberia_cv_close(r);
  EQ(siberia_cv_connect(name, &r), SIBERIA_ERR_NOT_FOUND);
}

static void test_leaks(void) { // connecting repeatedly must not eat Mach ports
  char *name = unique(); siberia_cv_bank *k; siberia_cv_reader *r; mach_port_name_array_t names; mach_port_type_array_t types; mach_msg_type_number_t a, b, c, d;
  siberia_cv_bank_create(name, &k);
  siberia_cv_connect(name, &r); siberia_cv_close(r); wait_ms(30);
  mach_port_names(mach_task_self(), &names, &a, &types, &c);
  vm_deallocate(mach_task_self(), (vm_address_t)names, a * sizeof *names); vm_deallocate(mach_task_self(), (vm_address_t)types, c * sizeof *types);
  for (int i = 0; i < 50; i++) { int got = SIBERIA_ERR_FULL; while (got == SIBERIA_ERR_FULL) got = siberia_cv_connect(name, &r); EQ(got, SIBERIA_OK); siberia_cv_close(r); }
  wait_ms(50);
  mach_port_names(mach_task_self(), &names, &b, &types, &d);
  vm_deallocate(mach_task_self(), (vm_address_t)names, b * sizeof *names); vm_deallocate(mach_task_self(), (vm_address_t)types, d * sizeof *types);
  CHECK(b <= a + 5);
  if (b > a + 5) printf("  ports grew from %u to %u\n", a, b);
  siberia_cv_bank_destroy(k);
}

static void test_no_system_calls(void) { // the claim that a value costs no kernel work
  char *name = unique(); siberia_cv_bank *k; siberia_cv_reader *r; siberia_cv_sample s, all[4];
  siberia_cv_bank_create(name, &k); siberia_cv_info a = cv("a", "A", 0, 1); siberia_cv_add(k, &a); siberia_cv_connect(name, &r);
  task_events_info_data_t x, y; mach_msg_type_number_t n = TASK_EVENTS_INFO_COUNT; enum { VALUES = 100000 };
  task_info(mach_task_self(), TASK_EVENTS_INFO, (task_info_t)&x, &n);
  for (int i = 0; i < VALUES; i++) {
    siberia_cv_write(k, 0, (float)(i & 1), 0); siberia_cv_wanted(k, 0);
    siberia_cv_generation(r); siberia_cv_read(r, 0, 0, &s); siberia_cv_read_all(r, all, 4);
  }
  n = TASK_EVENTS_INFO_COUNT; task_info(mach_task_self(), TASK_EVENTS_INFO, (task_info_t)&y, &n);
  int calls = (y.syscalls_mach - x.syscalls_mach) + (y.syscalls_unix - x.syscalls_unix);
  printf("  %d writes and reads made %d system calls\n", VALUES, calls);
  CHECK(calls < 50);
  siberia_cv_close(r); siberia_cv_bank_destroy(k);
}

// The stress test: one thread relabels a CV and the project as fast as it can, another writes a
// value as fast as it can, and three reader processes check every copy they make.
static siberia_cv_bank *stress_bank;
static _Atomic int stress_stop;
static int fast_index;
static long fast_writes;
static void *writer(void *arg) {
  (void)arg;
  for (uint32_t seq = 1; !atomic_load(&stress_stop); seq++) { siberia_cv_write(stress_bank, fast_index, (float)(seq % 4096) / 4096.0f, seq); fast_writes++; }
  return NULL;
}

static void stress(int seconds, long *reads, long *torn, long *bad, long *edits) {
  char *name = unique(), secs[8]; enum { READERS = 3 }; int fds[READERS]; pid_t pids[READERS]; pthread_t w;
  snprintf(secs, sizeof secs, "%d", seconds);
  siberia_cv_bank_create(name, &stress_bank);
  siberia_cv_info fast = cv("fast", "Fast", 0, 0); fast_index = siberia_cv_add(stress_bank, &fast);
  siberia_cv_info tear = cv("tear", "L0", 0, 0); snprintf(tear.group, sizeof tear.group, "G0"); snprintf(tear.group_type, sizeof tear.group_type, "T0");
  siberia_cv_add(stress_bank, &tear);
  for (int i = 0; i < READERS; i++) pids[i] = spawn_child("reader", name, secs, &fds[i]);
  atomic_store(&stress_stop, 0); fast_writes = 0;
  pthread_create(&w, NULL, writer, NULL);
  uint64_t end = siberia_now_ns() + (uint64_t)(seconds + 1) * 1000000000ull; *edits = 0;
  for (int n = 1; siberia_now_ns() < end; n++) {
    snprintf(tear.label, sizeof tear.label, "L%d", n); snprintf(tear.group, sizeof tear.group, "G%d", n); snprintf(tear.group_type, sizeof tear.group_type, "T%d", n);
    siberia_cv_add(stress_bank, &tear);
    if (n % 8 == 0) { char p[32], t[32]; snprintf(p, sizeof p, "P%d", n); snprintf(t, sizeof t, "Q%d", n); siberia_cv_bank_project(stress_bank, p, t, NULL); }
    ++*edits;
  }
  atomic_store(&stress_stop, 1); pthread_join(w, NULL);
  *reads = *torn = *bad = 0; char line[96];
  for (int i = 0; i < READERS; i++) {
    long a = 0, b = 0, c = 0; read_line(fds[i], line, sizeof line); sscanf(line, "%ld %ld %ld", &a, &b, &c);
    *reads += a; *torn += b; *bad += c; waitpid(pids[i], NULL, 0); close(fds[i]);
  }
  siberia_cv_bank_destroy(stress_bank);
}

int main(int argc, char **argv) {
  self = argv[0];
  if (argc >= 5 && !strcmp(argv[1], "child")) return child(argv[2], argv[3], argv[4]);
  const char *mode = argc > 1 ? argv[1] : "all";
  if (!strcmp(mode, "all")) {
#define RUN(t) do { printf("%s\n", #t); t(); } while (0)
    RUN(test_arguments); RUN(test_catalogue); RUN(test_values); RUN(test_projects); RUN(test_demand); RUN(test_full);
    RUN(test_reader_crash); RUN(test_publisher_crash); RUN(test_graceful_close); RUN(test_leaks); RUN(test_no_system_calls);
  }
  long reads, torn, bad, edits;
  stress(3, &reads, &torn, &bad, &edits);
  printf("stress: %ld catalogue edits and %ld value writes, %ld reads across 3 processes, %ld torn, %ld bad values\n", edits, fast_writes, reads, torn, bad);
  if (!strcmp(mode, "expect-tears")) { if (torn > 0 && reads > 0) { puts("OK: the stress test catches the broken build"); return 0; } puts("FAILED: the broken build produced no torn catalogues, so this test proves nothing"); return 1; }
  CHECK(reads > 1000); CHECK(edits > 1000); EQ(torn, 0); EQ(bad, 0);
  printf("%d checks, %d failed\n", checks, failures);
  return failures ? 1 : 0;
}
