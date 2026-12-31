// The pages and rows that a ticket's shaders wrote, as the CPU reads them (xnRp*): draining a slot, its summary level, clearing, reuse of the ring,
// the shared overflow slot (MERGED, drained at its last user), the UAV rows, and the records in the trace. CPU only. --neg: planted faults must be
// caught; prints "rawpages --neg: all n/n planted faults caught", exit 1.
#include "xn_mc2rec.h"
#include "xn_rawpages.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static int g_fail;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); g_fail++; } } while (0)

static uint64_t rng = 0x9e3779b97f4a7c15ull;
static uint32_t rnd(void) { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return (uint32_t)(rng >> 16); }
static double now_us(void) { struct timespec t; clock_gettime(CLOCK_UPTIME_RAW, &t); return (double)t.tv_sec * 1e6 + (double)t.tv_nsec / 1e3; }

static uint64_t nonzero_words(const uint32_t *slot) {
  uint64_t n = 0;
  for (size_t k = XN_RP_HDR_WORDS; k < XN_RP_SLOT_WORDS; k++) n += slot[k] != 0;
  return n;
}
static int all_zero(const uint32_t *slot) {
  for (size_t k = 0; k < XN_RP_SLOT_WORDS; k++) if (slot[k]) return 0;
  return 1;
}
static int cmpu(const void *a, const void *b) { uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b; return x < y ? -1 : x > y; }

// Expected runs of a page list (aperture pages), as the drain must produce them (VA >> 14 numbering).
static uint32_t expect_runs(uint32_t *pages, uint32_t n, uint32_t wbit, XnRpRun *out) {
  qsort(pages, n, sizeof *pages, cmpu);
  uint32_t m = 0;
  const uint32_t p0 = (uint32_t)(XN_RP_BASE >> XN_RP_PAGE_SHIFT);
  for (uint32_t i = 0; i < n; i++) {
    if (i && pages[i] == pages[i - 1]) continue;
    if (m && out[m - 1].page + (out[m - 1].pages & ~XN_RP_RUN_W) == p0 + pages[i]) out[m - 1].pages++;
    else out[m++] = (XnRpRun){p0 + pages[i], 1u | wbit};
  }
  return m;
}

// One round: mark R and W page lists, drain, compare. neg: 1 plant a page bit without its summary bit (the drain must
// miss it and the zero check must see it), 2 drop one expected run, 3 count one cleared word too many.
static void round_check(uint32_t *slot, uint32_t nr, uint32_t nw, int clustered, int neg, int *caught) {
  uint32_t *pr = malloc((nr + 1) * 4), *pw = malloc((nw + 1) * 4);
  for (uint32_t i = 0; i < nr; i++) pr[i] = clustered ? (0x123456u + (rnd() % 4096u)) % XN_RP_PAGES : rnd() % XN_RP_PAGES;
  for (uint32_t i = 0; i < nw; i++) pw[i] = clustered ? (0x200000u + (rnd() % 600u)) : rnd() % XN_RP_PAGES;
  if (nr) { pr[0] = 0; if (nr > 1) pr[1] = XN_RP_PAGES - 1; }
  for (uint32_t i = 0; i < nr; i++) xnRpMark(slot, 0, pr[i]);
  for (uint32_t i = 0; i < nw; i++) xnRpMark(slot, 1, pw[i]);
  if (neg == 1) slot[XN_RP_HDR_WORDS + 2u + 777u] = 4u;  // a table key with no list entry (a win that skipped the append)
  slot[0] |= nr % 2 ? XN_RP_F_UNMEASURED : 0u;
  (void)nonzero_words;
  XnRpRun *want = malloc((nr + nw + 2) * sizeof *want);
  uint32_t mr = expect_runs(pr, nr, 0u, want), mw = expect_runs(pw, nw, XN_RP_RUN_W, want + mr);
  uint32_t m = mr + mw;
  uint64_t nz = 0;  // distinct pages inserted = table words the drain must clear
  for (uint32_t r = 0; r < m; r++) nz += want[r].pages & ~XN_RP_RUN_W;
  if (neg == 2 && m) m--;
  XnRpRun *got = malloc(XN_RP_MAX_RUNS * sizeof *got);
  XnRpDrain d;
  double t0 = now_us();
  xnRpDrainSlot(slot, got, XN_RP_MAX_RUNS, &d);
  double t1 = now_us();
  if (neg == 3) d.cleared_words++;
  int before = g_fail;
  CHECK(d.nruns == m && !memcmp(got, want, m * sizeof *got), "runs: got %u want %u", d.nruns, m);
  CHECK(d.nruns_r == mr, "R runs %u want %u", d.nruns_r, mr);
  CHECK(d.cleared_words == nz, "cleared %llu words, touched %llu", (unsigned long long)d.cleared_words, (unsigned long long)nz);
  CHECK(all_zero(slot), "slot not all zero after drain");
  CHECK(!d.trunc && !d.coarse, "unexpected trunc %u / coarse fallback %u", d.trunc, d.coarse);
  CHECK((d.flags & XN_RP_F_UNMEASURED) == (nr % 2 ? XN_RP_F_UNMEASURED : 0u), "header flags %u", d.flags);
  uint32_t np = 0;
  for (uint32_t i = 0; i < d.nruns; i++) np += got[i].pages & ~XN_RP_RUN_W;
  CHECK(np == d.npages_r + d.npages_w, "page totals %u vs %u+%u", np, d.npages_r, d.npages_w);
  if (!neg) printf("  drain R %u pages/%u runs, W %u/%u, cleared %llu words: %.1f us\n", d.npages_r, mr, d.npages_w, mw, (unsigned long long)d.cleared_words, t1 - t0);
  if (neg && g_fail > before) { (*caught)++; g_fail = before; }
  if (neg == 1) memset(slot, 0, XN_RP_SLOT_BYTES);
  free(pr); free(pw); free(want); free(got);
}

static int g_flag;  // XNATIVE_RAWPAGES as the ring sees it (strong over xn_rawpages.c's weak 0): 2 = W only
int xnRawpagesFlag(void) { return g_flag; }
static uint32_t *g_cpu_of[XN_RP_SLOTS];  // slot index -> CPU memory (gpu = 0x1000000 * (index + 1))
static int fake_alloc(void *ctx, uint32_t index, XnRpMem *out) {
  int *fail_at = ctx;
  if (fail_at && (int)index == *fail_at) return 0;
  out->cpu = calloc(XN_RP_SLOT_WORDS, 4);
  out->gpu = 0x1000000ull * (index + 1);
  g_cpu_of[index] = out->cpu;
  return out->cpu != NULL;
}
static uint32_t *cpu_of(uint64_t gpu) { return gpu ? g_cpu_of[gpu / 0x1000000ull - 1] : NULL; }

// The record stream of a short ring run, read back from the trace file.
// A ticket end as exec.c records it: TICKET_END, then the ticket's RAWPAGES set (xnRpEnded).
static void end_ticket(uint64_t t, int failed) {
  XnrecTicket r = {t, 0u, failed ? XNREC_TC_FAILED : 0u};
  xnrecEmit(XNREC_TICKET_END, &r, sizeof r);
  xnRpEnded(t, failed);
}
static const char *g_keep;  // --keep FILE: leave the ring run's trace there (the Rust reader checks it: xn row rawpages)
static void ring_and_records(int neg, int *caught) {
  char path[1024] = "/tmp/xn_rawpages_test_XXXXXX";
  if (g_keep && !neg) snprintf(path, sizeof path, "%s", g_keep);
  else {
    int fd = mkstemp(path);
    if (fd < 0) { printf("FAIL mkstemp\n"); g_fail++; return; }
    close(fd);
  }
  CHECK(xnrecStart(path, 12, 0) == 0, "xnrecStart");
  xnRpRingReset();
  int fail_at = 5;
  xnRpRingInit(XN_RP_SLOTS, fake_alloc, &fail_at);
  uint64_t gpu[XN_RP_SLOTS + 2];
  for (uint64_t t = 1; t <= XN_RP_SLOTS + 1; t++) gpu[t] = xnRpAcquire(t);
  XnRpCounters c = xnRpCounters();
  int before = g_fail;
  // 126 regular slots (slot 5 fails to allocate: 125) and 2 overflow slots made at init. 129 tickets: 125
  // on regular slots, the last 4 share overflow slot 0 (MERGED), no NOSLOT, nothing blocks.
  const uint64_t ovf0 = 0x1000000ull * (XN_RP_SLOTS - XN_RP_OVF + 1);
  CHECK(c.allocated == XN_RP_SLOTS - 1 && c.alloc_failed >= 1, "allocated %llu failed %llu", (unsigned long long)c.allocated, (unsigned long long)c.alloc_failed);
  CHECK(c.noslot == (neg == 4 ? 2u : 0u) && c.merged == 4, "noslot %llu merged %llu", (unsigned long long)c.noslot, (unsigned long long)c.merged);
  CHECK(gpu[XN_RP_SLOTS + 1] == ovf0 && gpu[XN_RP_SLOTS - 2] == ovf0 && gpu[XN_RP_SLOTS - 3] != ovf0 && gpu[1] != 0, "overflow tickets: %llx %llx want %llx",
        (unsigned long long)gpu[XN_RP_SLOTS + 1], (unsigned long long)gpu[XN_RP_SLOTS - 2], (unsigned long long)ovf0);
  end_ticket(XN_RP_SLOTS + 1, 0);  // an overflow user (not the last: a snapshot)
  end_ticket(1, 1);                // drained (empty), FAILED
  uint64_t again = xnRpAcquire(500);
  CHECK(again == gpu[1], "ring reuse: ticket 500 got %llx, want ticket 1's freed slot %llx", (unsigned long long)again, (unsigned long long)gpu[1]);
  end_ticket(500, 0);
  for (uint64_t t = 2; t <= XN_RP_SLOTS; t++) end_ticket(t, 0);
  c = xnRpCounters();
  CHECK(c.tickets == XN_RP_SLOTS + 2 && c.ovf_drains == 1 && c.ovf_snapshots == 3, "tickets %llu overflow drains %llu snapshots %llu",
        (unsigned long long)c.tickets, (unsigned long long)c.ovf_drains, (unsigned long long)c.ovf_snapshots);
  xnrecStop();
  // read the records back
  FILE *f = fopen(path, "rb");
  uint8_t *b = NULL;
  long sz = 0;
  if (f) { fseek(f, 0, SEEK_END); sz = ftell(f); fseek(f, 0, SEEK_SET); b = malloc((size_t)sz); if (fread(b, 1, (size_t)sz, f) != (size_t)sz) sz = 0; fclose(f); }
  if (!g_keep || neg) unlink(path);
  uint32_t ncfg = 0, nlast = 0, noslot = 0, failedf = 0, merged = 0;
  if (b && sz > 64) {
    size_t off = ((XnrecFileHeader *)b)->header_bytes;
    while (off + 16 <= (size_t)sz) {
      XnrecHdr h;
      memcpy(&h, b + off, 16);
      if (h.type == XNREC_RAWPAGES) {
        XnrecRpHdr rh;
        memcpy(&rh, b + off + 16, sizeof rh);
        if (rh.flags & XNREC_RP_CONFIG) { ncfg++; CHECK(rh.ticket == 0 && rh.first == XN_RP_SLOTS + 1 && rh.npages_r == XN_RP_PAGE_SHIFT && rh.npages_w == XN_RP_SLOTS, "CONFIG fields"); }
        else {
          nlast += (rh.flags & XNREC_RP_LAST) != 0;
          noslot += (rh.flags & XNREC_RP_NOSLOT) != 0;
          merged += (rh.flags & XNREC_RP_MERGED) != 0;
          failedf += (rh.flags & XNREC_RP_FAILED) != 0;
        }
      }
      off += 16u + h.len;
    }
  }
  free(b);
  CHECK(ncfg == 1, "CONFIG records %u", ncfg);
  CHECK(nlast == (neg == 5 ? 1u : XN_RP_SLOTS + 2), "LAST records %u", nlast);
  CHECK(noslot == 0 && merged == 4 && failedf == 1, "NOSLOT %u MERGED %u FAILED %u records", noslot, merged, failedf);
  if (neg && g_fail > before) { (*caught)++; g_fail = before; }
  xnRpRingReset();
}

// A burst of 300 tickets in flight on a 128-slot ring (126 regular + 2 overflow). Every ticket marks its
// own W pages (3 private, 1 shared by all); the first 10 complete, 20 more are acquired (10 take the freed regular slots,
// 10 join the overflow slot still in use), then the rest complete in order. Checks:
// - no NOSLOT;
// - every ticket's record holds all its own pages (a superset for overflow users);
// - MERGED on exactly the overflow users;
// - the overflow slot drained once (at its last user), snapshots for the rest, and all zero after.
// neg: 1 drains the overflow slot at its first completion (later users lose pages), 2 gives the set to the last user
// only (earlier users get none).
enum { BURST = 300, LATE = 20, EARLY = 10 };
static void own_pages(uint64_t t, uint32_t p[4]) { for (uint32_t j = 0; j < 3; j++) p[j] = 0x300000u + (uint32_t)t * 8u + j; p[3] = 0x2ffff0u; }
static void overflow_burst(int neg, int *caught) {
  char path[] = "/tmp/xn_rawpages_burst_XXXXXX";
  int fd = mkstemp(path);
  if (fd < 0) { printf("FAIL mkstemp\n"); g_fail++; return; }
  close(fd);
  CHECK(xnrecStart(path, 12, 0) == 0, "xnrecStart");
  xnRpRingReset();
  memset(g_cpu_of, 0, sizeof g_cpu_of);
  xnRpRingInit(XN_RP_SLOTS, fake_alloc, NULL);
  if (neg) xnRpTestFault(neg);
  int before = g_fail;
  uint64_t *gpu = calloc(BURST + LATE + 1, sizeof *gpu);
  uint8_t *is_ovf = calloc(BURST + LATE + 1, 1);
  const uint64_t ovf0 = 0x1000000ull * (XN_RP_SLOTS - XN_RP_OVF + 1), ovf1 = ovf0 + 0x1000000ull;
  uint32_t nov = 0;
  for (uint64_t t = 1; t <= BURST + LATE; t++) {
    if (t == BURST + 1)  // the first EARLY complete (regular slots freed), then LATE more are acquired
      for (uint64_t e = 1; e <= EARLY; e++) end_ticket(e, 0);
    gpu[t] = xnRpAcquire(t);
    is_ovf[t] = gpu[t] == ovf0 || gpu[t] == ovf1;
    nov += is_ovf[t];
    uint32_t p[4];
    own_pages(t, p);
    for (int j = 0; j < 4; j++) xnRpMark(cpu_of(gpu[t]), 1, p[j]);  // xnRpMark ignores a NULL slot (NOSLOT)
  }
  for (uint64_t e = EARLY + 1; e <= BURST + LATE; e++) end_ticket(e, 0);
  XnRpCounters c = xnRpCounters();
  xnrecStop();
  // read the records back: every ticket's W runs must hold its own pages
  FILE *f = fopen(path, "rb");
  uint8_t *b = NULL;
  long sz = 0;
  if (f) { fseek(f, 0, SEEK_END); sz = ftell(f); fseek(f, 0, SEEK_SET); b = malloc((size_t)sz); if (fread(b, 1, (size_t)sz, f) != (size_t)sz) sz = 0; fclose(f); }
  unlink(path);
  uint32_t *have = calloc(BURST + LATE + 1, sizeof *have), recs = 0, merged_bad = 0, noslot = 0;
  const uint32_t p0 = (uint32_t)(XN_RP_BASE >> XN_RP_PAGE_SHIFT);
  if (b && sz > 64) {
    size_t off = ((XnrecFileHeader *)b)->header_bytes;
    while (off + 16 <= (size_t)sz) {
      XnrecHdr h;
      memcpy(&h, b + off, 16);
      if (h.type == XNREC_RAWPAGES) {
        XnrecRpHdr rh;
        memcpy(&rh, b + off + 16, sizeof rh);
        if (!(rh.flags & XNREC_RP_CONFIG) && rh.ticket >= 1 && rh.ticket <= BURST + LATE) {
          uint32_t p[4];
          own_pages(rh.ticket, p);
          for (uint32_t k = 0; k < rh.n; k++) {
            XnrecRpRun r;
            memcpy(&r, b + off + 16 + sizeof rh + 8u * k, 8);
            if (!(r.pages & XNREC_RP_RUN_W)) continue;
            for (int j = 0; j < 4; j++)
              if (p0 + p[j] >= r.page && p0 + p[j] < r.page + (r.pages & ~XNREC_RP_RUN_W)) have[rh.ticket] |= 1u << j;
          }
          if (rh.flags & XNREC_RP_LAST) {
            recs++;
            noslot += (rh.flags & XNREC_RP_NOSLOT) != 0;
            merged_bad += ((rh.flags & XNREC_RP_MERGED) != 0) != is_ovf[rh.ticket];
          }
        }
      }
      off += 16u + h.len;
    }
  }
  uint32_t lost = 0;
  for (uint64_t t = 1; t <= BURST + LATE; t++) lost += have[t] != 15u;
  CHECK(recs == BURST + LATE && noslot == 0 && c.noslot == 0, "burst: %u records, NOSLOT records %u, counter %llu", recs, noslot, (unsigned long long)c.noslot);
  CHECK(nov == (BURST - (XN_RP_SLOTS - XN_RP_OVF)) + (LATE - EARLY) && c.merged == nov,
        "burst: %u tickets on overflow slots, counter merged %llu", nov, (unsigned long long)c.merged);
  CHECK(!lost, "burst: %u of %u tickets lack some of their own pages in their record", lost, BURST + LATE);
  CHECK(!merged_bad, "burst: MERGED wrong on %u records (must be exactly the overflow users)", merged_bad);
  CHECK(c.ovf_drains == 1 && c.ovf_snapshots == nov - 1, "burst: overflow drains %llu (want 1), snapshots %llu (want %u)",
        (unsigned long long)c.ovf_drains, (unsigned long long)c.ovf_snapshots, nov - 1);
  CHECK(all_zero(cpu_of(ovf0)) && all_zero(cpu_of(ovf1)), "burst: overflow slots not all zero after the last user's drain");
  if (!neg) printf("  overflow burst (%s): %u in flight + %u late, %u on the overflow slot (MERGED), 0 NOSLOT, 1 drain + %llu snapshots, every ticket's pages in its record; %.1f us per completion (all %u; a snapshot scans the W table, and the R table unless W only)\n",
                   g_flag == 2 ? "W only" : "R+W", BURST, LATE, nov, (unsigned long long)c.ovf_snapshots, (double)c.drain_ns / 1e3 / (double)(c.tickets ? c.tickets : 1), (unsigned)c.tickets);
  if (neg && g_fail > before) { (*caught)++; g_fail = before; }
  free(b); free(have); free(gpu); free(is_ovf);
  xnRpRingReset();
}

// A page that went to the coarse fallback is whole even if its key holds a partial mask. The list is
// filled (131,072 pages on distinct home indices); page P then wins its CAS past the list end (r == 2: coarse) writing
// block 0, and a second write of P finds the key and ORs block 1 into its mask. A snapshot scans that key: P must not be
// listed with mask 0x2 (block 0 lost). neg: library fault 3 keeps the mask.
static void coarse_mask(int neg, int *caught) {
  uint32_t *slot = calloc(XN_RP_SLOT_WORDS, 4);
  if (!slot) { g_fail++; return; }
  xnRpRingReset();
  if (neg) xnRpTestFault(3);
  uint8_t *used = calloc(XN_RP_CAP, 1);
  uint32_t p = 0, n = 0, P = 0;
  for (; n <= XN_RP_LIST && p < XN_RP_PAGES; p++) {
    const uint32_t h = ((p + 1u) * 0x9E3779B1u) >> 14;
    if (used[h]) continue;
    used[h] = 1;
    if (n++ < XN_RP_LIST) xnRpMarkBits(slot, 1, p, 0xffffu); else P = p;
  }
  free(used);
  xnRpMarkBits(slot, 1, P, 0x1u);  // past the list: the 64 KiB coarse bit
  xnRpMarkBits(slot, 1, P, 0x2u);  // the key is in the table: mask 0x2
  XnRpRun *runs = malloc(XN_RP_MAX_RUNS * sizeof *runs);
  XnRpMask *masks = malloc(XN_RP_MAX_MASKS * sizeof *masks);
  XnRpDrain d;
  xnRpSnapshotSlotM(slot, runs, XN_RP_MAX_RUNS, masks, XN_RP_MAX_MASKS, &d);
  const uint32_t page0 = (uint32_t)(XN_RP_BASE >> XN_RP_PAGE_SHIFT);
  int listed = 0;
  for (uint32_t k = 0; k < d.nmasks; k++) listed |= masks[k].page == page0 + P;
  int before = g_fail;
  CHECK(d.coarse >= 1 && !listed, "coarse page %u: snapshot lists its mask (%d), coarse %u: block 0 would be lost", P, listed, d.coarse);
  xnRpDrainSlotM(slot, runs, XN_RP_MAX_RUNS, masks, XN_RP_MAX_MASKS, &d);
  listed = 0;
  for (uint32_t k = 0; k < d.nmasks; k++) listed |= masks[k].page == page0 + P;
  CHECK(!listed && all_zero(slot), "coarse page %u: drain lists its mask (%d) or leaves the slot dirty", P, listed);
  if (!neg) printf("  coarse page with a partial mask: reported whole (snapshot and drain), slot clean\n");
  if (neg && g_fail > before) { (*caught)++; g_fail = before; }
  xnRpRingReset();
  free(runs); free(masks); free(slot);
}

// The ticket's UAV rows
// One slot: rows marked by two threads (overlapping words), then the drain: ascending, exact, exactly the touched row
// words and summary words cleared, the slot zero after. A snapshot first: the same rows, the slot untouched. neg: 6 plant a
// row bit without its summary bit (the drain misses it and the slot is not clean), 7 the library drain clears nothing.
typedef struct { uint32_t *slot; const uint32_t *rows; uint32_t n; } RowJob;
static void *row_thread(void *a) {
  RowJob *j = a;
  for (uint32_t i = 0; i < j->n; i++) xnRpMarkRow(j->slot, j->rows[i]);
  return NULL;
}
static void rows_check(uint32_t *slot, uint32_t n, int neg, int *caught) {
  uint8_t *want = calloc(XN_RP_ROWS, 1);
  uint32_t *ra = malloc((n + 2) * 4), *rb = malloc((n + 2) * 4), *got = malloc(XN_RP_ROWS * 4);
  for (uint32_t i = 0; i < n; i++) { ra[i] = rnd() % XN_RP_ROWS; rb[i] = (ra[i] ^ 7u) % XN_RP_ROWS; want[ra[i]] = want[rb[i]] = 1; }
  ra[n] = XN_RP_ROWS;      // past the bound: ignored, as the shader ignores it
  ra[n + 1] = 0x7fffffffu;
  RowJob ja = {slot, ra, n + 2}, jb = {slot, rb, n};
  pthread_t th[2];
  pthread_create(&th[0], NULL, row_thread, &ja);
  pthread_create(&th[1], NULL, row_thread, &jb);
  pthread_join(th[0], NULL);
  pthread_join(th[1], NULL);
  if (neg == 6) slot[XN_RP_ROW_AT + 4321u] |= 8u;  // a row word whose summary bit is not set
  if (neg == 7) xnRpTestFault(4);
  int before = g_fail;
  uint32_t nwant = 0;
  for (uint32_t r = 0; r < XN_RP_ROWS; r++) nwant += want[r];
  uint64_t touched = 0;
  for (uint32_t k = 0; k < XN_RP_ROW_WORDS + XN_RP_ROW_SUM; k++) touched += slot[XN_RP_ROW_AT + k] != 0;
  if (neg == 6) touched--;  // the planted word is not reachable from the summary
  uint32_t trunc = 9, ns = xnRpRows(slot, got, XN_RP_ROWS, 0, &trunc, NULL);
  uint64_t touched2 = 0;
  for (uint32_t k = 0; k < XN_RP_ROW_WORDS + XN_RP_ROW_SUM; k++) touched2 += slot[XN_RP_ROW_AT + k] != 0;
  CHECK(ns >= nwant && trunc == 0 && touched2 == touched + (neg == 6), "rows snapshot: %u rows (want %u), trunc %u, slot changed", ns, nwant, trunc);
  uint64_t cleared = 0;
  const double t0 = now_us();
  uint32_t nd = xnRpRows(slot, got, XN_RP_ROWS, 1, &trunc, &cleared);
  const double t1 = now_us();
  uint32_t bad = 0;
  for (uint32_t i = 0; i < nd; i++) bad += (i && got[i] <= got[i - 1]) || got[i] >= XN_RP_ROWS || !want[got[i]];
  CHECK(nd == nwant && !bad && trunc == 0, "rows drain: %u rows (want %u), %u out of order or not marked", nd, nwant, bad);
  CHECK(cleared == touched && all_zero(slot), "rows drain: cleared %llu words, touched %llu; slot %s", (unsigned long long)cleared,
        (unsigned long long)touched, all_zero(slot) ? "clean" : "NOT clean");
  // a short cap: truncated, still clean
  for (uint32_t i = 0; i < 100u; i++) xnRpMarkRow(slot, 1000u + 3u * i);
  nd = xnRpRows(slot, got, 10, 1, &trunc, NULL);
  CHECK(nd == 10 && trunc == 1 && got[9] == 1027u && all_zero(slot), "rows cap: %u rows trunc %u", nd, trunc);
  if (!neg) printf("  rows: %u marked by 2 threads, snapshot exact and untouched, drain exact (%llu words cleared, %.1f us), clean\n", nwant,
                   (unsigned long long)cleared, t1 - t0);
  if (neg && g_fail > before) { (*caught)++; g_fail = before; }
  xnRpTestFault(0);
  memset(slot, 0, XN_RP_SLOT_BYTES);
  free(want); free(ra); free(rb); free(got);
}

// The ring with the row sink: tickets in flight together mark disjoint rows in their own slots
// and each gets exactly its rows, whatever the completion order of their marks; a reused slot starts clean; NOSLOT and
// FAILED are flagged; two overflow users get MERGED supersets (snapshot, then the last user's drain) and the slot is clean
// after. The sink writes WRITESET{ticket} records (xnrecWritesetTicket) and the trace is read back: per ticket, its
// RAWPAGES set (last) comes first, then one per-ticket WRITESET set with the same rows, XNREC_WS_TICKET on every record,
// Last once. neg: 4 the library row drain clears nothing (the reused slot's ticket gets stale rows), 5 the sink gets the
// previous ticket's rows.
enum { WS_T = 600 };
static struct { uint32_t calls, flags[WS_T + 1], n[WS_T + 1], *rows[WS_T + 1]; } g_ws;
static void ws_sink(void *ctx, uint64_t ticket, uint32_t flags, const uint32_t *rows, const uint32_t *masks, uint32_t n,
                    const uint32_t *ops, uint32_t nops) {
  (void)ctx; (void)masks; (void)ops; (void)nops;
  g_ws.calls++;
  if (ticket > WS_T) return;
  g_ws.flags[ticket] = flags;
  g_ws.n[ticket] = n;
  free(g_ws.rows[ticket]);
  g_ws.rows[ticket] = malloc((n + 1) * 4);
  memcpy(g_ws.rows[ticket], rows, n * 4);
  uint32_t tids[256];
  for (uint32_t i = 0; i < n && i < 256; i++) tids[i] = rows[i] + 1u;
  xnrecWritesetTicket(ticket, flags, rows, n <= 256 ? tids : NULL, n);
}
static int has_rows(uint64_t t, const uint32_t *want, uint32_t n, int exact) {
  if (t > WS_T || (exact && g_ws.n[t] != n)) return 0;
  for (uint32_t i = 0; i < n; i++) {
    int f = 0;
    for (uint32_t k = 0; k < g_ws.n[t] && !f; k++) f = g_ws.rows[t][k] == want[i];
    if (!f) return 0;
  }
  return 1;
}
static void rows_ring(int neg, int *caught) {
  char path[] = "/tmp/xn_rawpages_rows_XXXXXX";
  int fd = mkstemp(path);
  if (fd < 0) { printf("FAIL mkstemp\n"); g_fail++; return; }
  close(fd);
  CHECK(xnrecStart(path, 12, 0) == 0, "xnrecStart");
  xnRpRingReset();
  memset(g_cpu_of, 0, sizeof g_cpu_of);
  for (uint32_t t = 0; t <= WS_T; t++) { free(g_ws.rows[t]); g_ws.rows[t] = NULL; g_ws.n[t] = g_ws.flags[t] = UINT32_MAX; }
  g_ws.calls = 0;
  xnRpRingInit(XN_RP_SLOTS, fake_alloc, NULL);
  xnRpSetRowSink(ws_sink, NULL);
  if (neg) xnRpTestFault(neg);
  int before = g_fail;
  const uint32_t nreg = XN_RP_SLOTS - XN_RP_OVF;
  // tickets 1 and 2 in flight together: disjoint rows, interleaved marks; 2's mark of row 262144 is ignored
  const uint32_t r1[] = {5, 6, 1000, 262143}, r2[] = {7, 1001, 70000};
  uint32_t *s1 = cpu_of(xnRpAcquire(1)), *s2 = cpu_of(xnRpAcquire(2));
  CHECK(s1 && s2 && s1 != s2, "two slots");
  xnRpMarkRow(s1, r1[0]); xnRpMarkRow(s2, r2[0]); xnRpMarkRow(s1, r1[1]); xnRpMarkRow(s2, r2[1]);
  xnRpMarkRow(s1, r1[2]); xnRpMarkRow(s2, r2[2]); xnRpMarkRow(s1, r1[3]); xnRpMarkRow(s2, XN_RP_ROWS);
  xnRpMarkRow(s1, r1[0]);  // a second mark of a row: one row
  end_ticket(1, 0);
  end_ticket(2, 0);
  CHECK(has_rows(1, r1, 4, 1) && g_ws.flags[1] == 0, "ticket 1: %u rows flags %#x (want exactly its 4)", g_ws.n[1], g_ws.flags[1]);
  CHECK(has_rows(2, r2, 3, 1) && g_ws.flags[2] == 0, "ticket 2: %u rows flags %#x (want exactly its 3)", g_ws.n[2], g_ws.flags[2]);
  // ticket 1 + nreg reuses ticket 1's slot and marks nothing: no stale rows
  uint32_t *s3 = cpu_of(xnRpAcquire(1 + nreg));
  CHECK(s3 == s1, "slot reuse");
  end_ticket(1 + nreg, 1);
  CHECK(g_ws.n[1 + nreg] == 0 && g_ws.flags[1 + nreg] == XNREC_WS_FAILED, "reused slot: %u rows flags %#x (want none, FAILED)", g_ws.n[1 + nreg], g_ws.flags[1 + nreg]);
  // NOSLOT: a ticket without a slot
  end_ticket(200, 0);
  CHECK(g_ws.n[200] == 0 && g_ws.flags[200] == XNREC_WS_NOSLOT, "NOSLOT: %u rows flags %#x", g_ws.n[200], g_ws.flags[200]);
  // every regular slot owned (tickets 300..), then 2 overflow users marking rows 11 and 12 in the shared slot
  for (uint32_t t = 300; t < 300 + nreg; t++) CHECK(xnRpAcquire(t) != 0, "regular slot");
  uint32_t *ox = cpu_of(xnRpAcquire(500)), *oy = cpu_of(xnRpAcquire(501));
  CHECK(ox && ox == oy, "overflow slot shared");
  xnRpMarkRow(ox, 11);
  xnRpMarkRow(oy, 12);
  for (uint32_t t = 300; t < 300 + nreg; t++) end_ticket(t, 0);
  end_ticket(500, 0);
  end_ticket(501, 0);
  const uint32_t rx[] = {11}, ry[] = {12};
  CHECK(has_rows(500, rx, 1, 0) && g_ws.flags[500] == XNREC_WS_MERGED, "overflow user 500: %u rows flags %#x (want a superset of {11}, MERGED)", g_ws.n[500], g_ws.flags[500]);
  CHECK(has_rows(501, ry, 1, 0) && g_ws.flags[501] == XNREC_WS_MERGED, "overflow user 501: %u rows flags %#x (want a superset of {12}, MERGED)", g_ws.n[501], g_ws.flags[501]);
  CHECK(all_zero(ox), "overflow slot not clean after its last user");
  uint32_t extra = 0;
  for (uint32_t t = 300; t < 300 + nreg; t++) extra += g_ws.n[t] != 0 || g_ws.flags[t] != 0;
  CHECK(!extra, "%u idle tickets got rows or flags", extra);
  XnRpCounters c = xnRpCounters();
  CHECK(g_ws.calls == c.tickets && c.rows >= 4 + 3 + 2, "sink calls %u, tickets %llu, rows %llu", g_ws.calls, (unsigned long long)c.tickets, (unsigned long long)c.rows);
  xnrecStop();
  // the trace: per ticket, RAWPAGES last before one WRITESET set; TICKET on every record, last once, rows as delivered
  FILE *f = fopen(path, "rb");
  uint8_t *b = NULL;
  long sz = 0;
  if (f) { fseek(f, 0, SEEK_END); sz = ftell(f); fseek(f, 0, SEEK_SET); b = malloc((size_t)sz); if (fread(b, 1, (size_t)sz, f) != (size_t)sz) sz = 0; fclose(f); }
  unlink(path);
  static uint8_t rp_last[WS_T + 1], ws_last[WS_T + 1];
  static uint32_t ws_rows[WS_T + 1];
  memset(rp_last, 0, sizeof rp_last); memset(ws_last, 0, sizeof ws_last); memset(ws_rows, 0, sizeof ws_rows);
  uint32_t order_bad = 0, form_bad = 0, sets = 0;
  if (b && sz > 64) {
    size_t off = ((XnrecFileHeader *)b)->header_bytes;
    while (off + 16 <= (size_t)sz) {
      XnrecHdr h;
      memcpy(&h, b + off, 16);
      if (h.type == XNREC_RAWPAGES) {
        XnrecRpHdr rh;
        memcpy(&rh, b + off + 16, sizeof rh);
        if (!(rh.flags & XNREC_RP_CONFIG) && rh.ticket <= WS_T && (rh.flags & XNREC_RP_LAST)) rp_last[rh.ticket] = 1;
      } else if (h.type == XNREC_WRITESET) {
        XnrecWsHdr wh;
        memcpy(&wh, b + off + 16, sizeof wh);
        const uint32_t n = wh.n & ~XNREC_WS_FLAGS;
        if (wh.ticket > WS_T) { form_bad++; off += 16u + h.len; continue; }
        form_bad += !(wh.n & XNREC_WS_TICKET) || ws_last[wh.ticket] || wh.first != ws_rows[wh.ticket] || 16u + 8u * n != h.len;
        order_bad += !rp_last[wh.ticket];
        for (uint32_t k = 0; k < n; k++) {
          XnrecWsRow r;
          memcpy(&r, b + off + 32 + 8u * k, 8);
          form_bad += wh.first + k >= g_ws.n[wh.ticket] || r.row != g_ws.rows[wh.ticket][wh.first + k] || r.tid != r.row + 1u;
        }
        ws_rows[wh.ticket] += n;
        if (wh.n & XNREC_WS_LAST) { ws_last[wh.ticket] = 1; sets++; form_bad += ws_rows[wh.ticket] != g_ws.n[wh.ticket]; }
      }
      off += 16u + h.len;
    }
  }
  free(b);
  CHECK(sets == g_ws.calls && !order_bad && !form_bad, "WRITESET records: %u sets (want %u), %u before their RAWPAGES set, %u malformed", sets, g_ws.calls, order_bad, form_bad);
  if (!neg) printf("  rows ring: 2 tickets in flight, each its own rows exactly; reuse clean; NOSLOT, FAILED; 2 overflow users MERGED (superset), slot clean; %u WRITESET sets after their RAWPAGES sets\n", sets);
  if (neg && g_fail > before) { (*caught)++; g_fail = before; }
  xnRpRingReset();
}


// Which ops wrote each row. Ticket 1 encodes 8 ops (xnRpNoteOp: ordinals 0..7, epochs 11..18) and only op 3
// writes: rows 4242 and 4243 get mask 1 << 3 exactly. Row 77 is written by ops 3 and 6 (mask bits 3 and 6). Row 9 is
// marked without an op entry (xnRpMarkRow): ticket level (all-ones). Ticket 2 encodes 40 ops; ordinal 35 marks with bit
// 31. Two overflow users get all-ones masks and the slot (op table included) is clean after the last. A ticket marking
// 6000 rows overflows the 4096-entry table: the rows without an entry are all-ones, the overflow is counted, the slot is
// clean after. The rebind rule: an owner change after the earliest op in the mask makes the row all-ones. The sink
// writes WSOP{ticket} (xnrecWsopTicket); the trace is read back (masks, flags, ticket order). neg 6: the op-mask drain
// clears no entry (the reused slot is not clean).
enum { OP_T = 600 };
static struct { uint32_t n[OP_T + 1], *rows[OP_T + 1], *masks[OP_T + 1], nops[OP_T + 1], ops[OP_T + 1][XN_RP_ORDS]; } g_op;
static uint32_t g_ep;
static uint32_t op_epoch(void *ctx) { (void)ctx; return g_ep; }
static void op_sink(void *ctx, uint64_t ticket, uint32_t flags, const uint32_t *rows, const uint32_t *masks, uint32_t n,
                    const uint32_t *ops, uint32_t nops) {
  (void)ctx;
  if (ticket > OP_T) return;
  g_op.n[ticket] = n;
  free(g_op.rows[ticket]); free(g_op.masks[ticket]);
  g_op.rows[ticket] = malloc((n + 1) * 4); g_op.masks[ticket] = malloc((n + 1) * 4);
  memcpy(g_op.rows[ticket], rows, n * 4); memcpy(g_op.masks[ticket], masks, n * 4);
  g_op.nops[ticket] = nops;
  memcpy(g_op.ops[ticket], ops, nops * 4);
  xnrecWsopTicket(ticket, flags, rows, NULL, masks, NULL, n);
}
static uint32_t op_mask(uint64_t t, uint32_t row) {
  for (uint32_t k = 0; t <= OP_T && g_op.rows[t] && k < g_op.n[t]; k++) if (g_op.rows[t][k] == row) return g_op.masks[t][k];
  return 0;
}
static void ops_ring(int neg, int *caught) {
  char path[1024] = "/tmp/xn_rawpages_ops_XXXXXX";
  if (g_keep && !neg) snprintf(path, sizeof path, "%s.wsop", g_keep);
  else { int fd = mkstemp(path); if (fd < 0) { printf("FAIL mkstemp\n"); g_fail++; return; } close(fd); }
  CHECK(xnrecStart(path, 14, 0) == 0, "xnrecStart");
  xnRpRingReset();
  memset(g_cpu_of, 0, sizeof g_cpu_of);
  for (uint32_t t = 0; t <= OP_T; t++) { g_op.n[t] = UINT32_MAX; g_op.nops[t] = 0; }
  xnRpRingInit(XN_RP_SLOTS, fake_alloc, NULL);
  xnRpSetRowSink(op_sink, NULL);
  xnRpSetEpochFn(op_epoch, NULL);
  if (neg) xnRpTestFault(neg);
  int before = g_fail;
  const uint32_t nreg = XN_RP_SLOTS - XN_RP_OVF;
  // ticket 1: 8 ops, only op 3 writes (and op 6 one shared row)
  uint32_t *s1 = cpu_of(xnRpAcquire(1));
  CHECK(s1 != NULL, "slot");
  uint32_t ord[8];
  for (uint32_t k = 0; k < 8; k++) {
    g_ep = 11 + k;
    ord[k] = xnRpNoteOp(1);
    if (k == 3) { xnRpMarkRowOp(s1, 4242, ord[k]); xnRpMarkRowOp(s1, 4243, ord[k]); xnRpMarkRowOp(s1, 77, ord[k]); xnRpMarkRowOp(s1, 4242, ord[k]); }
    if (k == 6) xnRpMarkRowOp(s1, 77, ord[k]);
  }
  xnRpMarkRow(s1, 9);
  CHECK(ord[0] == 1 && ord[7] == 8, "ordinals %u..%u (want 1..8)", ord[0], ord[7]);
  end_ticket(1, 0);
  CHECK(g_op.n[1] == 4 && op_mask(1, 4242) == 1u << 3 && op_mask(1, 4243) == 1u << 3 && op_mask(1, 77) == ((1u << 3) | (1u << 6)) &&
        op_mask(1, 9) == 0xffffffffu, "ticket 1: %u rows, masks 4242 %#x 4243 %#x 77 %#x 9 %#x", g_op.n[1], op_mask(1, 4242),
        op_mask(1, 4243), op_mask(1, 77), op_mask(1, 9));
  CHECK(g_op.nops[1] == 8 && g_op.ops[1][3] == 14 && g_op.ops[1][7] == 18, "ticket 1 op epochs: %u ops, op 3 at %u", g_op.nops[1], g_op.ops[1][3]);
  // the rebind rule on ticket 1's rows: 4242 (op 3, epoch 14): a change at 14 or before keeps it; after makes it ticket level
  uint32_t m = 1u << 3;
  CHECK(!xnRpRebind(&m, 14, g_op.ops[1], g_op.nops[1]) && m == 1u << 3, "owner changed before op 3: kept");
  CHECK(xnRpRebind(&m, 15, g_op.ops[1], g_op.nops[1]) && m == 0xffffffffu, "owner changed after op 3: all-ones");
  m = (1u << 3) | (1u << 6);
  CHECK(xnRpRebind(&m, 16, g_op.ops[1], g_op.nops[1]) && m == 0xffffffffu, "row 77: a change between op 3 and op 6 (op 3 saw the old owner)");
  m = 1u << 6;
  CHECK(!xnRpRebind(&m, 16, g_op.ops[1], g_op.nops[1]), "op 6 alone (epoch 17) saw the change at 16");
  // ticket 2: 40 ops; ordinal 35 (ord1 36) marks with bit 31
  uint32_t *s2 = cpu_of(xnRpAcquire(2));
  uint32_t o = 0;
  for (uint32_t k = 0; k < 40; k++) { g_ep = 100 + k; o = xnRpNoteOp(2); if (k == 35) xnRpMarkRowOp(s2, 500, o); }
  end_ticket(2, 0);
  CHECK(o == 40 && op_mask(2, 500) == 1u << 31 && g_op.nops[2] == XN_RP_ORDS && g_op.ops[2][31] == 131, "ticket 2: mask %#x, %u ops, ordinal 31's epoch %u", op_mask(2, 500), g_op.nops[2], g_op.ops[2][31]);
  // ticket 3: 6000 rows by op 0: the table overflows; rows without an entry are all-ones
  uint32_t *s3 = cpu_of(xnRpAcquire(3));
  const uint32_t o3 = xnRpNoteOp(3);
  for (uint32_t r = 0; r < 6000; r++) xnRpMarkRowOp(s3, 20000 + r * 7u, o3);
  end_ticket(3, 0);
  uint32_t exact = 0, all1 = 0;
  for (uint32_t k = 0; k < g_op.n[3]; k++) { exact += g_op.masks[3][k] == 1u; all1 += g_op.masks[3][k] == 0xffffffffu; }
  XnRpCounters c = xnRpCounters();
  CHECK(g_op.n[3] == 6000 && exact + all1 == 6000 && exact <= XN_RP_OPT && all1 > 0 && c.opt_overflow >= all1, "overflow: %u rows, %u exact, %u all-ones, overflow %llu",
        g_op.n[3], exact, all1, (unsigned long long)c.opt_overflow);
  // tickets 1 + nreg and 3 + nreg reuse those slots (tickets end in order): clean, op tables included
  CHECK(cpu_of(xnRpAcquire(1 + nreg)) == s1 && all_zero(s1), "slot reuse: not clean");
  CHECK(cpu_of(xnRpAcquire(3 + nreg)) == s3 && all_zero(s3), "overflowed slot not clean");
  end_ticket(1 + nreg, 0);
  end_ticket(3 + nreg, 0);
  // two overflow users: all-ones; the slot (its op table too) is clean after the last
  for (uint32_t t = 300; t < 300 + nreg; t++) CHECK(xnRpAcquire(t) != 0, "regular slot");
  uint32_t *ox = cpu_of(xnRpAcquire(500)), *oy = cpu_of(xnRpAcquire(501));
  g_ep = 900;
  const uint32_t ox1 = xnRpNoteOp(500), oy1 = xnRpNoteOp(501);
  xnRpMarkRowOp(ox, 11, ox1);
  xnRpMarkRowOp(oy, 12, oy1);
  for (uint32_t t = 300; t < 300 + nreg; t++) end_ticket(t, 0);
  end_ticket(500, 0);
  end_ticket(501, 0);
  CHECK(op_mask(500, 11) == 0xffffffffu && op_mask(501, 12) == 0xffffffffu && g_op.nops[500] == 1 && g_op.ops[500][0] == 900, "overflow users: masks %#x %#x, ops %u",
        op_mask(500, 11), op_mask(501, 12), g_op.nops[500]);
  CHECK(all_zero(ox), "overflow slot not clean after its last user");
  xnrecStop();
  // the trace: one WSOP set per ticket in order, TICKET on every record, last once, masks as delivered
  FILE *f = fopen(path, "rb");
  uint8_t *b = NULL;
  long sz = 0;
  if (f) { fseek(f, 0, SEEK_END); sz = ftell(f); fseek(f, 0, SEEK_SET); b = malloc((size_t)sz); if (fread(b, 1, (size_t)sz, f) != (size_t)sz) sz = 0; fclose(f); }
  if (!g_keep || neg) unlink(path);
  uint32_t sets = 0, bad = 0, got = 0;
  if (b && sz > 64) {
    for (size_t off = ((XnrecFileHeader *)b)->header_bytes; off + 16 <= (size_t)sz;) {
      XnrecHdr h;
      memcpy(&h, b + off, 16);
      if (h.type == XNREC_WSOP) {
        XnrecWsHdr wh;
        memcpy(&wh, b + off + 16, sizeof wh);
        const uint32_t n = wh.n & ~XNREC_WS_FLAGS;
        bad += !(wh.n & XNREC_WS_TICKET) || 16u + 16u * n != h.len || wh.ticket > OP_T;
        for (uint32_t k = 0; k < n && wh.ticket <= OP_T; k++) {
          XnrecWsOpRow r;
          memcpy(&r, b + off + 32 + 16u * k, 16);
          bad += r.row != g_op.rows[wh.ticket][wh.first + k] || r.mask != g_op.masks[wh.ticket][wh.first + k];
          got++;
        }
        sets += (wh.n & XNREC_WS_LAST) != 0;
      }
      off += 16u + h.len;
    }
  }
  free(b);
  CHECK(sets > 0 && !bad && got > 6000, "WSOP records: %u sets, %u rows, %u wrong", sets, got, bad);
  if (!neg) printf("  op masks: 8 ops in a ticket, only op 3's rows carry bit 3; shared row 3|6; unmarked op row ticket level; ordinal 35 -> bit 31; table overflow %u of 6000 rows all-ones; overflow users all-ones; slots clean; rebind rule; %u WSOP sets\n", all1, sets);
  if (neg && g_fail > before) { (*caught)++; g_fail = before; }
  xnRpRingReset();
}

// WRITESET{ticket} split: 120 rows -> 52 + 52 + 16, first contiguous, flags (with TICKET) on all, last once; empty: one last.
static void ws_split(void) {
  char path[] = "/tmp/xn_rawpages_wsplit_XXXXXX";
  int fd = mkstemp(path);
  if (fd < 0) return;
  close(fd);
  CHECK(xnrecStart(path, 12, 0) == 0, "xnrecStart");
  uint32_t rows[120];
  for (uint32_t i = 0; i < 120; i++) rows[i] = 3u * i;
  xnrecWritesetTicket(42, XNREC_WS_MERGED | XNREC_WS_LAST, rows, NULL, 120);  // a last passed in is ignored
  xnrecWritesetTicket(43, XNREC_WS_NOSLOT, NULL, NULL, 0);
  xnrecStop();
  FILE *f = fopen(path, "rb");
  uint8_t buf[1 << 16];
  size_t sz = f ? fread(buf, 1, sizeof buf, f) : 0;
  if (f) fclose(f);
  unlink(path);
  uint32_t nrec = 0, next = 0, last = 0, bad = 0, empty = 0;
  size_t off = sz > 64 ? ((XnrecFileHeader *)buf)->header_bytes : sz;
  while (off + 16 <= sz) {
    XnrecHdr h;
    memcpy(&h, buf + off, 16);
    if (h.type == XNREC_WRITESET) {
      XnrecWsHdr wh;
      memcpy(&wh, buf + off + 16, sizeof wh);
      const uint32_t fl = wh.n & XNREC_WS_FLAGS & ~XNREC_WS_LAST, n = wh.n & ~XNREC_WS_FLAGS;
      if (wh.ticket == 42) {
        bad += wh.first != next || fl != (XNREC_WS_TICKET | XNREC_WS_MERGED) || n > XNREC_WS_MAX;
        next += n;
        nrec++;
        last += (wh.n & XNREC_WS_LAST) != 0;
      } else empty += wh.ticket == 43 && n == 0 && (wh.n & XNREC_WS_FLAGS) == (XNREC_WS_TICKET | XNREC_WS_NOSLOT | XNREC_WS_LAST);
    }
    off += 16u + h.len;
  }
  CHECK(nrec == 3 && next == 120 && last == 1 && !bad && empty == 1, "WRITESET split: %u records, %u rows, %u LAST, %u bad, empty %u", nrec, next, last, bad, empty);
}

// Multi-record split: 120 runs -> 3 records (50 + 50 + 20), first contiguous, last once.
static void split_records(void) {
  char path[] = "/tmp/xn_rawpages_split_XXXXXX";
  int fd = mkstemp(path);
  if (fd < 0) return;
  close(fd);
  CHECK(xnrecStart(path, 12, 0) == 0, "xnrecStart");
  XnrecRpRun runs[120];
  for (uint32_t i = 0; i < 120; i++) runs[i] = (XnrecRpRun){0x2000000u + 4u * i, 1u | (i >= 60 ? XNREC_RP_RUN_W : 0u)};
  xnrecRawpages(42, 0, 60, 60, runs, 120);
  xnrecStop();
  FILE *f = fopen(path, "rb");
  uint8_t buf[1 << 16];
  size_t sz = f ? fread(buf, 1, sizeof buf, f) : 0;
  if (f) fclose(f);
  unlink(path);
  uint32_t nrec = 0, next = 0, last = 0;
  size_t off = sz > 64 ? ((XnrecFileHeader *)buf)->header_bytes : sz;
  while (off + 16 <= sz) {
    XnrecHdr h;
    memcpy(&h, buf + off, 16);
    if (h.type == XNREC_RAWPAGES) {
      XnrecRpHdr rh;
      memcpy(&rh, buf + off + 16, sizeof rh);
      CHECK(rh.first == next && rh.ticket == 42, "split first %u want %u", rh.first, next);
      next += rh.n;
      nrec++;
      last += (rh.flags & XNREC_RP_LAST) != 0;
    }
    off += 16u + h.len;
  }
  CHECK(nrec == 3 && next == 120 && last == 1, "split: %u records, %u runs, %u LAST", nrec, next, last);
}

int main(int argc, char **argv) {
  int neg = argc > 1 && !strcmp(argv[1], "--neg");
  if (argc > 2 && !strcmp(argv[1], "--keep")) g_keep = argv[2];
  uint32_t *slot = calloc(XN_RP_SLOT_WORDS, 4);
  if (!slot) return 2;
  if (neg) {
    int caught = 0, planted = 0;
    for (int m = 1; m <= 3; m++) { planted++; round_check(slot, 300, 200, 0, m, &caught); memset(slot, 0, XN_RP_SLOT_BYTES); }
    for (int m = 4; m <= 5; m++) { planted++; ring_and_records(m, &caught); }
    for (int m = 1; m <= 2; m++) { planted++; overflow_burst(m, &caught); }  // Drain at the first user; last user only
    planted++; coarse_mask(1, &caught);  // A mask kept on a coarse page
    for (int m = 6; m <= 7; m++) { planted++; rows_check(slot, 3000, m, &caught); }  // Unsummarised row; no clear
    for (int m = 4; m <= 5; m++) { planted++; rows_ring(m, &caught); }  // Stale rows on reuse; another ticket's rows
    planted++; ops_ring(6, &caught);  // An op-mask drain that clears no entry
    if (caught == planted) { printf("rawpages --neg: ALL %d/%d planted faults caught\n", caught, planted); return 1; }
    printf("rawpages --neg: only %d/%d caught\n", caught, planted);
    return 0;
  }
  int dummy = 0;
  printf("geometry: %u pages of 4 KiB, hash %u / list %u per set, slot %zu bytes, %u slots\n", XN_RP_PAGES, XN_RP_CAP, XN_RP_LIST, XN_RP_SLOT_BYTES, XN_RP_SLOTS);
  round_check(slot, 0, 0, 0, 0, &dummy);           // empty drain (the common MAINT ticket)
  round_check(slot, 1, 1, 0, 0, &dummy);
  round_check(slot, 2000, 500, 0, 0, &dummy);      // scattered
  round_check(slot, 5000, 3000, 1, 0, &dummy);     // clustered: long runs (load <= 0.02: no coarse fallback)
  for (int k = 0; k < 20; k++) round_check(slot, rnd() % 5000, rnd() % 800, k & 1, 0, &dummy);  // ring-style reuse
  // truncation: more runs than cap
  for (uint32_t i = 0; i < 300; i++) xnRpMark(slot, 0, i * 2u);
  XnRpRun small[100];
  XnRpDrain d;
  xnRpDrainSlot(slot, small, 100, &d);
  CHECK(d.trunc && d.nruns == 100 && d.npages_r == 300 && all_zero(slot), "trunc: %u runs %u pages trunc %u", d.nruns, d.npages_r, d.trunc);
  // page of VA
  CHECK(xnRpPageOfVa(0x8000000000ull) == 0 && xnRpPageOfVa(0xFEFFFFFFFFull) == XN_RP_PAGES - 1 && xnRpPageOfVa(0x7FFFFFFFFFull) == UINT32_MAX &&
        xnRpPageOfVa(0xFF00000000ull) == UINT32_MAX, "xnRpPageOfVa");
  // empty-drain cost (summary scan only)
  double t0 = now_us();
  for (int k = 0; k < 1000; k++) xnRpDrainSlot(slot, small, 100, &d);
  printf("  empty drain: %.2f us\n", (now_us() - t0) / 1000.0);
  ring_and_records(0, &dummy);
  overflow_burst(0, &dummy);
  coarse_mask(0, &dummy);
  rows_check(slot, 0, 0, &dummy);     // No rows (the common ticket)
  rows_check(slot, 1, 0, &dummy);
  rows_check(slot, 3000, 0, &dummy);
  rows_check(slot, 200000, 0, &dummy);  // most rows
  rows_ring(0, &dummy);
  ops_ring(0, &dummy);
  ws_split();
  g_flag = 2;  // W only: snapshots skip the R table
  overflow_burst(0, &dummy);
  g_flag = 0;
  split_records();
  printf("rawpages: %s\n", g_fail ? "FAIL" : "PASS");
  return g_fail ? 1 : 0;
}
