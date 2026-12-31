// The recorder of the texture memory's trace (include/xn_mc2rec.h): its bounded asynchronous writer and the formats of its records, CPU only. 1. Off:
// records are refused and not counted. 2. Lossless: 4 producers of 250,000 records each (1 and 8 slots mixed) against a live writer: the file holds
// every record whole, in each thread's order, no DROP, and a FOOTER with matching counts. 3. Overflow: the writer paused and a ring of 256 slots:
// producers never block, what does not fit is dropped and counted, and the file has a DROP record and the kept records whole. 4. Cost: ns a record (1
// and 4 threads) and for the walk over a 64-op stream. 5. Version 2: header and flags; WRITESET and TICKET_ITEMS split into records of 52 entries
// with `first` running on; empty drains and tickets are recorded too; item lists by thread; OBSERVE and WATCH. 6. Version 3, with a made-up heap of
// 5000 descriptors (3 chunks): HEAPCHUNK writes every chunk at the first submit, then only changed ones, with the ranges of the buffer descriptors,
// split over records of 48; DESCRANGES ties heap, root and vertex buffer notes, index buffers, arguments and sampler heap to the stream; NO_ROOTS for
// an unknown one. HOOK mode reads a written slot again at the next submit, and finds a write without a hook only at the frame check (UNHOOKED), after
// which that heap goes to SCAN, which sees it at the next submit. 7. A bounded lossless record: mem writes its map records with its lock held, and
// the drain thread may wait for that lock. With the drain stopped and the ring full, a producer that holds a lock gives up at its limit and not
// before; the lost record is counted (timeouts, dropped, bounded waits) and the trace has a DROP record. --neg: wrong expectations must fail.
#include "xn_mc2rec.h"
#include "exec.h"

#include <pthread.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static int g_pass = 0, g_fail = 0;
#define CHECK(cond, msg) do { if (cond) g_pass++; else { g_fail++; fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, msg); } } while (0)

enum { NTHREADS = 4, PER_THREAD = 250000 };

typedef struct {
  uint64_t test_recs[NTHREADS], big_recs[NTHREADS], next_seq[NTHREADS];
  uint64_t frames, drops, footers, statuses, bad, total;
  XnrecStatus footer;
} Parsed;

static uint8_t *slurp(const char *path, size_t *n) {
  FILE *f = fopen(path, "rb");
  if (!f) return NULL;
  fseek(f, 0, SEEK_END);
  long sz = ftell(f);
  fseek(f, 0, SEEK_SET);
  uint8_t *b = malloc((size_t)sz + 1);
  if (b && fread(b, 1, (size_t)sz, f) != (size_t)sz) { free(b); b = NULL; }
  fclose(f);
  *n = (size_t)sz;
  return b;
}

// TEST record: seq per thread, a = pattern; big records: XNREC_FRAME type with 432 bytes of pattern (type reused
// only in this test file).
static int parse(const char *path, Parsed *p) {
  memset(p, 0, sizeof *p);
  size_t n = 0;
  uint8_t *b = slurp(path, &n);
  if (!b || n < sizeof(XnrecFileHeader)) { free(b); return -1; }
  XnrecFileHeader fh;
  memcpy(&fh, b, sizeof fh);
  if (memcmp(fh.magic, XNREC_MAGIC, 8) || fh.version != XNREC_VERSION) { free(b); return -1; }
  size_t off = fh.header_bytes;
  while (off + sizeof(XnrecHdr) <= n) {
    XnrecHdr h;
    memcpy(&h, b + off, sizeof h);
    if (off + sizeof h + h.len > n) { p->bad++; break; }
    const uint8_t *pl = b + off + sizeof h;
    p->total++;
    if (h.type == XNREC_TEST && h.len == sizeof(XnrecTest)) {
      XnrecTest t;
      memcpy(&t, pl, sizeof t);
      if (t.thread >= NTHREADS || t.a != (t.seq * 2654435761u ^ t.thread)) p->bad++;
      else {
        if (t.seq != p->next_seq[t.thread]) p->bad++;
        p->next_seq[t.thread] = t.seq + 1;
        p->test_recs[t.thread]++;
      }
    } else if (h.type == XNREC_FRAME && h.len == XNREC_MAX_PAYLOAD) {
      uint32_t th = pl[0];
      int ok = th < NTHREADS;
      for (uint32_t i = 1; ok && i < h.len; i++) ok = pl[i] == (uint8_t)(i * 7u + th);
      if (!ok) p->bad++; else p->big_recs[th]++;
    } else if (h.type == XNREC_DROP) {
      p->drops++;
    } else if (h.type == XNREC_STATUS) {
      p->statuses++;
    } else if (h.type == XNREC_FOOTER && h.len == sizeof(XnrecStatus)) {
      p->footers++;
      memcpy(&p->footer, pl, sizeof p->footer);
    } else {
      p->bad++;
    }
    off += sizeof h + h.len;
  }
  if (off != n) p->bad++;
  free(b);
  return 0;
}

typedef struct { uint32_t th, count; uint64_t refused, max_push_ns, sent; } Prod;

static void *producer(void *arg) {
  Prod *pr = arg;
  uint8_t big[XNREC_MAX_PAYLOAD];
  big[0] = (uint8_t)pr->th;
  for (uint32_t i = 1; i < sizeof big; i++) big[i] = (uint8_t)(i * 7u + pr->th);
  uint64_t seq = 0;
  for (uint32_t i = 0; i < pr->count; i++) {
    uint64_t t0 = xnrecNowNs();
    int ok;
    if (i % 97 == 0) {
      ok = xnrecEmit(XNREC_FRAME, big, sizeof big);
    } else {
      XnrecTest t = {seq, seq * 2654435761u ^ pr->th, pr->th, 0};
      ok = xnrecEmit(XNREC_TEST, &t, sizeof t);
      if (ok) seq++;   // seq numbers only kept records, so a gap in the file is a lost kept record
    }
    uint64_t dt = xnrecNowNs() - t0;
    if (dt > pr->max_push_ns) pr->max_push_ns = dt;
    if (!ok) pr->refused++; else pr->sent++;
  }
  return NULL;
}

static void run_producers(Prod *pr, uint32_t n, uint32_t count) {
  pthread_t t[NTHREADS];
  for (uint32_t i = 0; i < n; i++) { pr[i] = (Prod){.th = i, .count = count}; pthread_create(&t[i], NULL, producer, &pr[i]); }
  for (uint32_t i = 0; i < n; i++) pthread_join(t[i], NULL);
}

static void tmp_path(char *out, size_t cap, const char *tag) {
  const char *d = getenv("TMPDIR");
  snprintf(out, cap, "%s/test_mc2rec_%d_%s.bin", d && *d ? d : "/tmp", (int)getpid(), tag);
}

static int neg = 0;

static void test_off(void) {
  XnrecTest t = {0};
  CHECK(!xnrecOn(), "off at start");
  CHECK(xnrecEmit(XNREC_TEST, &t, sizeof t) == 0, "emit refused while off");
  XnrecCounts c = xnrecCounts();
  CHECK(c.produced == 0 && c.dropped == 0, "nothing counted while off");
}

static void test_lossless(void) {
  char path[512];
  tmp_path(path, sizeof path, "lossless");
  CHECK(xnrecStart(path, 21, 0) == 0, "start (2 Mi slots)");
  Prod pr[NTHREADS];
  run_producers(pr, NTHREADS, PER_THREAD);
  XnrecCounts c = xnrecCounts();
  xnrecStop();
  Parsed p;
  CHECK(parse(path, &p) == 0, "parse lossless trace");
  uint64_t sent = 0;
  for (int i = 0; i < NTHREADS; i++) {
    sent += pr[i].sent;
    CHECK(pr[i].refused == 0, "no refused emit with a large ring");
    CHECK(p.test_recs[i] + p.big_recs[i] == pr[i].sent, "every record of every thread is in the file");
  }
  CHECK(p.bad == 0, "no corrupt or out-of-order record");
  CHECK(p.drops == 0, "no DROP record");
  CHECK(p.footers == 1 && p.footer.produced == sent && p.footer.dropped == 0, "footer counts match");
  CHECK(c.produced == sent, "live counter matches");
  fprintf(stderr, "lossless: %llu records, %llu bytes, ring high-water %llu slots, %llu status records\n",
          (unsigned long long)sent, (unsigned long long)p.footer.bytes, (unsigned long long)p.footer.ring_hwm,
          (unsigned long long)p.statuses);
  unlink(path);
}

static void test_overflow(void) {
  char path[512];
  tmp_path(path, sizeof path, "overflow");
  CHECK(xnrecStart(path, 8, XNREC_START_PAUSED) == 0, "start (256 slots, paused writer)");
  Prod pr[2];
  run_producers(pr, 2, 5000);
  uint64_t refused = pr[0].refused + pr[1].refused, sent = pr[0].sent + pr[1].sent;
  uint64_t max_ns = pr[0].max_push_ns > pr[1].max_push_ns ? pr[0].max_push_ns : pr[1].max_push_ns;
  XnrecCounts c = xnrecCounts();
  xnrecTestResume();
  usleep(20000);
  xnrecStop();
  Parsed p;
  CHECK(parse(path, &p) == 0, "parse overflow trace");
  if (neg) {
    // Wrong expectations: an overflowing ring drops nothing, and no DROP record is written.
    CHECK(refused == 0, "neg: claims nothing was dropped");
    CHECK(p.drops == 0, "neg: claims no DROP record");
    return;
  }
  CHECK(refused > 0 && sent <= 256, "a full ring refuses records");
  CHECK(c.dropped == refused, "every refused record is counted");
  CHECK(p.drops >= 1, "the trace carries a DROP record (INCOMPLETE)");
  CHECK(p.footers == 1 && p.footer.dropped == refused, "footer carries the drop count");
  CHECK(p.bad == 0, "kept records intact and in order");
  uint64_t kept = p.test_recs[0] + p.test_recs[1] + p.big_recs[0] + p.big_recs[1];
  CHECK(kept == sent, "every kept record is in the file");
  CHECK(max_ns < 5000000ull, "no push waited (max push < 5 ms with a stalled writer)");
  fprintf(stderr, "overflow: sent %llu refused %llu, max push %llu ns\n", (unsigned long long)sent,
          (unsigned long long)refused, (unsigned long long)max_ns);
  unlink(path);
}

// The cycle mem's in-lock records could close: a producer holds `mu` (mem's lock) and waits for ring space; the
// thread that frees space (the drain) waits for `mu`. Here the drain is paused (it never frees space) and a second
// thread stands for it, waiting for `mu`.
static pthread_mutex_t g_bnd_mu = PTHREAD_MUTEX_INITIALIZER;
static _Atomic int g_bnd_got;
static void *bnd_locker(void *a) {
  (void)a;
  pthread_mutex_lock(&g_bnd_mu);
  atomic_store(&g_bnd_got, 1);
  pthread_mutex_unlock(&g_bnd_mu);
  return NULL;
}
static void test_bounded(void) {
  char path[512];
  tmp_path(path, sizeof path, "bounded");
  CHECK(xnrecStart(path, 8, XNREC_START_PAUSED | XNREC_START_LOSSLESS) == 0, "start (256 slots, lossless, paused writer)");
  // Fill the ring: a zero bound gives up at once on the first record that finds it full (that one is lost too).
  uint64_t kept = 0;
  for (;;) {
    XnrecTest t = {kept, kept * 2654435761u ^ 0u, 0, 0};
    if (!xnrecEmitWithin(XNREC_TEST, &t, sizeof t, 0)) break;
    kept++;
  }
  const uint64_t to0 = xnrecLosslessTimeouts(), dr0 = xnrecCounts().dropped;
  atomic_store(&g_bnd_got, 0);
  pthread_mutex_lock(&g_bnd_mu);
  pthread_t th;
  pthread_create(&th, NULL, bnd_locker, NULL);
  const uint64_t bound = 50000000ull, t0 = xnrecNowNs();
  XnrecTest t = {kept, kept * 2654435761u ^ 0u, 0, 0};
  const int ok = xnrecEmitWithin(XNREC_TEST, &t, sizeof t, bound);   // with `mu` held
  const uint64_t took = xnrecNowNs() - t0;
  const int got_while_held = atomic_load(&g_bnd_got);
  pthread_mutex_unlock(&g_bnd_mu);
  pthread_join(th, NULL);
  const XnrecCounts c = xnrecCounts();
  const uint64_t to1 = xnrecLosslessTimeouts(), bw = xnrecLosslessWaitsBounded();
  xnrecTestResume();
  usleep(20000);
  xnrecStop();
  if (neg) {
    CHECK(ok == 1, "neg: claims a bounded emit waits until the drain frees space");
    unlink(path);
    return;
  }
  CHECK(kept > 0 && to0 == 1 && dr0 == 1, "the ring filled; the zero-bound record that found it full was lost and counted");
  CHECK(ok == 0, "a bounded producer gives up on a ring the drain does not free");
  CHECK(took >= bound && took < 2000000000ull, "it gave up at its bound, not before (and not seconds late)");
  CHECK(!got_while_held, "the lock stayed held while it waited (the cycle stood)");
  CHECK(atomic_load(&g_bnd_got) == 1, "the thread waiting for the lock got it once the producer gave up");
  CHECK(to1 == to0 + 1 && c.dropped == dr0 + 1, "the lost record is counted (timeouts, dropped)");
  CHECK(bw > 0, "its waits are counted as bounded waits");
  Parsed p;
  CHECK(parse(path, &p) == 0, "parse bounded trace");
  CHECK(p.drops >= 1, "the trace carries a DROP record (INCOMPLETE)");
  CHECK(p.footers == 1 && p.footer.dropped == 2, "footer carries both lost records");
  CHECK(p.bad == 0 && p.test_recs[0] == kept, "every kept record is in the file, in order");
  fprintf(stderr, "bounded: %llu kept, gave up after %.1f ms (bound %.1f ms), %llu bounded waits\n", (unsigned long long)kept,
          (double)took / 1e6, (double)bound / 1e6, (unsigned long long)bw);
  unlink(path);
}

static void test_cost(void) {
  char path[512];
  tmp_path(path, sizeof path, "cost");
  CHECK(xnrecStart(path, 20, 0) == 0, "start (cost)");
  enum { N = 200000 };
  XnrecItem it = {0};
  uint64_t t0 = xnrecNowNs();
  for (uint32_t i = 0; i < N; i++) { it.arrival = i; xnrecEmit(XNREC_ITEM, &it, sizeof it); }
  uint64_t one = xnrecNowNs() - t0;
  // A 64-op stream: 16 passes (2 targets each), 32 dispatches, 8 copies, 8 labels.
  ExecOp ops[64];
  ExecPass passes[16];
  ExecDispatch disp[32];
  ExecCopy copies[8];
  ExecLabel labels[8];
  memset(passes, 0, sizeof passes); memset(disp, 0, sizeof disp); memset(copies, 0, sizeof copies); memset(labels, 0, sizeof labels);
  uint32_t k = 0;
  for (uint32_t i = 0; i < 16; i++) { passes[i].color[0].texture = 10 + i; passes[i].depth.texture = 99; passes[i].draws = 20; ops[k++] = (ExecOp){EXEC_OP_PASS, i}; }
  for (uint32_t i = 0; i < 32; i++) ops[k++] = (ExecOp){EXEC_OP_DISPATCH, i};
  for (uint32_t i = 0; i < 8; i++) { copies[i].kind = EXEC_COPY_TEXTURE; copies[i].from_texture = 50 + i; copies[i].to_texture = 60 + i; ops[k++] = (ExecOp){EXEC_OP_COPY, i}; }
  for (uint32_t i = 0; i < 8; i++) { labels[i].va = 0x1000 + 8 * i; labels[i].value = i; labels[i].bytes = 8; ops[k++] = (ExecOp){EXEC_OP_LABEL, i}; }
  ExecStream s;
  memset(&s, 0, sizeof s);
  s.nops = k; s.ops = ops; s.npasses = 16; s.passes = passes; s.ndispatches = 32; s.dispatches = disp;
  s.ncopies = 8; s.copies = copies; s.nlabels = 8; s.labels = labels;
  enum { NS = 2000 };
  uint64_t t1 = xnrecNowNs();
  for (uint32_t i = 0; i < NS; i++) xnrecStreamOps(xnrecToken(), &s);
  uint64_t walk = xnrecNowNs() - t1;
  xnrecStop();
  Prod pr[NTHREADS];
  CHECK(xnrecStart(path, 22, 0) == 0, "start (cost, 4 threads)");
  uint64_t t2 = xnrecNowNs();
  run_producers(pr, NTHREADS, PER_THREAD);
  uint64_t four = xnrecNowNs() - t2;
  XnrecCounts c = xnrecCounts();
  xnrecStop();
  CHECK(c.dropped == 0, "no drop in the cost run");
  fprintf(stderr, "cost: 1 thread %.1f ns/emit (56-byte item); 4 threads %.1f ns/emit wall per record "
          "(%.1f ns per producer); operand walk %.0f ns per 64-op stream (96 operands, 8 records)\n",
          (double)one / N, (double)four / (NTHREADS * (double)PER_THREAD), (double)four / PER_THREAD,
          (double)walk / NS);
  unlink(path);
}

// v2
typedef struct {
  uint32_t version, flags;
  uint64_t ws_recs, ti_recs, obs, watch, other;
  uint32_t ws_rows[2][256], ws_tid[2][256], ws_n[2], ws_bad, ws_max_per_rec;
  uint64_t ti_arr[4][128]; uint32_t ti_n[4], ti_bad;
  XnrecObs o; XnrecWatch w;
  uint64_t gates, rescans; XnrecObs og, orc;   // The live gate's OBSERVE forms
} V2;
static int parse_v2(const char *path, V2 *v) {
  memset(v, 0, sizeof *v);
  size_t n = 0;
  uint8_t *b = slurp(path, &n);
  if (!b || n < sizeof(XnrecFileHeader)) { free(b); return -1; }
  XnrecFileHeader fh;
  memcpy(&fh, b, sizeof fh);
  v->version = fh.version; v->flags = fh.flags;
  for (size_t off = fh.header_bytes; off + sizeof(XnrecHdr) <= n;) {
    XnrecHdr h;
    memcpy(&h, b + off, sizeof h);
    const uint8_t *pl = b + off + sizeof h;
    if (off + sizeof h + h.len > n) break;
    if (h.type == XNREC_WRITESET) {
      XnrecWsHdr wh; memcpy(&wh, pl, sizeof wh);
      v->ws_recs++;
      if (wh.n > v->ws_max_per_rec) v->ws_max_per_rec = wh.n;
      uint32_t k = wh.ticket == 5 ? 0 : wh.ticket == 6 ? 1 : 2;
      if (k > 1 || h.len != sizeof wh + wh.n * sizeof(XnrecWsRow) || wh.first != v->ws_n[k]) v->ws_bad++;
      else for (uint32_t i = 0; i < wh.n && v->ws_n[k] < 256; i++) {
        XnrecWsRow r; memcpy(&r, pl + sizeof wh + i * sizeof r, sizeof r);
        v->ws_rows[k][v->ws_n[k]] = r.row; v->ws_tid[k][v->ws_n[k]++] = r.tid;
      }
    } else if (h.type == XNREC_TICKET_ITEMS) {
      XnrecTiHdr th; memcpy(&th, pl, sizeof th);
      v->ti_recs++;
      uint32_t cnt = th.n & ~XNREC_TI_FLAG_OVERFLOW, k = th.ticket >= 9 && th.ticket <= 12 ? (uint32_t)(th.ticket - 9) : 9;
      if (k > 3 || (th.n & XNREC_TI_FLAG_OVERFLOW) || h.len != sizeof th + cnt * 8u || th.first != v->ti_n[k]) v->ti_bad++;
      else for (uint32_t i = 0; i < cnt && v->ti_n[k] < 128; i++) memcpy(&v->ti_arr[k][v->ti_n[k]++], pl + sizeof th + i * 8u, 8);
    } else if (h.type == XNREC_OBSERVE && h.len == sizeof(XnrecObs)) {
      XnrecObs o; memcpy(&o, pl, sizeof o);
      if (o.flags == XNREC_OBS_GATE) { v->gates++; v->og = o; }
      else if (o.flags == XNREC_OBS_RESCAN) { v->rescans++; v->orc = o; }
      else { v->obs++; v->o = o; }
    } else if (h.type == XNREC_WATCH && h.len == sizeof(XnrecWatch)) {
      v->watch++; memcpy(&v->w, pl, sizeof v->w);
    } else if (h.type != XNREC_STATUS && h.type != XNREC_FOOTER) {
      v->other++;
    }
    off += sizeof h + h.len;
  }
  free(b);
  return 0;
}
static void *v2_items_thread(void *arg) {
  // Another thread's items never land in the main thread's ticket list.
  (void)arg;
  for (uint64_t a = 1000; a < 1010; a++) xnrecTicketNoteItem(a);
  xnrecTicketItems(12);
  return NULL;
}
static void test_v2(void) {
  char path[512];
  tmp_path(path, sizeof path, "v2");
  CHECK(xnrecStart(path, 16, XNREC_START_OBSERVE) == 0, "start (v2, observe)");
  CHECK(xnrecObserveOn(), "observe flag on");
  uint32_t rows[120], tids[120];
  for (uint32_t i = 0; i < 120; i++) { rows[i] = 100 + i; tids[i] = i % 3 ? 7000 + i : 0; }
  xnrecWriteset(5, 0, rows, tids, 100);          // a drain batch of 100 rows, then the rest (first = 100)
  xnrecWriteset(5, 100, rows + 100, tids + 100, 20);
  xnrecWriteset(6, 0, NULL, NULL, 0);            // an empty drain
  for (uint64_t a = 1; a <= 60; a++) xnrecTicketNoteItem(a);
  xnrecTicketItems(9);
  xnrecTicketItems(10);                          // nothing run since: an empty list
  xnrecTicketNoteItem(61);
  pthread_t th;
  pthread_create(&th, NULL, v2_items_thread, NULL);
  pthread_join(th, NULL);
  xnrecTicketItems(11);
  xnrecObserve(0x8100004000ull, 64, 1, 1, XNREC_SRC_CPU);
  xnrecObserveGate(0x8100005008ull, 8, 2, 2, XNREC_SRC_HOST);
  xnrecObserveRescan(XNREC_SRC_CPU);
  xnrecWatch(0x8100000000ull, 65536, 4, XNREC_R_UAV_DIRTY);
  xnrecStop();
  CHECK(!xnrecObserveOn(), "observe off after stop");
  V2 v;
  CHECK(parse_v2(path, &v) == 0, "parse v2 trace");
  CHECK(v.version == XNREC_VERSION && v.flags == (XNREC_HF_WRITESET | XNREC_HF_TICKET_ITEMS | XNREC_HF_OBSERVE |
                                                  XNREC_HF_MEP_LAST | XNREC_HF_PSO_WAIT), "header (v2 records) with flags");
  if (neg) { CHECK(v.ws_max_per_rec >= 120, "neg: claims a 120-row write set fits one record"); unlink(path); return; }
  CHECK(v.ws_bad == 0 && v.ws_n[0] == 120 && v.ws_n[1] == 0, "WRITESET rows complete, first continuous");
  CHECK(v.ws_max_per_rec == XNREC_WS_MAX, "WRITESET records hold at most 52 rows");
  int ok = 1;
  for (uint32_t i = 0; i < 120; i++) ok &= v.ws_rows[0][i] == 100 + i && v.ws_tid[0][i] == (i % 3 ? 7000 + i : 0);
  CHECK(ok, "WRITESET rows and owners in drain order");
  CHECK(v.ws_recs == 2 + 1 + 1, "WRITESET: 52+48, 20, and one empty record");
  CHECK(v.ti_bad == 0 && v.ti_n[0] == 60 && v.ti_n[1] == 0 && v.ti_n[2] == 1 && v.ti_n[3] == 10, "TICKET_ITEMS per ticket, per thread");
  ok = 1;
  for (uint32_t i = 0; i < 60; i++) ok &= v.ti_arr[0][i] == i + 1;
  CHECK(ok && v.ti_arr[2][0] == 61 && v.ti_arr[3][0] == 1000, "TICKET_ITEMS arrivals in run order");
  CHECK(v.obs == 1 && v.o.va == 0x8100004000ull && v.o.bytes == 64 && v.o.parts == 1 && v.o.access == 1 && v.o.src == XNREC_SRC_CPU, "OBSERVE payload");
  // The gate forms.
  CHECK(offsetof(XnrecObs, flags) == 18, "XnrecObs flags at byte 18");
  CHECK(v.gates == 1 && v.og.va == 0x8100005008ull && v.og.bytes == 8 && v.og.parts == 2 && v.og.access == 2 && v.og.src == XNREC_SRC_HOST,
        "OBSERVE gate payload");
  CHECK(v.rescans == 1 && v.orc.va == 0 && v.orc.bytes == 0 && v.orc.parts == 0 && v.orc.access == 0 && v.orc.src == XNREC_SRC_CPU,
        "OBSERVE rescan payload");
  CHECK(v.watch == 1 && v.w.va == 0x8100000000ull && v.w.parts == 4 && v.w.reason == XNREC_R_UAV_DIRTY, "WATCH payload");
  CHECK(v.other == 0, "no stray records");
  unlink(path);
}

// v3
#include "mem.h"
enum { HV_N = 5000 };
static const uint64_t HEAP_VA = MEM_LO + 0x10000ull;            // inside the low 4 GiB band of guest memory
static uint32_t g_heap[HV_N * 8];
typedef struct { uint64_t va; const uint8_t *p; uint64_t bytes; } FakeMem;
static int fake_read(void *ctx, uint64_t va, void *dst, uint64_t bytes) {
  const FakeMem *m = ctx;
  if (va < m->va || va + bytes > m->va + m->bytes) return 0;
  memcpy(dst, m->p + (va - m->va), bytes);
  return 1;
}
static FakeMem g_fm = {0x8000010000ull, (const uint8_t *)g_heap, sizeof g_heap};
static void put_buf(uint32_t slot, uint64_t base, uint32_t stride, uint32_t num, uint32_t oob, int swz) {
  uint32_t *w = &g_heap[slot * 8];
  memset(w, 0, 32);
  w[0] = (uint32_t)base;
  w[1] = (uint32_t)(base >> 32 & 0xffffu) | stride << 16 | (swz ? 1u << 31 : 0u);
  w[2] = num;
  w[3] = oob << 28 | 20u << 12;
}
typedef struct { uint32_t chunk, flags, n, first, nbuf, noob1, noob2, nbad, nimg, nother, nuav, nuav_oob2, nraw; uint64_t hash; XnrecRun r[256]; } HcRec;
typedef struct {
  uint32_t version, flags;
  HcRec hc[64]; uint32_t nhc, hc_recs, hc_max_per_rec, hc_bad;
  struct { uint64_t tok; uint32_t nops, flags, n; XnrecDrEnt e[64]; } dr[16]; uint32_t ndr, dr_recs, dr_max_per_rec, dr_bad;
  uint32_t sc_recs, sc_bad, sc_bytes; uint64_t sc_digest;
  uint64_t other;
} V3;
static int parse_v3(const char *path, V3 *v) {
  memset(v, 0, sizeof *v);
  size_t n = 0;
  uint8_t *b = slurp(path, &n);
  if (!b || n < sizeof(XnrecFileHeader)) { free(b); return -1; }
  XnrecFileHeader fh;
  memcpy(&fh, b, sizeof fh);
  v->version = fh.version; v->flags = fh.flags;
  for (size_t off = fh.header_bytes; off + sizeof(XnrecHdr) <= n;) {
    XnrecHdr h;
    memcpy(&h, b + off, sizeof h);
    const uint8_t *pl = b + off + sizeof h;
    if (off + sizeof h + h.len > n) break;
    if (h.type == XNREC_HEAPCHUNK) {
      XnrecHcHdr hh; memcpy(&hh, pl, sizeof hh);
      v->hc_recs++;
      if (hh.n > v->hc_max_per_rec) v->hc_max_per_rec = hh.n;
      if (h.len != sizeof hh + hh.n * sizeof(XnrecRun)) v->hc_bad++;
      HcRec *c;
      if (hh.first == 0) {
        if (v->nhc == 64) { v->hc_bad++; off += sizeof h + h.len; continue; }
        c = &v->hc[v->nhc++];
        *c = (HcRec){.chunk = hh.chunk, .flags = hh.flags, .hash = hh.hash, .nbuf = hh.nbuf, .noob1 = hh.noob1, .noob2 = hh.noob2,
                     .nbad = hh.nbad, .nimg = hh.nimg, .nother = hh.nother, .nuav = hh.nuav, .nuav_oob2 = hh.nuav_oob2, .nraw = hh.nraw};
      } else {
        c = v->nhc ? &v->hc[v->nhc - 1] : NULL;
        if (!c || c->chunk != hh.chunk || c->n != hh.first) { v->hc_bad++; off += sizeof h + h.len; continue; }
      }
      for (uint32_t i = 0; i < hh.n && c->n < 256; i++) memcpy(&c->r[c->n++], pl + sizeof hh + i * sizeof(XnrecRun), sizeof(XnrecRun));
    } else if (h.type == XNREC_DESCRANGES) {
      XnrecDrHdr dh; memcpy(&dh, pl, sizeof dh);
      v->dr_recs++;
      if (dh.n > v->dr_max_per_rec) v->dr_max_per_rec = dh.n;
      if (h.len != sizeof dh + dh.n * sizeof(XnrecDrEnt)) v->dr_bad++;
      if (dh.first == 0) {
        if (v->ndr == 16) { v->dr_bad++; off += sizeof h + h.len; continue; }
        v->dr[v->ndr].tok = dh.tok; v->dr[v->ndr].nops = dh.nops; v->dr[v->ndr].flags = dh.flags; v->dr[v->ndr].n = 0;
        v->ndr++;
      } else if (!v->ndr || v->dr[v->ndr - 1].tok != dh.tok || v->dr[v->ndr - 1].n != dh.first) {
        v->dr_bad++; off += sizeof h + h.len; continue;
      }
      for (uint32_t i = 0; i < dh.n && v->dr[v->ndr - 1].n < 64; i++)
        memcpy(&v->dr[v->ndr - 1].e[v->dr[v->ndr - 1].n++], pl + sizeof dh + i * sizeof(XnrecDrEnt), sizeof(XnrecDrEnt));
    } else if (h.type == XNREC_SHADERCODE) {
      XnrecScHdr sh; memcpy(&sh, pl, sizeof sh);
      if (h.len != sizeof sh + sh.n || sh.first != v->sc_bytes || (v->sc_recs && sh.digest != v->sc_digest)) v->sc_bad++;
      v->sc_recs++; v->sc_bytes += sh.n; v->sc_digest = sh.digest;
    } else if (h.type != XNREC_STATUS && h.type != XNREC_FOOTER && h.type != XNREC_FRAME) {
      v->other++;
    }
    off += sizeof h + h.len;
  }
  free(b);
  return 0;
}
static uint64_t chunk_hash(uint32_t c) {
  const uint32_t first = c * XNREC_DESC_CHUNK, ns = HV_N - first < XNREC_DESC_CHUNK ? HV_N - first : XNREC_DESC_CHUNK;
  uint64_t h = XNREC_H0;
  for (uint32_t i = 0; i < ns * 4u; i++) {
    uint64_t w; memcpy(&w, (const uint8_t *)g_heap + (size_t)first * 32u + (size_t)i * 8u, 8);
    h = xnrecHashStep(h, w);
  }
  return h;
}
static uint64_t combined(const uint64_t ch[3]) {
  uint64_t h = HEAP_VA ^ ((uint64_t)HV_N * XNREC_HM);
  for (int c = 0; c < 3; c++) h = xnrecHashStep(h, ch[c]);
  return h ? h : 1;
}
static const XnrecDrEnt *find_ent(const V3 *v, uint32_t d, uint32_t kind, uint32_t aux) {
  for (uint32_t i = 0; i < v->dr[d].n; i++) if (v->dr[d].e[i].kind == kind && v->dr[d].e[i].aux == aux) return &v->dr[d].e[i];
  return NULL;
}
static int has_run(const HcRec *c, uint32_t page, uint32_t pages) {
  for (uint32_t i = 0; i < c->n; i++) if (c->r[i].page == page && c->r[i].pages == pages) return 1;
  return 0;
}
static void test_v3(void) {
  char path[512];
  tmp_path(path, sizeof path, "v3");
  memset(g_heap, 0, sizeof g_heap);
  const uint64_t B = MEM_LO + 0x40000000ull;                     // 4 KiB page B >> 12
  const uint32_t P = (uint32_t)(B >> 12);
  put_buf(0, B, 0, 8192, 3, 0);                                  // raw, 2 pages
  put_buf(1, B + 0x1000, 16, 4096, 1, 0);                        // CBV-like: 64 KiB, OOB 1, overlaps the first (merged)
  put_buf(2, B + 0x100000, 4, 10, 2, 0);                         // OOB 2: UNBOUNDED, ranged too
  put_buf(3, 0x1000, 0, 4096, 3, 0);                             // 32-bit base: relocated into the heap's 4 GiB band
  put_buf(4, 0x10000, 0, 4096, 3, 0);                            // outside guest memory after relocation? no: MEM_LO|0x10000
  put_buf(5, 0x20000000000ull, 0, 4096, 3, 0);                   // masked to 40 bits: 0 -> below MEM_LO: bad
  g_heap[6 * 8 + 0] = XN_DESC_IMAGE_W0; g_heap[6 * 8 + 7] = XN_DESC_IMAGE_W7;   // an image
  put_buf(7, B + 0x200000, 64, 100, 0, 1);                       // swizzled, k = 3: (100 + 8) * 64 + 32 bytes
  put_buf(8, B, 0, 4096, 3, 0);                                  // a UAV on the raw view's first page: its own W run
  g_heap[8 * 8 + 4] = XNREC_BUFUAV_W4;
  put_buf(10, B + 0x300000, 4, 10, 2, 0);                        // a UAV with OOB 2
  g_heap[10 * 8 + 4] = XNREC_BUFUAV_W4;
  for (uint32_t i = 0; i < 100; i++) put_buf(2048 + i, B + 0x400000 + (uint64_t)i * 0x2000, 0, 16, 3, 0);  // chunk 1: 100 runs
  CHECK(xnrecStart(path, 16, XNREC_START_DESC | XNREC_START_DESC_MANUAL) == 0, "start (v3)");
  xnrecDescRanges(1, NULL);
  CHECK(!xnrecDescOn(), "DESCRANGES off until enabled");
  xnrecDescEnable(XNREC_DESC_HOOK, fake_read, &g_fm);
  CHECK(xnrecDescOn(), "DESCRANGES on");
  // A stream: 2 draws (one indexed + indirect with a count) and 1 dispatch, all on bind 0.
  ExecBind bind = {.view_heap = HEAP_VA, .nviews = HV_N, .sampler_heap = HEAP_VA + 0x200000, .nsamplers = 128};
  ExecDraw dr[40];
  memset(dr, 0, sizeof dr);
  dr[0] = (ExecDraw){.flags = EXEC_DRAW_INDEXED, .index_va = B + 0x800000, .index_bytes = 600};
  dr[1] = (ExecDraw){.flags = EXEC_DRAW_INDIRECT, .args_va = B + 0x900000, .args_stride = 16, .args_max = 4, .count_va = B + 0x901000};
  ExecDispatch dp = {.flags = 0};
  ExecStream s = {.version = EXEC_VERSION, .ndraws = 2, .ndispatches = 1, .nbinds = 1, .draws = dr, .dispatches = &dp, .binds = &bind};
  int list = 0, pso = 0, pso2 = 0;
  static uint8_t dxbc[1000];
  memcpy(dxbc, "DXBC", 4);
  for (uint32_t i = 4; i < sizeof dxbc; i++) dxbc[i] = (uint8_t)(i * 13u);
  xnrecPsoShader(&pso, 2, dxbc, sizeof dxbc);                    // first: SHADERCODE 408 + 408 + 184 bytes
  xnrecPsoShader(&pso2, 2, dxbc, sizeof dxbc);                   // same digest, another pipeline: no records
  const uint64_t dig = xnrecShaderDigest(dxbc, sizeof dxbc);
  xnrecListReset(&list);
  xnrecListPso(&list, &pso);
  xnrecListPso(&list, &pso2);                                    // same digest and slot: one entry
  int unknown_pso = 0;
  ExecStream s0 = {.version = EXEC_VERSION};
  xnrecListPso(&s0, &unknown_pso);                               // a pipeline never seen: SHADER 0 / 0xff
  xnrecListNote(&list, XNREC_DE_ROOT, 2, B + 0xa00000, 0);
  xnrecListNote(&list, XNREC_DE_ROOT, 2, B + 0xa00000, 0);         // the same root twice: one entry
  xnrecListNote(&list, XNREC_DE_RANGE, XNREC_DR_VB, B + 0xb00000, 4096);
  xnrecListClose(&list, &s);
  ExecStream sub = s;                                            // a submit runs a copy of the list's stream (gfx_queue.c:1024)
  xnrecDescRanges(11, &sub);                                     // first: chunks 0, 1, 2; notes found through the copy
  xnrecDescRanges(12, &s);                                       // unchanged: no chunk
  put_buf(2048 + 200, B + 0x700000, 0, 4096, 3, 0);              // hooked write into chunk 1
  xnrecDescWrite(HEAP_VA + (uint64_t)(2048 + 200) * 32u, 32);
  xnrecDescRanges(13, &s);                                       // chunk 1 again
  const uint64_t h13[3] = {chunk_hash(0), chunk_hash(1), chunk_hash(2)};
  put_buf(4096 + 5, B + 0x780000, 0, 4096, 3, 0);                // unhooked write into chunk 2
  xnrecDescRanges(14, &s);                                       // HOOK: not seen here
  const uint32_t found = xnrecDescCheck();                       // the frame check finds it: UNHOOKED (heap stays HOOK)
  put_buf(9, B + 0x7c0000, 0, 4096, 3, 0);                       // unhooked write into chunk 0
  const uint32_t found2 = xnrecDescCheck();                      // found by the next check, not by a submit
  for (uint32_t k = 0; k + 2 < XNREC_UNHOOKED_SCAN; k++) {       // unhooked changes up to the limit: the heap turns to SCAN
    put_buf(2048 + 300, B + 0x800000 + (uint64_t)k * 0x10000, 0, 4096, 3, 0);
    xnrecDescCheck();
  }
  put_buf(4096 + 7, B + 0x7e0000, 0, 4096, 3, 0);                // unhooked write into chunk 2: SCAN sees it at once
  xnrecDescRanges(15, &s);
  const uint64_t h15[3] = {chunk_hash(0), chunk_hash(1), chunk_hash(2)};
  ExecStream s2 = s;                                             // a stream no list closed into: NO_ROOTS
  ExecBind bind2 = bind;
  s2.binds = &bind2;
  s2.ndraws = 40; s2.ndispatches = 0;
  for (uint32_t i = 0; i < 40; i++) dr[i] = (ExecDraw){.flags = EXEC_DRAW_INDEXED, .index_va = B + 0xc00000 + i * 0x1000ull, .index_bytes = 64};
  xnrecDescRanges(16, &s2);
  xnrecStreamGone(&s);
  s.ndraws = 1;
  xnrecDescRanges(17, &s);                                       // gone: NO_ROOTS again
  ExecStream s3 = {.version = EXEC_VERSION};
  xnrecDescRanges(18, &s3);                                      // no draws or dispatches: nothing
  xnrecStop();
  CHECK(!xnrecDescOn(), "DESCRANGES off after stop");
  V3 v;
  CHECK(parse_v3(path, &v) == 0, "parse v3 trace");
  CHECK(v.version == XNREC_VERSION && v.flags == (XNREC_HF_WRITESET | XNREC_HF_TICKET_ITEMS | XNREC_HF_DESCRANGES |
                                                  XNREC_HF_MEP_LAST | XNREC_HF_PSO_WAIT), "header v3 with DESCRANGES flag");
  CHECK(v.hc_bad == 0 && v.dr_bad == 0 && v.other == 0, "v3 records well formed, continuations continuous");
  if (neg) {
    // Wrong: HOOK mode re-reads only written chunks, so the unhooked write is not in a record before tok 14's.
    CHECK(v.nhc >= 5 && v.hc[4].chunk == 2 && !(v.hc[4].flags & XNREC_HC_UNHOOKED), "neg: claims HOOK sees an unhooked change at the next submit");
    unlink(path);
    return;
  }
  const uint32_t nh = 3 + 1 + XNREC_UNHOOKED_SCAN + 1;
  CHECK(found == 1 && found2 == 1, "each frame check finds exactly the unhooked chunk");
  CHECK(v.nhc == nh, "chunks: 3 first, 1 hooked, XNREC_UNHOOKED_SCAN unhooked, 1 scanned");
  CHECK(v.hc[0].chunk == 0 && v.hc[1].chunk == 1 && v.hc[2].chunk == 2 && v.hc[3].chunk == 1 && v.hc[4].chunk == 2 && v.hc[5].chunk == 0 && v.hc[nh - 1].chunk == 2, "chunk order");
  int unh = 1;
  for (uint32_t k = 4; k + 1 < nh; k++) unh &= (v.hc[k].flags & XNREC_HC_UNHOOKED) != 0;
  CHECK(unh && !(v.hc[3].flags & XNREC_HC_UNHOOKED) && !(v.hc[nh - 1].flags & XNREC_HC_UNHOOKED), "UNHOOKED only on the frame-check finds; then SCAN at the submit");
  CHECK(v.hc_max_per_rec == XNREC_HC_MAX && v.hc[1].n == 100 && v.hc[3].n == 101, "chunk 1: 100 runs over 48-run records, then 101");
  const HcRec *c0 = &v.hc[0];
  CHECK(c0->nbuf == 8 && c0->noob1 == 1 && c0->noob2 == 2 && c0->nbad == 1 && c0->nimg == 1 && c0->nother == 0 && c0->nuav == 2 && c0->nuav_oob2 == 1, "chunk 0 counts");
  CHECK(has_run(c0, P, 17), "raw + CBV merged: pages P..P+16 (read only)");
  CHECK(has_run(c0, P, 1 | XNREC_RUN_W) && has_run(c0, P + 0x300, 1 | XNREC_RUN_W), "UAV views: W runs, not merged into the read runs");
  int order = 1;
  for (uint32_t i = 1; i < c0->n; i++) {
    const uint32_t w0 = c0->r[i - 1].pages & XNREC_RUN_W, w1 = c0->r[i].pages & XNREC_RUN_W;
    order &= w0 < w1 || (w0 == w1 && c0->r[i - 1].page + (c0->r[i - 1].pages & ~XNREC_RUN_W) < c0->r[i].page);
  }
  CHECK(order && (c0->r[c0->n - 1].pages & XNREC_RUN_W), "read runs first, then UAV runs, each sorted and merged");
  CHECK(has_run(c0, P + 0x100, 1), "OOB 2 view ranged (and counted UNBOUNDED)");
  CHECK(has_run(c0, (uint32_t)((MEM_LO + 0x1000) >> 12), 1) && has_run(c0, (uint32_t)((MEM_LO + 0x10000) >> 12), 1), "32-bit bases relocated into the heap's 4 GiB band");
  CHECK(has_run(c0, P + 0x200, (uint32_t)((((uint64_t)108 * 64 + 32) + 4095) >> 12)), "swizzled range");
  CHECK(c0->hash != 0 && v.hc[2].hash != 0, "hashes set");
  CHECK(v.hc[5].hash == h15[0] && v.hc[3].hash == h13[1] && v.hc[nh - 1].hash == h15[2] && v.hc[nh - 2].hash == h15[1], "chunk hashes are the bytes' hashes");
  CHECK(v.ndr == 7, "DESCRANGES for toks 11..17, none for a stream with no draws");
  const XnrecDrEnt *hp = find_ent(&v, 0, XNREC_DE_HEAP, HV_N);
  CHECK(hp && hp->a == HEAP_VA, "heap entry");
  const XnrecDrEnt *hp12 = find_ent(&v, 1, XNREC_DE_HEAP, HV_N), *hp13 = find_ent(&v, 2, XNREC_DE_HEAP, HV_N);
  const XnrecDrEnt *hp14 = find_ent(&v, 3, XNREC_DE_HEAP, HV_N), *hp15 = find_ent(&v, 4, XNREC_DE_HEAP, HV_N);
  CHECK(hp && hp12 && hp->b == hp12->b && hp13 && hp13->b != hp->b, "unchanged heap: same hash; changed: new hash");
  CHECK(hp13 && hp14 && hp13->b == combined(h13) && hp14->b == hp13->b, "combined hash recomputed; HOOK misses the unhooked write at tok 14");
  CHECK(hp15 && hp15->b == combined(h15), "SCAN: tok 15 names the state with every unhooked write");
  const XnrecDrEnt *rt = find_ent(&v, 0, XNREC_DE_ROOT, 2), *vb = find_ent(&v, 0, XNREC_DE_RANGE, XNREC_DR_VB);
  const XnrecDrEnt *ib = find_ent(&v, 0, XNREC_DE_RANGE, XNREC_DR_IB), *ar = find_ent(&v, 0, XNREC_DE_RANGE, XNREC_DR_ARGS);
  const XnrecDrEnt *ct = find_ent(&v, 0, XNREC_DE_RANGE, XNREC_DR_COUNT), *sh = find_ent(&v, 0, XNREC_DE_RANGE, XNREC_DR_SAMPLER_HEAP);
  CHECK(rt && rt->a == B + 0xa00000 && rt->b == 0, "root CBV: UNBOUNDED (no size)");
  CHECK(vb && vb->b == 4096 && ib && ib->a == B + 0x800000 && ib->b == 600, "VB and IB ranges");
  CHECK(ar && ar->b == 16 * 4 + 20 && ct && ct->b == 4 && sh && sh->b == 128 * 16, "indirect args, count, sampler heap");
  CHECK(v.dr[0].n == 8 && v.dr[0].nops == 3 && v.dr[0].flags == 0, "tok 11: 8 distinct entries (root and shader deduplicated), 3 bindless ops");
  const XnrecDrEnt *se = find_ent(&v, 0, XNREC_DE_SHADER, 2);
  CHECK(se && se->a == dig && se->b == 0, "SHADER entry: the pipeline's compute digest");
  uint64_t dl; memcpy(&dl, dxbc + 4, 8);
  CHECK(dig == dl && v.sc_recs == 3 && v.sc_bytes == sizeof dxbc && v.sc_bad == 0 && v.sc_digest == dig, "SHADERCODE: DXBC digest, 3 records, once per digest");
  CHECK(v.dr[5].tok == 16 && (v.dr[5].flags & XNREC_DR_NO_ROOTS) && v.dr[5].n == 42 && v.dr_max_per_rec == XNREC_DR_MAX, "unknown stream: NO_ROOTS; 42 entries over 17-entry records");
  CHECK(v.dr[6].tok == 17 && (v.dr[6].flags & XNREC_DR_NO_ROOTS), "stream gone: its notes dropped");
  unlink(path);
  // SCAN mode: an unhooked write is seen at the next submit; header flag.
  tmp_path(path, sizeof path, "v3s");
  CHECK(xnrecStart(path, 16, XNREC_START_DESC | XNREC_START_DESC_SCAN | XNREC_START_DESC_MANUAL) == 0, "start (v3 scan)");
  xnrecDescEnable(XNREC_DESC_SCAN, fake_read, &g_fm);
  s.ndraws = 2;
  xnrecDescRanges(21, &s);
  put_buf(4096 + 6, B + 0x790000, 0, 4096, 3, 0);
  xnrecDescRanges(22, &s);
  CHECK(xnrecDescCheck() == 0, "SCAN: no frame check");
  bind.nviews = 3000;                                            // the heap at the same va, now 3000 descriptors
  xnrecDescRanges(23, &s);
  xnrecDescWrite(HEAP_VA, 64);                                   // reaches the retired slot and the new one: no harm
  xnrecStop();
  CHECK(parse_v3(path, &v) == 0 && v.flags == (XNREC_HF_WRITESET | XNREC_HF_TICKET_ITEMS | XNREC_HF_DESCRANGES | XNREC_HF_DESC_SCAN |
                                                  XNREC_HF_MEP_LAST | XNREC_HF_PSO_WAIT), "scan header flags");
  CHECK(v.nhc == 6 && v.hc[3].chunk == 2 && !(v.hc[3].flags & XNREC_HC_UNHOOKED) && v.ndr == 3, "SCAN: the change is a plain chunk record before tok 22");
  CHECK(v.hc[4].chunk == 0 && v.hc[5].chunk == 1 && find_ent(&v, 2, XNREC_DE_HEAP, 3000) != NULL, "a resized heap is read whole again under its new size");
  unlink(path);
  // A heap registered at creation (xnrecDescHeap) decodes only the slots written through the API (xnrecDescWrite);
  // its other non-zero slots are counted (nraw), not ranged.
  tmp_path(path, sizeof path, "v3a");
  CHECK(xnrecStart(path, 16, XNREC_START_DESC | XNREC_START_DESC_MANUAL) == 0, "start (v3 api slots)");
  xnrecDescEnable(XNREC_DESC_HOOK, fake_read, &g_fm);
  xnrecDescHeap(HEAP_VA, HV_N);
  put_buf(0, B + 0x900000, 0, 4096, 3, 0);
  xnrecDescWrite(HEAP_VA, 32);                                   // slot 0 through the API
  uint32_t nz0 = 0;
  for (uint32_t k = 0; k < XNREC_DESC_CHUNK; k++) {
    uint32_t any = 0;
    for (int j = 0; j < 8; j++) any |= g_heap[k * 8 + j];
    nz0 += any != 0;
  }
  bind.nviews = HV_N;
  s.ndraws = 1;
  xnrecDescRanges(31, &s);
  xnrecStop();
  CHECK(parse_v3(path, &v) == 0 && v.nhc == 3 && v.hc[0].chunk == 0, "api: every chunk read once");
  CHECK(v.hc[0].nbuf == 1 && v.hc[0].nraw == nz0 - 1 && v.hc[0].n == 1 && v.hc[0].r[0].page == (uint32_t)((B + 0x900000) >> 12),
        "api: only the API-written slot is ranged, the rest counted raw");
  CHECK(v.hc[1].nbuf == 0 && v.hc[1].n == 0 && v.hc[1].nraw > 0, "api: an unwritten chunk ranges nothing");
  unlink(path);
  // Cost: a heap of 1.2 M descriptors, as the game's (1245184), one buffer view in 64, unchanged at a submit: SCAN reads all of it every time; HOOK
  // reads nothing; the frame check reads it.
  enum { BIG = 1245184, REPS = 20 };
  uint32_t *big = calloc((size_t)BIG * 8u, 4);
  CHECK(big != NULL, "big heap");
  if (!big) return;
  for (uint32_t i = 0; i < BIG; i += 64) {
    uint32_t *w = &big[(size_t)i * 8u];
    const uint64_t va = B + (uint64_t)i * 256u;
    w[0] = (uint32_t)va; w[1] = (uint32_t)(va >> 32 & 0xffffu); w[2] = 256; w[3] = 3u << 28 | 20u << 12;
  }
  FakeMem fb = {HEAP_VA, (const uint8_t *)big, (uint64_t)BIG * 32u};
  ExecBind bb = {.view_heap = HEAP_VA, .nviews = BIG};
  ExecStream sb = {.version = EXEC_VERSION, .ndispatches = 1, .nbinds = 1, .dispatches = &dp, .binds = &bb};
  double ns[4];
  for (int mode = 0; mode < 4; mode++) {
    tmp_path(path, sizeof path, "v3c");
    CHECK(xnrecStart(path, 20, XNREC_START_DESC | XNREC_START_DESC_MANUAL) == 0, "start (v3 cost)");
    xnrecDescEnable(mode == 1 ? XNREC_DESC_SCAN : XNREC_DESC_HOOK, fake_read, &fb);
    xnrecDescRanges(1, &sb);                                     // the first read of every chunk
    const uint64_t t0 = xnrecNowNs();
    for (int r = 0; r < REPS; r++) {
      if (mode == 2) xnrecDescCheck();
      else {
        if (mode == 3)                                             // 8 chunks written through the API per submit
          for (uint32_t k = 0; k < 8; k++) xnrecDescWrite(HEAP_VA + ((uint64_t)(r * 8 + k) % 608) * 65536u, 32);
        xnrecDescRanges(2 + (uint64_t)r, &sb);
      }
    }
    ns[mode] = (double)(xnrecNowNs() - t0) / REPS;
    xnrecStop();
    unlink(path);
  }
  fprintf(stderr, "v3 cost, %u-descriptor heap unchanged: HOOK submit %.1f us, SCAN submit %.1f us, HOOK whole-heap check %.1f us; HOOK submit after 8 chunk writes %.1f us\n",
          (unsigned)BIG, ns[0] / 1e3, ns[1] / 1e3, ns[2] / 1e3, ns[3] / 1e3);
  CHECK(ns[3] < ns[1] / 20, "a submit re-reads only the written chunks (8 of 608)");
  CHECK(ns[0] < ns[1], "HOOK submit cheaper than SCAN submit");
  free(big);
}

// No lock of the recorder may be held while guest memory is read. A reader stops the check of the whole heap (a host bracket that waits for a page
// another thread holds) until a submit on another thread has finished its DESCRANGES. With a lock held across the read, the submit would wait for the
// check and the check for the submit. The submit must finish while the check still waits.
static pthread_mutex_t g_blk_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_blk_cv = PTHREAD_COND_INITIALIZER;
static int g_blk_armed, g_blk_in, g_blk_released;
static pthread_t g_blk_thread;
static int blocking_read(void *ctx, uint64_t va, void *dst, uint64_t bytes) {
  pthread_mutex_lock(&g_blk_mu);
  if (g_blk_armed && pthread_equal(pthread_self(), g_blk_thread)) {
    g_blk_in = 1;
    pthread_cond_broadcast(&g_blk_cv);
    while (!g_blk_released) pthread_cond_wait(&g_blk_cv, &g_blk_mu);
  }
  pthread_mutex_unlock(&g_blk_mu);
  return fake_read(ctx, va, dst, bytes);
}
static int g_blk_timeout, g_blk_stop;
static void *watchdog(void *arg) {
  (void)arg;
  struct timespec ts;
  clock_gettime(CLOCK_REALTIME, &ts);
  ts.tv_sec += 2;
  pthread_mutex_lock(&g_blk_mu);
  while (!g_blk_stop && !g_blk_released)
    if (pthread_cond_timedwait(&g_blk_cv, &g_blk_mu, &ts)) { g_blk_timeout = 1; g_blk_released = 1; pthread_cond_broadcast(&g_blk_cv); break; }
  pthread_mutex_unlock(&g_blk_mu);
  return NULL;
}
static void *check_thread(void *arg) {
  (void)arg;
  pthread_mutex_lock(&g_blk_mu);
  g_blk_thread = pthread_self();
  pthread_mutex_unlock(&g_blk_mu);
  xnrecDescCheck();
  return NULL;
}
static void test_v3_contention(void) {
  char path[512];
  tmp_path(path, sizeof path, "v3k");
  CHECK(xnrecStart(path, 16, XNREC_START_DESC | XNREC_START_DESC_MANUAL) == 0, "start (v3 contention)");
  xnrecDescEnable(XNREC_DESC_HOOK, blocking_read, &g_fm);
  ExecBind bind = {.view_heap = HEAP_VA, .nviews = HV_N};
  ExecDispatch dp = {0};
  ExecStream s = {.version = EXEC_VERSION, .ndispatches = 1, .nbinds = 1, .dispatches = &dp, .binds = &bind};
  xnrecDescRanges(1, &s);                                        // the heap is known and read once
  g_blk_armed = 1; g_blk_in = 0; g_blk_released = 0; g_blk_timeout = 0; g_blk_stop = 0;
  pthread_t th;
  pthread_create(&th, NULL, check_thread, NULL);
  pthread_mutex_lock(&g_blk_mu);
  while (!g_blk_in) {                                            // the check thread is inside its read
    struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts); ts.tv_sec += 1;
    if (pthread_cond_timedwait(&g_blk_cv, &g_blk_mu, &ts)) break;
  }
  pthread_mutex_unlock(&g_blk_mu);
  CHECK(g_blk_in, "the check is blocked inside its guest read");
  put_buf(2048 + 400, 0x8040000000ull, 0, 4096, 3, 0);
  xnrecDescWrite(HEAP_VA + (uint64_t)(2048 + 400) * 32u, 32);
  const uint64_t t0 = xnrecNowNs();
  // The submit runs on this thread; with a lock held across the check's read it would never return. A watchdog
  // releases the reader after 2 s (so the process ends) and marks the time out: then the check below fails.
  pthread_t wd;
  pthread_create(&wd, NULL, watchdog, NULL);
  xnrecDescRanges(2, &s);
  const uint64_t dt = xnrecNowNs() - t0;
  pthread_mutex_lock(&g_blk_mu);
  const int timed_out = g_blk_timeout;
  g_blk_released = 1;
  g_blk_armed = 0;
  g_blk_stop = 1;
  pthread_cond_broadcast(&g_blk_cv);
  pthread_mutex_unlock(&g_blk_mu);
  pthread_join(th, NULL);
  pthread_join(wd, NULL);
  xnrecStop();
  CHECK(!timed_out && dt < 2000000000ull, "a submit finishes while the whole-heap check is blocked in its read");
  fprintf(stderr, "v3 contention: submit during a blocked check took %.1f us\n", dt / 1e3);
  unlink(path);
}

// ---- v3 LOG mode: heaps from the descriptor API's writes; nothing read, hashed or decoded in the runtime --------
static void put_words(uint32_t *w, uint64_t base, uint32_t stride, uint32_t num, uint32_t oob, int uav) {
  memset(w, 0, 32);
  w[0] = (uint32_t)base; w[1] = (uint32_t)(base >> 32 & 0xffffu) | stride << 16; w[2] = num; w[3] = oob << 28 | 20u << 12;
  if (uav) w[4] = XNREC_BUFUAV_W4;
}
typedef struct { uint32_t heaps, writes, bytes, dr, dr_heap_b0, hc, other; uint64_t heap_va, heap_n; } VL;
static void parse_log(const char *path, VL *v) {
  memset(v, 0, sizeof *v);
  size_t n = 0;
  uint8_t *b = slurp(path, &n);
  if (!b) return;
  XnrecFileHeader fh;
  memcpy(&fh, b, sizeof fh);
  for (size_t off = fh.header_bytes; off + sizeof(XnrecHdr) <= n;) {
    XnrecHdr h;
    memcpy(&h, b + off, sizeof h);
    const uint8_t *pl = b + off + sizeof h;
    if (off + sizeof h + h.len > n) break;
    if (h.type == XNREC_DESCHEAP) { XnrecU64x2 u; memcpy(&u, pl, sizeof u); v->heaps++; v->heap_va = u.a; v->heap_n = u.b; }
    else if (h.type == XNREC_DESCWRITE) { XnrecDwHdr d; memcpy(&d, pl, sizeof d); v->writes++; v->bytes += d.n; }
    else if (h.type == XNREC_DESCRANGES) {
      XnrecDrHdr d; memcpy(&d, pl, sizeof d);
      v->dr += d.first == 0;
      for (uint32_t i = 0; i < d.n; i++) {
        XnrecDrEnt e; memcpy(&e, pl + sizeof d + i * sizeof e, sizeof e);
        if (e.kind == XNREC_DE_HEAP && e.b == 0) v->dr_heap_b0++;
      }
    } else if (h.type == XNREC_HEAPCHUNK) v->hc++;
    else if (h.type != XNREC_STATUS && h.type != XNREC_FOOTER && h.type != XNREC_SHADERCODE) v->other++;
    off += sizeof h + h.len;
  }
  free(b);
}
static void test_v3_log(void) {
  char path[512];
  tmp_path(path, sizeof path, "v3l");
  CHECK(xnrecStart(path, 18, XNREC_START_DESC | XNREC_START_DESC_LOG | XNREC_START_DESC_MANUAL) == 0, "start (v3 log)");
  xnrecDescEnable(XNREC_DESC_LOG, NULL, NULL);
  CHECK(xnrecDescOn(), "LOG needs no reader");
  const uint64_t HV = MEM_LO + 0x200000ull, B = MEM_LO + 0x40000000ull;
  xnrecDescHeap(HV, 5000);
  uint32_t w[8];
  put_words(w, B, 0, 8192, 3, 0);            xnrecDescWriteBytes(HV + 0 * 32, w, 32);     // raw SRV: 2 pages
  put_words(w, B + 0x100000, 4, 1024, 3, 1); xnrecDescWriteBytes(HV + 1 * 32, w, 32);     // UAV: 1 page
  put_words(w, B + 0x200000, 0, 4096, 3, 0); xnrecDescWriteBytes(HV + 4999 * 32, w, 32);  // the last slot
  static uint32_t run[8 * 40];                                                           // a 40-descriptor copy
  for (uint32_t k = 0; k < 40; k++) put_words(&run[k * 8], B + 0x400000 + (uint64_t)k * 0x2000, 0, 16, 3, 0);
  xnrecDescWriteBytes(HV + 2048 * 32, run, sizeof run);
  xnrecDescWriteBytes(HV + 5000 * 32, w, 32);                                            // past the heap: nothing
  xnrecDescWriteBytes(MEM_LO + 0x100000, w, 32);                                         // another heap: nothing
  int list = 0;
  ExecBind bind = {.view_heap = HV, .nviews = 5000};
  ExecDispatch dp = {0};
  ExecStream s = {.version = EXEC_VERSION, .ndispatches = 1, .nbinds = 1, .dispatches = &dp, .binds = &bind};
  xnrecListReset(&list);
  xnrecListNote(&list, XNREC_DE_ROOT, 3, B + 0x800000, 0);
  xnrecListClose(&list, &s);
  xnrecDescRanges(1, &s);
  xnrecStop();
  VL v;
  parse_log(path, &v);
  CHECK(v.heaps == 1 && v.heap_va == HV && v.heap_n == 5000, "LOG: DESCHEAP at registration");
  CHECK(v.writes == 3 + 4 && v.bytes == 3 * 32 + sizeof run, "LOG: DESCWRITE for heap writes only, 416-byte records");
  CHECK(v.dr == 1 && v.dr_heap_b0 == 1 && v.hc == 0 && v.other == 0, "LOG: DESCRANGES names the heap with b 0, no HEAPCHUNK");
  unlink(path);

  // Cost at the game's size (79 submits a frame, 1.2 M-descriptor heap, 188 chunks changed a
  // frame): a frame of 2,000 descriptor writes over 188 chunks and 79 submits, each with 115 list notes. HOOK (with
  // an in-memory reader: the game's reads cost more) against LOG, per frame.
  enum { BIG = 1245184, FRAMES = 10, ITEMS = 79, WRITES = 2000, NOTES = 115 };
  uint32_t *big = calloc((size_t)BIG * 8u, 4);
  if (!big) { CHECK(0, "big heap"); return; }
  FakeMem fb = {HEAP_VA, (const uint8_t *)big, (uint64_t)BIG * 32u};
  ExecBind bb = {.view_heap = HEAP_VA, .nviews = BIG};
  ExecStream sb = {.version = EXEC_VERSION, .ndispatches = 1, .nbinds = 1, .dispatches = &dp, .binds = &bb};
  double per_frame[2];
  for (int mode = 0; mode < 2; mode++) {
    tmp_path(path, sizeof path, "v3lc");
    CHECK(xnrecStart(path, 22, XNREC_START_DESC | XNREC_START_DESC_MANUAL | (mode ? XNREC_START_DESC_LOG : 0)) == 0, "start (v3 log cost)");
    xnrecDescEnable(mode ? XNREC_DESC_LOG : XNREC_DESC_HOOK, fake_read, &fb);
    xnrecDescHeap(HEAP_VA, BIG);
    int lst = 0;
    xnrecListReset(&lst);
    for (uint32_t k = 0; k < NOTES; k++) xnrecListNote(&lst, k % 3 ? XNREC_DE_SHADER : XNREC_DE_ROOT, k % 3 ? 2u : 3u, 0x1000ull + k, 0);
    xnrecListClose(&lst, &sb);
    xnrecDescRanges(1, &sb);                                      // the first read of every chunk (HOOK)
    uint64_t tok = 2, total = 0;
    uint32_t seed = 1;
    for (int f = 0; f < FRAMES; f++) {
      const uint64_t t0 = xnrecNowNs();
      for (int i = 0; i < ITEMS; i++) {
        for (int k = 0; k < WRITES / ITEMS; k++) {
          seed = seed * 1103515245u + 12345u;
          const uint32_t slot = (seed >> 8) % (188u * XNREC_DESC_CHUNK);
          put_words(&big[(size_t)slot * 8u], B + (uint64_t)slot * 4096u, 0, 4096, 3, 0);
          xnrecDescWriteBytes(HEAP_VA + (uint64_t)slot * 32u, &big[(size_t)slot * 8u], 32);
        }
        xnrecDescRanges(tok++, &sb);
      }
      total += xnrecNowNs() - t0;
    }
    per_frame[mode] = (double)total / FRAMES;
    xnrecStop();
    unlink(path);
  }
  free(big);
  fprintf(stderr, "v3 game-scale frame (79 submits, 2000 descriptor writes, 115 notes each): HOOK %.2f ms, LOG %.3f ms\n",
          per_frame[0] / 1e6, per_frame[1] / 1e6);
  CHECK(per_frame[1] < 2e6, "LOG: a game-scale frame costs under 2 ms on the submit path");
}

// Game records: a scan is recorded as changes since the one before it, split over records, and off by default.
static void test_game(void) {
  char path[512];
  tmp_path(path, sizeof path, "game");
  CHECK(xnrecStart(path, 12, 0) == 0, "start (no game)");
  CHECK(!xnrecGameOn() && !xnrecPaOn() && !xnrecScanBegin(100), "game records are off by default");
  xnrecStop();
  CHECK(xnrecStart(path, 12, XNREC_START_GAME) == 0, "start (game)");
  CHECK(xnrecGameOn() && xnrecPaOn(), "game turns the map page lists on");
  enum { ROWS = 1000, NSCAN = 4 };
  CHECK(xnrecScanBegin(ROWS) == 1, "scan 1");
  CHECK(xnrecScanBegin(ROWS) == 0, "an overlapping scan is refused");
  for (uint32_t i = 1; i <= 120; i++) { xnrecScanRow(i, 7); xnrecScanRow(i, 7); }
  xnrecScanRow(ROWS, 7);                                            // out of range: ignored
  xnrecScanEnd(1);
  CHECK(xnrecScanBegin(ROWS) == 1, "scan 2");                       // nothing changed
  for (uint32_t i = 1; i <= 120; i++) xnrecScanRow(i, 7);
  xnrecScanEnd(1);
  CHECK(xnrecScanBegin(ROWS) == 1, "scan 3");                       // 5 is gone, 6 has a new generation, 999 is new
  for (uint32_t i = 1; i <= 120; i++) if (i != 5) xnrecScanRow(i, i == 6 ? 8 : 7);
  xnrecScanRow(999, 1);
  xnrecScanEnd(0);
  CHECK(xnrecScanBegin(ROWS) == 1, "scan 4");
  xnrecScanEnd(1);                                                  // everything is gone
  xnrecStop();
  size_t n = 0;
  uint8_t *b = slurp(path, &n);
  XnrecFileHeader fh = {0};
  if (b && n >= sizeof fh) memcpy(&fh, b, sizeof fh);
  CHECK(fh.flags & XNREC_HF_GAME, "header flag");
  uint32_t recs[NSCAN + 1] = {0}, rows[NSCAN + 1] = {0}, last[NSCAN + 1] = {0}, gone[NSCAN + 1] = {0}, exact[NSCAN + 1] = {0}, third = 0;
  for (size_t off = sizeof fh; b && off + sizeof(XnrecHdr) <= n;) {
    XnrecHdr h;
    memcpy(&h, b + off, sizeof h);
    if (h.type == XNREC_SCAN) {
      XnrecScanHdr sh;
      memcpy(&sh, b + off + sizeof h, sizeof sh);
      const int ok = sh.scan >= 1 && sh.scan <= NSCAN && h.len == sizeof sh + sh.n * sizeof(XnrecScanEnt);
      CHECK(ok, "SCAN header and length");
      if (!ok) break;
      recs[sh.scan]++; rows[sh.scan] += sh.n;
      last[sh.scan] += (sh.flags & XNREC_SCF_LAST) != 0;
      exact[sh.scan] += (sh.flags & XNREC_SCF_EXACT) != 0;
      for (uint32_t i = 0; i < sh.n; i++) {
        XnrecScanEnt e;
        memcpy(&e, b + off + sizeof h + sizeof sh + i * sizeof e, sizeof e);
        gone[sh.scan] += (e.row & XNREC_SCE_GONE) != 0;
        if (sh.scan == 3) third += (e.row == (5u | XNREC_SCE_GONE) && e.gen == 7) || (e.row == 6 && e.gen == 8) || (e.row == 999 && e.gen == 1);
      }
    }
    off += sizeof h + h.len;
  }
  CHECK(recs[1] == 3 && rows[1] == 120 && gone[1] == 0 && exact[1] == 3, "first scan: every row, over three records");
  CHECK(recs[2] == 1 && rows[2] == 0, "unchanged scan: one empty record");
  CHECK(recs[3] == 1 && rows[3] == 3 && third == 3 && exact[3] == 0, "only the changes, and not exact");
  CHECK(rows[4] == 120 && gone[4] == 120, "empty scan: every row is gone");
  CHECK(last[1] == 1 && last[2] == 1 && last[3] == 1 && last[4] == 1, "one last record per scan");
  free(b);
  unlink(path);
}

int main(int argc, char **argv) {
  if (argc > 1 && strcmp(argv[1], "--neg") == 0) {
    neg = 1;
    test_overflow();
    test_v2();
    test_v3();
    test_bounded();
    fprintf(stderr, "test_mc2rec --neg: %d of 5 wrong expectations failed\n", g_fail);
    return g_fail == 5 ? 1 : 0;
  }
  test_off();
  test_lossless();
  test_overflow();
  test_bounded();
  test_cost();
  test_v2();
  test_v3();
  test_v3_contention();
  test_v3_log();
  test_game();
  fprintf(stderr, "test_mc2rec: %d passed, %d failed\n", g_pass, g_fail);
  return g_fail ? 1 : 0;
}
