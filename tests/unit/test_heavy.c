// The table of xn_heavy.h: its rows are in order, ask only for passes of their own stage, and count only for exactly the program they were made for. With a folder of recorded code (HASH.<c|g>.bin) the real programs are
// looked up too, and again with one bit changed, one byte less and as another stage: planted faults that must find no row.
#include <stdio.h>
#include "xn_heavy.h"
#include "../../src/gpuc/compile/stated.h"
static int bad;
static char lines[65536];   // src/gfx/form_facts.tsv
// What is wrong with the second form of a row, or NULL: it may only rest on a line of form_facts.tsv and on facts the translator knows, and the general form must be able to run alone.
static const char *second(const XnHeavy *r) {
  if (r->forms & XN_HEAVY_FACTS) return "a form that rests on form_facts.tsv is the general form";
  if (!r->facts) return NULL;
  if (r->stage != SHADER_STAGE_COMPUTE || r->facts & ~(uint32_t)XN_HEAVY_FACTS) return "a pass in `facts` that doesn't rest on form_facts.tsv, or not a compute program";
  if (r->opts & (SHADER_OPT_ONE_LANE | SHADER_OPT_PROVEN | SHADER_OPT_ROUNDS)) return "a second form beside passes of the converter route";
  char id[20]; snprintf(id, sizeof id, "\n%016llx ", (unsigned long long)r->id);
  if (!strstr(lines, id)) return "a second form without a line in form_facts.tsv";
  int known = 0;
  for (unsigned i = 0; i < sizeof kStated / sizeof *kStated; i++) known |= kStated[i].guest == r->id;
  return known ? NULL : "a second form without its row in stated.h";
}
static void want(int ok, const char *what, uint64_t id) { if (!ok) { bad++; printf("FAIL %016llx: %s\n", (unsigned long long)id, what); } }
int main(int argc, char **argv) {
  const uint32_t compute = SHADER_OPT_ONE_LANE | SHADER_OPT_PLAIN_MUL | SHADER_OPT_FORMAT_TABLE | SHADER_OPT_PROVEN | SHADER_OPT_ROUNDS, forms = SHADER_FORM_RT_ONE_BY_ONE | SHADER_FORM_RT_ONLY_HIT | SHADER_FORM_ONCE | SHADER_FORM_OWN | SHADER_FORM_CUT | SHADER_FORM_TEXT | SHADER_FORM_CONST | SHADER_FORM_JOIN | SHADER_FORM_SLOTS | SHADER_FORM_FIRST | SHADER_FORM_VIEW | SHADER_FORM_RT_ALL | SHADER_FORM_RCP;
  int real = 0, two = 0;
  FILE *t = fopen("src/gfx/form_facts.tsv", "rb");
  if (t) { lines[fread(lines, 1, sizeof lines - 64u, t)] = 0; fclose(t); }
  XnHeavy fault = {0x4e0ef3bd6864cda7ull, 1, 4, SHADER_STAGE_COMPUTE, 1, 0, 0, "", "", SHADER_FORM_RT_STATED};   // planted faults of a second form
  want(!second(&fault), "a right second form is refused", fault.id);
  fault.forms = SHADER_FORM_RT_STATED; want(second(&fault) != NULL, "planted: the general form holds the pass", fault.id); fault.forms = 0;
  fault.facts |= SHADER_FORM_CUT; want(second(&fault) != NULL, "planted: a pass without facts", fault.id); fault.facts = SHADER_FORM_RT_STATED;
  fault.id = 0x3948da535bbb60e3ull; want(second(&fault) != NULL, "planted: no line in form_facts.tsv", fault.id);
  strcat(lines, "\n00000000000012ab t5+0:x\n"); fault.id = 0x12abull; want(second(&fault) != NULL, "planted: a line, but nothing in stated.h", fault.id);
  want(!xnHeavyFacts(&fault, 0) && xnHeavyFacts(&fault, SHADER_OPT_RT_NATIVE) == SHADER_FORM_RT_STATED && !xnHeavyFacts(NULL, SHADER_OPT_RT_NATIVE), "a second form belongs to our own text of ray shaders", 0);
  setenv("XNATIVE_HEAVY", "1", 1); unsetenv("XNATIVE_HEAVY_NOT");
  for (unsigned i = 0; i < XN_HEAVY_ROWS; i++) two += kXnHeavy[i].facts && kXnHeavy[i].on;
  want(xnHeavyAnyFacts() == (two != 0), "xnHeavyAnyFacts", 0);
  char all[XN_HEAVY_ROWS * 9 + 1]; all[0] = 0;
  for (unsigned i = 0; i < XN_HEAVY_ROWS; i++) if (kXnHeavy[i].facts) snprintf(all + strlen(all), sizeof all - strlen(all), "%08x,", (unsigned)(kXnHeavy[i].id >> 32));
  setenv("XNATIVE_HEAVY_NOT", all, 1); want(!xnHeavyAnyFacts(), "xnHeavyAnyFacts with those rows left out", 0); unsetenv("XNATIVE_HEAVY_NOT");
  for (unsigned i = 0; i < XN_HEAVY_ROWS; i++) {
    const XnHeavy *r = &kXnHeavy[i];
    want(!i || kXnHeavy[i - 1].id < r->id, "not in order, or twice", r->id);
    want(r->stage == SHADER_STAGE_COMPUTE ? !(r->opts & ~compute) && !(r->forms & ~forms) : r->stage == SHADER_STAGE_PIXEL ? r->opts == SHADER_OPT_JOIN_MANY && !r->forms : r->stage == SHADER_STAGE_MESH && r->opts == SHADER_OPT_ALONE && !r->forms, "a pass that is not one of its stage", r->id);
    want(!(r->stage == SHADER_STAGE_COMPUTE && (r->opts & SHADER_OPT_PLAIN_MUL) && !(r->opts & SHADER_OPT_ONE_LANE)), "plain multiplication without one lane", r->id);
    want(!(r->stage == SHADER_STAGE_COMPUTE && (r->opts & SHADER_OPT_ROUNDS) && (r->opts & SHADER_OPT_ONE_LANE)), "ROUNDS and ONE_LANE together", r->id);
    const char *const no = second(r);
    want(!no, no, r->id);
    want((r->opts || r->forms || r->facts) && r->why && r->why[0] && r->check && r->check[0], "no pass, no reason or no check", r->id);
    char p[1024];
    if (argc < 2) continue;
    snprintf(p, sizeof p, "%s/%016llx.%c.bin", argv[1], (unsigned long long)r->id, r->stage == SHADER_STAGE_COMPUTE ? 'c' : r->stage == SHADER_STAGE_PIXEL ? 'p' : 'g');
    FILE *f = fopen(p, "rb");
    if (!f) { want(0, "its code is not in the folder", r->id); continue; }
    unsigned char *b = malloc(r->bytes + 16u);
    const size_t n = fread(b, 1, r->bytes + 16u, f);
    fclose(f);
    const ShaderStage s = (ShaderStage)r->stage, other = s == SHADER_STAGE_COMPUTE ? SHADER_STAGE_MESH : SHADER_STAGE_COMPUTE;
    want(xnHeavyRow(s, r->id, b, n) == r, "its own code does not find the row", r->id);
    setenv("XNATIVE_HEAVY", "1", 1); unsetenv("XNATIVE_HEAVY_NOT");
    want(xnHeavy(s, r->id, b, n) == (r->on ? r : NULL), "the table is on, but the row does not count", r->id);
    char out[20]; snprintf(out, sizeof out, "00000000,%08x", (unsigned)(r->id >> 32)); setenv("XNATIVE_HEAVY_NOT", out, 1);
    want(!xnHeavy(s, r->id, b, n) && !xnHeavyListed(r->id), "XNATIVE_HEAVY_NOT does not leave it out", r->id);
    setenv("XNATIVE_HEAVY_NOT", "00000000", 1);
    want(xnHeavyListed(r->id) == r->on, "another id in XNATIVE_HEAVY_NOT leaves it out", r->id);
    unsetenv("XNATIVE_HEAVY_NOT");
    want(xnHeavy(s, r->id, b, n) == (r->on ? r : NULL), "switched on in the table and here not alike", r->id);
    want(!xnHeavyRow(other, r->id, b, n), "found as another stage", r->id);
    want(!xnHeavyRow(s, r->id, b, n - 1u), "found with a byte less", r->id);
    want(!xnHeavyRow(s, r->id ^ 1u, b, n), "found under another id", r->id);
    b[n / 2u] ^= 1u;
    want(!xnHeavyRow(s, r->id, b, n), "found with a bit changed", r->id);
    free(b);
    real++;
  }
  // The short list: in order, no program also in the long one, and each found only with exactly its own code.
  int brief = 0;
  for (unsigned i = 0; i < XN_SHORT_ROWS; i++) {
    const XnHeavyShort *q = &kXnShort[i];
    want(!i || kXnShort[i - 1].id < q->id, "short list: not in order, or twice", q->id);
    for (unsigned k = 0; k < XN_HEAVY_ROWS; k++) want(kXnHeavy[k].id != q->id, "short list: has a row of its own as well", q->id);
    want(xnShortFind(q->id) == q && !xnShortFind(q->id + 1u) && !xnShortFind(q->id - 1u), "short list: the search", q->id);
    char p[1024];
    if (argc < 2) continue;
    snprintf(p, sizeof p, "%s/%016llx.c.bin", argv[1], (unsigned long long)q->id);
    FILE *f = fopen(p, "rb");
    if (!f) { want(0, "short list: its code is not in the folder", q->id); continue; }
    unsigned char *b = malloc(q->bytes + 16u);
    const size_t n = fread(b, 1, q->bytes + 16u, f);
    fclose(f);
    const ShaderStage c = SHADER_STAGE_COMPUTE;
    want(xnHeavy(c, q->id, b, n) == &kXnShortRow && xnHeavyListed(q->id), "short list: its own code does not find the row", q->id);
    char out[20]; snprintf(out, sizeof out, "00000000,%08x", (unsigned)(q->id >> 32)); setenv("XNATIVE_HEAVY_NOT", out, 1);
    want(!xnHeavy(c, q->id, b, n) && !xnHeavyListed(q->id), "short list: XNATIVE_HEAVY_NOT does not leave it out", q->id);
    unsetenv("XNATIVE_HEAVY_NOT");
    want(!xnHeavyRow(SHADER_STAGE_MESH, q->id, b, n), "short list: found as another stage", q->id);
    want(!xnHeavyRow(c, q->id, b, n - 1u), "short list: found with a byte less", q->id);
    want(!xnHeavyRow(c, q->id ^ 1u, b, n), "short list: found under another id", q->id);
    b[n / 2u] ^= 1u;
    want(!xnHeavyRow(c, q->id, b, n), "short list: found with a bit changed", q->id);
    free(b);
    brief++;
  }
  want(!(kXnShortRow.opts & ~compute) && !(kXnShortRow.forms & ~forms) && !second(&kXnShortRow) && kXnShortRow.on, "short list: the shared row", 0);
  printf("short list: %d programs, %d looked up with the game's code\n", (int)XN_SHORT_ROWS, brief);
  printf("%s heavy: %d rows, %d with a second form switched on, %d looked up with the game's code, 4 planted faults each\n", bad ? "FAIL" : "PASS", (int)XN_HEAVY_ROWS, two, real);
  return bad != 0;
}
