// SIB-35: the video subscriber must not trust slot_count in the publisher-writable control block.
// Includes siberia.c so the test can reach the control block the way a hostile publisher could.
#include "../src/siberia.c"

static int failures;
#define CHECK(c) do { if (!(c)) { failures++; printf("  FAILED %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

int main(void) {
  char name[64];
  snprintf(name, sizeof name, "slotcount %d", getpid());
  siberia_format fmt = { 64, 64, 'BGRA', 4, 0 };
  siberia_publisher *p;
  siberia_subscriber *s = NULL;

  // 1. A control block that already holds a bad slot_count at connect time is refused.
  CHECK(siberia_publisher_create(name, &fmt, 2, &p) == SIBERIA_OK);
  uint32_t good = p->ctl->slot_count;
  p->ctl->slot_count = 1000;
  CHECK(siberia_subscriber_connect(name, &s) == SIBERIA_ERR_VERSION);
  CHECK(s == NULL);
  p->ctl->slot_count = MAX_SLOTS + 1;
  CHECK(siberia_subscriber_connect(name, &s) == SIBERIA_ERR_VERSION);
  p->ctl->slot_count = good;

  // 2. A value rewritten after connect does not widen the subscriber's bounds.
  CHECK(siberia_subscriber_connect(name, &s) == SIBERIA_OK);
  if (s) {
    siberia_frame f;
    CHECK(siberia_subscriber_slot_count(s) == (int)good);
    p->ctl->slot_count = 1000;
    CHECK(siberia_subscriber_slot_count(s) == (int)good);
    CHECK(siberia_subscriber_surface(s, 100) == NULL);
    CHECK(siberia_subscriber_surface(s, (int)good - 1) != NULL);
    // forge "latest" naming a slot past the cached count
    atomic_store(&p->ctl->latest, ((uint64_t)5 << SLOT_BITS) | 100);
    CHECK(siberia_subscriber_acquire(s, &f) == SIBERIA_ERR_SYSTEM);
    siberia_subscriber_close(s);
  }
  p->ctl->slot_count = good;
  siberia_publisher_destroy(p);
  printf(failures ? "slot_count: %d failures\n" : "slot_count: ok\n", failures);
  return failures != 0;
}
