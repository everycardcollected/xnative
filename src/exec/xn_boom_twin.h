// xn_boom_twin.h: what an emitting particle job leaves out (exec_boom_skip.inc). Each emitting job has a counting job before it, over the
// same mesh for the same emitter, and both have to leave out the same thread groups: the room for the new particles is reserved by what
// was counted. So the emitting job never decides for itself. It takes the answer its counting job got in the same ticket, whatever
// happened in between (boxes given back or made, the time limit, a new frame, a GPU write), or it runs whole. Whole after a shortened
// count is safe: the emit shaders stop at the emitter's room, C - (B - A) (A its first place, B - A the particles it has, C its room),
// which is never above the count. Shortened after a whole count would leave places empty that were counted; that can't happen here.
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <string.h>
enum { BT_TWINS = 8192, BT_ROW = 4 };
typedef struct { uint64_t ev, sv; uint32_t rec, n, j4, j8; } BtKey;   // the emitter and its spheres (addresses), the number of the mesh
                                                                      // record, thread groups, the two tables of buffers
// The title uploads the mesh records twice, once for the counting and once for the emitting jobs: their addresses never agree, their
// numbers do. So that a number of another upload is never taken for this one, the bytes are compared as well.
typedef struct { BtKey k; uint64_t ticket; int empty, near, wild; uint32_t at; uint32_t r[41]; } BtTwin;   // wild: left out for its emitter's counts, whatever the record says; empty: nothing in reach; near: groups in the list at `at`, -1: all of them; r: the record it read
static inline int btSame(const BtKey *a, const BtKey *b) { return a->ev == b->ev && a->sv == b->sv && a->rec == b->rec && a->n == b->n && a->j4 == b->j4 && a->j8 == b->j8; }
static inline BtTwin *btRow(BtTwin *t, const BtKey *k) {
  uint64_t h = 0x9e3779b97f4a7c15ull;
  const uint64_t w[5] = {k->ev, k->sv, k->rec, k->n, (uint64_t)k->j4 << 32 | k->j8};
  for (int i = 0; i < 5; i++) { h = (h ^ w[i]) * 0xff51afd7ed558ccdull; h ^= h >> 32; }
  return t + (h & (BT_TWINS / BT_ROW - 1)) * BT_ROW;
}
// The emitting job: its counting job's answer, or NULL: it runs whole.
static inline const BtTwin *btFind(BtTwin *t, uint64_t ticket, const BtKey *k) {
  BtTwin *r = btRow(t, k);
  for (int i = 0; i < BT_ROW; i++) if (r[i].ticket == ticket && btSame(&r[i].k, k)) return &r[i];
  return NULL;
}
static inline int btWhole(const BtTwin *a) { return !a->empty && a->near < 0; }   // then the record doesn't matter
static inline int btSameRecord(const BtTwin *a, const uint32_t r[41]) { return !memcmp(a->r, r, sizeof a->r); }
// The counting job, before it looks at anything: its place, which says "whole" until an answer is written into it. A second count of the same job takes the place of the first.
static inline BtTwin *btCount(BtTwin *t, uint64_t ticket, const BtKey *k) {
  BtTwin *r = btRow(t, k), *to = (BtTwin *)btFind(t, ticket, k);
  for (int i = 0; !to && i < BT_ROW; i++) if (r[i].ticket != ticket) to = &r[i];
  if (!to) to = &r[k->rec & (BT_ROW - 1)];   // full: that one's emitting job runs whole
  *to = (BtTwin){.k = *k, .ticket = ticket, .near = -1};
  return to;
}
// Only a counting job may be cut short by the time limit; an emitting job only looks its answer up.
static inline int btLate(int counts, uint64_t spent, uint64_t limit) { return counts && spent > limit; }
// The emitter's two counts: the shaders of both jobs loop to them, and a loop to a wild number can stop the GPU for good. The title's rows are 16 shapes an emitter; of the second one 10 are the most seen.
enum { BT_SHAPES = 16, BT_SECOND = 256 };
static inline int btWild(uint32_t shapes, uint32_t second) { return shapes > BT_SHAPES || second > BT_SECOND; }
// What comes before the test of the triangles. The bound on the counts holds for every job, the time limit only for that test. known: the counts could be read.
enum { BT_LOOK, BT_WHOLE, BT_OUT };
static inline int btFirst(int late, int known, uint32_t shapes, uint32_t second) { return known && btWild(shapes, second) ? BT_OUT : late ? BT_WHOLE : BT_LOOK; }
