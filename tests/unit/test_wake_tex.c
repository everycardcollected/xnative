// The texture store's own lock code for test_wake_ours.m: everything but the locks stays unused.
#include "../../src/tex/tex_store.c"
Tex *wakeTex(void);
void wakeTexLock(Tex *t);
void wakeTexUnlock(Tex *t);
void wakeTexEnter(Tex *t);
void wakeTexLeave(Tex *t);
Tex *wakeTex(void) {
  Tex *t = calloc(1, sizeof *t);
  pthread_mutex_init(&t->big, NULL);
  pthread_mutex_init(&t->window, NULL);
  pthread_cond_init(&t->opened, NULL);
  return t;
}
void wakeTexLock(Tex *t) { big_lock(t, XN_ST_HOLD_OTHER); }
void wakeTexUnlock(Tex *t) { big_unlock(t); }
void wakeTexEnter(Tex *t) { enter(t); big_unlock(t); }
void wakeTexLeave(Tex *t) { open_window(t); }
