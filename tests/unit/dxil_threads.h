// dxil_threads.h: runs a small module of backend/dxil_bc.c thread by thread, from one barrier to the next. For unit tests that include dxil_bc.c.
typedef struct { uint32_t bb, at, from, done, waits, met; uint32_t *v; } Thread;
static uint32_t val(const DxilMod *m, const Thread *t, DxVal v) { return v & DX_VAL_CONST ? (uint32_t)m->consts[v & ~DX_VAL_CONST].v0 : t->v[v]; }
// One thread up to its next barrier or its end. flat: its number in the group. alone: barriers do not hold it (the wave runs by itself). Returns 0 when it does something the runner does not know.
static int step(const DxilMod *m, Thread *t, uint32_t *lds, uint32_t flat, uint32_t *mem, uint32_t *left) {
  while (*left) {
    --*left;
    const DxBlock *b = &m->blks[t->bb];
    if (t->at >= b->ninst) return 0;
    const uint32_t id = b->insts[t->at++]; const DxInst *in = &m->insts[id]; const uint32_t *a = m->args + in->arg_off;
    uint32_t to = UINT32_MAX;
    switch (in->kind) {
      case IK_BINOP: { const uint32_t x = val(m, t, a[0]), y = val(m, t, a[1]);
        switch (in->op) { case DX_BIN_ADD: t->v[id] = x + y; break; case DX_BIN_MUL: t->v[id] = x * y; break; case DX_BIN_UREM: t->v[id] = x % y; break; case DX_BIN_LSHR: t->v[id] = x >> y; break;
          case DX_BIN_AND: t->v[id] = x & y; break; case DX_BIN_OR: t->v[id] = x | y; break; case DX_BIN_XOR: t->v[id] = x ^ y; break;
          case DX_BIN_SHL: t->v[id] = x << (y & 31u); break; case DX_BIN_ASHR: t->v[id] = (uint32_t)((int32_t)x >> (y & 31u)); break; default: return 0; } break; }
      case IK_CAST: { const uint32_t x = val(m, t, a[0]); if (in->op != DX_CAST_TRUNC && in->op != DX_CAST_ZEXT) return 0; t->v[id] = in->ty == DX_TY_I16 ? x & 0xffffu : in->ty == DX_TY_I8 ? x & 0xffu : in->ty == DX_TY_I1 ? x & 1u : x; break; }
      case IK_SELECT: t->v[id] = val(m, t, a[2]) ? val(m, t, a[0]) : val(m, t, a[1]); break;
      case IK_CMP: { const uint32_t x = val(m, t, a[0]), y = val(m, t, a[1]); if (in->op != DX_ICMP_EQ && in->op != DX_ICMP_ULT) return 0; t->v[id] = in->op == DX_ICMP_EQ ? x == y : x < y; break; }
      case IK_ALLOCA_I32: t->v[id] = 0x40000000u + id; break;
      case IK_GEP_RO: t->v[id] = 0x20000000u + val(m, t, a[1]); break;
      case IK_GEP_LDS: t->v[id] = val(m, t, a[1]); break;
      case IK_LOAD_I32: { const uint32_t p = val(m, t, a[0]); if (p < 0x20000000u && p >= m->lds_nwords) return 0; t->v[id] = p & 0x40000000u ? mem[p - 0x40000000u] : p & 0x20000000u ? m->ro_words[p - 0x20000000u] : lds[p]; break; }
      case IK_STORE_I32: { const uint32_t p = val(m, t, a[0]); if (p < 0x20000000u && p >= m->lds_nwords) return 0; *(p & 0x40000000u ? &mem[p - 0x40000000u] : &lds[p]) = val(m, t, a[1]); break; }
      case IK_ATOMICRMW: { const uint32_t p = val(m, t, a[0]); if (in->op != DX_RMW_ADD || p >= m->lds_nwords) return 0; t->v[id] = lds[p]; lds[p] += val(m, t, a[1]); break; }
      case IK_CALL:
        if (in->op == DX_FN_FLAT_TID_IN_GROUP) t->v[id] = flat;
        else if (in->op == DX_FN_WAVE_LANE_IDX) t->v[id] = flat & 31u;
        else if (in->op == DX_FN_BARRIER) { t->met++; t->waits = 1; return 1; }
        else return 0;
        break;
      case IK_BR: to = in->op; break;
      case IK_CONDBR: to = val(m, t, a[0]) ? in->op : in->flags; break;
      case IK_RET: t->done = 1; return 1;
      default: return 0;
    }
    if (to == UINT32_MAX) continue;
    uint32_t next[64]; const DxBlock *d = &m->blks[to];
    if (d->nphi > 64) return 0;
    for (uint32_t i = 0; i < d->nphi; i++) {
      const DxInst *p = &m->insts[d->phis[i]]; uint32_t j = 0;
      while (j < p->nargs && m->args[p->arg_off + j + 1] != t->bb) j += 2;
      if (j >= p->nargs) return 0;   // a way without a value
      next[i] = val(m, t, m->args[p->arg_off + j]);
    }
    for (uint32_t i = 0; i < d->nphi; i++) t->v[d->phis[i]] = next[i];
    t->from = t->bb; t->bb = to; t->at = 0;
  }
  return 0;
}
