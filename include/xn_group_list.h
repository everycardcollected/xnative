// Compute shaders that can take their work from a list (SHADER_OPT_GROUP_LIST on the converter route, dxil_emit.c). Each of them walks over the
// triangles of one mesh for one particle emitter, 64 to a thread group, and takes three numbers from the dispatch: the group's own number, the
// emitter (user word 6) and the mesh record (user word 7). With a list bound, group i takes all three from entry i instead, so that a row of jobs
// becomes one dispatch of only those groups that can touch something (exec_boom_list.inc).
#pragma once
#include <stdint.h>
#include <stdlib.h>
// The processor chooses work for these particle shaders. One counts
// particles and the other four emit them. The switches can change live.
static inline uint8_t xnBoomKind(uint64_t guest) {
  switch ((uint32_t)(guest >> 32)) {
    case 0xf378d3d0u: return 1;
    case 0x103c8dd0u: case 0x95fb86e5u: case 0xd7244eb2u: case 0xafb969c4u: return 2;
    default: return 0;
  }
}
enum { XN_GROUP_LIST_EM = 6, XN_GROUP_LIST_REC = 7 };   // user words
// An entry: word 0 the group in the upper 16 bits, the emitter in the lower 16; word 1 the mesh record.
static const uint64_t kXnGroupList[] = { 0xf378d3d021393c9full, 0x103c8dd0af78072bull, 0x95fb86e53cadc380ull };
// XNATIVE_BOOM_LIST=0 dispatches each job separately.
static inline uint32_t xnBoomListStart(void) { const char *v = getenv("XNATIVE_BOOM_LIST"); const int n = v && *v ? atoi(v) : 1; return n < 0 ? 0u : n > 7 ? 7u : (uint32_t)n; }
static inline int xnGroupList(uint64_t guest) {
  const char *t = getenv("XNATIVE_GROUP_LIST");   // 1 without BOOM_LIST: the second form is there for a later `set BOOM_LIST`; 0: never
  if (t && *t ? atoi(t) == 0 : xnBoomListStart() == 0u) return 0;
  for (unsigned i = 0; i < sizeof kXnGroupList / sizeof *kXnGroupList; i++) if (kXnGroupList[i] == guest) return 1;
  return 0;
}
