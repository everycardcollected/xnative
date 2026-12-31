// stated.c: stated.h in the compiler: which buffer instructions have a stated description, and their short text.
#include "gpuc.h"
#include "stated.h"
#include "shader.h"

static uint64_t codeHash(const gpuProgram *p) {
  uint64_t h = 0xcbf29ce484222325ull;
  for (size_t i = 0; i < (size_t)p->words * 4u; i++) h = (h ^ ((const uint8_t *)p->code)[i]) * 0x100000001b3ull;
  return h;
}
static const StRow *rowOf(const C *c) {
  const gpuProgram *p = c->p;
  int some = 0;
  for (unsigned i = 0; p->code && i < sizeof kStated / sizeof *kStated; i++) some |= kStated[i].words == p->words;
  return some ? stFind(codeHash(p), p->words) : NULL;
}
static uint32_t source(const uint32_t s[ST_REGS], unsigned code, uint32_t literal) { return code == 128u || (code == 255u && !literal) ? (uint32_t)ST_ZERO : code < ST_REGS ? s[code] : (uint32_t)ST_ANY; }
static void step(const Op *op, uint32_t s[ST_REGS]) {
  const Inst *i = &op->i;
  const char *n = i->row->name;
  uint32_t a = ST_ANY, b = ST_ANY;
  const unsigned d = instField(i, 16, 7), src0 = instField(i, 0, 8);
  const int mov = i->row->enc == E_SOP1 && !strcmp(n, "s_mov_b32"), mov2 = i->row->enc == E_SOP1 && !strcmp(n, "s_mov_b64");
  if (mov || mov2) a = source(s, src0, i->literal), b = src0 == 128u ? (uint32_t)ST_ZERO : src0 + 1u < ST_REGS ? s[src0 + 1u] : (uint32_t)ST_ANY;
  uint32_t old[ST_REGS];
  memcpy(old, s, sizeof old);
  for (unsigned r = 0; r < ST_REGS; r++) if (regHas(&op->def, r)) s[r] = ST_ANY;
  if ((mov || mov2) && d < ST_REGS) s[d] = a;
  if (mov2 && d + 1u < ST_REGS) s[d + 1u] = b;
  if (i->row->enc == E_SMEM && !strncmp(n, "s_load_dword", 12)) {
    const char *x = strrchr(n, 'x');
    const unsigned dst = instField(i, 6, 7), count = x ? (unsigned)atoi(x + 1) : 1u;
    stLoad(old, instField(i, 0, 6) * 2u, (int32_t)(instField(i, 32, 21) << 11) >> 11, instField(i, 57, 7) == R_NULL && !instField(i, 14, 1) && !instField(i, 16, 1), dst, count);
    for (unsigned k = 0; k < count; k++) if (dst + k < ST_REGS) s[dst + k] = old[dst + k];
  }
}
// XNATIVE_STATED_LIST=1 (tools/shaders/learn_stated.py): one line on stderr for each buffer instruction of a ray shader, with the place its description comes from.
static int listOn(void) { const char *t = getenv("XNATIVE_STATED_LIST"); return t && t[0] == '1'; }
static void listOne(const C *c, const Op *op, const uint32_t s[ST_REGS]) {
  const Inst *i = &op->i;
  const unsigned rs = instField(i, 48, 5) * 4u, so = instField(i, 56, 8);
  int one = rs + 4u <= ST_REGS && (s[rs] & ST_TABLE);
  for (unsigned k = 1; one && k < 4u; k++) one = s[rs + k] == s[rs] + k;
  fprintf(stderr, "[STATED] %016llx %u %s ", (unsigned long long)codeHash(c->p), c->p->words, i->row->name);
  if (one) fprintf(stderr, "t%u+%u", s[rs] >> 20 & 0xffu, (s[rs] & 0xfffffu) * 4u); else fprintf(stderr, "-");
  fprintf(stderr, " at %u idxen %u offen %u soff %u glc %u dlc %u\n", (unsigned)instField(i, 0, 12), (unsigned)instField(i, 13, 1), (unsigned)instField(i, 12, 1), so != R_NULL && so != 128u, (unsigned)instField(i, 14, 1), (unsigned)instField(i, 15, 1));
}
// Follows the scalar registers through the program and notes the fact of each buffer instruction (c->opStated: 1 + its place in the row).
void statedFlow(C *c) {
  free(c->opStated), c->opStated = NULL;
  const int fits = c->rtNative && !c->dual && !c->readthrough && !c->rawpages && c->nblock > 0 && c->nop, list = fits && listOn();
  const StRow *row = fits && (c->p->forms & SHADER_FORM_RT_STATED) ? rowOf(c) : NULL;
  if (!row && !list) return;
  uint32_t (*out)[ST_REGS] = calloc((size_t)c->nblock, sizeof *out);
  c->opStated = calloc(c->nop, 1);
  if (!out || !c->opStated) { free(out); free(c->opStated); c->opStated = NULL; return; }
  for (int again = 1, last = 0; again || !last;) {
    last = !again, again = 0;
    for (int o = 0; o < c->norder; o++) {
      const int bi = c->order[o];
      const Block *b = &c->block[bi];
      uint32_t s[ST_REGS];
      if (!bi) {   // the start, and whatever jumps back to it
        for (unsigned r = 0; r < ST_REGS; r++) s[r] = ST_ANY;
        for (uint32_t k = 0; k < c->p->ninit; k++) {
          const gpuInit *in = &c->p->init[k];
          for (unsigned n = 0; !in->vgpr && n < in->count; n++) if (in->reg + n < ST_REGS) s[in->reg + n] = in->kind == GPU_IN_USER && in->index + n < 0x100u ? ST_USER + in->index + n : (uint32_t)ST_ANY;
        }
      } else memset(s, 0, sizeof s);
      for (int k = 0; k < b->nprev; k++) for (unsigned r = 0; r < ST_REGS; r++) s[r] = stMeet(s[r], out[b->prev[k]][r]);
      for (uint32_t k = 0; k < b->count; k++) {
        const Op *op = &c->op[b->first + k];
        if (last && (op->i.row->enc == E_MUBUF)) {
          const StFact *f = row ? stOf(row, s, instField(&op->i, 48, 5) * 4u) : NULL;
          if (list) listOne(c, op, s);
          c->opStated[b->first + k] = f ? (uint8_t)(1 + (f - row->f)) : 0u;
        }
        step(op, s);
      }
      if (memcmp(out[bi], s, sizeof s)) memcpy(out[bi], s, sizeof s), again = 1;
    }
    if (last && again) { free(c->opStated); c->opStated = NULL; break; }   // can't be: the last round changed something
  }
  if (!row) { free(c->opStated); c->opStated = NULL; }
  free(out);
}
const char *statedType(C *c, unsigned rs, int typed, const char *rest, int idxen, int offen, int zeroOffset, unsigned at, int coh, unsigned *words, unsigned *row, int *store) {
  const uint8_t k = c->opStated && c->pass == PASS_TEXT ? c->opStated[c->now - c->op] : 0u;
  (void)rs;
  if (!k || typed || !idxen || offen || !zeroOffset || coh) return NULL;
  const StFact *f = &rowOf(c)->f[k - 1u];
  *store = !strcmp(rest, "store_format_x") || !strcmp(rest, "store_format_xy") || !strcmp(rest, "store_format_xyz") || !strcmp(rest, "store_format_xyzw");
  *words = 1u, *row = f->row;
  if (f->bytes == 8u) { *words = !strcmp(rest, "load_format_xy") ? 2u : 1u, *row = 8u; return !at && !*store && (*words == 2u || !strcmp(rest, "load_format_x")) ? "uint" : NULL; }
  if (f->bytes) return !at && (*store || (!strcmp(rest, "load_format_x"))) ? f->bytes == 1u ? "uchar" : f->bytes == 2u ? "ushort" : "uint" : NULL;
  if (*store) return NULL;
  if (!strncmp(rest, "atomic_", 7)) return !strstr(rest, "_x2") && !(at & 3u) && at + 4u <= f->row ? "atomic" : NULL;
  if (strncmp(rest, "load_dword", 10)) return NULL;
  const char *x = strstr(rest, "dwordx");
  *words = x ? (unsigned)(x[6] - '0') : 1u;
  return !(at & 3u) && at + 4u * *words <= f->row ? "uint" : NULL;
}
