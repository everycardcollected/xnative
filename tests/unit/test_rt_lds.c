// test_rt_lds.c: rtDropLds (rtlds.c) on small bodies: what goes, and each reason to leave the text as it is (nothing may change then).
#include "compile/gpuc.h"
#include <stdio.h>
#include <stdlib.h>
#define DEAD "if (!rt_hw_7_) {\nif (m126) {\n{ uint t = v1 >> 2, old = 0u; if (t < LDS_N) old = atomic_exchange_explicit(&lds_[t], v2, memory_order_relaxed); v3 = old; }\n}\n}\n"
#define BAR "simdgroup_barrier(mem_flags::mem_threadgroup);\n"
#define ST "if (m126) {\nLDS_W(v1, v2);\n  LDS_W2((v1 + 4u), v2, v3);\n}\n"
static int bad, n;
static void one(const char *what, const char *body, const char *want, int native, int dual, const char *decl) {
  C *c = calloc(1, sizeof *c);
  c->rtNative = native; c->dual = dual; c->usesLds = 2;
  textAdd(&c->body, "%s", body);
  if (decl) textAdd(&c->decl, "%s", decl);
  const int did = rtDropLds(c), ok = did == !!want && !strcmp(c->body.p, want ? want : body) && c->body.n == strlen(c->body.p) && c->usesLds == (want ? 0 : 2);
  n++;
  if (!ok) { bad++; printf("FAIL %s: did %d\n%s\n", what, did, c->body.p); }
  free(c->body.p); free(c->decl.p); free(c);
}
int main(void) {
  one("stores, barrier and dead part go", "v0 = 1u;\n" BAR ST DEAD "v5 = v3;\n", "v0 = 1u;\nif (m126) {\n}\nv5 = v3;\n", 1, 0, NULL);
  one("two dead parts, one inside a loop", "for (;;) {\n" DEAD ST "break;\n}\n" DEAD, "for (;;) {\nif (m126) {\n}\nbreak;\n}\n", 1, 0, NULL);
  one("a last line without its end", ST "v0 = 1u;", "if (m126) {\n}\nv0 = 1u;", 1, 0, NULL);
  one("a live read", ST DEAD "uint2 r_ = LDS_R2(v31);\n", NULL, 1, 0, NULL);
  one("a live exchange", ST "{ uint t = v1 >> 2, old = 0u; if (t < LDS_N) old = atomic_exchange_explicit(&lds_[t], v2, memory_order_relaxed); v3 = old; }\n", NULL, 1, 0, NULL);
  one("a store of what a read gives", "LDS_W(v1, LDS_R(v2));\n", NULL, 1, 0, NULL);
  one("a store with more on its line", "LDS_W(v1, v2); v3 = 1u;\n", NULL, 1, 0, NULL);
  one("a live part under rt_hw", ST "if (rt_hw_7_) {\nv1 = LDS_R(v2);\n}\n", NULL, 1, 0, NULL);
  one("a dead part with an else", ST "if (!rt_hw_7_) {\nv1 = 1u;\n} else {\nv1 = LDS_R(v2);\n}\n", NULL, 1, 0, NULL);
  one("a condition with more in it", ST "if (!rt_hw_7_ || (m126)) {\nv1 = LDS_R(v2);\n}\n", NULL, 1, 0, NULL);
  one("a dead part that never ends", ST "if (!rt_hw_7_) {\nv1 = 1u;\n", NULL, 1, 0, NULL);
  one("no store at all", DEAD "v1 = 1u;\n", NULL, 1, 0, NULL);
  one("not the native text", ST DEAD, NULL, 0, 0, NULL);
  one("two halves", ST DEAD, NULL, 1, 1, NULL);
  one("a use in the declarations", ST DEAD, NULL, 1, 0, "threadgroup uint *p = lds_;\n");
  one("another barrier stays", ST "simdgroup_barrier(mem_flags::mem_device);\n", "if (m126) {\n}\nsimdgroup_barrier(mem_flags::mem_device);\n", 1, 0, NULL);
  printf("%s test_rt_lds: %d checks, %d failed\n", bad ? "FAIL" : "PASS", n, bad);
  return bad != 0;
}
