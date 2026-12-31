// The pacing policy of include/xn_stream_pace.h.
#include <stdio.h>
#include "xn_stream_pace.h"

static int g_fail;
#define EQ(got, want) do { uint32_t g_ = (got); if (g_ != (uint32_t)(want)) { g_fail++; printf("FAIL line %d: got %u want %u\n", __LINE__, g_, (uint32_t)(want)); } } while (0)

int main(void) {
  EQ(XN_PACE_FINISH_GONE_CAP, 512);
  EQ(XN_PACE_DEFER_RES_ASYNC, 8);
  EQ(XN_PACE_LEDGER_REMOVE_COUNT, 512);
  EQ(xnPaceLedgerFlushDue(511, XN_PACE_LEDGER_REMOVE_BYTES - 1, 512, XN_PACE_LEDGER_REMOVE_BYTES), 0);
  EQ(xnPaceLedgerFlushDue(512, 0, 512, XN_PACE_LEDGER_REMOVE_BYTES), 1);
  if (g_fail) { printf("%d FAILED\n", g_fail); return 1; }
  printf("test_stream_pace: OK\n");
  return 0;
}
