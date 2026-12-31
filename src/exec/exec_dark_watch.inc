// Part of exec_metal.m. XNATIVE_DARK_WATCH=N (cells, 0 = off, the default; live: "set DARK_WATCH N") with XNATIVE_DARK_WATCH_DIR looks
// for a large area that is black for one to three pictures (exec_dark_watch.h). The finished picture and its depth are copied into eight
// sets of buffers in turn; a serial queue judges them once the GPU is done. The present path waits for nothing: a picture whose set is
// still held is left out and counted. Files only for the pictures around a hit, at most kDwMost hits a game. About 90 MB while on.
// XNATIVE_FLASH_WATCH=N (cells of exec_flash_watch.h, 0 = off, the default; live: "set FLASH_WATCH N") with XNATIVE_FLASH_WATCH_DIR
// shares all of this and looks for short faults of any kind; it takes the motion that frame generation gets as well. XNATIVE_FLASH_KEEP=N
// keeps the first N small pictures it judges in DIR/small.bin (about 215 KB each), so that another rule can be tried on them
// (tools/picture/flash.py).
enum { kDwMost = 24 };
uint32_t g_xn_dark_watch;
__attribute__((constructor)) static void dw_env(void) { const char *v = getenv("XNATIVE_DARK_WATCH"); const int n = v ? atoi(v) : 0; g_xn_dark_watch = n < 0 ? 0u : n > 4800 ? 4800u : (uint32_t)n; }
uint32_t g_xn_flash_watch; static uint32_t g_fw_keep;
__attribute__((constructor)) static void fw_env(void) { const char *v = getenv("XNATIVE_FLASH_WATCH"), *k = getenv("XNATIVE_FLASH_KEEP"); const int n = v ? atoi(v) : 0, m = k ? atoi(k) : 0; g_xn_flash_watch = n < 0 ? 0u : n > 4800 ? 4800u : (uint32_t)n; g_fw_keep = m < 0 ? 0u : m > 20000 ? 20000u : (uint32_t)m; }
static inline uint32_t fw_cells(void) { return __atomic_load_n(&g_xn_flash_watch, __ATOMIC_RELAXED); }
static inline uint32_t dw_cells(void) { return __atomic_load_n(&g_xn_dark_watch, __ATOMIC_RELAXED); }
static id<MTLBuffer> g_dw_buf[8][3];                 // picture, depth, motion (flash watch only); made and replaced only by the present thread while the set is free
static _Atomic uint32_t g_dw_busy[8], g_dw_missed;
static uint32_t g_dw_next;                           // present thread only
static float g_fw_scale[8][2];                       // motion as stored to pixels of the motion image
// The rest belongs to the serial queue.
static FwPic g_fw_pic[8]; static uint32_t g_fw_hits, g_fw_quiet, g_fw_kept; static FILE *g_fw_file;
static DwGrid g_dw_grid[8]; static FgDumpMeta g_dw_meta[8]; static uint8_t g_dw_saved[8];   // 1 by the dark watch, 2 by the flash watch
static uint32_t g_dw_held[kDwHold + 1], g_dw_n, g_dw_hits, g_dw_seen;

static BOOL dw_encode(__unsafe_unretained ExecMetal *d, id<MTL4CommandBuffer> p2cb, id<MTLTexture> cur, id<MTLTexture> depth, id<MTLTexture> motion, const float mv[2], uint64_t frame_no, FgDumpMeta *m) {
  if (!cur || !depth || fgd_fmt(cur.pixelFormat) == XN_FGD_NONE || fgd_fmt(depth.pixelFormat) != XN_FGD_R32F) return NO;
  const int set = (int)(g_dw_next & 7u);
  if (atomic_load_explicit(&g_dw_busy[set], memory_order_acquire)) { atomic_fetch_add(&g_dw_missed, 1); return NO; }
  memset(m, 0, sizeof *m); m->set = set; m->f3d = xnProf3dFrame(); m->frame_no = frame_no;
  __unsafe_unretained id<MTLTexture> const src[3] = { cur, depth, motion }; static const int slot[3] = { FGD_CUR, FGD_DEPTH, FGD_MOTION };
  const int parts = motion && fw_cells() && fgd_fmt(motion.pixelFormat) == XN_FGD_RG16F ? 3 : 2;
  g_fw_scale[set][0] = mv[0]; g_fw_scale[set][1] = mv[1];
  for (int k = 0; k < parts; k++) {
    const int i = slot[k];
    m->w[i] = (uint32_t)src[k].width; m->h[i] = (uint32_t)src[k].height; m->fmt[i] = fgd_fmt(src[k].pixelFormat); m->bpr[i] = m->w[i] * xn_fgd_bpp(m->fmt[i]);
    const NSUInteger need = (NSUInteger)m->bpr[i] * m->h[i];
    if (!g_dw_buf[set][k] || g_dw_buf[set][k].length < need) {
      if (g_dw_buf[set][k]) xnLedgerRemoveMtl(d->ledger, g_dw_buf[set][k]);
      g_dw_buf[set][k] = [d->device newBufferWithLength:need options:MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked];
      if (!g_dw_buf[set][k]) return NO;
      resident(d, g_dw_buf[set][k], XN_LEDGER_EXEC_MISC);
    }
  }
  id<MTL4ComputeCommandEncoder> de = [p2cb computeCommandEncoder];
  if (!de) return NO;
  [de barrierAfterQueueStages:kAll beforeStages:kWork visibilityOptions:VIS];
  [de waitForFence:d->p2FxFence beforeEncoderStages:kWork];
  for (int k = 0; k < parts; k++)
    [de copyFromTexture:src[k] sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(m->w[slot[k]], m->h[slot[k]], 1)
               toBuffer:g_dw_buf[set][k] destinationOffset:0 destinationBytesPerRow:m->bpr[slot[k]] destinationBytesPerImage:0];
  [de endEncoding];
  atomic_store_explicit(&g_dw_busy[set], 1u, memory_order_release);
  g_dw_next++;
  return YES;
}
static void dw_cancel(const FgDumpMeta *m) { g_dw_next--; atomic_store_explicit(&g_dw_busy[m->set], 0u, memory_order_release); }   // never submitted

static void dw_grid(const FgDumpMeta *m, const uint8_t *cur, const uint8_t *depth, DwGrid *g) {
  g->f3d = m->f3d;
  for (uint32_t y = 0; y < kDwH; y++) for (uint32_t x = 0; x < kDwW; x++) {
    float l = 0.0f;
    for (uint32_t q = 0; q < 4u; q++) {
      const uint32_t px = (4u * x + 1u + 2u * (q & 1u)) * m->w[FGD_CUR] / (4u * kDwW), py = (4u * y + 1u + 2u * (q >> 1)) * m->h[FGD_CUR] / (4u * kDwH);
      float c[3]; xn_fgd_rgb_at(cur + (size_t)py * m->bpr[FGD_CUR] + (size_t)px * xn_fgd_bpp(m->fmt[FGD_CUR]), m->fmt[FGD_CUR], c);
      l += c[0] * 0.299f + c[1] * 0.587f + c[2] * 0.114f;
    }
    g->luma[y][x] = l * (255.0f / 4.0f);
    memcpy(&g->z[y][x], depth + (size_t)((2u * y + 1u) * m->h[FGD_DEPTH] / (2u * kDwH)) * m->bpr[FGD_DEPTH] + (size_t)((2u * x + 1u) * m->w[FGD_DEPTH] / (2u * kDwW)) * 4u, 4u);
  }
}
// The picture as the flash watch judges it: the mean of 2x2 samples a pixel; depth and motion at each cell's middle.
static void fw_small(const FgDumpMeta *m, const uint8_t *cur, const uint8_t *depth, const uint8_t *motion, FwPic *g) {
  g->f3d = m->f3d; g->has_z = 1; g->has_m = m->fmt[FGD_MOTION] == XN_FGD_RG16F;
  for (uint32_t y = 0; y < kFwH; y++) for (uint32_t x = 0; x < kFwW; x++) {
    float s[3] = {0};
    for (uint32_t q = 0; q < 4u; q++) {
      const uint32_t px = (4u * x + 1u + 2u * (q & 1u)) * m->w[FGD_CUR] / (4u * kFwW), py = (4u * y + 1u + 2u * (q >> 1)) * m->h[FGD_CUR] / (4u * kFwH);
      float c[3]; xn_fgd_rgb_at(cur + (size_t)py * m->bpr[FGD_CUR] + (size_t)px * xn_fgd_bpp(m->fmt[FGD_CUR]), m->fmt[FGD_CUR], c);
      for (int k = 0; k < 3; k++) s[k] += MIN(MAX(c[k], 0.0f), 1.0f);
    }
    for (int k = 0; k < 3; k++) g->c[k][y][x] = (uint8_t)(s[k] * 63.75f + 0.5f);
  }
  for (uint32_t j = 0; j < kFwCy; j++) for (uint32_t i = 0; i < kFwCx; i++) {
    const uint32_t x = i * kFwStep + kFwB / 2u, y = j * kFwStep + kFwB / 2u;
    memcpy(&g->z[j][i], depth + (size_t)(y * m->h[FGD_DEPTH] / kFwH) * m->bpr[FGD_DEPTH] + (size_t)(x * m->w[FGD_DEPTH] / kFwW) * 4u, 4u);
    g->m[j][i][0] = g->m[j][i][1] = 0.0f;
    if (!g->has_m) continue;
    uint16_t h[2]; memcpy(h, motion + (size_t)(y * m->h[FGD_MOTION] / kFwH) * m->bpr[FGD_MOTION] + (size_t)(x * m->w[FGD_MOTION] / kFwW) * 4u, 4u);
    g->m[j][i][0] = xn_half_to_float(h[0]) * g_fw_scale[m->set][0] * (float)kFwW / (float)m->w[FGD_MOTION]; g->m[j][i][1] = xn_half_to_float(h[1]) * g_fw_scale[m->set][1] * (float)kFwH / (float)m->h[FGD_MOTION];
  }
}
static const char *fw_dir(void) {
  static const char *c; static dispatch_once_t once;
  dispatch_once(&once, ^{ c = getenv("XNATIVE_FLASH_WATCH_DIR"); if (c && (!*c || !xn_fgd_mkdir(c))) { fprintf(stderr, "[FLASH] cannot use the folder %s: hits are only reported\n", c); c = NULL; } });
  return c;
}
static const char *dw_dir(void) {
  static const char *c; static dispatch_once_t once;
  dispatch_once(&once, ^{ c = getenv("XNATIVE_DARK_WATCH_DIR"); if (c && (!*c || !xn_fgd_mkdir(c))) { fprintf(stderr, "[DARK] cannot use the folder %s: hits are only reported\n", c); c = NULL; } });
  return c;
}
static void dw_finish(__unsafe_unretained ExecMetal *d_, uint64_t dval, const FgDumpMeta *mp) {
  static dispatch_queue_t q; static dispatch_once_t once;
  dispatch_once(&once, ^{ q = dispatch_queue_create("xnative.dark-watch", dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_UTILITY, 0)); });
  ExecMetal *const d = d_; const FgDumpMeta m = *mp; id<MTLBuffer> const cur = g_dw_buf[m.set][0], depth = g_dw_buf[m.set][1], motion = g_dw_buf[m.set][2];
  dispatch_async(q, ^{ @autoreleasepool {
    if (!p2_done_wait_cpu(d, dval, 10000u)) { fprintf(stderr, "[DARK] present %llu never completed\n", (unsigned long long)m.frame_no); atomic_store_explicit(&g_dw_busy[m.set], 0u, memory_order_release); return; }
    dw_grid(&m, (const uint8_t *)cur.contents, (const uint8_t *)depth.contents, &g_dw_grid[m.set]);
    g_dw_meta[m.set] = m; g_dw_saved[m.set] = 0; g_dw_held[g_dw_n++] = (uint32_t)m.set;
    const DwGrid *g[kDwHold + 1]; for (uint32_t i = 0; i < g_dw_n; i++) g[i] = &g_dw_grid[g_dw_held[i]];
    uint32_t len; const uint32_t cells = dw_judge(g, g_dw_n, &len), want = dw_cells();
    if (want && cells >= want) {
      const BOOL save = dw_dir() && g_dw_hits < kDwMost; g_dw_hits++;
      fprintf(stderr, "[DARK] f3d=%llu black for %u: %u of 4800 cells%s\n", (unsigned long long)(m.f3d - len), len, cells, save ? ", saved" : "");
      if (save) for (uint32_t i = 0; i < g_dw_n; i++) {
        const uint32_t s = g_dw_held[i]; if (g_dw_saved[s] & 1) continue;
        const uint8_t *b[FGD_N] = {0}; b[FGD_CUR] = (const uint8_t *)g_dw_buf[s][0].contents; b[FGD_DEPTH] = (const uint8_t *)g_dw_buf[s][1].contents;
        film_file(dw_dir(), &g_dw_meta[s], b); g_dw_saved[s] |= 1;
      }
    }
    const uint32_t flash = fw_cells();
    if (flash) {
      fw_small(&m, (const uint8_t *)cur.contents, (const uint8_t *)depth.contents, m.fmt[FGD_MOTION] ? (const uint8_t *)motion.contents : NULL, &g_fw_pic[m.set]);
      if (g_fw_kept < g_fw_keep && fw_dir()) {
        if (!g_fw_file) { char path[640]; snprintf(path, sizeof path, "%s/small.bin", fw_dir()); g_fw_file = fopen(path, "wb"); }
        if (g_fw_file) { fwrite(&g_fw_pic[m.set], 1, sizeof(FwPic), g_fw_file); if (++g_fw_kept % 50u == 0u) fflush(g_fw_file); }
      }
      const FwPic *f[kDwHold + 1]; uint32_t fl = 0; const uint32_t fn = MIN(g_dw_n, (uint32_t)kFwHold);
      for (uint32_t i = 0; i < fn; i++) f[i] = &g_fw_pic[g_dw_held[g_dw_n - fn + i]];
      const uint32_t fc = fw_judge(f, fn, kFwRule, &fl, NULL);
      if (g_fw_quiet) g_fw_quiet--;
      if (fc >= flash && !g_fw_quiet) {
        g_fw_quiet = 3;   // the same fault may end several runs
        const BOOL save = fw_dir() && g_fw_hits < kDwMost; g_fw_hits++;
        fprintf(stderr, "[FLASH] f3d=%llu for %u: %u of %u cells%s\n", (unsigned long long)g_fw_pic[g_dw_held[g_dw_n - 1u - fl]].f3d, fl, fc, (unsigned)(kFwCx * kFwCy), save ? ", saved" : "");
        if (save) for (uint32_t i = 0; i < g_dw_n; i++) {
          const uint32_t s = g_dw_held[i]; if (g_dw_saved[s] & 2) continue;
          const uint8_t *b[FGD_N] = {0}; b[FGD_CUR] = (const uint8_t *)g_dw_buf[s][0].contents; b[FGD_DEPTH] = (const uint8_t *)g_dw_buf[s][1].contents;
          film_file(fw_dir(), &g_dw_meta[s], b); g_dw_saved[s] |= 2;
        }
      }
    } else g_fw_pic[m.set].f3d = 0;   // a picture not looked at breaks the row
    if (g_dw_n > kDwHold) { const uint32_t s = g_dw_held[0]; g_dw_n--; memmove(g_dw_held, g_dw_held + 1, g_dw_n * sizeof g_dw_held[0]); atomic_store_explicit(&g_dw_busy[s], 0u, memory_order_release); }
    if (++g_dw_seen % 1000u == 0u || g_dw_seen == 1u) fprintf(stderr, "[DARK] %u pictures judged, %u left out, %u hits; FLASH %u hits, %s\n", g_dw_seen, atomic_load(&g_dw_missed), g_dw_hits, g_fw_hits, flash ? g_fw_pic[m.set].has_m ? "on" : "on, WITHOUT motion" : "off");
  } });
}
