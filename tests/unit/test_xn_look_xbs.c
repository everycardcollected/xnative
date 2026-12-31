// XNATIVE_LOOK_S_GRAPHICS (xn_look_xbs.h). The table of the places that ask "is this a Series S"; the built-in list of the Series S graphics preset
// (one place); what is refused; the rewriting of the armed call on a made-up copy of the game's code, with a write that fails; the lines for the log.
// CPU only: no game, no thunk. Not tested here: that the table's places are the game file's.
#include "xn_look_xbs.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

static int group_of(uint32_t site) { const int i = xnXbsRow(site); return i < 0 ? -1 : kXnXbsSites[i].group; }
static uint32_t answers(const XnXbs *x, uint32_t group) {   // how many places of a group answer Series S
  uint32_t n = 0;
  for (uint32_t i = 0; i < XN_XBS_SITES; i++) n += x->answer[i] && kXnXbsSites[i].group == group;
  return n;
}
static uint32_t rows_of(uint32_t group) {   // places of a group that can be answered: the calls
  uint32_t n = 0;
  for (uint32_t i = 0; i < XN_XBS_SITES; i++) n += kXnXbsSites[i].group == group && kXnXbsSites[i].how == XN_XBS_CALL;
  return n;
}
// a made-up copy of the game's code: the two functions and the five bytes at every place, nothing else
typedef struct { uint32_t rva, n; uint8_t b[XN_XBS_ASK_BYTES]; } Blob;
static Blob g_mem[XN_XBS_SITES + 2];
static uint32_t g_nmem, g_writes, g_fail_at;   // g_fail_at: the write with this number fails (from 1); 0: none
static Blob *blob(uint32_t rva, uint32_t n) {
  for (uint32_t i = 0; i < g_nmem; i++)
    if (rva >= g_mem[i].rva && rva + n <= g_mem[i].rva + g_mem[i].n) return &g_mem[i];
  return NULL;
}
static bool mem_read(void *ctx, uint32_t rva, void *dst, uint32_t n) {
  (void)ctx;
  const Blob *b = blob(rva, n);
  if (b) memcpy(dst, b->b + (rva - b->rva), n);
  return b != NULL;
}
static bool mem_write(void *ctx, uint32_t rva, const void *src, uint32_t n) {
  (void)ctx;
  Blob *b = blob(rva, n);
  if (!b || ++g_writes == g_fail_at) return false;
  memcpy(b->b + (rva - b->rva), src, n);
  return true;
}
static void mem_make(void) {
  g_nmem = g_writes = g_fail_at = 0;
  g_mem[g_nmem] = (Blob){XN_XBS_ASK, XN_XBS_ASK_BYTES, {0}}; memcpy(g_mem[g_nmem++].b, XN_XBS_ASK_CODE, XN_XBS_ASK_BYTES);
  g_mem[g_nmem] = (Blob){XN_XBS_PLAT, XN_XBS_PLAT_BYTES, {0}}; memcpy(g_mem[g_nmem++].b, XN_XBS_PLAT_CODE, XN_XBS_PLAT_BYTES);
  for (uint32_t i = 0; i < XN_XBS_SITES; i++) {
    if (blob(kXnXbsSites[i].site, 5)) continue;   // the platform number's own call lies inside that function
    g_mem[g_nmem] = (Blob){kXnXbsSites[i].site, 5, {0}};
    xnXbsSiteCode(&kXnXbsSites[i], g_mem[g_nmem++].b);
  }
}
static uint32_t rewritten(const XnXbs *x, int *others_whole) {   // places that hold "mov eax, 1" now; and is every place that should not, its old call
  uint32_t n = 0;
  *others_whole = 1;
  for (uint32_t i = 0; i < XN_XBS_SITES; i++) {
    uint8_t have[5], was[5];
    xnXbsSiteCode(&kXnXbsSites[i], was);
    if (!mem_read(NULL, kXnXbsSites[i].site, have, 5)) { *others_whole = 0; continue; }
    if (!memcmp(have, XN_XBS_SAYS_S, 5)) { n++; if (!x->answer[i]) *others_whole = 0; }
    else if (memcmp(have, was, 5) || x->answer[i]) *others_whole = 0;
  }
  return n;
}

int main(void) {
  static XnXbs x;
  char why[240], line[8192];
  const XnXbsIo io = {NULL, mem_read, mem_write};

  // 1. The table: in order, no place twice, every row whole. 70 places reach the question itself (68 calls, the platform number's among them, and 2 jumps);
  //    one more jump leads to a jump; who calls a jump has a row; the platform number has 20 callers.
  uint32_t calls = 0, jumps = 0, jump2 = 0, through = 0, plat = 0, inner = 0;
  for (uint32_t i = 0; i < XN_XBS_SITES; i++) {
    const XnXbsSite *s = &kXnXbsSites[i];
    if (i) CHECK(kXnXbsSites[i - 1].site < s->site);
    CHECK(s->group < XN_XBS_GROUPS && s->what && strlen(s->what) > 8 && s->how <= XN_XBS_INNER);
    const int t = xnXbsRow(s->target);
    if (s->target == XN_XBS_ASK) { calls += s->how != XN_XBS_JUMP; jumps += s->how == XN_XBS_JUMP; }
    else if (s->target == XN_XBS_PLAT) { plat++; CHECK(s->how == XN_XBS_CALL); }
    else {
      CHECK(t >= 0 && kXnXbsSites[t].how == XN_XBS_JUMP);                 // anything else a row points at is a jump of the table
      if (t >= 0) CHECK(kXnXbsSites[t].group == s->group);                // and the jump's row says the same group as its caller's
      if (s->how == XN_XBS_JUMP) jump2++; else through++;
    }
    inner += s->how == XN_XBS_INNER;
    if (s->how == XN_XBS_INNER) CHECK(s->site == XN_XBS_PLAT_SITE && s->target == XN_XBS_ASK && s->group == XN_XBS_PLATFORM);
    uint8_t code[5];
    int32_t rel;
    xnXbsSiteCode(s, code);
    memcpy(&rel, code + 1, 4);
    CHECK(code[0] == (s->how == XN_XBS_JUMP ? 0xe9 : 0xe8) && (uint32_t)((int64_t)s->site + 5 + rel) == s->target);
  }
  CHECK(calls == 68 && jumps == 2 && jump2 == 1 && through == 2 && plat == 20 && inner == 1 && calls + jumps + jump2 + through + plat == XN_XBS_SITES);
  CHECK(sizeof XN_XBS_ASK_CODE - 1 == XN_XBS_ASK_BYTES && sizeof XN_XBS_PLAT_CODE - 1 == XN_XBS_PLAT_BYTES && sizeof XN_XBS_SAYS_S - 1 == 5);
  CHECK(XN_XBS_PLAT_SITE == XN_XBS_PLAT + 4);   // sub rsp, 0x28, then the call
  CHECK(!memcmp(XN_XBS_SAYS_S, "\xb8\x01\x00\x00\x00", 5));                      // mov eax, 1: the question's "Series S" and the platform number's 1

  // 2. The places everybody knows sit in their groups.
  const uint32_t tun[4] = {0x1a42f13, 0x1a75ce5, 0x580f975, 0x5821af3};       // the four lookups of the tunables
  for (int i = 0; i < 4; i++) CHECK(group_of(tun[i]) == XN_XBS_TUNABLES);
  CHECK(group_of(XN_XBS_PLAT_SITE) == XN_XBS_PLATFORM);
  const uint32_t mem[6] = {0x75424, 0x1d488a5, 0x1e1cfb0, 0x2216bf4, 0x2479694, 0x5b5251f};   // the pools, the address space and the streaming pool that must stay
  for (int i = 0; i < 6; i++) CHECK(group_of(mem[i]) == XN_XBS_MEMORY);
  CHECK(group_of(0x7e9406) == XN_XBS_DISPLAY && group_of(0x28ef695) == XN_XBS_DISPLAY && group_of(0x247ad3e) == XN_XBS_DISPLAY);   // upscaler choice, render size factor, back buffers
  CHECK(group_of(0x231eb19) == XN_XBS_DISPLAY && kXnXbsSites[xnXbsRow(0x231eb19)].target == XN_XBS_PLAT);   // a caller of the platform number that asks the display for 4K
  CHECK(group_of(0x501acf4) == XN_XBS_ENDING && group_of(0x4ee01b4) == XN_XBS_LIMITS && group_of(0x554f7c4) == XN_XBS_LIMITS);   // the two list lengths that ask most

  // 3. The built-in list of XNATIVE_LOOK_S_GRAPHICS: ONE place, +0x5b56bcc, the call of the platform number after which the game writes its preset mark.
  //    It is a place that may answer, in the group of its own; 1 answers it and nothing else; 0 nothing; every other value is refused.
  CHECK(XN_XBS_GRAPHICS == 1 && kXnXbsGraphics[0] == 0x5b56bcc && XN_XBS_G_MOST == 1);
  for (uint32_t k = 0; k < XN_XBS_GRAPHICS; k++) {
    const int i = xnXbsRow(kXnXbsGraphics[k]);
    CHECK(i >= 0);
    if (i >= 0) CHECK(kXnXbsSites[i].how == XN_XBS_CALL && kXnXbsSites[i].group == XN_XBS_PRESET && !xnXbsRefused(&kXnXbsSites[i]));
    for (uint32_t j = 0; j < k; j++) CHECK(kXnXbsGraphics[j] != kXnXbsGraphics[k]);
  }
  CHECK(rows_of(XN_XBS_PRESET) == XN_XBS_GRAPHICS);   // the group is the list, and the list the group
  //    The place asks the PLATFORM NUMBER, not the question. What its rewritten call leaves in eax is what that function itself answers for a Series S: the
  //    function's jne (at 11, over "mov eax, 2") lands on its own "mov eax, 1" at 23, the very five bytes a rewritten call becomes.
  static const uint8_t plat_code[] = XN_XBS_PLAT_CODE;
  CHECK(kXnXbsSites[xnXbsRow(0x5b56bcc)].target == XN_XBS_PLAT && kXnXbsSites[xnXbsRow(0x5b56bcc)].how == XN_XBS_CALL);
  CHECK(plat_code[11] == 0x75 && 13 + plat_code[12] == 23 && !memcmp(plat_code + 23, XN_XBS_SAYS_S, 5));
  CHECK(!memcmp(plat_code + 13, "\xb8\x02\x00\x00\x00", 5) && plat_code[22] == 0xc3);   // without the switch the place hears 2, Series X: mov eax, 2; add rsp; ret
  CHECK(xnXbsPlan(&x, 1, why, sizeof why) == 0 && x.nanswer == XN_XBS_GRAPHICS && x.graphics == 1 && answers(&x, XN_XBS_PRESET) == 1);
  for (uint32_t k = 0; k < XN_XBS_GRAPHICS; k++) {
    const int i = xnXbsRow(kXnXbsGraphics[k]);
    CHECK(i >= 0 && x.answer[i] && x.graphic[i] == 1);
  }
  for (uint32_t i = 0, n = 0; i < XN_XBS_SITES; i++) { n += x.graphic[i] != 0; if (i + 1 == XN_XBS_SITES) CHECK(n == XN_XBS_GRAPHICS); }
  CHECK(xnXbsPlan(&x, 0, why, sizeof why) == 0 && !x.nanswer && !x.graphics);
  for (uint32_t g = XN_XBS_G_MOST + 1; g <= 33; g++) CHECK(xnXbsPlan(&x, g, why, sizeof why) != 0 && strstr(why, "XNATIVE_LOOK_S_GRAPHICS"));

  // 4. The numbers of the variables: anything but a whole number of the range is refused, so that the start ends instead of running with something else.
  uint32_t v = 9;
  CHECK(xnXbsNumber(NULL, 15, &v) == 0 && v == 0 && xnXbsNumber("", 15, &v) == 0 && v == 0 && xnXbsNumber("0", 15, &v) == 0 && v == 0);
  CHECK(xnXbsNumber("1", 31, &v) == 0 && v == 1 && xnXbsNumber("15", 15, &v) == 0 && v == 15 && xnXbsNumber("031", 31, &v) == 0 && v == 31);
  const char *const nonsense[] = {"16", "-1", "+1", " 1", "1 ", "1,2", "0x1", "all", "sun", "1.0", "99999999999999999999"};
  for (size_t i = 0; i < sizeof nonsense / sizeof *nonsense; i++)
    if (xnXbsNumber(nonsense[i], 15, &v) == 0) { printf("FAIL: \"%s\" was taken as the number %u\n", nonsense[i], v); fails++; }
  // XNATIVE_LOOK_S_GRAPHICS is 0 or 1.
  CHECK(xnXbsNumber("0", XN_XBS_G_MOST, &v) == 0 && v == 0 && xnXbsNumber("1", XN_XBS_G_MOST, &v) == 0 && v == 1);
  CHECK(xnXbsNumber("2", XN_XBS_G_MOST, &v) != 0 && xnXbsNumber("16", XN_XBS_G_MOST, &v) != 0 && xnXbsNumber("31", XN_XBS_G_MOST, &v) != 0 && xnXbsNumber("on", XN_XBS_G_MOST, &v) != 0);

  // 5. The rewriting, on a made-up copy of the game's code. Before: the code is what the table expects. After: exactly the armed places hold "mov eax, 1",
  //    every other place its old call, the two functions untouched. A place of the list that calls the platform number or a jump is rewritten like the rest.
  mem_make();
  CHECK(xnXbsCheck(&io) == 0);
  int whole = 0;
  uint32_t bad_at = 0;
  CHECK(xnXbsPlan(&x, 1, why, sizeof why) == 0);
  CHECK(xnXbsRewrite(&x, &io, &bad_at) == (int)XN_XBS_GRAPHICS && g_writes == XN_XBS_GRAPHICS);
  CHECK(rewritten(&x, &whole) == XN_XBS_GRAPHICS && whole);
  uint8_t fn[XN_XBS_ASK_BYTES];
  CHECK(mem_read(NULL, 0x5b56bcc, fn, 5) && !memcmp(fn, "\xb8\x01\x00\x00\x00", 5));   // the one place of the switch: mov eax, 1, the platform number's Series S
  CHECK(mem_read(NULL, XN_XBS_ASK, fn, XN_XBS_ASK_BYTES) && !memcmp(fn, XN_XBS_ASK_CODE, XN_XBS_ASK_BYTES));
  CHECK(mem_read(NULL, XN_XBS_PLAT, fn, XN_XBS_PLAT_BYTES) && !memcmp(fn, XN_XBS_PLAT_CODE, XN_XBS_PLAT_BYTES));
  CHECK(xnXbsCheck(&io) != 0);                                 // the check is for untouched code: it names the first rewritten place
  // A write that fails: nothing stays rewritten, the place is named, with the switch's one write and with a made-up plan of several places, where
  // the places written before the failing one must get their calls back.
  CHECK(xnXbsPlan(&x, 1, why, sizeof why) == 0);
  mem_make();
  g_fail_at = 1;
  bad_at = 0;
  CHECK(xnXbsRewrite(&x, &io, &bad_at) == -1 && bad_at == 0x5b56bcc);
  g_fail_at = 0;
  CHECK(xnXbsCheck(&io) == 0);
  x.nanswer = 0;
  for (uint32_t i = 0; i < XN_XBS_SITES; i++) x.nanswer += x.answer[i] = !xnXbsRefused(&kXnXbsSites[i]);
  CHECK(x.nanswer > 30);
  for (uint32_t at = 1; at <= x.nanswer; at += 3) {
    uint32_t want = 0;
    for (uint32_t i = 0, seen = 0; i < XN_XBS_SITES && !want; i++)
      if (x.answer[i] && ++seen == at) want = kXnXbsSites[i].site;   // places are written in the table's order
    mem_make();
    g_fail_at = at;
    bad_at = 0;
    CHECK(xnXbsRewrite(&x, &io, &bad_at) == -1 && want && bad_at == want);
    g_fail_at = 0;
    CHECK(xnXbsCheck(&io) == 0);                               // every call is back
  }
  // Code that is not the game file's: the first difference is named, and nothing would be armed.
  mem_make();
  blob(0x27cc8b7, 5)->b[1] ^= 1;
  CHECK(xnXbsCheck(&io) == 0x27cc8b7);
  mem_make();
  blob(XN_XBS_ASK, 1)->b[40] ^= 0x80;
  CHECK(xnXbsCheck(&io) == XN_XBS_ASK);
  mem_make();
  blob(XN_XBS_PLAT, 1)->b[13] = 0xb9;
  CHECK(xnXbsCheck(&io) == XN_XBS_PLAT);

  // 6. The lines. The start line names exactly the places that answer Series S, and no other; the line of XNATIVE_LOOK_S_GRAPHICS says in plain words
  //    what is on, then its place and what the game decides there.
  size_t n;
  for (uint32_t gr = 0; gr <= 1; gr++) {
      CHECK(xnXbsPlan(&x, gr, why, sizeof why) == 0);
      n = xnXbsStartLine(&x, line, sizeof line);
      CHECK(n == strlen(line) && n < sizeof line - 1);
      const char *stay = strstr(line, " | stay Series X:");
      CHECK(stay != NULL);
      for (uint32_t i = 0; i < XN_XBS_SITES && stay; i++) {
        char at[24];
        snprintf(at, sizeof at, " +0x%x", kXnXbsSites[i].site);
        const char *hit = strstr(line, at);
        const int named = hit && hit < stay && (hit[strlen(at)] == ' ' || !hit[strlen(at)]);
        if (named != (x.answer[i] != 0)) { printf("FAIL: value %u, place +0x%x: %s in the start line, answer %u\n", gr, kXnXbsSites[i].site, named ? "named" : "not named", x.answer[i]); fails++; }
      }
      snprintf(why, sizeof why, "XNATIVE_LOOK_S_GRAPHICS %u, %u places answer Series S", gr, x.nanswer);
      CHECK(!strncmp(line, why, strlen(why)));
      CHECK(strstr(stay, "of memory and pools") && strstr(stay, "of display and upscaler") && strstr(stay, "of console's name") && strstr(stay, "of limits other code may rely on"));
    }
  CHECK(xnXbsPlan(&x, 1, why, sizeof why) == 0);
  n = xnXbsGraphicsLine(&x, line, sizeof line);
  CHECK(n == strlen(line) && n < sizeof line - 1 && !strncmp(line, XN_XBS_G_WORDS, strlen(XN_XBS_G_WORDS)));
  CHECK(strstr(XN_XBS_G_WORDS, "the game's own Series S graphics preset inside Series X mode") != NULL);
  CHECK(strstr(XN_XBS_G_WORDS, "render size, memory, pools, display and upscaler stay Series X") != NULL);
  CHECK(strstr(XN_XBS_G_WORDS, "NOT the exact Series X picture") != NULL);
  CHECK(strstr(line, " | 1 place of the game answers Series S for it: +0x5b56bcc (") && strstr(line, "0xdeadbeef (S) or 0xbeefbabe (X)"));
  for (uint32_t k = 0; k < XN_XBS_GRAPHICS; k++) {
    char at[24];
    snprintf(at, sizeof at, " +0x%x", kXnXbsGraphics[k]);
    CHECK(strstr(line, at) != NULL);
  }
  printf("[LOOK_S_GRAPHICS] on: %s\n", line);
  CHECK(xnXbsGraphicsLine(&x, line, 40) == 39 && strlen(line) == 39);   // a short buffer ends the line early
  xnXbsStartLine(&x, line, sizeof line);
  CHECK(strstr(line, " | graphics preset: +0x5b56bcc | stay Series X:") != NULL);   // the start line has the place under its group's name
  printf("[LOOK_XBS] armed, NOT the exact picture: %s\n", line);
  CHECK(xnXbsStartLine(&x, line, 60) == 59 && strlen(line) == 59);   // a short buffer ends the line early

  uint32_t per[XN_XBS_GROUPS] = {0};
  for (uint32_t i = 0; i < XN_XBS_SITES; i++) per[kXnXbsSites[i].group]++;
  printf("rows by group:");
  for (uint32_t g = 0; g < XN_XBS_GROUPS; g++) printf(" %s %u%s", xnXbsGroupName(g), per[g], g + 1 < XN_XBS_GROUPS ? "," : "\n");
  printf("the list of XNATIVE_LOOK_S_GRAPHICS:");
  for (uint32_t k = 0; k < XN_XBS_GRAPHICS; k++) printf(" +0x%x%s", kXnXbsGraphics[k], k + 1 < XN_XBS_GRAPHICS ? "," : "\n");
  printf("%s xn_look_xbs: %u rows (%u calls and %u jumps reach the question, %u callers of the platform number, %u callers of jumps), %u place in the list of the "
         "Series S graphics preset\n",
         fails ? "FAIL" : "PASS", (unsigned)XN_XBS_SITES, calls, jumps + jump2, plat, through, (unsigned)XN_XBS_GRAPHICS);
  return fails != 0;
}
