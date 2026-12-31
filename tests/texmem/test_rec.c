// Writes a recording for tests/texmem/replay_rec.rs with the real recorder (src/exec/xn_mc2rec.c) and the
// runtime's DirectStorage taps (ds_taps.inc), and the numbers of include/xn_mc2rec.h as the C compiler sees them. No game, no GPU.
// test_rec DIR writes DIR/game.rec, DIR/layout.txt and DIR/disk.txt (what mem was asked to write: page, offset, bytes)
#include <inttypes.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include "exec.h"
#include "mem.h"
#include "xn_mc2rec.h"

// what the taps call: a mem that notes the writes
typedef struct { Mem *mem; } XnRuntime;
static FILE *g_disk;
static int g_refuse;
static uint8_t g_bytes[MEM_PAGE];
static const uint64_t VA = 0x600000000ull;   // pages 40 and 41 are mapped here
void *memHostBegin(Mem *m, uint64_t va, uint64_t bytes, uint32_t access, uint64_t *bad) {
  (void)m; (void)bad;
  if (g_refuse) return NULL;
  if (access & MEM_W) fprintf(g_disk, "%" PRIu64 " %" PRIu64 " %" PRIu64 "\n", 40 + (va - VA) / MEM_PAGE, (uint64_t)(va % MEM_PAGE), bytes);
  return g_bytes;
}
void memHostEnd(Mem *m, uint64_t va, uint64_t bytes) { (void)m; (void)va; (void)bytes; }
void *memPageHostBegin(Mem *m, uint32_t p, uint32_t off, uint32_t bytes) {
  (void)m;
  if (g_refuse) return NULL;
  fprintf(g_disk, "%u %u %u\n", p, off, bytes);
  return g_bytes;
}
void memPageHostEnd(Mem *m, uint32_t p) { (void)m; (void)p; }
#include "ds_taps.inc"

static void layout(FILE *f) {
#define V(x) fprintf(f, #x " %llu\n", (unsigned long long)(x))
#define S(t) fprintf(f, "sizeof " #t " %zu\n", sizeof(t))
#define O(t, m) fprintf(f, #t "." #m " %zu\n", offsetof(t, m))
  V(XNREC_ITEM); V(XNREC_SUBMIT_OPS); V(XNREC_TICKET_END); V(XNREC_TWIN_CREATE); V(XNREC_TWIN_JOIN); V(XNREC_FAULT); V(XNREC_DS_WRITE);
  V(XNREC_DROP); V(XNREC_FOOTER); V(XNREC_TICKET_ITEMS); V(XNREC_MAP_EDIT_PAGES); V(XNREC_RES); V(XNREC_VIEW); V(XNREC_SCAN);
  V(XNREC_O_TARGET); V(XNREC_O_PASS); V(XNREC_O_DISPATCH); V(XNREC_O_COPY_TEX); V(XNREC_O_COPY_RAW); V(XNREC_O_CLEAR_TEX);
  V(XNREC_O_CLEAR_RAW); V(XNREC_O_LABEL); V(XNREC_O_MAP); V(XNREC_O_RESOLVE); V(XNREC_O_BUILD_AS); V(XNREC_O_COPY_AS); V(XNREC_F_W);
  V(XNREC_VERSION); V(XNREC_HF_GAME); V(XNREC_K_SUBMIT); V(MEM_W); V(XNREC_MEP_LAST); V(XNREC_TI_FLAG_OVERFLOW);
  V(XNREC_SCF_LAST); V(XNREC_SCF_EXACT); V(XNREC_SCE_GONE);
  O(XnrecFileHeader, version); O(XnrecFileHeader, header_bytes); O(XnrecFileHeader, flags); S(XnrecFileHeader);
  O(XnrecHdr, type); O(XnrecHdr, len); O(XnrecHdr, tid); S(XnrecHdr);
  O(XnrecRes, va); O(XnrecRes, serial); O(XnrecRes, slices); O(XnrecRes, flags); O(XnrecRes, nmip); O(XnrecRes, slice_stride); S(XnrecRes);
  O(XnrecResMip, off); O(XnrecResMip, bytes); S(XnrecResMip);
  O(XnrecView, serial); O(XnrecView, row); O(XnrecView, gen); O(XnrecView, format); O(XnrecView, level); O(XnrecView, levels);
  O(XnrecView, slice); O(XnrecView, slices);
  O(XnrecScanHdr, n); O(XnrecScanHdr, flags); S(XnrecScanHdr); O(XnrecScanEnt, row); O(XnrecScanEnt, gen); S(XnrecScanEnt);
  O(XnrecItem, arrival); O(XnrecItem, a); O(XnrecItem, tok); O(XnrecItem, queue); O(XnrecItem, kind);
  O(XnrecOpsHdr, tok); S(XnrecOpsHdr);
  O(XnrecOperand, a); O(XnrecOperand, b); O(XnrecOperand, cls); O(XnrecOperand, flags); O(XnrecOperand, x); O(XnrecOperand, y);
  O(XnrecOperand, z); S(XnrecOperand);
  O(XnrecTicket, ticket); O(XnrecTiHdr, ticket); O(XnrecTiHdr, n); S(XnrecTiHdr);
  O(XnrecMepHdr, va); O(XnrecMepHdr, number); O(XnrecMepHdr, queue); O(XnrecMepHdr, n); S(XnrecMepHdr);
  O(XnrecTwin, va); O(XnrecTwin, handle); O(XnrecJoin, va); O(XnrecJoin, handle); O(XnrecJoin, rc);
  O(XnrecFault, page); O(XnrecFault, part); O(XnrecFault, access); O(XnrecFault, ret);
  O(XnrecDsWrite, va); O(XnrecDsWrite, bytes); O(XnrecDsWrite, access); O(XnrecDsWrite, phys); O(XnrecDsWrite, ok);
#undef V
#undef S
#undef O
}

static void submit(const ExecStream *s, uint64_t number) {   // the records of exec.c for one submit in one ticket
  const uint64_t tok = xnrecToken();
  xnrecStreamOps(tok, s);
  const XnrecItem it = {.arrival = number, .a = number, .b = s->nops, .tok = tok, .queue = 3, .kind = XNREC_K_SUBMIT};
  xnrecEmit(XNREC_ITEM, &it, sizeof it);
  for (uint32_t k = 0; k < s->nmaps; k++)
    xnrecMapEditPages(s->maps[k].va, number, number, 3, s->page_list + s->maps[k].first_page, s->maps[k].pages);
  xnrecTicketNoteItem(number);
  xnrecTicketItems(number);
  const XnrecTicket t = {number, 0, 0};
  xnrecEmit(XNREC_TICKET_END, &t, sizeof t);
}
static void scan(void) {
  if (xnrecScanBegin(16)) { xnrecScanRow(5, 1); xnrecScanEnd(1); }
}
static uint64_t title_pfn(uint32_t page) { return ((uint64_t)page + 1) << 4; }

int main(int argc, char **argv) {
  char path[1024];
  if (argc < 2) return 2;
  snprintf(path, sizeof path, "%s/layout.txt", argv[1]);
  FILE *f = fopen(path, "w");
  if (!f) return 2;
  layout(f);
  fclose(f);
  snprintf(path, sizeof path, "%s/disk.txt", argv[1]);
  if (!(g_disk = fopen(path, "w"))) return 2;
  snprintf(path, sizeof path, "%s/game.rec", argv[1]);
  if (xnrecStart(path, 12, XNREC_START_GAME)) return 2;

  // A texture of two mips at VA, and a render target, handle 77, over its second mip.
  struct { XnrecRes h; XnrecResMip m[2]; } res = {
      {.va = VA, .bytes = 0x20000, .serial = 7, .format = 28, .levels = 2, .slices = 1, .samples = 1, .nmip = 2}, {{0, 0x10000}, {0x10000, 0x4000}}};
  xnrecEmit(XNREC_RES, &res, sizeof res);
  struct { XnrecRes h; XnrecResMip m[1]; } rt = {
      {.va = VA + 0x10000, .bytes = 0x4000, .serial = 8, .format = 28, .levels = 1, .slices = 1, .samples = 1, .flags = 1, .nmip = 1}, {{0, 0x4000}}};
  xnrecEmit(XNREC_RES, &rt, sizeof rt);
  const XnrecTwin tw = {.va = VA + 0x10000, .handle = 77};
  xnrecTwin(&tw);
  const XnrecJoin refused = {.va = VA, .handle = 77, .rc = 1};   // a join that failed names nothing
  xnrecEmit(XNREC_TWIN_JOIN, &refused, sizeof refused);
  const XnrecView v = {.serial = 7, .va = VA, .row = 5, .gen = 1, .format = 28, .levels = 2, .slices = 1};
  xnrecEmit(XNREC_VIEW, &v, sizeof v);
  scan();

  const uint32_t pages[] = {40, 41, 42};
  ExecMap map = {VA, 0, 2};
  const ExecLabel label = {.va = VA + 0x204, .value = 1, .bytes = 8};
  const ExecResolve resolve = {.count = 64, .to_va = VA + 0x1000};
  const ExecCopy copy = {.kind = EXEC_COPY_MEMORY, .from_va = VA + 0x9000000, .to_va = VA + 0x2000, .bytes = 0x100};
  const ExecClear clear = {.texture = 77};
  const ExecOp ops[] = {{.op = EXEC_OP_MAP}, {.op = EXEC_OP_LABEL}, {.op = EXEC_OP_RESOLVE}, {.op = EXEC_OP_COPY}, {.op = EXEC_OP_CLEAR}};
  ExecStream s = {.ops = ops, .nops = 5, .maps = &map, .nmaps = 1, .page_list = pages, .npage_list = 3, .labels = &label, .nlabels = 1,
                  .resolves = &resolve, .nresolves = 1, .copies = &copy, .ncopies = 1, .clears = &clear, .nclears = 1};
  submit(&s, 1);

  // A CPU store. DirectStorage by address, one of the two a read; by page: mapped, mapped later, no texture's; refused.
  const XnrecFault fault = {.page = 41, .part = 0, .access = MEM_W, .ret = 1};
  xnrecEmit(XNREC_FAULT, &fault, sizeof fault);
  XnRuntime run = {0};
  uint64_t bad = 0;
  if (ds_mem_begin(&run, VA + 0x3000, 0x800, MEM_R, &bad)) ds_mem_end(&run, VA + 0x3000, 0x800);
  if (ds_mem_begin(&run, VA + 0x10100, 0x300, MEM_W, &bad)) ds_mem_end(&run, VA + 0x10100, 0x300);
  static const uint32_t to[][3] = {{40, 0x8000, 0x1000}, {42, 0, 0x10000}, {99, 0, 0x10000}};
  for (int k = 0; k < 3; k++)
    if (ds_phys_page_begin(&run, title_pfn(to[k][0]), to[k][1], to[k][2])) ds_phys_page_end(&run, title_pfn(to[k][0]));
  g_refuse = 1;
  if (ds_mem_begin(&run, VA, 0x100, MEM_W, &bad) || ds_phys_page_begin(&run, title_pfn(40), 0, 0x100)) return 1;

  map = (ExecMap){VA, 2, 1};
  s.nops = 1;
  submit(&s, 2);
  scan();
  const uint64_t dropped = xnrecCounts().dropped;
  xnrecStop();
  fclose(g_disk);
  return dropped != 0;
}
