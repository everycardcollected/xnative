// rt_census: every ray-tracing shader the title declared, from the pipeline worklist it writes at creation
// (<cache>/worklist.declared.xnw). A ray-tracing shader is one whose decoded program holds image_bvh[64]_intersect_ray:
// the instruction decides, not the name. CPU only.
//
//   rt_census WORKLIST [--dump DIR [--native]]      --native: also DIR/<hash>.native.metal (SHADER_OPT_RT_NATIVE)
//
// One TSV row per distinct guest container: guest hash, stage, wave size, group, bvh32 / bvh64 sites, whether the MSL
// compiler turns its traversal loops into Metal ray queries (loops lowered / loops with a site), name.
#include "gpu.h"
#include "gfx_internal.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint64_t hash(const void *p, size_t n) {   // gfxHash (src/gfx/gfx_device.c): the shader pack's guest_hash
  const uint8_t *b = p; uint64_t h = 0xcbf29ce484222325ull, w;
  for (; n >= 8; b += 8, n -= 8) { memcpy(&w, b, 8); h = (h ^ w) * 0x100000001b3ull; h ^= h >> 29; }
  for (; n; b++, n--) h = (h ^ *b) * 0x100000001b3ull;
  return h;
}

// The title keeps the HLSL entry name in its containers: the longest printable run that looks like one.
static void nameOf(const uint8_t *b, size_t n, char out[128]) {
  size_t best = 0;
  out[0] = 0;
  for (size_t i = 0; i < n;) {
    size_t j = i;
    while (j < n && ((b[j] >= '0' && b[j] <= '9') || (b[j] >= 'A' && b[j] <= 'Z') || (b[j] >= 'a' && b[j] <= 'z') || b[j] == '_')) j++;
    size_t len = j - i;
    if (len > best && len < 127 && len > 5 && b[i + 2] == '_' && (b[i + 1] == 'S' || b[i + 1] == 's')) {
      best = len;
      memcpy(out, b + i, len);
      out[len] = 0;
    }
    i = j + 1;
  }
}

static unsigned countText(const char *t, const char *what) {
  unsigned n = 0;
  for (const char *p = t; (p = strstr(p, what)); p += strlen(what)) n++;
  return n;
}

int main(int argc, char **argv) {
  if (argc < 2) { fprintf(stderr, "usage: %s WORKLIST [--dump DIR [--native]]\n", argv[0]); return 2; }
  const char *dump = argc > 3 && !strcmp(argv[2], "--dump") ? argv[3] : NULL;
  const int native = argc > 4 && !strcmp(argv[4], "--native");
  FILE *f = fopen(argv[1], "rb");
  if (!f) { perror(argv[1]); return 2; }
  setenv("XNATIVE_GPUC2", "0", 1);   // the ray-query lowering lives in the MSL compiler
  uint64_t *seen = calloc(1u << 20, 8);
  unsigned items = 0, blobs = 0, opened = 0, ray = 0;
  printf("guest_hash\tstage\twave\tgroup\tbvh32\tbvh64\tlowered\tloops\tname\n");
  XnWorkItemHdr h;
  while (fread(&h, sizeof h, 1, f) == 1) {
    if (h.magic != GFX_WORKLIST_MAGIC) { fprintf(stderr, "bad item %u\n", items); return 1; }
    items++;
    for (int i = 0; i < 3; i++) {
      size_t n = h.blob_len[i];
      if (!n) continue;
      if (n > GFX_WORKLIST_MAX_BLOB) { fprintf(stderr, "bad blob in item %u\n", items); return 1; }
      uint8_t *b = malloc(n);
      if (!b || fread(b, 1, n, f) != n) { fprintf(stderr, "short read in item %u\n", items); return 1; }
      uint64_t g = hash(b, n);
      uint32_t at = (uint32_t)(g ^ (g >> 32)) & 0xfffffu;
      while (seen[at] && seen[at] != g) at = (at + 1) & 0xfffffu;
      if (seen[at]) { free(b); continue; }
      seen[at] = g;
      blobs++;
      gpuProgram p;
      char why[160];
      if (gpuOpen(b, n, &p, why) != GPU_OK) { free(b); continue; }
      opened++;
      unsigned n32 = 0, n64 = 0;
      for (uint32_t k = 0; k < p.words;) {
        char nm[48] = "";
        uint32_t len = gpuDecode(p.code + k, p.words - k, nm);
        if (!strcmp(nm, "image_bvh_intersect_ray")) n32++;
        else if (!strcmp(nm, "image_bvh64_intersect_ray")) n64++;
        k += len ? len : 1u;
      }
      if (n32 + n64) {
        ray++;
        char name[128];
        nameOf(b, n, name);
        gpuOptions o = {.env_resolved = 1u, .no_msc = 1u, .fast_math = 1u};
        char *text = NULL;
        size_t tn = 0;
        gpuReflect r;
        unsigned lowered = 0, sites = 0;
        gpuErr e = gpuTranslateOpts(&p, &o, &text, &tn, &r, why);
        if (e == GPU_OK) { lowered = countText(text, "> rt_iq_"); sites = n64 + n32 / 2u; }
        static const char *const st[] = {"cs", "vs", "ps", "ms", "as"};
        printf("%016llx\t%s\t%d\t%ux%ux%u\t%u\t%u\t%s%u\t%u\t%s\n", (unsigned long long)g, p.stage < 5 ? st[p.stage] : "?",
               p.flags & GPU_F_WAVE32 ? 32 : 64, p.group[0], p.group[1], p.group[2], n32, n64, e == GPU_OK ? "" : "refused:",
               lowered, sites, name[0] ? name : "-");
        if (e != GPU_OK) fprintf(stderr, "%016llx %s: %s\n", (unsigned long long)g, name, why);
        if (dump) {
          char path[1024];
          snprintf(path, sizeof path, "%s/%016llx.bin", dump, (unsigned long long)g);
          FILE *o2 = fopen(path, "wb");
          if (o2) { fwrite(b, 1, n, o2); fclose(o2); }
          snprintf(path, sizeof path, "%s/%016llx.metal", dump, (unsigned long long)g);
          if (text && (o2 = fopen(path, "wb"))) { fwrite(text, 1, tn, o2); fclose(o2); }
          if (native) {
            char *nt = NULL;
            o.rt_native = 1u;
            gpuErr ne = gpuTranslateOpts(&p, &o, &nt, &tn, &r, why);
            fprintf(stderr, "[RT_NATIVE] %016llx %s %s\n", (unsigned long long)g, name, ne == GPU_OK ? "ok" : why);
            snprintf(path, sizeof path, "%s/%016llx.native.metal", dump, (unsigned long long)g);
            if (ne == GPU_OK && (o2 = fopen(path, "wb"))) { fwrite(nt, 1, tn, o2); fclose(o2); }
            if (ne == GPU_OK) free(nt);
          }
        }
        free(text);
      }
      gpuClose(&p);
      free(b);
    }
  }
  fclose(f);
  fprintf(stderr, "[RT_CENSUS] items=%u shaders=%u opened=%u ray=%u\n", items, blobs, opened, ray);
  return 0;
}
