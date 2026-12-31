// The rule of XNATIVE_FASTER_LOOKS (xn_looks.h). The flag gives each look switch a start value, a switch's own variable always wins, and the start
// line says where each value comes from. CPU only.
#include "xn_looks.h"
#include "xn_match.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

// A made-up environment, so that the rule is tested apart from the shell this runs in.
static struct { const char *name, *value; } g_env[8];
static char *env(const char *name) {
  for (size_t i = 0; i < sizeof g_env / sizeof *g_env; i++)
    if (g_env[i].name && !strcmp(g_env[i].name, name)) return (char *)(uintptr_t)g_env[i].value;
  return NULL;
}
static void env_set(const char *a, const char *av, const char *b, const char *bv, const char *c, const char *cv) {
  memset(g_env, 0, sizeof g_env);
  g_env[0].name = a; g_env[0].value = av; g_env[1].name = b; g_env[1].value = bv; g_env[2].name = c; g_env[2].value = cv;
}

// Four made-up switches: two that the flag turns on, one it has no value for yet, one whose usual value is not 0.
static const XnLook kT[] = {
    {"XNATIVE_T_MARKS", 0u, 2u, 3u, "marks"},
    {"XNATIVE_T_TURNS", 0u, 1u, 1u, "turns"},
    {"XNATIVE_T_LATER", 0u, 0u, 1u, "not yet"},
    {"XNATIVE_T_DETAIL", 100u, 50u, 100u, "detail"},
    {NULL, 0u, 0u, 0u, NULL}};
static const char *const kVar[4] = {"XNATIVE_T_MARKS", "XNATIVE_T_TURNS", "XNATIVE_T_LATER", "XNATIVE_T_DETAIL"};

static void starts(const uint32_t want[4], const int want_by[4], int line) {
  for (int i = 0; i < 4; i++) {
    int by = -1;
    const uint32_t v = xnLookStartIn(kT, kVar[i], env, &by);
    if (v != want[i] || by != want_by[i]) { printf("FAIL line %d: %s starts at %u by %d, not %u by %d\n", line, kVar[i], v, by, want[i], want_by[i]); fails++; }
  }
}
static void line_is(const char *want, int line) {
  char out[1024];
  const size_t n = xnLooksLine(kT, env, out, sizeof out);
  if (n != strlen(out) || strcmp(out, want)) { printf("FAIL line %d: the start line is\n  %s\nnot\n  %s\n", line, out, want); fails++; }
}
enum { U = XN_LOOK_BY_USUAL, F = XN_LOOK_BY_FLAG, O = XN_LOOK_BY_OWN };

int main(void) {
  // 1. Nothing set: every switch has its usual value, nothing is on.
  env_set(NULL, NULL, NULL, NULL, NULL, NULL);
  CHECK(!xnLooksFlagIn(env));
  starts((uint32_t[]){0, 0, 0, 100}, (int[]){U, U, U, U}, __LINE__);
  line_is("[FASTER_LOOKS] flag 0, 0 of 4 look switches on: T_MARKS 0 off | T_TURNS 0 off | T_LATER 0 off | T_DETAIL 100 off", __LINE__);

  // 2. The flag alone: each switch gets the flag's value. The one the flag has nothing for stays as usual, and the line says so.
  env_set("XNATIVE_FASTER_LOOKS", "1", NULL, NULL, NULL, NULL);
  CHECK(xnLooksFlagIn(env));
  starts((uint32_t[]){2, 1, 0, 50}, (int[]){F, F, F, F}, __LINE__);
  line_is("[FASTER_LOOKS] flag 1, 3 of 4 look switches on, NOT the exact picture: T_MARKS 2 on (flag) | T_TURNS 1 on (flag) | "
          "T_LATER 0 off (the flag gives nothing for it yet) | T_DETAIL 50 on (flag)", __LINE__);

  // 3. The flag on, one shortcut turned off by its own variable, another given another value: the own setting wins.
  env_set("XNATIVE_FASTER_LOOKS", "1", "XNATIVE_T_TURNS", "0", "XNATIVE_T_MARKS", "3");
  starts((uint32_t[]){3, 0, 0, 50}, (int[]){O, O, F, F}, __LINE__);
  line_is("[FASTER_LOOKS] flag 1, 2 of 4 look switches on, NOT the exact picture: T_MARKS 3 on (own setting, the flag gives 2) | "
          "T_TURNS 0 off (own setting, the flag gives 1) | T_LATER 0 off (the flag gives nothing for it yet) | T_DETAIL 50 on (flag)", __LINE__);

  // 4. The flag off, one shortcut turned on by its own variable, also the one the flag has nothing for.
  env_set("XNATIVE_T_MARKS", "1", "XNATIVE_T_LATER", "1", NULL, NULL);
  starts((uint32_t[]){1, 0, 1, 100}, (int[]){O, U, O, U}, __LINE__);
  line_is("[FASTER_LOOKS] flag 0, 2 of 4 look switches on, NOT the exact picture: T_MARKS 1 on (own setting) | T_TURNS 0 off | "
          "T_LATER 1 on (own setting) | T_DETAIL 100 off", __LINE__);

  // 5. An own setting equal to the flag's value is still an own setting, and the usual value given by hand under the flag turns the switch off.
  env_set("XNATIVE_FASTER_LOOKS", "1", "XNATIVE_T_MARKS", "2", "XNATIVE_T_DETAIL", "100");
  starts((uint32_t[]){2, 1, 0, 100}, (int[]){O, F, F, O}, __LINE__);
  line_is("[FASTER_LOOKS] flag 1, 2 of 4 look switches on, NOT the exact picture: T_MARKS 2 on (own setting) | T_TURNS 1 on (flag) | "
          "T_LATER 0 off (the flag gives nothing for it yet) | T_DETAIL 100 off (own setting, the flag gives 50)", __LINE__);

  // 6. The flag's own values: 0, empty and words are off, any number above 0 is on. An empty own variable counts as not set.
  const struct { const char *text; int on; } flags[] = {{"0", 0}, {"", 0}, {"no", 0}, {"-1", 0}, {"1", 1}, {"2", 1}};
  for (size_t i = 0; i < sizeof flags / sizeof *flags; i++) {
    env_set("XNATIVE_FASTER_LOOKS", flags[i].text, "XNATIVE_T_TURNS", "", NULL, NULL);
    int by = -1;
    CHECK(xnLooksFlagIn(env) == flags[i].on);
    CHECK(xnLookStartIn(kT, "XNATIVE_T_TURNS", env, &by) == (uint32_t)flags[i].on && by == (flags[i].on ? F : U));
  }

  // 7. Own values outside the range are brought into it; a switch without a row stays off, whatever is set.
  env_set("XNATIVE_T_MARKS", "9", "XNATIVE_T_TURNS", "-4", "XNATIVE_T_NOBODY", "1");
  starts((uint32_t[]){3, 0, 0, 100}, (int[]){O, O, U, U}, __LINE__);
  int by = -1;
  CHECK(xnLookStartIn(kT, "XNATIVE_T_NOBODY", env, &by) == 0u && by == XN_LOOK_BY_NOBODY);
  env_set("XNATIVE_FASTER_LOOKS", "1", "XNATIVE_T_NOBODY", "1", NULL, NULL);
  CHECK(xnLookStartIn(kT, "XNATIVE_T_NOBODY", env, &by) == 0u && by == XN_LOOK_BY_NOBODY);

  // 8. The two flags are apart: the match mode sets no look switch, and this flag sets nothing of the match mode.
  env_set("XNATIVE_MATCH_WINMAC", "1", NULL, NULL, NULL, NULL);
  starts((uint32_t[]){0, 0, 0, 100}, (int[]){U, U, U, U}, __LINE__);
  unsetenv("XNATIVE_MATCH_WINMAC"); unsetenv("XNATIVE_T_SWITCH");
  setenv("XNATIVE_FASTER_LOOKS", "1", 1);
  CHECK(xnLooksFlagIn(getenv) && !xnMatchWinMac() && xnMatchStart("XNATIVE_T_SWITCH", 1u, 0u, 1u) == 0u);
  setenv("XNATIVE_MATCH_WINMAC", "1", 1);
  CHECK(xnLooksFlagIn(getenv) && xnMatchWinMac() && xnMatchStart("XNATIVE_T_SWITCH", 1u, 0u, 1u) == 1u);   // both on together

  // 9. A short buffer ends the line early, with its end mark, and an empty table has a line too.
  char small[40];
  env_set("XNATIVE_FASTER_LOOKS", "1", NULL, NULL, NULL, NULL);
  CHECK(xnLooksLine(kT, env, small, sizeof small) == sizeof small - 1 && strlen(small) == sizeof small - 1 && !strncmp(small, "[FASTER_LOOKS] flag 1, 3 of 4", 29));
  static const XnLook none[] = {{NULL, 0u, 0u, 0u, NULL}};
  char out[256];
  xnLooksLine(none, env, out, sizeof out);
  CHECK(!strcmp(out, "[FASTER_LOOKS] flag 1, 0 of 0 look switches on"));

  // 10. The real table: well-formed rows, names --env can know, and with nothing set every switch of the build has its usual value.
  unsetenv("XNATIVE_FASTER_LOOKS"); unsetenv("XNATIVE_MATCH_WINMAC");
  uint32_t rows = 0;
  for (const XnLook *l = kXnLooks; l->var; l++, rows++) {
    CHECK(!strncmp(l->var, "XNATIVE_", 8) && l->var[8] && strspn(l->var, "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_") == strlen(l->var));
    CHECK(l->usual <= l->most && l->flag <= l->most && l->loses && *l->loses);
    CHECK(xnLookFind(kXnLooks, l->var) == l);   // no name twice
    unsetenv(l->var);
    CHECK(xnLookStart(l->var) == l->usual);
    setenv("XNATIVE_FASTER_LOOKS", "1", 1);
    CHECK(xnLookStart(l->var) == l->flag);
    setenv(l->var, "0", 1);
    CHECK(xnLookStart(l->var) == 0u);
    unsetenv(l->var); unsetenv("XNATIVE_FASTER_LOOKS");
  }
  char real[2048];
  xnLooksLine(kXnLooks, getenv, real, sizeof real);
  printf("%s\n", real);
  printf("%s xn_looks: the flag's rule on 4 made-up switches, %u in the build's table\n", fails ? "FAIL" : "PASS", rows);
  return fails != 0;
}
