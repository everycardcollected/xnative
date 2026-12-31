// The light beam shader's text (gpucLightBeamsText, src/gpuc/compile/compile.c): exactly its fences, its address table and the call for whole-number images change, nothing else. CPU only.
// test_light_beams [<blob of ca29e9772ae6cf15> [<file for the text>]]: also translates the real shader and checks that it is recognised and rewritten.
#include "gpu.h"
#include "shader.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
int gpuc2MscEnabled(const gpuProgram *, const gpuOptions *);
void shaderBuildGpuOptions(const ShaderCompileOpts *, gpuOptions *);
static int bad;
#define CHECK(x) do { if (!(x)) { printf("FAIL line %d: %s\n", __LINE__, #x); bad++; } } while (0)
#define FALL "#define FENCE atomic_thread_fence(mem_flags::mem_device | mem_flags::mem_texture, memory_order_seq_cst, thread_scope_device);\n"
#define CALL "#define IMG_LD_ATTR __attribute__((noinline)) static\n"
#define LINE "#define IMG_LD_ATTR XN_AI inline\n"
#define FOWN "#define FENCE atomic_thread_fence(mem_flags::mem_texture, memory_order_seq_cst, thread_scope_thread);\n"
static int is(const char *in, const char *want) {
  size_t n = 0; char *t = gpucLightBeamsText(in, strlen(in), &n);
  int ok = want ? t && n == strlen(want) && !strcmp(t, want) : !t;
  if (!ok) printf("got:\n%s\nwanted:\n%s\n", t ? t : "(nothing)", want ? want : "(nothing)");
  free(t); return ok;
}
static unsigned count(const char *t, const char *what) { unsigned n = 0; for (const char *s = t; (s = strstr(s, what)); s++) n++; return n; }
int main(int argc, char **argv) {
#define HEAD(F, NS) F "uint cb(" NS " &sl) { return 0; }\nvoid f(" NS " *ns_) {\n"
#define OLD "const device NativeSlot"
#define NEW "constant NativeSlot"
  // the table, a cast through it, a reference made from it, a texture that is written
  CHECK(is(HEAD(FALL, OLD) "a = (*(device const texture2d<float> *)&ns_[3].address_or_read_id).read(u);\n  device const texture2d<float> &_tx1 = *(device const texture2d<float> *)&ns_[8].address_or_read_id;\n"
                "t = *(device const texture3d<uint, access::read_write> *)&ns_[25].write_or_compare_id;\nFENCE\n}\n",
           HEAD(FOWN, NEW) "a = (*(constant texture2d<float> *)&ns_[3].address_or_read_id).read(u);\n  constant texture2d<float> &_tx1 = *(constant texture2d<float> *)&ns_[8].address_or_read_id;\n"
                "t = *(constant texture3d<uint, access::read_write> *)&ns_[25].write_or_compare_id;\nFENCE\n}\n"));
  // textures from the heap, other fences and other device memory stay
#define STAY "a = (*(device const texture2d<float> *)&VIEWS[r].read).read(u);\n  device const texture2d<float> &_tx2 = *(device const texture2d<float> *)&VIEWS[r].read;\nconst device uint *p;\n#define FENCE_DEV x\nFENCE_DEV\n}\n"
  CHECK(is(HEAD(FALL, OLD) STAY, HEAD(FOWN, NEW) STAY));
  // the read of whole-number images in line; other functions that are calls stay calls
#define OTHER "#define V2_ST_COLD(N) __attribute__((noinline)) static void N##_i()\n"
  CHECK(is(HEAD(FALL CALL OTHER, OLD) "}\n", HEAD(FOWN LINE OTHER, NEW) "}\n"));
  // not the text we know: left alone
  CHECK(is(HEAD("#define FENCE other\n", OLD) "}\n", NULL));
  CHECK(is(FALL "void f() {}\n", NULL));
  // SHADER_FORM_SLOTS: the table alone; fences, calls and other device memory stay, and a table of 96 entries or none is left alone
  { const char *in = HEAD(FALL CALL, OLD) "a = (*(device const texture2d<float> *)&ns_[3].address_or_read_id).read(u);\nd = (*(device const depth2d<float> *)&ns_[6].address_or_read_id).sample_compare(_cs, u, v);\nsampler _s1 = *(device const sampler *)&ns_[7].address_or_read_id, _s2 = *(device const sampler *)&HEAP[7].s;\n" STAY, *want = HEAD(FALL CALL, NEW) "a = (*(constant texture2d<float> *)&ns_[3].address_or_read_id).read(u);\nd = (*(constant depth2d<float> *)&ns_[6].address_or_read_id).sample_compare(_cs, u, v);\nsampler _s1 = *(constant sampler *)&ns_[7].address_or_read_id, _s2 = *(device const sampler *)&HEAP[7].s;\n" STAY;
    size_t n = 0; char *t = gpucSlotsConstText(in, strlen(in), 95u, &n); CHECK(t && n == strlen(want) && !strcmp(t, want)); free(t);
    CHECK(!gpucSlotsConstText(in, strlen(in), 96u, &n)); CHECK(!gpucSlotsConstText(in, strlen(in), 0u, &n)); CHECK(!gpucSlotsConstText("void f() {}\n", 12, 3u, &n)); }
  // another shader of the same length, and a wrong stage, are not taken for it
  uint32_t *w = calloc(2144, 4); gpuProgram p; memset(&p, 0, sizeof p); p.stage = GPU_PIXEL; p.code = w; p.words = 2144;
  CHECK(!gpucLightBeams(&p));
  free(w);
  if (argc > 1) {
    FILE *f = fopen(argv[1], "rb"); if (!f) { printf("cannot read %s\n", argv[1]); return 1; }
    fseek(f, 0, SEEK_END); const size_t n = (size_t)ftell(f); rewind(f); uint8_t *b = malloc(n); CHECK(fread(b, 1, n, f) == n); fclose(f);
    char why[160] = "", hex[65]; uint8_t key[32]; char *t = NULL; size_t tn = 0; gpuProgram q; gpuResult r; gpuOptions g; memset(&q, 0, sizeof q);
    CHECK(gpuOpen(b, n, &q, why) == GPU_OK); CHECK(gpucLightBeams(&q));
    ((uint8_t *)(uintptr_t)q.code)[400] ^= 1u; CHECK(!gpucLightBeams(&q)); ((uint8_t *)(uintptr_t)q.code)[400] ^= 1u;
    q.stage = GPU_COMPUTE; CHECK(!gpucLightBeams(&q)); q.stage = GPU_PIXEL;
    ShaderCompileOpts o = {0}; o.flags = SHADER_OPT_ENGINE_ABI | SHADER_OPT_NATIVE_BIND | SHADER_OPT_FAST_MATH | SHADER_OPT_COMPACT_ATTRS;
    shaderBuildGpuOptions(&o, &g);
    setenv("XNATIVE_MSC_PS", "1", 1);
    CHECK(!gpuc2MscEnabled(&q, &g));   // the converter would win over the text
    ((uint8_t *)(uintptr_t)q.code)[400] ^= 1u; CHECK(gpuc2MscEnabled(&q, &g)); ((uint8_t *)(uintptr_t)q.code)[400] ^= 1u;
    CHECK(gpuMetalKey(&q, &g, &r, key, hex, &t, &tn) == GPU_OK);
    if (t) {
      CHECK(tn == strlen(t)); CHECK(count(t, FOWN) == 1); CHECK(!count(t, FALL)); CHECK(count(t, LINE) == 1); CHECK(!count(t, CALL)); CHECK(count(t, "#define XN_AI __attribute__((always_inline))\n") == 1); CHECK(count(t, "\nFENCE\n") == 6); CHECK(!count(t, OLD)); CHECK(count(t, "constant NativeSlot *ns_") == 1);
      CHECK(!count(t, "device const texture2d<float> *)&ns_[")); CHECK(count(t, "&ns_[") > 10);
      if (argc > 2 && (f = fopen(argv[2], "wb"))) { fwrite(t, 1, tn, f); fclose(f); }
    }
  } else puts("the real shader was not given: only the rewriting itself was checked");
  printf("test_light_beams: %s\n", bad ? "FAIL" : "PASS");
  return bad != 0;
}
