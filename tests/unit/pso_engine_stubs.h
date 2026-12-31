// What gfx_pso.c calls of the engine and of the shader reader, for test_early_seen and test_storm, which link it without them. Weak: a test with the real ones keeps those.
#pragma once
#include "exec.h"
__attribute__((weak)) uint32_t execNbLearnInto(const char *path) { (void)path; return 0u; }
__attribute__((weak)) int shaderReadsFormats(const uint8_t *code, size_t len) { (void)code; (void)len; return 0; }
__attribute__((weak)) int gpuc2Corners(void) { return 0; }   // XNATIVE_CORNERS stays off
__attribute__((weak)) int shaderReadsCorners(const uint8_t *code, size_t len) { (void)code; (void)len; return 0; }
__attribute__((weak)) int execRoadLater(ExecHandle h, void (*run)(void *), void *arg) { (void)h; (void)run; (void)arg; return 0; }
__attribute__((weak)) int execRoadForm(Exec *e, ExecHandle h, const void *lib, size_t bytes, const uint32_t group[3], uint32_t simd, char why[160]) { (void)e; (void)h; (void)lib; (void)bytes; (void)group; (void)simd; (void)why; return 0; }
__attribute__((weak)) int execPipelineSecondForm(Exec *e, ExecHandle h, uint64_t guest, const void *lib, size_t bytes, const uint32_t group[3], uint32_t simd, char why[160]) { (void)e; (void)h; (void)guest; (void)lib; (void)bytes; (void)group; (void)simd; (void)why; return 0; }
