// exec_lane_order.h: does this GPU number the threads of a compute group as our shaders take for granted? Threads 0 to 31 of a group are its first SIMD group, in order, 32 to 63 the second, and so on.
// Metal doesn't promise it. The converter's compute shaders, a shader pack's and the proven forms (XNATIVE_PROVEN, xn_heavy.h) all rest on it. So the GPU is asked once when the game starts (exec_lane_order.inc).
// If it says no: one loud line, and the proven forms stay off. This part decides, without Metal: tests/unit/test_lane_order.m.
#pragma once
#include <stdint.h>
#include <stdio.h>
// Threads in a group, all sizes of the recorded compute jobs above 1. Every one is dispatched as a row (n, 1, 1), whatever the game wrote: 8x8x1 and 4x4x4 are rows of 64 (dxil_emit.c, tid).
static const uint32_t kXnLaneRows[] = {8, 25, 32, 48, 64, 128, 160, 256, 512};
enum { XN_LANE_ROWS = sizeof kXnLaneRows / sizeof *kXnLaneRows, XN_LANE_KERNELS = 2, XN_LANE_GROUPS = 128 };
// right[kernel][row]: threads that stood where they should. 1: all of them did. Else 0, and say[] holds the first one that didn't.
static inline int xnLaneOrderJudge(const uint32_t right[XN_LANE_KERNELS][XN_LANE_ROWS], char *say, size_t room) {
  for (uint32_t k = 0; k < XN_LANE_KERNELS; k++) for (uint32_t i = 0; i < XN_LANE_ROWS; i++) {
    const uint32_t all = kXnLaneRows[i] * XN_LANE_GROUPS;
    if (right[k][i] == all) continue;
    snprintf(say, room, "groups of %u%s: %u of %u threads where they should be", kXnLaneRows[i], k ? " with group memory" : "", right[k][i], all);
    return 0;
  }
  return 1;
}
