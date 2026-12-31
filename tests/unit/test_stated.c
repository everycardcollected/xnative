// test_stated.c: src/gpuc/compile/stated.h on the CPU. 1 what a register is followed to; 2 every row against its line in src/gfx/form_facts.tsv, which is what the program checks before the form may run.
#include "stated.h"
#include <stdio.h>
#include <stdlib.h>
static int bad;
#define OK(x) do { if (!(x)) { bad++; printf("line %d: %s\n", __LINE__, #x); } } while (0)

static int lineSays(char *line, const StFact *f) {   // the line has this place, plain, with this size
  char want[32];
  snprintf(want, sizeof want, " t%u+%u:", f->word, f->off);
  const char *at = strstr(line, want);
  if (!at) return 0;
  char w[256] = ",";   // the facts of the place, each between commas
  size_t n = strcspn(at + strlen(want), " \n");
  if (n > sizeof w - 3) return 0;
  memcpy(w + 1, at + strlen(want), n), memcpy(w + 1 + n, ",", 2);
  char stride[32];
  snprintf(stride, sizeof stride, ",stride=%u,", f->bytes ? f->bytes : f->row);
  const char *fmt = f->bytes == 1u ? ",fmt=5,x," : f->bytes == 2u ? ",fmt=11,x," : f->bytes == 4u ? ",fmt=20|21|22,x," : f->bytes == 8u ? ",fmt=62,xy," : ",";
  return strstr(w, stride) && strstr(w, ",plain,") && strstr(w, fmt);
}
static int rowHolds(const StRow *r, const char *tsv) {
  char id[20], line[4096];
  snprintf(id, sizeof id, "%016llx ", (unsigned long long)r->guest);
  FILE *f = fopen(tsv, "r");
  int ok = 0;
  while (f && fgets(line, sizeof line, f)) if (!strncmp(line, id, 17)) { ok = 1; for (unsigned i = 0; i < r->n; i++) ok &= lineSays(line, &r->f[i]); }
  if (f) fclose(f);
  return ok;
}
int main(int argc, char **argv) {
  const char *tsv = argc > 1 ? argv[1] : "src/gfx/form_facts.tsv";
  const StRow *row = &kStated[0];
  uint32_t s[ST_REGS];
  for (unsigned r = 0; r < ST_REGS; r++) s[r] = ST_ANY;
  s[5] = ST_USER + 5u, s[6] = ST_ZERO;
  stLoad(s, 5, 224, 1, 8, 4);
  OK(stOf(row, s, 8) && stOf(row, s, 8)->bytes == 2u);
  OK(!stOf(row, s, 7) && !stOf(row, s, 9) && !stOf(row, s, 104));   // not four words of one description; past the end
  stLoad(s, 5, 160, 1, 20, 16);
  OK(stOf(row, s, 20) && stOf(row, s, 20)->off == 160u && stOf(row, s, 28) && stOf(row, s, 28)->off == 192u);
  // each of these must lose the fact
  uint32_t t[ST_REGS];
#define LOSES(change) do { memcpy(t, s, sizeof t); { change; } OK(!stOf(row, t, 8)); } while (0)
  LOSES(t[10] = ST_ANY);
  LOSES(t[11] = t[10]);
  LOSES(stLoad(t, 5, 224, 0, 8, 4));                          // an offset in a register, or a coherent load
  LOSES(stLoad(t, 5, 226, 1, 8, 4));
  LOSES(stLoad(t, 5, -32, 1, 8, 4));
  LOSES(stLoad(t, 5, 228, 1, 8, 4));                          // another place
  LOSES(t[6] = ST_ANY; stLoad(t, 5, 224, 1, 8, 4));           // the upper half of the address isn't 0
  LOSES(t[5] = ST_USER + 4u; stLoad(t, 5, 224, 1, 8, 4));     // the same place in another table
  LOSES(t[5] = stTable(5, 0); stLoad(t, 5, 224, 1, 8, 4));    // a table in a table
  // ways that meet: the same, not known yet, different
  OK(stMeet(s[8], s[8]) == s[8] && stMeet(ST_NEW, s[8]) == s[8] && stMeet(s[8], ST_NEW) == s[8]);
  OK(stMeet(s[8], s[9]) == ST_ANY && stMeet(ST_ANY, s[8]) == ST_ANY && stMeet(ST_ZERO, ST_USER) == ST_ANY);
  OK(stFind(row->hash, row->words) == row && !stFind(row->hash ^ 1u, row->words) && !stFind(row->hash, row->words + 1u));
  // rows and lines
  for (unsigned i = 0; i < sizeof kStated / sizeof *kStated; i++) {
    OK(rowHolds(&kStated[i], tsv));
    for (unsigned k = 0; k < kStated[i].n; k++) {   // planted: another size, another place, another stride must be noticed
      StRow p = kStated[i];
      p.f[k].bytes = p.f[k].bytes == 1u ? 2u : 1u;
      OK(!rowHolds(&p, tsv));
      p = kStated[i], p.f[k].off += 4u;
      OK(!rowHolds(&p, tsv));
      p = kStated[i];
      if (!p.f[k].bytes) { p.f[k].row += 4u; OK(!rowHolds(&p, tsv)); }
    }
  }
  printf(bad ? "test_stated: %d wrong\n" : "test_stated: all right\n", bad);
  return bad != 0;
}
