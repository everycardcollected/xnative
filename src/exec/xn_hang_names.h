// xn_hang_names.h: when the GPU stops for good inside a ticket, which number in memory was it? (exec_hang_names.inc gathers the jobs; this reads and prints. No GPU, tests/unit/test_hang_names.c)
// The game's particle shaders take two kinds of numbers from memory with no upper limit, and one wild one of them is work without an end:
//   - the size of a job: InitFrameCompute (e5064ce8) makes it from the number of living particles of each emitter, which lives from frame to frame
//   - how often a loop runs: the emitter's shapes (record + 0x220, at most 16 fit) and a second count (record + 0x4e4), read by the shaders that update, draw and collide
// All of it is read as the stopped GPU left it: later jobs of the same ticket may have written, earlier ones are complete.
#pragma once
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "exec_native_bind.h"
enum { HN_RING = 65536, HN_WORDS = 11, HN_REC = 0x58c, HN_SHAPES = 16, HN_WILD_GROUPS = 65536, HN_EMITTERS = 4096 };
// user: the words 0 to 10 of the job. part: 0 none of these, else its row in kHnPart.
typedef struct { _Atomic uint64_t ticket; uint64_t view_heap, sampler_heap, args; uint32_t key, pipe, op, count[3], user[HN_WORDS], list; uint8_t part, ind; } HnJob;
// table: where the descriptor of the emitter records stands in the table user word `word` points to.
typedef struct { uint32_t sh; uint8_t word; uint16_t table; const char *name; } HnPart;
static const HnPart kHnPart[] = {
  {0, 0, 0, "?"},
  {0xe5064ce8u, 4, 0, "InitFrameCompute"}, {0xf378d3d0u, 5, 0x60, "EmitCounts"}, {0x103c8dd0u, 5, 0x120, "Emit_AttachMesh"}, {0x95fb86e5u, 5, 0x120, "Emit_AttachMesh_Skinned"},
  {0xafb969c4u, 5, 0x120, "Emit_Model_Skinned"}, {0xd7244eb2u, 5, 0x120, "Emit_EdgeHashGrid"}, {0xd034aae1u, 5, 0xc0, "Emit_Static_Cylinder"}, {0x8034f413u, 5, 0x60, "UpdateParticles"},
  {0x3eb3b3c7u, 5, 0x80, "UpdateAttachMesh"}, {0x5316deabu, 5, 0x80, "UpdateSkinnedAttachMesh"}, {0x77774a3cu, 5, 0xc0, "DrawBatch"}, {0xab716568u, 5, 0xc0, "CollisionRaytraced"},
  {0x2a7b7bdau, 4, 0, "Emit_AppendGenerateIndirectDispatchArgs"}, {0xdc0370b3u, 4, 0, "PreRenderBegin"},   // the other two that write job sizes, last in the list: exec_size_net.inc
};
enum { HN_APPEND_ARGS = 13, HN_PRE_BEGIN = 14 };
enum { HN_PARTS = sizeof kHnPart / sizeof *kHnPart };
static inline uint8_t hnPart(uint64_t guest) { for (uint32_t i = 1; i < HN_PARTS; i++) if (kHnPart[i].sh == (uint32_t)(guest >> 32)) return (uint8_t)i; return 0u; }
typedef int (*HnRead)(void *ctx, uint64_t va, void *out, uint64_t bytes);   // 0: some of it isn't there
typedef struct { uint32_t jobs, unread, wild_sizes, wild_shapes, wild_second, wild_live; } HnSeen;

static inline int hnTable(const HnJob *j, uint32_t at, HnRead rd, void *c, uint32_t w[4]) {   // a descriptor out of the job's table
  const uint64_t tv = execNbDescVa(j->view_heap, j->sampler_heap, j->user[kHnPart[j->part].word], 0u);
  return tv >= 0x1000u && rd(c, tv + at, w, 16u);
}
static inline HnSeen hnSay(FILE *out, const HnJob *ring, uint64_t ticket, HnRead rd, void *c) {
  HnSeen s = {0};
  struct { uint32_t key, part, jobs, ind; uint64_t groups, most, sum; } k[64]; uint32_t nk = 0, other = 0, lines = 0;
  const HnJob *from_[4]; uint32_t nw = 0;   // the other two writers of sizes
  const HnJob *first = NULL, *last = NULL, *init = NULL;
  uint32_t lo = UINT32_MAX;   // the ring is walked once from the oldest job of the ticket
  for (uint32_t i = 0; i < HN_RING; i++) if (atomic_load_explicit(&ring[i].ticket, memory_order_acquire) == ticket) {
    if (lo == UINT32_MAX) lo = i;
    if (i && lo == 0u && atomic_load_explicit(&ring[i - 1u].ticket, memory_order_acquire) != ticket) { lo = i; break; }   // it went over the end of the ring
  }
  uint64_t bases[8]; uint32_t from[8], nb = 0;
  if (lo != UINT32_MAX) for (uint32_t n = 0; n < HN_RING; n++) {
    const HnJob *j = &ring[(lo + n) & (HN_RING - 1u)];
    if (atomic_load_explicit(&j->ticket, memory_order_acquire) != ticket) break;
    if (!first) first = j;
    last = j; s.jobs++;
    uint32_t i = 0; while (i < nk && (k[i].key != j->key || k[i].part != j->part)) i++;
    if (i == nk) { if (nk == 64u) { other++; continue; } memset(&k[nk], 0, sizeof *k); k[nk].key = j->key; k[nk++].part = j->part; }
    k[i].jobs++;
    uint64_t g = (uint64_t)j->count[0] * j->count[1] * j->count[2];
    if (j->ind) {
      uint32_t a[3];
      k[i].ind++;
      if (!rd(c, j->args, a, sizeof a)) { s.unread++; continue; }
      const double gd = (double)a[0] * a[1] * a[2]; g = gd < 1e18 ? (uint64_t)a[0] * a[1] * a[2] : 1000000000000000000ull;
      if (g > HN_WILD_GROUPS) { s.wild_sizes++; if (lines++ < 24u) fprintf(out, "[HANG_NAMES] WILD SIZE: job %u (op %u, key %08x %s) runs %u x %u x %u groups, read from %" PRIx64 "\n", s.jobs - 1u, j->op, j->key, kHnPart[j->part].name, a[0], a[1], a[2], j->args); }
    }
    k[i].sum += g; if (g > k[i].most) k[i].most = g;
    if (!j->part) continue;
    if (j->part == 1u) { init = j; continue; }
    if (!kHnPart[j->part].table) { if (nw < 4u) from_[nw++] = j; continue; }
    uint32_t w[4];
    if (!hnTable(j, kHnPart[j->part].table, rd, c, w) || (w[1] >> 16 & 0x3fffu) != HN_REC) { s.unread++; continue; }
    const uint64_t ev = execNbCbGuestVa(w, j->view_heap, j->sampler_heap);
    uint32_t b = 0; while (b < nb && bases[b] != ev) b++;
    if (b == nb && nb < 8u) { bases[nb] = ev; from[nb++] = w[2]; }
  }
  fprintf(out, "[HANG_NAMES] ticket %" PRIu64 ": %u jobs really encoded here, %u without a line | not readable %u\n", ticket, s.jobs, other, s.unread);
  if (!first) { fflush(out); return s; }
  for (uint32_t i = 0; i < nk; i++) fprintf(out, "[HANG_NAMES]   key %08x %-24s jobs %u, with a size from memory %u, groups %" PRIu64 ", most in one %" PRIu64 "\n", k[i].key, k[i].part ? kHnPart[k[i].part].name : "-", k[i].jobs, k[i].ind, k[i].sum, k[i].most);
  fprintf(out, "[HANG_NAMES] last job encoded: op %u key %08x %s pipe %u %s %u,%u,%u%s\n", last->op, last->key, kHnPart[last->part].name, last->pipe, last->ind ? "size from memory" : "size", last->count[0], last->count[1], last->count[2], last->list ? " (a list)" : "");
  uint32_t n = 0;   // emitters, as InitFrameCompute counts them
  if (init) {
    uint32_t w[4], v = 0;
    if (!hnTable(init, 0x100u, rd, c, w) || !rd(c, execNbCbGuestVa(w, init->view_heap, init->sampler_heap) + 4u, &v, 4u)) { s.unread++; fprintf(out, "[HANG_NAMES] InitFrameCompute: its number of emitters can't be read\n"); }
    n = v;
    uint32_t lw[4], aw[4]; const int ok = hnTable(init, 0xc0u, rd, c, lw) && hnTable(init, 0x40u, rd, c, aw);
    const uint32_t step = ok ? lw[1] >> 16 & 0x3fffu : 0u;
    uint64_t live = 0, most = 0; uint32_t who = 0, big = 0, lost = 0;
    if (ok) for (uint32_t i = 0; i < n && i < HN_EMITTERS; i++) {
      uint32_t x = 0, a[3] = {0};
      if (!rd(c, execNbCbGuestVa(lw, init->view_heap, init->sampler_heap) + (uint64_t)i * (step ? step : 4u), &x, step == 2u ? 2u : 4u) || !rd(c, execNbCbGuestVa(aw, init->view_heap, init->sampler_heap) + i * 32ull, a, 12u)) { lost++; continue; }
      live += x; if (x > most) { most = x; who = i; }
      if (a[0] > big) big = a[0];
      if (x > HN_WILD_GROUPS * 64u || a[0] > HN_WILD_GROUPS) { s.wild_live++; if (lines++ < 24u) fprintf(out, "[HANG_NAMES] WILD LIVE COUNT: emitter %u has %u particles, its jobs %u groups\n", i, x, a[0]); }
    }
    fprintf(out, "[HANG_NAMES] InitFrameCompute: %u emitters%s | particles alive %" PRIu64 ", most %" PRIu64 " (emitter %u), %u bytes each count | largest size it wrote %u groups | not readable %u%s\n", n, n > HN_EMITTERS ? " (WILD, the first 4,096 read)" : "", live, most, who, step, big, lost, ok ? "" : " (no table)");
    s.unread += lost;
    if (ok) {   // whose sizes come from here: what exec_size_net.inc covers
      struct { uint64_t at, end; uint32_t jobs, own; } z[5]; uint32_t nz = 1, out_of = 0, key = 0;
      z[0].at = execNbCbGuestVa(aw, init->view_heap, init->sampler_heap); z[0].end = z[0].at + n * 32ull; z[0].jobs = z[0].own = 0;
      for (uint32_t q = 0; q < nw; q++) { uint32_t w[4]; if (!hnTable(from_[q], from_[q]->part == HN_APPEND_ARGS ? 0x20u : 0x60u, rd, c, w)) { s.unread++; continue; } z[nz].at = execNbCbGuestVa(w, from_[q]->view_heap, from_[q]->sampler_heap); z[nz].end = z[nz].at + 512u * 32ull; z[nz].jobs = 0; z[nz++].own = from_[q]->part; }
      uint32_t same = 0, not_same = 0;
      for (uint32_t q = 0; q < HN_RING; q++) {
        const HnJob *j = &ring[(lo + q) & (HN_RING - 1u)]; uint32_t k2 = 0;
        if (atomic_load_explicit(&j->ticket, memory_order_acquire) != ticket) break;
        if (!j->ind) continue;
        while (k2 < nz && (j->args < z[k2].at || j->args >= z[k2].end)) k2++;
        if (k2 == nz) {   // where the size stands, against where the writers put theirs
          if (out_of++ < 6u) {
            uint32_t v[3] = {0}; const int got = rd(c, j->args, v, sizeof v);
            fprintf(out, "[HANG_NAMES] size from elsewhere: job key %08x emitter? %u, size at %" PRIx64 " = %u,%u,%u%s | writers' places:", j->key, j->user[6], j->args, v[0], v[1], v[2], got ? "" : " (not readable)");
            for (uint32_t e = 0; e < nz; e++) { uint32_t u[3] = {0}; const int g2 = j->user[6] < 512u && rd(c, z[e].at + j->user[6] * 32ull, u, sizeof u); fprintf(out, " %" PRIx64 " to %" PRIx64 " (there %d: %u)", z[e].at, z[e].end, g2, u[0]); }
            fprintf(out, "\n");
          }
          key = j->key; continue;
        }
        z[k2].jobs++;
        if (kHnPart[j->part].table) { if ((j->args - z[k2].at) / 32u == j->user[6]) same++; else not_same++; }
      }
      fprintf(out, "[HANG_NAMES] jobs with a size from memory: %u from InitFrameCompute's buffer", z[0].jobs);
      for (uint32_t q = 1; q < nz; q++) fprintf(out, ", %u from %s's", z[q].jobs, kHnPart[z[q].own].name);
      fprintf(out, ", %u from elsewhere (the last of them %08x) | at the place of their emitter's number: %u, not: %u\n", out_of, key, same, not_same);
    }
  }
  for (uint32_t b = 0; b < nb; b++) {
    uint32_t m = n ? n : from[b], top1 = 0, top2 = 0, lost = 0; if (m > from[b]) m = from[b]; if (m > HN_EMITTERS) m = HN_EMITTERS;
    for (uint32_t i = 0; i < m; i++) {
      uint32_t x = 0, y = 0; const uint64_t at = bases[b] + (uint64_t)i * HN_REC;
      if (!rd(c, at + 0x220u, &x, 4u) || !rd(c, at + 0x4e4u, &y, 4u)) { lost++; continue; }
      if (x > top1) top1 = x;
      if (y > top2) top2 = y;
      if (x > HN_SHAPES) { s.wild_shapes++; if (lines++ < 24u) fprintf(out, "[HANG_NAMES] WILD SHAPE COUNT: emitter %u at %" PRIx64 " has %u shapes (0x%x), at most 16 fit\n", i, at, x, x); }
      if (y > 256u) { s.wild_second++; if (lines++ < 24u) fprintf(out, "[HANG_NAMES] WILD SECOND COUNT: emitter %u at %" PRIx64 " has %u (0x%x) at + 0x4e4\n", i, at, y, y); }
    }
    fprintf(out, "[HANG_NAMES] emitter records at %" PRIx64 ": %u of %u read | most shapes %u, largest second count %u\n", bases[b], m - lost, from[b], top1, top2);
    s.unread += lost;
  }
  fprintf(out, "[HANG_NAMES] in short: wild sizes %u, live counts %u, shape counts %u, second counts %u%s\n", s.wild_sizes, s.wild_live, s.wild_shapes, s.wild_second, s.wild_sizes | s.wild_live | s.wild_shapes | s.wild_second ? "" : " | nothing wild among what could be read");
  fflush(out);
  return s;
}
