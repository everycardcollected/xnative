// The shader cache's automatic precompile before boot (progress window or stderr).
#ifndef XNATIVE_PRECOMPILE_UI_H
#define XNATIVE_PRECOMPILE_UI_H

#include <stdint.h>
#include "gfx_front.h"

// Precompiles chk->worklist_path into cache_dir via gfxWorklistPrecompileEx and stamps the cache.
// headless != 0: runs on the calling thread, progress on stderr, never touches AppKit.
// headless == 0: native progress window (Cancel / close / SIGINT / SIGTERM cancel), compile on a worker thread.
// Returns 0 on success (the archive sealed and the stamp was written, even if individual PSOs were refused/failed;
// those are logged), 130 on cancel, non-zero on failure (an NSAlert explains it in window mode).
int xnPrecompileRunUI(void *mtl_device, const XnPrecompileCheck *chk, const char *cache_dir, uint32_t jobs, int headless);

#endif
