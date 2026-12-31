// Console audio decode hardware in software: the XMA2 decode contexts behind IAcpHal and the Opus decoder behind XApu.
// Neither file knows the runtime: title memory is reached through XnCodecMem, so tests drive both without a title.
#ifndef XNATIVE_CODEC_H
#define XNATIVE_CODEC_H
#include <stdint.h>
#include <stddef.h>

struct KidMode; // include/kid_mode.h

typedef struct {
  void *ctx;
  int (*read)(void *ctx, uint64_t va, void *out, size_t n);        // 0 = ok
  int (*write)(void *ctx, uint64_t va, const void *in, size_t n);  // 0 = ok
  // Sets the bits of `mask` in one aligned word to those of `value`, in one step that loses no store of the title. *found: the word before. 0 = ok
  int (*change)(void *ctx, uint64_t va, uint32_t mask, uint32_t value, uint32_t *found);
  uint64_t (*apu_va)(void *ctx, uint32_t apu);                     // address the decode hardware uses -> title VA, 0 = unmapped
  void (*log)(void *ctx, const char *line);                        // may be NULL
} XnCodecMem;

// XMA2 frame decoder (xma_ffmpeg.c, the only file that uses FFmpeg)
typedef struct XnXmaDec XnXmaDec;
XnXmaDec *xnXmaOpen(uint32_t rate, uint32_t channels, const char **why); // NULL: *why says what is missing
void xnXmaClose(XnXmaDec *);
void xnXmaReset(XnXmaDec *);                                             // no overlap from earlier frames
// One frame: `bits` bits from bit 0 of `frame` (the 15-bit length first; 16 bytes are readable). Writes 512 samples per channel, interleaved.
int xnXmaFrame(XnXmaDec *, const uint8_t *frame, uint32_t bits, int16_t *pcm);
#define XN_XMA_FRAME 512u
#define XN_XMA_MAX_FRAME_BITS 32767u

// XMA2 decode contexts (xma_context.c)
typedef struct XnXma XnXma;
// late: the title had changed other bits of a word between our reading it and our writing to it (written back whole, they would have been lost)
typedef struct { uint64_t enables, frames, blocks, errors, adopted, loops, ends, late; uint32_t enabled, peak; } XnXmaStats;
XnXma *xnXmaCreate(const XnCodecMem *mem, uint64_t contexts_va, uint32_t count, int worker); // worker 0: call xnXmaRun
void xnXmaDestroy(XnXma *);
void xnXmaEnable(XnXma *, uint32_t i);
void xnXmaDisable(XnXma *, uint32_t i);                    // on return nothing more is written for context i
void xnXmaAdvance(XnXma *, uint32_t i, uint32_t blocks);   // the title has read `blocks` 256-byte blocks
void xnXmaRun(XnXma *);                                    // decode until every enabled context is full or out of input
XnXmaStats xnXmaStats(XnXma *);
// The title has freed [apu, apu + size) of decoder memory. 1: no enabled context points into it, and `gone` was called while nothing decodes, to take the
// range out of what apu_va finds. 0: one still reads or writes there, `gone` was not called.
int xnXmaLetGo(XnXma *, uint32_t apu, uint32_t size, void (*gone)(void *arg), void *arg);
// Kid Mode (include/kid_mode.h): mask every context's PCM through k; NULL (the default) turns it off. On return the
// decoder no longer uses the old value. Contexts opened before a KidMode was set stay unmasked until they restart.
void xnXmaSetKidMode(XnXma *, struct KidMode *k);

// XApu Opus decoder (xapu_opus.c)
typedef struct XnXapu XnXapu;
typedef struct { uint64_t opens, closes, packets, frames, errors, overflow, short_skip; uint32_t peak; } XnXapuStats;
XnXapu *xnXapuCreate(const XnCodecMem *mem, uint64_t shared_va, uint64_t shared_size);
void xnXapuDestroy(XnXapu *);
int xnXapuEnqueue(XnXapu *, uint64_t cmd_va);       // 0 = accepted
uint32_t xnXapuResultCount(XnXapu *);
int xnXapuDequeue(XnXapu *, uint8_t out[80]);       // 0 = none
XnXapuStats xnXapuStats(XnXapu *);
// Kid Mode, as xnXmaSetKidMode: on return no decode in progress uses the old value. Streams that play already are
// masked by the subtitles only, until their next open or reset.
void xnXapuSetKidMode(XnXapu *, struct KidMode *k);
#endif
