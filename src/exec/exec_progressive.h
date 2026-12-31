// exec_progressive.h: a split needs a complete, substantial last pass. Its encoder is opened before the ticket can pass the submit gate.
// No suspended pass or partial stream is eligible, including the suffix of a capture or sparse split.
#pragma once
#include "exec.h"

static inline int execProgressivePass(const ExecStream *s, uint32_t from, uint32_t to,
                                      uint32_t prior_draws, uint32_t indirect, int queried) {
  if (prior_draws < 900 || indirect < 800 || (uint64_t)prior_draws + indirect < 2000 ||
      queried || s->flags || to != s->nops || to <= from || to - from != 1 ||
      s->ops[from].op != EXEC_OP_PASS) return 0;
  const ExecPass *pass = &s->passes[s->ops[from].at];
  return pass->draws == indirect;
}
