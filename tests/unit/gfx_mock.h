// Control and inspection surface of the link-time mock of mem.h / tex.h / shader.h / exec.h.
#ifndef GFX_MOCK_H
#define GFX_MOCK_H
#include "gfx.h"

typedef enum { MOCK_SUBMIT = 1, MOCK_SIGNAL, MOCK_WAIT, MOCK_LABEL_WAIT, MOCK_DONE_SUBMIT, MOCK_DONE_SIGNAL, MOCK_DONE_WAIT, MOCK_DONE_LABEL_WAIT } MockEventKind;
typedef struct { MockEventKind kind; uint32_t queue; uint64_t ticket, value; ExecFence *fence; } MockEvent;
typedef struct { GpuViewRow row; ExecHandle read, write; int live; } MockViewRow;

void mockReset(void);                                 // forget everything (between test sections; leaks are checked first)
uint32_t mockErrors(void);                            // contract violations by the caller
const char *mockErrorText(void);
void mockHold(Exec *, uint32_t queue, int on);        // keep a queue from executing
uint32_t mockEvents(const MockEvent **);
const ExecStream *mockStream(uint64_t ticket);        // deep copy as submitted
const ExecStream *mockLive(uint64_t ticket);          // the caller's own stream while it is in flight
uint64_t mockLastTicket(void);
extern int mock_pieces;   // 1 = the streams are pieces of lists: the caller checks itself that together they use every table entry
MockViewRow mockView(uint32_t row);
typedef struct { TexId id; uint32_t levels, slice, slices; } MockWrote;   // texGpuWroteArea; levels / slices 0 = all
extern MockWrote mock_wrote[64]; extern uint32_t mock_nwrote;
int mockSampler(uint32_t row, uint32_t words[4]);     // native words; 0 if never registered
const ExecPipelineDesc *mockPipeline(ExecHandle);
const ExecTextureDesc *mockTexture(ExecHandle);       // views resolve to their parent
int mockImageResolves(const uint32_t w[8]);           // what the shader's descriptor check would say
uint32_t mockLiveHandles(void), mockLiveRows(void), mockLiveTextures(void), mockPending(void);
uint64_t mockReservedBytes(void), mockConverts(void), mockGpuWrote(void);
void mockFailSubmit(int on);                          // execSubmit returns 0
void mockTexSyncOneReset(void);
uint32_t mockTexSyncOneCalls(void);
uint32_t mockTexReviveCalls(void);
uint32_t mockTexSyncOneLastMipMask(void);
TexReviveCause mockTexSyncOneLastCause(void);
int mockTexSyncOneSawBeforeTicket(TexId id, uint64_t ticket);

// A mock guest container: header then `static_samplers` * 16 bytes of native words.
typedef struct { uint32_t magic, stage, user_words, group[3], static_samplers, refuse; } MockShader;
enum { MOCK_SHADER_MAGIC = 0x4853434d };
#endif
