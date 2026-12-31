#include "xn_alarm.h"

#include <stdarg.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
  _Atomic(const char *) kind;   // the caller's literal; NULL is free
  _Atomic uint64_t bad, first_frame;
  _Atomic int named;            // 0 free, 1 being written, 2 readable
  char first[120];
} Kind;
typedef struct { _Atomic uint64_t of; _Atomic int64_t open; Kind k[XN_ALARM_KINDS]; } Alarm;
static Alarm g_a[XN_ALARM_N];
static _Atomic uint64_t g_frame, g_frame3d;

static const char *const kName[XN_ALARM_N] = {
  "ray_blind", "draw_left_out", "query_unanswered", "colour_repaired", "call_skipped", "work_left_out",
  "limit_cut", "empty_binding", "replaced_at_creation",
};
// Kinds that are known to be right, with the reason. Nothing goes in here without one that was shown, not assumed.
static const struct { XnAlarm a; const char *kind, *why; } kKnown[] = {
  {XN_ALARM_REPLACED_AT_CREATION, "buffer: flag 00020000 dropped",
   "a buffer is plain memory: its size is its width, and no other bit of its flags is read (gfx_resource.c describe). What the console does with this bit is not known"},
  {XN_ALARM_REPLACED_AT_CREATION, "pipeline: made for quad lists",
   "nothing is drawn as triangles instead: a command list that sets the quad topology is refused whole and counted in draw_left_out (gfx_cmdlist.c topology); a mesh shader brings its own"},
  {XN_ALARM_REPLACED_AT_CREATION, "sampler: compare Never",
   "ours is Never too: the compare field stays 0, which is Never (gfx_desc.c samplerNative, exec_metal.m)"},
};
const char *xnAlarmName(XnAlarm a) { return (unsigned)a < XN_ALARM_N ? kName[a] : "?"; }
static const char *known(XnAlarm a, const char *kind) {
  for (size_t i = 0; i < sizeof kKnown / sizeof *kKnown; i++) if (kKnown[i].a == a && !strcmp(kKnown[i].kind, kind)) return kKnown[i].why;
  return NULL;
}

void xnAlarmFrame(uint64_t frame, uint64_t frame3d) {
  atomic_store_explicit(&g_frame, frame, memory_order_relaxed);
  atomic_store_explicit(&g_frame3d, frame3d, memory_order_relaxed);
}
void xnAlarmLooked(XnAlarm a, uint64_t n) {
  if ((unsigned)a < XN_ALARM_N) atomic_fetch_add_explicit(&g_a[a].of, n, memory_order_relaxed);
}
void xnAlarmOpen(XnAlarm a, int64_t n) {
  if ((unsigned)a < XN_ALARM_N) atomic_fetch_add_explicit(&g_a[a].open, n, memory_order_relaxed);
}
static Kind *find(Alarm *x, const char *kind) {
  for (uint32_t i = 0; i + 1 < XN_ALARM_KINDS; i++) {
    const char *was = atomic_load_explicit(&x->k[i].kind, memory_order_acquire);
    if (!was && atomic_compare_exchange_strong(&x->k[i].kind, &was, kind)) return &x->k[i];
    if (was == kind || !strcmp(was, kind)) return &x->k[i];   // a lost exchange leaves the winner in was
  }
  atomic_store_explicit(&x->k[XN_ALARM_KINDS - 1].kind, "other", memory_order_release);
  return &x->k[XN_ALARM_KINDS - 1];
}
void xnAlarmBad(XnAlarm a, const char *kind, uint64_t n, const char *fmt, ...) {
  if ((unsigned)a >= XN_ALARM_N || !n) return;
  Kind *k = find(&g_a[a], kind);
  atomic_fetch_add_explicit(&k->bad, n, memory_order_relaxed);
  int free_ = 0;
  if (atomic_load_explicit(&k->named, memory_order_relaxed) || !atomic_compare_exchange_strong(&k->named, &free_, 1)) return;
  atomic_store_explicit(&k->first_frame, atomic_load_explicit(&g_frame, memory_order_relaxed), memory_order_relaxed);
  va_list ap;
  va_start(ap, fmt); vsnprintf(k->first, sizeof k->first, fmt, ap); va_end(ap);
  for (char *p = k->first; *p; p++) if (*p == '"' || *p == '\\' || (unsigned char)*p < 0x20) *p = ' ';   // goes into JSON as it is
  atomic_store_explicit(&k->named, 2, memory_order_release);
}

void xnAlarmGet(XnAlarm a, XnAlarmState *out) {
  memset(out, 0, sizeof *out);
  if ((unsigned)a >= XN_ALARM_N) return;
  out->of = atomic_load_explicit(&g_a[a].of, memory_order_relaxed);
  out->open = atomic_load_explicit(&g_a[a].open, memory_order_relaxed);
  for (uint32_t i = 0; i < XN_ALARM_KINDS; i++) {
    Kind *k = &g_a[a].k[i];
    XnAlarmKind one = {.kind = atomic_load_explicit(&k->kind, memory_order_acquire), .bad = atomic_load_explicit(&k->bad, memory_order_relaxed)};
    if (!one.kind || !one.bad) continue;
    if (atomic_load_explicit(&k->named, memory_order_acquire) == 2) {
      one.first_frame = atomic_load_explicit(&k->first_frame, memory_order_relaxed);
      memcpy(one.first, k->first, sizeof one.first);
    }
    one.known = known(a, one.kind);
    *(one.known ? &out->known : &out->bad) += one.bad;
    uint32_t at = out->nkinds++;
    for (; at && out->kinds[at - 1].bad < one.bad; at--) out->kinds[at] = out->kinds[at - 1];
    out->kinds[at] = one;
  }
}
// A fault without a look still counts: the check forgot to say that it ran, the fault is real.
static int measured(const XnAlarmState *s) { return s->of || s->bad || s->known; }
static void verdict(int *fired, int *blind) {
  *fired = *blind = 0;
  for (int i = 0; i < XN_ALARM_N; i++) {
    XnAlarmState s;
    xnAlarmGet((XnAlarm)i, &s);
    *fired += s.bad != 0; *blind += !measured(&s);
  }
}

int g_xnAlarmPlant;
static char g_plant[128];
static _Atomic uint32_t g_planted;   // one bit for each place in g_plant
static uint64_t g_plant_frame = 600;
static _Atomic int g_split;   // the clean part has been reported
void xnAlarmPlantForTest(const char *list, uint64_t frame) {
  g_xnAlarmPlant = list != NULL;
  snprintf(g_plant, sizeof g_plant, ",%s,", list ? list : "");
  g_plant_frame = frame;
  atomic_store(&g_planted, 0); atomic_store(&g_split, 0);
}
int xnAlarmPlantSlow(const char *what) {
  char w[40];
  if (atomic_load_explicit(&g_frame3d, memory_order_relaxed) < g_plant_frame) return 0;
  snprintf(w, sizeof w, ",%s,", what);
  const char *at = strstr(g_plant, w);
  if (!at) return 0;
  uint32_t bit = 0;
  for (const char *p = g_plant; p < at; p++) bit += *p == ',';
  if (atomic_fetch_or(&g_planted, 1u << (bit & 31u)) & (1u << (bit & 31u))) return 0;
  if (!atomic_exchange(&g_split, 1)) {   // everything counted so far happened by itself
    fprintf(stderr, "[ALARM_PLANT] alarms before the first planted fault:\n");
    xnAlarmsPrint(stderr);
    fprintf(stderr, "[ALARM_PLANT] end of the part without planted faults\n");
  }
  fprintf(stderr, "[ALARM_PLANT] %s in frame %llu\n", what, (unsigned long long)atomic_load(&g_frame));
  return 1;
}

int xnAlarmsWriteJson(FILE *f, const char *indent) {
  int fired, blind;
  verdict(&fired, &blind);
  fprintf(f, "{\n%s  \"fired\": %d, \"silent\": %d, \"not_measured\": %d", indent, fired, XN_ALARM_N - fired - blind, blind);
  if (g_xnAlarmPlant) fprintf(f, ",\n%s  \"planted\": \"%.*s\"", indent, (int)strlen(g_plant) - 2, g_plant + 1);
  for (int i = 0; i < XN_ALARM_N; i++) {
    XnAlarmState s;
    xnAlarmGet((XnAlarm)i, &s);
    fprintf(f, ",\n%s  \"%s\": ", indent, kName[i]);
    if (!measured(&s)) { fprintf(f, "\"not measured\""); continue; }
    fprintf(f, "{\"bad\": %llu, \"of\": %llu, \"known\": %llu, ", (unsigned long long)s.bad, (unsigned long long)s.of, (unsigned long long)s.known);
    if (s.open > 0) fprintf(f, "\"open\": %lld, ", (long long)s.open);
    fprintf(f, "\"kinds\": [");
    for (uint32_t k = 0; k < s.nkinds; k++) {
      fprintf(f, "%s\n%s    {\"kind\": \"%s\", \"bad\": %llu, \"first_frame\": %llu, \"first\": \"%s\"", k ? "," : "", indent, s.kinds[k].kind,
              (unsigned long long)s.kinds[k].bad, (unsigned long long)s.kinds[k].first_frame, s.kinds[k].first);
      if (s.kinds[k].known) fprintf(f, ", \"known\": \"%s\"", s.kinds[k].known);
      fprintf(f, "}");
    }
    fprintf(f, "]}");
  }
  fprintf(f, "\n%s}", indent);
  return fired;
}
void xnAlarmsPrint(FILE *f) {
  int fired, blind;
  verdict(&fired, &blind);
  fprintf(f, "[ALARMS] %d fired, %d silent, %d not measured\n", fired, XN_ALARM_N - fired - blind, blind);
  for (int i = 0; i < XN_ALARM_N; i++) {
    XnAlarmState s;
    xnAlarmGet((XnAlarm)i, &s);
    if (!measured(&s)) { fprintf(f, "[ALARM] %s: not measured\n", kName[i]); continue; }
    fprintf(f, "[ALARM] %s: %llu of %llu", kName[i], (unsigned long long)s.bad, (unsigned long long)s.of);
    if (s.known) fprintf(f, ", and %llu known to be harmless", (unsigned long long)s.known);
    if (s.open > 0) fprintf(f, ", and %lld still open, no fault", (long long)s.open);
    fprintf(f, "\n");
    for (uint32_t k = 0; k < s.nkinds; k++)
      fprintf(f, "[ALARM]   %s: %llu, first in frame %llu: %s%s%s\n", s.kinds[k].kind, (unsigned long long)s.kinds[k].bad,
              (unsigned long long)s.kinds[k].first_frame, s.kinds[k].first, s.kinds[k].known ? " | harmless: " : "", s.kinds[k].known ? s.kinds[k].known : "");
  }
}
void xnAlarmResetForTest(void) {
  for (int i = 0; i < XN_ALARM_N; i++) {
    atomic_store(&g_a[i].of, 0); atomic_store(&g_a[i].open, 0);
    for (int k = 0; k < XN_ALARM_KINDS; k++) {
      Kind *x = &g_a[i].k[k];
      atomic_store(&x->kind, NULL); atomic_store(&x->bad, 0); atomic_store(&x->first_frame, 0); atomic_store(&x->named, 0); x->first[0] = 0;
    }
  }
  atomic_store(&g_frame, 0); atomic_store(&g_frame3d, 0);
}
