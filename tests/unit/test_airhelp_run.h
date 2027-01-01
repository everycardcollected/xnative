// Execute a light step in waves of 32. Start at the count with made-up
// positions and buffer data. Both programs see the same texture function.
typedef union { uint32_t u, w[4]; float f, rgb[4]; } Value;
typedef struct { uint32_t word[1028], written[1028], arrivals[2]; } Shared;
typedef struct {
  AH *h;
  Shared *shared;
  Value (*v)[32];
  uint8_t *set;
  uint32_t mask, role, trial, samples;
} Wave;

static Value scalar(uint32_t u) { return (Value){.u = u}; }
static Value number(float f) { return (Value){.f = f}; }
static Value buffer(uint32_t ptr, unsigned trial) {
  uint32_t off = ptr & 65535;
  if (off >= 2048 && off <= 2100) return scalar(8192);
  if (off >= 1184 && off <= 1192) return number(0.0002f * (off - 1181));
  return number((float)(1 + (ptr * 31u + trial * 7u + (ptr >> 16)) % 23) * 0.003f);
}
static Value sample(Value xyz, uint32_t texture) {
  Value v;
  uint32_t hash = texture ^ xyz.w[0] ^ (xyz.w[1] * 7919u) ^ (xyz.w[2] * 65537u);
  for (int i = 0; i < 4; i++) {
    hash = hash * 1664525u + 1013904223u;
    v.rgb[i] = (float)(hash >> 16) / 65536.0f;
  }
  return v;
}

static void execute(Wave *w, ACutIns *q, uint32_t pred);
static Value *readValue(Wave *w, uint32_t v) {
  AH *h = w->h;
  CHECK(v < h->c.nv);
  if (!w->set[v]) {
    const AirItem *r = h->c.v[v].c;
    ACutIns *q = v < h->nv ? h->def[v] : NULL;
    if (q && q->was >= h->cut) {
      // The serial loop also reads values computed before its entry.
      CHECK(q->code != 16 && q->code != 11);
      uint32_t mask = w->mask; w->mask = UINT32_MAX;
      execute(w, q, AH_NONE); w->mask = mask;
    } else {
      CHECK(q || r);
      uint32_t x = q ? q->was << 16 : r->id == 4 ? airWord(r->op[0]) : r->id == 6 ? (uint32_t)r->op[0] : 0;
      if (r) CHECK(r->id == 2 || r->id == 3 || r->id == 4 || r->id == 6);
      if (r && h->c.v[v].type == ahInt(&h->c, 1)) x &= 1;
      for (unsigned i = 0; i < 32; i++) w->v[v][i] = scalar(x);
      w->set[v] = 1;
    }
  }
  return w->v[v];
}
static Value binary(uint32_t op, int fp, Value x, Value y) {
  switch (op) {
    case 0: return fp ? number(x.f + y.f) : scalar(x.u + y.u);
    case 1: return fp ? number(x.f - y.f) : scalar(x.u - y.u);
    case 2: return fp ? number(x.f * y.f) : scalar(x.u * y.u);
    case 4: CHECK(fp); return number(x.f / y.f);
    case 8: CHECK(y.u < 32); return scalar(x.u >> y.u);
    case 10: return scalar(x.u & y.u);
    case 11: return scalar(x.u | y.u);
    case 12: return scalar(x.u ^ y.u);
    default: CHECK(0);
  }
}
static uint32_t compare(uint32_t op, Value x, Value y) {
  switch (op) {
    case 1: return x.f == y.f;
    case 2: return x.f > y.f;
    case 4: return x.f < y.f;
    case 32: return x.u == y.u;
    case 33: return x.u != y.u;
    case 34: return x.u > y.u;
    case 35: return x.u >= y.u;
    case 36: return x.u < y.u;
    case 39: return (int32_t)x.u >= (int32_t)y.u;
    case 40: return (int32_t)x.u < (int32_t)y.u;
    default: CHECK(0);
  }
}
#define EACH for (uint32_t i = 0; i < 32; i++) if ((w->mask >> i) & 1u)
static void execute(Wave *w, ACutIns *q, uint32_t pred) {
  AH *h = w->h; ACut *c = &h->c;
  uint32_t a = ahArg(q, 0), b = ahArg(q, 1), op = ahArg(q, 2), fn = AH_NONE;
  Value *x = NULL, *y = NULL, *z = NULL, *out = q->def == AH_NONE ? NULL : w->v[q->def];
  uint32_t ballot = 0, bits = 0;
  if (q->code == 34) {
    uint32_t k = 3 + ((b >> 17) & 1);
    fn = ahArg(q, k);
    if (fn == h->barrier) {
      CHECK(w->mask == UINT32_MAX);
      w->shared->arrivals[pred == h->finish] += 32;
      return;
    }
    x = readValue(w, ahArg(q, k + 1));
    if (q->nt > k + 2) y = readValue(w, ahArg(q, k + 2));
    if (q->nt > k + 3) z = readValue(w, ahArg(q, k + 3));
    EACH { bits |= x[i].u; if (x[i].u) ballot |= 1u << i; }
  } else if (q->code == 43) {
    if (op != h->tg) x = readValue(w, op);
    y = readValue(w, ahArg(q, q->nt - 1));
  } else if (q->code == 16) x = readValue(w, ahFrom(q, pred));
  else {
    x = readValue(w, a);
    if (q->nt > 1 && ahRef(q->t[1])) y = readValue(w, b);
    if (q->nt > 2 && ahRef(q->t[2])) z = readValue(w, op);
  }
  EACH {
    Value l = x ? x[i] : scalar(0), r = y ? y[i] : scalar(0), v = l;
    switch (q->code) {
      case 2: v = binary(op, aCutTy(c, c->v[a].type)->id == 3, l, r); break;
      case 3:
        if (op == 6) v = number((float)(int32_t)l.u);
        else if (op == 0) v = scalar(l.u & 65535);
        else CHECK(op == 11);
        break;
      case 6: CHECK(r.u < 4); v = scalar(l.w[r.u]); break;
      case 7: CHECK(z[i].u < 4); v.w[z[i].u] = r.u; break;
      case 16: case 26: break;
      case 20:
        if (!ahArg(q, 3)) v = buffer(l.u, w->trial);
        else { CHECK(l.u < 1028 && w->shared->written[l.u]); v = scalar(w->shared->word[l.u]); }
        break;
      case 28: v = scalar(compare(op, l, r)); break;
      case 29: v = z[i].u ? l : r; break;
      case 34:
        if (fn == h->any) v = scalar(ballot != 0);
        else if (fn == h->join) v = scalar(bits);
        else if (ahName(c, fn, "air.simd_ballot.i32")) v = scalar(ballot);
        else if (ahName(c, fn, "air.simd_shuffle.u.i32")) { CHECK(r.u < 32); v = x[r.u]; }
        else if (ahName(c, fn, "air.ctz.i32")) v = scalar(l.u ? (unsigned)__builtin_ctz(l.u) : 32);
        else if (ahName(c, fn, "air.fma.f32")) v = number(fmaf(l.f, r.f, z[i].f));
        else if (ahName(c, fn, "air.fast_sqrt.f32")) v = number(sqrtf(l.f));
        else if (ahName(c, fn, "air.fast_exp2.f32")) v = number(exp2f(l.f));
        else if (ahName(c, fn, "air.fast_log2.f32")) v = number(log2f(l.f));
        else if (ahName(c, fn, "air.fast_fmax.f32")) v = number(fmaxf(l.f, r.f));
        else if (ahName(c, fn, "air.fast_saturate.f32")) v = number(fminf(1, fmaxf(0, l.f)));
        else if (ahName(c, fn, "air.sample_texture_3d.v4f32") || ahName(c, fn, "air.sample_texture_2d.v4f32")) {
          Value coords = z[i];
          if (ahName(c, fn, "air.sample_texture_2d.v4f32")) coords.w[2] = 0;
          v = sample(coords, l.u); w->samples++;
        } else CHECK(0);
        break;
      case 43: v = scalar(l.u + r.u); break;
      case 44:
        CHECK(l.u < 1025 && !w->shared->written[l.u]++);
        w->shared->word[l.u] = r.u;
        break;
      default: CHECK(0);
    }
    if (out) out[i] = v;
  }
  if (out) w->set[q->def] = 1;
}

static uint32_t branch(Wave *w, uint32_t b) {
  ACutIns *q = ahEnd(w->h, b); CHECK(q->code == 11);
  if (q->nt == 1) return ahArg(q, 0);
  Value *x = readValue(w, ahArg(q, 2)); uint32_t mask = 0;
  EACH { if (x[i].u) mask |= 1u << i; }
  CHECK(mask == 0 || mask == w->mask);
  return ahArg(q, !mask);
}
static void block(Wave *w, uint32_t b, uint32_t start, uint32_t pred) {
  ACutBlock *p = w->h->c.b + b;
  for (uint32_t i = start; i + 1 < p->n; i++) execute(w, p->in[i], pred);
}
// In the shortest path each lane can skip one block. Join the lanes
// before the next vote, with each phi taking the edge that its lane took.
static uint32_t nextBlock(Wave *w, uint32_t b, uint32_t *pred, uint32_t *start) {
  AH *h = w->h; ACutIns *q = ahEnd(h, b);
  *start = 0; *pred = b;
  if (q->nt == 1) return ahArg(q, 0);
  Value *x = readValue(w, ahArg(q, 2)); uint32_t taken = 0, all = w->mask;
  EACH { if (x[i].u) taken |= 1u << i; }
  if (!taken || taken == all) return ahArg(q, !taken);
  uint32_t yes = ahArg(q, 0), no = ahArg(q, 1);
  CHECK(ahEdges(h, yes, no, AH_NONE));
  w->mask = taken; block(w, yes, 0, b);
  ACutBlock *join = h->c.b + no;
  *start = ahPhis(join);
  for (uint32_t i = 0; i < *start; i++) {
    w->mask = taken; execute(w, join->in[i], yes);
    w->mask = all ^ taken; execute(w, join->in[i], b);
  }
  w->mask = all;
  return no;
}
static void set(Wave *w, uint32_t v, uint32_t lane, uint32_t value) {
  CHECK(v < w->h->c.nv); w->set[v] = 1; w->v[v][lane] = scalar(value);
}
static uint32_t count(unsigned trial, unsigned i) { return trial == 1 ? 0 : trial == 2 ? 9 : (i + trial) % 8 + 1; }
static uint32_t position(unsigned trial, unsigned i, unsigned axis) {
  return number((float)(trial + axis + 1) * 0.35f + i * 0.08f).u;
}
static void start(Wave *w, unsigned trial, uint32_t active) {
  AH *h = w->h;
  memset(w->set, 0, h->c.nv); w->trial = trial; w->mask = UINT32_MAX; w->samples = 0;
  EACH {
    set(w, h->c.base, i, 32 * w->role + i);
    if (!w->role) {
      set(w, h->n, i, count(trial, i));
      set(w, h->raw, i, count(trial, i));
      set(w, h->density, i, (active >> i) & 1);
      set(w, h->voted, i, active != 0);
      for (int j = 0; j < 3; j++) set(w, h->xyz[j], i, position(trial, i, j));
    }
  }
  if (!h->wait) return;
  ACutBlock *p = h->c.b;
  for (int i = 0; i < 3; i++) execute(w, p->in[i], 0);
  block(w, 0, p->n - 3, 0);
}
static void light(Wave *w, uint32_t active) {
  AH *h = w->h;
  uint32_t head = h->wait ? h->fold[0] : h->light, b = head, pred = h->init;
  ACutBlock *p = h->c.b + head;
  uint32_t n = ahPhis(p);
  // Give both loops the same initial products and arbitrary old scratch.
  for (uint32_t k = 0; k < n; k++) EACH {
    uint32_t live = active >> i & 1, x = 0;
    if (k == 1 || k == n - 1) x = live;
    else if (k >= n - 4) x = number((k == n - 3 && !(i % 5)) ? 0.0f : (n - k) * 0.25f).u;
    else if (k && k != 8) x = number(0.125f * k).u;
    set(w, p->in[k]->def, i, x);
  }
  uint32_t first = n;
  for (int steps = 0; b != h->exit; steps++) {
    CHECK(steps < 160);
    block(w, b, first, pred);
    b = nextBlock(w, b, &pred, &first);
  }
  for (int j = 0; j < 3; j++) execute(w, h->c.b[b].in[j], pred);
}

static void helpers(Wave *w, uint32_t owners) {
  AH *h = w->h;
  block(w, h->receive, 0, 0);
  w->mask = w->role == 2 ? owners : 0;
  if (w->mask) { CHECK(branch(w, h->receive) == h->side); block(w, h->side, 0, 0); }
  w->mask = w->role == 2 ? ~owners : UINT32_MAX;
  if (w->mask) CHECK(branch(w, h->receive) == h->work);
  w->mask = UINT32_MAX;
  uint32_t pred = h->work, b = branch(w, pred);
  uint32_t first = 0;
  for (int steps = 0; b != h->idle; steps++) {
    CHECK(steps < 70);
    block(w, b, first, pred);
    b = nextBlock(w, b, &pred, &first);
  }
  CHECK(branch(w, b) == h->finish);
}
static int step(Wave *ref, Wave *waves, unsigned trial, uint32_t owners, uint32_t active) {
  Shared shared = {0};
  AH *h = waves->h, *old = ref->h;
  ACutBlock *p = h->c.b;
  start(ref, trial, active);
  for (int j = 0; j < 3; j++) { waves[j].shared = &shared; start(waves + j, trial, active); }
  Wave *w = waves;
  w->mask = ~owners;
  if (w->mask) block(w, h->stop, 0, 0);
  w->mask = owners;
  if (owners) {
    uint32_t i = 0;
    while (i < p[h->densityBlock].n && p[h->densityBlock].in[i]->def != h->raw) i++;
    CHECK(i < p[h->densityBlock].n);
    block(w, h->densityBlock, i + 1, 0);
  }
  w->mask = UINT32_MAX; block(w, h->vote, 0, 0);
  w->mask = 1; CHECK(branch(w, h->vote) == h->write); block(w, h->write, 0, 0);
  w->mask = ~1u; CHECK(branch(w, h->vote) == h->wait);
  w->mask = UINT32_MAX;
  uint32_t gate = !owners ? 0 : !active || trial <= 2 ? 1 : 3;
  CHECK(shared.word[1024] == gate);
  for (int j = 0; j < 3; j++) {
    w = waves + j;
    block(w, h->wait, 0, h->wait);
    CHECK(branch(w, h->wait) == (gate ? h->split : h->leave));
    if (gate) CHECK(branch(w, h->split) == (j ? h->receive : h->ownerTest));
  }
  CHECK(shared.arrivals[0] == 96);
  if (!gate) return 1;
  helpers(waves + 1, owners); helpers(waves + 2, owners);
  for (int j = 0; j < 3; j++) {
    w = waves + j;
    block(w, h->finish, ahPhis(p + h->finish), h->finish);
    EACH {
      CHECK(w->v[h->go][i].u == (gate == 3));
      CHECK(w->v[ahCond(h, h->finish)][i].u == (!j && (owners >> i & 1)));
    }
  }
  CHECK(shared.arrivals[1] == 96);
  w = waves;
  for (uint32_t i = 160; i < 928; i++) CHECK(shared.written[i] == (gate == 3));
  for (uint32_t i = 928; i < 1024; i++) CHECK(shared.written[i] == (owners >> (i % 32) & 1u));
  Value *rgb = readValue(ref, old->rgb);
  w->mask = owners;
  for (uint32_t i = 0; i < p[h->late].n; i++) {
    ACutIns *q = p[h->late].in[i];
    if (q->was == AH_NONE || q->def == h->rgb) execute(w, q, 0);
    if (q->def == h->rgb) break;
  }
  EACH { if (memcmp(&rgb[i], &w->v[h->rgb][i], 12)) return 0; }
  if (gate != 3) return 1;
  light(ref, active); light(w, active);
  for (int j = 0; j < 3; j++) {
    Value *a = ref->v[old->c.b[old->exit].in[j]->def], *b = w->v[p[h->exit].in[j]->def];
    EACH { if (a[i].u != b[i].u) return 0; }
  }
  CHECK(ref->samples > 32 && waves[1].samples && waves[2].samples > 32);
  return 1;
}
static void simulate(AH *old, AH *h, int neg) {
  Wave waves[4] = {0};
  for (int j = 0; j < 4; j++) {
    Wave *w = waves + j;
    w->h = j == 3 ? old : h; w->role = j % 3;
    w->v = calloc(w->h->c.nv, sizeof *w->v); w->set = calloc(w->h->c.nv, 1);
    CHECK(w->v && w->set);
  }
  Wave *ref = waves + 3;
  CHECK(step(ref, waves, 0, 0, 0));
  CHECK(step(ref, waves, 1, 0x80000000, 0x80000000));
  CHECK(step(ref, waves, 2, 0x55555555, 1));
  CHECK(step(ref, waves, 3, 7, 0));
  CHECK(step(ref, waves, 4, 0x7fffffff, 0x42));
  CHECK(step(ref, waves, 5, UINT32_MAX, UINT32_MAX));
  CHECK(step(ref, waves, 6, 1, 1));
  if (neg) {
    // Hand the owner green where it expects red.
    ACutBlock *p = h->c.b + h->send;
    ACutIns *cast[3]; unsigned n = 0;
    for (uint32_t i = 0; i < p->n; i++) if (p->in[i]->code == 3) { CHECK(n < 3); cast[n++] = p->in[i]; }
    CHECK(n == 3);
    ACutTok save = cast[0]->t[0];
    cast[0]->t[0] = cast[1]->t[0];
    CHECK(!step(ref, waves, 5, UINT32_MAX, UINT32_MAX));
    cast[0]->t[0] = save;
    // Reuse this sample's distance for the previous one.
    ACutBlock *loop = h->c.b + h->loop;
    unsigned at = 0;
    while (at < loop->n && (loop->in[at]->code != 2 || ahArg(loop->in[at], 2) != 1)) at++;
    CHECK(at < loop->n);
    save = loop->in[at]->t[1];
    loop->in[at]->t[1].v = h->zero;
    CHECK(!step(ref, waves, 5, UINT32_MAX, UINT32_MAX));
    loop->in[at]->t[1] = save;
  }
  for (int j = 0; j < 4; j++) { free(waves[j].v); free(waves[j].set); }
}
#undef EACH
