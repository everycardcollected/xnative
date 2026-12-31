// SSA motifs only. No decoded guest shader, instruction offset or hash.
#include "v2/ray_region.h"
#include <assert.h>
#include <stdio.h>

#include "backend/dxil_bc.h"

// Reads the feature word from the file's bytes, not through the internal enum. A module with nothing but Int64Ops must not announce a ray query.
static void checkFeatures(int rq) {
  DxilMod *m = dxilModCreate(32, 1, 1, 32);
  assert(m);
  dxilSetBlock(m, dxilAddBlock(m));
  dxilAddSfi0(m, DX_SFI_INT64_OPS | DX_SFI_NATIVE_16BIT | DX_SFI_SAMP_HEAP_INDEXING);
  DxVal lane[] = {dxilConstI32(m, 111)};
  dxilCall(m, DX_FN_WAVE_LANE_IDX, lane, 1);
  if (rq) {
    DxVal a[] = {dxilConstI32(m, 178), dxilConstI32(m, 0)};
    dxilCall(m, DX_FN_RQ_ALLOC, a, 2);
  }
  dxilRetVoid(m);
  size_t n;
  uint8_t *bytes;
  assert(!dxilSerialize(m, &bytes, &n) && n >= 56 && !memcmp(bytes, "DXBC", 4));
  uint32_t offset;
  uint64_t word;
  memcpy(&offset, bytes + 32, 4);
  assert(offset <= n-16 && !memcmp(bytes + offset, "SFI0", 4));
  memcpy(&word, bytes + offset + 8, 8);
  assert(word == (0x604c000u | (rq ? 0x100000u : 0u)));
  free(bytes);
  dxilModFree(m);
}

enum { ENTRY, HEADER, LOAD, JOIN, EXIT, NBLOCKS };
enum { ZERO, FIVE, OFF, MASK, SORT, BASE, NODE, EXEC, T, PAIR, SHIFT, LO, HI, ADD,
       CARRY, ENABLED, HIGH, INTERSECT, ADDRESS, WORDS, READ, WRITE, MERGE, TEST,
       NEXT, EFFECT, BARRIER, VOTE, NVAL };

static V2Inst insts[NVAL];
static V2Block blocks[NBLOCKS];
static uint32_t def[NVAL], args[NVAL * 16], preds[NVAL * 16], ids[NBLOCKS][NVAL];
static V2Func f = {.blocks = blocks, .nblock = NBLOCKS, .insts = insts, .ninst = NVAL,
                   .def_inst = def, .nval = NVAL, .args = args, .phi_blks = preds,
                   .narg = NVAL * 16, .reducible = 1};

static void add(unsigned b, unsigned v, V2Kind k, unsigned n, const unsigned *a) {
  V2Inst *d = &insts[v];
  *d = (V2Inst){.id = v, .block = b, .dst = v, .kind = k, .type = V2_T_U32,
                .arg_off = 16*v, .nargs = n};
  if (n) memcpy(args + d->arg_off, a, n*sizeof(*a));
  def[v] = v;
  if (k != V2_OP_PHI) ids[b][blocks[b].ninst++] = v;
}
#define OP(b, v, k, ...) add(b, v, V2_OP_##k, sizeof((unsigned[]){__VA_ARGS__})/sizeof(unsigned), (unsigned[]){__VA_ARGS__})

static void binary(unsigned b, unsigned v, const char *op, unsigned x, unsigned y) {
  OP(b, v, VALU, x, y);
  insts[v].aux0 = v2FindVectorRow(op);
  insts[v].aux1 = (6 << 3) | (6 << 9);
}

static void fixture(void) {
  static uint32_t hp[] = {ENTRY, JOIN}, lp[] = {HEADER}, jp[] = {HEADER, LOAD};
  for (int i = 0; i < NBLOCKS; ++i)
    blocks[i] = (V2Block){.id = i, .reachable = 1, .insts = ids[i], .idom = i ? i-1 : 0,
                          .nsucc = i == EXIT ? 0 : 1, .succ = {i+1, -1}};
  blocks[HEADER].header = 1;
  blocks[HEADER].npred = blocks[JOIN].npred = 2;
  blocks[HEADER].preds = hp;
  blocks[JOIN].preds = jp;
  blocks[JOIN].idom = HEADER;
  blocks[LOAD].npred = 1;
  blocks[LOAD].preds = lp;
  blocks[HEADER].nsucc = blocks[JOIN].nsucc = 2;
  blocks[HEADER].succ[1] = JOIN;
  blocks[JOIN].succ[1] = HEADER;
  for (unsigned i = ZERO; i < T; ++i) add(ENTRY, i, i < BASE ? V2_OP_CONST : V2_OP_PARAM, 0, NULL);
  insts[FIVE].imm64 = 5;
  insts[OFF].imm64 = 48;
  insts[SORT].imm64 = 0x80000000;
  insts[MASK].imm64 = 0x81000000;
  OP(HEADER, T, PHI, ZERO, NEXT);
  memcpy(preds + 16*T, hp, sizeof hp);
  OP(HEADER, PAIR, PACK2, BASE, ZERO);
  binary(HEADER, SHIFT, "v_lshlrev_b64", FIVE, PAIR);
  OP(HEADER, LO, EXTRACT_LO, SHIFT);
  OP(HEADER, HI, EXTRACT_HI, SHIFT);
  OP(HEADER, ADD, CARRY_ADD, LO, NODE);
  OP(HEADER, CARRY, CARRY_OUT, LO, NODE, ADD);
  OP(HEADER, ENABLED, BOOL_AND, EXEC, CARRY);
  OP(HEADER, HIGH, CARRY_ADD, ZERO, HI, ENABLED);
  insts[HIGH].aux0 = 1;
  OP(HEADER, INTERSECT, BVH_INTERSECT, ZERO, SORT, ADD, HIGH, T,
     ZERO, ZERO, ZERO, ZERO, ZERO, ZERO, ZERO, ZERO, ZERO, EXEC);
  insts[INTERSECT].flags = V2_F_HAS_EXEC;
  insts[INTERSECT].aux0 = 0xf01;
  insts[INTERSECT].aux1 = 4;
  binary(LOAD, ADDRESS, "v_or_b32", OFF, ADD);
  OP(LOAD, WORDS, PACK2, ADDRESS, HIGH);
  OP(LOAD, READ, GLOBAL_LOAD, WORDS, ZERO, EXEC);
  insts[READ].aux1 = 4;
  OP(LOAD, WRITE, PSEL, EXEC, READ, ZERO);
  OP(JOIN, MERGE, PHI, ZERO, WRITE);
  OP(JOIN, NEXT, PHI, T, INTERSECT);
  memcpy(preds + 16*MERGE, jp, sizeof jp);
  memcpy(preds + 16*NEXT, jp, sizeof jp);
  binary(JOIN, TEST, "v_and_b32", MASK, MERGE);
  OP(JOIN, EFFECT, LDS_OP, ZERO);
  add(JOIN, BARRIER, V2_OP_BARRIER, 0, NULL);
  insts[BARRIER].flags = insts[EFFECT].flags = V2_F_SIDE_FX;
  OP(JOIN, VOTE, ANY, EXEC);
}

static int find(V2RayRegion *r) { return v2RayRegion(&f, insts + INTERSECT, r); }

int main(void) {
  checkFeatures(0);
  checkFeatures(1);
  fixture();
  V2RayRegion r;
  assert(find(&r) && r.mask == 0x81 && r.entry_pred == ENTRY && r.header == HEADER);
  assert(r.exit_from == JOIN && r.exit_to == EXIT && r.feedback == NEXT && r.limit == T);
  assert(r.blocks == 3 && r.base_pair == PAIR && r.lds == 1 && r.barriers == 1 && r.votes == 1);
  args[16*T] = NEXT; args[16*T+1] = ZERO;
  preds[16*T] = JOIN; preds[16*T+1] = ENTRY;
  assert(find(&r) && r.feedback == NEXT);
  // Refusal must leave the caller's output intact.
#define REJECT(field, bad) do { __typeof__(field) saved = (field); (field) = (bad); \
  assert(!find(&r) && r.mask == 0x81); (field) = saved; } while (0)
  REJECT(f.wave64, 1);
  REJECT(f.reducible, 0);
  REJECT(blocks[LOAD].header, 1);
  REJECT(blocks[JOIN].succ[0], -1);
  REJECT(blocks[LOAD].nsucc, 3);
  REJECT(blocks[HEADER].succ[1], EXIT);
  REJECT(blocks[JOIN].is_waterfall, 1);
  REJECT(insts[INTERSECT].aux0, 0xf00);
  REJECT(insts[INTERSECT].flags, V2_F_DEAD);
  REJECT(insts[EFFECT].kind, V2_OP_GLOBAL_STORE);
  REJECT(insts[VOTE].kind, V2_OP_READLANE);
  REJECT(insts[VOTE].kind, V2_OP_BVH_INTERSECT);
  REJECT(insts[FIVE].imm64, 6);
  REJECT(insts[OFF].imm64, 44);
  REJECT(insts[SHIFT].aux1, 1);
  REJECT(insts[MASK].imm64, 0x81000001);
  REJECT(args[16*PAIR+1], BASE);
  REJECT(args[16*CARRY+1], BASE);
  REJECT(args[16*ENABLED], ZERO);
  REJECT(args[16*NEXT], ZERO);
  REJECT(args[16*WORDS], ADD);
  REJECT(args[16*INTERSECT+4], ZERO);
  REJECT(preds[16*T], ENTRY);
  insts[TEST].kind = V2_OP_CMP;
  insts[TEST].aux0 = V2_CMP_LT;
  insts[TEST].aux1 = 'u' | (insts[TEST].aux1 << 8);
  insts[MASK].imm64 = 0xffffff;
  assert(find(&r) && r.mask == 255);
  puts("PASS DXBC feature masks, V2 ray observation regions, reversed PHI edges, masks and refusals");
}
