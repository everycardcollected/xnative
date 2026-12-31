// xn_hang_names.h has to name each kind of wild number planted in a made-up particle ticket, and nothing in a sound one.
#include "xn_hang_names.h"
enum { MEM = 1 << 20, N = 40 };
static uint8_t g_mem[MEM]; static HnJob g_ring[HN_RING]; static uint64_t g_gone;
#define BASE 0x500000000ull   // heap high word 5
static int rd(void *c, uint64_t va, void *out, uint64_t n) { (void)c; if (va < BASE || va + n > BASE + MEM || (g_gone && va <= g_gone && g_gone < va + n)) return 0; memcpy(out, g_mem + (va - BASE), n); return 1; }
static void put(uint32_t at, uint32_t v) { memcpy(g_mem + at, &v, 4); }
static void desc(uint32_t at, uint32_t to, uint32_t stride, uint32_t n) { put(at, (uint32_t)(BASE + to)); put(at + 4, 5u | stride << 16); put(at + 8, n); put(at + 12, 0); }
static uint32_t g_at;
static HnJob *job(uint64_t t, uint32_t sh, uint32_t table, uint32_t groups, uint32_t args) {
  HnJob *j = &g_ring[g_at++ & (HN_RING - 1u)]; memset(j, 0, sizeof *j);
  j->view_heap = 5ull << 32; j->key = sh; j->part = hnPart((uint64_t)sh << 32); j->count[0] = groups; j->count[1] = j->count[2] = 1; j->op = g_at;
  j->user[kHnPart[j->part].word] = table; if (args) { j->ind = 1; j->args = BASE + args; }
  atomic_store(&j->ticket, t); return j;
}
enum { T_INIT = 0x1000, T_COUNT = 0x2000, T_UPD = 0x3000, CB = 0x4000, LIVE = 0x5000, ARGS = 0x6000, T_APP = 0x7000, ARGS2 = 0x8000, EM = 0x10000 };
static void sound(void) {
  memset(g_mem, 0, sizeof g_mem); g_gone = 0;
  desc(T_INIT + 0x100, CB, 0, 16); put(CB + 4, N); desc(T_INIT + 0xc0, LIVE, 4, 1024); desc(T_INIT + 0x40, ARGS, 0, 32768);
  desc(T_COUNT + 0x60, EM, HN_REC, 1024 / 8); desc(T_UPD + 0x60, EM, HN_REC, 1024 / 8); desc(T_UPD + 0xc0, EM, HN_REC, 1024 / 8); desc(T_APP + 0x20, ARGS2, 0, 16384);
  for (uint32_t i = 0; i < N; i++) { put(LIVE + 4 * i, 100 * i); put(ARGS + 32 * i, (100 * i + 63) / 64); put(ARGS + 32 * i + 4, 1); put(ARGS + 32 * i + 8, 1); put(EM + i * HN_REC + 0x220, i % 17); put(EM + i * HN_REC + 0x4e4, i % 5); }
}
static HnSeen run(uint64_t t, char **text) {
  job(t - 1, 0xf378d3d0u, 0, 9, 0x20);   // another ticket's, not to be read
  job(t, 0xe5064ce8u, T_INIT, 1, 0); job(t, 0xf378d3d0u, T_COUNT, 24, 0); job(t, 0x12345678u, 0, 2, 0); job(t, 0x2a7b7bdau, T_APP, 8, 0); job(t, 0xd034aae1u, T_UPD, 0, ARGS2 + 32 * 3);
  for (uint32_t i = 0; i < N; i++) job(t, 0x8034f413u, T_UPD, 0, ARGS + 32 * i);
  job(t + 1, 0xf378d3d0u, 0, 9, 0x20);
  static char *buf; size_t len; free(buf); buf = NULL; FILE *f = open_memstream(&buf, &len);
  HnSeen s = hnSay(f, g_ring, t, rd, NULL); fclose(f); *text = buf; return s;
}
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s\n%s\n", __LINE__, #x, text); return 1; } } while (0)
int main(void) {
  char *text = ""; HnSeen s;
  sound(); s = run(10, &text);
  CHECK(s.jobs == N + 5u && !s.unread && !s.wild_sizes && !s.wild_live && !s.wild_shapes && !s.wild_second && strstr(text, "nothing wild") && strstr(text, "1 from Emit_AppendGenerateIndirectDispatchArgs's, 0 from elsewhere") && strstr(text, "40 emitters") && strstr(text, "most shapes 16, largest second count 4"));
  puts(text);
  sound(); put(ARGS + 32 * 7, 0x01000000u); put(LIVE + 28, 0x40000000u); s = run(20, &text);
  CHECK(s.wild_sizes == 1 && s.wild_live == 1 && strstr(text, "runs 16777216 x 1 x 1 groups") && strstr(text, "emitter 7 has 1073741824 particles"));
  sound(); put(ARGS + 32 * 7, ~0u); put(ARGS + 32 * 7 + 4, ~0u); put(ARGS + 32 * 7 + 8, ~0u); s = run(30, &text); CHECK(s.wild_sizes == 1);   // too large for 64 bits
  sound(); put(EM + 3 * HN_REC + 0x220, 0x3f800000u); s = run(40, &text); CHECK(s.wild_shapes == 1 && s.wild_second == 0 && strstr(text, "emitter 3 at"));
  sound(); put(EM + 5 * HN_REC + 0x4e4, 70000); s = run(50, &text); CHECK(s.wild_second == 1 && s.wild_shapes == 0);
  sound(); put(CB + 4, 0x7fffffffu); s = run(60, &text); CHECK(strstr(text, "WILD, the first 4,096 read") && s.jobs == N + 5u);
  sound(); g_gone = BASE + EM + 9 * HN_REC + 0x220; s = run(70, &text); CHECK(s.unread == 1 && !s.wild_shapes);   // memory that went away
  sound(); g_gone = BASE + T_COUNT + 0x60; s = run(80, &text); CHECK(s.unread == 1 && strstr(text, "39 of") == NULL && strstr(text, "40 of"));   // the records are found through the other jobs
  sound(); g_at = HN_RING - 5u; put(ARGS + 32 * 39, 99999999u); s = run(90, &text); CHECK(s.jobs == N + 5u && s.wild_sizes == 1 && strstr(text, "WILD SIZE: job 44"));   // over the end of the ring
  sound(); s = hnSay(stdout, g_ring, 12345, rd, NULL); CHECK(s.jobs == 0);
  puts("test_hang_names: ok"); return 0;
}
