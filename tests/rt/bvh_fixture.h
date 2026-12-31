// Synthetic BVH fixture: shared layout. All scene data is generated; nothing is loaded.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Node pointer: (byte offset / 64) << 3 | type.
enum { T_TRI0 = 0, T_TRI1 = 1, T_TRI2 = 2, T_TRI3 = 3, T_BOX16 = 4, T_BOX32 = 5, T_INST = 6, T_USER = 7 };
#define PTR_NONE 0xffffffffu
#define PTR_MASK 0x1fffffffu           // 29 bits survive the stack tagging seen in the shaders

// Structure header words (structure starts on a 256-byte boundary).
enum { H_ROOT = 12, H_NODES = 13, H_PARENTS = 14 };
// Leaf words 12.. ; instance words 12..29
enum { L_FLAGS = 12, L_PAIR = 1u << 7, I_MASK = 12, I_META = 13, I_ROOT = 14, I_BASE = 15, I_T = 16, I_M = 19, I_PARENT = 29 };
#define I_ROOT_MASK 0x3fffffffu
#define I_NO_LINEAR 0x80000000u

enum { MODE_MODEL = 0, MODE_CONSERVATIVE = 1 };

typedef struct { float o[3], tmax, d[3]; uint32_t mask; float inv[3]; int32_t cull; } Ray;   // 48 bytes
typedef struct { float t; uint32_t inst, leaf, steps; } Hit;                                  // leaf = final node pointer
typedef struct { uint32_t w[4]; } IsectOut;

typedef struct { uint32_t *w; size_t bytes; uint32_t tlas; uint32_t ninst;
                 uint32_t meshn; } Scene;

// Fixture builder (bvh_fixture.c)
Scene scene_build(uint32_t quads_per_side, uint32_t inst_per_side);
void  scene_free(Scene *);
bool  scene_tri(const Scene *, uint32_t inst, uint32_t tri, float out[3][3]);  // world-to-object applied by caller
uint32_t scene_tri_count(const Scene *);
void  rays_coherent(Ray *, uint32_t n, uint32_t width);
void  rays_incoherent(Ray *, uint32_t n, uint64_t seed);
Ray   ray_make(float ox, float oy, float oz, float dx, float dy, float dz, float tmax);

// Reference (bvh_ref.c)
IsectOut ref_intersect(const uint32_t *base, uint32_t ptr, float tmax, const float o[3], const float d[3],
                       const float inv[3], bool sort, int mode);
Hit  ref_trace(const uint32_t *mem, uint32_t tlas_off, const Ray *, int mode, uint32_t ring, uint32_t *restarts);
void ref_tri(const float v[3][3], const float o[3], const float d[3], int mode, uint32_t out[4]);
float ref_ftz(float);
static inline float asf(uint32_t u) { union { uint32_t u; float f; } x = { u }; return x.f; }
static inline uint32_t asu(float f) { union { float f; uint32_t u; } x = { .f = f }; return x.u; }
