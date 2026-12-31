// How many converted bytes the game had read from the same place in the same file before. Only while
// g_xn_tm_again (xn_prof.h) is set: a hash step and one short lock for each 16 KiB, and no look at the bytes themselves.
// Two limits:
//   - only the first conversion of a 16 KiB part after a read is judged. Further mips in the same part count as `first`, so
//     moved + in_place is a lower bound.
//   - a part filled by several requests, or by one that does not cover all of it, is `unknown`.
#ifndef XN_TM_AGAIN_H
#define XN_TM_AGAIN_H
#include <stdbool.h>
#include <stdint.h>

// A DirectStorage request has written `len` bytes from byte `off` of the first of these 64 KiB pages on (UINT32_MAX = none).
// source: the file's name, the offset and the size, mixed. Call it before the game can see that the request is done.
void xnTmAgainRead(uint64_t source, const uint32_t *pages, uint32_t n, uint32_t off, uint32_t len);
// The part (0 to 3) of `page`, mapped at guest address va, is converted: `bytes` of it.
void xnTmAgainConvert(uint32_t page, uint32_t part, uint64_t va, uint32_t bytes);
typedef struct {
  uint64_t moved, in_place;   // bytes converted before, and read from the file again since: at another address, or the same one
  uint64_t first;             // content seen for the first time, or converted again without a read (XnTmStats.refilled has those)
  uint64_t unknown;           // not all of the part came from one request, so where it came from is not known
  uint64_t full;              // not counted: the table has no room
  uint64_t parts;             // conversions of a part that were judged
  uint64_t spent_ns;          // time in the counter, on all threads
} XnTmAgain;
void xnTmAgainSpent(uint64_t ns);   // the callers time themselves: around a whole request or call, not each part
void xnTmAgainGet(XnTmAgain *);
void xnTmAgainReset(void);    // for the test
#endif
