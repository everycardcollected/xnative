// test_ready_at_frame.c: READY_AT_FRAME and the draw log of WAIT_CHECK (exec_ready_at_frame.h, exec_native_bind.h). No GPU.
// A small pass is "drawn" three times as the check does it, N, R, R, with the same functions the encoding thread uses, and another version of a pipeline becomes ready in between.
// With the switch off the log must show it, and the difference must be excused and nothing else; with it on, all three must be drawn alike.
// --fault 1..12: a wrong expectation or a planted change, must end with 1.
#include "exec_native_bind.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static int g_bad, g_n, fault;
#define OK(x) do { g_n++; if (!(x)) { g_bad++; if (g_bad < 9) printf("line %d: %s\n", __LINE__, #x); } } while (0)

// A pipeline: its own handle, whether a version with fixed formats can take the arguments of a draw (a bit for each), and what it is without a fallback.
typedef struct { ExecNbPipeState st; ExecHandle base; uint32_t takes; int base_binds; } Pipe;
static void ready(Pipe *p, ExecHandle h) { atomic_store_explicit(&p->st.spec_pipe, h, memory_order_release); atomic_store_explicit(&p->st.spec_ready, 1u, memory_order_release); }
// The choice of exec_metal.m for one draw, in its order: given up?, in time?, then the version if it takes the arguments, else the usual one, else a held version, else the fallback, else nothing.
static ExecHandle choose(Pipe *p, uint32_t draw, uint32_t pic) {
  ExecNbPipeState *const st = &p->st;
  ExecHandle spec = atomic_load_explicit(&st->spec_ready, memory_order_acquire) ? atomic_load_explicit(&st->spec_pipe, memory_order_acquire) : 0u, kept = 0u;
  if (spec && !execNbClassTry(st, pic)) { kept = spec; spec = 0u; }
  if (!execNbSpecInTime(st, pic) && spec) { kept = spec; spec = 0u; }
  const int takes = (int)(p->takes >> (draw & 31u) & 1u);
  if (spec) { xnClassSaw(&st->class_tries, takes); if (takes) return spec; }
  if (p->base_binds) return p->base;
  if (kept && takes) return kept;
  return atomic_load_explicit(&st->fallback_pipe, memory_order_acquire);
}
static XnDrawLog N, R, Z;
static void draw(XnDrawLog *l, Pipe *p, uint32_t draws, uint32_t pic) {
  l->n = 0u;
  for (uint32_t i = 0; i < draws; i++) {
    xnDrawNext(l, (uint32_t)p->base);
    const ExecHandle h = choose(p, i, pic);
    if (h) xnDrawWith(l, (const void *)(uintptr_t)h, h != p->base);   // left out: nothing is noted
  }
}
static void pipe_new(Pipe *p) { memset(p, 0, sizeof *p); p->base = 10u; p->takes = UINT32_MAX; p->base_binds = 1; }

int main(int c, char **v) {
  if (c > 2 && !strcmp(v[1], "--fault")) fault = atoi(v[2]);
  Pipe p; XnDrawDiff nz, rz;

  // 1. A version becomes ready between N and R.
  for (uint32_t on = 0; on < 2; on++) {
    pipe_new(&p); uint32_t pic = on ? 7u : 0u;
    draw(&N, &p, 5, pic); ready(&p, 20u);
    draw(&R, &p, 5, fault == 1 && on ? 8u : pic); draw(&Z, &p, 5, fault == 1 && on ? 8u : pic);
    nz = xnDrawCompare(&N, &Z); rz = xnDrawCompare(&R, &Z);
    OK(nz.known && rz.known && !rz.other && !nz.left && !rz.left);
    if (!on) { OK(nz.other == (fault == 2 ? 4u : 5u) && nz.at_other == 0u); OK(xnWaitVerdict(1, 0, &nz, &rz) == XN_WC_VERSIONS); }   // excused, and counted apart
    else { OK(nz.other == 0u); OK(xnWaitVerdict(1, 0, &nz, &rz) == XN_WC_FAULT);   // drawn alike: other pixels are a fault again
      pic = 8u; draw(&N, &p, 5, pic); OK(N.with[0] == 20u && N.with[4] == 20u); }   // and from the next picture on it counts
    OK(xnWaitVerdict(0, 0, &nz, &rz) == XN_WC_SAME);
  }
  // It becomes ready in the middle of a drawing: one picture, one version.
  pipe_new(&p); OK(choose(&p, 0, 3u) == 10u); ready(&p, 20u); OK(choose(&p, 1, 3u) == (fault == 3 ? 20u : 10u)); OK(choose(&p, 1, 4u) == 20u);
  pipe_new(&p); OK(choose(&p, 0, 0u) == 10u); ready(&p, 20u); OK(choose(&p, 1, 0u) == 20u);   // off: at once, as it was
  // Between the two repeats only: nothing can be said, unless a version changed there.
  pipe_new(&p); draw(&N, &p, 3, 0u); draw(&R, &p, 3, 0u); ready(&p, 20u); draw(&Z, &p, 3, 0u); nz = xnDrawCompare(&N, &Z); rz = xnDrawCompare(&R, &Z);
  OK(rz.other == 3u && xnWaitVerdict(1, 1, &nz, &rz) == XN_WC_VERSIONS); { XnDrawDiff none = {.known = 1u}; OK(xnWaitVerdict(1, 1, &none, &none) == XN_WC_UNSURE); }

  // 2. It is replaced during the picture: the old one may be gone, so the new one is drawn, and never the usual one in between.
  pipe_new(&p); ready(&p, 20u); OK(choose(&p, 0, 5u) == 20u); ready(&p, 21u); OK(choose(&p, 1, 5u) == (fault == 4 ? 20u : 21u));

  // 3. Given up after 32 failures. The usual rule tries it in one bind of 256, wherever in a picture that falls; here a whole picture tries it or none of it.
  for (uint32_t on = 0; on < 2; on++) {
    pipe_new(&p); ready(&p, 20u); p.takes = 0u; uint32_t pic = on ? 1u : 0u;
    for (int i = 0; i < 40; i++) OK(choose(&p, 0, pic) == 10u);
    OK(p.st.class_tries.bad >= XN_CLASS_GIVE_UP);
    p.takes = UINT32_MAX;   // now it would hold again
    uint32_t flips = 0, tried = 0;
    for (int k = 0; k < 300; k++) {
      p.st.class_tries.bad = XN_CLASS_GIVE_UP; if (on) pic++;   // as if it failed again and again
      draw(&N, &p, 3, pic); p.st.class_tries.bad = XN_CLASS_GIVE_UP; draw(&Z, &p, 3, pic);
      nz = xnDrawCompare(&N, &Z); flips += nz.other != 0u; tried += N.with[0] == 20u;
    }
    if (on) { OK(flips == (fault == 5 ? 1u : 0u)); OK(tried == 300u / XN_CLASS_PICTURES + (fault == 6)); }
    else OK(flips > 0u);
  }

  // 4. A draw that nothing can draw: left out in N, then its fallback is there. It never waits for the next picture, and it never excuses other pixels.
  for (uint32_t on = 0; on < 2; on++) {
    pipe_new(&p); p.base_binds = 0; const uint32_t pic = on ? 9u : 0u;
    draw(&N, &p, 4, pic); atomic_store_explicit(&p.st.fallback_pipe, 30u, memory_order_release); draw(&R, &p, 4, pic); draw(&Z, &p, 4, pic);
    nz = xnDrawCompare(&N, &Z); rz = xnDrawCompare(&R, &Z);
    OK(nz.left == 4u && nz.other == 0u && Z.with[0] == 30u); OK(xnWaitVerdict(1, 0, &nz, &rz) == (fault == 7 ? XN_WC_VERSIONS : XN_WC_LEFT_OUT));
    // The version with fixed formats comes instead, and the usual one cannot take the arguments: at once too.
    pipe_new(&p); p.base_binds = 0; OK(choose(&p, 0, pic) == 0u); ready(&p, 20u); OK(choose(&p, 0, pic) == (fault == 8 && on ? 0u : 20u));
  }
  // One draw changed its version, another was left out: the second counts.
  N.n = Z.n = 3u; for (int i = 0; i < 3; i++) { N.with[i] = Z.with[i] = 10u; } N.with[1] = 20u; N.with[2] = 0u; nz = xnDrawCompare(&N, &Z); rz = (XnDrawDiff){.known = 1u};
  OK(nz.other == 1u && nz.at_other == 1u && nz.left == 1u && nz.at_left == 2u && xnWaitVerdict(1, 0, &nz, &rz) == XN_WC_LEFT_OUT);
  // Another number of draws, or more than there is room for: not known, and what is not known excuses nothing.
  N.with[2] = 10u; Z.n = 2u; nz = xnDrawCompare(&N, &Z); OK(!nz.known && xnWaitVerdict(1, 0, &nz, &rz) == (fault == 9 ? XN_WC_VERSIONS : XN_WC_FAULT));
  pipe_new(&p); draw(&N, &p, XN_DRAW_LOG + 2u, 0u); draw(&Z, &p, XN_DRAW_LOG + 2u, 0u); nz = xnDrawCompare(&N, &Z); OK(N.n == XN_DRAW_LOG + 2u && !nz.known);

  // 5. The version with facts, by the same look: a look taken for one of the two counts for both.
  pipe_new(&p); execNbLook(&p.st, 6u); atomic_store_explicit(&p.st.text_pipe, 40u, memory_order_release);
  OK(execNbTextNow(&p.st, 6u) == 0u && execNbTextNow(&p.st, 7u) == (fault == 10 ? 0u : 40u) && execNbTextNow(&p.st, 0u) == 40u);

  // 6. Changed copies: a bit for each set.
  XnReadySets s = {0};
  OK(!xnReadySet(&s, 4u, 0u, 0)); OK(!xnReadySet(&s, 4u, 0u, 1)); OK(xnReadySet(&s, 4u, 5u, 1)); OK(xnReadySet(&s, 4u, 5u, 1)); OK(xnReadySet(&s, 5u, 0u, 1) == (fault == 11 ? 0 : 1)); OK(!xnReadySet(&s, 5u, 5u, 0));
  OK(!xnReadySet(&s, 5u, 0u, 0));   // it was there and is gone (another folder was loaded): never a handle that is no more

  // 7. Steps between two depths.
  OK(xnDepthSteps(0x3b54301eu, 0x3b54301du) == (fault == 12 ? 0u : 1u) && xnDepthSteps(5u, 5u) == 0u && xnDepthSteps(0x80000000u, 0u) == 0u && xnDepthSteps(0u, 3u) == 3u);

  printf("test_ready_at_frame: %d checks, %d wrong\n", g_n, g_bad); return g_bad ? 1 : 0;
}
