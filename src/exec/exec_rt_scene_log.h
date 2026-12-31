// exec_rt_scene_log.h: what the ray scenes looked like when each ray shader started, and why. Reports only.
//
// Which scene a shader traces is worked out inside it. The CPU sees the addresses in the tables and root words the shader is given
// (RslStart.given), and the log says so where it could not read them. With addresses, only those scenes are judged. Without, every scene in
// use is, and a case below then means "a scene in use was like this". In use: of the frames in which the game asked for builds, it asked for
// this one in the last or the one before, however many scenes there are. So a scene stays in use while the game builds nothing at all.
// Plain C, no Metal, no lock of its own: exec_rt.m calls it with rt->mu held, tests/unit/test_ray_scene_log.c alone.
#ifndef XNATIVE_EXEC_RT_SCENE_LOG_H
#define XNATIVE_EXEC_RT_SCENE_LOG_H

#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "xn_alarm.h"
#include "xn_rt_shaders.h"

typedef enum {
  RSL_NONE_BUILT,   // address 0 because the game has built no scene yet
  RSL_NO_TABLE,     // address 0 although there is a scene, and no switch of ours asked for it
  RSL_ALL_EMPTY,    // no judged scene has an object
  RSL_OLD,          // the game asked for a newer build than the one in the table
  RSL_NO_SLOT,      // the scene is not in the table
  RSL_OFF,          // in the table, switched off
  RSL_NONE_LEFT,    // the table is there, but no scene that we know is on, and none in use says why
  RSL_NO_MESH,      // objects whose mesh is missing or not ready; known only once the GPU has done the build
  RSL_FAULTS,
  RSL_SWITCH = RSL_FAULTS,   // from here on no faults. Address 0 because a switch of ours says so (RT_FIX, RAY_NONE)
  RSL_ONE_EMPTY,    // the game may do this on purpose
  RSL_NOT_GIVEN,    // in use, and old, off or in no slot, but the shader is given other scenes
  RSL_LONG_GONE,    // the same, not in use: the game may be done with it
  RSL_TABLE_ONLY,   // old, off or in no slot, and in a table of the shader, but whether the shader loads it is not known (xn_rt_scene_slots.h)
  RSL_GIVEN_NEW,    // a place that the shader loads names a scene nobody asked us to build
  RSL_OTHER_QUEUE,  // built on another queue, not ended, and no wait for it known when the dispatch was encoded. A wait can still be added
                    // until the ticket is handed over, so this is not decided
  RSL_CASES
} RslCase;
static const char *const kRslName[RSL_CASES] = {
  "no ray scene built yet", "a ray scene exists, but the shader is given no scene table", "no ray scene in use has an object",
  "a ray scene is older than the game asked for", "a ray scene is in no slot", "a recent ray scene is switched off", "no ray scene is left", "a ray scene has objects without a mesh",
  "no scene table, a switch of ours asked for it", "one of several ray scenes is empty", "a ray scene in use is old, off or gone, but the shader is given others",
  "a ray scene not built lately is off or gone", "a ray scene in the table is old, off or gone, not known if the shader loads it: not decided", "a table names a scene that was never built", "scene built on another queue, no wait for it known yet: not decided"};

enum { RSL_SCENES = 128, RSL_BUILDS = 256, RSL_QUEUES = 8, RSL_GIVEN = 16, RSL_PLACES = 16, RSL_TO = 12, RSL_LINES = 40000 };
typedef enum { RSL_ON, RSL_IS_OLD, RSL_IS_OUT, RSL_IS_OFF } RslState;
static const char *const kRslState[] = {"good", "old", "in no slot", "off"};
// Why a scene is not good: one name for each place in exec_rt.m.
typedef enum {
  RSL_W_NONE, RSL_W_ASKED, RSL_W_NO_SIZE, RSL_W_NO_MEMORY, RSL_W_NO_ROWS, RSL_W_NO_SOURCE, RSL_W_UNPACKED, RSL_W_COPY_PART, RSL_W_SCENE_FREED, RSL_W_SLOT_TAKEN,
  RSL_W_REBUILT, RSL_W_EMPTIED, RSL_W_OBJ_MEMORY, RSL_W_COPIED_OVER, RSL_W_OBJ_DROPPED, RSL_W_OBJ_BAD, RSL_W_HASH_FULL, RSL_W_OVERWRITTEN, RSL_W_EVICTED,
  RSL_W_COMPACTED, RSL_W_OBJ_FREED, RSL_W_PLANTED,
  RSL_W_LIMIT, RSL_WHYS
} RslWhy;
static const char *const kRslWhy[RSL_WHYS] = {
  "", "asked for, not built", "build failed, size 0", "build failed, no memory", "build failed, no memory for its object list", "copied from a scene we do not know",
  "unpacked from the game's own format", "copied, a part of the source was missing", "the game freed its memory", "all slots taken, another scene got its slot",
  "object rebuilt in new memory", "object replaced by an empty one", "no memory for an object", "object copied over",
  "object dropped", "object cannot be built", "object left our full list", "over budget, overwritten object dropped",
  "over budget, object thrown out", "32 submissions after an object got smaller", "the game freed an object (switched off by the CPU at once)", "planted",
  "too much kept for scenes (XNATIVE_RT_SCENE_HOLD)"};

typedef struct { uint64_t n, first, last, runFirst, longest, longestFirst; } RslCount;   // longest: frames in a row
// The objects behind a loss. in: the scene's own list of instances names it. That list is the game's memory as the CPU reads it.
typedef struct { uint32_t in, out, unknown; uint64_t va; } RslObjects;   // va: one of them, one that is in the scene if there is one
typedef struct { uint64_t n, first, last, in, out, unknown; } RslLoss;
typedef struct {
  uint64_t va, ticket;   // ticket, queue: of the last build
  uint32_t asked;        // RslLog.round of the game's last request
  uint32_t build;        // seq of the build in the table
  uint32_t objects, queue;
  RslState state;
  RslWhy why;
  // this frame
  uint32_t starts, given, bad, givenBad, lost;   // ray shaders that started, that were given this scene, the same while it was not good; losses
  uint32_t order, since;                         // the scene was the order-th build of the frame, 0: not built in it; starts since then
  uint32_t whys;                                 // bits: seen at a start or as a loss
  uint32_t nto, toMore;
  struct { uint32_t shader, at; } to[RSL_TO];    // given the address while the scene was not good
  uint8_t wasGood, told;                         // what the last line said; there was a line
  // the whole run
  uint32_t objLeast, objMost, objTold, missMost, missTold;   // objects per build; the most without a mesh in a judged build
  uint64_t asks, builds, judged, allStarts, allGiven, allBad, allGivenBad;
  RslCount badFrames, givenBadFrames;            // frames in which at least one start found it so
  RslLoss loss[RSL_WHYS];
  RslLoss kept[RSL_WHYS];                        // XNATIVE_RT_SCENE_HOLD=1: it would have been a loss, but the scene stayed on
  uint32_t keptNow, keptWhys; RslObjects keptObj;   // this frame
} RslScene;
typedef struct {
  uint64_t va, frame;
  uint32_t seq;
  uint8_t verdict;   // 0 none yet, 1 every object has its mesh, 2 not
  uint32_t missing, of;
  uint32_t runs[XN_RT_SHADERS];
  uint64_t first[XN_RT_SHADERS], last[XN_RT_SHADERS];
} RslBuild;
// at: byte in the table, RSL_AT_ROOT + byte for an address that stands in the root words themselves
enum { RSL_AT_ROOT = 1u << 16 };
typedef enum { RSL_LOADED, RSL_STANDS, RSL_UNKNOWN } RslHow;   // the shader loads this place; it does not; not known (xn_rt_scene_slots.h)
typedef struct { uint64_t va; uint32_t at; RslHow how; } RslGiven;
typedef struct {
  uint32_t asks;     // builds the game asked for, all scenes
  uint32_t nscenes;
  uint64_t frame;    // the newest frame number seen
  uint32_t round;    // frames in which the game asked for a build
  uint64_t roundFrame;
  int begun;
  uint32_t order;    // builds in this frame
  RslScene scenes[RSL_SCENES];
  RslBuild builds[RSL_BUILDS];
  uint64_t started[XN_RT_SHADERS], indirect[XN_RT_SHADERS];
  uint64_t meshLooked[XN_RT_SHADERS];   // dispatch and judged scene, with a verdict; NO_MESH counts the same pairs
  uint64_t meshPairs[XN_RT_SHADERS];
  uint64_t otherQueue[XN_RT_SHADERS];   // the same pairs, where the build is on another queue
  uint64_t addrRead[XN_RT_SHADERS], addrPart[XN_RT_SHADERS], addrNone[XN_RT_SHADERS];   // dispatches: a known scene found and all read; not all readable; none found
  RslGiven places[XN_RT_SHADERS][RSL_PLACES];                                           // told in [RAY_GIVEN]
  uint32_t nplaces[XN_RT_SHADERS];
  uint64_t placesMore, forgotten, forgottenInUse, lines, linesLeftOut;                  // no room
  RslCount count[XN_RT_SHADERS][RSL_CASES];
  FILE *out;         // NULL: stderr
} RslLog;

static inline RslScene *rslFind(RslLog *l, uint64_t va) {
  for (uint32_t i = 0; i < l->nscenes; i++) if (l->scenes[i].va == va) return &l->scenes[i];
  return NULL;
}
static inline int rslInUse(const RslLog *l, const RslScene *s) { return l->round - s->asked <= 1u; }
static inline FILE *rslLine(RslLog *l) {   // NULL: no more lines, counted
  if (l->lines >= RSL_LINES) { l->linesLeftOut++; return NULL; }
  l->lines++;
  return l->out ? l->out : stderr;
}
static inline void rslCount(RslCount *k, uint64_t n, uint64_t first, uint64_t last) {
  if (!k->n || first > k->last + 1) k->runFirst = first;   // not in a row with the ones before
  if (!k->n || first < k->first) k->first = first;
  if (!k->n || last > k->last) k->last = last;
  k->n += n;
  if (k->last - k->runFirst + 1 > k->longest) { k->longest = k->last - k->runFirst + 1; k->longestFirst = k->runFirst; }
}
static inline void rslAt(char out[16], uint32_t at) { snprintf(out, 16, at & RSL_AT_ROOT ? "root+%x" : "+%x", at & (RSL_AT_ROOT - 1u)); }
// The frame is over: one line for each scene in use that was not good in it, and one when a scene is good for the first time or again.
static inline void rslClose(RslLog *l) {
  for (uint32_t i = 0; i < l->nscenes; i++) {
    RslScene *s = &l->scenes[i];
    s->allStarts += s->starts; s->allGiven += s->given; s->allBad += s->bad; s->allGivenBad += s->givenBad;
    if (s->bad) rslCount(&s->badFrames, 1, l->frame, l->frame);
    if (s->givenBad) rslCount(&s->givenBadFrames, 1, l->frame, l->frame);
    const int good = s->state == RSL_ON && !s->bad && !s->lost, use = rslInUse(l, s);
    FILE *f;
    if ((good ? !s->told || !s->wasGood : use || s->lost || s->givenBad || !s->told || s->wasGood) && (f = rslLine(l))) {
      char b[1400], at[16];
      size_t n = 0;
#define RSL_PUT(...) do { if (n < sizeof b) n += (size_t)snprintf(b + n, sizeof b - n, __VA_ARGS__); } while (0)
      RSL_PUT("[RAY_STATE] frame %llu scene %llx objects %u %s: ", (unsigned long long)l->frame, (unsigned long long)s->va, s->objects, good ? "GOOD" : "BAD");
      RSL_PUT("bad at %u of %u starts, given to %u, bad at %u of these; at the end %s, lost %u times%s", s->bad, s->starts, s->given, s->givenBad, kRslState[s->state], s->lost, use ? "" : ", not in use");
      for (uint32_t w = 1; w < RSL_WHYS; w++) if (s->whys >> w & 1u) RSL_PUT(" | %s", kRslWhy[w]);
      if (s->nto) RSL_PUT(" | bad for");
      for (uint32_t k = 0; k < s->nto; k++) { rslAt(at, s->to[k].at); RSL_PUT(" %08x%s", (uint32_t)(kXnRtShaders[s->to[k].shader].hash >> 32), at); }
      if (s->toMore) RSL_PUT(" and %u more", s->toMore);
#undef RSL_PUT
      fprintf(f, "%s\n", b);
    }
    if (s->keptNow && (f = rslLine(l))) {
      fprintf(f, "[RAY_KEPT] frame %llu scene %llx: %u times", (unsigned long long)l->frame, (unsigned long long)s->va, s->keptNow);
      for (uint32_t w = 1; w < RSL_WHYS; w++) if (s->keptWhys >> w & 1u) fprintf(f, " | %s", kRslWhy[w]);
      fprintf(f, " | objects behind it: %u in the scene, %u not in it, %u not known, one is %llx\n", s->keptObj.in, s->keptObj.out, s->keptObj.unknown, (unsigned long long)s->keptObj.va);
    }
    s->keptNow = s->keptWhys = 0; s->keptObj = (RslObjects){0};
    s->told = 1; s->wasGood = (uint8_t)good;
    s->starts = s->given = s->bad = s->givenBad = s->lost = s->order = s->since = s->whys = s->nto = s->toMore = 0;
  }
  l->order = 0;
}
static inline void rslFrame(RslLog *l, uint64_t frame) {
  if (l->begun && frame <= l->frame) return;
  if (l->begun) rslClose(l);
  l->frame = frame; l->begun = 1;
}
// The game asks for a build at va. Until rslBuilt the table holds the scene before it.
static inline void rslAsk(RslLog *l, uint64_t va, uint64_t frame) {
  rslFrame(l, frame);
  if (!l->round || l->roundFrame != l->frame) { l->round++; l->roundFrame = l->frame; }
  RslScene *s = rslFind(l, va);
  if (!s) {
    if (l->nscenes == RSL_SCENES) {
      uint32_t old = 0;
      for (uint32_t i = 1; i < RSL_SCENES; i++) if (l->round - l->scenes[i].asked > l->round - l->scenes[old].asked) old = i;
      l->forgotten++; l->forgottenInUse += rslInUse(l, &l->scenes[old]);
      l->scenes[old] = l->scenes[--l->nscenes];
    }
    s = &l->scenes[l->nscenes++];
    memset(s, 0, sizeof *s);
    s->va = va; s->state = RSL_IS_OUT; s->why = RSL_W_ASKED;
  } else if (s->state == RSL_ON) {
    s->state = RSL_IS_OLD; s->why = RSL_W_ASKED;
  }
  s->asked = l->round; s->asks++; l->asks++;
}
static inline void rslOn(RslLog *l, RslScene *s, uint32_t queue, uint64_t ticket) { s->queue = queue; s->ticket = ticket; s->order = ++l->order; s->since = 0; s->builds++; }
static inline void rslBuilt(RslLog *l, uint64_t va, uint32_t seq, uint32_t objects, uint32_t queue, uint64_t ticket) {
  RslScene *s = rslFind(l, va);
  if (!s) return;
  s->state = RSL_ON; s->why = RSL_W_NONE; s->build = seq; s->objects = objects;
  rslOn(l, s, queue, ticket);
  if (s->builds == 1 || objects < s->objLeast) s->objLeast = objects;
  if (objects > s->objMost) s->objMost = objects;
  const uint32_t d = objects > s->objTold ? objects - s->objTold : s->objTold - objects;
  FILE *f;
  if ((s->builds == 1 || d > s->objTold / 20u) && (f = rslLine(l)))   // more than 5% since the last line
    fprintf(f, "[RAY_OBJECTS] frame %llu scene %llx objects %u, before %u\n", (unsigned long long)l->frame, (unsigned long long)va, objects, s->objTold);
  if (s->builds == 1 || d > s->objTold / 20u) s->objTold = objects;
  RslBuild *b = &l->builds[seq % RSL_BUILDS];
  memset(b, 0, sizeof *b);
  b->seq = seq; b->va = va; b->frame = l->frame;
}
static inline void rslCopied(RslLog *l, uint64_t va, uint64_t from, uint32_t queue, uint64_t ticket) {   // after rslAsk(va)
  RslScene *s = rslFind(l, va);
  const RslScene *o = rslFind(l, from);
  if (s && o) { s->state = o->state; s->why = o->why; s->build = o->build; s->objects = o->objects; rslOn(l, s, queue, ticket); }
}
// The table loses the scene: RSL_IS_OFF or RSL_IS_OUT. It stays known, with the first reason, until it is built again.
static inline void rslLost(RslLog *l, uint64_t va, RslState state, RslWhy why, uint64_t frame, const RslObjects *o) {
  static const RslObjects none;
  if (!o) o = &none;
  rslFrame(l, frame);
  RslScene *s = rslFind(l, va);
  if (!s) return;
  RslLoss *k = &s->loss[why];
  if (!k->n++) k->first = l->frame;
  k->last = l->frame; k->in += o->in; k->out += o->out; k->unknown += o->unknown;
  s->lost++; s->whys |= 1u << why;
  FILE *f = rslLine(l);
  if (f) {
    char when[80];
    if (s->order) snprintf(when, sizeof when, "after its build (number %u of %u so far), %u starts since", s->order, l->order, s->since);
    else snprintf(when, sizeof when, "before its build, %u builds so far", l->order);
    fprintf(f, "[RAY_LOST] frame %llu scene %llx objects %u was %s: %s, %s", (unsigned long long)l->frame, (unsigned long long)va, s->objects, kRslState[s->state], kRslWhy[why], when);
    if (o->in + o->out + o->unknown) fprintf(f, " | objects behind it: %u in the scene, %u not in it, %u not known, one is %llx", o->in, o->out, o->unknown, (unsigned long long)o->va);
    fputc('\n', f);
  }
  if (s->state == RSL_ON || s->state == RSL_IS_OLD || s->why == RSL_W_ASKED) s->why = why;
  if (s->state != RSL_IS_OUT) s->state = state;
}
// The table would have lost the scene, but what it needs is kept: it stays good. One line for each frame and scene, no fault.
static inline void rslKept(RslLog *l, uint64_t va, RslWhy why, uint64_t frame, const RslObjects *o) {
  rslFrame(l, frame);
  RslScene *s = rslFind(l, va);
  if (!s) return;
  RslLoss *k = &s->kept[why];
  if (!k->n++) k->first = l->frame;
  k->last = l->frame; k->in += o->in; k->out += o->out; k->unknown += o->unknown;
  s->keptNow++; s->keptWhys |= 1u << why;
  if (o->in ? !s->keptObj.in : !s->keptObj.va) s->keptObj.va = o->va;
  s->keptObj.in += o->in; s->keptObj.out += o->out; s->keptObj.unknown += o->unknown;
}

static inline void rslAdd(RslLog *l, uint32_t shader, RslCase c, uint64_t n, uint64_t first, uint64_t last) { rslCount(&l->count[shader][c], n, first, last); }
static inline void rslFault(RslLog *l, uint32_t shader, RslCase c, uint64_t frame, const RslScene *s) {
  rslAdd(l, shader, c, 1, frame, frame);
  if (c >= RSL_FAULTS) return;
  if (s) xnAlarmBad(XN_ALARM_RAY_BLIND, kRslName[c], 1, "%016llx %s, scene %llx, %u objects: %s", (unsigned long long)kXnRtShaders[shader].hash, kXnRtShaders[shader].name,
                    (unsigned long long)s->va, s->objects, kRslWhy[s->why]);
  else xnAlarmBad(XN_ALARM_RAY_BLIND, kRslName[c], 1, "%016llx %s", (unsigned long long)kXnRtShaders[shader].hash, kXnRtShaders[shader].name);
}
static inline void rslMesh(RslLog *l, uint32_t shader, const RslBuild *b, uint64_t n, uint64_t first, uint64_t last) {
  l->meshLooked[shader] += n;
  if (b->verdict != 2) return;
  rslAdd(l, shader, RSL_NO_MESH, n, first, last);
  xnAlarmBad(XN_ALARM_RAY_BLIND, kRslName[RSL_NO_MESH], n, "%016llx %s, from frame %llu, %u of %u objects", (unsigned long long)kXnRtShaders[shader].hash,
             kXnRtShaders[shader].name, (unsigned long long)first, b->missing, b->of);
}
// The GPU has done build seq: of its objects that are switched on, this many have no mesh. Dispatches that ran on it are charged now.
static inline void rslVerdict(RslLog *l, uint32_t seq, uint32_t missing, uint32_t of) {
  RslBuild *b = &l->builds[seq % RSL_BUILDS];
  if (b->seq != seq || b->verdict) return;
  b->verdict = missing ? 2 : 1; b->missing = missing; b->of = of;
  RslScene *s = rslFind(l, b->va);
  if (s) {
    s->judged++;
    if (missing > s->missMost) s->missMost = missing;
    const uint32_t d = missing > s->missTold ? missing - s->missTold : s->missTold - missing;
    FILE *f;
    if (d > of / 20u && (f = rslLine(l))) fprintf(f, "[RAY_OBJECTS] frame %llu scene %llx: %u of %u objects have no mesh, before %u\n", (unsigned long long)b->frame, (unsigned long long)b->va, missing, of, s->missTold);
    if (d > of / 20u) s->missTold = missing;
  }
  for (uint32_t i = 0; i < XN_RT_SHADERS; i++) if (b->runs[i]) rslMesh(l, i, b, b->runs[i], b->first[i], b->last[i]);
}
typedef struct {
  uint32_t shader;      // place in kXnRtShaders
  uint64_t table;       // the address the shader is given
  int bySwitch;         // a switch of ours took the table away
  int indirect;         // it may still have no groups
  uint64_t frame;
  uint64_t reached[RSL_QUEUES];   // by queue: builds up to this ticket are done, or the dispatch waits for them. Its own queue: all of them
  const uint32_t *root;           // the root words, NULL: not readable
  uint32_t nroot;
  RslGiven given[RSL_GIVEN];      // scenes named in the tables the root words point to
  uint32_t ngiven;
  int unsure;                     // the list of the places this shader loads is not whole: what is not surely loaded is not judged
  int part;                       // a table could not be read, or it names more scenes than there is room for
} RslStart;
static inline void rslStart(RslLog *l, const RslStart *a) {
  const uint32_t shader = a->shader;
  if (shader >= XN_RT_SHADERS) return;
  rslFrame(l, a->frame);
  l->started[shader]++;
  l->indirect[shader] += a->indirect != 0;
  uint32_t use = 0, empty = 0, on = 0, ng = 0, known = 0;
  int part = a->part;
  uint8_t seen[RSL_CASES] = {0};
  const RslScene *which[RSL_CASES] = {0};
#define RSL_SEE(c, s) do { if (!seen[c]) which[c] = (s); seen[c] = 1; } while (0)
  RslGiven g[2 * RSL_GIVEN];
  for (uint32_t k = 0; k < a->ngiven && k < RSL_GIVEN; k++) { g[ng++] = a->given[k]; if (a->given[k].how) continue; if (rslFind(l, a->given[k].va)) known++; else RSL_SEE(RSL_GIVEN_NEW, NULL); }
  for (uint32_t w = 0; a->root && w + 1u < a->nroot; w++) {
    const uint64_t va = a->root[w] | (uint64_t)(a->root[w + 1u] & 0xffffu) << 32;
    if (!va || !rslFind(l, va)) continue;
    if (ng == 2u * RSL_GIVEN) { part = 1; break; }
    g[ng++] = (RslGiven){.va = va, .at = RSL_AT_ROOT + 4u * w}; known++;
  }
  uint32_t doubt = 0;
  if (!a->table) RSL_SEE(a->bySwitch ? RSL_SWITCH : l->asks ? RSL_NO_TABLE : RSL_NONE_BUILT, NULL);
  else { l->addrPart[shader] += part != 0; l->addrNone[shader] += !part && !known; l->addrRead[shader] += !part && known; }
  for (uint32_t k = 0; k < ng; k++) {
    uint32_t p = 0;
    while (p < l->nplaces[shader] && (l->places[shader][p].va != g[k].va || l->places[shader][p].at != g[k].at)) p++;
    if (p < l->nplaces[shader]) continue;
    if (p == RSL_PLACES) { l->placesMore++; continue; }
    l->places[shader][l->nplaces[shader]++] = g[k];
    FILE *f = rslLine(l);
    char at[16];
    rslAt(at, g[k].at);
    if (f) fprintf(f, "[RAY_GIVEN] frame %llu %016llx %s: %s names scene %llx%s\n", (unsigned long long)a->frame, (unsigned long long)kXnRtShaders[shader].hash, kXnRtShaders[shader].name, at, (unsigned long long)g[k].va,
                   g[k].how == RSL_STANDS ? ", not loaded by the shader" : g[k].how ? ", not known if it is loaded" : "");
  }
  const int byAddress = known && !part;
  for (uint32_t i = 0; a->table && i < l->nscenes; i++) {   // without the table it sees no scene at all
    RslScene *s = &l->scenes[i];
    const int bad = s->state != RSL_ON;
    uint32_t given = 0;
    doubt = 0;
    for (uint32_t k = 0; k < ng; k++) {
      if (g[k].va != s->va || g[k].how == RSL_STANDS) continue;
      if (g[k].how) { doubt = bad; continue; }
      given = 1;
      if (!bad) continue;
      uint32_t p = 0;
      while (p < s->nto && (s->to[p].shader != shader || s->to[p].at != g[k].at)) p++;
      if (p < s->nto) continue;
      if (p == RSL_TO) s->toMore++; else { s->to[p].shader = shader; s->to[p].at = g[k].at; s->nto++; }
    }
    s->starts++; s->since++; s->given += given; s->bad += bad; s->givenBad += bad && given;
    if (bad) s->whys |= 1u << s->why;
    on += s->state == RSL_ON || s->state == RSL_IS_OLD;
    const int inUse = rslInUse(l, s);
    if (!given && (doubt || (bad && inUse && a->unsure))) { RSL_SEE(RSL_TABLE_ONLY, s); continue; }
    if (!given && (byAddress || !inUse || a->unsure)) { if (bad) RSL_SEE(inUse ? RSL_NOT_GIVEN : RSL_LONG_GONE, s); continue; }
    use++;
    if (s->state == RSL_IS_OUT) { RSL_SEE(RSL_NO_SLOT, s); continue; }
    if (s->state == RSL_IS_OFF) { RSL_SEE(RSL_OFF, s); continue; }
    if (s->state == RSL_IS_OLD) RSL_SEE(RSL_OLD, s);
    const uint64_t reached = a->reached[s->queue % RSL_QUEUES];
    l->otherQueue[shader] += reached != UINT64_MAX;
    if (s->ticket > reached) RSL_SEE(RSL_OTHER_QUEUE, s);
    if (!s->objects) { empty++; continue; }
    RslBuild *b = &l->builds[s->build % RSL_BUILDS];
    l->meshPairs[shader]++;
    if (b->seq != s->build) continue;   // more than RSL_BUILDS builds ago
    if (b->verdict) { rslMesh(l, shader, b, 1, a->frame, a->frame); continue; }
    if (!b->runs[shader]++) b->first[shader] = a->frame;
    b->last[shader] = a->frame;
  }
  if (use && empty == use) RSL_SEE(RSL_ALL_EMPTY, NULL);
  else if (empty) RSL_SEE(RSL_ONE_EMPTY, NULL);
  if (a->table && !on && !seen[RSL_NO_SLOT] && !seen[RSL_OFF]) RSL_SEE(RSL_NONE_LEFT, NULL);
#undef RSL_SEE
  for (uint32_t c = 0; c < RSL_CASES; c++) if (seen[c]) rslFault(l, shader, (RslCase)c, a->frame, which[c]);
}
static inline void rslPrint(RslLog *l, FILE *f) {   // once, at the end
  l->out = f;
  if (l->begun) rslClose(l);
#define U(x) (unsigned long long)(x)
  uint32_t idle = 0;
  for (uint32_t i = 0; i < l->nscenes; i++) {
    const RslScene *s = &l->scenes[i];
    const RslCount *a = &s->badFrames, *b = &s->givenBadFrames;
    fprintf(f, "[RAY_SCENE] scene %llx: asked for %llu times, built %llu with %u to %u objects, meshes looked at in %llu of these, at most %u without one; now %s%s%s | bad at %llu of %llu starts, %llu frames (%llu to %llu, at most %llu in a row from %llu)"
               " | given to %llu starts, bad at %llu of these, %llu frames (%llu to %llu, at most %llu in a row from %llu)\n",
            U(s->va), U(s->asks), U(s->builds), s->objLeast, s->objMost, U(s->judged), s->missMost, kRslState[s->state], *kRslWhy[s->why] ? ", " : "", kRslWhy[s->why], U(s->allBad), U(s->allStarts), U(a->n), U(a->first), U(a->last), U(a->longest),
            U(a->longestFirst), U(s->allGiven), U(s->allGivenBad), U(b->n), U(b->first), U(b->last), U(b->longest), U(b->longestFirst));
    for (uint32_t w = 0; w < RSL_WHYS; w++) {
      const RslLoss *k = &s->loss[w];
      if (k->n) fprintf(f, "[RAY_SCENE]   lost %llu times, frames %llu to %llu: %s | objects behind it: %llu in the scene, %llu not in it, %llu not known\n", U(k->n), U(k->first), U(k->last), kRslWhy[w],
                        U(k->in), U(k->out), U(k->unknown));
    }
    for (uint32_t w = 0; w < RSL_WHYS; w++) {
      const RslLoss *k = &s->kept[w];
      if (k->n) fprintf(f, "[RAY_SCENE]   kept %llu times, frames %llu to %llu: %s | objects behind it: %llu in the scene, %llu not in it, %llu not known\n", U(k->n), U(k->first), U(k->last), kRslWhy[w],
                        U(k->in), U(k->out), U(k->unknown));
    }
  }
  for (uint32_t i = 0; i < XN_RT_SHADERS; i++) {
    if (!l->started[i]) { idle++; continue; }
    uint64_t bad = 0;
    for (uint32_t c = 0; c < RSL_FAULTS; c++) bad += l->count[i][c].n;
    fprintf(f, "[RAY_SCENE] %016llx %s: dispatches=%llu indirect=%llu faults=%llu | not checked: meshes %llu of %llu | not decided: queue order %llu of %llu | "
               "scene address: read for %llu, not readable for %llu, none found for %llu\n",
            U(kXnRtShaders[i].hash), kXnRtShaders[i].name, U(l->started[i]), U(l->indirect[i]), U(bad), U(l->meshPairs[i] - l->meshLooked[i]), U(l->meshPairs[i]),
            U(l->count[i][RSL_OTHER_QUEUE].n), U(l->otherQueue[i]), U(l->addrRead[i]), U(l->addrPart[i]), U(l->addrNone[i]));
    for (uint32_t c = 0; c < RSL_CASES; c++) {
      const RslCount *k = &l->count[i][c];
      if (!k->n) continue;
      fprintf(f, "[RAY_SCENE]   %s%s: %llu, frames %llu to %llu, at most %llu frames in a row (from %llu)\n", c < RSL_FAULTS ? "" : "no fault: ", kRslName[c],
              U(k->n), U(k->first), U(k->last), U(k->longest), U(k->longestFirst));
    }
  }
  fprintf(f, "[RAY_SCENE] %u of %u ray shaders never started: not measured\n", idle, (unsigned)XN_RT_SHADERS);
  fprintf(f, "[RAY_SCENE] not checked for lack of room: %llu scenes forgotten, %llu of them in use; %llu places of a scene address; %llu lines of [RAY_STATE], [RAY_LOST] and [RAY_GIVEN]\n", U(l->forgotten),
          U(l->forgottenInUse), U(l->placesMore), U(l->linesLeftOut));
  fprintf(f, "[RAY_SCENE] a scene address read here stood in the first %u bytes of a table the shader got, or in its root words: it loads that place, but whether it walks the scene is not known. Where none is read, every scene of the last two "
             "frames with builds is judged. An indirect dispatch may have had no groups\n", 1024u);
#undef U
}
#endif
