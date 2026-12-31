// xn_alarm: an alarm that never looked says so, a planted fault fires with kind, frame and name, threads lose nothing.
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include "xn_alarm.h"
static int fails;
#define CHECK(c, m) do { if (!(c)) { fails++; fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, m); } } while (0)
static char *text(int json, int *fired) {
  static char b[65536];
  memset(b, 0, sizeof b);
  FILE *f = tmpfile();
  if (json) { int n = xnAlarmsWriteJson(f, ""); if (fired) *fired = n; } else xnAlarmsPrint(f);
  rewind(f); b[fread(b, 1, sizeof b - 1, f)] = 0; fclose(f);
  return b;
}
static const char *const kKinds[4] = {"a", "b", "c", "d"};
static void *many(void *u) {
  for (int i = 0; i < 100000; i++) {
    xnAlarmLooked(XN_ALARM_WORK_LEFT_OUT, 1);
    if (i % 10 == 0) xnAlarmBad(XN_ALARM_WORK_LEFT_OUT, kKinds[i / 10 % 4], 1, "tex %d", (int)(intptr_t)u);
  }
  return NULL;
}
int main(void) {
  int fired;
  char *b = text(1, &fired), w[96];
  CHECK(fired == 0 && !strstr(b, "\"bad\": 0") && strstr(b, "\"fired\": 0, \"silent\": 0"), "nothing looked: no zero may appear");
  for (int i = 0; i < XN_ALARM_N; i++) { snprintf(w, sizeof w, "\"%s\": \"not measured\"", xnAlarmName((XnAlarm)i)); CHECK(strstr(b, w), w); }
  xnAlarmLooked(XN_ALARM_QUERY_UNANSWERED, 5);
  b = text(1, &fired);
  CHECK(fired == 0 && strstr(b, "\"query_unanswered\": {\"bad\": 0, \"of\": 5") && strstr(b, "\"silent\": 1"), "looked and clean");
  xnAlarmOpen(XN_ALARM_QUERY_UNANSWERED, 3);
  xnAlarmOpen(XN_ALARM_QUERY_UNANSWERED, -1);
  b = text(1, &fired);
  CHECK(fired == 0 && strstr(b, "\"open\": 2, "), "open results are listed and raise nothing");
  CHECK(strstr(text(0, NULL), "query_unanswered: 0 of 5, and 2 still open, no fault"), "print open");
  xnAlarmOpen(XN_ALARM_QUERY_UNANSWERED, -2);
  xnAlarmFrame(77, 0);
  xnAlarmBad(XN_ALARM_QUERY_UNANSWERED, "resolve", 2, "heap %x \"a\\b\"", 0x1fu);
  xnAlarmFrame(99, 0);
  xnAlarmBad(XN_ALARM_QUERY_UNANSWERED, "resolve", 1, "later");
  xnAlarmBad(XN_ALARM_QUERY_UNANSWERED, "begin", 9, "type 2");
  b = text(1, &fired);
  CHECK(fired == 1 && strstr(b, "{\"kind\": \"resolve\", \"bad\": 3, \"first_frame\": 77, \"first\": \"heap 1f  a b \"}"), "planted fault: count, first frame, first name");
  CHECK(strstr(b, "\"kind\": \"begin\", \"bad\": 9, \"first_frame\": 99") && strstr(b, "begin") < strstr(b, "\"resolve\""), "second kind, most frequent first");
  b = text(0, NULL);
  CHECK(!strncmp(b, "[ALARMS] 1 fired, 0 silent, ", 28) && strstr(b, "[ALARM] query_unanswered: 12 of 5") && strstr(b, "begin: 9, first in frame 99: type 2"), "print");
  xnAlarmBad(XN_ALARM_DRAW_LEFT_OUT, "x", 1, "forgot to say it looked");
  text(1, &fired);
  CHECK(fired == 2, "a fault never reads not measured");
  XnAlarmState s;
  static char lit[40][8];
  for (int i = 0; i < 40; i++) { snprintf(lit[i], sizeof lit[i], "k%d", i); xnAlarmBad(XN_ALARM_CALL_SKIPPED, lit[i], 1, "%d", i); }
  xnAlarmGet(XN_ALARM_CALL_SKIPPED, &s);
  CHECK(s.bad == 40 && s.nkinds == XN_ALARM_KINDS && !strcmp(s.kinds[0].kind, "other") && s.kinds[0].bad == 40 - (XN_ALARM_KINDS - 1), "too many kinds: none lost");
  pthread_t t[8];
  for (int i = 0; i < 8; i++) pthread_create(&t[i], NULL, many, (void *)(intptr_t)i);
  for (int i = 0; i < 8; i++) pthread_join(t[i], NULL);
  xnAlarmGet(XN_ALARM_WORK_LEFT_OUT, &s);
  CHECK(s.of == 800000 && s.bad == 80000 && s.nkinds == 4 && s.kinds[3].bad == 20000 && !strncmp(s.kinds[0].first, "tex ", 4), "threads");
  xnAlarmResetForTest();
  CHECK(xnAlarmLimit("things", 16, 16) == 16 && xnAlarmLimit("things", 17, 16) == 16 && xnAlarmLimit("things", 0, 16) == 0, "limit: what is taken");
  xnAlarmGet(XN_ALARM_LIMIT_CUT, &s);
  CHECK(s.of == 3 && s.bad == 1 && !strcmp(s.kinds[0].first, "17 asked, 16 taken"), "limit: one cut in three looks");
  xnAlarmResetForTest();
  text(1, &fired);
  CHECK(fired == 0, "reset");
  xnAlarmBad(XN_ALARM_REPLACED_AT_CREATION, "buffer: flag 00020000 dropped", 5, "a");
  xnAlarmBad(XN_ALARM_REPLACED_AT_CREATION, "pipeline: made for quad lists", 2, "b");
  xnAlarmBad(XN_ALARM_REPLACED_AT_CREATION, "sampler: compare Never", 1, "c");
  b = text(1, &fired);
  CHECK(fired == 0 && strstr(b, "\"bad\": 0, \"of\": 0, \"known\": 8"), "known kinds are counted apart and do not fire");
  xnAlarmBad(XN_ALARM_REPLACED_AT_CREATION, "texture: flag 00020000 dropped", 1, "d");
  xnAlarmGet(XN_ALARM_REPLACED_AT_CREATION, &s);
  CHECK(s.bad == 1 && s.known == 8, "the same bit on a texture fires");
  xnAlarmResetForTest();
  CHECK(!xnAlarmPlant("query"), "nothing planted by default");
  xnAlarmPlantForTest("draw,query,create", 100);
  xnAlarmFrame(50, 99);
  CHECK(!xnAlarmPlant("query"), "not before its frame");
  xnAlarmFrame(51, 100);
  CHECK(xnAlarmPlant("query") && !xnAlarmPlant("query") && !xnAlarmPlant("quer") && !xnAlarmPlant("limit") && xnAlarmPlant("create"), "once for each name listed");
  xnAlarmPlantForTest(NULL, 0);
  CHECK(!xnAlarmPlant("draw"), "off again");
  printf("%s\n", fails ? "test_alarm FAILED" : "test_alarm OK");
  return fails != 0;
}
