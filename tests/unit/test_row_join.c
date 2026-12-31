// Which changes of staged rows could have waited for the next one (src/exec/row_join.h).
#include "row_join.h"
#include <stdio.h>
static int bad;
#define IS(a, b) do { const int a_ = (a); if (a_ != (b)) { bad++; fprintf(stderr, "FAIL line %d: %s is %d, not %d\n", __LINE__, #a, a_, (b)); } } while (0)
int main(void) {
  RowJoin j = {0};
  rowJoinRead(&j, 5);                                   // before any change: nothing to say
  IS(rowJoinNext(&j, 10), -1);
  IS(rowJoinNext(&j, 20), ROW_JOIN_NOBODY);             // only uploads in between
  rowJoinRead(&j, 9);                                   // older than both
  IS(rowJoinNext(&j, 30), ROW_JOIN_OLDER);
  rowJoinRead(&j, 10);                                  // as old as the first one that joined: it may see the old row
  IS(rowJoinNext(&j, 40), ROW_JOIN_OLDER);
  rowJoinRead(&j, 15);                                  // the first change joined all of these, and this work needs it
  rowJoinRead(&j, 3);                                   // older work behind it changes nothing
  IS(rowJoinNext(&j, 50), ROW_JOIN_NEEDED);
  rowJoinRead(&j, 45);                                  // the needed one was made in time: only 50 counts now
  IS(rowJoinNext(&j, 60), ROW_JOIN_OLDER);
  rowJoinRead(&j, 51);
  IS(rowJoinNext(&j, 70), ROW_JOIN_NEEDED);
  rowJoinRead(&j, 0);                                   // not known
  IS(rowJoinNext(&j, 80), ROW_JOIN_NEEDED);
  printf("row_join: %s\n", bad ? "WRONG" : "right");
  return bad != 0;
}
