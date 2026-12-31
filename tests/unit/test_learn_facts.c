// test_learn_facts.c: XNATIVE_LEARN_FACTS, the list a computer learns from its own games (src/exec/exec_native_bind.c). 1. every line of the built-in list, read and written again, is the
// same line. 2. samples only take facts away, also after a restart. 3. the file is replaced whole, and only when something changed. CPU only. --fault 1..4 must each end with 1.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "exec_native_bind.h"
#include "mem.h"
enum { PAGES = 2 };
struct Mem { _Alignas(16) uint8_t page[PAGES][MEM_PAGE]; uint64_t win[1024]; } mem;
uint32_t memGpuPageAt(Mem *m, uint64_t va) { (void)m; return va >= MEM_LO && va < MEM_LO + PAGES * (uint64_t)MEM_PAGE ? (uint32_t)((va - MEM_LO) / MEM_PAGE) : MEM_NONE; }
const void *memPagePinRead(Mem *m, uint32_t p, uint32_t off, uint32_t bytes) { (void)off; (void)bytes; return m->page[p]; }
void memPageUnpin(Mem *m, uint32_t p) { (void)m; (void)p; }
const uint64_t *memGpuWindowTableHost(Mem *m) { return m->win; }


static int g_bad, g_n, fault;
#define OK(x) do { g_n++; if (!(x)) { g_bad++; if (g_bad < 9) printf("line %d: %s\n", __LINE__, #x); } } while (0)
static char P[1024];
static int get(const char *path, uint64_t want, VariantProof *p, uint64_t *seen) {
  FILE *f = fopen(path, "r"); char l[8192]; uint64_t k; uint32_t n; int hit = 0;
  while (f && fgets(l, sizeof l, f)) if (execNbFactParse(l, &k, &n, seen, p) && k == want) { hit = 1; break; }
  if (f) fclose(f);
  return hit;
}
// A shader may stand twice in the built-in list: above the mark for XNATIVE_HEAVY=1 and corrected behind it. A learned list has one line for each.
static int again(uint64_t k, uint32_t n, int restart) {
  static struct { uint64_t k; uint32_t n; } had[8192]; static uint32_t nhad;
  if (restart) nhad = 0;
  for (uint32_t i = 0; i < nhad; i++) if (had[i].k == k && had[i].n == n) return 1;
  if (nhad < 8192u) { had[nhad].k = k; had[nhad++].n = n; }
  return 0;
}
int main(int c, char **v) {
  if (c > 2 && !strcmp(v[1], "--fault")) fault = atoi(v[2]);
  const char *dir = getenv("TMPDIR"); snprintf(P, sizeof P, "%s/learn_test.%d.tsv", dir ? dir : "/tmp", (int)getpid());
  // 1. the built-in list as if a game had written it
  FILE *a = fopen("src/gfx/slot_facts.tsv", "r"), *b = fopen(P, "w"); char l[8192], m[8192]; uint32_t lines = 0;
  if (!a || !b) { printf("run it from the repo\n"); return 2; }
  while (fgets(l, sizeof l, a)) { uint64_t k, s; uint32_t n; VariantProof p; if (execNbFactParse(l, &k, &n, &s, &p) && strlen(l) > 600 && !again(k, n, !lines)) { fputs(l, b); lines++; } }
  fclose(a); fclose(b);
  OK(lines > 700);
  const uint32_t known = execNbLearnInto(P);
  OK(known == lines && g_xn_learn == 1u);
  struct stat s0, s1; stat(P, &s0); OK(execNbLearnSave()); stat(P, &s1); OK(s0.st_ino == s1.st_ino);   // nothing new: not written
  // 2. samples
  VariantProof q = {0}, r; uint64_t seen = 0;
  vproofSetBit(q.nonnull_mask, 1); vproofSetBit(q.float_view_mask, 1); vproofSetBit(q.nonnull_mask, 2); vproofSetBit(q.uint_view_mask, 2);
  vproofMergeTb(&q, 0xfffe, 3, 32, 5); vproofMergeTb(&q, V2_RAW_VIEW, 3, 64, 1); vproofMergeMinBuf(&q, 0, 0, 0, 256);
  OK(execNbLearnNote(0xabcdef, 4, &q)); OK(!execNbLearnNote(0xabcdef, 4, &q));   // the same again: nothing new
  OK(!execNbLearnNote(0, 0, &q)); OK(execNbLearnNote(0x77, 0, &q));              // no name; a shader without slots, by the hash of its code
  OK(execNbLearnSave()); stat(P, &s1); OK(s0.st_ino != s1.st_ino);
  OK(get(P, 0xabcdef, &r, &seen) && seen >= 1 && vproofBit(r.float_view_mask, 1) && vproofBit(r.uint_view_mask, 2) && vproofLookupTb(&r, 0xfffe, 3, 32) == 4 && vproofLookupTb(&r, V2_RAW_VIEW, 3, 64) == 0);
  OK(get(P, 0x77, &r, &seen));
  // the first lines are still what they were, byte for byte
  a = fopen("src/gfx/slot_facts.tsv", "r"); b = fopen(P, "r"); uint32_t same = 0, other = 0, line = 0; OK(fgets(m, sizeof m, b) && m[0] == '#');
  while (fgets(l, sizeof l, a)) {
    uint64_t k, s; uint32_t n; VariantProof p; if (!execNbFactParse(l, &k, &n, &s, &p) || strlen(l) <= 600 || again(k, n, !line++)) continue;
    if (!fgets(m, sizeof m, b)) break;
    if (fault == 1 && same == 5) m[40] ^= 1;
    if (!strcmp(l, m)) same++; else if (other++ < 3) printf("differs:\n%s%s", l, m);
  }
  fclose(a); fclose(b); OK(same == lines && !other);
  VariantProof w = q;   // slot 2 is bound as another kind, the buffer in another format, the texture without a slot as another kind, a shorter buffer
  if (fault != 2) { memset(w.uint_view_mask, 0, sizeof w.uint_view_mask); vproofSetBit(w.sint_view_mask, 2); }
  if (fault != 3) { w.tb_specs[0].mode = 6; w.tb_specs[1].mode = 2; }
  w.min_bufs[0].min_bytes = 64;
  OK(execNbLearnNote(0xabcdef, 4, &w));
  OK(!execNbLearnNote(0xabcdef, 4, &q));   // the first kind once more brings nothing back
  OK(execNbLearnSave()); OK(get(P, 0xabcdef, &r, &seen));
  if (fault == 4) vproofMergeMinBuf(&r, 5, 0, 0, 0), r.min_bufs[0].min_bytes = 256;
  OK(vproofBit(r.float_view_mask, 1) && !vproofBit(r.uint_view_mask, 2) && !vproofBit(r.sint_view_mask, 2) && vproofLookupTb(&r, 0xfffe, 3, 32) < 0 && vproofLookupTb(&r, V2_RAW_VIEW, 3, 64) < 0);
  OK(r.n_min_bufs == 1 && r.min_bufs[0].min_bytes == 64);
  // after a restart: what is read back from the file and meets the first kind again stays without the fact
  const VariantProof before = r; execNbProofIntersect(&r, &q);
  OK(vproofLookupTb(&r, 0xfffe, 3, 32) < 0 && vproofLookupTb(&r, V2_RAW_VIEW, 3, 64) < 0 && !vproofBit(r.uint_view_mask, 2) && r.min_bufs[0].min_bytes == before.min_bufs[0].min_bytes);
  unlink(P);
  printf("test_learn_facts: %u lines, %d checks, %d wrong\n", lines, g_n, g_bad); return g_bad ? 1 : 0;
}
