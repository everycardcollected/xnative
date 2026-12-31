// The table of the interface's slots, include/xn_slot_manifest.h: a refused or unknown slot traps with E_NOTIMPL and one SLOT_UNKNOWN log line (slot,
// caller RVA, first args), handled ones pass silently, SLOT_COUNT / SLOT_FIRST count; the lists 71-74 / sync / wait as the recorder decodes them
// (this catches the TruncateWait64 and DecodeSyncAsFlush builds); every slot the table admits has its evidence and no refused one does; the priority
// slots are there. Modes: (none) exit 1 on any failure. --neg: planted wrong expectations, all to be caught (prints "ALL 3/3"), exit 1.
// --expect-killed: for the builds with a fault, exit 0 only if the checks FAIL.
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "xn_slot_manifest.h"

#if defined(XN_MUTANT_TruncateWait64)
#define MUTANT_NAME "TruncateWait64"
#elif defined(XN_MUTANT_DecodeSyncAsFlush)
#define MUTANT_NAME "DecodeSyncAsFlush"
#else
#define MUTANT_NAME "none"
#endif

static int g_checks = 0;
static int g_fail = 0;

#define CHECK(cond, ...)                                       \
  do {                                                         \
    g_checks++;                                                \
    if (!(cond)) {                                             \
      g_fail++;                                                \
      fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);     \
      fprintf(stderr, __VA_ARGS__);                            \
      fputc('\n', stderr);                                     \
    }                                                          \
  } while (0)

// hooks: a fake guest caller inside a fake module, and a captured log
typedef struct {
  uint64_t caller;
  char log[16][512];
  int nlog;
} Cap;

static uint64_t hook_caller(void *p) { return ((Cap *)p)->caller; }

static const char *hook_module(void *p, uint64_t va, uint64_t *base) {
  (void)p;
  if (va >= 0x140000000ull && va < 0x150000000ull) {
    *base = 0x140000000ull;
    return "title.exe";
  }
  return NULL;
}

static void hook_log(void *p, const char *line) {
  Cap *c = (Cap *)p;
  if (c->nlog < 16) snprintf(c->log[c->nlog], sizeof c->log[0], "%s", line);
  c->nlog++;
}

static XnSlotCounters g_ctr;

static XnSlotHooks hooks_for(Cap *c) {
  XnSlotHooks h = {c, hook_caller, hook_module, hook_log};
  return h;
}

static int decoded(const XnSlotDecoded *d, const char *name, uint64_t *out) {
  return xn_slot_decoded_get(d, name, out);
}

// suite
static void test_priority_slots_present(void) {
  static const struct { unsigned iface, slot; } pri[] = {
    {XN_SLOT_IF_LIST, 71}, {XN_SLOT_IF_LIST, 72}, {XN_SLOT_IF_LIST, 73}, {XN_SLOT_IF_LIST, 74},
    {XN_SLOT_IF_QUEUE, 20}, {XN_SLOT_IF_QUEUE, 28}, {XN_SLOT_IF_QUEUE, 31}, {XN_SLOT_IF_QUEUE, 34},
    {XN_SLOT_IF_QUEUE, 37}, {XN_SLOT_IF_DEV, 67}, {XN_SLOT_IF_DEV, 70}, {XN_SLOT_IF_DEV, 71},
    {XN_SLOT_IF_DEV, 74}, {XN_SLOT_IF_DEV, 75},
  };
  for (size_t i = 0; i < sizeof pri / sizeof pri[0]; i++) {
    const XnSlotEntry *e = xn_slot_entry(pri[i].iface, pri[i].slot);
    CHECK(e && e->name && e->state != XN_SLOT_ST_UNKNOWN, "priority slot %s %u has no manifest entry",
          xn_slot_iface_name(pri[i].iface), pri[i].slot);
  }
  // Queue 34 Signal2X / 37 WaitX: refused (the title never calls them, there is no handler).
  CHECK(!xn_slot_admitted(XN_SLOT_IF_QUEUE, 34) && !xn_slot_admitted(XN_SLOT_IF_QUEUE, 37), "queue 34/37 must refuse");
  // Device 74 is a disputed silent no-op the title calls: admitted (behaviour unchanged), tagged.
  const XnSlotEntry *d74 = xn_slot_entry(XN_SLOT_IF_DEV, 74);
  CHECK(d74 && (d74->flags & XN_SLOT_F_SILENT_NOOP) && (d74->flags & XN_SLOT_F_DISPUTED) && d74->dispute &&
            strcmp(d74->dispute, "D7") == 0,
        "device 74 must be silent-noop + disputed D7");
  for (unsigned s = 28; s <= 30; s++) {
    const XnSlotEntry *e = xn_slot_entry(XN_SLOT_IF_LIST, s);
    CHECK(e && (e->flags & XN_SLOT_F_SILENT_NOOP) && (e->flags & XN_SLOT_F_CALLED_TITLE), "list %u must be a title-called silent-noop", s);
  }
}

static void test_table_invariants(void) {
  unsigned admitted = 0;
  for (unsigned i = 0; i < XN_SLOT_IF_N; i++) {
    for (unsigned s = 0; s < xn_slot_nslots(i); s++) {
      const XnSlotEntry *e = xn_slot_entry(i, s);
      CHECK(e != NULL, "%s slot %u: no table row", xn_slot_iface_name(i), s);
      if (!e) continue;
      int adm = xn_slot_admitted(i, s);
      admitted += (unsigned)adm;
      if (adm) CHECK(e->flags & XN_SLOT_F_EV_LIVE, "%s %u admitted without LIVE evidence", xn_slot_iface_name(i), s);
      else CHECK(!(e->flags & XN_SLOT_F_EV_LIVE), "%s %u has a LIVE handler but is refused", xn_slot_iface_name(i), s);
      if (e->state == XN_SLOT_ST_VERIFIED)
        CHECK((e->flags & XN_SLOT_F_EV_TITLE) && !(e->flags & XN_SLOT_F_DISPUTED),
              "%s %u verified without TITLE evidence or while disputed", xn_slot_iface_name(i), s);
      if (e->flags & XN_SLOT_F_CALLED_UNPROVEN)
        CHECK(!(e->flags & XN_SLOT_F_EV_TITLE) && e->state == XN_SLOT_ST_UNVERIFIED,
              "%s %u called=unproven must be unverified-handler without TITLE", xn_slot_iface_name(i), s);
    }
    CHECK(xn_slot_entry(i, xn_slot_nslots(i)) == NULL, "%s: lookup past nslots must be NULL", xn_slot_iface_name(i));
  }
  CHECK(admitted == XN_SLOT_N_ADMITTED, "admitted %u != generated count %u", admitted, (unsigned)XN_SLOT_N_ADMITTED);
}

static void test_refused_slot_traps(void) {
  Cap cap = {.caller = 0x140123456ull};
  XnSlotHooks h = hooks_for(&cap);
  uint64_t a[4] = {0x2000, 0x1111, 0x2222, 0x3333};
  uint32_t hr = xn_slot_gate(&g_ctr, XN_SLOT_IF_QUEUE, 28, a, &h);  // GetDesc in the reference table: no handler
  CHECK(hr == XN_SLOT_E_NOTIMPL, "queue 28 gate hr=0x%x, want E_NOTIMPL", hr);
  CHECK(cap.nlog == 1, "queue 28: %d log lines, want 1", cap.nlog);
  const char *l = cap.log[0];
  CHECK(strncmp(l, "SLOT_UNKNOWN ", 13) == 0, "log does not start with SLOT_UNKNOWN: %s", l);
  CHECK(strstr(l, "iface=ID3D12CommandQueue_XS") && strstr(l, " slot=28 ") && strstr(l, "state=refuse"), "slot/state missing: %s", l);
  CHECK(strstr(l, "dispute=D2") != NULL, "dispute tag missing: %s", l);
  CHECK(strstr(l, "caller=0x140123456 (title.exe+0x123456)") != NULL, "caller RVA missing: %s", l);
  CHECK(strstr(l, "rcx=0x2000 rdx=0x1111 r8=0x2222 r9=0x3333") != NULL, "first args missing: %s", l);
  CHECK(strstr(l, "-> E_NOTIMPL") != NULL, "result missing: %s", l);
  // The trap log is bounded; the count is not.
  for (int i = 0; i < 20; i++) (void)xn_slot_gate(&g_ctr, XN_SLOT_IF_QUEUE, 28, a, &h);
  CHECK(cap.nlog == XN_SLOT_TRAP_LOG_MAX, "queue 28: %d log lines after 21 calls, want %d", cap.nlog, XN_SLOT_TRAP_LOG_MAX);
  CHECK(atomic_load(&g_ctr.count[XN_SLOT_IF_QUEUE][28]) == 21, "SLOT_COUNT queue 28 = %llu, want 21",
        (unsigned long long)atomic_load(&g_ctr.count[XN_SLOT_IF_QUEUE][28]));
}

static void test_unknown_slot_traps(void) {
  Cap cap = {.caller = 0x7000};  // caller outside any module
  XnSlotHooks h = hooks_for(&cap);
  uint64_t a[4] = {1, 2, 3, 4};
  uint32_t hr = xn_slot_gate(&g_ctr, XN_SLOT_IF_LIST, 190, a, &h);
  CHECK(hr == XN_SLOT_E_NOTIMPL, "list 190 gate hr=0x%x, want E_NOTIMPL", hr);
  CHECK(cap.nlog == 1 && strstr(cap.log[0], "SLOT_UNKNOWN ") && strstr(cap.log[0], " slot=190 ") &&
            strstr(cap.log[0], "state=unknown") && strstr(cap.log[0], "caller=0x7000 (?+0x0)"),
        "list 190 log wrong: %s", cap.nlog ? cap.log[0] : "(none)");
  // An implicit refusal in a disputed range keeps its dispute tag (one covers list 107-125).
  cap.nlog = 0;
  hr = xn_slot_gate(&g_ctr, XN_SLOT_IF_LIST, 110, a, &h);
  CHECK(hr == XN_SLOT_E_NOTIMPL && cap.nlog == 1 && strstr(cap.log[0], "state=unknown") && strstr(cap.log[0], "dispute=D11"),
        "list 110 log wrong: %s", cap.nlog ? cap.log[0] : "(none)");
}

static void test_handled_slot_admitted_silently(void) {
  Cap cap = {.caller = 0x140000100ull};
  XnSlotHooks h = hooks_for(&cap);
  uint64_t a[4] = {0xa, 0xb, 0xc, 0xd};
  for (int i = 0; i < 5; i++) {
    uint32_t hr = xn_slot_gate(&g_ctr, XN_SLOT_IF_LIST, 13, a, &h);
    CHECK(hr == 0, "list 13 (DrawIndexedInstanced) not admitted: 0x%x", hr);
  }
  CHECK(cap.nlog == 0, "handled slot produced %d log lines (default logs must stay byte-identical)", cap.nlog);
  CHECK(atomic_load(&g_ctr.count[XN_SLOT_IF_LIST][13]) == 5, "SLOT_COUNT list 13 wrong");
  CHECK(atomic_load(&g_ctr.seen[XN_SLOT_IF_LIST][13]) == 2 && g_ctr.first[XN_SLOT_IF_LIST][13].caller == 0x140000100ull &&
            g_ctr.first[XN_SLOT_IF_LIST][13].a[1] == 0xb,
        "SLOT_FIRST list 13 not recorded");
  // A disputed silent no-op the title calls stays admitted and silent.
  CHECK(xn_slot_gate(&g_ctr, XN_SLOT_IF_DEV, 74, a, &h) == 0 && cap.nlog == 0, "device 74 must stay admitted and silent");
  // Gate without counters still traps and logs.
  CHECK(xn_slot_gate(NULL, XN_SLOT_IF_QUEUE, 37, a, &h) == XN_SLOT_E_NOTIMPL && cap.nlog == 1, "queue 37 without counters");
}

static void test_dump(void) {
  Cap cap = {.caller = 0};
  XnSlotHooks h = hooks_for(&cap);
  xn_slot_dump(&g_ctr, &h);
  int count_line = 0, first_line = 0;
  for (int i = 0; i < cap.nlog && i < 16; i++) {
    if (strstr(cap.log[i], "SLOT_COUNT iface=ID3D12GraphicsCommandList6_XS slot=13 ") && strstr(cap.log[i], " n=5")) count_line = 1;
    if (strstr(cap.log[i], "SLOT_FIRST iface=ID3D12GraphicsCommandList6_XS slot=13 ") && strstr(cap.log[i], "rdx=0xb")) first_line = 1;
  }
  CHECK(count_line && first_line, "dump lacks SLOT_COUNT/SLOT_FIRST for list 13 (%d lines)", cap.nlog);
}

static void test_decode_wait64(void) {
  XnSlotDecoded d;
  uint64_t a[4] = {0x5000, 0x7fff00001000ull, 7, 0x123456789abcull};
  uint64_t stk[2] = {1, 0};
  CHECK(xn_slot_decode(XN_SLOT_IF_LIST, 74, a, stk, 2, &d) == 0, "list 74 decode failed");
  uint64_t v = 0;
  CHECK(d.op == XN_SLOT_OP_WAIT64, "list 74 op %u, want WAIT64", d.op);
  CHECK(decoded(&d, "addr", &v) && v == 0x7fff00001000ull, "list 74 addr 0x%llx", (unsigned long long)v);
  CHECK(decoded(&d, "cmp", &v) && v == 7, "list 74 cmp %llu", (unsigned long long)v);
  CHECK(decoded(&d, "ref", &v) && v == 0x123456789abcull, "list 74 ref 0x%llx, want the full 64-bit value", (unsigned long long)v);
  CHECK(decoded(&d, "flags", &v) && v == 1, "list 74 flags %llu", (unsigned long long)v);
  // 64-bit label write keeps its value too.
  uint64_t a72[4] = {0x5000, 0x9000, 0xfedcba9876543210ull, 0x800};
  CHECK(xn_slot_decode(XN_SLOT_IF_LIST, 72, a72, stk, 1, &d) == 0 && d.op == XN_SLOT_OP_LABEL64 &&
            decoded(&d, "value", &v) && v == 0xfedcba9876543210ull,
        "list 72 value/op wrong");
  // Queue fence Wait keeps a 64-bit value.
  uint64_t aq[4] = {0x6000, 0x7000, 0x1ffffffffull, 0};
  CHECK(xn_slot_decode(XN_SLOT_IF_QUEUE, 17, aq, NULL, 0, &d) == 0 && decoded(&d, "value", &v) && v == 0x1ffffffffull,
        "queue 17 value wrong");
}

static void test_decode_wait32(void) {
  XnSlotDecoded d;
  uint64_t a[4] = {0x5000, 0x2000, 3, 0xffffffff00000005ull};
  uint64_t stk[2] = {0xffffffffull, 0};
  uint64_t v = 0;
  CHECK(xn_slot_decode(XN_SLOT_IF_LIST, 73, a, stk, 2, &d) == 0 && d.op == XN_SLOT_OP_WAIT32, "list 73 op %u", d.op);
  CHECK(decoded(&d, "ref", &v) && v == 5, "list 73 ref 0x%llx, want 32-bit 5", (unsigned long long)v);
  CHECK(decoded(&d, "mask", &v) && v == 0xffffffffull, "list 73 mask");
  CHECK(xn_slot_decode(XN_SLOT_IF_LIST, 71, a, stk, 2, &d) == 0 && d.op == XN_SLOT_OP_LABEL32, "list 71 op %u", d.op);
}

static void test_decode_sync_ops(void) {
  XnSlotDecoded d;
  uint64_t a[4] = {0, 0, 0, 0};
  uint64_t stk[1] = {0};
  static const struct { unsigned iface, slot; uint8_t op; } want[] = {
    {XN_SLOT_IF_LIST, 73, XN_SLOT_OP_WAIT32},     {XN_SLOT_IF_LIST, 74, XN_SLOT_OP_WAIT64},
    {XN_SLOT_IF_LIST, 131, XN_SLOT_OP_SYNC_TOP},  {XN_SLOT_IF_LIST, 132, XN_SLOT_OP_SYNC_BOTTOM},
    {XN_SLOT_IF_QUEUE, 17, XN_SLOT_OP_FENCE_WAIT}, {XN_SLOT_IF_QUEUE, 16, XN_SLOT_OP_FENCE_SIGNAL},
    {XN_SLOT_IF_LIST, 69, XN_SLOT_OP_FLUSH},
  };
  for (size_t i = 0; i < sizeof want / sizeof want[0]; i++) {
    CHECK(xn_slot_decode(want[i].iface, want[i].slot, a, stk, 1, &d) == 0 && d.op == want[i].op,
          "%s %u decoded op %u, want %u", xn_slot_iface_name(want[i].iface), want[i].slot, d.op, want[i].op);
  }
  CHECK(xn_slot_decode(XN_SLOT_IF_LIST, 190, a, stk, 1, &d) != 0, "decode of an unknown slot must fail");
}

// r1 row 4: only the call whose count is 1 writes SLOT_FIRST
static XnSlotCounters g_ctr4;

static void test_first_writer_is_count_one(void) {
  memset(&g_ctr4, 0, sizeof g_ctr4);
  Cap cap = {.caller = 0x140000200ull};
  XnSlotHooks h = hooks_for(&cap);
  uint64_t a[4] = {1, 2, 3, 4};
  // Five calls already counted whose snapshot was never published: a later call must not elect itself.
  atomic_store(&g_ctr4.count[XN_SLOT_IF_LIST][12], 5);
  CHECK(xn_slot_gate(&g_ctr4, XN_SLOT_IF_LIST, 12, a, &h) == 0, "list 12 not admitted");
  CHECK(atomic_load(&g_ctr4.seen[XN_SLOT_IF_LIST][12]) != 2 && g_ctr4.first[XN_SLOT_IF_LIST][12].caller == 0,
        "row4: SLOT_FIRST written by call n=6 (only the n==1 caller may write it)");
  CHECK(atomic_load(&g_ctr4.count[XN_SLOT_IF_LIST][12]) == 6, "row4: count");
}

typedef struct {
  unsigned id;
  _Atomic int *logs;
} MtArg;

static uint64_t mt_caller(void *p) { return 0x140000000ull + ((MtArg *)p)->id; }
static void mt_log(void *p, const char *line) {
  (void)line;
  atomic_fetch_add(((MtArg *)p)->logs, 1);
}

enum { MT_THREADS = 8, MT_CALLS = 4000 };

static void *mt_worker(void *p) {
  MtArg *m = (MtArg *)p;
  XnSlotHooks h = {m, mt_caller, NULL, mt_log};
  uint64_t a[4] = {m->id, m->id * 2u, m->id * 3u, m->id * 4u};
  for (int i = 0; i < MT_CALLS; i++) {
    (void)xn_slot_gate(&g_ctr4, XN_SLOT_IF_LIST, 12, a, &h);   // admitted
    (void)xn_slot_gate(&g_ctr4, XN_SLOT_IF_QUEUE, 28, a, &h);  // refused
  }
  return NULL;
}

static void test_gate_multithreaded(void) {
  memset(&g_ctr4, 0, sizeof g_ctr4);
  _Atomic int logs = 0;
  pthread_t th[MT_THREADS];
  MtArg args[MT_THREADS];
  for (unsigned i = 0; i < MT_THREADS; i++) {
    args[i] = (MtArg){i + 1, &logs};
    pthread_create(&th[i], NULL, mt_worker, &args[i]);
  }
  for (unsigned i = 0; i < MT_THREADS; i++) pthread_join(th[i], NULL);
  uint64_t want = (uint64_t)MT_THREADS * MT_CALLS;
  CHECK(atomic_load(&g_ctr4.count[XN_SLOT_IF_LIST][12]) == want, "row4 MT: list 12 count %llu != %llu",
        (unsigned long long)atomic_load(&g_ctr4.count[XN_SLOT_IF_LIST][12]), (unsigned long long)want);
  CHECK(atomic_load(&g_ctr4.count[XN_SLOT_IF_QUEUE][28]) == want, "row4 MT: queue 28 count");
  for (unsigned k = 0; k < 2; k++) {
    unsigned i = k ? XN_SLOT_IF_QUEUE : XN_SLOT_IF_LIST, s = k ? 28 : 12;
    const XnSlotFirst *f = &g_ctr4.first[i][s];
    uint64_t id = f->a[0];
    CHECK(atomic_load(&g_ctr4.seen[i][s]) == 2 && id >= 1 && id <= MT_THREADS && f->a[1] == id * 2 &&
              f->a[2] == id * 3 && f->a[3] == id * 4 && f->caller == 0x140000000ull + id,
          "row4 MT: SLOT_FIRST for %s %u is not one coherent call", xn_slot_iface_name(i), s);
  }
  CHECK(atomic_load(&logs) == XN_SLOT_TRAP_LOG_MAX, "row4 MT: %d SLOT_UNKNOWN logs, want exactly %d", atomic_load(&logs),
        XN_SLOT_TRAP_LOG_MAX);
}

// r1 row 6: slots past the counter table are bounded too
static void test_overflow_slot_log_bounded(void) {
  memset(&g_ctr4, 0, sizeof g_ctr4);
  Cap cap = {.caller = 0x140000300ull};
  XnSlotHooks h = hooks_for(&cap);
  uint64_t a[4] = {0, 0, 0, 0};
  for (int i = 0; i < 9; i++) {
    int before = cap.nlog;
    uint32_t hr = xn_slot_gate(&g_ctr4, XN_SLOT_IF_LIST, 200, a, &h);  // >= XN_SLOT_MAX
    CHECK(hr == XN_SLOT_E_NOTIMPL, "row6: list 200 call %d hr 0x%x", i + 1, hr);
    if (i == 8) CHECK(cap.nlog == before, "row6: 9th call to list 200 logged (unbounded overflow logging)");
  }
  CHECK(cap.nlog == XN_SLOT_TRAP_LOG_MAX, "row6: %d logs for 9 overflow calls, want %d", cap.nlog, XN_SLOT_TRAP_LOG_MAX);
}

// r1 row 8: decode tolerates a NULL register array
static void test_decode_null_regs(void) {
  XnSlotDecoded d;
  uint64_t stk[1] = {1};
  uint64_t v = 0;
  CHECK(xn_slot_decode(XN_SLOT_IF_LIST, 74, NULL, stk, 1, &d) == 0, "row8: decode with a == NULL failed");
  CHECK(!decoded(&d, "addr", &v) && !decoded(&d, "ref", &v) && decoded(&d, "flags", &v) && v == 1,
        "row8: register fields must be reported missing when a == NULL");
}

// The trampoline refuses a call shaped as a C struct return before it checks the receiver: com_slot_trampoline calls d3d_slot_pretrap ->
// xn_slot_pretrap_kind before com_unwrap_proxy_pin (lint.slot_manifest enforces the order). Here queue 28 (GetDesc, refused) is called that way: RCX
// = return buffer (not a COM proxy), RDX = this. The answer must be SLOT_UNKNOWN + E_NOTIMPL from the registers alone.
static void test_pretrap_sret_refused(void) {
  memset(&g_ctr4, 0, sizeof g_ctr4);
  Cap cap = {.caller = 0x140abcdefull};
  XnSlotHooks h = hooks_for(&cap);
  uint64_t a[4] = {0x7ffe0000ull /* &ret */, 0x2000100ull /* this */, 0, 0};
  uint32_t hr = xn_slot_pretrap_kind(&g_ctr4, XN_SLOT_KINDID_QUEUE, 28, a, &h);
  CHECK(hr == XN_SLOT_E_NOTIMPL, "row1: C-sret queue 28 pre-trap hr 0x%x, want E_NOTIMPL", hr);
  CHECK(cap.nlog == 1 && strstr(cap.log[0], "SLOT_UNKNOWN iface=ID3D12CommandQueue_XS slot=28 ") &&
            strstr(cap.log[0], "rcx=0x7ffe0000 rdx=0x2000100") && strstr(cap.log[0], "-> E_NOTIMPL"),
        "row1: C-sret queue 28 did not log SLOT_UNKNOWN with ret/this registers: %s", cap.nlog ? cap.log[0] : "(none)");
  // Admitted slots (even C-sret ones, device 26) pass the pre-trap untouched and uncounted: exact existing path.
  hr = xn_slot_pretrap_kind(&g_ctr4, XN_SLOT_KINDID_DEV, 26, a, &h);
  CHECK(hr == 0 && atomic_load(&g_ctr4.count[XN_SLOT_IF_DEV][26]) == 0 && cap.nlog == 1,
        "row1: admitted device 26 must pass the pre-trap uncounted and unlogged");
  // Non-D3D12 kinds are not gated.
  CHECK(xn_slot_pretrap_kind(&g_ctr4, 0, 28, a, &h) == 0 && xn_slot_pretrap_kind(&g_ctr4, 1000, 28, a, &h) == 0,
        "row1: non-D3D12 kind gated");
}

// r1 row 5: refusal through the kind entry point for every D3D12 kind
static void test_kind_entry_refuses(void) {
  memset(&g_ctr4, 0, sizeof g_ctr4);
  uint64_t a[4] = {0, 0, 0, 0};
  int gated = 0;
  for (uint32_t k = 0; k < XN_SLOT_KIND_MAX + 4; k++) {
    int i = xn_slot_iface_of_kind_id(k);
    if (i < 0) {
      Cap cap = {.caller = 0};
      XnSlotHooks h = hooks_for(&cap);
      CHECK(xn_slot_trap_kind(&g_ctr4, k, 0, a, &h) == 0 && cap.nlog == 0, "row5: ungated kind %u trapped", k);
      continue;
    }
    gated++;
    CHECK(xn_slot_ifaces[i].kind_id == k, "row5: kind %u -> iface %d whose kind_id is %u", k, i, xn_slot_ifaces[i].kind_id);
    unsigned refused = 0, admitted = 0;
    int have_r = 0, have_a = 0;
    for (unsigned s = 0; s < xn_slot_nslots((unsigned)i) && !(have_r && have_a); s++) {
      if (!have_r && !xn_slot_admitted((unsigned)i, s)) refused = s, have_r = 1;
      if (!have_a && xn_slot_admitted((unsigned)i, s)) admitted = s, have_a = 1;
    }
    Cap cap = {.caller = 0x140000010ull};
    XnSlotHooks h = hooks_for(&cap);
    if (have_r) {
      uint32_t hr = xn_slot_trap_kind(&g_ctr4, k, refused, a, &h);
      CHECK(hr == XN_SLOT_E_NOTIMPL && cap.nlog == 1, "row5: kind %u (%s) slot %u not refused via xn_slot_trap_kind", k,
            xn_slot_iface_name((unsigned)i), refused);
    }
    unsigned past = xn_slot_nslots((unsigned)i);  // one past the vtable: unknown
    CHECK(xn_slot_trap_kind(&g_ctr4, k, past, a, &h) == XN_SLOT_E_NOTIMPL, "row5: kind %u slot %u (past nslots) admitted",
          k, past);
    if (have_a) {
      int before = cap.nlog;
      CHECK(xn_slot_trap_kind(&g_ctr4, k, admitted, a, &h) == 0 && cap.nlog == before &&
                atomic_load(&g_ctr4.count[i][admitted]) == 1,
            "row5: kind %u admitted slot %u not admitted silently and counted", k, admitted);
    }
  }
  CHECK(gated == XN_SLOT_IF_N, "row5: %d gated kinds, want %d", gated, XN_SLOT_IF_N);
}

// r1 row 7: one write(2) per line; concurrent writers never interleave
enum { WL_THREADS = 8, WL_LINES = 300 };
static int g_wl_fd = -1;

static void *wl_writer(void *p) {
  unsigned id = (unsigned)(uintptr_t)p;
  char line[400];
  for (int n = 0; n < WL_LINES; n++) {
    int k = snprintf(line, sizeof line, "SLOT_UNKNOWN t=%u n=%d ", id, n);
    memset(line + k, 'a' + (char)id, 300 - (size_t)k);
    line[300] = 0;
    (void)xn_slot_write_line(g_wl_fd, "[xnative] ", line);
  }
  return NULL;
}

static void test_write_line_atomic(void) {
  // O_APPEND file: each write(2) lands whole and contiguous; a line split over several writes (rt_log's prefix, body,
  // newline) can interleave with another thread's.
  char apath[] = "/tmp/xn_slot_wl.XXXXXX";
  int afd = mkstemp(apath);
  CHECK(afd >= 0, "row7: mkstemp");
  if (afd < 0) return;
  close(afd);
  g_wl_fd = open(apath, O_WRONLY | O_APPEND);
  pthread_t th[WL_THREADS];
  for (unsigned i = 0; i < WL_THREADS; i++) pthread_create(&th[i], NULL, wl_writer, (void *)(uintptr_t)i);
  for (unsigned i = 0; i < WL_THREADS; i++) pthread_join(th[i], NULL);
  close(g_wl_fd);
  FILE *f = fopen(apath, "r");
  unlink(apath);
  CHECK(f != NULL, "row7: reopen");
  if (!f) return;
  char buf[1024];
  int lines = 0, bad = 0;
  while (fgets(buf, sizeof buf, f)) {
    lines++;
    unsigned t;
    int n;
    size_t len = strlen(buf);
    if (len != 311 || sscanf(buf, "[xnative] SLOT_UNKNOWN t=%u n=%d ", &t, &n) != 2 || t >= WL_THREADS ||
        buf[len - 2] != (char)('a' + t))
      bad++;
  }
  fclose(f);
  CHECK(lines == WL_THREADS * WL_LINES && bad == 0, "row7: %d lines (want %d), %d torn", lines, WL_THREADS * WL_LINES, bad);
}

static void run_suite(void) {
  memset(&g_ctr, 0, sizeof g_ctr);
  test_priority_slots_present();
  test_table_invariants();
  test_refused_slot_traps();
  test_unknown_slot_traps();
  test_handled_slot_admitted_silently();
  test_dump();
  test_decode_wait64();
  test_decode_wait32();
  test_decode_sync_ops();
  test_first_writer_is_count_one();
  test_gate_multithreaded();
  test_overflow_slot_log_bounded();
  test_decode_null_regs();
  test_pretrap_sret_refused();
  test_kind_entry_refuses();
  test_write_line_atomic();
}

// --neg: three seeded wrong expectations; each must be caught by the same checks.
static int run_neg(void) {
  int caught = 0;
  XnSlotDecoded d;
  uint64_t a[4] = {0x5000, 0x1000, 7, 0x123456789ull};
  uint64_t stk[1] = {0};
  uint64_t v = 0;
  if (xn_slot_admitted(XN_SLOT_IF_QUEUE, 28)) printf("neg: queue 28 admitted?\n"); else caught++;
  if (xn_slot_decode(XN_SLOT_IF_LIST, 74, a, stk, 1, &d) == 0 && decoded(&d, "ref", &v) && v == (uint32_t)0x123456789ull)
    printf("neg: truncated ref accepted?\n");
  else caught++;
  if (xn_slot_decode(XN_SLOT_IF_LIST, 74, a, stk, 1, &d) == 0 && d.op == XN_SLOT_OP_FLUSH) printf("neg: wait decoded as flush?\n");
  else caught++;
  if (caught == 3) {
    printf("test_slot_manifest --neg: ALL 3/3 seeded expectations rejected\n");
    return 1;
  }
  printf("test_slot_manifest --neg: ONLY %d/3 seeded expectations rejected\n", caught);
  return 0;
}

int main(int argc, char **argv) {
  int neg = argc > 1 && strcmp(argv[1], "--neg") == 0;
  int expect_killed = argc > 1 && strcmp(argv[1], "--expect-killed") == 0;
  if (neg) return run_neg();
  run_suite();
  printf("test_slot_manifest: MUTANT=%s failed=%d/%d\n", MUTANT_NAME, g_fail, g_checks);
  if (expect_killed) {
    if (g_fail > 0) {
      printf("MUTANT %s KILLED (%d failing checks)\n", MUTANT_NAME, g_fail);
      return 0;
    }
    printf("MUTANT %s SURVIVED\n", MUTANT_NAME);
    return 1;
  }
  return g_fail ? 1 : 0;
}
