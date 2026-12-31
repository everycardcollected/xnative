// src/exec/xn_pass_trace.c on the real observer hub: which tickets are timed, and the lines written.
#include "xn_pass_trace.h"
#include "xn_observer_hub.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int g_bad;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); g_bad++; } } while (0)

static int hashes(uint32_t key, uint64_t gh[3]) { if (key != 7u) return 0; gh[0] = gh[1] = 0; gh[2] = 0xabcull; return 1; }

static int begin(XnObserverHub *hub, uint64_t ticket, uint64_t f3d, XnObsTicketToken *tok) {
  xnPassTraceTick(hub, f3d, hashes);
  XnObsTicketBegin b = {.struct_size = sizeof b, .ticket = ticket, .frame_3d = f3d};
  return xnObserverHubTicketBegin(hub, &b, tok);
}
// Pass 0 has a time, pass 1 lost its own. "fail": the command buffer failed.
static void finish(XnObserverHub *hub, uint64_t ticket, uint64_t f3d, XnObsTicketToken *tok, int fail) {
  XnObsPassEnd p = {.struct_size = sizeof p, .ticket = ticket, .pass_index = 0, .kind = XN_OBS_PASS_KIND_COMPUTE,
                    .pipe_key32 = 7, .distinct_pipes = 1, .draws_or_disps = 3, .tg_total = 99, .max_grid = {5, 6, 1}};
  xnObserverHubPassEnd(hub, tok, &p);
  p.pass_index = 1; p.kind = XN_OBS_PASS_KIND_RENDER; p.width = 1120; p.height = 624; p.rt_count = 2; p.rt_fmt[0] = 70; p.rt_fmt[1] = 115; p.ds_fmt = 252;
  xnObserverHubPassEnd(hub, tok, &p);
  XnObsTicketEnd e = {.struct_size = sizeof e, .ticket = ticket, .npasses = 2};
  xnObserverHubTicketEnd(hub, tok, &e);
  const XnObsPassTime t[2] = {{.struct_size = sizeof t[0], .pass_index = 0, .flags = XN_OBS_TIME_VALID, .start_s = 1.5, .end_s = 1.75},
                              {.struct_size = sizeof t[0], .pass_index = 1, .flags = XN_OBS_TIME_DROPPED}};
  XnObsTicketDone d = {.struct_size = sizeof d, .flags = fail ? XN_OBS_DONE_FAILED : XN_OBS_DONE_GPU_SPAN_VALID, .ticket = ticket, .frame_3d = f3d,
                       .npasses = 2, .npass_times = 2, .pass_time_stride = sizeof t[0], .pass_times = t, .gpu_start_s = 10, .gpu_end_s = 11};
  xnObserverHubTicketComplete(hub, tok, &d);
}
static int count(const char *text, const char *what) { int n = 0; for (const char *p = text; (p = strstr(p, what)); p += strlen(what)) n++; return n; }

int main(int argc, char **argv) {
  if (argc != 2) return 2;
  XnObserverHub *hub = xnObserverHubCreate();
  XnObsTicketToken tok = {0}, held = {0};

  xnPassTraceTick(hub, 5, hashes);
  CHECK(!g_xn_pass_trace_on && !xnObserverHubActive(hub));      // off: nothing registered
  xnPassTraceTestOpen(argv[1], "3:8:0:2");
  CHECK(!g_xn_pass_trace_on);                                   // a window that times nothing is refused
  xnPassTraceTestOpen(argv[1], "3:8:2:2");
  CHECK(g_xn_pass_trace_on);
  xnPassTraceTick(hub, 1, hashes); CHECK(!g_xn_pass_trace_stages);
  xnPassTraceTestOpen(argv[1], "3:8:2:2:1");                    // the inner stamps: every other timed frame, never an untimed one
  for (uint64_t f = 1; f <= 14; f++) { xnPassTraceTick(hub, f, hashes); CHECK(g_xn_pass_trace_stages == (f == 3 || f == 7)); }
  xnPassTraceTick(hub, 99, hashes); xnPassTraceTestOpen(argv[1], "3:8:2:2");

  // From frame 3, two on and two off, for eight frames: 3 4 . . 7 8 . . and nothing after.
  char seen[16] = "";
  for (uint64_t f = 1; f <= 14; f++) {
    const int on = begin(hub, 100 + f, f, &tok);
    seen[f - 1] = on ? 'x' : '.';
    if (on && f != 4) finish(hub, 100 + f, f, &tok, f == 8);
    if (f == 4) held = tok;                                     // still on the GPU when its block ends
    if (f == 6) finish(hub, 104, 4, &held, 0);
    xnPassTraceFrame(f, f, 4000);
  }
  CHECK(!strcmp(seen, "..xx..xx......"));
  xnPassTraceSpan("present", 0, 20, 21);
  const XnPassTraceHand hand = {.commit_ns = 9500000000ull, .f3d = 4, .arrived_ns = 9000000000ull, .encoding_ns = 9250000000ull, .asleep_ns = 125000ull, .queue = 2};
  xnPassTraceTicket(104, 10, 11, &hand);
  xnPassTraceTicket(105, 11, 11, &hand);                        // no time: no line
  xnPassTraceStages(103, 1, 1.25, 1.125, 4);
  xnPassTraceSpan("present", 0, 0, 21);                         // no start: no line
  xnPassTraceNote("ex_idle", 0, 5000000000ull, 5000049999ull);  // too short: no line
  xnPassTraceNote("ex_idle", 7, 5000000000ull, 5000050000ull);
  xnPassTraceCall("Dev", 3, 0, 6000000000ull, 6000001000ull);   // short calls are added up for a millisecond
  xnPassTraceCall("Dev", 3, 0, 6000999000ull, 6001000000ull);
  xnPassTraceCall("Queue", 10, 1, 7000000000ull, 7000000100ull);
  xnPassTraceSupply(103, 1000000000ull, 2000000000ull, 3000ull);
  xnPassTraceMaps(8000000000ull, 8000100000ull, 5, " 0:64+5");
  xnPassTraceTestOpen("", NULL);
  xnPassTraceNote("ex_idle", 7, 5000000000ull, 5000050000ull);  // closed: nothing happens

  static char text[1 << 16];
  FILE *f = fopen(argv[1], "r");
  CHECK(f != NULL);
  if (f) { text[fread(text, 1, sizeof text - 1, f)] = 0; fclose(f); }
  CHECK(count(text, "\nT\t") == 3 && strstr(text, "T\t104\t4\t0\t") && !strstr(text, "T\t108\t"));   // 108 failed
  CHECK(count(text, "\t10.000000000\t11.000000000\t2\t1\n") == 3);                                   // two passes, one lost
  CHECK(strstr(text, "E\t103\t0\t"));
  CHECK(strstr(text, "P\t103\t0\tcompute\t1.500000000\t1.750000000\t0\t0\t/0\t3\t0\t99\t5\t6\t1\t1\t0\t"
                     "0000000000000000\t0000000000000000\t0000000000000abc\t0000000000000000\t00000007\n"));
  CHECK(count(text, "\nN\t") == 1 && count(text, "\tex_idle\t") == 1 && strstr(text, "\tex_idle\t7\t5.000000000\t5.000050000\n"));
  CHECK(!strstr(text, "\tDev\t") && strstr(text, "\t6.000000000\t6.001000000\t0.000002000\t2\t"));
  CHECK(strstr(text, "\tQueue\t10\t7.000000000\t7.000000100\n") && strstr(text, "\nU\t103\t1.000000000\t2.000000000\t0.000003000\n") && strstr(text, "\nM\t8.000000000\t8.000100000\t5\t 0:64+5\n"));
  CHECK(!strstr(text, "render"));                                                                    // no time, no line
  CHECK(count(text, "B\ton\t") == 2 && count(text, "B\toff\t") == 2 && count(text, "F\t") == 14 && count(text, "S\t") == 2);
  CHECK(count(text, "\nS\tticket\t104\t10.000000000\t11.000000000\t9.500000000\t2\t4\t9.000000000\t9.250000000\t0.000125000\n") == 1);
  CHECK(count(text, "G\t103\t1\t1.250000000\t1.125000000\t4\n") == 1);
  xnPassTraceUse(9, 1);                                         // of no pass: must not reach the next ticket

  // Slow frames: every frame is timed; written are the block (frame 1) and what lies around the present that took 60 ms.
  xnPassTraceTestOpen(argv[1], "1:0:1:1000");
  xnPassTraceTestMore(50, true);
  for (uint64_t f = 1; f <= 40; f++) {
    CHECK(begin(hub, 200 + f, f, &tok));
    xnPassTraceUse(7, 2); xnPassTraceUse(8, 5); xnPassTraceUse(7, 1);   // two pipelines in the first pass, none in the second
    finish(hub, 200 + f, f, &tok, 0);
    if (f == 20) usleep(60000);
    xnPassTraceFrame(f, f + 1, f == 30 ? 3 : 4000);             // the present that ends frame f
  }
  xnPassTraceTestOpen("", NULL);
  f = fopen(argv[1], "r");
  CHECK(f != NULL);
  if (f) { memset(text, 0, sizeof text); text[fread(text, 1, sizeof text - 1, f)] = 0; fclose(f); }
  for (uint64_t k = 1; k <= 40; k++) {
    char want[32]; snprintf(want, sizeof want, "T\t%u\t%u\t", (unsigned)(200 + k), (unsigned)k);
    CHECK((strstr(text, want) != NULL) == (k == 1 || (k >= 17 && k <= 21)));
  }
  CHECK(count(text, "K\t") == 6 && strstr(text, "K\t220\t0\t0000000000000abc:3 0000000000000000:5 \n"));
  CHECK(count(text, "F\t") == 40);
  xnObserverHubDrain(hub);
  xnObserverHubDestroy(hub);
  puts(g_bad ? "FAILED" : "PASS");
  return g_bad != 0;
}
