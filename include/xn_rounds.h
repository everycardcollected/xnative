// Console barriers count finished waves as present, so Metal must keep counting them until every wave leaves the loop.
// The live_ counter in the Metal library identifies shaders that can use SHADER_OPT_ROUNDS.
// XNATIVE_ROUNDS=1: on. Off by default: a shader pack replaces the text's library by its checksum, so with a pack its own version of 264c5807 would no longer be found.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
static inline int xnRoundsOn(void) { const char *v = getenv("XNATIVE_ROUNDS"); return v && atoi(v) > 0; }
// Keep this shader on the Metal text path because only that path uses its entry in text_facts.tsv.
static inline int xnRoundsStaysText(uint64_t hash) { return hash == 0xaa73b05ac575b783ull; }
static inline int xnRoundsText(const void *lib, size_t len) {   // a library made from our Metal text that counts the living waves
  static const char name[] = "E5live_";   // the end of the mangled name of main0's variable: compile/compute.c, "threadgroup atomic_uint live_"
  return lib && len > sizeof name && memmem(lib, len, name, sizeof name - 1u) != NULL;
}
// Only scan shaders that took the text path because a possible d16 image instruction just triggers a closer look.
static inline int xnRoundsHalf(const void *code, size_t len) {
  for (size_t i = 0; i + 8u <= len; i += 4u) {
    uint32_t w[2]; memcpy(w, (const char *)code + i, sizeof w);
    if (w[0] >> 26 == 0x3cu && (w[0] >> 3 & 7u) == 1u && w[1] >> 31) return 1;
  }
  return 0;
}
