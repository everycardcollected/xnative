// xcap_extract.h: captures a fixture (xcap.h) from a running game. Hooks into exec via execCaptureSet() when armed by CLI (--capture
// <spec> --capture-dir <dir>); does nothing otherwise.
// Spec syntax (comma-separated key=value):
// kind=compute|raster|both   what to capture (default: compute)
// frame=N                    trigger on/after present frame N (default: 0 = immediate)
// key=HEX8                   match pipeline key32 (compute pipe or any draw pipe in raster pass)
// min_groups=N               compute: minimum gx*gy*gz (default: 1)
// min_draws=N                raster: minimum draws in pass (default: 1)
// min_w=N                    raster: minimum pass width (default: 1)
// skip=N                     skip the first N matching ops before capturing (default: 0)
// sample_pixels=N            raster: record up to N raw changed-pixel samples (default: 64)
// tol=N                      raster: per-component tolerance for float/unorm color targets (default: 1)
// max_mb=N                   hard cap on written blob bytes per capture (default: 2048 MiB, named refusal if exceeded)
// rows=all|writable|none     which global VIEWS[] rows to capture (default: all; omitted rows fault on replay if read)
// When kind=both, writes <dir>/compute and <dir>/raster. Otherwise writes directly to <dir>.
#ifndef XNATIVE_XCAP_EXTRACT_H
#define XNATIVE_XCAP_EXTRACT_H

#include <stdint.h>
#include "exec.h"
#include "mem.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct XcapExtractor XcapExtractor;

enum {
  XCAP_ROWS_ALL      = 0,  // capture all live non-MSAA non-lazy VIEWS[] rows (default)
  XCAP_ROWS_WRITABLE = 1,  // capture only writable/RT/UAV VIEWS[] rows (omitted RO rows fault if read)
  XCAP_ROWS_NONE     = 2,  // omit all global VIEWS[] rows (pass attachments still captured; omitted rows fault if read)
};

typedef struct {
  uint32_t want_compute;      // 1 = capture one compute dispatch
  uint32_t want_raster;       // 1 = capture one raster pass
  uint64_t min_frame;         // wait until *frame_ptr >= min_frame
  uint32_t match_key32;       // 0 = any pipeline
  uint32_t min_groups;        // compute: gx*gy*gz >= min_groups
  uint32_t min_draws;         // raster: pass.draws >= min_draws
  uint32_t min_w;             // raster: pass.width >= min_w
  uint32_t skip;              // skip first N matches
  uint32_t sample_pixels;     // raster: raw changed-pixel samples (0 = off, default 64)
  uint32_t raster_tol;        // tolerance for float/unorm raster color targets
  uint32_t rows_mode;         // XCAP_ROWS_ALL / XCAP_ROWS_WRITABLE / XCAP_ROWS_NONE
  uint64_t max_bytes;         // hard cap on captured blob bytes (default: 2 GiB)
  char dir[512];
} XcapExtractSpec;

int xcapParseSpec(const char *spec_str, const char *dir, XcapExtractSpec *out, char why[160]);

// Attach an extractor to (exec, mem). Calls execCaptureRetain(exec, 1) and execCaptureSet().
// frame_ptr may point to the runtime's atomic present counter (or NULL for frame 0).
XcapExtractor *xcapExtractStart(Exec *exec, Mem *mem, const XcapExtractSpec *spec,
                                const _Atomic uint64_t *frame_ptr);
int xcapExtractDone(const XcapExtractor *ex);
int xcapExtractFailed(const XcapExtractor *ex);
const char *xcapExtractError(const XcapExtractor *ex);
void xcapExtractStop(XcapExtractor *ex);

#ifdef __cplusplus
}
#endif
#endif
