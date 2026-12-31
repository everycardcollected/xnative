// test_hang_marks.c: xn_hang_marks.h has to name the job that began and did not end, and nothing from an older ticket in the same row.
#include "xn_hang_marks.h"
#include <stdlib.h>
static HmRow rows[HM_ROWS]; static uint8_t marks[HM_BYTES]; static char text[1024];
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s\n%s\n", __LINE__, #x, text); return 1; } } while (0)
static uint32_t job(uint64_t t, uint64_t guest, uint32_t op) { const HmJob j = {.op = op, .pipe = 6000 + op, .nth = op + 1, .size = {op, 2, 3}, .shader = hmShader(guest), .form = 1}; return hmNote(rows, t, &j); }
static void set(uint64_t t, uint32_t i, int end) { marks[hmAt(t, i, 0)] = hmValue(t); if (end) marks[hmAt(t, i, 1)] = hmValue(t); }
int main(void) {
  for (uint32_t i = 1; i < HM_SHADERS; i++) CHECK(hmShader(kHmShader[i].guest) == i);
  CHECK(HM_SHADERS == 13 && !hmShader(0) && !hmShader(0x8dc389f500000000ull) && !hmShader(kHmShader[1].guest ^ 1u));
  // no two marks share a byte, none lies outside
  { uint8_t *hit = calloc(1, HM_BYTES); for (uint64_t t = 0; t < HM_ROWS; t++) for (uint32_t i = 0; i < HM_JOBS; i++) for (uint32_t e = 0; e < 2; e++) { const uint32_t a = hmAt(t, i, e); CHECK(a % 4 == 0 && a + 4 <= HM_SIZES && !hit[a]); hit[a] = 1; } free(hit); }
  const uint64_t t = 143369;
  CHECK(hmSay(text, sizeof text, rows, marks, t, 1) == 0 && !text[0]);
  for (uint32_t i = 0; i < 4; i++) CHECK(job(t, kHmShader[i + 1].guest, 100 + i) == i);
  hmSay(text, sizeof text, rows, marks, t, 1); CHECK(strstr(text, "began=0 ended=0") && strstr(text, "none of them runs: before 0e24ecbe"));
  set(t, 0, 1); hmSay(text, sizeof text, rows, marks, t, 1); CHECK(strstr(text, "after 0e24ecbe") && strstr(text, "and before e472d654") && !strstr(text, "BEGAN"));
  set(t, 1, 0); hmSay(text, sizeof text, rows, marks, t, 1); CHECK(strstr(text, "began=2 ended=1") && strstr(text, "BEGAN AND NOT ENDED: e472d654 RayPrePass_Opaque_SSR (marked job 2 of 4, job 102 of the ticket, op 101, p=6101, size 101,2,3, the pack's)") && !strstr(text, "or it still"));
  puts(text);
  rows[t % HM_ROWS].job[1].ind = 1; { const uint32_t g[3] = {4294967295u, 512, 1}; memcpy(marks + hmSizeAt(t, 1), g, sizeof g); }
  hmSay(text, sizeof text, rows, marks, t, 1); CHECK(strstr(text, "size 101,2,3 from memory: 4294967295,512,1 groups, the pack's"));
  for (uint64_t a = 0; a < HM_ROWS; a++) CHECK(hmSizeAt(a, 0) >= HM_SIZES && hmSizeAt(a, HM_JOBS - 1) + HM_SIZE <= HM_BYTES && hmSizeAt(a, 1) == hmSizeAt(a, 0) + HM_SIZE);
  set(t, 2, 0); hmSay(text, sizeof text, rows, marks, t, 0); CHECK(strstr(text, "ENDED: e472d654") && strstr(text, "and 1 more behind it") && strstr(text, "still waits for an earlier pass"));
  for (uint32_t i = 0; i < 4; i++) set(t, i, 1);
  hmSay(text, sizeof text, rows, marks, t, 1); CHECK(strstr(text, "all ended: what runs comes after 58f54c27"));
  // the row's next user sees none of the old marks
  const uint64_t u = t + HM_ROWS; CHECK(job(u, kHmShader[1].guest, 7) == 0 && hmValue(u) != hmValue(t));
  hmSay(text, sizeof text, rows, marks, u, 1); CHECK(strstr(text, "began=0 ended=0"));
  CHECK(hmSay(text, sizeof text, rows, marks, t, 1) == 0);
  // a full row leaves jobs out and says so; short room never overruns
  for (uint32_t i = 1; i < HM_JOBS + 3; i++) CHECK(job(u, kHmShader[2].guest, i) == (i < HM_JOBS ? i : UINT32_MAX));
  hmSay(text, sizeof text, rows, marks, u, 1); CHECK(strstr(text, "marked=32") && strstr(text, "left_out=3"));
  for (size_t m = 0; m < 400; m++) { char *b = malloc(m + 1); b[m] = 0x5a; const size_t k = hmSay(b, m, rows, marks, u, 0); CHECK(b[m] == 0x5a && (m < 2 || (k < m && strlen(b) == k))); free(b); }
  puts("test_hang_marks: ok"); return 0;
}
