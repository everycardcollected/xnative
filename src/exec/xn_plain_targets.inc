// PLAIN_TARGETS: drawing targets that the GPU may not keep in its own compressed form.
// The M5 Pro (or its driver, macOS 27.2) damages 16x16 tiles of compressed targets when several passes follow closely, whatever they wait for (tools/tilerace: 10 of 2,258 pictures, in the worst patterns nearly every one; 19 of 2,765 pictures of the game). Plain
// targets never lost a piece (0 of 41,704 in those patterns, 0 of 14,227 pictures of the game). Only allowGPUOptimizedContents = NO makes a target plain, the usage flags do not. Small tiles shorten the scene's passes, so their targets are made plain first.
// 1: a pass that small tiles make shorter (small_tiles_help) gets plain targets: exchanged once at its head, with what they hold; they stay plain. 0: such a pass gets compressed ones back, so one game can compare both.
// XNATIVE_PLAIN_TARGETS: the value at the start. TILES 9: 16x16 for such a pass if really all its targets are plain; every other pass as with 6.
// Ten standing places on five roads: the drawing steps together 0.74 ms a picture shorter with 16x16 and 0.46 with 32x16, the steps that read the targets as long as before. One core draws one tile: 0.15 of it
// is the step that draws the ground below the car into 64x64 pixels to look for puddles, four tiles of 32x32.
uint32_t g_xn_plain_targets;
static uint32_t g_plain_made;   // how many are plain now. The encoding thread's
__attribute__((constructor)) static void plain_targets_env(void) { const char *v = getenv("XNATIVE_PLAIN_TARGETS"); if (v && v[0] == '1' && !v[1]) g_xn_plain_targets = 1u; }
static BOOL tex_plain(__unsafe_unretained ExecMetal *d, ExecHandle root, BOOL on);   // behind upgrade_tex_usage_ex
static ExecObject *target_root(const ExecPass *a, int k, ExecHandle *root) {
  const ExecHandle h = target(a, k)->texture;
  ExecObject *o = h ? execObject(h) : NULL;
  *root = o && o->view && o->parent ? o->parent : h;
  return o && *root != h ? execObject(*root) : o;
}
static BOOL small_tiles_pass(const ExecPass *a) {
  const ExecObject *o = a->color[0].texture ? execObject(a->color[0].texture) : NULL;
  return o && small_tiles_help((MTLPixelFormat)o->format);
}
// At the head of a pass, before flush_pending_tex_upgrades: that copies the old storage into the new one and changes the rows that show it, in the GPU's order.
static void plain_targets(__unsafe_unretained ExecMetal *d, const ExecPass *a) {
  const BOOL on = __atomic_load_n(&g_xn_plain_targets, __ATOMIC_RELAXED) != 0u;
  if (!small_tiles_pass(a)) return;
  for (int k = 0; k < 10; k++) {
    ExecHandle r = 0;
    ExecObject *o = target_root(a, k, &r);
    if (!o || o->samples > 1 || o->shared_lin || o->plain == 2u || (o->plain == 1u) == on) continue;
    const BOOL ok = tex_plain(d, r, on);
    if (!ok && on) o->plain = 2u;   // not tried again
    if (ok && on) g_plain_made++;
    if (ok && !on && g_plain_made) g_plain_made--;
    static uint32_t told;
    if (told < 200u && ++told) fprintf(stderr, "[PLAIN_TARGETS] f3d=%llu texture %u %ux%u format %u usage 0x%x: %s, %u are plain now\n", (unsigned long long)xnProf3dFrame(), r, o->width, o->height, o->format, o->usage,
                                       !ok ? "REFUSED" : on ? "without compression" : "compressed again", g_plain_made);
  }
}
static BOOL targets_plain(__unsafe_unretained ExecMetal *d, const ExecPass *a) {   // asked of Metal itself
  for (int k = 0; k < 10; k++) {
    ExecHandle r = 0;
    const ExecObject *o = target_root(a, k, &r);
    if (!r) continue;
    [d->lock lock];
    id<MTLTexture> t = o && o->object ? (__bridge id<MTLTexture>)o->object : nil;
    [d->lock unlock];
    if (!t || t.allowGPUOptimizedContents) return NO;
  }
  return YES;
}
