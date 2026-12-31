// src/exec/cache_repack.h: how cache.m packs its archives anew. The version 1 manifest and the compact flag, the newest shard wins (another one if it
// is corrupt), when to pack (off, read only, already compact, twice, too many waiting), the limits for batches, shard size and exit, and a model of
// two sessions: the first packs what was hit, the second finds all of it compact and queues nothing. CPU only. --neg puts in broken helpers; every
// one must be caught.
#include "cache_repack.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// implementation table (the real helpers, or planted bugs for --neg)

typedef struct {
  const char *name;
  int (*view)(const uint8_t *, size_t, XnManView *);
  void (*fold)(const XnManView *, uint8_t *);
  uint32_t (*route)(const XnManView *, const uint8_t *, uint8_t *, uint32_t *);
  XnRepackCfg (*cfg)(const char *, int, int, int);
  XnRepackVerdict (*verdict)(const XnRepackCfg *, int, int, int, int, uint32_t);
  int (*batch_ready)(const XnRepackCfg *, uint32_t);
  int (*shard_full)(const XnRepackCfg *, uint32_t, uint64_t, uint64_t);
  int (*final_keep)(const XnRepackCfg *, uint32_t);
  int (*slow_trip)(const XnRepackCfg *, uint32_t *, uint64_t);
} Impl;

static const Impl REAL = {"real", xn_man_view, xn_man_fold_compact, xn_man_route, xn_repack_cfg, xn_repack_verdict,
                          xn_repack_batch_ready, xn_repack_shard_full, xn_repack_final_keep, xn_repack_slow_trip};

static int g_quiet;
static uint32_t g_fail;
#define CHECK(cond, ...)                                                    \
  do {                                                                      \
    if (!(cond)) {                                                          \
      g_fail++;                                                             \
      if (!g_quiet) {                                                       \
        fprintf(stderr, "FAIL %s:%d: ", __func__, __LINE__);                \
        fprintf(stderr, __VA_ARGS__);                                       \
        fprintf(stderr, "\n");                                              \
      }                                                                     \
    }                                                                       \
  } while (0)

// manifest builders

static void key_of(uint32_t id, uint8_t k[32]) {
  for (int i = 0; i < 32; i++) k[i] = (uint8_t)((id * 2654435761u) >> ((i % 4) * 8)) ^ (uint8_t)(i * 37);
  memcpy(k, &id, 4);
}

typedef struct { uint32_t key, shard; int compact; } Ent;

// Writes the CACHE_VERSION 1 layout. legacy: without flags (a zero `pad` word).
static uint8_t *build(uint32_t shards, const Ent *e, uint32_t n, int legacy, size_t *len) {
  *len = sizeof(XnManHead) + shards * sizeof(XnManShard) + n * sizeof(XnManEntry) + XN_MAN_DIGEST;
  uint8_t *d = calloc(1, *len), *p = d;
  XnManHead h = {0x434e5831u, 1u, {0}, shards, n};
  memcpy(p, &h, sizeof h); p += sizeof h;
  for (uint32_t s = 0; s < shards; s++) {
    XnManShard r; memset(&r, 0, sizeof r); r.sha[0] = (uint8_t)s; r.bytes = 1000u + s;
    memcpy(p, &r, sizeof r); p += sizeof r;
  }
  for (uint32_t i = 0; i < n; i++) {
    uint8_t k[32]; key_of(e[i].key, k);
    XnManEntry x;
    if (legacy) { memcpy(x.key, k, 32); x.shard = e[i].shard; x.flags = 0; }   // struct { key; shard, pad; }
    else x = xn_man_entry_make(k, e[i].shard, e[i].compact);
    memcpy(p, &x, sizeof x); p += sizeof x;
  }
  return d;   // digest left zero: cache.m checks it before xn_man_view
}

// The winning shard of `key` after routing, or -1.
static int winner(const XnManView *v, const uint8_t *win, uint32_t key) {
  uint8_t k[32]; key_of(key, k);
  int w = -1, nw = 0;
  for (uint32_t i = 0; i < v->head.entries; i++) {
    XnManEntry e = xn_man_entry_at(v, i);
    if (!memcmp(e.key, k, 32) && win[i]) { w = (int)e.shard; nw++; }
  }
  return nw <= 1 ? w : -2;   // -2: more than one winner
}

// suites

static void suite_manifest(const Impl *im) {
  // Legacy manifest: 3 sparse shards, 4 keys each, flags all zero.
  Ent e[12];
  for (uint32_t i = 0; i < 12; i++) e[i] = (Ent){i, i / 4, 0};
  size_t len; uint8_t *d = build(3, e, 12, 1, &len);
  XnManView v;
  CHECK(im->view(d, len, &v), "legacy manifest must parse");
  CHECK(v.head.shards == 3 && v.head.entries == 12, "counts");
  CHECK(xn_man_entries_ok(&v), "legacy entries name real shards");
  uint8_t comp[3] = {9, 9, 9};
  im->fold(&v, comp);
  CHECK(!comp[0] && !comp[1] && !comp[2], "legacy shards are never compact");
  uint8_t good[3] = {1, 1, 1}, win[12]; uint32_t scr[24];
  CHECK(im->route(&v, good, win, scr) == 12, "no duplicates: every entry wins");
  for (uint32_t k = 0; k < 12; k++) CHECK(winner(&v, win, k) == (int)(k / 4), "legacy key %u stays in its shard", k);
  XnManShard s1 = xn_man_shard_at(&v, 1);
  CHECK(s1.sha[0] == 1 && s1.bytes == 1001, "shard record read back");
  // Truncated, grown, and short manifests are refused.
  CHECK(!im->view(d, len - 1, &v), "truncated manifest refused");
  uint8_t *g = calloc(1, len + 1); memcpy(g, d, len);
  CHECK(!im->view(g, len + 1, &v), "manifest with a trailing byte refused");
  CHECK(!im->view(d, sizeof(XnManHead) + 31, &v), "shorter than head + digest refused");
  free(g);
  // Out-of-range shard index.
  Ent bad[2] = {{0, 0, 0}, {1, 7, 0}};
  size_t bl; uint8_t *b = build(2, bad, 2, 1, &bl);
  CHECK(im->view(b, bl, &v) && !xn_man_entries_ok(&v), "entry naming a missing shard is refused");
  free(b);
  // Huge counts that overflow the length are refused before any read.
  XnManHead h = {0x434e5831u, 1u, {0}, 0xffffffffu, 0xffffffffu};
  memcpy(d, &h, sizeof h);
  CHECK(!im->view(d, len, &v), "overflowing counts refused");
  free(d);
  // Compact-flagged manifest: shard 1 compact.
  Ent c[6] = {{0, 0, 0}, {1, 0, 0}, {2, 1, 1}, {3, 1, 1}, {4, 2, 0}, {5, 2, 0}};
  d = build(3, c, 6, 0, &len);
  CHECK(im->view(d, len, &v), "compact manifest parses");
  im->fold(&v, comp);
  CHECK(!comp[0] && comp[1] && !comp[2], "only shard 1 is compact (%u%u%u)", comp[0], comp[1], comp[2]);
  XnManEntry e2 = xn_man_entry_at(&v, 2);
  CHECK(e2.shard == 1 && xn_man_entry_compact(&e2), "flag survives in the old pad word without touching shard");
  free(d);
}

static void suite_route(const Impl *im) {
  // Sparse shards 0 (keys 0-7) and 1 (keys 8-15); compact shard 2 re-packed keys 1, 3, 9; shard 0 lists key 3 twice.
  Ent e[] = {{0, 0, 0}, {1, 0, 0}, {2, 0, 0}, {3, 0, 0}, {4, 0, 0}, {5, 0, 0}, {6, 0, 0}, {7, 0, 0}, {3, 0, 0},
             {8, 1, 0}, {9, 1, 0}, {10, 1, 0}, {11, 1, 0}, {12, 1, 0}, {13, 1, 0}, {14, 1, 0}, {15, 1, 0},
             {1, 2, 1}, {3, 2, 1}, {9, 2, 1}};
  uint32_t n = sizeof e / sizeof e[0];
  size_t len; uint8_t *d = build(3, e, n, 0, &len);
  XnManView v;
  CHECK(im->view(d, len, &v), "parse");
  uint8_t win[32]; uint32_t scr[64];
  uint8_t all[3] = {1, 1, 1};
  CHECK(im->route(&v, all, win, scr) == 16, "16 distinct keys, one winner each");
  CHECK(winner(&v, win, 1) == 2 && winner(&v, win, 3) == 2 && winner(&v, win, 9) == 2, "re-packed keys route to compact");
  CHECK(winner(&v, win, 0) == 0 && winner(&v, win, 15) == 1, "others stay put");
  CHECK(!win[1] && !win[3] && !win[8] && !win[10], "superseded sparse entries do not win");
  // The compact shard fails verification: its keys fall back to the older copy.
  uint8_t nocomp[3] = {1, 1, 0};
  CHECK(im->route(&v, nocomp, win, scr) == 16, "fallback keeps every key");
  CHECK(winner(&v, win, 1) == 0 && winner(&v, win, 9) == 1 && winner(&v, win, 3) == 0, "fallback to sparse copies");
  CHECK(!win[17] && !win[18] && !win[19], "bad shard entries never win");
  // Shard 1 bad as well: its keys that exist nowhere else have no winner.
  uint8_t only0[3] = {1, 0, 0};
  uint32_t w = im->route(&v, only0, win, scr);
  CHECK(w == 8 && winner(&v, win, 8) == -1 && winner(&v, win, 9) == -1, "keys only in bad shards have no winner (%u)", w);
  free(d);
  // Determinism: the winner does not depend on entry order.
  Ent r[] = {{9, 2, 1}, {9, 1, 0}, {3, 0, 0}, {3, 2, 1}, {1, 0, 0}, {1, 2, 1}, {3, 0, 0}};
  d = build(3, r, 7, 0, &len);
  CHECK(im->view(d, len, &v), "parse shuffled");
  CHECK(im->route(&v, all, win, scr) == 3, "3 keys");
  CHECK(winner(&v, win, 9) == 2 && winner(&v, win, 3) == 2 && winner(&v, win, 1) == 2, "shuffled: newest still wins");
  free(d);
  // Empty manifest.
  d = build(0, NULL, 0, 0, &len);
  CHECK(im->view(d, len, &v) && im->route(&v, all, win, scr) == 0, "empty manifest");
  free(d);
}

static void suite_verdict(const Impl *im) {
  XnRepackCfg c = im->cfg(NULL, 0, 0, 1);
  CHECK(c.enabled && c.batch == 64 && c.shard_max == 256 && c.min_partial == 16 && c.exit_ms == 1500 &&
            c.shard_bytes == (64ull << 20),
        "defaults");
  CHECK(c.pending_cap >= c.batch && c.pending_cap >= 512, "backlog cap at least 512");
  CHECK(!im->cfg("0", 0, 0, 1).enabled, "XNATIVE_CACHE_REPACK=0 is the kill switch");
  CHECK(im->cfg("1", 0, 0, 1).enabled && im->cfg("", 0, 0, 1).enabled, "=1/empty: on");
  CHECK(!im->cfg(NULL, 1, 0, 1).enabled, "read-only cache: off");
  CHECK(!im->cfg(NULL, 0, 1, 1).enabled, "validation cache: off");
  CHECK(!im->cfg(NULL, 0, 0, 0).enabled, "memory-only cache: off");
  CHECK(im->verdict(&c, 0, 0, 0, 0, 0) == XN_RP_QUEUE, "sparse hit queues");
  CHECK(im->verdict(&c, 1, 0, 0, 0, 0) == XN_RP_OFF, "read only now: off");
  CHECK(im->verdict(&c, 0, 1, 0, 0, 0) == XN_RP_OFF, "stopped: off");
  CHECK(im->verdict(&c, 0, 0, 1, 0, 0) == XN_RP_COMPACT, "compact source: skipped");
  CHECK(im->verdict(&c, 0, 0, 1, 1, c.pending_cap) == XN_RP_COMPACT, "compact wins over dup/full");
  CHECK(im->verdict(&c, 0, 0, 0, 1, 0) == XN_RP_DUP, "seen: dup");
  CHECK(im->verdict(&c, 0, 0, 0, 0, c.pending_cap - 1) == XN_RP_QUEUE, "below cap queues");
  CHECK(im->verdict(&c, 0, 0, 0, 0, c.pending_cap) == XN_RP_FULL, "at cap: full");
  XnRepackCfg off = im->cfg("0", 0, 0, 1);
  CHECK(im->verdict(&off, 0, 0, 0, 0, 0) == XN_RP_OFF && im->verdict(&off, 0, 0, 1, 0, 0) == XN_RP_OFF, "off: nothing");
}

static void suite_thresholds(const Impl *im) {
  XnRepackCfg c = im->cfg(NULL, 0, 0, 1);
  CHECK(!im->batch_ready(&c, 63) && im->batch_ready(&c, 64), "batch of 64");
  uint64_t cap = 512ull << 20;
  CHECK(!im->shard_full(&c, 255, 32768, cap) && im->shard_full(&c, 256, 32768, cap), "256 pipelines per shard");
  CHECK(im->shard_full(&c, 100, (cap / 4 * 3) / 100 + 1, cap), "byte estimate seals early");
  CHECK(!im->shard_full(&c, 100, (cap / 4 * 3) / 100, cap), "at exactly 3/4 cap not full");
  CHECK(xn_repack_shard_cap(&c, cap) == (64ull << 20), "compact shard cap clamps 512 MiB to 64 MiB");
  CHECK(xn_repack_shard_cap(&c, 32ull << 20) == (32ull << 20), "compact shard cap respects smaller cache cap");
  CHECK(im->shard_full(&c, 64, 1024ull * 1024ull, xn_repack_shard_cap(&c, cap)), "64x1MiB seals under 64 MiB compact cap");
  CHECK(!im->shard_full(&c, 48, 1024ull * 1024ull, xn_repack_shard_cap(&c, cap)), "48x1MiB exactly at 3/4 of 64 MiB");
  CHECK(!im->final_keep(&c, 15) && im->final_keep(&c, 16), "partial shard needs 16");
  uint32_t slow = 0;
  CHECK(!im->slow_trip(&c, &slow, 499) && slow == 0, "fast re-capture not counted");
  CHECK(!im->slow_trip(&c, &slow, 500) && !im->slow_trip(&c, &slow, 900), "two slow: keep going");
  CHECK(im->slow_trip(&c, &slow, 600), "third slow re-capture stops");
}

// two-session model (mirrors cache.m: repackNote -> repackRun -> persist/manifestData -> loadShards)

enum { NSH = 20, PER = 64, NKEY = NSH * PER, HITS_PER_SHARD = 7, MAXS = 64 };

typedef struct {
  uint32_t nsh;              // shards in seal order
  int compact[MAXS];
  uint32_t keys[MAXS][PER * 4], nkeys[MAXS];
} Disk;

typedef struct { uint32_t queued, packed, shards, skipped_compact, dropped; uint32_t opened; } Sess;

// Write the in-memory shards as cache.m manifestData does (empty shards left out), then load them back as loadShards
// does: view, fold, route (all verified), keep only winners, drop shards left empty.
static void roundtrip(const Impl *im, Disk *dk) {
  Ent *e = calloc(NKEY * 4, sizeof *e);
  uint32_t n = 0, ns = 0;
  for (uint32_t s = 0; s < dk->nsh; s++) {
    if (!dk->nkeys[s]) continue;
    for (uint32_t i = 0; i < dk->nkeys[s]; i++) e[n++] = (Ent){dk->keys[s][i], ns, dk->compact[s]};
    ns++;
  }
  size_t len; uint8_t *d = build(ns, e, n, 0, &len);
  XnManView v;
  CHECK(im->view(d, len, &v), "model manifest parses");
  uint8_t comp[MAXS], good[MAXS], *win = calloc(n ? n : 1, 1);
  uint32_t *scr = calloc(2u * (n ? n : 1), sizeof *scr);
  memset(good, 1, sizeof good);
  im->fold(&v, comp);
  im->route(&v, good, win, scr);
  Disk out; memset(&out, 0, sizeof out);
  out.nsh = ns;
  for (uint32_t i = 0; i < n; i++) {
    XnManEntry x = xn_man_entry_at(&v, i);
    if (!win[i]) continue;
    uint32_t id; memcpy(&id, x.key, 4);
    out.keys[x.shard][out.nkeys[x.shard]++] = id;
  }
  for (uint32_t s = 0; s < ns; s++) out.compact[s] = comp[s];
  *dk = out;
  free(e); free(d); free(win); free(scr);
}

static int where_of(const Disk *dk, uint32_t key) {
  int w = -1;
  for (uint32_t s = 0; s < dk->nsh; s++)
    for (uint32_t i = 0; i < dk->nkeys[s]; i++) if (dk->keys[s][i] == key) w = (int)s;   // newest wins
  return w;
}

// One session: every hit key is hit `reps` times. Returns counters; updates the disk as persist() would.
static Sess session(const Impl *im, Disk *dk, const XnRepackCfg *c, int read_only, const uint32_t *hits, uint32_t nh,
                    uint32_t reps) {
  Sess st; memset(&st, 0, sizeof st);
  uint8_t *seen = calloc(NKEY, 1), opened[MAXS] = {0};
  uint32_t buf[NKEY], nbuf = 0, open[NKEY], nopen = 0, pending = 0;
  uint64_t est = 60000, cap = 512ull << 20;
  // The shard serving each key is fixed for the session (loadShards routing; this session's pipelines keep theirs).
  int *s0 = calloc(nh ? nh : 1, sizeof *s0);
  for (uint32_t h = 0; h < nh; h++) s0[h] = where_of(dk, hits[h]);
  for (uint32_t r = 0; r < reps; r++) {
    for (uint32_t h = 0; h < nh; h++) {
      uint32_t key = hits[h];
      int s = s0[h];
      CHECK(s >= 0, "hit key %u must be in a shard", key);
      if (s < 0) continue;
      if (!opened[s]) { opened[s] = 1; st.opened++; }
      XnRepackVerdict v = im->verdict(c, read_only, 0, dk->compact[s], seen[key], pending);
      if (v == XN_RP_COMPACT) st.skipped_compact++;
      else if (v == XN_RP_FULL) st.dropped++;
      else if (v == XN_RP_QUEUE) {
        seen[key] = 1; buf[nbuf++] = key; pending++; st.queued++;
        if (im->batch_ready(c, nbuf)) {   // repackRun on the background queue
          for (uint32_t i = 0; i < nbuf; i++) {
            open[nopen++] = buf[i];
            if (im->shard_full(c, nopen, est, cap)) {
              CHECK(dk->nsh < MAXS, "too many shards");
              if (dk->nsh >= MAXS) { nopen = 0; continue; }
              uint32_t ns = dk->nsh++;
              dk->compact[ns] = 1;
              for (uint32_t j = 0; j < nopen; j++) {   // persist(): newest wins, key leaves its old shard
                int old = where_of(dk, open[j]);
                if (old >= 0) {
                  for (uint32_t q = 0; q < dk->nkeys[old]; q++)
                    if (dk->keys[old][q] == open[j]) dk->keys[old][q] = dk->keys[old][--dk->nkeys[old]];
                }
                dk->keys[ns][dk->nkeys[ns]++] = open[j];
              }
              st.packed += nopen; st.shards++; nopen = 0;
            }
          }
          pending -= nbuf; nbuf = 0;
        }
      }
    }
  }
  // cacheRepackFinish: the rest of the buffer, then the partial shard if big enough.
  for (uint32_t i = 0; i < nbuf; i++) open[nopen++] = buf[i];
  CHECK(!nopen || dk->nsh < MAXS, "too many shards");
  if (nopen && dk->nsh < MAXS && im->final_keep(c, nopen)) {
    uint32_t ns = dk->nsh++;
    dk->compact[ns] = 1;
    for (uint32_t j = 0; j < nopen; j++) {
      int old = where_of(dk, open[j]);
      for (uint32_t q = 0; old >= 0 && q < dk->nkeys[old]; q++)
        if (dk->keys[old][q] == open[j]) dk->keys[old][q] = dk->keys[old][--dk->nkeys[old]];
      dk->keys[ns][dk->nkeys[ns]++] = open[j];
    }
    st.packed += nopen; st.shards++;
  } else st.dropped += nopen;
  free(seen); free(s0);
  return st;
}

static void fresh_disk(Disk *dk) {
  memset(dk, 0, sizeof *dk);
  dk->nsh = NSH;
  for (uint32_t s = 0; s < NSH; s++) {
    for (uint32_t i = 0; i < PER; i++) dk->keys[s][i] = s * PER + i;
    dk->nkeys[s] = PER;
  }
}

static void suite_sessions(const Impl *im) {
  XnRepackCfg c = im->cfg(NULL, 0, 0, 1); c.batch = c.shard_max = 50;   // 50 per compact shard (140 hits = 50 + 50 + 40)
  uint32_t hits[NSH * HITS_PER_SHARD], nh = 0;
  for (uint32_t s = 0; s < NSH; s++)
    for (uint32_t i = 0; i < HITS_PER_SHARD; i++) hits[nh++] = s * PER + i * 9;
  Disk dk; fresh_disk(&dk);
  roundtrip(im, &dk);   // a legacy cache loads unchanged
  CHECK(dk.nsh == NSH, "legacy load keeps every shard");
  for (uint32_t s = 0; s < dk.nsh; s++) CHECK(!dk.compact[s] && dk.nkeys[s] == PER, "legacy shard %u intact", s);

  // Session 1: 140 sparse hits, each 100 times -> queued exactly once each, packed into 3 compact shards.
  Sess s1 = session(im, &dk, &c, 0, hits, nh, 100);
  CHECK(s1.opened == NSH, "session 1 opens all 20 sparse shards (%u)", s1.opened);
  CHECK(s1.queued == nh, "dedup: 140 keys x 100 hits queued %u times", s1.queued);
  CHECK(s1.dropped == 0, "nothing dropped");
  CHECK(s1.packed == nh && s1.shards == 3 && s1.dropped == 0, "packed %u into %u shards (dropped %u)", s1.packed,
        s1.shards, s1.dropped);
  CHECK(s1.skipped_compact == 0, "nothing compact yet");
  roundtrip(im, &dk);
  CHECK(dk.nsh == NSH + 3, "sparse shards keep their unhit keys; 3 compact added (%u)", dk.nsh);
  for (uint32_t h = 0; h < nh; h++) {
    int w = where_of(&dk, hits[h]);
    CHECK(w >= NSH && dk.compact[w], "hit %u routes to a compact shard (%d)", hits[h], w);
  }

  // Session 2: same hits. Every one is served by a compact shard: zero queued, 3 shards opened instead of 20.
  Sess s2 = session(im, &dk, &c, 0, hits, nh, 100);
  CHECK(s2.queued == 0 && s2.packed == 0 && s2.shards == 0, "session 2 re-packs nothing (q=%u)", s2.queued);
  CHECK(s2.skipped_compact == nh * 100, "every hit skipped as compact (%u)", s2.skipped_compact);
  CHECK(s2.opened == 3, "session 2 opens 3 compact shards, not 20 (%u)", s2.opened);
  Disk before = dk;
  roundtrip(im, &dk);
  CHECK(dk.nsh == before.nsh, "idempotent manifest");

  // Session 3 hits every key of shard 0: those 57 unhit keys move too, and shard 0 empties out of the manifest.
  uint32_t all0[PER], n0 = 0;
  for (uint32_t i = 0; i < PER; i++) all0[n0++] = i;
  XnRepackCfg c64 = im->cfg(NULL, 0, 0, 1); c64.shard_max = 64;   // 57 queued < batch: one final partial shard
  Sess s3 = session(im, &dk, &c64, 0, all0, n0, 1);
  CHECK(s3.queued == PER - HITS_PER_SHARD && s3.skipped_compact == HITS_PER_SHARD, "only sparse keys queue (%u/%u)",
        s3.queued, s3.skipped_compact);
  roundtrip(im, &dk);
  CHECK(dk.nsh == NSH + 3, "shard 0 left the manifest, 1 compact shard added (%u)", dk.nsh);
  for (uint32_t i = 0; i < PER; i++) CHECK(dk.compact[where_of(&dk, i)], "key %u compact", i);

  // Read-only and kill switch: no queueing, no disk change.
  Disk ro; fresh_disk(&ro);
  Sess r = session(im, &ro, &c, 1, hits, nh, 3);
  CHECK(r.queued == 0 && r.shards == 0 && ro.nsh == NSH, "read only writes nothing");
  XnRepackCfg off = im->cfg("0", 0, 0, 1);
  Disk ko; fresh_disk(&ko);
  Sess k = session(im, &ko, &off, 0, hits, nh, 3);
  CHECK(k.queued == 0 && k.shards == 0 && ko.nsh == NSH, "kill switch writes nothing");

  // A small session (10 hits, under the 16 minimum) writes no partial shard; the keys stay sparse for later.
  Disk sm; fresh_disk(&sm);
  Sess m = session(im, &sm, &c, 0, hits, 10, 1);
  CHECK(m.queued == 10 && m.shards == 0 && m.dropped == 10 && sm.nsh == NSH, "partial under 16 is not written");
  Sess m2 = session(im, &sm, &c, 0, hits, 16, 1);
  CHECK(m2.shards == 1 && m2.packed == 16, "partial of 16 is written");
}

static uint32_t run_all(const Impl *im) {
  g_fail = 0;
  suite_manifest(im);
  suite_route(im);
  suite_verdict(im);
  suite_thresholds(im);
  suite_sessions(im);
  return g_fail;
}

// planted bugs (negative control only)

static int bad_view_trailing(const uint8_t *d, size_t len, XnManView *v) {   // accepts a grown file
  if (xn_man_view(d, len, v)) return 1;
  return len > 0 && xn_man_view(d, len - 1, v);
}
static void bad_fold_all(const XnManView *v, uint8_t *c) { memset(c, 1, v->head.shards ? v->head.shards : 1); }
static uint32_t bad_route_oldest(const XnManView *v, const uint8_t *good, uint8_t *win, uint32_t *scr) {
  uint32_t n = v->head.entries, w = 0;
  (void)scr;
  for (uint32_t i = 0; i < n; i++) {
    XnManEntry e = xn_man_entry_at(v, i);
    win[i] = 0;
    if (!good[e.shard]) continue;
    int first = 1;
    for (uint32_t j = 0; j < i; j++) {
      XnManEntry f = xn_man_entry_at(v, j);
      if (good[f.shard] && !memcmp(f.key, e.key, 32)) { first = 0; break; }
    }
    if (first) { win[i] = 1; w++; }
  }
  return w;
}
static uint32_t bad_route_ignore_good(const XnManView *v, const uint8_t *good, uint8_t *win, uint32_t *scr) {
  (void)good;
  uint8_t all[MAXS]; memset(all, 1, sizeof all);
  return xn_man_route(v, all, win, scr);
}
static uint32_t bad_route_keep_dups(const XnManView *v, const uint8_t *good, uint8_t *win, uint32_t *scr) {
  (void)scr;
  uint32_t w = 0;
  for (uint32_t i = 0; i < v->head.entries; i++) { win[i] = good[xn_man_entry_at(v, i).shard] != 0; w += win[i]; }
  return w;
}
static XnRepackCfg bad_cfg_no_kill(const char *on, int ro, int val, int dir) {
  (void)on;
  return xn_repack_cfg(NULL, ro, val, dir);
}
static XnRepackVerdict bad_verdict_no_compact(const XnRepackCfg *c, int ro, int st, int comp, int seen, uint32_t p) {
  (void)comp;
  return xn_repack_verdict(c, ro, st, 0, seen, p);
}
static XnRepackVerdict bad_verdict_no_dedup(const XnRepackCfg *c, int ro, int st, int comp, int seen, uint32_t p) {
  (void)seen;
  return xn_repack_verdict(c, ro, st, comp, 0, p);
}
static XnRepackVerdict bad_verdict_no_ro(const XnRepackCfg *c, int ro, int st, int comp, int seen, uint32_t p) {
  (void)ro;
  return xn_repack_verdict(c, 0, st, comp, seen, p);
}
static XnRepackVerdict bad_verdict_no_cap(const XnRepackCfg *c, int ro, int st, int comp, int seen, uint32_t p) {
  (void)p;
  return xn_repack_verdict(c, ro, st, comp, seen, 0);
}
static int bad_batch_off_by_one(const XnRepackCfg *c, uint32_t n) { return n > c->batch; }
static int bad_full_no_bytes(const XnRepackCfg *c, uint32_t n, uint64_t est, uint64_t cap) {
  (void)est; (void)cap;
  return n >= c->shard_max;
}
static int bad_final_off_by_one(const XnRepackCfg *c, uint32_t n) { return n > c->min_partial; }
static int bad_slow_first(const XnRepackCfg *c, uint32_t *slow, uint64_t ms) {
  if (ms < c->slow_ms) return 0;
  ++*slow;
  return 1;
}

int main(int argc, char **argv) {
  const int neg = argc > 1 && !strcmp(argv[1], "--neg");
  if (!neg) {
    uint32_t f = run_all(&REAL);
    if (f) { printf("test_cache_repack: %u FAILED\n", f); return 1; }
    printf("test_cache_repack: all checks passed\n");
    return 0;
  }
  g_quiet = 1;
  if (run_all(&REAL)) { printf("NEG CONTROL INVALID: the real helpers fail\n"); return 2; }
  Impl planted[13];
  const char *names[13] = {"view accepts trailing bytes", "fold marks every shard compact", "route: oldest wins",
                           "route ignores corrupt shards", "route keeps duplicates", "cfg ignores kill switch",
                           "verdict ignores compact", "verdict ignores dedup", "verdict ignores read only",
                           "verdict ignores backlog cap", "batch off by one", "shard_full ignores bytes",
                           "final_keep off by one"};
  for (int i = 0; i < 13; i++) { planted[i] = REAL; planted[i].name = names[i]; }
  planted[0].view = bad_view_trailing;
  planted[1].fold = bad_fold_all;
  planted[2].route = bad_route_oldest;
  planted[3].route = bad_route_ignore_good;
  planted[4].route = bad_route_keep_dups;
  planted[5].cfg = bad_cfg_no_kill;
  planted[6].verdict = bad_verdict_no_compact;
  planted[7].verdict = bad_verdict_no_dedup;
  planted[8].verdict = bad_verdict_no_ro;
  planted[9].verdict = bad_verdict_no_cap;
  planted[10].batch_ready = bad_batch_off_by_one;
  planted[11].shard_full = bad_full_no_bytes;
  planted[12].final_keep = bad_final_off_by_one;
  Impl slow = REAL; slow.name = "slow trip on first"; slow.slow_trip = bad_slow_first;
  uint32_t found = 0, total = 14;
  for (int i = 0; i < 13; i++) {
    uint32_t f = run_all(&planted[i]);
    printf("  planted %-34s %s (%u checks failed)\n", planted[i].name, f ? "CAUGHT" : "MISSED", f);
    found += f != 0;
  }
  uint32_t f = run_all(&slow);
  printf("  planted %-34s %s (%u checks failed)\n", slow.name, f ? "CAUGHT" : "MISSED", f);
  found += f != 0;
  if (found == total) printf("NEG CONTROL DETECTED ALL %u/%u\n", found, total);
  else printf("NEG CONTROL MISSED %u of %u\n", total - found, total);
  return found == total ? 1 : 0;   // 1: every planted bug was caught
}
