// A reader must not trust the shared header's count past SIBERIA_CV_MAX (SIB-34).
// Includes the source so the test can corrupt the block the way a bad publisher would.
#include "../src/siberia_cv.c"

static int failures;
#define CHECK(c) do { if (!(c)) { failures++; printf("  FAILED %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

int main(void) {
  char name[64]; snprintf(name, sizeof name, "cv count test %d", getpid());
  siberia_cv_bank *k; siberia_cv_reader *r;
  CHECK(siberia_cv_bank_create(name, &k) == SIBERIA_OK);
  siberia_cv_info u = { 0 }; strcpy(u.key, "u"); strcpy(u.label, "U");
  siberia_cv_add(k, &u);
  CHECK(siberia_cv_connect(name, &r) == SIBERIA_OK);
  atomic_store(&k->b->h.count, 0xFFFFFFF0u); /* hostile publisher */
  int cap = SIBERIA_CV_MAX * 4;
  siberia_cv_sample *all = calloc((size_t)cap, sizeof *all);
  CHECK(siberia_cv_read_all(r, all, cap) == SIBERIA_CV_MAX);
  CHECK(siberia_cv_find(r, "nope") < 0);
  free(all);
  siberia_cv_close(r); siberia_cv_bank_destroy(k);
  printf(failures ? "FAILED\n" : "ok\n");
  return failures != 0;
}
