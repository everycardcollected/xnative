// Count 32-bit float class tests in distinct guest pixel shaders. CPU only.
// Link with src/gfx/gfx_blob.c, libxnative_shader.a, -lz and -lpthread, with -Iinclude -Isrc/gpuc.
// Use --cache DIR for both worklists, --worklist FILE for one, or pass guest shader files directly.
#include "gpu.h"
#include "../../src/gfx/xn_worklist.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>

uint64_t gfxHash(const void *, size_t);

typedef struct { uint64_t hash; size_t len; } Seen;
static Seen *seen;
static size_t used, cap;
static unsigned pixels, with_tests, with_eligible, refused;
static uint64_t tests, constant, eligible;

static Seen *seenSlot(uint64_t hash, size_t len) {
  size_t i = (hash ^ (hash >> 32)) & (cap - 1u);
  while (seen[i].len && (seen[i].hash != hash || seen[i].len != len)) i = (i + 1u) & (cap - 1u);
  return &seen[i];
}

static int newShader(uint64_t hash, size_t len) {
  if (used * 2u >= cap) {
    const size_t old_cap = cap;
    Seen *old = seen;
    cap = cap ? 2u * cap : 1024u;
    seen = calloc(cap, sizeof *seen);
    if (!seen) { fprintf(stderr, "Out of memory tracking guest shaders\n"); exit(1); }
    for (size_t i = 0; i < old_cap; i++)
      if (old[i].len) *seenSlot(old[i].hash, old[i].len) = old[i];
    free(old);
  }
  Seen *slot = seenSlot(hash, len);
  if (slot->len) return 0;
  *slot = (Seen){hash, len};
  used++;
  return 1;
}

static void countShader(int fd, const char *path, uint64_t at, size_t len) {
  uint8_t *bytes = malloc(len);
  if (!bytes || !xnWlRead(fd, bytes, len, at)) {
    fprintf(stderr, "%s at %llu: could not read guest shader\n", path, (unsigned long long)at);
    refused++;
    free(bytes);
    return;
  }
  const uint64_t hash = gfxHash(bytes, len);
  if (!newShader(hash, len)) { free(bytes); return; }
  gpuProgram p;
  char why[160];
  gpuErr err = gpuOpen(bytes, len, &p, why);
  free(bytes);
  if (err == GPU_OK) {
    if (p.stage == GPU_PIXEL) {
      GpuClassTests got;
      pixels++;
      err = gpuClassTests(&p, &got, why);
      if (err == GPU_OK) {
        with_tests += got.tests != 0;
        with_eligible += got.eligible != 0;
        tests += got.tests;
        constant += got.constant;
        eligible += got.eligible;
        printf("%016llx\t%u\t%u\t%u\t%s\n", (unsigned long long)hash, got.tests, got.constant, got.eligible, path);
      }
    }
    gpuClose(&p);
  }
  if (err != GPU_OK) {
    fprintf(stderr, "%s: %016llx: %s\n", path, (unsigned long long)hash, why);
    refused++;
  }
}

static int scanFile(const char *path, int worklist, int optional) {
  const int fd = open(path, O_RDONLY);
  if (fd < 0) {
    if (!optional || errno != ENOENT) { perror(path); refused++; }
    return 0;
  }
  struct stat st;
  if (fstat(fd, &st) || !S_ISREG(st.st_mode)) {
    fprintf(stderr, "%s: expected a regular file\n", path);
    refused++;
  } else if (!worklist) {
    if (st.st_size > 0 && st.st_size <= XN_WL_MAX_BLOB) countShader(fd, path, 0, (size_t)st.st_size);
    else { fprintf(stderr, "%s: invalid guest shader size\n", path); refused++; }
  } else {
    const uint64_t end = (uint64_t)st.st_size;
    for (uint64_t at = 0; at < end;) {
      at = xnWlNext(fd, end, at);
      uint32_t len[3];
      const uint64_t size = at < end ? xnWlSize(fd, end, at) : 0;
      if (!size || size > end - at || !xnWlRead(fd, len, sizeof len, at + XN_WL_LEN)) {
        fprintf(stderr, "%s at %llu: incomplete worklist entry\n", path, (unsigned long long)at);
        refused++;
        break;
      }
      if (len[1]) countShader(fd, path, at + XN_WL_HDR + len[0], len[1]);
      at += size;
    }
  }
  close(fd);
  return 1;
}

int main(int argc, char **argv) {
  if (argc < 2 || (argv[1][0] == '-' && (argc != 3 || (strcmp(argv[1], "--worklist") && strcmp(argv[1], "--cache"))))) {
    fprintf(stderr, "Usage: %s --cache DIR | --worklist FILE | GUEST_SHADER...\n", argv[0]);
    return 2;
  }
  puts("guest_hash\tclass_tests\tknown_constant_masks\teligible_tests\tsource");
  if (!strcmp(argv[1], "--cache")) {
    const char *const lists[] = {"worklist.declared.xnw", "worklist.xnw"};
    int found = 0;
    for (unsigned i = 0; i < sizeof lists / sizeof *lists; i++) {
      char path[PATH_MAX];
      const int n = snprintf(path, sizeof path, "%s/%s", argv[2], lists[i]);
      if (n < 0 || (size_t)n >= sizeof path) { fprintf(stderr, "Cache path is too long\n"); return 2; }
      found += scanFile(path, 1, 1);
    }
    if (!found) { fprintf(stderr, "%s: no guest shader worklists found\n", argv[2]); refused++; }
  } else if (!strcmp(argv[1], "--worklist")) scanFile(argv[2], 1, 0);
  else for (int i = 1; i < argc; i++) scanFile(argv[i], 0, 0);

  fprintf(stderr, "%u pixel shaders, %u with class tests, %u with eligible tests, %u refused\n", pixels, with_tests, with_eligible, refused);
  fprintf(stderr, "%llu class tests, %llu constant masks, %llu eligible tests\n", (unsigned long long)tests, (unsigned long long)constant, (unsigned long long)eligible);
  free(seen);
  return refused != 0;
}
