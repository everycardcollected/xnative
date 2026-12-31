// Descriptors that name none of our textures because their words do not fit (src/gfx/xn_tm_game.c on the real
// owner; the stand-ins are those of test_tm_safe.c). Each kind is planted once, beside what must not count. That the scan finds them in the
// heaps: test_xn_tm_free.c. tests/unit/tm_words_mutants.py plants the faults.
#define main safe_main
#include "test_tm_safe.c"
#undef main

static char line[512], printed[8192];
static void line_is(const char *want) {
  CHECK(xnTmGameWords(g, "[TM_WORDS]", line, sizeof line) && strstr(line, want), "\"%s\" is not in \"%s\"", want, line);
}
#define IMAGE(row, gen, not) {XN_DESC_IMAGE_W0, 56u << 20 | 3u << 30, 63u | 255u << 14, 9u << 28 | 2u << 12 | 5u << 16, row, gen, not, 0}
static const uint32_t good[8] = IMAGE(7, 3, ~7u), null[8] = IMAGE(0, 0, ~0u), damaged[8] = IMAGE(7, 3, ~6u), far[8] = IMAGE(0xffffffu, 3, ~0xffffffu), ended[8] = IMAGE(8, 3, ~8u),
                      buffer[8] = {0x54230100u, 1, 64, 3u << 28, 1, 2, 3, 4}, zero[8],
                      foreign[8] = {0x12345678u, 0x9au | 56u << 20 | 3u << 30, 63u | 255u << 14, 9u << 28 | 2u << 12 | 5u << 16};

int main(void) {
  alarm(100);
  GfxDevice *dev = calloc(1, sizeof *dev);
  unsetenv("XNATIVE_MEMGATE");
  begin("off");
  o->device(g, dev); o->name(g, damaged, 1);
  CHECK(!scan_odd && !xnTmGameWords(g, "[TM_WORDS]", line, sizeof line), "on without XNATIVE_MEMGATE");
  end();

  setenv("XNATIVE_MEMGATE", "1", 1);
  begin("words");
  o->device(g, dev);
  CHECK(scan_odd, "the scans do not look");
  FILE *err = tmpfile(); fflush(stderr); const int real_err = dup(2); dup2(fileno(err), 2);
  make();
  o->row(g, 7, 3, tex_id);
  o->name(g, good, 1); o->name(g, null, 1); o->name(g, buffer, 1); o->name(g, zero, 1);
  {
    const XnTmFreeDesc d = {.row = 7, .gen = 3, .w3 = good[3], .va = 0x1000};
    uint32_t id = 0, mips;
    scan_resolve(g, &d, 1, &id, &mips);
    CHECK(id == tex_id, "the good descriptor names %u, not the texture", id);
  }
  line_is(" MEM-26=0 looked=4; written+lying: foreign=0+0 damaged=0+0 lost=0+0 stale=0+0");
  o->name(g, damaged, 1); o->name(g, far, 1);
  line_is(" MEM-26=2 looked=6; written+lying: foreign=0+0 damaged=2+0 lost=0+0 stale=0+0");
  o->name(g, foreign, 1); o->name(g, foreign, 1);
  line_is(" MEM-26=4 looked=8; written+lying: foreign=2+0 damaged=2+0 lost=0+0 stale=0+0");
  o->row(g, 7, 4, 0);   // the row goes to the view of a surface, the texture lives on
  o->name(g, good, 1);
  line_is(" MEM-26=5 looked=9; written+lying: foreign=2+0 damaged=2+0 lost=1+0 stale=0+0");
  scan_odd(g, 0, NULL); scan_odd(g, 0x2000, damaged);   // a scan that is given up
  for (int k = 0; k < 2; k++) {   // the same found by the scans: each scan counts anew
    scan_odd(g, 0, NULL);
    const XnTmFreeDesc d = {.row = 7, .gen = 3, .w3 = good[3], .va = 0x1000};
    uint32_t id = 1, mips;
    scan_resolve(g, &d, 1, &id, &mips);
    CHECK(!id, "the lost descriptor names something");
    scan_odd(g, 0x2000, damaged);
    scan_after(g);
    line_is(" MEM-26=7 looked=9; written+lying: foreign=2+0 damaged=2+1 lost=1+1 stale=0+0");
  }
  o->row(g, 7, 5, 0);   // changed hands again: nobody knows any more whose it was
  o->name(g, good, 1);
  line_is(" lost=1+1 stale=1+0");
  o->row(g, 8, 3, tex_id); o->row(g, 8, 4, 0); o->give(g, tex_id);   // the texture has ended: the game may leave its descriptors
  o->name(g, ended, 1);
  line_is(" MEM-26=7 looked=11; written+lying: foreign=2+0 damaged=2+1 lost=1+1 stale=2+0");
  fflush(stderr); dup2(real_err, 2); close(real_err);
  rewind(err); printed[fread(printed, 1, sizeof printed - 1, err)] = 0; fclose(err);
  int lines = 0;
  for (const char *p = printed; (p = strstr(p, "descriptor_words MEM-26")); p++) lines++;
  CHECK(lines == 4, "%d lines, not one for each descriptor:\n%s", lines, printed);
  CHECK(strstr(printed, "va=9a1234567800 size=256x256 hw_format=56 type=9 levels=2..5"), "the foreign one:\n%s", printed);
  CHECK(strstr(printed, "va=1080000000 size=256x256 format=28 ") && strstr(printed, "row=7 gen=3: its view row"), "the lost one:\n%s", printed);
  end();
  free(dev);
  printf("test_tm_words: %d failed\n", fails);
  return fails != 0;
}
