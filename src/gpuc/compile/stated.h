// stated.h: buffers whose format and shape are stated for one shader (native ray text only, SHADER_FORM_RT_STATED). A line of src/gfx/form_facts.tsv says the same about the same places and the
// program checks it before every dispatch (exec_form_facts.h); where it doesn't hold today's form runs. So the form made here may take it for granted:
//   a one-channel element of 8, 16 or 32 bits, packed, rows in line inside one GiB, the index compared with the number of rows: one comparison and one access, no look at the format.
//   a table of rows (`row` bytes each): a word at a fixed place in the row, the same way.
// A buffer is named by where the shader finds its description: so many bytes into the table whose address is user word `word`. What a register holds is followed through the program:
// only a description that comes from that place on every way counts, everything else keeps today's text. No C of the compiler in here: tests/unit/test_stated.c.
#ifndef GPUC_STATED_H
#define GPUC_STATED_H
#include <stdint.h>
#include <string.h>

enum { ST_REGS = 106 };   // s0..s105
// what a scalar register holds: nothing known yet on this way, anything, 0, user word w, or word n of the table at user word w
enum { ST_NEW = 0u, ST_ANY = 1u, ST_ZERO = 2u, ST_USER = 0x100u, ST_TABLE = 0x10000000u };
static inline uint32_t stTable(uint32_t word, uint32_t dword) { return ST_TABLE | word << 20 | dword; }
static inline uint32_t stMeet(uint32_t a, uint32_t b) { return a == ST_NEW ? b : b == ST_NEW ? a : a == b ? a : ST_ANY; }

typedef struct { uint8_t word, bytes; uint16_t off, row; } StFact;   // bytes: 1, 2, 4 = one channel of that size; 8 = two channels of 32 bits, the first or both read; 0 = a table with rows of `row` bytes, read by words or counted in
typedef struct { uint64_t guest, hash; uint32_t words, n; StFact f[20]; } StRow;   // guest: the shader's name in form_facts.tsv; hash, words: its code
static const StRow kStated[] = {
  // number of rays, their numbers, table of materials; then what it writes
  {0x9b3b4265e8122ce7ull, 0x1019ec4379655f45ull, 4432u, 7u, {{5, 4, 0, 0}, {5, 4, 160, 0}, {4, 0, 416, 116}, {5, 2, 224, 0}, {5, 1, 256, 0}, {5, 4, 320, 0}, {5, 4, 192, 0}}},
  // rays, a list, what it writes, three it counts in, tables
  {0x4e0ef3bd6864cda7ull, 0xf3eb404aec0602bcull, 9360u, 18u, {{5, 8, 0, 0}, {4, 4, 64, 0}, {5, 1, 256, 0}, {5, 2, 416, 0}, {5, 1, 320, 0}, {5, 4, 448, 0}, {5, 4, 224, 0}, {5, 0, 288, 4}, {5, 0, 352, 4}, {5, 0, 384, 4},
    {4, 0, 416, 116}, {4, 0, 640, 2044}, {4, 0, 32, 68}, {5, 0, 160, 64}, {4, 0, 192, 32}, {4, 0, 928, 8}, {4, 0, 1088, 100}, {4, 0, 1152, 48}}},
  // learned from every recorded dispatch by tools/shaders/learn_stated.py: a893c749, 462ec702, a403e76e, a0ca5659, bbcbacae
  {0xa893c749f18fa47aull, 0x3e839da5b0de010dull, 5488u, 2u, {{4, 0, 256, 116}, {4, 4, 1920, 0}}},
  {0x462ec7020ab5b00aull, 0x8ea4b86caa7ff0ddull, 1280u, 2u, {{5, 4, 64, 0}, {5, 8, 0, 0}}},
  {0xa403e76ec4754f54ull, 0xead38add9ea85e08ull, 5216u, 11u, {{4, 0, 608, 116}, {4, 1, 3776, 0}, {5, 4, 352, 0}, {5, 4, 64, 0}, {5, 4, 0, 0}, {5, 0, 224, 12}, {4, 4, 224, 0}, {5, 1, 288, 0}, {5, 4, 384, 0}, {5, 2, 320, 0}, {5, 0, 256, 4}}},
  {0xa0ca56593b37d593ull, 0xdae50fc2de7a7f82ull, 9888u, 19u, {{4, 0, 416, 116}, {4, 1, 2912, 0}, {5, 1, 320, 0}, {4, 0, 32, 68}, {5, 4, 224, 0}, {5, 1, 256, 0}, {4, 0, 1152, 48}, {5, 8, 0, 0}, {4, 4, 160, 0}, {4, 0, 480, 4}, {5, 2, 416, 0}, {4, 0, 928, 8}, {5, 0, 384, 4}, {5, 0, 160, 64}, {4, 0, 192, 32}, {4, 0, 1088, 100}, {5, 0, 352, 4}, {5, 4, 448, 0}, {5, 0, 288, 4}}},
  {0xbbcbacaebe2e06c0ull, 0x819b5549368af520ull, 14288u, 12u, {{4, 0, 576, 116}, {5, 4, 512, 0}, {4, 0, 640, 4}, {5, 1, 384, 0}, {5, 4, 64, 0}, {5, 4, 96, 0}, {5, 0, 160, 64}, {5, 0, 0, 64}, {4, 0, 32, 68}, {5, 4, 448, 0}, {5, 0, 352, 4}, {5, 0, 480, 4}}},
};
static inline const StRow *stFind(uint64_t hash, uint32_t words) {
  for (unsigned i = 0; i < sizeof kStated / sizeof *kStated; i++) if (kStated[i].words == words && kStated[i].hash == hash) return &kStated[i];
  return NULL;
}
// The fact of the description in `reg`..`reg`+3, or NULL
static inline const StFact *stOf(const StRow *r, const uint32_t s[ST_REGS], unsigned reg) {
  if (reg + 4u > ST_REGS || !(s[reg] & ST_TABLE)) return NULL;
  for (unsigned k = 1; k < 4u; k++) if (s[reg + k] != s[reg] + k) return NULL;
  for (unsigned i = 0; i < r->n; i++) if (s[reg] == stTable(r->f[i].word, r->f[i].off / 4u)) return &r->f[i];
  return NULL;
}
// s_load of `n` words from the pair `base` + off into `dst`; fixed: the offset is all in the instruction and the load is an ordinary one
static inline void stLoad(uint32_t s[ST_REGS], unsigned base, int32_t off, int fixed, unsigned dst, unsigned n) {
  const uint32_t lo = base + 2u <= ST_REGS ? s[base] : ST_ANY, hi = base + 2u <= ST_REGS ? s[base + 1u] : ST_ANY;
  const int ok = fixed && lo >= ST_USER && lo < ST_TABLE && hi == ST_ZERO && off >= 0 && !(off & 3) && off < 0x100000;
  for (unsigned k = 0; k < n; k++) if (dst + k < ST_REGS) s[dst + k] = ok ? stTable(lo - ST_USER, (uint32_t)off / 4u + k) : fixed && (lo == ST_NEW || hi == ST_NEW) ? (uint32_t)ST_NEW : (uint32_t)ST_ANY;
}
#endif
