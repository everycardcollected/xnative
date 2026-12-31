// tool_text_facts <shader blob> <out folder> [<line of text_facts.tsv>]: our own Metal text of a shader without and with facts. CPU only.
// TEXT_FLAGS=0x11000000: more options, here SHADER_OPT_PROVEN and SHADER_OPT_FORMAT_TABLE, which the game asks for.
// TEXT_FORMS=0x100: SHADER_FORM_* (here SHADER_FORM_TEXT; SHADER_FORM_SLOTS is 0x200, SHADER_FORM_FIRST 0x400).
// TEXT_JOIN=1: of the shader with its two copies joined (SHADER_FORM_JOIN), which has a slot plan of its own.
#include "gpu.h"
#include "shader.h"
#include "compile/join.h"
#include "v2/access2.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
void shaderBuildGpuOptions(const ShaderCompileOpts *, gpuOptions *);
extern void (*gpuc2FactAsked)(uint32_t, uint32_t, uint32_t, uint32_t);   // emit2.c: what the text could use
static struct { uint32_t slot, uw, fb, bytes; } ask[256]; static unsigned nask;
static void asked(uint32_t slot, uint32_t uw, uint32_t fb, uint32_t bytes) {
  unsigned i = 0; while (i < nask && (ask[i].slot != slot || ask[i].uw != uw || ask[i].fb != fb)) i++;
  if (i == 256u) return;
  if (i == nask) { nask++; ask[i].slot = slot; ask[i].uw = uw; ask[i].fb = fb; ask[i].bytes = 0; }
  if (bytes > ask[i].bytes) ask[i].bytes = bytes;
}
static uint8_t *load(const char *p, size_t *n) {
  FILE *f = fopen(p, "rb"); if (!f) return NULL;
  fseek(f, 0, SEEK_END); *n = (size_t)ftell(f); rewind(f); uint8_t *b = malloc(*n + 1u); if (fread(b, 1, *n, f) != *n) { free(b); b = NULL; } fclose(f);
  return b;
}
// --hash <list of blobs> <n> <k>: a hash of the plain text of every n-th shader from the k-th on, to compare two builds of the translator
static int hashes(const char *list, unsigned step, unsigned from) {
  FILE *l = fopen(list, "r"); if (!l) return 1;
  char path[1024]; unsigned at = 0;
  while (fgets(path, sizeof path, l)) {
    path[strcspn(path, "\n")] = 0;
    if (at++ % step != from) continue;
    size_t n = 0; uint8_t *b = load(path, &n); if (!b) continue;
    gpuProgram q; memset(&q, 0, sizeof q); char why[160] = "";
    const char *name = strrchr(path, '/') ? strrchr(path, '/') + 1 : path;
    if (gpuOpen(b, n, &q, why) != GPU_OK) { printf("%s closed\n", name); free(b); continue; }
    if (getenv("TEXT_FORMS")) q.forms |= (uint32_t)strtoul(getenv("TEXT_FORMS"), NULL, 0);
    for (int bound = 0; bound < 2; bound++) {
      ShaderCompileOpts o = {0}; o.flags = SHADER_OPT_ENGINE_ABI | SHADER_OPT_FAST_MATH | SHADER_OPT_COMPACT_ATTRS | (bound ? SHADER_OPT_NATIVE_BIND : 0u);
      gpuOptions g; shaderBuildGpuOptions(&o, &g);
      gpuResult r; uint8_t key[32]; char hex[65]; char *t = NULL; size_t tn = 0;
      if (gpuMetalKey(&q, &g, &r, key, hex, &t, &tn) != GPU_OK) { printf("%s %d refused %s\n", name, bound, r.why); continue; }
      uint64_t h = 0xcbf29ce484222325ull; for (size_t i = 0; i < tn; i++) h = (h ^ (uint8_t)t[i]) * 0x100000001b3ull;
      printf("%s %d %016llx %zu plan %016llx%s\n", name, bound, (unsigned long long)h, tn, (unsigned long long)r.bind_plan_hash, strstr(t, "m126 = ") ? " older writer" : ""); free(t); gpuFree(&r);
    }
    free(b);
  }
  fclose(l);
  return 0;
}
int main(int argc, char **argv) {
  setenv("XNATIVE_MSC_PS", "0", 1); setenv("XNATIVE_MSC_CS", "0", 1);
  if (argc == 5 && !strcmp(argv[1], "--hash")) return hashes(argv[2], (unsigned)atoi(argv[3]), (unsigned)atoi(argv[4]));
  if (argc < 3) return 2;
  size_t n = 0; uint8_t *b = load(argv[1], &n); if (!b) return 1;
  gpuProgram q; memset(&q, 0, sizeof q); char why[160] = "";
  if (gpuOpen(b, n, &q, why) != GPU_OK) { printf("%s\n", why); return 1; }
  if (getenv("TEXT_FORMS")) q.forms |= (uint32_t)strtoul(getenv("TEXT_FORMS"), NULL, 0);   // as shader_bridge.c hands them on
  if (getenv("TEXT_JOIN")) { JoinPlan j; if (!joinCopies((uint32_t *)(uintptr_t)q.code, q.words, q.sgprs, &j, why)) { printf("not joined: %s\n", why); return 1; } q.sgprs = j.regs + 6u; }
  VariantProof vp; memset(&vp, 0, sizeof vp);
  for (int k = 0; k < (argc > 3 ? 2 : 1); k++) {
    ShaderCompileOpts o = {0}; o.flags = SHADER_OPT_ENGINE_ABI | SHADER_OPT_NATIVE_BIND | SHADER_OPT_FAST_MATH | SHADER_OPT_COMPACT_ATTRS; if (getenv("TEXT_FLAGS")) o.flags |= (uint32_t)strtoul(getenv("TEXT_FLAGS"), NULL, 0);
    gpuOptions g; shaderBuildGpuOptions(&o, &g);
    if (k) {
      // the columns as execNbTextParse reads them (src/exec/exec_native_bind.c)
      uint64_t *const m[6] = {vp.null_mask, vp.nonnull_mask, vp.float_view_mask, vp.uint_view_mask, vp.sint_view_mask, vp.linear_buf_mask};
      char *e = strchr(argv[3], '\t'); if (!e) return 1; strtoul(e + 1, &e, 10);
      for (int i = 0; i < 24; i++) m[i / 4][i % 4] = strtoull(e + 1, &e, 16);
      unsigned bp, uw, fb, v; int used;
      for (e++; sscanf(e, "%x:%u:%u=%u%n", &bp, &uw, &fb, &v, &used) == 4; e += used + (e[used] == ',')) vproofMergeMinBuf(&vp, (uint16_t)bp, (uint16_t)uw, fb, v);
      vp.enabled = vp.specialize = 1u; g.variant_proof = &vp;
    }
    gpuResult r; uint8_t key[32]; char hex[65]; char *t = NULL; size_t tn = 0;
    gpuc2FactAsked = k ? NULL : asked;
    if (gpuMetalKey(&q, &g, &r, key, hex, &t, &tn) != GPU_OK) { printf("%s\n", r.why); return 1; }
    char p[600]; snprintf(p, sizeof p, "%s/%s.metal", argv[2], k ? "facts" : "plain"); FILE *f = fopen(p, "wb"); if (!f) return 1; fwrite(t, 1, tn, f); fclose(f);
    if (!k) {
      printf("plan %016llx, %u slots\n", (unsigned long long)r.bind_plan_hash, r.nbind_slots);
      const BindSlotDesc *s = (const BindSlotDesc *)r.bind_slots;
      for (uint32_t i = 0; i < r.nbind_slots; i++) printf("slot %u class %u user %u byte %u flags %x\n", i, s[i].opcode_class, s[i].user_word, s[i].first_byte, s[i].flags);
      for (unsigned i = 0; i < nask; i++) printf("ask %u %u %u %u\n", ask[i].slot, ask[i].uw, ask[i].fb, ask[i].bytes);
    }
    free(t);
  }
  return 0;
}
