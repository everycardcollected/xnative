// Part of exec_metal.m. Test switch "set MASKS_LAST n" (0 off). A draw with a 2x2 fade mask drops pixels in its shader. Apple's GPU sorts
// out hidden pixels before shading only among draws that drop none, and such a draw in between makes it shade what it has so far under
// it. So: plain draws first, those with a mask after them. The picture stays the same as long as every draw involved writes depth, passes
// where it is nearer or equal, blends nothing, reads no stencil and has no visibility count: then the nearest one wins in any order. Two
// exceptions. Equal depth: the later one wins, and "later" changes. Draws that write different sets of channels or stencil bits: 1 never
// moves a masked draw past one with another set (exact but for equal depth), 2 does (only to see what is left to gain).
uint32_t g_xn_masks_last;
static _Atomic uint64_t g_ml_masked, g_ml_moved, g_ml_runs[2], g_ml_calls;

static uint32_t plainState(const ExecPipelineDesc *x) {   // 0: not plain
  if (!x->depth[0] || !x->depth[1] || x->depth[2] != 6 || !x->targets) return 0;   // 6 = greater or equal (nearer is greater)
  if (x->depth[3] && (x->stencil_front[3] != 7 || x->stencil_back[3] != 7)) return 0;
  uint32_t h = 2166136261u;
  for (uint32_t k = 0; k < x->targets; k++) { if (x->blend[k][0]) return 0; h = (h ^ (x->write_mask[k] + 1u)) * 16777619u; }
  h = (h ^ (x->depth[3] ? 256u + x->depth[5] : 0u)) * 16777619u;
  for (int k = 0; k < 3; k++) h = (h ^ (x->depth[3] ? x->stencil_front[k] * 8u + x->stencil_back[k] : 0u)) * 16777619u;
  return h ? h : 1u;
}

typedef struct { uint32_t *order, *ind, cap, total; } MasksLast;
static __thread MasksLast g_ml;

// The order of a pass's draws, or 0 for the usual one. ind[n] = the place of the n-th drawn one among the indirect draws whose arguments were copied; total = where the count stands after the pass.
static const uint32_t *masksLast(const ExecStream *s, const ExecPass *p, uint32_t ind, BOOL direct_ind, int mesh_1d) {
  const uint32_t mode = __atomic_load_n(&g_xn_masks_last, __ATOMIC_RELAXED), n = p->draws;
  if (!mode || n < 2u) return NULL;
  uint32_t masked = 0;
  for (uint32_t k = 0; k < n; k++) masked += (s->draws[p->first_draw + k].flags & EXEC_DRAW_DISABLED) != 0;
  if (!masked || masked == n) return NULL;
  if (g_ml.cap < n) {
    free(g_ml.order); const uint32_t cap = n * 2u;
    g_ml.order = malloc(cap * 4u * sizeof(uint32_t)); g_ml.cap = g_ml.order ? cap : 0u;
    if (!g_ml.order) return NULL;
  }
  uint32_t *const order = g_ml.order, *const at = order + g_ml.cap, *const held = at + g_ml.cap, *const held_at = held + g_ml.cap;
  uint32_t out = 0, nh = 0, state = 0, moved = 0, runs[2] = {0, 0}; int was = 0;
#define ML_FLUSH() do { for (uint32_t q = 0; q < nh; q++) { moved += held[q] - p->first_draw != out; order[out] = held[q]; at[out++] = held_at[q]; } runs[1] += nh != 0; nh = 0; } while (0)
  for (uint32_t k = p->first_draw; k < p->first_draw + n; k++) {
    const ExecDraw *x = &s->draws[k]; const ExecObject *o = execObject(x->pipeline);
    const uint32_t here = ind, st = o && !x->query ? o->plain_state : 0u; const int m = (x->flags & EXEC_DRAW_DISABLED) != 0;
    if ((x->flags & EXEC_DRAW_INDIRECT) && !direct_ind && xn_ind_draw_needs_over(0, x->flags, s->rasters[x->raster].topology, mesh_1d)) ind++;
    runs[0] += m && !was; was = m;
    if (nh && (!st || (mode == 1u && st != state))) ML_FLUSH();
    if (m && st) { state = st; held[nh] = k; held_at[nh++] = here; continue; }
    order[out] = k; at[out++] = here;
  }
  ML_FLUSH();
#undef ML_FLUSH
  g_ml.ind = at; g_ml.total = ind;
  atomic_fetch_add_explicit(&g_ml_masked, masked, memory_order_relaxed); atomic_fetch_add_explicit(&g_ml_moved, moved, memory_order_relaxed);
  atomic_fetch_add_explicit(&g_ml_runs[0], runs[0], memory_order_relaxed); atomic_fetch_add_explicit(&g_ml_runs[1], runs[1], memory_order_relaxed);
  const uint64_t c = atomic_fetch_add_explicit(&g_ml_calls, 1u, memory_order_relaxed) + 1u;
  if (c % 1000u == 0) fprintf(stderr, "[MASKS_LAST] mode %u, passes %llu, masked draws %llu, moved %llu, blocks of them %llu, now %llu\n", mode, (unsigned long long)c, (unsigned long long)atomic_load(&g_ml_masked),
                              (unsigned long long)atomic_load(&g_ml_moved), (unsigned long long)atomic_load(&g_ml_runs[0]), (unsigned long long)atomic_load(&g_ml_runs[1]));
  return order;
}
