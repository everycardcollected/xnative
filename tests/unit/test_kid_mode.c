// Include src/app/kid_mode.c so the test can plant faults and count allocations.
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
static long g_allocs;
static unsigned g_kid_neg;
static void *cnt_malloc(size_t n) { g_allocs++; return malloc(n); }
static void *cnt_calloc(size_t a, size_t b) { g_allocs++; return calloc(a, b); }
static void *cnt_realloc(void *p, size_t n) { g_allocs++; return realloc(p, n); }
#define malloc cnt_malloc
#define calloc cnt_calloc
#define realloc cnt_realloc
#define KID_TEST_NEG g_kid_neg
#include "../../src/app/kid_mode.c"
#undef malloc
#undef calloc
#undef realloc

#include <dirent.h>
#include <math.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int g_fail, g_checks;
#define CHECK(c)                                                                                                   \
  do {                                                                                                             \
    g_checks++;                                                                                                    \
    if (!(c)) {                                                                                                    \
      g_fail++;                                                                                                    \
      fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);                                                 \
    }                                                                                                              \
  } while (0)
#define CHECKF(c, ...)                                                                                             \
  do {                                                                                                             \
    g_checks++;                                                                                                    \
    if (!(c)) {                                                                                                    \
      g_fail++;                                                                                                    \
      fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #c);                                                 \
      fprintf(stderr, __VA_ARGS__);                                                                                \
      fputc('\n', stderr);                                                                                         \
    }                                                                                                              \
  } while (0)

// Helpers

typedef struct {
  int n;
  char lines[64][640];
} LogCap;
static void cap_log(void *ctx, const char *line) {
  LogCap *c = ctx;
  if (c->n < 64) snprintf(c->lines[c->n], sizeof c->lines[0], "%s", line);
  c->n++;
}
static int log_count(const LogCap *c, const char *needle) {
  int m = 0;
  for (int i = 0; i < c->n && i < 64; i++) m += strstr(c->lines[i], needle) != NULL;
  return m;
}

static char g_tmp[256];
static void tmp_init(void) {
  snprintf(g_tmp, sizeof g_tmp, "/tmp/kidmode_test.XXXXXX");
  if (!mkdtemp(g_tmp)) {
    perror("mkdtemp");
    exit(2);
  }
}
static void rm_tree(const char *dir) {
  DIR *d = opendir(dir);
  if (!d) return;
  struct dirent *e;
  char p[1024];
  while ((e = readdir(d))) {
    if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
    snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
    struct stat st;
    if (!lstat(p, &st) && S_ISDIR(st.st_mode)) rm_tree(p);
    else unlink(p);
  }
  closedir(d);
  rmdir(dir);
}
static void write_file(const char *path, const void *p, size_t n) {
  FILE *f = fopen(path, "wb");
  if (!f || fwrite(p, 1, n, f) != n) {
    perror(path);
    exit(2);
  }
  fclose(f);
}

static KidConfig base_cfg(LogCap *lc) {
  KidConfig c;
  kid_config_init(&c);
  c.words_path = "";  // hermetic: never read the user's real word file
  if (lc) {
    c.log = cap_log;
    c.log_ctx = lc;
  }
  return c;
}

static char *mask_dup(const KidMode *k, const char *in, size_t *masked) {
  size_t n = strlen(in);
  char *b = malloc(n + 1);
  memcpy(b, in, n + 1);
  size_t m = kid_mode_mask_utf8_inplace(k, b, n);
  if (masked) *masked = m;
  return b;
}
static int mask_eq(const KidMode *k, const char *in, const char *want) {
  char *o = mask_dup(k, in, NULL);
  int ok = !strcmp(o, want);
  if (!ok) fprintf(stderr, "  mask(\"%s\") = \"%s\", want \"%s\"\n", in, o, want);
  free(o);
  return ok;
}

// Strict UTF-8 validator (no overlongs, no surrogates, max U+10FFFF).
static int utf8_valid(const uint8_t *s, size_t n) {
  for (size_t i = 0; i < n;) {
    uint8_t c = s[i];
    if (c < 0x80) {
      i++;
      continue;
    }
    size_t L;
    uint32_t cp, min;
    if (c >= 0xC2 && c <= 0xDF) L = 2, cp = c & 0x1F, min = 0x80;
    else if (c >= 0xE0 && c <= 0xEF) L = 3, cp = c & 0x0F, min = 0x800;
    else if (c >= 0xF0 && c <= 0xF4) L = 4, cp = c & 0x07, min = 0x10000;
    else return 0;
    if (i + L > n) return 0;
    for (size_t k = 1; k < L; k++) {
      if ((s[i + k] & 0xC0) != 0x80) return 0;
      cp = cp << 6 | (s[i + k] & 0x3F);
    }
    if (cp < min || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) return 0;
    i += L;
  }
  return 1;
}

// audio_bleeps.bin builder
typedef struct {
  uint64_t key;
  uint32_t first;
  uint16_t n, flags;
} BinEnt;
static size_t put32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)v, p[1] = (uint8_t)(v >> 8), p[2] = (uint8_t)(v >> 16), p[3] = (uint8_t)(v >> 24);
  return 4;
}
static size_t build_bin(uint8_t *out, const BinEnt *e, uint32_t ne, const uint32_t (*w)[2], uint32_t nw) {
  size_t o = 0;
  memcpy(out, "XNKB", 4), o = 4;
  o += put32(out + o, 1);
  o += put32(out + o, ne);
  o += put32(out + o, nw);
  o += put32(out + o, 0), o += put32(out + o, 0);
  for (uint32_t i = 0; i < ne; i++) {
    o += put32(out + o, (uint32_t)e[i].key);
    o += put32(out + o, (uint32_t)(e[i].key >> 32));
    o += put32(out + o, e[i].first);
    out[o++] = (uint8_t)e[i].n, out[o++] = (uint8_t)(e[i].n >> 8);
    out[o++] = (uint8_t)e[i].flags, out[o++] = (uint8_t)(e[i].flags >> 8);
  }
  for (uint32_t i = 0; i < nw; i++) o += put32(out + o, w[i][0]), o += put32(out + o, w[i][1]);
  return o;
}

static const uint8_t PKT_A[8] = {1, 2, 3, 4, 5, 6, 7, 8};
static const uint8_t PKT_B[8] = {9, 9, 9, 9, 9, 9, 9, 9};

// Creates a KidMode with a single A1 entry for (codec 'O', ch, rate, PKT_A) holding the given windows.
static KidMode *mk_a1(LogCap *lc, int audio, uint32_t pad, uint32_t ch, uint32_t rate, const uint32_t (*w)[2],
                      uint32_t nw, uint16_t flags) {
  uint8_t bin[1024];
  BinEnt e = {kid_clip_key('O', ch, rate, PKT_A, sizeof PKT_A), 0, (uint16_t)nw, flags};
  size_t n = build_bin(bin, &e, 1, w, nw);
  char path[512];
  snprintf(path, sizeof path, "%s/a1.bin", g_tmp);
  write_file(path, bin, n);
  KidConfig c = base_cfg(lc);
  c.audio = audio;
  c.pad_ms = pad;
  c.bleeps_path = path;
  return kid_mode_create(&c);
}

// T1 vectors

static void t1_vectors(const char *path) {
  FILE *f = fopen(path, "r");
  CHECKF(f != NULL, "cannot open %s", path);
  if (!f) return;
  KidConfig c = base_cfg(NULL);
  KidMode *k = kid_mode_create(&c);
  char line[2048];
  int n = 0, pass = 0;
  while (fgets(line, sizeof line, f)) {
    size_t L = strlen(line);
    while (L && (line[L - 1] == '\n' || line[L - 1] == '\r')) line[--L] = 0;
    if (!L || line[0] == '#') continue;
    char *tab = strchr(line, '\t');
    CHECKF(tab != NULL, "vector without tab: %s", line);
    if (!tab) continue;
    *tab = 0;
    const char *in = line, *want = tab + 1;
    size_t n_in = strlen(in);
    char *buf = malloc(n_in ? n_in : 1);  // exact size: ASan catches any OOB access
    memcpy(buf, in, n_in);
    kid_mode_mask_utf8_inplace(k, buf, n_in);
    int ok = strlen(want) == n_in && !memcmp(buf, want, n_in);
    if (!ok) fprintf(stderr, "  T1 vector %d: \"%s\" -> \"%.*s\", want \"%s\"\n", n + 1, in, (int)n_in, buf, want);
    pass += ok;
    n++;
    free(buf);
  }
  fclose(f);
  kid_mode_destroy(k);
  CHECKF(n >= 60, "only %d vectors", n);
  CHECKF(pass == n, "%d/%d vectors pass", pass, n);
  printf("T1  vectors: %d/%d pass\n", pass, n);
}

// T2-T7 text

static void t2_markup(void) {
  KidConfig c = base_cfg(NULL);
  KidMode *k = kid_mode_create(&c);
  CHECK(mask_eq(k, "~z~Fuck off~s~", "~z~F*** off~s~"));
  CHECK(mask_eq(k, "~HC_0x00ff00ff~Bob:~s~ shit", "~HC_0x00ff00ff~Bob:~s~ s***"));
  CHECK(mask_eq(k, "<FONT FACE=\"$font7\">fuck</FONT>", "<FONT FACE=\"$font7\">f***</FONT>"));
  CHECK(mask_eq(k, "~fo|$font7~bitch~fo~", "~fo|$font7~b****~fo~"));
  CHECK(mask_eq(k, "&amp;shit&lt;", "&amp;s***&lt;"));
  CHECK(mask_eq(k, "<FUCK>shit</FUCK>", "<FUCK>s***</FUCK>"));  // tag names are markup
  CHECK(mask_eq(k, "~shit~ shit", "~shit~ s***"));              // a ~...~ span is markup even if it spells a word
  CHECK(mask_eq(k, "$shit shit", "$shit s***"));
  CHECK(mask_eq(k, "&shit; shit", "&shit; s***"));
  // A ~ span longer than 64 B is text.
  char longspan[128];
  snprintf(longspan, sizeof longspan, "~%s~", "fuck_aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa");
  char *o = mask_dup(k, longspan, NULL);
  CHECK(!strncmp(o, "~f***_", 6));
  free(o);
  // Style 1 masks the first letter too.
  c.mask_style = 1;
  KidMode *k1 = kid_mode_create(&c);
  CHECK(mask_eq(k1, "~z~Fuck off~s~", "~z~**** off~s~"));
  CHECK(mask_eq(k1, "fück", "*****"));
  kid_mode_destroy(k1);
  kid_mode_destroy(k);
  printf("T2  markup\n");
}

static void t3_allow(void) {
  KidConfig c = base_cfg(NULL);
  KidMode *k = kid_mode_create(&c);
  const char *keep[] = {"assistant", "class",   "scunthorpe", "Scunthorpe", "cocktail", "shiitake", "shitake",
                        "dickens",   "Hancock", "bassist",    "cumulative", "cockpit",  "assassin", "passage",
                        "analysis",  "Essex",   "spicy",      "spices",     "tardy",    "niggling", "classic"};
  for (size_t i = 0; i < sizeof keep / sizeof keep[0]; i++) {
    size_t m;
    char *o = mask_dup(k, keep[i], &m);
    CHECKF(m == 0 && !strcmp(o, keep[i]), "%s -> %s", keep[i], o);
    free(o);
  }
  kid_mode_destroy(k);
  printf("T3  allow-list\n");
}

static void t4_inflections(void) {
  KidConfig c = base_cfg(NULL);
  KidMode *k = kid_mode_create(&c);
  size_t m;
  char *o = mask_dup(k, "fucking fucked fuckers shitty bitches dickheads motherfucking", &m);
  CHECK(m == 7);
  CHECK(!strcmp(o, "f****** f***** f****** s***** b****** d******** m************"));
  free(o);
  CHECK(mask_eq(k, "FUCK Fuck fuckin'", "F*** F*** f*****'"));
  CHECK(mask_eq(k, "bitchier shittiest cocks sluts whored", "b******* s******** c**** s**** w*****"));
  kid_mode_destroy(k);
  printf("T4  inflections\n");
}

static void t5_utf8(void) {
  KidConfig c = base_cfg(NULL);
  KidMode *k = kid_mode_create(&c);
  const char *valid[] = {"fück", "Ça va merde", "💩 shit", "日本語のテキスト fuck 中文", "FÜCKING Ünïcödé",
                         "ﬀuck fuck", "\xF0\x9F\x98\x80shit\xE2\x80\x99s"};
  for (size_t i = 0; i < sizeof valid / sizeof valid[0]; i++) {
    size_t n = strlen(valid[i]);
    char *b = malloc(n);
    memcpy(b, valid[i], n);
    kid_mode_mask_utf8_inplace(k, b, n);
    CHECKF(utf8_valid((const uint8_t *)b, n), "invalid output for vector %zu", i);
    free(b);
  }
  CHECK(mask_eq(k, "fück", "f****"));
  CHECK(mask_eq(k, "💩 shit", "💩 s***"));
  // Truncated sequences at the end of the buffer (exact-size heap buffers: ASan catches any over-read).
  struct {
    const char *in;
    size_t n;
    const char *want;
  } trunc[] = {
      {"fuck\xC3", 5, "f****"},          // truncated letter inside a masked word: masked to ASCII
      {"fuck \xC3", 6, "f*** \xC3"},      // lone truncated byte stays (input was invalid there)
      {"shit \xF0\x9F", 7, "s*** \xF0\x9F"},
      {"sh\xE2\x80", 4, "sh\xE2\x80"},
      {"\xC3", 1, "\xC3"},
  };
  for (size_t i = 0; i < sizeof trunc / sizeof trunc[0]; i++) {
    char *b = malloc(trunc[i].n);
    memcpy(b, trunc[i].in, trunc[i].n);
    kid_mode_mask_utf8_inplace(k, b, trunc[i].n);
    CHECKF(!memcmp(b, trunc[i].want, trunc[i].n), "truncated vector %zu", i);
    // Everything before the trailing invalid tail is valid UTF-8.
    size_t vn = trunc[i].n;
    while (vn && ((uint8_t)b[vn - 1] >= 0x80)) vn--;
    CHECK(utf8_valid((const uint8_t *)b, vn));
    free(b);
  }
  // Random bytes: valid input stays valid; any input keeps its length and only gains '*'.
  srand(7);
  for (int it = 0; it < 3000; it++) {
    uint8_t in[96], b[96];
    size_t n = (size_t)(rand() % 96);
    for (size_t i = 0; i < n; i++) {
      int r = rand() % 10;
      static const char frag[] = "fuckshit ~<>&;$'abc@01345ah";  // Leet bytes too
      in[i] = r < 6 ? (uint8_t)frag[rand() % (int)(sizeof frag - 1)] : (uint8_t)(0x80 + rand() % 0x80);
      if (r == 9) in[i] = (uint8_t)(0xC2 + rand() % 0x30);
    }
    memcpy(b, in, n);
    uint8_t *heap = malloc(n ? n : 1);
    memcpy(heap, in, n);
    kid_mode_mask_utf8_inplace(k, (char *)heap, n);
    int okdiff = 1;
    for (size_t i = 0; i < n; i++)
      if (heap[i] != in[i] && heap[i] != '*') okdiff = 0;
    CHECK(okdiff);
    if (utf8_valid(in, n)) CHECK(utf8_valid(heap, n));
    free(heap);
  }
  kid_mode_destroy(k);
  printf("T5  UTF-8\n");
}

static void t6_edges(void) {
  KidConfig c = base_cfg(NULL);
  KidMode *k = kid_mode_create(&c);
  CHECK(kid_mode_mask_utf8_inplace(k, NULL, 0) == 0);
  char one = 'f';
  CHECK(kid_mode_mask_utf8_inplace(k, &one, 0) == 0 && one == 'f');
  CHECK(kid_mode_mask_utf8_inplace(k, &one, 1) == 0 && one == 'f');
  CHECK(kid_mode_mask_utf8_inplace(NULL, &one, 1) == 0);
  CHECK(mask_eq(k, "~", "~"));
  CHECK(mask_eq(k, "~~", "~~"));
  CHECK(mask_eq(k, "<", "<"));
  CHECK(mask_eq(k, "&", "&"));
  CHECK(mask_eq(k, "$", "$"));
  CHECK(mask_eq(k, "'", "'"));
  CHECK(mask_eq(k, "<fuck", "<f***"));
  CHECK(mask_eq(k, "fuck~", "f***~"));
  CHECK(mask_eq(k, "&fuck", "&f***"));
  CHECK(mask_eq(k, "&#12345678901;fuck", "&#12345678901;f***"));
  // 48-byte words are classified, 49-byte words are skipped.
  char w48[64], w49[64];
  memset(w48, 'a', 48), memcpy(w48, "fuck", 4), w48[48] = 0;
  memset(w49, 'a', 49), memcpy(w49, "fuck", 4), w49[49] = 0;
  char *o = mask_dup(k, w48, NULL);
  CHECK(o[0] == 'f' && o[1] == '*' && o[47] == '*');
  free(o);
  CHECK(mask_eq(k, w49, w49));
  // Canary after n stays untouched (non-NUL-terminated input).
  char cbuf[16] = "fuck";
  cbuf[4] = 'X';
  cbuf[5] = 'k';
  CHECK(kid_mode_mask_utf8_inplace(k, cbuf, 4) == 1);
  CHECK(!memcmp(cbuf, "f***Xk", 6));
  char t2[8] = {'<', 'a', 'b', '>', 'f', 'u', 'c', 'k'};  // markup cannot end past n
  CHECK(kid_mode_mask_utf8_inplace(k, t2, 3) == 0 && !memcmp(t2, "<ab>fuck", 8));
  // 10 KB string.
  size_t big = 10 * 1024;
  char *b = malloc(big + 1);
  static const char *frag[] = {"fuck ", "~z~", "hello ", "<b>", "shit ", "class ", "fück ", "&amp;", "x"};
  size_t o2 = 0;
  for (unsigned i = 0; o2 < big; i++) {
    const char *f = frag[i % 9];
    size_t fl = strlen(f);
    if (o2 + fl > big) fl = big - o2;
    memcpy(b + o2, f, fl);
    o2 += fl;
  }
  b[big] = (char)0xA5;
  size_t m = kid_mode_mask_utf8_inplace(k, b, big);
  CHECK(m > 100 && (uint8_t)b[big] == 0xA5);
  free(b);
  kid_mode_destroy(k);
  printf("T6  edges\n");
}

static void t7_user_file(void) {
  char path[512];
  snprintf(path, sizeof path, "%s/words.txt", g_tmp);
  {  // !fuck wins; user exact and prefix entries; inflections of user words
    const char *txt = "# comment\n\n!fuck\ndarn\nfrick*\n  heck  \r\n";
    write_file(path, txt, strlen(txt));
    LogCap lc = {0};
    KidConfig c = base_cfg(&lc);
    c.words_path = path;
    KidMode *k = kid_mode_create(&c);
    CHECK(mask_eq(k, "fuck", "fuck"));
    CHECK(mask_eq(k, "shit darn darned fricking heck", "s*** d*** d***** f******* h***"));
    CHECK(mask_eq(k, "damn", "d***"));  // the strict tier is a default
    CHECK(log_count(&lc, "bad line") == 0);
    kid_mode_destroy(k);
  }
  {  // @no-defaults + @strict
    const char *txt = "@no-defaults\n@strict\ndarn\n";
    write_file(path, txt, strlen(txt));
    KidConfig c = base_cfg(NULL);
    c.words_path = path;
    KidMode *k = kid_mode_create(&c);
    CHECK(mask_eq(k, "fuck shit darn damn hell bloody", "fuck shit d*** d*** h*** b*****"));
    CHECK(mask_eq(k, "cocky", "cocky"));
    kid_mode_destroy(k);
  }
  {  // @relaxed drops only the strict tier; @no-defaults alone drops it too
    const char *txt = "@relaxed\n";
    write_file(path, txt, strlen(txt));
    LogCap lc = {0};
    KidConfig c = base_cfg(&lc);
    c.words_path = path;
    KidMode *k = kid_mode_create(&c);
    CHECK(mask_eq(k, "fuck damn hell crap bloody sh1t ass", "f*** damn hell crap bloody s*** a**"));
    CHECK(log_count(&lc, ", relaxed") == 1 && log_count(&lc, "bad line") == 0);
    kid_mode_destroy(k);
    txt = "@no-defaults\nheck\n";
    write_file(path, txt, strlen(txt));
    c = base_cfg(NULL);
    c.words_path = path;
    k = kid_mode_create(&c);
    CHECK(mask_eq(k, "fuck damn heck", "fuck damn h***"));
    kid_mode_destroy(k);
  }
  {  // no user file: strict tier, ass family, infix and leet are on
    KidConfig c = base_cfg(NULL);
    KidMode *k = kid_mode_create(&c);
    CHECK(mask_eq(k, "damn hell crap ass absofuckinglutely $hit a$$ $font7", "d*** h*** c*** a** a**************** $*** a** $font7"));
    CHECK(mask_eq(k, "hello shell assess cumin class Phuket", "hello shell assess cumin class Phuket"));
    kid_mode_destroy(k);
  }
  {  // @strict keeps the defaults
    const char *txt = "@strict\n";
    write_file(path, txt, strlen(txt));
    KidConfig c = base_cfg(NULL);
    c.words_path = path;
    KidMode *k = kid_mode_create(&c);
    CHECK(mask_eq(k, "fuck damn hello crappy", "f*** d*** hello c*****"));
    kid_mode_destroy(k);
  }
  {  // malformed lines: at most 10 logged, good lines still load
    char txt[8192];
    size_t o = 0;
    for (int i = 0; i < 15; i++) o += (size_t)snprintf(txt + o, sizeof txt - o, "bad word %d\n", i);
    o += (size_t)snprintf(txt + o, sizeof txt - o, "@bogus\n!\n*\nx1y\nok\n");
    memset(txt + o, 'a', 700), o += 700, txt[o++] = '\n';  // over-long line
    o += (size_t)snprintf(txt + o, sizeof txt - o, "zonk\n");
    write_file(path, txt, o);
    LogCap lc = {0};
    KidConfig c = base_cfg(&lc);
    c.words_path = path;
    KidMode *k = kid_mode_create(&c);
    CHECK(k != NULL);
    CHECKF(log_count(&lc, "bad line") == 10, "%d", log_count(&lc, "bad line"));
    CHECK(lc.n <= 11);
    CHECK(mask_eq(k, "ok zonk fuck", "o* z*** f***"));
    kid_mode_destroy(k);
  }
  {  // missing file: built-ins + exactly one log line
    LogCap lc = {0};
    KidConfig c = base_cfg(&lc);
    char missing[600];
    snprintf(missing, sizeof missing, "%s/nope/words.txt", g_tmp);
    c.words_path = missing;
    KidMode *k = kid_mode_create(&c);
    CHECK(k != NULL && lc.n == 1);
    CHECK(mask_eq(k, "fuck", "f***"));
    kid_mode_destroy(k);
  }
  printf("T7  user file\n");
}

// T8 loader

static int a1_entries_for(const uint8_t *bin, size_t n, int *hit) {
  char path[512];
  snprintf(path, sizeof path, "%s/t8.bin", g_tmp);
  write_file(path, bin, n);
  LogCap lc = {0};
  KidConfig c = base_cfg(&lc);
  c.bleeps_path = path;
  KidMode *k = kid_mode_create(&c);
  KidVoice v;
  memset(&v, 0, sizeof v);
  kid_voice_open(k, &v, 48000, 2, 0);
  kid_voice_key(k, &v, 'O', PKT_A, sizeof PKT_A);
  KidStats st;
  kid_mode_stats(k, &st);
  if (hit) *hit = v.nw > 0;
  CHECK(lc.n == 1);  // exactly one load / reject line
  kid_mode_destroy(k);
  return (int)st.a1_entries;
}

static void t8_loader(void) {
  uint64_t ka = kid_clip_key('O', 2, 48000, PKT_A, sizeof PKT_A), kb = ka + 1, kz = ka - 1;
  BinEnt e[3] = {{kz, 0, 1, 0}, {ka, 1, 2, 0}, {kb, 3, 1, 1}};
  const uint32_t w[4][2] = {{0, 10}, {100, 200}, {200, 300}, {5, 6}};
  uint8_t good[256], bad[256];
  size_t n = build_bin(good, e, 3, w, 4);
  int hit = 0;
  CHECK(a1_entries_for(good, n, &hit) == 3 && hit);
  memcpy(bad, good, n), bad[0] = 'Y';
  CHECK(a1_entries_for(bad, n, &hit) == 0 && !hit);
  memcpy(bad, good, n), bad[4] = 2;  // version
  CHECK(a1_entries_for(bad, n, NULL) == 0);
  BinEnt e2[3];
  memcpy(e2, e, sizeof e2), e2[2].first = 4;  // first_win out of range
  build_bin(bad, e2, 3, w, 4);
  CHECK(a1_entries_for(bad, n, NULL) == 0);
  memcpy(e2, e, sizeof e2), e2[1].n = 3, e2[1].first = 2;  // first + n > n_windows
  build_bin(bad, e2, 3, w, 4);
  CHECK(a1_entries_for(bad, n, NULL) == 0);
  memcpy(e2, e, sizeof e2), e2[0].key = kb + 5;  // unsorted keys
  build_bin(bad, e2, 3, w, 4);
  CHECK(a1_entries_for(bad, n, NULL) == 0);
  memcpy(e2, e, sizeof e2), e2[1].key = kz;  // duplicate key
  build_bin(bad, e2, 3, w, 4);
  CHECK(a1_entries_for(bad, n, NULL) == 0);
  uint32_t w2[4][2];
  memcpy(w2, w, sizeof w2), w2[1][1] = 100;  // start >= end
  build_bin(bad, e, 3, (const uint32_t(*)[2])w2, 4);
  CHECK(a1_entries_for(bad, n, NULL) == 0);
  memcpy(w2, w, sizeof w2), w2[2][0] = 150;  // overlapping within an entry
  build_bin(bad, e, 3, (const uint32_t(*)[2])w2, 4);
  CHECK(a1_entries_for(bad, n, NULL) == 0);
  memcpy(bad, good, n), bad[n] = 0;  // trailing garbage
  CHECK(a1_entries_for(bad, n + 1, NULL) == 0);
  memcpy(bad, good, n), put32(bad + 8, 0xFFFFFFFFu);  // huge counts
  CHECK(a1_entries_for(bad, n, NULL) == 0);
  for (size_t len = 0; len < n; len++) CHECK(a1_entries_for(good, len, NULL) == 0);  // every truncation
  srand(11);  // random single-byte corruption never crashes
  for (int it = 0; it < 300; it++) {
    memcpy(bad, good, n);
    bad[rand() % n] ^= (uint8_t)(1 + rand() % 255);
    int ents = a1_entries_for(bad, n, NULL);
    CHECK(ents == 0 || ents == 3);
  }
  {  // missing file: one log line, no A1
    LogCap lc = {0};
    KidConfig c = base_cfg(&lc);
    c.bleeps_path = "/nonexistent/kid/audio_bleeps.bin";
    KidMode *k = kid_mode_create(&c);
    KidStats st;
    kid_mode_stats(k, &st);
    CHECK(st.a1_entries == 0 && lc.n == 1);
    kid_mode_destroy(k);
  }
  printf("T8  .bin loader (%zu-byte fuzz)\n", n);
}

// T9-T12 audio

enum { RATE = 48000 };

static void gen_tone(float *x, size_t frames, uint32_t ch, float amp, float hz) {
  for (size_t i = 0; i < frames; i++)
    for (uint32_t c = 0; c < ch; c++) x[i * ch + c] = amp * sinf(2.0f * 3.14159265f * hz * (float)i / RATE);
}

static void run_chunks(KidMode *k, KidVoice *v, float *x, size_t frames, uint32_t ch, size_t chunk) {
  for (size_t o = 0; o < frames; o += chunk) {
    size_t f = frames - o < chunk ? frames - o : chunk;
    kid_mode_audio_process_f32(k, v, x + o * ch, (uint32_t)f);
  }
}

static void t9_envelope(void) {
  const uint32_t w[1][2] = {{100, 200}};
  KidMode *k = mk_a1(NULL, KID_AUDIO_MUTE, 0, 1, RATE, w, 1, 0);
  size_t frames = RATE * 3 / 10;  // 300 ms
  float *in = malloc(frames * sizeof(float)), *x = malloc(frames * sizeof(float));
  gen_tone(in, frames, 1, 0.5f, 100.0f);
  memcpy(x, in, frames * sizeof(float));
  KidVoice v;
  memset(&v, 0, sizeof v);
  kid_voice_open(k, &v, RATE, 1, 0);
  kid_voice_key(k, &v, 'O', PKT_A, sizeof PKT_A);
  CHECK(v.nw == 1);
  kid_mode_audio_process_f32(k, &v, x, (uint32_t)frames);
  int zero = 1, outside = 1, smooth = 1;
  for (size_t i = RATE * 105 / 1000; i < RATE * 195 / 1000; i++) zero &= x[i] == 0.0f;
  for (size_t i = 0; i < frames; i++)
    if (i < RATE * 95 / 1000 || i >= RATE * 205 / 1000) outside &= !memcmp(&x[i], &in[i], sizeof(float));
  float maxstep = 0;
  for (size_t i = 1; i < frames; i++) {
    float d = fabsf(x[i] - x[i - 1]);
    if (d > maxstep) maxstep = d;
  }
  smooth = maxstep < 0.01f;
  CHECK(zero);
  CHECK(outside);
  CHECKF(smooth, "max step %f", (double)maxstep);
  // Ramp monotonic: DC input, gain falls monotonically into the window and rises monotonically out of it.
  for (size_t i = 0; i < frames; i++) x[i] = 0.5f;
  kid_voice_open(k, &v, RATE, 1, 0);
  kid_voice_key(k, &v, 'O', PKT_A, sizeof PKT_A);
  kid_mode_audio_process_f32(k, &v, x, (uint32_t)frames);
  int mono = 1;
  for (size_t i = RATE / 10 + 1; i < RATE * 105 / 1000; i++) mono &= x[i] <= x[i - 1];
  for (size_t i = RATE * 195 / 1000 + 1; i < RATE / 5 + 2; i++) mono &= x[i] >= x[i - 1];
  CHECK(mono);
  CHECK(x[RATE / 10 - 1] == 0.5f && x[RATE / 5] == 0.5f && x[RATE * 150 / 1000] == 0.0f);
  free(in);
  free(x);
  kid_mode_destroy(k);
  printf("T9  envelope (max step %.4f)\n", (double)maxstep);
}

static void t10_chunking(void) {
  const uint32_t w[3][2] = {{100, 200}, {205, 260}, {400, 900}};  // pad 30 makes the first two overlap
  const size_t chunks[] = {960, 512, 1, 7};
  for (int mode = KID_AUDIO_BLEEP; mode <= KID_AUDIO_MUTE; mode++) {
    KidMode *k = mk_a1(NULL, mode, 30, 2, RATE, w, 3, 0);
    size_t frames = RATE;  // 1 s stereo
    float *in = malloc(frames * 2 * sizeof(float)), *ref = malloc(frames * 2 * sizeof(float)),
          *x = malloc(frames * 2 * sizeof(float));
    gen_tone(in, frames, 2, 0.3f, 220.0f);
    KidVoice v;
    memset(&v, 0, sizeof v);
    memcpy(ref, in, frames * 2 * sizeof(float));
    kid_voice_open(k, &v, RATE, 2, 0);
    kid_voice_key(k, &v, 'O', PKT_A, sizeof PKT_A);
    kid_mode_audio_process_f32(k, &v, ref, (uint32_t)frames);
    CHECK(memcmp(ref, in, frames * 2 * sizeof(float)) != 0);
    for (size_t c = 0; c < sizeof chunks / sizeof chunks[0]; c++) {
      memcpy(x, in, frames * 2 * sizeof(float));
      kid_voice_open(k, &v, RATE, 2, 0);
      kid_voice_key(k, &v, 'O', PKT_A, sizeof PKT_A);
      run_chunks(k, &v, x, frames, 2, chunks[c]);
      CHECKF(!memcmp(x, ref, frames * 2 * sizeof(float)), "mode %d chunk %zu", mode, chunks[c]);
    }
    // i16 path is chunk-invariant too.
    int16_t *si = malloc(frames * 2 * sizeof(int16_t)), *sr = malloc(frames * 2 * sizeof(int16_t));
    for (size_t i = 0; i < frames * 2; i++) sr[i] = (int16_t)lrintf(in[i] * 32767.0f);
    memcpy(si, sr, frames * 2 * sizeof(int16_t));
    kid_voice_open(k, &v, RATE, 2, 0);
    kid_voice_key(k, &v, 'O', PKT_A, sizeof PKT_A);
    kid_mode_audio_process_i16(k, &v, sr, (uint32_t)frames);
    kid_voice_open(k, &v, RATE, 2, 0);
    kid_voice_key(k, &v, 'O', PKT_A, sizeof PKT_A);
    for (size_t o = 0; o < frames; o += 512)
      kid_mode_audio_process_i16(k, &v, si + o * 2, (uint32_t)(frames - o < 512 ? frames - o : 512));
    CHECK(!memcmp(si, sr, frames * 2 * sizeof(int16_t)));
    free(si);
    free(sr);
    free(in);
    free(ref);
    free(x);
    kid_mode_destroy(k);
  }
  printf("T10 chunking invariance\n");
}

static double zc_freq(const float *x, size_t a, size_t b) {
  double first = -1, last = -1;
  int n = 0;
  for (size_t i = a + 1; i < b; i++) {
    if ((x[i - 1] < 0) != (x[i] < 0)) {
      double t = (double)(i - 1) + (double)x[i - 1] / (double)(x[i - 1] - x[i]);
      if (first < 0) first = t;
      last = t;
      n++;
    }
  }
  return n > 1 ? (n - 1) / 2.0 / ((last - first) / RATE) : 0;
}

static void t11_bleep(void) {
  const uint32_t w[1][2] = {{100, 1100}};
  KidMode *k = mk_a1(NULL, KID_AUDIO_BLEEP, 0, 1, RATE, w, 1, 0);
  size_t frames = RATE * 12 / 10;
  float *x = calloc(frames, sizeof(float));
  KidVoice v;
  memset(&v, 0, sizeof v);
  kid_voice_open(k, &v, RATE, 1, 0);
  kid_voice_key(k, &v, 'O', PKT_A, sizeof PKT_A);
  kid_mode_audio_process_f32(k, &v, x, (uint32_t)frames);  // silence: A = 0.02
  size_t a = RATE * 105 / 1000, b = RATE * 1095 / 1000;
  double f = zc_freq(x, a, b);
  float peak = 0;
  for (size_t i = a; i < b; i++) peak = fabsf(x[i]) > peak ? fabsf(x[i]) : peak;
  CHECKF(fabs(f - 1000.0) <= 5.0, "freq %f", f);
  CHECKF(peak <= 0.02f + 1e-6f && peak > 0.019f, "peak %f", (double)peak);
  // Loud tone: A = clamp(0.7 * rms) with rms frozen at the window start; inside the window only the bleep remains.
  gen_tone(x, frames, 1, 0.5f, 100.0f);
  kid_voice_open(k, &v, RATE, 1, 0);
  kid_voice_key(k, &v, 'O', PKT_A, sizeof PKT_A);
  kid_mode_audio_process_f32(k, &v, x, (uint32_t)frames);
  // The 50 ms EMA has seen 100 ms (2 tau) of the tone: mean square = 0.125 * (1 - e^-2).
  float A = 0.7f * sqrtf(0.125f * (1.0f - expf(-2.0f)));
  peak = 0;
  for (size_t i = a; i < b; i++) peak = fabsf(x[i]) > peak ? fabsf(x[i]) : peak;
  CHECKF(peak <= A * 1.02f && peak > A * 0.98f && peak <= 0.25f, "peak %f A %f", (double)peak, (double)A);
  CHECKF(fabs(zc_freq(x, a, b) - 1000.0) <= 5.0, "freq %f", zc_freq(x, a, b));
  // i16 full scale: never wraps, matches the f32 path within 1 LSB, saturates cleanly.
  int16_t *s = malloc(frames * sizeof(int16_t));
  float *fx = malloc(frames * sizeof(float));
  for (size_t i = 0; i < frames; i++) s[i] = (i / 24) & 1 ? 32767 : -32768;  // full-scale 1 kHz square
  for (size_t i = 0; i < frames; i++) fx[i] = (float)s[i] / 32768.0f;
  kid_voice_open(k, &v, RATE, 1, 0);
  kid_voice_key(k, &v, 'O', PKT_A, sizeof PKT_A);
  kid_mode_audio_process_i16(k, &v, s, (uint32_t)frames);
  KidVoice v2;
  memset(&v2, 0, sizeof v2);
  kid_voice_open(k, &v2, RATE, 1, 0);
  kid_voice_key(k, &v2, 'O', PKT_A, sizeof PKT_A);
  kid_mode_audio_process_f32(k, &v2, fx, (uint32_t)frames);
  int match = 1, nowrap = 1;
  for (size_t i = 0; i < frames; i++) {
    float q = fx[i] * 32768.0f;
    q = q > 32767.0f ? 32767.0f : q < -32768.0f ? -32768.0f : q;
    match &= abs((int)s[i] - (int)lrintf(q)) <= 1;
    if (i < RATE / 10) nowrap &= s[i] == ((i / 24) & 1 ? 32767 : -32768);
  }
  CHECK(match);
  CHECK(nowrap);
  CHECK(abs(s[RATE / 2]) <= (int)(0.25f * 32768.0f) + 1);  // inside: bleep only, A <= 0.25
  free(s);
  free(fx);
  free(x);
  kid_mode_destroy(k);
  printf("T11 bleep (%.2f Hz)\n", f);
}

// Fake monotonic clock for A2 activity (KidConfig.now_ns).
static uint64_t g_clk;
static uint64_t fake_now(void *ctx) {
  (void)ctx;
  return g_clk;
}
static KidConfig clk_cfg(LogCap *lc) {
  KidConfig c = base_cfg(lc);
  c.now_ns = fake_now;
  return c;
}

// Speech-band content (500 Hz + 1 kHz + 2 kHz) and non-speech SFX content (80 Hz rumble + 9 kHz hiss), from frame off.
static void gen_mix3(float *x, size_t frames, uint32_t ch, float amp, size_t off, const float hz[3]) {
  for (size_t i = 0; i < frames; i++) {
    double t = (double)(i + off) / RATE, y = 0;
    for (int j = 0; j < 3; j++) y += sin(2.0 * 3.14159265358979 * hz[j] * t);
    for (uint32_t c = 0; c < ch; c++) x[i * ch + c] = amp * (float)(y / 3.0);
  }
}
static const float SPEECH_HZ[3] = {500.0f, 1000.0f, 2000.0f}, SFX_HZ[3] = {80.0f, 60.0f, 9000.0f},
                   SFX2_HZ[3] = {120.0f, 7000.0f, 11000.0f};

// Runs a voice in 20 ms decode calls from clock c0 (one call per 20 ms of clock), frames [from, to) of x.
static void run_voice(KidMode *k, KidVoice *v, float *x, uint32_t ch, size_t from, size_t to, uint64_t c0) {
  const size_t chunk = RATE / 50;
  for (size_t o = from; o < to; o += chunk) {
    g_clk = c0 + (uint64_t)(o - from) * 1000000000ull / RATE;
    size_t f = to - o < chunk ? to - o : chunk;
    kid_mode_audio_process_f32(k, v, x + o * ch, (uint32_t)f);
  }
}

static void t12_a2(void) {
  const uint64_t MS = 1000000ull, t = 20000 * MS;
  size_t frames = RATE * 3;
  float *x = malloc(frames * sizeof(float)), *in = malloc(frames * sizeof(float));
  gen_mix3(in, frames, 1, 0.3f, 0, SPEECH_HZ);
  for (int mode = KID_AUDIO_BLEEP; mode <= KID_AUDIO_MUTE; mode++) {
    // A mono speech voice opened at t-150 ms and decoding: masked from the event for kid_line_dur_ns(10) = 2 s
    // (500 ms + 85 ms/byte, at least 2 s).
    // A2 follows the audio mode: bleep mode bleeps (RMS-matched 1 kHz), mute mode mutes.
    LogCap lc = {0};
    KidConfig c = clk_cfg(&lc);
    c.audio = mode;
    c.audio_diag = 1;
    c.a2_max_voices = 8;  // several voices below answer the same event
    KidMode *k = kid_mode_create(&c);
    memcpy(x, in, frames * sizeof(float));
    KidVoice v;
    memset(&v, 0, sizeof v);
    kid_voice_open(k, &v, RATE, 1, t - 150 * MS);
    kid_voice_key(k, &v, 'O', PKT_B, sizeof PKT_B);
    size_t pre = RATE * 150 / 1000;
    run_voice(k, &v, x, 1, 0, pre, t - 150 * MS);
    const float rms0 = v.rms;  // frozen from the window start on
    kid_mode_subtitle_event(k, t, 10);  // 500 + 10*85 ms -> clamped to 2 s
    run_voice(k, &v, x, 1, pre, frames, t);
    size_t end = pre + RATE * 2, a = pre + RATE * 5 / 1000, b = end - RATE * 5 / 1000;
    int before = 1, inside = 1, after = 1;
    float peak = 0.0f;
    for (size_t i = 0; i < pre; i++) before &= x[i] == in[i];
    for (size_t i = a; i < b; i++) {
      inside &= mode == KID_AUDIO_MUTE ? x[i] == 0.0f : fabsf(x[i]) <= 0.25f;
      peak = fabsf(x[i]) > peak ? fabsf(x[i]) : peak;
    }
    for (size_t i = end; i < frames; i++) after &= x[i] == in[i];
    CHECKF(before && inside && after, "mode %d", mode);
    if (mode == KID_AUDIO_BLEEP) {  // the rms EMA froze at the window start
      const float A = 0.7f * sqrtf(rms0);
      CHECKF(peak > A * 0.98f && peak <= A * 1.02f, "bleep peak %f A %f", (double)peak, (double)A);
      CHECKF(fabs(zc_freq(x, a, b) - 1000.0) <= 5.0, "bleep freq %f", zc_freq(x, a, b));
    }
    KidStats st;
    kid_mode_stats(k, &st);
    CHECK(st.a2 == 1 && st.a2_events == 1);
    CHECK(log_count(&lc, "[KID-A2] ev=1 codec=O ch=1 rate=48000 delta_ms=-150 played_ms=150 speech=") == 1);
    CHECK(log_count(&lc, " match") == 1);
    // A voice opened 5 s later ignores the old event (outside t + a2_post_ms).
    KidVoice v3;
    memset(&v3, 0, sizeof v3);
    kid_voice_open(k, &v3, RATE, 1, t + 5000 * MS);
    memcpy(x, in, frames * sizeof(float));
    run_voice(k, &v3, x, 1, 0, frames, t + 5000 * MS);
    CHECK(!memcmp(x, in, frames * sizeof(float)));
    // Opened 50 ms after the event: masked for the remainder (1.95 s).
    kid_voice_open(k, &v3, RATE, 1, t + 50 * MS);
    memcpy(x, in, frames * sizeof(float));
    run_voice(k, &v3, x, 1, 0, frames, t + 50 * MS);
    if (mode == KID_AUDIO_MUTE) CHECK(x[RATE / 2] == 0.0f && x[RATE * 1940 / 1000] == 0.0f);
    else CHECK(x[RATE / 2] != in[RATE / 2] && x[RATE * 1940 / 1000] != in[RATE * 1940 / 1000]);
    CHECK(x[RATE * 1960 / 1000] == in[RATE * 1960 / 1000]);
    // Opened 590 ms after the event (a2_post_ms 600): still masked (to t + 2 s = 1.41 s in); 700 ms after: not.
    kid_voice_open(k, &v3, RATE, 1, t + 590 * MS);
    memcpy(x, in, frames * sizeof(float));
    run_voice(k, &v3, x, 1, 0, frames, t + 590 * MS);
    CHECK(x[RATE / 2] != in[RATE / 2] && x[RATE * 1420 / 1000] == in[RATE * 1420 / 1000]);
    kid_voice_open(k, &v3, RATE, 1, t + 700 * MS);
    memcpy(x, in, frames * sizeof(float));
    run_voice(k, &v3, x, 1, 0, frames, t + 700 * MS);
    CHECK(!memcmp(x, in, frames * sizeof(float)));
    kid_mode_destroy(k);
  }
  {  // a line in several parts: opened 5 s before the event and still decoding: masked
    KidConfig c = clk_cfg(NULL);
    c.audio = KID_AUDIO_MUTE;
    KidMode *k = kid_mode_create(&c);
    size_t n = RATE * 8;
    float *y = malloc(n * sizeof(float));
    gen_mix3(y, n, 1, 0.3f, 0, SPEECH_HZ);
    KidVoice v;
    memset(&v, 0, sizeof v);
    kid_voice_open(k, &v, RATE, 1, t - 5000 * MS);
    run_voice(k, &v, y, 1, 0, RATE * 5, t - 5000 * MS);
    kid_mode_subtitle_event(k, t, 40);  // 40*60 ms = 2.4 s
    run_voice(k, &v, y, 1, RATE * 5, n, t);
    CHECK(y[RATE * 5 - 1] != 0.0f && y[RATE * 6] == 0.0f && y[RATE * 7] == 0.0f);
    free(y);
    kid_mode_destroy(k);
  }
  {  // an idle voice: opened 5 s before, last decoded 2 s before the event, resumes 1 s after it: untouched
    LogCap lc = {0};
    KidConfig c = clk_cfg(&lc);
    c.audio = KID_AUDIO_MUTE;
    c.audio_diag = 1;
    KidMode *k = kid_mode_create(&c);
    memcpy(x, in, frames * sizeof(float));
    KidVoice v;
    memset(&v, 0, sizeof v);
    kid_voice_open(k, &v, RATE, 1, t - 5000 * MS);
    run_voice(k, &v, x, 1, 0, RATE, t - 3000 * MS);  // decodes [t-3 s, t-2 s)
    kid_mode_subtitle_event(k, t, 40);
    run_voice(k, &v, x, 1, RATE, frames, t + 1000 * MS);
    CHECK(!memcmp(x, in, frames * sizeof(float)));
    CHECK(log_count(&lc, " idle") == 1);
    KidStats st;
    kid_mode_stats(k, &st);
    CHECK(st.a2 == 0 && st.a2_skipped == 1);
    kid_mode_destroy(k);
  }
  {  // opened 11 s before the event (before a2_pre_ms 10 s): untouched; diag logs it as "out"
    LogCap lc = {0};
    KidConfig c = clk_cfg(&lc);
    c.audio_diag = 1;
    KidMode *k = kid_mode_create(&c);
    memcpy(x, in, frames * sizeof(float));
    KidVoice v;
    memset(&v, 0, sizeof v);
    kid_voice_open(k, &v, RATE, 1, t - 11000 * MS);
    run_voice(k, &v, x, 1, 0, RATE, t - 1000 * MS);
    kid_mode_subtitle_event(k, t, 40);
    run_voice(k, &v, x, 1, RATE, frames, t);
    CHECK(!memcmp(x, in, frames * sizeof(float)));
    CHECK(log_count(&lc, "delta_ms=-11000 played_ms=1000 speech=0.00 out") == 1);
    kid_mode_destroy(k);
  }
  {  // a silent voice stays undecided, then claims once it speaks
    KidConfig c = clk_cfg(NULL);
    c.audio = KID_AUDIO_MUTE;
    KidMode *k = kid_mode_create(&c);
    memcpy(x, in, frames * sizeof(float));
    memset(x, 0, RATE / 10 * sizeof(float));  // 100 ms of silence after the event
    KidVoice v;
    memset(&v, 0, sizeof v);
    kid_voice_open(k, &v, RATE, 1, t);
    kid_mode_subtitle_event(k, t, 10);
    run_voice(k, &v, x, 1, 0, frames, t);
    CHECK(x[RATE / 2] == 0.0f && x[RATE * 1990 / 1000] == 0.0f && x[RATE * 2010 / 1000] == in[RATE * 2010 / 1000]);
    KidStats st;
    kid_mode_stats(k, &st);
    CHECK(st.a2 == 1);
    kid_mode_destroy(k);
  }
  {  // With the final mix filter live, per-voice A2 in bleep mode mutes (the mix adds the only tone)
    KidConfig c = clk_cfg(NULL);
    KidMode *k = kid_mode_create(&c);
    float mixbuf[64] = {0};
    kid_mode_mix_process(k, mixbuf, 32, 2, RATE, 0);
    memcpy(x, in, frames * sizeof(float));
    KidVoice v;
    memset(&v, 0, sizeof v);
    kid_voice_open(k, &v, RATE, 1, t);
    kid_mode_subtitle_event(k, t, 10);
    run_voice(k, &v, x, 1, 0, frames, t);
    int zero = 1;
    for (size_t i = RATE / 100; i < RATE * 14 / 10; i++) zero &= x[i] == 0.0f;
    CHECK(zero);
    kid_mode_destroy(k);
  }
  {  // voice with an A1 entry: A2 ignored (its own window is far away)
    const uint32_t w[1][2] = {{60000, 61000}};
    KidMode *k = mk_a1(NULL, KID_AUDIO_MUTE, 0, 1, RATE, w, 1, 0);
    memcpy(x, in, frames * sizeof(float));
    KidVoice v;
    memset(&v, 0, sizeof v);
    kid_voice_open(k, &v, RATE, 1, t - 150 * MS);
    kid_voice_key(k, &v, 'O', PKT_A, sizeof PKT_A);
    CHECK(v.nw == 1);
    size_t pre = RATE * 150 / 1000;
    kid_mode_audio_process_f32(k, &v, x, (uint32_t)pre);
    kid_mode_subtitle_event(k, t, 40);
    kid_mode_audio_process_f32(k, &v, x + pre, (uint32_t)(frames - pre));
    CHECK(!memcmp(x, in, frames * sizeof(float)));
    KidStats st;
    kid_mode_stats(k, &st);
    CHECK(st.a2 == 0 && st.a1_hits == 1);
    kid_mode_destroy(k);
  }
  {  // AMBIG entries apply only in mute mode
    const uint32_t w[1][2] = {{0, 1000}};
    KidMode *k = mk_a1(NULL, KID_AUDIO_BLEEP, 0, 1, RATE, w, 1, 1);
    KidVoice v;
    memset(&v, 0, sizeof v);
    kid_voice_open(k, &v, RATE, 1, 0);
    kid_voice_key(k, &v, 'O', PKT_A, sizeof PKT_A);
    CHECK(v.nw == 0 && v.w == NULL);
    kid_mode_destroy(k);
    k = mk_a1(NULL, KID_AUDIO_MUTE, 0, 1, RATE, w, 1, 1);
    kid_voice_open(k, &v, RATE, 1, 0);
    kid_voice_key(k, &v, 'O', PKT_A, sizeof PKT_A);
    CHECK(v.nw == 1);
    kid_mode_destroy(k);
  }
  {  // audio off: nothing changes
    const uint32_t w[1][2] = {{0, 1000}};
    KidMode *k = mk_a1(NULL, KID_AUDIO_OFF, 0, 1, RATE, w, 1, 0);
    memcpy(x, in, frames * sizeof(float));
    KidVoice v;
    memset(&v, 0, sizeof v);
    kid_voice_open(k, &v, RATE, 1, 0);
    kid_voice_key(k, &v, 'O', PKT_A, sizeof PKT_A);
    kid_mode_subtitle_event(k, 0, 40);
    kid_mode_audio_process_f32(k, &v, x, (uint32_t)frames);
    CHECK(!memcmp(x, in, frames * sizeof(float)));
    kid_mode_destroy(k);
  }
  free(x);
  free(in);
  printf("T12 A2 timing / activity / A1 precedence\n");
}

// T17: 50 SFX voices and 2 or 4 mono speech voices, all opened 2 s before the event: no SFX voice is claimed, and these speech voices get
// a2_max_voices - 1 = 1 claim an event, after the 200 ms grace.

static int claimed(const KidVoice *v) { return v->a2_until_samp > v->nsamp; }

static void t17_a2_crowd(void) {
  const uint64_t MS = 1000000ull, t0 = 50000 * MS;
  enum { NSFX = 50, NSP = 4 };
  const size_t chunk = RATE / 50;
  float buf[RATE / 50 * 2];
  KidConfig c = clk_cfg(NULL);
  c.audio = KID_AUDIO_MUTE;
  for (int pass = 0; pass < 2; pass++) {  // pass 0: 2 speech voices; pass 1: 4 speech voices against the cap of 2
    KidMode *k = kid_mode_create(&c);
    const int nsp = pass ? NSP : 2;
    KidVoice sfx[NSFX], sp[NSP];
    for (int i = 0; i < NSFX; i++) {
      memset(&sfx[i], 0, sizeof sfx[i]);
      kid_voice_open(k, &sfx[i], RATE, (uint32_t)(1 + (i & 1)), t0 - 2000 * MS + (uint64_t)i * MS);
    }
    for (int i = 0; i < nsp; i++) {
      memset(&sp[i], 0, sizeof sp[i]);
      kid_voice_open(k, &sp[i], RATE, 1, t0 - 2000 * MS);
    }
    // Every voice decodes 20 ms per 20 ms of clock: SFX first in each tick, so a broken speech gate lets SFX win.
    uint32_t sfx_hits = 0, sp_hits = 0, sp_second = 0, sp_early = 9;
    const uint64_t events[2] = {t0, t0 + 5000 * MS};  // the second: a later part of the same line (open + 7 s)
    int ev = 0;
    for (uint64_t now = t0 - 2000 * MS, step = 0; now < t0 + 6000 * MS; now += 20 * MS, step++) {
      if (ev < 2 && now >= events[ev]) {
        kid_mode_subtitle_event(k, events[ev], 30);  // 1.8 s
        ev++;
      }
      g_clk = now;
      for (int i = 0; i < NSFX; i++) {
        gen_mix3(buf, chunk, sfx[i].ch, 0.2f, step * chunk, (i % 3) ? SFX_HZ : SFX2_HZ);
        kid_mode_audio_process_f32(k, &sfx[i], buf, (uint32_t)chunk);
      }
      for (int i = 0; i < nsp; i++) {
        gen_mix3(buf, chunk, 1, 0.2f, step * chunk, SPEECH_HZ);
        kid_mode_audio_process_f32(k, &sp[i], buf, (uint32_t)chunk);
      }
      if (now == t0 + 100 * MS || now == t0 + 300 * MS || now == t0 + 5300 * MS) {
        uint32_t s = 0, p = 0;
        for (int i = 0; i < NSFX; i++) s += claimed(&sfx[i]);
        for (int i = 0; i < nsp; i++) p += claimed(&sp[i]);
        if (now == t0 + 100 * MS) sp_early = p, sfx_hits += s;  // inside the grace: stale voices wait
        else if (now == t0 + 300 * MS) sfx_hits += s, sp_hits = p;
        else sp_second = p, sfx_hits += s;
      }
    }
    KidStats st;
    kid_mode_stats(k, &st);
    CHECKF(sfx_hits == 0, "pass %d: %u SFX voices claimed", pass, sfx_hits);
    CHECKF(sp_early == 0 || KID_NEG(KID_NEG_NO_FRESH), "pass %d: %u stale voices claimed inside the grace", pass, sp_early);
    CHECKF(sp_hits == 1, "pass %d: %u speech voices claimed (1)", pass, sp_hits);
    CHECKF(sp_second == 1, "pass %d: multi-part line at open + 7 s: %u speech voices claimed (1)", pass, sp_second);
    CHECKF(st.a2 == 2 && st.a2_fresh == 0 && st.a2_skipped >= (uint32_t)NSFX, "pass %d: a2 %u fresh %u skipped %u", pass,
           st.a2, st.a2_fresh, st.a2_skipped);
    kid_mode_destroy(k);
    printf("T17 A2 crowd pass %d: %d SFX + %d speech voices -> sfx %u speech %u / %u, a2 %u skipped %u\n", pass, NSFX,
           nsp, sfx_hits, sp_hits, sp_second, st.a2, st.a2_skipped);
  }
}

// T18-T22 the filter over the final mix

// Drives kid_mode_mix_process over in[0..n) (ch interleaved) in blocks of `blk` frames, 1 block = blk/RATE s of clock
// from T0, firing subtitle events at the given input frames (before the block containing them). out[j] is what was
// handed on at push position j (input frame j - delay).
static const uint64_t T0 = 100000000000ull;
static uint64_t frame_ns(size_t f) { return T0 + (uint64_t)f * 1000000000ull / RATE; }
static void mix_run(KidMode *k, const float *in, float *out, size_t n, uint32_t ch, const size_t *blks, size_t nblk,
                    const size_t *ev_at, const size_t *ev_len, size_t nev) {
  size_t e = 0, bi = 0;
  for (size_t o = 0; o < n;) {
    size_t f = blks[bi++ % nblk];
    if (f > n - o) f = n - o;
    while (e < nev && ev_at[e] < o + f) {
      kid_mode_subtitle_event(k, frame_ns(ev_at[e]), ev_len[e]);
      e++;
    }
    memcpy(out + o * ch, in + o * ch, f * ch * sizeof(float));
    kid_mode_mix_process(k, out + o * ch, (uint32_t)f, ch, RATE, frame_ns(o));
    o += f;
  }
}

static double goertzel_pow(const float *x, size_t stride, size_t a, size_t b, double hz) {
  double w = 2.0 * 3.14159265358979 * hz / RATE, cw = 2.0 * cos(w), s1 = 0, s2 = 0;
  for (size_t i = a; i < b; i++) {
    double s0 = x[i * stride] + cw * s1 - s2;
    s2 = s1;
    s1 = s0;
  }
  return s1 * s1 + s2 * s2 - cw * s1 * s2;
}

static void t18_mix_off(void) {
  // Kid Mode off = no KidMode: the hook does nothing at all (bit-exact, no delay, no allocation).
  float in[960 * 2], x[960 * 2];
  for (size_t i = 0; i < 960 * 2; i++) in[i] = sinf((float)i * 0.37f) * 0.8f;
  in[5] = NAN;
  memcpy(x, in, sizeof x);
  long a0 = g_allocs;
  for (int r = 0; r < 100; r++) kid_mode_mix_process(NULL, x, 960, 2, RATE, (uint64_t)r);
  kid_mode_mix_reset(NULL);
  CHECK(!memcmp(x, in, sizeof x) && g_allocs == a0);
  // Kid Mode on but audio off (text only): passthrough, no delay buffer.
  KidConfig c = base_cfg(NULL);
  c.audio = KID_AUDIO_OFF;
  KidMode *k = kid_mode_create(&c);
  kid_mode_subtitle_event(k, 0, 10);
  a0 = g_allocs;
  for (int r = 0; r < 100; r++) kid_mode_mix_process(k, x, 960, 2, RATE, (uint64_t)r);
  CHECK(!memcmp(x, in, sizeof x) && g_allocs == a0);
  KidStats st;
  kid_mode_stats(k, &st);
  CHECK(st.mix_frames == 0 && st.mix_windows == 0);
  kid_mode_destroy(k);
  printf("T18 mix off: bit-exact passthrough, 0 allocations\n");
}

// T19: 1 kHz (speech band) + 80 Hz (engine) stereo; the event fires 600 ms in, after 600 ms of the line was pushed.
static void t19_mix_retro(void) {
  const size_t n = RATE * 3, ev = RATE * 600 / 1000, dn = RATE * 400 / 1000;
  float *in = malloc(n * 2 * sizeof(float)), *out = malloc(n * 2 * sizeof(float)),
        *sp = malloc(n * sizeof(float)), *bass = malloc(n * sizeof(float));
  for (size_t i = 0; i < n; i++) {
    sp[i] = 0.3f * sinf(2.0f * 3.14159265f * 1000.0f * (float)i / RATE);
    bass[i] = 0.3f * sinf(2.0f * 3.14159265f * 80.0f * (float)i / RATE);
    in[2 * i] = in[2 * i + 1] = sp[i] + bass[i];
  }
  KidConfig c = base_cfg(NULL);
  c.mix_tone = 0.0f;  // measure the duck alone (T21 covers the tone)
  KidMode *k = kid_mode_create(&c);
  const size_t blk[1] = {480}, at[1] = {ev}, len[1] = {10};  // 2 s line
  mix_run(k, in, out, n, 2, blk, 1, at, len, 1);
  // Delay: the first 400 ms out are silence, then the input shifted by exactly 400 ms (bit-exact before the window).
  int sil = 1, exact = 1;
  for (size_t i = 0; i < dn * 2; i++) sil &= out[i] == 0.0f;
  const size_t w0 = ev - RATE * 350 / 1000 - RATE * 9 / 1000;  // window start minus the 8 ms ramp
  for (size_t i = 0; i < w0; i++) exact &= !memcmp(&out[(i + dn) * 2], &in[i * 2], 2 * sizeof(float));
  CHECK(sil && exact);
  // [t - 300 ms, t + 100 ms] of the INPUT was pushed before the event (up to t): its 1 kHz is ducked >= 25 dB, 80 Hz < 6 dB.
  const size_t a = ev - RATE * 300 / 1000, b = ev + RATE * 100 / 1000;
  double att_sp = 10.0 * log10(goertzel_pow(in, 2, a, b, 1000.0) / goertzel_pow(out + dn * 2, 2, a, b, 1000.0));
  double att_b = 10.0 * log10(goertzel_pow(in, 2, a, b, 80.0) / goertzel_pow(out + dn * 2, 2, a, b, 80.0));
  double att_sp_r = 10.0 * log10(goertzel_pow(in + 1, 2, a, b, 1000.0) / goertzel_pow(out + dn * 2 + 1, 2, a, b, 1000.0));
  CHECKF(att_sp >= 25.0 && att_sp_r >= 25.0, "1 kHz ducked %.1f / %.1f dB (>= 25)", att_sp, att_sp_r);
  CHECKF(att_b < 6.0 && att_b > -1.0, "80 Hz changed %.2f dB (< 6)", att_b);
  // After the window (t + 2 s + ramp): bit-exact again.
  int exact2 = 1;
  for (size_t i = ev + RATE * 2010 / 1000; i + dn < n; i++)
    exact2 &= !memcmp(&out[(i + dn) * 2], &in[i * 2], 2 * sizeof(float));
  CHECK(exact2);
  KidStats st;
  kid_mode_stats(k, &st);
  CHECKF(st.mix_windows == 1 && st.mix_delay_ms == 400 && st.mix_ducked_ms >= 2350 && st.mix_ducked_ms <= 2370 &&
             st.mix_frames == n,
         "windows %u ducked_ms %llu frames %llu", st.mix_windows, (unsigned long long)st.mix_ducked_ms,
         (unsigned long long)st.mix_frames);
  // The shape of the band (single tones through a window), what the duck keeps and removes: a voice's harmonics from 200 Hz up and the band of f, sh,
  // s, k, t (4-6 kHz) go; engine rumble and air stay.
  enum { NB = 9 };
  double band[NB] = {0};
  const double hz[NB] = {80, 200, 300, 500, 1000, 3000, 5000, 6000, 12000};
  for (int h = 0; h < NB; h++) {
    for (size_t i = 0; i < n; i++) in[2 * i] = in[2 * i + 1] = 0.3f * sinf(2.0f * 3.14159265f * (float)hz[h] * (float)i / RATE);
    kid_mode_mix_reset(k);
    mix_run(k, in, out, n, 2, blk, 1, at, len, 1);
    size_t aa = ev - RATE * 200 / 1000, bb = aa + RATE / 2;  // 0.5 s: whole cycles of every tone
    band[h] = 10.0 * log10(goertzel_pow(in, 2, aa, bb, hz[h]) / goertzel_pow(out + dn * 2, 2, aa, bb, hz[h]));
  }
  CHECKF(band[0] < 1.0 && band[4] >= 40.0 && band[3] >= 25.0 && band[8] < 1.0, "band %.1f %.1f %.1f", band[0], band[3], band[4]);
  CHECKF(band[1] >= 10.0 && band[5] >= 30.0 && band[6] >= 20.0 && band[7] >= 12.0,
         "voice harmonics / fricatives: 200 Hz %.1f, 3 kHz %.1f, 5 kHz %.1f, 6 kHz %.1f dB", band[1], band[5], band[6],
         band[7]);
  kid_mode_destroy(k);
  free(in), free(out), free(sp), free(bass);
  printf("T19 mix retroactive: 1 kHz -%.1f dB, 80 Hz -%.2f dB; duck dB @80/200/300/500/1k/3k/5k/6k/12k Hz: %.1f %.1f "
         "%.1f %.1f %.1f %.1f %.1f %.1f %.1f\n", att_sp, att_b, band[0], band[1], band[2], band[3], band[4], band[5],
         band[6], band[7], band[8]);
}

// T20: smooth entry and exit (bleep: speech tone; mute: DC), the largest step between samples is bounded.
static void t20_mix_ramp(void) {
  const size_t n = RATE * 3, dn = RATE * 400 / 1000;
  float *in = malloc(n * sizeof(float)), *out = malloc(n * sizeof(float));
  const size_t blk[3] = {480, 7, 1024}, at[1] = {RATE + 12}, len[1] = {10};  // edges a quarter period off a zero crossing
  double worst[2] = {0, 0};
  for (int mode = KID_AUDIO_BLEEP; mode <= KID_AUDIO_MUTE; mode++) {
    for (size_t i = 0; i < n; i++)
      in[i] = mode == KID_AUDIO_MUTE ? 0.5f : 0.3f * sinf(2.0f * 3.14159265f * 1000.0f * (float)i / RATE);
    KidConfig c = base_cfg(NULL);
    c.audio = mode;
    c.mix_tone = 0.0f;
    KidMode *k = kid_mode_create(&c);
    mix_run(k, in, out, n, 1, blk, 3, at, len, 1);
    double in_step = 0, out_step = 0;
    for (size_t i = dn + 1; i < n; i++) {
      double d = fabs((double)out[i] - out[i - 1]), di = fabs((double)in[i - dn] - in[i - dn - 1]);
      if (d > out_step) out_step = d;
      if (di > in_step) in_step = di;
    }
    // Inside the window the level really is down (mute: -60 dB of 0.5).
    float mid = out[dn + RATE + RATE / 2];
    if (mode == KID_AUDIO_MUTE) CHECKF(fabsf(mid) <= 0.0006f, "mute level %f", (double)mid);
    double lim = mode == KID_AUDIO_MUTE ? 0.005 : in_step * 1.05;
    CHECKF(out_step <= lim, "mode %d: max step %f (input %f, limit %f)", mode, out_step, in_step, lim);
    worst[mode - 1] = out_step;
    kid_mode_destroy(k);
  }
  free(in), free(out);
  printf("T20 mix ramps: max step bleep %.4f mute %.4f\n", worst[0], worst[1]);
}

// T21: overlapping events, 1/2/6 channels, odd block sizes across the ring wrap, near-full-scale noise + NaN/Inf.
static void t21_mix_multi(void) {
  const size_t n = RATE * 4;
  float *mono = malloc(n * sizeof(float)), *ref = malloc(n * sizeof(float));
  uint32_t lcg = 12345;
  for (size_t i = 0; i < n; i++) {
    lcg = lcg * 1664525u + 1013904223u;
    mono[i] = 0.98f * ((float)(lcg >> 8) / 8388608.0f - 1.0f);
  }
  mono[RATE / 10] = NAN;  // before any window: passed through as is (bit-exact delay)
  mono[RATE * 2] = INFINITY;  // inside a window: never poisons the filters
  const size_t blk[4] = {7, 333, 480, 1024}, at[4] = {RATE / 2, RATE * 7 / 10, RATE, RATE * 3}, len[4] = {10, 50, 5, 10};
  const uint32_t chs[3] = {1, 2, 6};
  int all_ok = 1;
  for (int tone = 0; tone < 2; tone++) {
    for (int ci = 0; ci < 3; ci++) {
      const uint32_t ch = chs[ci];
      float *in = malloc(n * ch * sizeof(float)), *out = malloc(n * ch * sizeof(float));
      for (size_t i = 0; i < n; i++)
        for (uint32_t c = 0; c < ch; c++) in[i * ch + c] = mono[i];
      KidConfig c = base_cfg(NULL);
      c.mix_tone = tone ? 0.05f : 0.0f;
      KidMode *k = kid_mode_create(&c);
      mix_run(k, in, out, n, ch, blk, 4, at, len, 4);
      int finite = 1, clip = 1, same = 1;
      for (size_t i = 0; i < n; i++) {
        for (uint32_t cc = 0; cc < ch; cc++) {
          float y = out[i * ch + cc];
          if (i == RATE / 10 + RATE * 400 / 1000) continue;  // the planted NaN, delayed
          finite &= isfinite(y);
          clip &= fabsf(y) <= 1.0f;
          if (ci == 0 && cc == 0) ref[i] = y;
          else same &= !memcmp(&y, &ref[i], sizeof y);
        }
      }
      KidStats st;
      kid_mode_stats(k, &st);
      CHECKF(finite && clip && same && st.mix_windows == 4, "tone %d ch %u: finite %d clip %d same-as-mono %d windows %u",
             tone, ch, finite, clip, same, st.mix_windows);
      all_ok &= finite && clip && same;
      kid_mode_destroy(k);
      free(in), free(out);
    }
  }
  // Tone: one 1 kHz tone shared by all channels, clamped to [0.015, 0.08]; silence in -> tone only in the window.
  const float tones[3] = {0.5f, 0.03f, 0.001f}, want[3] = {0.08f, 0.03f, 0.015f};
  for (int ti = 0; ti < 3; ti++) {
    float *in = calloc(n * 2, sizeof(float)), *out = malloc(n * 2 * sizeof(float));
    KidConfig c = base_cfg(NULL);
    c.mix_tone = tones[ti];
    KidMode *k = kid_mode_create(&c);
    const size_t a1[1] = {RATE}, l1[1] = {10};
    mix_run(k, in, out, n, 2, blk + 2, 1, a1, l1, 1);
    const size_t dn = RATE * 400 / 1000, a = dn + RATE, b = a + RATE;
    float peak = 0;
    int lr = 1, outside = 1;
    for (size_t i = a; i < b; i++) {
      peak = fabsf(out[2 * i]) > peak ? fabsf(out[2 * i]) : peak;
      lr &= out[2 * i] == out[2 * i + 1];
    }
    for (size_t i = 0; i < dn + RATE / 2; i++) outside &= out[2 * i] == 0.0f;
    float *l = malloc(n * sizeof(float));
    for (size_t i = 0; i < n; i++) l[i] = out[2 * i];
    double f = zc_freq(l, a, b);
    CHECKF(fabsf(peak - want[ti]) <= want[ti] * 0.01f && lr && outside && fabs(f - 1000.0) < 5.0,
           "tone %f: peak %f want %f, L==R %d, silent outside %d, %.1f Hz", (double)tones[ti], (double)peak,
           (double)want[ti], lr, outside, f);
    free(l), free(in), free(out);
    kid_mode_destroy(k);
  }
  {  // 20 future-dated, non-overlapping windows (more than the 16 live slots): every span is still ducked
    const size_t nn = RATE * 42, dn = RATE * 400 / 1000;
    float *in = malloc(nn * sizeof(float)), *out = malloc(nn * sizeof(float));
    for (size_t i = 0; i < nn; i++) in[i] = 0.3f * sinf(2.0f * 3.14159265f * 1000.0f * (float)i / RATE);
    KidConfig c = base_cfg(NULL);
    c.mix_tone = 0.0f;
    c.mix_pre_ms = 0;
    KidMode *k = kid_mode_create(&c);
    float first[480];
    memcpy(first, in, sizeof first);
    kid_mode_mix_process(k, first, 480, 1, RATE, frame_ns(0));  // starts the line (events before a start are dropped)
    for (int e = 0; e < 20; e++) kid_mode_subtitle_event(k, frame_ns(RATE + (size_t)e * 2 * RATE), 1);  // 1.5 s each
    memcpy(out, first, sizeof first);
    for (size_t o = 480; o < nn; o += 480) {
      memcpy(out + o, in + o, 480 * sizeof(float));
      kid_mode_mix_process(k, out + o, 480, 1, RATE, frame_ns(o));
    }
    double worst = 1e9;
    for (int e = 0; e < 20; e++) {
      size_t a = RATE + (size_t)e * 2 * RATE + RATE / 50, b = a + RATE * 14 / 10;
      if (b + dn > nn) break;
      double att = 10.0 * log10(goertzel_pow(in, 1, a, b, 1000.0) / goertzel_pow(out + dn, 1, a, b, 1000.0));
      if (att < worst) worst = att;
    }
    KidStats st;
    kid_mode_stats(k, &st);
    CHECKF(worst >= 40.0 && st.mix_windows == 20, "20 windows: worst %.1f dB, windows %u", worst, st.mix_windows);
    kid_mode_destroy(k);
    free(in), free(out);
  }
  free(mono), free(ref);
  printf("T21 mix overlap / 1-2-6 ch / wrap / NaN-Inf / tone clamp%s\n", all_ok ? "" : " (FAILED)");
}

// T22: delay 0 (live ducking only), reset drops stale audio, ch / rate change restarts the line.
static void t22_mix_delay0_reset(void) {
  const size_t n = RATE * 2;
  float *in = malloc(n * sizeof(float)), *out = malloc(n * sizeof(float));
  for (size_t i = 0; i < n; i++) in[i] = 0.3f * sinf(2.0f * 3.14159265f * 1000.0f * (float)i / RATE);
  KidConfig c = base_cfg(NULL);
  c.mix_delay_ms = 0;
  c.mix_tone = 0.0f;
  KidMode *k = kid_mode_create(&c);
  const size_t blk[1] = {480}, at[1] = {RATE / 2}, len[1] = {10};
  long a0 = g_allocs;
  mix_run(k, in, out, n, 1, blk, 1, at, len, 1);
  CHECK(g_allocs == a0);  // no delay buffer
  int before = 1;
  for (size_t i = 0; i < RATE / 2; i++) before &= out[i] == in[i];  // not retroactive, not delayed
  const size_t a = RATE / 2 + RATE / 50, b = a + RATE / 2;
  double att = 10.0 * log10(goertzel_pow(in, 1, a, b, 1000.0) / goertzel_pow(out, 1, a, b, 1000.0));
  CHECKF(before && att >= 25.0, "delay 0: before %d, live duck %.1f dB", before, att);
  kid_mode_destroy(k);
  // Reset: the next output is silence (no stale audio), pending windows dropped.
  c = base_cfg(NULL);
  k = kid_mode_create(&c);
  mix_run(k, in, out, n, 1, blk, 1, NULL, NULL, 0);
  kid_mode_mix_reset(k);
  float y[480];
  memcpy(y, in, sizeof y);
  kid_mode_mix_process(k, y, 480, 1, RATE, T0 + 10 * 1000000000ull);
  int sil = 1;
  for (int i = 0; i < 480; i++) sil &= y[i] == 0.0f;
  // Channel change: restarts (silence again), never reads the old layout.
  float z[480 * 2];
  for (int i = 0; i < 960; i++) z[i] = 0.5f;
  kid_mode_mix_process(k, z, 480, 2, RATE, T0 + 11 * 1000000000ull);
  for (int i = 0; i < 960; i++) sil &= z[i] == 0.0f;
  CHECK(sil);
  // A config over the limits clamps: delay 1500 ms, pre <= delay.
  kid_mode_destroy(k);
  c = base_cfg(NULL);
  c.mix_delay_ms = 99999;
  c.mix_pre_ms = 99999;
  k = kid_mode_create(&c);
  KidStats st;
  kid_mode_stats(k, &st);
  CHECK(st.mix_delay_ms == 1500);
  kid_mode_destroy(k);
  free(in), free(out);
  printf("T22 mix delay 0 (live duck %.1f dB) / reset / layout change / clamps\n", att);
}

// Fresh voices first, and long enough

// T23: 40 long-running voices like speech (music, ambience, loops, opened 3 s before, decoding first in every tick) and the line's own clip (opened
// 40 ms before the subtitle, decoding last): the clip must be claimed at its first decode after the event and muted for the whole line; at most one
// of the others takes the other claim, and only after the 200 ms grace.
static void t23_a2_fresh_first(void) {
  const uint64_t MS = 1000000ull, t = 80000 * MS;
  enum { NST = 40 };
  const size_t chunk = RATE / 50;
  float buf[RATE / 50];
  LogCap lc = {0};
  KidConfig c = clk_cfg(&lc);
  c.audio = KID_AUDIO_MUTE;
  KidMode *k = kid_mode_create(&c);
  static KidVoice st[NST];
  KidVoice dlg;
  for (int i = 0; i < NST; i++) {
    memset(&st[i], 0, sizeof st[i]);
    kid_voice_open(k, &st[i], RATE, 1, t - 3000 * MS + (uint64_t)i * MS);
  }
  memset(&dlg, 0, sizeof dlg);
  int dlg_open = 0, dlg_masked_from = -1, dlg_leak = 0, stale_early = 0;
  for (uint64_t now = t - 3000 * MS, step = 0; now < t + 4000 * MS; now += 20 * MS, step++) {
    if (now == t) kid_mode_subtitle_event(k, t, 40);  // 500 + 40 * 85 = 3.9 s
    g_clk = now;
    for (int i = 0; i < NST; i++) {
      gen_mix3(buf, chunk, 1, 0.2f, step * chunk, SPEECH_HZ);
      kid_mode_audio_process_f32(k, &st[i], buf, (uint32_t)chunk);
    }
    if (!dlg_open && now >= t - 40 * MS) {
      kid_voice_open(k, &dlg, RATE, 1, t - 40 * MS);
      kid_voice_key(k, &dlg, 'O', PKT_B, sizeof PKT_B);
      dlg_open = 1;
    }
    if (dlg_open) {
      gen_mix3(buf, chunk, 1, 0.2f, step * chunk, SPEECH_HZ);
      kid_mode_audio_process_f32(k, &dlg, buf, (uint32_t)chunk);
      int silent = 1;
      for (size_t i = 0; i < chunk; i++) silent &= buf[i] == 0.0f;
      if (now >= t + 20 * MS && now + 20 * MS < t + 3900 * MS) {  // first post-event decode .. line end
        if (silent && dlg_masked_from < 0) dlg_masked_from = (int)((int64_t)(now - t) / (int64_t)MS);
        dlg_leak += !silent;
      }
    }
    if (now == t + 100 * MS)
      for (int i = 0; i < NST; i++) stale_early += claimed(&st[i]);
  }
  int stale_claims = 0;
  KidStats s;
  kid_mode_stats(k, &s);
  stale_claims = (int)s.a2 - (dlg_masked_from >= 0);
  CHECKF(dlg_masked_from == 20 && dlg_leak == 0, "dialogue voice masked from t+%d ms, %d unmasked 20 ms blocks",
         dlg_masked_from, dlg_leak);
  CHECKF(stale_early == 0, "%d stale voices claimed inside the grace", stale_early);
  CHECKF(s.a2 == 2 && s.a2_fresh == 1 && stale_claims == 1, "a2 %u fresh %u", s.a2, s.a2_fresh);
  CHECK(log_count(&lc, "[KID-A2] ev=1 claim codec=O ch=1 rate=48000 delta_ms=-40 played_ms=40 speech=") == 1);
  CHECK(log_count(&lc, " fresh") == 1 && log_count(&lc, "delta_ms=-3") == 1 && log_count(&lc, " stale") == 1);
  // a2_unclaimed: an event no voice answered is counted when the next one arrives.
  kid_mode_subtitle_event(k, t + 60000 * MS, 10);
  kid_mode_subtitle_event(k, t + 70000 * MS, 10);
  kid_mode_stats(k, &s);
  CHECKF(s.a2_unclaimed == 1, "a2_unclaimed %u", s.a2_unclaimed);
  kid_mode_log_stats(k);
  CHECK(log_count(&lc, "a2_fresh=1 a2_unclaimed=1") == 1);
  kid_mode_destroy(k);
  printf("T23 A2 fresh-first: dialogue masked from t+%d ms (leaks %d), stale claims %d, a2 %u\n", dlg_masked_from,
         dlg_leak, stale_claims, s.a2);
}

// T24: a line of 69 B is spoken for about 5 s (14 characters a second and pauses). A word at t + 4.6 s (1 kHz + 5 kHz burst) must be ducked by the
// final mix.
static void t24_line_len(void) {
  CHECK(kid_line_dur_ns(0) == 2000000000ull && kid_line_dur_ns(10) == 2000000000ull);
  CHECK(kid_line_dur_ns(69) == 6365000000ull && kid_line_dur_ns(137) == 12000000000ull);
  CHECK(kid_line_dur_ns((size_t)-1) == 12000000000ull && kid_line_dur_ns(100000) == 12000000000ull);
  const size_t n = RATE * 7, ev = RATE / 2, dn = RATE * 400 / 1000;
  const size_t w0 = ev + RATE * 4600 / 1000, w1 = w0 + RATE * 400 / 1000;  // the word: [t + 4.6 s, t + 5.0 s)
  float *in = calloc(n, sizeof(float)), *out = malloc(n * sizeof(float));
  for (size_t i = w0; i < w1; i++)
    in[i] = 0.2f * sinf(2.0f * 3.14159265f * 1000.0f * (float)i / RATE) + 0.2f * sinf(2.0f * 3.14159265f * 5000.0f * (float)i / RATE);
  KidConfig c = base_cfg(NULL);
  c.mix_tone = 0.0f;
  KidMode *k = kid_mode_create(&c);
  const size_t blk[2] = {480, 441}, at[1] = {ev}, len[1] = {69};
  mix_run(k, in, out, n, 1, blk, 2, at, len, 1);
  double a1k = 10.0 * log10(goertzel_pow(in, 1, w0, w1, 1000.0) / goertzel_pow(out + dn, 1, w0, w1, 1000.0));
  double a5k = 10.0 * log10(goertzel_pow(in, 1, w0, w1, 5000.0) / goertzel_pow(out + dn, 1, w0, w1, 5000.0));
  CHECKF(a1k >= 40.0 && a5k >= 20.0, "word at t + 4.6 s of a 69 B line: 1 kHz -%.1f dB, 5 kHz -%.1f dB", a1k, a5k);
  kid_mode_destroy(k);
  free(in), free(out);
  printf("T24 line length: 69 B line -> %.2f s; word at t+4.6 s ducked 1 kHz -%.1f dB, 5 kHz -%.1f dB\n",
         (double)kid_line_dur_ns(69) / 1e9, a1k, a5k);
}

// Nothing is bleeped that needs no bleep: sounds that are not speech, and only the word's own time

// Hiss, always the same (uniform LCG noise through a 6 kHz one-pole low-pass, at 32 kHz): the band-pass lets about 0.34-0.39 of it through, within
// the 0.26-0.37 that the game's effects (engines, impacts, wind) show.
typedef struct { uint32_t s; float y, a; } Hiss;
static float hiss_next(Hiss *p) {
  p->s = p->s * 1664525u + 1013904223u;
  const float w = (float)(p->s >> 8) / 8388608.0f - 1.0f;
  p->y = p->a * p->y + (1.0f - p->a) * w;
  return p->y * 0.5f;
}

// T25: a fresh mono 32 kHz hiss voice opened with the line is never claimed; a fresh mono speech voice is. --neg OLD_SPEECH (mono bar 0.25).
static void t25_speech_gate(void) {
  const uint64_t MS = 1000000ull, t = 90000 * MS;
  const uint32_t R = 32000, chunk = R / 50;
  LogCap lc = {0};
  KidConfig c = clk_cfg(&lc);
  c.audio = KID_AUDIO_MUTE;
  c.audio_diag = 1;
  KidMode *k = kid_mode_create(&c);
  KidVoice sfx, sp;
  memset(&sfx, 0, sizeof sfx);
  memset(&sp, 0, sizeof sp);
  kid_voice_open(k, &sfx, R, 1, t - 5 * MS);
  kid_voice_key(k, &sfx, 'X', PKT_A, sizeof PKT_A);
  kid_voice_open(k, &sp, R, 1, t - 5 * MS);
  kid_voice_key(k, &sp, 'X', PKT_B, sizeof PKT_B);
  Hiss pk = {12345u, 0.0f, expf(-2.0f * 3.14159265f * 6000.0f / (float)R)};
  float a[640], b[640];
  int sfx_touched = 0, sp_muted = 0;
  float ratio = -1.0f;
  for (uint64_t now = t - 5 * MS, step = 0; now < t + 1500 * MS; now += 20 * MS, step++) {
    if (step == 1) kid_mode_subtitle_event(k, t + 15 * MS, 30);
    g_clk = now;
    for (uint32_t i = 0; i < chunk; i++) {
      a[i] = hiss_next(&pk);
      const double tt = (double)(step * chunk + i) / R;
      b[i] = 0.1f * (float)(sin(6.2831853 * 500 * tt) + sin(6.2831853 * 1000 * tt) + sin(6.2831853 * 2000 * tt));
    }
    float a0[640];
    memcpy(a0, a, sizeof a);
    kid_mode_audio_process_f32(k, &sfx, a, chunk);
    kid_mode_audio_process_f32(k, &sp, b, chunk);
    sfx_touched += memcmp(a, a0, sizeof a) != 0;
    sp_muted += b[chunk / 2] == 0.0f;
    if (step == 20) ratio = sfx.speech_rms / sfx.dmx_rms;
  }
  KidStats st;
  kid_mode_stats(k, &st);
  CHECKF(ratio > 0.25f && ratio < 0.42f, "hiss SFX speech share %.2f (r86_64 SFX claims: 0.26-0.37)", (double)ratio);
  CHECKF(sfx_touched == 0, "mono 32 kHz SFX voice masked in %d blocks", sfx_touched);
  CHECKF(sp_muted >= 50, "speech voice muted in %d blocks", sp_muted);
  CHECK(st.a2 == 1 && st.a2_fresh == 1);
  CHECK(log_count(&lc, " sfx") == 1 && log_count(&lc, " match") == 1);
  kid_mode_destroy(k);
  printf("T25 A2 speech gate: mono 32 kHz hiss SFX share %.2f -> not claimed (bar %.2f); speech voice claimed\n",
         (double)ratio, (double)KID_A2_SPEECH);
}

// T26: the window model (pure). Every word of a 1..160-unit line spoken at 55..100 ms per unit, 0..450 ms ahead of
// the subtitle, lies inside its window (up to the whole-line horizon); single words in long lines get short windows.
static void t26_word_window_model(void) {
  const int64_t MS = 1000000;
  static const int64_t rates[] = {55, 70, 85, 100}, leads[] = {0, 200, 450};
  long misses = 0, cases = 0;
  for (uint32_t S = 1; S <= 160; S++)
    for (uint32_t w = 1; w <= 9 && w <= S; w += 4)
      for (uint32_t s0 = 0; s0 + w <= S; s0++) {
        int64_t lo, hi;
        kid_word_window_ns(S, S, s0, s0 + w, 350, &lo, &hi);
        const int64_t full = (int64_t)kid_line_dur_ns(S);
        for (size_t r = 0; r < sizeof rates / sizeof rates[0]; r++)
          for (size_t l = 0; l < sizeof leads / sizeof leads[0]; l++) {
            const int64_t on = (int64_t)s0 * rates[r] * MS - leads[l] * MS, off = (int64_t)(s0 + w) * rates[r] * MS;
            if (off > full || on < -350 * MS) continue;  // past the whole-line horizon / before the delay line
            cases++;
            if (on < lo || off > hi) {
              if (misses++ < 5)
                fprintf(stderr, "  S=%u [%u,%u) r=%lld lead=%lld: word [%lld,%lld] ms, window [%lld,%lld] ms\n", S, s0,
                        s0 + w, (long long)rates[r], (long long)leads[l], (long long)(on / MS), (long long)(off / MS),
                        (long long)(lo / MS), (long long)(hi / MS));
            }
          }
      }
  CHECKF(misses == 0, "%ld of %ld word timings outside their window", misses, cases);
  int64_t lo, hi, lo2, hi2, lo3, hi3, lo4, hi4;
  kid_word_window_ns(70, 70, 0, 5, 350, &lo, &hi);     // one word at the start of a 70 B line
  kid_word_window_ns(70, 70, 65, 70, 350, &lo2, &hi2); // ... at the end
  kid_word_window_ns(70, 70, 33, 38, 350, &lo3, &hi3); // ... in the middle
  kid_word_window_ns(16, 16, 6, 11, 350, &lo4, &hi4);  // a 16 B line: about the whole line (to its end)
  CHECKF(lo == -350 * MS && hi - lo <= 1800 * MS, "start word [%lld, %lld] ms", (long long)(lo / MS), (long long)(hi / MS));
  CHECKF(hi2 == (int64_t)kid_line_dur_ns(70) && hi2 - lo2 <= 3500 * MS, "end word [%lld, %lld] ms", (long long)(lo2 / MS),
         (long long)(hi2 / MS));
  CHECKF(hi3 - lo3 <= 3500 * MS, "middle word [%lld, %lld] ms", (long long)(lo3 / MS), (long long)(hi3 / MS));
  CHECKF(lo4 <= 0 && hi4 == (int64_t)kid_line_dur_ns(16), "16 B line [%lld, %lld] ms", (long long)(lo4 / MS),
         (long long)(hi4 / MS));
  int64_t wl, wh;  // no positions / bad positions: the whole line
  kid_word_window_ns(70, 0, 0, 0, 350, &wl, &wh);
  CHECK(wl == -350 * MS && wh == (int64_t)kid_line_dur_ns(70));
  kid_word_window_ns(70, 70, 10, 80, 350, &wl, &wh);
  CHECK(wl == -350 * MS && wh == (int64_t)kid_line_dur_ns(70));
  printf("T26 word windows: %ld timings covered; 70 B line start [%lld, %lld] mid [%lld, %lld] end [%lld, %lld] ms "
         "(whole line [-350, %lld])\n",
         cases, (long long)(lo / MS), (long long)(hi / MS), (long long)(lo3 / MS), (long long)(hi3 / MS),
         (long long)(lo2 / MS), (long long)(hi2 / MS), (long long)(kid_line_dur_ns(70) / 1000000));
}

// Runs a 1 kHz line through the final mix with one subtitle event at frame ev (masking `line` right before it, as the
// runtime's H1 hook does, unless whole) and returns the first / last output frame that differs from the delayed input
// (relative to ev, in ms), and the ducked ms.
static void mix_line(KidMode *k, const char *line, int whole, double *first_ms, double *last_ms, uint64_t *ducked) {
  const size_t n = RATE * 9, ev = RATE / 2, dn = RATE * 400 / 1000;
  float *in = malloc(n * sizeof(float)), *out = malloc(n * sizeof(float));
  for (size_t i = 0; i < n; i++) in[i] = 0.2f * sinf(2.0f * 3.14159265f * 1000.0f * (float)i / RATE);
  const size_t L = strlen(line);
  char buf[256];
  memcpy(buf, line, L + 1);
  for (size_t o = 0; o < n;) {
    size_t f = 480 < n - o ? 480 : n - o;
    if (ev >= o && ev < o + f) {
      if (whole) {
        kid_mode_subtitle_event_info(k, frame_ns(ev), L, NULL);
      } else {
        size_t m = kid_mode_mask_utf8_inplace(k, buf, L);
        CHECK(m > 0);
        kid_mode_subtitle_event(k, frame_ns(ev), L);
      }
    }
    memcpy(out + o, in + o, f * sizeof(float));
    kid_mode_mix_process(k, out + o, (uint32_t)f, 1, RATE, frame_ns(o));
    o += f;
  }
  long a = -1, b = -1;
  for (size_t i = dn; i < n; i++)
    if (out[i] != in[i - dn]) {
      if (a < 0) a = (long)i;
      b = (long)i;
    }
  *first_ms = a < 0 ? 0 : (double)(a - (long)dn - (long)ev) * 1000.0 / RATE;
  *last_ms = b < 0 ? 0 : (double)(b - (long)dn - (long)ev) * 1000.0 / RATE;
  KidStats st;
  kid_mode_stats(k, &st);
  *ducked = st.mix_ducked_ms;
  free(in), free(out);
}

// T27: a word's own window from end to end (mask -> thread-local record -> event -> final mix and per-voice A2). One swear
// at the start / end of a ~70 B line ducks only its window; the whole-line window (no positions) is kept as the
// fallback. --neg NO_LOCAL.
static const char *const LINE_START = "Fuck! I told you to stay away from the docks tonight, nobody listens.";
static const char *const LINE_END = "I told you to stay away from the docks tonight, nobody listens, shit.";
static void t27_localized(void) {
  const double ramp_ms = 8.0 + 1000.0 / RATE;
  double f[3], l[3];
  uint64_t d[3];
  int64_t lo[2], hi[2];
  for (int i = 0; i < 3; i++) {
    KidConfig c = base_cfg(NULL);
    c.mix_tone = 0.0f;
    KidMode *k = kid_mode_create(&c);
    const char *line = i == 1 ? LINE_END : LINE_START;
    if (i < 2) {  // expected window from the recorded positions
      char b[256];
      KidMaskInfo info;
      snprintf(b, sizeof b, "%s", line);
      CHECK(kid_mode_mask_utf8_info(k, b, strlen(b), &info) == 1 && info.n == 1 && info.severe == 1);
      CHECK(info.spoken == strlen(line));
      kid_word_window_ns(strlen(line), info.spoken, info.span[0].s0, info.span[0].s1, c.mix_pre_ms, &lo[i], &hi[i]);
    }
    mix_line(k, line, i == 2, &f[i], &l[i], &d[i]);
    KidStats st;
    kid_mode_stats(k, &st);
    CHECK(st.a2_events == 1 && st.mix_windows == 1 && st.a2_local == (i < 2 ? 1u : 0u));
    kid_mode_destroy(k);
  }
  CHECK(strlen(LINE_START) >= 65 && strlen(LINE_START) <= 75 && strlen(LINE_END) == strlen(LINE_START));
  const double full = (double)kid_line_dur_ns(strlen(LINE_START)) / 1e6;
  for (int i = 0; i < 2; i++)
    CHECKF(fabs(f[i] - ((double)lo[i] / 1e6 - ramp_ms)) <= 1.0 && fabs(l[i] - ((double)hi[i] / 1e6 + ramp_ms)) <= 1.0,
           "line %d: ducked [%.1f, %.1f] ms, window [%.1f, %.1f] ms", i, f[i], l[i], (double)lo[i] / 1e6,
           (double)hi[i] / 1e6);
  CHECKF(d[0] <= 1800 && d[1] <= 3500, "localized ducks: start word %llu ms, end word %llu ms",
         (unsigned long long)d[0], (unsigned long long)d[1]);
  CHECKF(fabs(f[2] + 350.0 + ramp_ms) <= 1.0 && fabs(l[2] - full - ramp_ms) <= 1.0 && d[2] >= 6700,
         "whole line: ducked [%.1f, %.1f] ms (%llu ms)", f[2], l[2], (unsigned long long)d[2]);
  {  // per-voice A2: the dialogue voice of LINE_END is muted only inside the end word's window
    const uint64_t MS = 1000000ull, t = 120000 * MS;
    KidConfig c = clk_cfg(NULL);
    c.audio = KID_AUDIO_MUTE;
    KidMode *k = kid_mode_create(&c);
    char b[256];
    snprintf(b, sizeof b, "%s", LINE_END);
    KidMaskInfo info;
    kid_mode_mask_utf8_info(k, b, strlen(b), &info);
    int64_t wlo, whi;
    kid_word_window_ns(strlen(b), info.spoken, info.span[0].s0, info.span[0].s1, c.mix_pre_ms, &wlo, &whi);
    snprintf(b, sizeof b, "%s", LINE_END);
    size_t frames = RATE * 8;
    float *x = malloc(frames * sizeof(float)), *in = malloc(frames * sizeof(float));
    gen_mix3(in, frames, 1, 0.3f, 0, SPEECH_HZ);
    memcpy(x, in, frames * sizeof(float));
    KidVoice v;
    memset(&v, 0, sizeof v);
    kid_voice_open(k, &v, RATE, 1, t - 40 * MS);
    const size_t pre = RATE * 40 / 1000;
    run_voice(k, &v, x, 1, 0, pre, t - 40 * MS);
    kid_mode_mask_utf8_inplace(k, b, strlen(b));
    kid_mode_subtitle_event(k, t, strlen(b));
    run_voice(k, &v, x, 1, pre, frames, t);
    const size_t a0 = pre + (size_t)(wlo / 1000) * RATE / 1000000, a1 = pre + (size_t)(whi / 1000) * RATE / 1000000;
    int clean_before = 1, muted = 1, clean_after = 1;
    for (size_t i = 0; i + RATE / 1000 < a0; i++) clean_before &= x[i] == in[i];
    for (size_t i = a0 + RATE / 100; i + RATE / 100 < a1; i++) muted &= x[i] == 0.0f;
    for (size_t i = a1 + RATE / 1000; i < frames; i++) clean_after &= x[i] == in[i];
    CHECKF(clean_before && muted && clean_after, "voice: clean before %d muted %d clean after %d (window [%lld, %lld] ms)",
           clean_before, muted, clean_after, (long long)(wlo / 1000000), (long long)(whi / 1000000));
    free(x), free(in);
    kid_mode_destroy(k);
  }
  {  // the thread-local record is used once, only for the same KidMode and length
    KidConfig c = base_cfg(NULL);
    KidMode *k = kid_mode_create(&c), *k2 = kid_mode_create(&c);
    char b[128];
    snprintf(b, sizeof b, "%s", LINE_END);
    kid_mode_mask_utf8_inplace(k, b, strlen(b));
    kid_mode_subtitle_event(k2, 1000, strlen(b));     // other KidMode: whole line, record dropped
    kid_mode_subtitle_event(k, 2000, strlen(b));      // record already dropped: whole line
    snprintf(b, sizeof b, "%s", LINE_END);
    kid_mode_mask_utf8_inplace(k, b, strlen(b));
    kid_mode_subtitle_event(k, 3000, strlen(b) - 1);  // other length: whole line
    snprintf(b, sizeof b, "%s", LINE_END);
    kid_mode_mask_utf8_inplace(k, b, strlen(b));
    kid_mode_subtitle_event(k, 4000, strlen(b));      // matches: localized
    KidStats s1, s2;
    kid_mode_stats(k, &s1);
    kid_mode_stats(k2, &s2);
    CHECKF(s1.a2_events == 3 && s1.a2_local == 1 && s2.a2_local == 0, "events %u local %u / %u", s1.a2_events,
           s1.a2_local, s2.a2_local);
    kid_mode_destroy(k2);
    kid_mode_destroy(k);
  }
  printf("T27 localized: 70 B line, swear at start ducks %llu ms [%.0f, %.0f], at end %llu ms [%.0f, %.0f]; whole "
         "line %llu ms\n",
         (unsigned long long)d[0], f[0], l[0], (unsigned long long)d[1], f[1], l[1], (unsigned long long)d[2]);
}

// T28: the mild tier and false positives. "What the hell is this crap?" masks the text but raises no audio event;
// a line with a mild and a severe word gets the severe word's window only; "@strict" restores audio for mild words.
// --neg MILD_AUDIO.
static void t28_mild_tier(void) {
  double f, l;
  uint64_t d;
  {
    KidConfig c = base_cfg(NULL);
    c.mix_tone = 0.0f;
    KidMode *k = kid_mode_create(&c);
    CHECK(mask_eq(k, "What the hell is this crap? Bloody bugger, piss off.", "What the h*** is this c***? B***** b*****, p*** off."));
    mix_line(k, "What the hell is this crap?", 0, &f, &l, &d);
    KidStats st;
    kid_mode_stats(k, &st);
    CHECKF(d == 0 && st.mix_windows == 0 && st.a2_mild == 1, "mild-only line: ducked %llu ms, windows %u, mild %u",
           (unsigned long long)d, st.mix_windows, st.a2_mild);
    kid_mode_destroy(k);
  }
  {  // severe word at the start, mild at the end: only the start is ducked
    KidConfig c = base_cfg(NULL);
    c.mix_tone = 0.0f;
    KidMode *k = kid_mode_create(&c);
    const char *line = "Fucking idiot, get in the car right now before they see us, damn it!";
    char b[128];
    KidMaskInfo info;
    snprintf(b, sizeof b, "%s", line);
    CHECK(kid_mode_mask_utf8_info(k, b, strlen(b), &info) == 2 && info.n == 2 && info.severe == 1 &&
          info.span[0].mild == 0 && info.span[1].mild == 1);
    mix_line(k, line, 0, &f, &l, &d);
    CHECKF(l < 1700.0 && d <= 2100, "severe + mild line: ducked to %.0f ms (%llu ms)", l, (unsigned long long)d);
    kid_mode_destroy(k);
  }
  {  // "@strict": mild words are full entries (text and audio)
    char path[512];
    snprintf(path, sizeof path, "%s/words_strict.txt", g_tmp);
    write_file(path, "@strict\n", 8);
    KidConfig c = base_cfg(NULL);
    c.words_path = path;
    c.mix_tone = 0.0f;
    KidMode *k = kid_mode_create(&c);
    mix_line(k, "What the hell is this crap?", 0, &f, &l, &d);
    KidStats st;
    kid_mode_stats(k, &st);
    CHECKF(d > 1000 && st.a2_mild == 0, "@strict mild line: ducked %llu ms", (unsigned long long)d);
    kid_mode_destroy(k);
    unlink(path);
  }
  {  // none of the real words around the list is masked (substrings, suffix rules, the words allowed by name)
    KidConfig c = base_cfg(NULL);
    KidMode *k = kid_mode_create(&c);
    static const char *const clean[] = {
        "class classic classy pass passenger passing assassin assassins assume assault assess assessed assets",
        "bass bassoon brass grass glasses embassy harass massage molasses Massachusetts Sussex Essex Assam",
        "hello shell shellfish Hellenic Michelle shellac scrap scrape scrapbook crapshoot dammed damask",
        "cocktail cockpit cockroach peacock Hitchcock Hancock Dickens Dickinson dickers Scunthorpe cumin cumulus",
        "document documents analysis therapist pricked pricking pricker prickly dicky shiitake hoedown hoeing hoed",
        "title titanic titter arsenal Arsenal snigger niggardly spicy spices tardy retarder retarding mishit",
        "this sucks, screw it, oh my god, jesus, darn, heck, butt, fart, poop, stupid, idiot, shut up",
        "Whiskey Hotel Golf Kilo Uniform Foxtrot Charlie Kickass? no: kick the ball, pass the bass, grab my gloves",
    };
    for (size_t i = 0; i < sizeof clean / sizeof clean[0]; i++) {
      size_t m = 0;
      char *o = mask_dup(k, clean[i], &m);
      int ok = strcmp(o, clean[i]) == 0 || (i == 7 && m == 1);  // "Kickass" is a listed word, the rest is clean
      CHECKF(ok, "false positive: \"%s\" -> \"%s\"", clean[i], o);
      free(o);
    }
    kid_mode_destroy(k);
  }
  printf("T28 mild tier: mild-only line text-masked, no audio; severe + mild line ducks the severe word only; "
         "@strict restores audio; 0 false positives\n");
}

// T29: the bleep tone. Full level (mix_tone) for the first 1.2 s of a continuous duck, eased to 35% over 0.4 s, no
// clicks at the window edges or through the ease. --neg TONE_FLAT.
static void t29_tone_ease(void) {
  const size_t n = RATE * 8, dn = RATE * 400 / 1000, ev = RATE / 2;
  float *in = calloc(n, sizeof(float)), *out = malloc(n * sizeof(float));
  KidConfig c = base_cfg(NULL);
  KidMode *k = kid_mode_create(&c);
  const size_t blk[2] = {480, 333}, at[1] = {ev}, len[1] = {50};  // whole line: [-350 ms, 4.75 s]
  mix_run(k, in, out, n, 1, blk, 2, at, len, 1);
  float early = 0, late = 0, step = 0;
  const size_t o0 = dn + ev;  // output frame of the event
  for (size_t i = o0; i < o0 + RATE; i++) early = fabsf(out[i]) > early ? fabsf(out[i]) : early;
  for (size_t i = o0 + RATE * 2; i < o0 + RATE * 4; i++) late = fabsf(out[i]) > late ? fabsf(out[i]) : late;
  for (size_t i = 1; i < n; i++) {
    float s = fabsf(out[i] - out[i - 1]);
    step = s > step ? s : step;
  }
  const float A = c.mix_tone, lim = A * 2.0f * 3.14159265f * 1000.0f / RATE * 1.02f;
  CHECKF(early > A * 0.98f && early <= A * 1.001f, "tone level early %f (mix_tone %f)", (double)early, (double)A);
  CHECKF(late > A * 0.34f && late < A * 0.36f, "tone level after 2 s %f (want %f)", (double)late, (double)(A * 0.35f));
  CHECKF(step <= lim, "tone max step %f (limit %f)", (double)step, (double)lim);
  kid_mode_destroy(k);
  free(in), free(out);
  printf("T29 tone: %.4f for the first 1.2 s, %.4f after the ease, max step %.5f (pure-tone limit %.5f)\n",
         (double)early, (double)late, (double)step, (double)lim);
}

// T13 keys

static void t13_keys(void) {
  CHECK(kid_fnv1a64(KID_FNV_SEED, "", 0) == 0xcbf29ce484222325ull);
  CHECK(kid_fnv1a64(KID_FNV_SEED, "a", 1) == 0xaf63dc4c8601ec8cull);
  CHECK(kid_fnv1a64(KID_FNV_SEED, "foobar", 6) == 0x85944171f73967e8ull);
  CHECK(kid_fnv1a64(kid_fnv1a64(KID_FNV_SEED, "foo", 3), "bar", 3) == 0x85944171f73967e8ull);
  uint8_t pkt[2048];
  for (int i = 0; i < 2048; i++) pkt[i] = (uint8_t)(i * 7 + 3);
  uint64_t k0 = kid_clip_key('X', 2, 48000, pkt, sizeof pkt);
  const uint8_t hdr[6] = {'X', 2, 0x80, 0xBB, 0, 0};
  CHECK(k0 == kid_fnv1a64(kid_fnv1a64(KID_FNV_SEED, hdr, 6), pkt, sizeof pkt));
  KidVoice a, b;
  memset(&a, 0, sizeof a), memset(&b, 0, sizeof b);
  kid_voice_open(NULL, &a, 48000, 2, 0);
  kid_voice_open(NULL, &b, 48000, 2, 99);
  kid_voice_key(NULL, &a, 'X', pkt, sizeof pkt);
  kid_voice_key(NULL, &b, 'X', pkt, sizeof pkt);
  CHECK(a.key == b.key && a.key == k0 && a.keyed);
  pkt[1000] ^= 1;
  kid_voice_key(NULL, &b, 'X', pkt, sizeof pkt);
  CHECK(b.key != a.key);
  pkt[1000] ^= 1;
  CHECK(kid_clip_key('O', 2, 48000, pkt, sizeof pkt) != k0);
  CHECK(kid_clip_key('X', 1, 48000, pkt, sizeof pkt) != k0);
  CHECK(kid_clip_key('X', 2, 44100, pkt, sizeof pkt) != k0);
  CHECK(kid_clip_key('X', 2, 48000, pkt, 2047) != k0);
  // Stable constants (any change here invalidates every audio_bleeps.bin and capture directory).
  uint64_t kc = kid_clip_key('O', 2, 48000, PKT_A, sizeof PKT_A);
  const uint8_t hdr2[6] = {'O', 2, 0x80, 0xBB, 0, 0};
  uint64_t h = KID_FNV_SEED;
  for (int i = 0; i < 6; i++) h = (h ^ hdr2[i]) * 0x100000001b3ull;
  for (int i = 0; i < 8; i++) h = (h ^ PKT_A[i]) * 0x100000001b3ull;
  CHECK(kc == h);
  printf("T13 keys (X/2/48000 2048B -> %016llx)\n", (unsigned long long)k0);
}

// T15 capture

static int count_files(const char *dir, const char *suffix) {
  DIR *d = opendir(dir);
  if (!d) return -1;
  int n = 0;
  struct dirent *e;
  while ((e = readdir(d))) {
    size_t L = strlen(e->d_name), S = strlen(suffix);
    if (e->d_name[0] != '.' && L > S && !strcmp(e->d_name + L - S, suffix)) n++;
  }
  closedir(d);
  return n;
}
static int count_lines(const char *path) {
  FILE *f = fopen(path, "r");
  if (!f) return 0;
  int n = 0, c;
  while ((c = fgetc(f)) != EOF) n += c == '\n';
  fclose(f);
  return n;
}

static void t15_capture(void) {
  char dir[512], path[700];
  snprintf(dir, sizeof dir, "%s/cap", g_tmp);
  {  // 3 voices, the 3rd over 120 s
    LogCap lc = {0};
    KidConfig c = base_cfg(&lc);
    c.capture_dir = dir;
    c.audio = KID_AUDIO_MUTE;
    KidMode *k = kid_mode_create(&c);
    enum { R = 8000 };
    KidVoice v[3];
    memset(v, 0, sizeof v);
    int16_t buf[800];
    for (int i = 0; i < 800; i++) buf[i] = (int16_t)(i * 37);
    for (int i = 0; i < 3; i++) {
      uint8_t pkt[4] = {(uint8_t)i, 1, 2, 3};
      kid_voice_open(k, &v[i], R, 1, 0);
      kid_voice_key(k, &v[i], 'X', pkt, sizeof pkt);
      CHECK(v[i].cap_on);
    }
    for (int it = 0; it < 20; it++) kid_mode_audio_process_i16(k, &v[0], buf, 800);  // 2 s
    float fb[800];
    for (int i = 0; i < 800; i++) fb[i] = (float)buf[i] / 32768.0f;
    for (int it = 0; it < 30; it++) kid_mode_audio_process_f32(k, &v[1], fb, 800);  // 3 s
    for (int it = 0; it < 1210; it++) kid_mode_audio_process_i16(k, &v[2], buf, 800);  // 121 s -> dropped
    CHECK(!v[2].cap_on);
    kid_voice_open(k, &v[0], R, 1, 0);  // re-open hands clip 0 to the writer; clip 1 is flushed at destroy
    KidStats st;
    kid_mode_stats(k, &st);
    CHECK(st.drops == 1 && st.keys == 3);
    kid_mode_log_stats(k);
    kid_mode_destroy(k);
    CHECK(count_files(dir, ".wav") == 2);
    snprintf(path, sizeof path, "%s/index.tsv", dir);
    CHECK(count_lines(path) == 2);
    // WAV content: 16-bit, 8 kHz mono, 2 s of the input (pre-mask) round-tripped exactly.
    snprintf(path, sizeof path, "%s/%016llx.wav", dir, (unsigned long long)kid_clip_key('X', 1, R, (uint8_t[]){0, 1, 2, 3}, 4));
    FILE *f = fopen(path, "rb");
    CHECK(f != NULL);
    if (f) {
      uint8_t h[44];
      CHECK(fread(h, 1, 44, f) == 44);
      CHECK(!memcmp(h, "RIFF", 4) && !memcmp(h + 8, "WAVEfmt ", 8) && !memcmp(h + 36, "data", 4));
      uint32_t data = (uint32_t)(h[40] | h[41] << 8 | h[42] << 16 | (uint32_t)h[43] << 24);
      uint32_t rate = (uint32_t)(h[24] | h[25] << 8 | h[26] << 16);
      CHECK(data == 2 * R * 2 && rate == R && h[22] == 1 && h[34] == 16);
      int16_t s[800];
      CHECK(fread(s, 2, 800, f) == 800);
      CHECK(!memcmp(s, buf, sizeof s));
      fclose(f);
    }
    // Keys already on disk are not captured again.
    k = kid_mode_create(&c);
    memset(v, 0, sizeof v);
    kid_voice_open(k, &v[0], R, 1, 0);
    kid_voice_key(k, &v[0], 'X', (uint8_t[]){0, 1, 2, 3}, 4);
    CHECK(!v[0].cap_on);
    kid_mode_destroy(k);
  }
  rm_tree(dir);
  {  // size cap: capture_max_gb (XNATIVE_KID_CAPTURE_MAX_GB) tiny -> first clip over the cap stops capture, logs once
    LogCap lc = {0};
    KidConfig c = base_cfg(&lc);
    c.capture_dir = dir;
    c.capture_max_gb = 0.000001;  // ~1 KiB
    KidMode *k = kid_mode_create(&c);
    KidVoice v;
    memset(&v, 0, sizeof v);
    int16_t buf[8000] = {0};
    for (int i = 0; i < 3; i++) {
      uint8_t pkt[2] = {(uint8_t)i, 7};
      kid_voice_open(k, &v, 8000, 1, 0);
      kid_voice_key(k, &v, 'O', pkt, sizeof pkt);
      kid_mode_audio_process_i16(k, &v, buf, i == 0 ? 100 : 8000);
    }
    kid_mode_destroy(k);
    CHECK(count_files(dir, ".wav") == 1);
    CHECK(log_count(&lc, "cap reached") == 1);
  }
  rm_tree(dir);
  printf("T15 capture\n");
}

// T16 counters of the heartbeat line

static void t16_counters(void) {
  LogCap lc = {0};
  KidConfig c = base_cfg(&lc);
  KidMode *k = kid_mode_create(&c);
  KidStats st;
  kid_mode_stats(k, &st);
  CHECK(st.lines == 0 && st.masked_lines == 0 && st.masked_words == 0 && st.a2_events == 0);
  kid_mode_text_line(k, 0);
  kid_mode_text_line(k, 3);
  kid_mode_text_line(k, 1);
  kid_mode_subtitle_event(k, 1000, 10);
  kid_mode_subtitle_event(k, 2000, 10);
  kid_mode_text_line(NULL, 5);  // no-op
  kid_mode_stats(k, &st);
  CHECK(st.lines == 3 && st.masked_lines == 2 && st.masked_words == 4 && st.a2_events == 2);
  kid_mode_log_stats(k);
  CHECK(log_count(&lc, "[KID] keys=0 a1_hits=0 a2=0 cap=0 drops=0 lines=3 masked=2 words=4 a2_ev=2 a2_skip=0 "
                       "mix_delay_ms=400 mix_windows=0 mix_ducked_ms=0") == 1);
  kid_mode_destroy(k);
  KidConfig d;
  kid_config_init(&d);
  CHECK(d.a2_pre_ms == 10000 && d.a2_post_ms == 600 && d.a2_max_voices == 2 && d.audio == KID_AUDIO_BLEEP &&
        d.audio_diag == 0 && d.mix_delay_ms == 400 && d.mix_pre_ms == 350 && d.mix_ramp_ms == 8 && d.mix_tone == 0.03f);
  printf("T16 counters\n");
}

static void audio_mix_tests(void) {
  t12_a2();
  t17_a2_crowd();
  t18_mix_off();
  t19_mix_retro();
  t20_mix_ramp();
  t21_mix_multi();
  t22_mix_delay0_reset();
  t23_a2_fresh_first();
  t24_line_len();
  t25_speech_gate();
  t26_word_window_model();
  t27_localized();
  t28_mild_tier();
  t29_tone_ease();
}

// --neg: each fault takes one part of the voice rules or of the filter out; the audio tests must fail under every one.
static int run_neg(void) {
  static const struct { unsigned bit; const char *name; } negs[] = {
      {KID_NEG_NO_PRE, "NO_PRE"},   {KID_NEG_NO_BAND, "NO_BAND"},     {KID_NEG_NO_RAMP, "NO_RAMP"},
      {KID_NEG_NO_CAP, "NO_CAP"},   {KID_NEG_NO_SPEECH, "NO_SPEECH"}, {KID_NEG_NO_ACTIVE, "NO_ACTIVE"},
      {KID_NEG_NO_FRESH, "NO_FRESH"}, {KID_NEG_OLD_BAND, "OLD_BAND"}, {KID_NEG_OLD_LINE, "OLD_LINE"},
      {KID_NEG_NO_LOCAL, "NO_LOCAL"}, {KID_NEG_OLD_SPEECH, "OLD_SPEECH"}, {KID_NEG_MILD_AUDIO, "MILD_AUDIO"},
      {KID_NEG_TONE_FLAT, "TONE_FLAT"},
  };
  // The first 9 are counted as "ALL 9/9 caught", which ./xn's kid_mode gate expects; the others have a line of their own. rc 1 (expected) only when
  // all of them are caught.
  enum { NEG_OLD = 9 };
  unsigned caught = 0, caught_old = 0, total = (unsigned)(sizeof negs / sizeof negs[0]);
  tmp_init();
  for (unsigned i = 0; i < total; i++) {
    g_kid_neg = negs[i].bit;
    g_fail = 0;
    FILE *saved = stderr;
    stderr = fopen("/dev/null", "w");
    audio_mix_tests();
    fclose(stderr);
    stderr = saved;
    printf("neg %-10s failed_checks=%d -> %s\n", negs[i].name, g_fail, g_fail ? "caught" : "MISSED");
    caught += g_fail > 0;
    caught_old += g_fail > 0 && i < NEG_OLD;
  }
  g_kid_neg = 0;
  rm_tree(g_tmp);
  if (caught_old == NEG_OLD) printf("test_kid_mode --neg: ALL %u/%u caught\n", caught_old, (unsigned)NEG_OLD);
  else printf("test_kid_mode --neg: MISSED %u of %u\n", NEG_OLD - caught_old, (unsigned)NEG_OLD);
  const unsigned caught_new = caught - caught_old, total_new = total - NEG_OLD;
  if (caught_new == total_new) printf("test_kid_mode --neg R86-65: ALL %u/%u caught\n", caught_new, total_new);
  else printf("test_kid_mode --neg R86-65: MISSED %u of %u\n", total_new - caught_new, total_new);
  return caught == total;  // 1: the negative controls failing is the expected outcome
}

int main(int argc, char **argv) {
  if (argc > 1 && !strcmp(argv[1], "--neg")) return run_neg();
  const char *vectors = argc > 1 ? argv[1] : "tests/unit/kid_mode_vectors.txt";
  tmp_init();
  t1_vectors(vectors);
  t2_markup();
  t3_allow();
  t4_inflections();
  t5_utf8();
  t6_edges();
  t7_user_file();
  t8_loader();
  t9_envelope();
  t10_chunking();
  t11_bleep();
  audio_mix_tests();
  t13_keys();
  t15_capture();
  t16_counters();
  rm_tree(g_tmp);
  printf("test_kid_mode: %d/%d checks pass\n", g_checks - g_fail, g_checks);
  return g_fail ? 1 : 0;
}
