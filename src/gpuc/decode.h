// One instruction as its words say. Internal to the layer: the compiler reads fields through it, gpuDecode its name and length.
#ifndef GPU_DECODE_H
#define GPU_DECODE_H
#include "gpu.h"
#include "isa/table.h"
typedef enum { FORM_PLAIN, FORM_SDWA, FORM_DPP8, FORM_DPP16 } InstForm;
typedef struct {
  const IsaRow *row;
  uint32_t words, literal;  // literal: the constant behind the instruction, when hasLiteral
  uint8_t hasLiteral, form; // InstForm; the form's word is word[1]
  uint64_t bits;            // the first two words (one: the high half is 0)
  const uint32_t *word;
} Inst;
int instDecode(const uint32_t *code, uint32_t words, Inst *out); // 0: no instruction, or not whole within `words`
static inline uint32_t instField(const Inst *i, unsigned at, unsigned width) { return (uint32_t)(i->bits >> at) & ((1u << width) - 1); }
#endif
