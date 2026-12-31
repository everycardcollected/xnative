// What xn_look_preset.h knows of the game's code around its graphics preset load and how the pieces hang together, and the comparison of the code on
// a made-up copy of it. CPU only: no game, no thunk. Not tested here: that the bytes are the game file's.
#include "xn_look_preset.h"
#include "xn_look_xbs.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

// a made-up copy of the game's code: the call, the stub and the function
typedef struct { uint32_t rva, n; uint8_t b[XN_PRESET_FN_BYTES]; } Blob;
static Blob g_mem[3];
static int g_gone = -1;   // this blob cannot be read
static Blob *blob(uint32_t rva, uint32_t n) {
  for (int i = 0; i < 3; i++)
    if (i != g_gone && rva >= g_mem[i].rva && rva + n <= g_mem[i].rva + g_mem[i].n) return &g_mem[i];
  return NULL;
}
static bool mem_read(void *ctx, uint32_t rva, void *dst, uint32_t n) {
  (void)ctx;
  const Blob *b = blob(rva, n);
  if (b) memcpy(dst, b->b + (rva - b->rva), n);
  return b != NULL;
}
static void mem_make(void) {
  g_gone = -1;
  g_mem[0] = (Blob){XN_PRESET_CALL, 5, {0}}; memcpy(g_mem[0].b, XN_PRESET_CALL_CODE, 5);
  g_mem[1] = (Blob){XN_PRESET_STUB, 5, {0}}; memcpy(g_mem[1].b, XN_PRESET_STUB_CODE, 5);
  g_mem[2] = (Blob){XN_PRESET_FN, XN_PRESET_FN_BYTES, {0}}; memcpy(g_mem[2].b, XN_PRESET_FN_CODE, XN_PRESET_FN_BYTES);
}
static uint32_t le32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint32_t goes(uint32_t at, const uint8_t *insn5) { return at + 5u + le32(insn5 + 1); }   // where a call or jump of five bytes leads
int main(void) {
  const XnPresetIo io = {NULL, mem_read, NULL};
  static const uint8_t fn[] = XN_PRESET_FN_CODE, call[] = XN_PRESET_CALL_CODE, stub[] = XN_PRESET_STUB_CODE;

  // 1. The pieces of the game's code hang together: the call leads to the stub, the stub to the function, the function calls the platform number at the
  //    place of XNATIVE_LOOK_S_GRAPHICS and jumps on to the section lookup.
  CHECK(sizeof fn - 1 == XN_PRESET_FN_BYTES && sizeof call - 1 == 5 && sizeof stub - 1 == 5);
  CHECK(call[0] == 0xe8 && goes(XN_PRESET_CALL, call) == XN_PRESET_STUB);
  CHECK(stub[0] == 0xe9 && goes(XN_PRESET_STUB, stub) == XN_PRESET_FN);
  CHECK(XN_PRESET_PLACE == XN_PRESET_FN + 12 && fn[12] == 0xe8 && goes(XN_PRESET_PLACE, fn + 12) == XN_XBS_PLAT);
  CHECK(XN_XBS_GRAPHICS == 1 && kXnXbsGraphics[0] == XN_PRESET_PLACE);   // the same place the switch arms
  uint8_t row[5];
  xnXbsSiteCode(&kXnXbsSites[xnXbsRow(XN_PRESET_PLACE)], row);
  CHECK(!memcmp(row, fn + 12, 5));                                       // and the table's row has the function's very call
  CHECK(!memcmp(fn + 17, "\x83\xf8\x02", 3));                            // cmp eax, 2
  CHECK(fn[51] == 0xe9 && goes(XN_PRESET_FN + 51, fn + 51) == 0x1d704f0);   // jmp to the section lookup

  // 2. The comparison of the code, on the made-up copy: untouched code passes; one changed byte in a piece, or a piece that cannot be read, names that piece.
  mem_make();
  CHECK(xnPresetCheck(&io) == 0);
  const uint32_t piece[3] = {XN_PRESET_CALL, XN_PRESET_STUB, XN_PRESET_FN};
  for (int p = 0; p < 3; p++) {
    for (uint32_t at = 0; at < g_mem[p].n; at += p == 2 ? 5 : 1) {
      mem_make();
      g_mem[p].b[at] ^= 0x10;
      CHECK(xnPresetCheck(&io) == piece[p]);
    }
    mem_make();
    g_gone = p;
    CHECK(xnPresetCheck(&io) == piece[p]);
  }

  printf("%s xn_look_preset: the pieces of the game's code and their comparison\n", fails ? "FAIL" : "PASS");
  return fails != 0;
}
