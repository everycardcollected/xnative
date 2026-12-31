#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "exec_rt_bvh.h"

#define CHECK(cond, ...) do { \
  if (!(cond)) { \
    fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
    fprintf(stderr, __VA_ARGS__); \
    fprintf(stderr, "\n"); \
    return 1; \
  } \
} while (0)

static int test_captured_gta6_headers(int neg) {
  ExecRtBvhHeader h;

  // 1. Live captured DYN_BLAS_HDR (geoms=2, tris=576=0x240):
  //    dw[0]=0x80040006, dw[3]=0x240, dw[10]=0xab80, dw[12]=0x26d5, dw[13]=0x1b40, dw[14]=0x40
  uint32_t dyn_end = neg ? 0x00000040u : 0x0000ab80u; // The parent table offset is not the end of the leaves.
  uint32_t dyn_root = neg ? 0u : 0x000026d5u;
  CHECK(execRtParseBvhHeader(0x80040006u, 0x00000240u, dyn_end, dyn_root, 0x00001b40u, &h) == 1,
        "DYN_BLAS_HDR must parse validly");
  CHECK(h.is_empty == 0 && h.has_valid_root == 1 && h.root_ptr == 0x26d5u,
        "DYN_BLAS_HDR must extract dw[12]=0x26d5 root");
  CHECK(h.est_tris == 576u, "DYN_BLAS_HDR est_tris=%u != 576", h.est_tris);

  // 2. Live captured MISS_BLAS (static pre-baked .rpf world BLAS, va=0x880be00100):
  //    dw[0]=0x80020006, dw[3]=0x47a (1146), dw[10]=0x12b80, dw[13]=0x0d00
  CHECK(execRtParseBvhHeader(0x80020006u, 0x0000047au, 0x00012b80u, 0u, 0x00000d00u, &h) == 1,
        "MISS_BLAS static .rpf header must parse validly");
  CHECK(h.is_empty == 0, "MISS_BLAS valid non-empty");
  CHECK(h.est_tris == 1146u, "MISS_BLAS est_tris=%u != 1146", h.est_tris);

  // 3. Live captured TLAS_HDR (insts=2285=0x8ed, dw[10]=0x50a00, dw[13]=0x9380):
  CHECK((0x00050a00u - 0x00009380u) == 2285u * 128u, "TLAS_HDR instance section size");
  CHECK(execRtParseBvhHeader(0x00040006u, 0x000008edu, 0x00050a00u, 0u, 0x00009380u, &h) == 0,
        "TLAS_HDR (bit 31 == 0, root == 0) must not parse as BLAS");

  // 4. Empty BLAS variants (0 tris or sentinel root 0xffffffff / 0x3fffffff) -> valid empty!
  CHECK(execRtParseBvhHeader(0x80020006u, 0u, 0x40u, 0xffffffffu, 0x40u, &h) == 1 && h.is_empty == 1 && h.est_tris == 0u,
        "empty BLAS with 0xffffffff root must parse as valid empty");
  CHECK(execRtParseBvhHeader(0x80020006u, 0u, 0x40u, 0x3fffffffu, 0x40u, &h) == 1 && h.is_empty == 1 && h.est_tris == 0u,
        "empty BLAS with 0x3fffffff inst root must parse as valid empty");

  // 5. All-zero header -> invalid (not yet streamed)
  CHECK(execRtParseBvhHeader(0u, 0u, 0u, 0u, 0u, &h) == 0, "all-zero header must be rejected");

  // 6. Header signature sensitivity (VA reuse detection)
  uint64_t s1 = execRtBvhHdrSig(0x80020006u, 1146u, 0x12b80u, 0x26d5u, 0x0d00u);
  uint64_t s2 = execRtBvhHdrSig(0x80020006u, 1147u, 0x12b80u, 0x26d5u, 0x0d00u);
  uint64_t s3 = execRtBvhHdrSig(0x80020006u, 1146u, 0x12bc0u, 0x26d5u, 0x0d00u);
  uint64_t s4 = execRtBvhHdrSig(0x80020006u, 1146u, 0x12b80u, 0x26e5u, 0x0d00u);
  CHECK(s1 != 0ull && s1 != s2 && s1 != s3 && s1 != s4 && s2 != s3,
        "H4 header signature must distinguish any header field mutation");
  return 0;
}

int main(int argc, char **argv) {
  int neg = (argc > 1 && strcmp(argv[1], "--neg") == 0);
  if (test_captured_gta6_headers(neg)) return 1;
  printf("test_rt_bvh: ALL PASSED\n");
  return 0;
}
