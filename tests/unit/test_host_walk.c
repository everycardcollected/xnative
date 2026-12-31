// src/app/xn_host_walk.h: a chain of frames is followed, and one that leads into memory that is not there ends the walk, not the process.
#include "xn_host_walk.h"
#include <stdio.h>
#include <sys/mman.h>
#include <unistd.h>

static int fails;
static void check(int ok, const char *what) { printf("%s %s\n", ok ? "PASS" : "FAIL", what); fails += !ok; }

int main(void) {
  const size_t pg = (size_t)getpagesize();
  uint8_t *m = mmap(NULL, 3 * pg, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
  if (m == MAP_FAILED) return 2;
  const uint64_t at = (uint64_t)(uintptr_t)m;
  uint64_t *a = (uint64_t *)m, *b = a + 8, *c = a + 16, ret[6];
  a[0] = at + 64; a[1] = 0xab00000000001111ull;   // the top bits are a signature
  b[0] = at + 128; b[1] = 0x2222;
  c[0] = 0; c[1] = 0x3333;
  check(xnHostWalk(at, ret, 6) == 3 && ret[0] == 0x1111 && ret[1] == 0x2222 && ret[2] == 0x3333, "three frames, the signature taken off");
  check(xnHostWalk(at, ret, 2) == 2, "no more than asked for");
  c[0] = at + 64;
  check(xnHostWalk(at, ret, 6) == 3, "a way down ends it");
  c[0] = at + 0x200000;
  check(xnHostWalk(at, ret, 6) == 3, "a jump of more than 1 MiB ends it");
  check(xnHostWalk(at + 4, ret, 6) == 0 && xnHostWalk(0, ret, 6) == 0 && xnHostWalk(4096, ret, 6) == 0, "no frame there at all");
  c[0] = at + pg + 64;
  munmap(m + pg, pg);
  check(xnHostWalk(at, ret, 6) == 3, "the next frame's memory is gone");
  check(xnHostWalk(at + pg, ret, 6) == 0, "the first frame's memory is gone");
  mprotect(m + 2 * pg, pg, PROT_NONE);
  c[0] = at + 2 * pg + 64;
  check(xnHostWalk(at, ret, 6) == 3, "the next frame is a guard page");
  uint64_t *e = (uint64_t *)(m + pg - 8);
  e[0] = 0;
  check(xnHostWalk((uint64_t)(uintptr_t)e, ret, 6) == 0, "a frame that ends behind the memory");
  printf("test_host_walk: %d failed\n", fails);
  return fails != 0;
}
