// Alarms for faults that would otherwise stay silent. Every run counts them; each should read 0.
//
// An alarm has two numbers: how often its check looked (of) and how often it found a fault (bad). With of == 0 the check
// never ran, and the report says "not measured". That is not the same as 0 faults and is never printed as one.
// Faults are kept by kind, each with its count and its first case: frame and name (shader, texture, call). A kind listed
// in kKnown (xn_alarm.c) as harmless, with its reason, is counted apart and does not fire. Any thread; no locks.
#ifndef XNATIVE_XN_ALARM_H
#define XNATIVE_XN_ALARM_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
  XN_ALARM_RAY_BLIND,           // ray dispatches that can hit nothing: scene off, never built, or shader not on the Metal scene
  XN_ALARM_DRAW_LEFT_OUT,       // draws and dispatches the game asked for that never ran
  XN_ALARM_QUERY_UNANSWERED,    // results of visibility queries, and predication, that the game asked for and never got, or got wrong; of: results asked for
  XN_ALARM_COLOUR_REPAIRED,     // pixels that were not finite or negative before the upscaler
  XN_ALARM_CALL_SKIPPED,        // calls that did nothing because an object was not found
  XN_ALARM_WORK_LEFT_OUT,       // copies, clears, fills and draws that the Metal side left out
  XN_ALARM_LIMIT_CUT,           // more items, or a larger size, than one of our fixed limits: the rest is dropped
  XN_ALARM_EMPTY_BINDING,       // a shader gets zeros, a dummy or a scratch where the game described something; counted when a
                                // binding is worked out, not again for each draw that reuses it. A shader may never read such
                                // a slot: the count names shader and slot to look at
  XN_ALARM_REPLACED_AT_CREATION,  // a texture, view, sampler or pipeline made different from what was asked, or a draw that uses it so
  XN_ALARM_N
} XnAlarm;
enum { XN_ALARM_KINDS = 32 };

const char *xnAlarmName(XnAlarm a);
void xnAlarmFrame(uint64_t frame, uint64_t frame3d);  // the frame that faults from now on belong to, and the 3D frames shown so far
void xnAlarmLooked(XnAlarm a, uint64_t n);            // the check ran n times
// n of them failed; counts no look. kind: a string literal; more than XN_ALARM_KINDS of them share the last one, "other".
void xnAlarmBad(XnAlarm a, const char *kind, uint64_t n, const char *fmt, ...) __attribute__((format(printf, 4, 5)));

// n more results that were asked for are not there yet (negative: they are). Printed apart; what is open when a run ends is no fault.
void xnAlarmOpen(XnAlarm a, int64_t n);

// n items asked for where we take at most limit: counts the look, counts a cut, returns what we take.
static inline uint32_t xnAlarmLimit(const char *kind, uint32_t n, uint32_t limit) {
  xnAlarmLooked(XN_ALARM_LIMIT_CUT, 1);
  if (n <= limit) return n;
  xnAlarmBad(XN_ALARM_LIMIT_CUT, kind, 1, "%u asked, %u taken", n, limit);
  return limit;
}

typedef struct { const char *kind, *known; uint64_t bad, first_frame; char first[120]; } XnAlarmKind;   // known: why it is harmless, or NULL
typedef struct { uint64_t of, bad, known; int64_t open; uint32_t nkinds; XnAlarmKind kinds[XN_ALARM_KINDS]; } XnAlarmState;   // most frequent kind first
void xnAlarmGet(XnAlarm a, XnAlarmState *out);
// For tests. xnAlarmPlantForTest(list, frame), list of draw,call,fill,ray_scene,query,colour,limit,binding,create,mask,ray_args,
// ray_table,ray_empty,ray_mesh,ray_old,ray_slot: 1 a single time for each name listed, once the run has reached 3D frame
// `frame`. The caller then makes that fault really happen, to prove that its alarm fires.
extern int g_xnAlarmPlant;   // 0 unless something is listed
int xnAlarmPlantSlow(const char *what);
static inline int xnAlarmPlant(const char *what) { return __builtin_expect(g_xnAlarmPlant != 0, 0) && xnAlarmPlantSlow(what); }
int xnAlarmsWriteJson(FILE *f, const char *indent);   // {"fired": n, "silent": n, "not_measured": n, "<name>": {...} or "not measured"}; returns fired
void xnAlarmsPrint(FILE *f);                          // the verdict line, then one line for each alarm and each of its kinds
void xnAlarmResetForTest(void);
void xnAlarmPlantForTest(const char *list, uint64_t frame);   // NULL: nothing planted

#ifdef __cplusplus
}
#endif
#endif
