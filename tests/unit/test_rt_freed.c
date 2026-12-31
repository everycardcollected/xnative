// exec_rt_freed.h: which structures the title's frees reach. XN_RF_PLANT=1, 2: planted faults, the test must then fail.
#include "../../src/exec/exec_rt_freed.h"
#include <stdio.h>
#define CHECK(x) do { if (!(x)) { printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #x); return 1; } } while (0)
static uint64_t rnd(uint64_t *s) { *s ^= *s << 13; *s ^= *s >> 7; *s ^= *s << 17; return *s; }

// Random life: structures are built and freed at 512 places, in the order of the title's clock; the encoder runs behind. Each place holds a
// serial number. A model that knows everything says which serial each note meant.
enum { P = 512, STEPS = 200000 };
typedef struct { uint64_t va, serial; } Build;
static void *noter(void *q) { for (uint32_t i = 0; i < 20000; i++) execRtFreedNote(q, 0x1000u + i, 0); return NULL; }

int main(void) {
  ExecRtFreedQ q = {.mu = PTHREAD_MUTEX_INITIALIZER};
  // Order of notes and builds.
  uint64_t born = execRtFreedBorn(&q);
  execRtFreedNote(&q, 0x10000, 0);
  CHECK(execRtFreedApplies(1, born));
  CHECK(!execRtFreedApplies(1, execRtFreedBorn(&q)));
  uint32_t n = 0;
  ExecRtFreedNote *a = execRtFreedTake(&q, &n), *p = NULL;
  CHECK(n == 1 && a[0].va == 0x10000 && a[0].seq == 1);
  free(a);
  a = execRtFreedTake(&q, &n);
  CHECK(n == 0);
  free(a);
  // Pages: edges, overlaps, the latest note wins, notes of one address are left out.
  const ExecRtFreedNote r[] = {{0x30000, 0x20000, 5}, {0x40000, 0x10000, 9}, {0x100000, 1, 3}, {0x777, 0, 11}, {0x11ff00, 0x200, 4}};
  uint32_t np = execRtFreedPages(r, 5, &p);
  CHECK(np == 5);
  CHECK(!execRtFreedSeqAt(p, np, 0x2ffff) && execRtFreedSeqAt(p, np, 0x30000) == 5 && execRtFreedSeqAt(p, np, 0x3ff00) == 5);
  CHECK(execRtFreedSeqAt(p, np, 0x40000) == 9 && execRtFreedSeqAt(p, np, 0x4ffff) == 9 && !execRtFreedSeqAt(p, np, 0x50000));
  CHECK(execRtFreedSeqAt(p, np, 0x10ff00) == 3 && execRtFreedSeqAt(p, np, 0x110000) == 4 && execRtFreedSeqAt(p, np, 0x120000) == 4 && !execRtFreedSeqAt(p, np, 0x777));
  free(p);
  CHECK(execRtFreedPages(r + 3, 1, &p) == 0 && !p);
  // Nothing goes while a scene named it lately, or when the clock looks odd.
  CHECK(!execRtFreedMayDrop(1000, 1000) && !execRtFreedMayDrop(1000, 1000 - EXEC_RT_FREED_IDLE + 1) && execRtFreedMayDrop(1000, 1000 - EXEC_RT_FREED_IDLE) && !execRtFreedMayDrop(5, 9));

  // The random life.
  static uint64_t title[P], live[P], liveBorn[P], told[P], serial, seed = 88172645463325252ull;
  static Build fifo[1 << 16];
  uint32_t head = 0, tail = 0;
  uint64_t dropped = 0, wrong = 0, missed = 0, frees = 0;
  for (uint32_t s = 0; s < STEPS; s++) {
    const uint32_t k = (uint32_t)(rnd(&seed) % P), what = (uint32_t)(rnd(&seed) % 8);
    if (what < 3 && !title[k]) {   // the title records a build; it is encoded later
      title[k] = ++serial;
      fifo[tail++ & 0xffff] = (Build){k, serial};
    } else if (what < 5 && title[k]) {   // it frees one, sometimes with its whole page (four places a page)
      frees++;
      if (rnd(&seed) & 1) { execRtFreedNote(&q, 0x100000 + k * 0x4000ull, 0); told[k] = title[k]; title[k] = 0; }
      else { const uint32_t b = k & ~3u; execRtFreedNote(&q, 0x100000 + b * 0x4000ull, 0x10000); for (uint32_t i = 0; i < 4; i++) if (title[b + i]) told[b + i] = title[b + i], title[b + i] = 0; }
    } else if (what < 7) {   // the encoder catches up a little
      for (uint32_t i = 0; i < 3 && head != tail; i++) {
        const Build b = fifo[head++ & 0xffff];
        live[b.va] = b.serial; liveBorn[b.va] = execRtFreedBorn(&q);
      }
    } else if (!(rnd(&seed) % 16)) {   // and reads the notes
      ExecRtFreedNote *t = execRtFreedTake(&q, &n);
      np = execRtFreedPages(t, n, &p);
      for (uint32_t i = 0; i < P; i++) {
        if (!live[i]) continue;
        const uint64_t va = 0x100000 + i * 0x4000ull;
        uint64_t seq = execRtFreedSeqAt(p, np, va);
        for (uint32_t j = 0; j < n; j++) if (!t[j].bytes && t[j].va == va && t[j].seq > seq) seq = t[j].seq;
        const int hit = seq && execRtFreedApplies(seq, liveBorn[i]);
        if (hit) { dropped++; wrong += live[i] == title[i]; live[i] = 0; }   // the title still has it: a gap in the picture
        else missed += told[i] == live[i];                                   // freed before it was encoded: kept too long, allowed
      }
      free(t); free(p); p = NULL;
    }
  }
  printf("random life: %llu frees, %llu dropped, %llu wrongly, %llu kept too long\n", (unsigned long long)frees, (unsigned long long)dropped, (unsigned long long)wrong, (unsigned long long)missed);
  CHECK(wrong == 0 && dropped > 1000);

  // Many threads: no note is lost, every number is given once.
  free(execRtFreedTake(&q, &n));
  const uint64_t before = execRtFreedBorn(&q);
  pthread_t t[4];
  for (int i = 0; i < 4; i++) pthread_create(&t[i], NULL, noter, &q);
  for (int i = 0; i < 4; i++) pthread_join(t[i], NULL);
  a = execRtFreedTake(&q, &n);
  CHECK(n == 80000 && !q.lost && execRtFreedBorn(&q) == before + 80000);
  for (uint32_t i = 0; i < n; i++) CHECK(a[i].seq == before + 1 + i);
  free(a);
  // Full: counted, not written past the end.
  for (uint32_t i = 0; i < EXEC_RT_FREED_MOST + 10u; i++) execRtFreedNote(&q, i, 0);
  CHECK(q.n == EXEC_RT_FREED_MOST && q.lost == 10);
  free(execRtFreedTake(&q, &n));
  puts("PASS test_rt_freed");
  return 0;
}
