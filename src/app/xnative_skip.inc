// XNATIVE_NO_GPU and XNATIVE_SKIP_PIPELINES (xn_skip.h): start-up, the tick, and rereading the file. Included once by
// xnative_run.m, before xnative_control.inc.
#include "xn_skip.h"
#include <sys/stat.h>

static XnNoGpu g_no_gpu;
static const char *g_skip_path;

static int rt_skip_install(void) {
  const char *s = getenv("XNATIVE_NO_GPU");
  if (s && *s && !xnNoGpuParse(s, &g_no_gpu)) {
    rt_log("FATAL: XNATIVE_NO_GPU=%s: not <first 3D frame>:<1..%d presents>", s, XN_NO_GPU_MAX);
    return 0;
  }
  s = getenv("XNATIVE_SKIP_PIPELINES");
  if (s && *s) {
    if (access(s, R_OK)) { rt_log("FATAL: XNATIVE_SKIP_PIPELINES: cannot read %s", s); return 0; }
    g_skip_path = s;
  }
  return 1;
}

static void rt_skip_reread(void) {
  static struct timespec was;
  static off_t size = -1;
  struct stat st;
  if (stat(g_skip_path, &st) || (st.st_size == size && st.st_mtimespec.tv_sec == was.tv_sec && st.st_mtimespec.tv_nsec == was.tv_nsec)) return;
  was = st.st_mtimespec;
  size = st.st_size;
  char text[16384];
  FILE *fp = fopen(g_skip_path, "r");
  if (!fp) return;
  const size_t n = fread(text, 1, sizeof text - 1, fp);
  const bool whole = feof(fp);
  fclose(fp);
  text[n] = 0;
  XnSkipList *l = malloc(sizeof *l);
  if (!l) return;
  const uint32_t bad = whole ? xnSkipParse(text, l) : UINT32_MAX;
  if (bad) {
    if (whole) rt_log("[SKIP] line %u of %s was not understood: the list stays as it was", bad, g_skip_path);
    else rt_log("[SKIP] %s is longer than 16 KB: the list stays as it was", g_skip_path);
    free(l);
    return;
  }
  // The encoder may still look at the old list, so it is kept. An edit costs 5 KB.
  XnSkipList *const old = atomic_exchange(&g_xn_skip.list, l->nkeys + l->nparts ? l : NULL);
  if (old)                                         // a key that never matched is most likely a typo
    for (uint32_t i = 0; i < old->nkeys; i++)
      if (!atomic_load(&old->hits[i])) rt_log("[SKIP] %08x never matched", old->key[i]);
  rt_log("[SKIP] f3d=%llu skipping %u pipelines and %u parts", (unsigned long long)xnProf3dFrame(), l->nkeys, l->nparts);
  if (!(l->nkeys + l->nparts)) free(l);            // never published
}

// Every present, on the thread that presents.
static void rt_skip_tick(uint64_t fno, uint64_t f3d) {
  static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
  static uint64_t next;
  char out[320];
  pthread_mutex_lock(&mu);
  const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  const size_t n = xnNoGpuTick(&g_no_gpu, fno, f3d, now, out, sizeof out);
  if (n) fwrite(out, 1, n, stderr);
  if (g_skip_path && now >= next) {
    next = now + 500000000ull;
    rt_skip_reread();
    // Once for each list, a look later: did it leave anything out? Zero means that the list says nothing about the picture.
    static const XnSkipList *told;
    static uint32_t looks;
    XnSkipList *const l = atomic_load(&g_xn_skip.list);
    if (l != told) { told = l; looks = 0; }
    if (l && ++looks == 2) {
      uint64_t hits = 0;
      for (uint32_t i = 0; i < l->nkeys + l->nparts; i++) hits += atomic_load(&l->hits[i]);
      rt_log("[SKIP] left out so far: %llu", (unsigned long long)hits);
    }
  }
  pthread_mutex_unlock(&mu);
}
