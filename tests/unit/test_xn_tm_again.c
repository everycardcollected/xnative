// The count of converted bytes that were read from the same place in a file before, and its switch, with real
// DirectStorage requests (src/app/dstorage.c). Run it in the checkout: its file goes into build/.
#include "xn_tm_again.h"
#include "xn_prof.h"
#include "xn_tm.h"
#include "xnative_dstorage.h"
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

enum { K = 16384 };
static int bad;
static XnTmAgain last;
static void step(const char *what, uint64_t moved, uint64_t in_place, uint64_t first, uint64_t unknown) {
  XnTmAgain n;
  xnTmAgainGet(&n);
  const uint64_t d[4] = {n.moved - last.moved, n.in_place - last.in_place, n.first - last.first, n.unknown - last.unknown};
  const uint64_t w[4] = {moved * K, in_place * K, first * K, unknown * K};
  int ok = !n.full;
  for (int i = 0; i < 4; i++) ok &= d[i] == w[i];
  if (!ok) bad++;
  printf("%-46s %s  moved %llu in_place %llu first %llu unknown %llu full %llu\n", what, ok ? "ok" : "WRONG", (unsigned long long)d[0] / K,
         (unsigned long long)d[1] / K, (unsigned long long)d[2] / K, (unsigned long long)d[3] / K, (unsigned long long)n.full);
  last = n;
}
// The four parts of a page.
static void conv(uint32_t page, uint64_t va) { for (uint32_t p = 0; p < 4; p++) xnTmAgainConvert(page, p, va + p * K, K); }

// the switch: one request of 64 KiB from a file into physical page 5
static uint64_t g_pfn = (5ull + 1) << 4;
static uint8_t g_page[4 * K];
static atomic_int g_list_reads;
static void *mem_begin(void *ctx, uint64_t va, uint64_t bytes, uint32_t access, uint64_t *bad_va) {
  (void)ctx; (void)access; (void)bad_va; (void)bytes;
  atomic_fetch_add(&g_list_reads, 1);
  return (void *)(uintptr_t)va;
}
static void mem_end(void *ctx, uint64_t va, uint64_t bytes) { (void)ctx; (void)va; (void)bytes; }
static void *page_begin(void *ctx, uint64_t pfn, uint32_t offset, uint32_t bytes) { (void)ctx; (void)bytes; return pfn == g_pfn ? g_page + offset : NULL; }
static void page_end(void *ctx, uint64_t pfn) { (void)ctx; (void)pfn; }
static void check(int ok, const char *what) { printf("%-46s %s\n", what, ok ? "ok" : "WRONG"); bad += !ok; }
static void request(const WCHAR *path, const char *what, bool again, bool stall, int want_reads) {
  g_xn_tm_again = again;
  g_xn_stall_on = stall;
  atomic_store(&g_list_reads, 0);
  memset(g_page, 0, sizeof g_page);
  XnDStorageHostOps ops = {.mem_host_begin = mem_begin, .mem_host_end = mem_end, .phys_page_begin = page_begin, .phys_page_end = page_end, .worker_threads = 1};
  IDStorageFactory *f = NULL; IDStorageQueue *q = NULL; IDStorageStatusArray *st = NULL; IDStorageFile *file = NULL;
  int ok = xnativeDStorageCreateFactory(&ops, &IID_IDStorageFactory, (void **)&f) == S_OK
        && f->v->CreateStatusArray(f, 1, "t", &IID_IDStorageStatusArray, (void **)&st) == S_OK
        && f->v->OpenFile(f, path, &IID_IDStorageFile, (void **)&file) == S_OK;
  DSTORAGE_QUEUE_DESC qd = {.SourceType = DSTORAGE_REQUEST_SOURCE_FILE, .Capacity = DSTORAGE_MAX_QUEUE_CAPACITY, .Priority = DSTORAGE_PRIORITY_NORMAL, .Name = "t"};
  ok = ok && f->v->CreateQueue(f, &qd, &IID_IDStorageQueue1, (void **)&q) == S_OK;
  check(ok, what);
  if (!ok) return;
  DSTORAGE_REQUEST d;
  memset(&d, 0, sizeof d);
  d.Options.SourceType = DSTORAGE_REQUEST_SOURCE_FILE;
  d.Options.DestinationType = DSTORAGE_REQUEST_DESTINATION_PHYSICAL_PAGES;
  d.Source.File.Source = file;
  d.Source.File.Size = d.UncompressedSize = 4 * K;
  d.Destination.Memory.Buffer = &g_pfn;
  d.Destination.Memory.Size = 4 * K;
  q->v->EnqueueRequest(q, &d);
  q->v->EnqueueStatus(q, st, 0);
  q->v->Submit(q);
  for (int i = 0; i < 20000 && !st->v->IsComplete(st, 0); i++) usleep(500);
  check(st->v->IsComplete(st, 0) && g_page[0] == 0x5a && g_page[4 * K - 1] == 0x5a, "  the bytes arrived");
  check(atomic_load(&g_list_reads) == want_reads, want_reads == 1 ? "  page list read once: by the request itself" : "  page list read twice");
  q->v->Release(q);
  file->v->Release(file);
  st->v->Release(st);
  f->v->Release(f);
  g_xn_tm_again = g_xn_stall_on = false;
}
static void switches(void) {
  char path[] = "build/xn_tm_again_XXXXXX";
  const int fd = mkstemp(path);
  memset(g_page, 0x5a, sizeof g_page);
  check(fd >= 0 && write(fd, g_page, sizeof g_page) == (ssize_t)sizeof g_page, "a file");
  WCHAR wide[64] = {0};
  for (size_t i = 0; path[i]; i++) wide[i] = (WCHAR)path[i];
  const uint64_t V = 0x4000000000ull;
  XnTmAgain n;
  last = (XnTmAgain){0};
  request(wide, "request, switch off", false, false, 1);
  xnTmAgainGet(&n);
  check(!n.parts && !n.spent_ns, "  the counter did nothing");
  conv(5, V); step("  the page is not known", 0, 0, 0, 4);
  request(wide, "request, X-ray with the old system", false, true, 2);
  conv(5, V); step("  the page is not known", 0, 0, 0, 4);
  request(wide, "request, switch on without the X-ray", true, false, 2);
  conv(5, V); step("  first read", 0, 0, 4, 0);
  request(wide, "the same request again", true, false, 2);
  conv(5, V + 1024 * K); step("  read again to another address", 4, 0, 0, 0);
  xnTmAgainGet(&n);
  check(n.parts == 16 && n.spent_ns > 0, "  parts and time");
  close(fd);
  unlink(path);
  xnTmAgainReset();
}

// with the real owner: a converted byte is never `same` and also moved or in_place. Page = granule of the address + 5.
#define TM_VA 0x4000000000ull
static uint32_t o_page(void *c, uint64_t va) { (void)c; return (uint32_t)((va - TM_VA) / (4 * K)) + 5; }
static void o_protect(void *c, const XnTmArm *a, uint32_t n) { (void)c; (void)a; (void)n; }
static void o_export(void *c, const XnTmSpan *s, uint32_t n) { (void)c; (void)s; (void)n; }
static int o_release(void *c, uint32_t id, uint32_t handle) { (void)c; (void)id; (void)handle; return 1; }
static void o_convert(void *c, const XnTmRange *r, uint32_t n, uint32_t why, void *u) {   // as xn_tm_game.c count_again
  (void)c; (void)why; (void)u;
  for (uint32_t i = 0; i < n; i++)
    for (uint64_t at = r[i].va + r[i].lo; at < r[i].va + r[i].hi; at += K) xnTmAgainConvert(o_page(NULL, at), at / K & 3, at, K);
}
static XnTm *g_tm;
static XnTmStats was;
static XnTmAgain was_again;
static uint32_t texture(uint64_t va, uint32_t handle) {
  const XnTmMip m = {0, 4 * K, 0, 0};
  const uint64_t key[4] = {71, 0, 0, 0};
  int made = 0;
  const uint32_t id = xnTmAdd(g_tm, va, 4 * K, key, &m, 1, handle, &made, NULL);
  xnTmName(g_tm, id, 1);
  return id;
}
static void owned(const char *what, uint64_t conv, uint64_t same, uint64_t in_place, uint64_t moved) {   // parts
  XnTmStats s; XnTmAgain a;
  xnTmSync(g_tm, XN_TM_SUBMIT, UINT64_MAX, NULL);
  xnTmStatsGet(g_tm, &s);
  xnTmAgainGet(&a);
  const uint64_t d[4] = {(s.converted - was.converted) / K, (s.refilled - was.refilled) / K, (a.in_place - was_again.in_place) / K, (a.moved - was_again.moved) / K};
  const int ok = d[0] == conv && d[1] == same && d[2] == in_place && d[3] == moved && d[1] + d[2] + d[3] <= d[0];
  bad += !ok;
  printf("%-46s %s  converted %llu same %llu in_place %llu moved %llu\n", what, ok ? "ok" : "WRONG", (unsigned long long)d[0], (unsigned long long)d[1],
         (unsigned long long)d[2], (unsigned long long)d[3]);
  was = s; was_again = a;
}
static void read_into(uint32_t page, uint64_t from) {   // the request writes the page, then says what it read
  xnTmWrote(g_tm, page, 0xf, XN_TM_W_RAW, 0);
  xnTmAgainRead(from, &page, 1, 0, 4 * K);
}
static void never_both(void) {
  const XnTmHost h = {NULL, o_page, o_protect, o_export, o_convert, o_release, NULL};
  g_tm = xnTmCreate(&h);
  was = (XnTmStats){0}; was_again = (XnTmAgain){0};
  const uint64_t A = 0x1234, V = TM_VA, W = TM_VA + 4 * K;
  read_into(5, A);
  uint32_t t = texture(V, 1); owned("owner: first use", 4, 0, 0, 0);
  xnTmRemove(g_tm, t);
  t = texture(V, 2); owned("owner: made again, nothing read since", 4, 4, 0, 0);
  read_into(5, A); owned("owner: read again into the same place", 4, 0, 4, 0);
  xnTmRemove(g_tm, t);
  read_into(5, A);
  t = texture(V, 3); owned("owner: read again AND made again", 4, 0, 4, 0);
  read_into(6, A);
  const uint32_t u = texture(W, 4); owned("owner: read again to another address", 4, 0, 0, 4);
  xnTmRemove(g_tm, u);
  (void)texture(W, 5); owned("owner: made again there", 4, 4, 0, 0);
  xnTmDestroy(g_tm);
  xnTmAgainReset();
}

int main(void) {
  const uint64_t A = 0x1234, B = 0x9999, V = 0x4000000000ull, W = 0x4100000000ull;
  const uint32_t p5 = 5, p6 = 6, p[2] = {5, 6}, hole[2] = {UINT32_MAX, 6};
  conv(5, V); step("memory no request wrote", 0, 0, 0, 4);
  xnTmAgainRead(A, &p5, 1, 0, 4 * K); conv(5, V); step("first read", 0, 0, 4, 0);
  conv(5, V); step("converted again without a read (counter a)", 0, 0, 4, 0);
  conv(5, W); step("a second texture on the same page", 0, 0, 4, 0);
  xnTmAgainRead(A, &p5, 1, 0, 4 * K); conv(5, V); step("read again to the same address", 0, 4, 0, 0);
  xnTmAgainRead(A, &p6, 1, 0, 4 * K); conv(6, W); step("read again to another address", 4, 0, 0, 0);
  conv(5, V); step("the old place again, not read since", 0, 0, 4, 0);
  xnTmAgainRead(B, &p6, 1, 0, 4 * K); conv(6, W); step("other content at a known address", 0, 0, 4, 0);
  xnTmAgainRead(A + 1, p, 2, 2 * K, 4 * K); conv(5, V); conv(6, W); step("new content over two pages, the rest not read", 0, 0, 8, 0);
  xnTmAgainRead(B, p, 2, 100, 4 * K); conv(5, V); conv(6, W); step("not on a part's border: whole parts only", 0, 0, 6, 2);
  xnTmAgainRead(B + 7, hole, 2, 0, 8 * K); conv(6, W); step("a page list with a hole", 0, 0, 4, 0);
  xnTmAgainReset();
  switches();
  never_both();
  printf("%s\n", bad ? "FAILED" : "all passed");
  return bad != 0;
}
