// row_join.h: counts which changes of staged rows could have waited for the next one (exec_metal.m, flush_staged_view_patches; [JOIN_F],
// XNATIVE_MEMGATE=1). Each change makes its queue wait for the others. It has to come before the first draw or dispatch that was handed over
// after the slot changed, because nobody knows which rows that reads. Uploads, copies and older work do not need it. The executor's thread.
#ifndef XN_ROW_JOIN_H
#define XN_ROW_JOIN_H
#include <stdint.h>
enum { ROW_JOIN_NOBODY, ROW_JOIN_OLDER, ROW_JOIN_NEEDED };   // until the next change came: nothing drew, only older work did, newer work did
typedef struct { uint64_t staged_at; uint8_t open, read; } RowJoin;   // staged_at: of the row that was staged first
// Work with draws or dispatches is next. arrival 0: not known, so it counts as newer.
static inline void rowJoinRead(RowJoin *j, uint64_t arrival) {
  const uint8_t r = arrival && arrival <= j->staged_at ? ROW_JOIN_OLDER : ROW_JOIN_NEEDED;
  if (j->open && r > j->read) j->read = r;
}
// Rows change, the first of them staged at staged_at. Returns what the change before was, or -1. One that could have waited joins this one.
static inline int rowJoinNext(RowJoin *j, uint64_t staged_at) {
  const int was = j->open ? j->read : -1;
  if ((was == ROW_JOIN_NOBODY || was == ROW_JOIN_OLDER) && j->staged_at < staged_at) staged_at = j->staged_at;
  *j = (RowJoin){.staged_at = staged_at, .open = 1};
  return was;
}
#endif
