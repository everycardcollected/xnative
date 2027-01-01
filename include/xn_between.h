// The points at which a shader translation may be interrupted by another, more urgent one.
// Only ONE translation runs at a time, because nothing says that Apple's Metal Shader Converter (msc_host.c, a closed library) may run two compiles
// at once in one process. A background translation gives way instead: at each point below it asks whether a more urgent build waits, lets it run from
// start to end, and then goes on. That is safe because at every point the interrupted translation holds only state of its own (stack, its own heap,
// thread-local), and no point is inside the library, whose objects all live and die inside one mscCompileDxil call. That call cannot be interrupted;
// the exit line [PSO_CONV] names the longest (lib_max_ms).
// Two stretches need neither the converter nor anything shared without a lock of its own: compiling a shader's text with Apple's `metal` compiler as
// a child process (compile.c gpuCompile -> metal.c shaderCompileMetalWithFingerprint, up to 15 s for a large pixel shader) and finishing a mesh
// shader's library with Apple's tools (gpuFinalizeMeshLibrary, 0.2 s). The translator says where such a stretch begins and ends, and gfx gives up the
// converter lock for it. There two translations do run at the same time. Neither reads anything the other writes, so the output stays the same.
// gpuc calls xnBetween(); gfx (gfx_pso.c convBetween) installs the function. Nothing installed: one load and a branch. The variable is a weak
// definition so that a program linking only gpuc, or only gfx, still links.
#ifndef XNATIVE_XN_BETWEEN_H
#define XNATIVE_XN_BETWEEN_H
#include <stdatomic.h>
#include <stddef.h>

enum {
  XN_BETWEEN_STEP = 0,              // between two steps of our own translator (a phase, or a block of the emitter)
  XN_BETWEEN_BEFORE_CONVERTER = 1,  // our DXIL is finished and serialized; the next thing is the library call
  XN_BETWEEN_AFTER_CONVERTER = 2,   // the library call has returned and all its objects are destroyed
  XN_BETWEEN_OUTSIDE_BEGIN = 3,     // a long stretch begins that touches only this translation's own memory and files
  XN_BETWEEN_OUTSIDE_END = 4,       // it is over; the translator goes on only after this call has returned
};
typedef void (*XnBetweenFn)(int where);

__attribute__((weak)) _Atomic(XnBetweenFn) g_xn_between = NULL;

static inline void xnBetween(int where) {
  XnBetweenFn f = atomic_load_explicit(&g_xn_between, memory_order_relaxed);
  if (__builtin_expect(f != NULL, 0)) f(where);
}
static inline void xnBetweenSet(XnBetweenFn f) { atomic_store_explicit(&g_xn_between, f, memory_order_release); }

#endif
