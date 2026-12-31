// test_cut.c: cut.h without Metal. Without arguments: small texts made up here. With files: cuts the text of each (from metal-objdump) and writes FILE.cut, for the comparison with outline.py.
#include "../../src/gpuc/compile/cut.h"
static int bad;
static void is(int ok, const char *what) { if (!ok) { printf("FAIL %s\n", what); bad++; } }
// A main with one plain part of n additions between two blocks; `odd` replaces the part's middle line.
static char *text(unsigned n, const char *head, const char *odd) {
  CutB b = {0};
  cutF(&b, "source_filename = \"x\"\n\n%s\n  store i32 1, i32 addrspace(1)* undef, align 4\n", head);
  cutF(&b, "  %%2 = add i32 %%0, 1\n  %%3 = icmp eq i32 %%2, 7\n  br i1 %%3, label %%4, label %%9\n\n4:                                                ; preds = %%1\n");
  cutF(&b, "  %%5 = add i32 %%2, 3\n");
  if (odd) cutF(&b, "%s\n", odd);
  for (unsigned i = 0; i < n; i++) cutF(&b, "  %%a%u = add i32 %%5, %u\n", i, i);
  cutF(&b, "  br label %%9\n\n9:                                                ; preds = %%4, %%1\n  %%10 = phi i32 [ 0, %%1 ], [ %%a7, %%4 ]\n");
  cutF(&b, "  store i32 %%10, i32 addrspace(1)* undef, align 4\n  ret void\n}\n\ndeclare void @other()\n");
  if (b.bad) { puts("the test's own text is broken"); exit(2); }
  return b.p;
}
static const char kHead[] = "define void @main(i32 %0) local_unnamed_addr {";
static unsigned cut(char *t, unsigned worth, char **out) { size_t n = 0; uint32_t p, i; char *o = cutText(t, worth, &n, &p, &i); if (out) *out = o; else free(o); free(t); return p; }
int main(int argc, char **argv) {
  for (int i = 1; i < argc; i++) {
    FILE *f = fopen(argv[i], "rb"); if (!f) return 2;
    fseek(f, 0, SEEK_END); const size_t z = (size_t)ftell(f); rewind(f); char *t = malloc(z + 1u); if (!t || fread(t, 1, z, f) != z) return 2;
    fclose(f); t[z] = 0; const char *s = strstr(t, "source_filename"); size_t n = 0; uint32_t p = 0, ins = 0; char *o = s ? cutText(s, getenv("WORTH") ? (uint32_t)atoi(getenv("WORTH")) : 0u, &n, &p, &ins) : NULL;
    printf("%s instructions %u parts %u\n", argv[i], ins, p);
    if (o) { char q[1200]; snprintf(q, sizeof q, "%s.cut", argv[i]); if (!(f = fopen(q, "wb"))) return 2; fwrite(o, 1, n, f); fclose(f); }
    free(o); free(t);
  }
  if (argc > 1) return 0;
  char *o = NULL;
  is(cut(text(500, kHead, NULL), 0, &o) == 1u && o, "a plain part of 500 is cut");
  if (o) {
    is(strstr(o, "define internal fastcc { i32 } @part_v4(i32 %v2) noinline {") != NULL, "one value in, one out");
    is(strstr(o, "  %v10 = phi i32 [ 0, %v1 ], [ %part_v4.x0, %v4 ]\n") != NULL, "one arm at the join");
    is(strstr(o, "declare void @other()") != NULL, "what follows main stays");
  }
  free(o);
  is(cut(text(300, kHead, NULL), 0, NULL) == 0u, "a part of 300 stays");
  is(cut(text(500, kHead, NULL), 35000, NULL) == 0u, "a small shader stays");
  is(cut(text(500, "define void @main(i32 %0) #0 {", NULL), 0, NULL) == 0u, "a function with attributes stays");
  static const char *const no[] = {"  store i32 %5, i32 addrspace(1)* undef, align 4", "  call void @air.wg.barrier(i32 1, i32 1)", "  %z = call i32 @air.atomic.global.add.u.i32(i32 addrspace(1)* undef, i32 1, i32 0, i32 2, i1 true)",
    "  %z = load volatile i32, i32 addrspace(1)* undef, align 4", "  %z = atomicrmw add i32 addrspace(1)* undef, i32 1 monotonic", "  %z = call i32 @air.simd_sum.s.i32(i32 %5)", "  call void @llvm.memset.p0i8.i64(i8* undef, i8 0, i64 4, i1 false)",
    "  %z = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(i32 0)", "  fence seq_cst"};
  for (unsigned i = 0; i < sizeof no / sizeof *no; i++) is(cut(text(500, kHead, no[i]), 0, NULL) == 0u, no[i]);
  is(cut(text(500, kHead, "  %z = call float @air.fast_sqrt.f32(float 2.0)"), 0, NULL) == 1u, "maths may be in a part");
  is(cut(text(500, kHead, "  %v77 = add i32 %5, 1"), 0, NULL) == 0u, "names that would mix");
  is(cut(strdup("nothing here"), 0, NULL) == 0u, "no function");
  char *t = text(500, kHead, NULL); const size_t n = strlen(t);   // cut short anywhere: no crash (address sanitizer)
  for (size_t k = 0; k < n; k += 97) { char *s = strndup(t, k); cut(s, 0, NULL); }
  free(t);
  printf("test_cut: %s\n", bad ? "FAIL" : "PASS");
  return bad != 0;
}
