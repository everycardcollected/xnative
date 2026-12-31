// Single-node cases with hand-derived answers, shared by the CPU and GPU runners.
#pragma once
#include "bvh_fixture.h"
typedef struct { const char *name; uint32_t ptr, sort; float o[3], d[3], inv[3], tmax;
                 int hit_model, hit_cons;                 // triangles/boxes: expected first-result validity
                 uint32_t want[4]; int check_want; } Case;
// Node memory is 64-byte units; unit numbers are the pointers' bits 3 and up.
#define CASE_UNITS 64
uint32_t cases_build(uint32_t *mem, Case *out);   // returns case count
bool case_hit(uint32_t ptr, const uint32_t r[4], float tmax);
