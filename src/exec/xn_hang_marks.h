// Track the twelve lighting jobs whose loops depend on input data.
// Six wait for a group vote and six search for a ray hit.
#pragma once
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef struct { uint64_t guest; const char *name; } HmShader;
static const HmShader kHmShader[] = {
  {0, "?"},
  {0x0e24ecbe4de7220bull, "SpatialFilter"}, {0xe472d654c54fe801ull, "RayPrePass_Opaque_SSR"}, {0x022d37ad55ad7d61ull, "TemporalResolve2"}, {0x58f54c270046607eull, "IrradianceCache_Shade"},
  {0x70c869c95007a30dull, "Tiling_Generate_Opaque"}, {0xe5e3e25d9630981dull, "GenerateRayBinOffsets"},
  {0xa403e76ec4754f54ull, "ScreenProbes_TraceRays"}, {0xa0ca56593b37d593ull, "Primary_GatherVBuffer"}, {0x4e0ef3bd6864cda7ull, "IrradianceCache_GatherVBuffer"}, {0x9b3b4265e8122ce7ull, "GatherAlphaVBuffer"},
  {0xbbcbacaebe2e06c0ull, "RaytraceVBuffer"}, {0x462ec7020ab5b00aull, "IrradianceCache_ShadowTrace"},
};
enum { HM_SHADERS = sizeof kHmShader / sizeof *kHmShader, HM_ROWS = 256, HM_JOBS = 32, HM_STEP = 4 };   // a mark is a fill, and those want 4 bytes
static inline uint8_t hmShader(uint64_t guest) { for (uint32_t i = 1; i < HM_SHADERS; i++) if (kHmShader[i].guest == guest) return (uint8_t)i; return 0u; }
typedef struct { uint32_t op, pipe, nth, size[3]; uint8_t shader, ind, form; } HmJob;   // nth: the ticket's job number, as disp= counts. form: 0 ours, 1 the pack's, 2 a copy of SHADER_ALT
typedef struct { uint64_t ticket; uint32_t n, over; HmJob job[HM_JOBS]; } HmRow;
static inline uint8_t hmValue(uint64_t ticket) { return (uint8_t)(1u + (ticket / HM_ROWS) % 255u); }   // so an older ticket's marks in the same row don't count
static inline uint32_t hmAt(uint64_t ticket, uint32_t job, uint32_t end) { return ((uint32_t)(ticket % HM_ROWS) * HM_JOBS + job) * 2u * HM_STEP + (end ? HM_STEP : 0u); }
enum { HM_SIZES = HM_ROWS * HM_JOBS * 2 * HM_STEP, HM_SIZE = 12, HM_BYTES = HM_SIZES + HM_ROWS * HM_JOBS * HM_SIZE };
// Behind the marks: the three group counts of a job that takes them from memory, copied by the GPU just in front of the job, as nothing else limits them and later jobs may write them again.
static inline uint32_t hmSizeAt(uint64_t ticket, uint32_t job) { return HM_SIZES + ((uint32_t)(ticket % HM_ROWS) * HM_JOBS + job) * HM_SIZE; }
// The job's place in the ticket's row, UINT32_MAX when the row is full.
static inline uint32_t hmNote(HmRow *rows, uint64_t ticket, const HmJob *j) {
  HmRow *r = &rows[ticket % HM_ROWS];
  if (r->ticket != ticket) { r->n = r->over = 0u; r->ticket = ticket; }
  if (r->n >= HM_JOBS) { r->over++; return UINT32_MAX; }
  r->job[r->n] = *j;
  return r->n++;
}
// groups: the copy, NULL before "began" stands there (then the copy is an older ticket's)
static inline int hmJobText(char *out, size_t max, const HmRow *r, uint32_t i, const volatile uint8_t *groups) {
  uint32_t g[3] = {0}; char from[64] = "";
  if (groups) for (uint32_t k = 0; k < sizeof g; k++) ((uint8_t *)g)[k] = groups[k];
  if (r->job[i].ind) { if (groups) snprintf(from, sizeof from, " from memory: %u,%u,%u groups", g[0], g[1], g[2]); else snprintf(from, sizeof from, " from memory"); }
  static const char *const form[3] = {"ours", "the pack's", "a copy"};
  const HmJob *j = &r->job[i];
  return snprintf(out, max, "%08x %s (marked job %u of %u, job %u of the ticket, op %u, p=%u, size %u,%u,%u%s, %s)", (uint32_t)(kHmShader[j->shader < HM_SHADERS ? j->shader : 0].guest >> 32),
                  kHmShader[j->shader < HM_SHADERS ? j->shader : 0].name, i + 1u, r->n, j->nth, j->op, j->pipe, j->size[0], j->size[1], j->size[2], from, form[j->form < 3u ? j->form : 0]);
}
// One line's worth about a ticket. "began" is written when all jobs before it in its encoder have ended, "ended" when it has. sure: when those of earlier passes have ended too;
// without it a job can also be open because it still waits for an earlier pass, and jobs of several passes can be open at once. The first open one is named, all are counted.
// Returns the number of characters, 0 when the ticket has no marks at all.
static inline size_t hmSay(char *out, size_t max, const HmRow *rows, const volatile uint8_t *marks, uint64_t ticket, int sure) {
  const HmRow *r = &rows[ticket % HM_ROWS];
  if (max) out[0] = 0;
  if (r->ticket != ticket || !r->n || max < 2u) return 0;
  uint32_t began = 0, ended = 0, nopen = 0, open = UINT32_MAX, next = UINT32_MAX;
  const uint8_t v = hmValue(ticket);
  const uint32_t n = r->n < HM_JOBS ? r->n : HM_JOBS;
  for (uint32_t i = 0; i < n; i++) {
    const int e = marks[hmAt(ticket, i, 1u)] == v, b = e || marks[hmAt(ticket, i, 0u)] == v;   // the end first: it's written last
    began += (uint32_t)b; ended += (uint32_t)e;
    if (b && !e) { nopen++; if (open == UINT32_MAX) open = i; }
    if (!b && next == UINT32_MAX) next = i;
  }
  size_t at = 0;
#define HM_G(i) (r->job[i].ind ? marks + hmSizeAt(ticket, (i)) : NULL)
#define HM_PUT(call) do { const int k_ = (call); if (k_ > 0) at += (size_t)k_; if (at >= max) return max - 1u; } while (0)
  HM_PUT(snprintf(out, max, " [HANG_MARKS] marked=%u began=%u ended=%u left_out=%u ", n, began, ended, r->over));
  if (open != UINT32_MAX) { HM_PUT(snprintf(out + at, max - at, "BEGAN AND NOT ENDED: ")); HM_PUT(hmJobText(out + at, max - at, r, open, HM_G(open)));
    if (nopen > 1u) HM_PUT(snprintf(out + at, max - at, " and %u more behind it", nopen - 1u));
    if (!sure) HM_PUT(snprintf(out + at, max - at, " (or it still waits for an earlier pass)"));
  }
  else if (next == UINT32_MAX) { HM_PUT(snprintf(out + at, max - at, "all ended: what runs comes after ")); HM_PUT(hmJobText(out + at, max - at, r, n - 1u, HM_G(n - 1u))); }
  else {
    HM_PUT(snprintf(out + at, max - at, "none of them runs: "));
    if (next) { HM_PUT(snprintf(out + at, max - at, "after ")); HM_PUT(hmJobText(out + at, max - at, r, next - 1u, HM_G(next - 1u))); HM_PUT(snprintf(out + at, max - at, " and ")); }
    HM_PUT(snprintf(out + at, max - at, "before ")); HM_PUT(hmJobText(out + at, max - at, r, next, NULL));
  }
#undef HM_PUT
#undef HM_G
  return at;
}
