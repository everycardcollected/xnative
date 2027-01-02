// test_class_facts.c: shader versions with fixed formats. 1. gfx_class_facts.h: which facts of a line are taken (classProof), and that only the general form with things fixed passes
// (classCompatible). 2. exec_class_facts.h: an empty or changed texture at the bind, against what the general form reads. 3. giving up on a version that keeps failing.
// --fault 1..14: a wrong expectation or a planted change, must end with 1.
#include "gfx_class_facts.h"
#include "exec_class_facts.h"
#include "exec_ready_at_frame.h"
static int g_bad, g_n, fault;
#define OK(x) do { g_n++; if (!(x)) { g_bad++; if (g_bad < 9) printf("line %d: %s\n", __LINE__, #x); } } while (0)
static DxilResEntry R(uint16_t slot, uint16_t uw, uint32_t fb, uint8_t kind, uint8_t ty) { return (DxilResEntry){ .bp_slot = slot, .user_word = uw, .first_byte = fb, .kind = kind, .dim = kind == DX_BIND_SRV || kind == DX_BIND_UAV, .comp_ty = ty }; }
static int proof(const char *line, uint64_t key, uint32_t n, const DxilAbi *a, VariantProof *p) { FILE *f = fmemopen((void *)(uintptr_t)line, strlen(line), "r"); const int r = classProof(f, key, n, a, p); fclose(f); return r; }
static char *line(char *o, uint64_t key, unsigned n, uint64_t nonnull, uint64_t fl, uint64_t ui, const char *tb, const char *mb) {
  char *p = o + sprintf(o, "pipe\thash\n0\t%016llx\t%u\t1", (unsigned long long)key, n); const uint64_t v[6] = { 0, nonnull, fl, ui, 0, 0 };
  for (int m = 0; m < 6; m++) for (int k = 0; k < 4; k++) p += sprintf(p, "\t%016llx", (unsigned long long)(k ? 0 : v[m]));
  sprintf(p, "\t%s\t%s\n", tb, mb); return o;
}
static void cars(void) {
  const uint64_t guest = 0x128004ff3449dce9ull;
  static DxilAbi a, b;
  a.flags = DXIL_ABI_F_GLOBAL_HEAP | DXIL_ABI_F_BUF_SIZES;
  a.n_res_heap = 10;
  a.res_heap[8] = R(0xfffe, 8, 1664, DX_BIND_TYPED_SRV, 0);
  a.res_heap[9] = R(0xfffe, 8, 2432, DX_BIND_TYPED_SRV, 0);
  ShaderOutput base = {.reflect.stage = SHADER_STAGE_VERTEX, .msc_abi = &a, .msc_abi_bytes = sizeof a};
  VariantProof vp = {0};
  unsetenv("XNATIVE_CAR_FORMATS");
  OK(sizeof kXnCarFormats / sizeof *kXnCarFormats == 18);
  OK(!classCarFacts(&base, 0x2e71c21ba72a74f9ull, &vp));
  base.reflect.stage = SHADER_STAGE_MESH;
  OK(!classCarFacts(&base, guest, &vp));
  base.reflect.stage = SHADER_STAGE_VERTEX;
  setenv("XNATIVE_CAR_FORMATS", "0", 1);
  OK(!classCarFacts(&base, guest, &vp));
  unsetenv("XNATIVE_CAR_FORMATS");
  OK(classCarFacts(&base, guest, &vp) && vp.enabled && vp.specialize == VARIANT_MSC_SLOT_CLASSES && vp.n_tb_specs == 2);
  b = a;
  b.flags |= DXIL_ABI_F_SLOT_CLASSES;
  for (unsigned i = 8; i <= 9; i++) {
    DxilResEntry *r = &b.res_heap[i];
    r->atomic_u32 = (uint8_t)(1 + vproofLookupTb(&vp, r->bp_slot, r->user_word, r->first_byte));
    OK(r->atomic_u32 == 6);
  }
  ShaderOutput spec = base;
  spec.msc_abi = &b;
  OK(!classCompatible(&spec, &a, 0, NULL, 0));   // no library
  unsigned char lib = 1;
  spec.ir_bytes = &lib;
  spec.ir_len = 1;
  OK(classCompatible(&spec, &a, 0, NULL, 0));
  XnReadyPic pic = {0};
  XnClassTries tries = {0};
  xnReadyLook(&pic, 1, 0, 0, &tries);
  OK(!pic.spec);
  xnReadyLook(&pic, 1, 1, 0, &tries);
  OK(!pic.spec);   // arrived after this picture's first bind
  xnReadyLook(&pic, 2, 1, 0, &tries);
  for (unsigned wrong = 0; wrong < 3; wrong++) {
    int take = pic.spec && pic.tries;
    for (unsigned i = 8; i <= 9; i++) {
      const DxilResEntry *r = &b.res_heap[i];
      if (dxTypedMiss(r->dim, r->atomic_u32, wrong == i - 7 ? 1 : 5, 17)) take = 0;
    }
    OK(take == (wrong == 0));   // either changed descriptor sends the whole draw back
  }
  // A plan can name the same descriptors in another order. Leave other formats and existing facts alone.
  ExecBindSlot slots[] = {{.user_word = 9, .first_byte = 32}, {.user_word = 8, .first_byte = 1664}, {.user_word = 7, .first_byte = 2432}};
  base.bind_slots = slots;
  base.nbind_slots = 3;
  a.n_res_heap = 26;
  a.res_heap[5] = R(0, 0xffff, 0, DX_BIND_TYPED_SRV, 0);
  a.res_heap[8].bp_slot = 1;
  a.res_heap[9].bp_slot = 2;
  a.res_heap[10] = R(0xfffe, 9, 32, DX_BIND_TYPED_UAV, 0);
  a.res_heap[20] = R(0xfffe, 4, 64, DX_BIND_SRV, 3);
  a.res_heap[22] = R(0xfffe, 4, 96, DX_BIND_SRV, 3);
  a.res_heap[25] = R(0xfffe, 4, 128, DX_BIND_SRV, 3);
  vp = (VariantProof){0};
  vproofMergeTb(&vp, V2_RAW_VIEW, 4, 96, 2);
  OK(classCarFacts(&base, 0x0e5249af1f92e341ull, &vp));
  OK(vproofLookupTb(&vp, 0, 0, 0) == 1 && vproofLookupTb(&vp, 1, 0, 0) == 5);
  OK(vproofLookupTb(&vp, 2, 0, 0) < 0 && vproofLookupTb(&vp, 0xfffe, 9, 32) < 0);
  OK(vproofLookupTb(&vp, V2_RAW_VIEW, 4, 64) == 0 && vproofLookupTb(&vp, V2_RAW_VIEW, 4, 96) == 1 && vproofLookupTb(&vp, V2_RAW_VIEW, 4, 128) == 0);
  const uint8_t fixed = (uint8_t)(1 + vproofLookupTb(&vp, 0, 0, 0));
  OK(!dxTypedMiss(0, fixed, 1, 7) && dxTypedMiss(0, fixed, 5, 7) && !dxTypedMiss(0, fixed, 5, 0));
  b = a;
  b.flags |= DXIL_ABI_F_SLOT_CLASSES;
  b.res_heap[5].atomic_u32 = fixed;
  b.res_heap[20].comp_ty = 0;
  b.res_heap[20].min_bytes = DX_VIEW_BY_FACT;
  spec.bind_slots = slots;
  spec.nbind_slots = 3;
  spec.bind_plan_hash = 987;
  OK(classCompatible(&spec, &a, 987, slots, 3) && !classCompatible(&spec, &a, 986, slots, 3));
  OK(xnClassRawOk(&b.res_heap[20], 0) && !xnClassRawOk(&b.res_heap[20], 1));
  spec.nbind_slots = 0;
  spec.bind_slots = NULL;
  a.res_heap[5].dim = 1;
  a.res_heap[8].kind = DX_BIND_RAW_SRV;
  vp = (VariantProof){0};
  OK(classCarFacts(&base, guest, &vp) && vproofLookupTb(&vp, 0, 0, 0) < 0 && vproofLookupTb(&vp, 1, 0, 0) < 0);
  // The six-draw program has a triangle descriptor in memory and no typed slots to fix.
  a.n_res_heap = 0;
  base.nbind_slots = 0;
  vp = (VariantProof){0};
  OK(classCarFacts(&base, 0x1867ed692ec25516ull, &vp) && vp.enabled && !vp.n_tb_specs);
  b = a;
  b.flags |= DXIL_ABI_F_SLOT_CLASSES;
  OK(!classCompatible(&spec, &a, 0, NULL, 0));
  b.flags |= DXIL_ABI_F_VERTEX_ONCE;
  OK(classCompatible(&spec, &a, 0, NULL, 0));
  spec.reflect.stage = SHADER_STAGE_COMPUTE;
  OK(!classCompatible(&spec, &a, 0, NULL, 0));
}

static void otherCars(void) {
  const uint64_t dent = 0x2e71c21ba72a74f9ull, burnt = 0x6d254157e64ac8d3ull;
  unsigned dents = 0;
  for (unsigned i = 0; i < sizeof kXnLeanDents / sizeof *kXnLeanDents; i++)
    dents += classCarKind(SHADER_STAGE_VERTEX, kXnLeanDents[i]) == XN_CAR_DENT;
  OK(dents == 26);
  // Use test bindings for these guest hashes. The observations come from the test's facts file.
  static DxilAbi base_abi, spec_abi;
  base_abi.flags = DXIL_ABI_F_GLOBAL_HEAP | DXIL_ABI_F_BUF_SIZES;
  base_abi.n_res_heap = 3;
  base_abi.res_heap[0] = R(0xfffe, 8, 1664, DX_BIND_TYPED_SRV, 0);
  base_abi.res_heap[1] = R(0xfffe, 8, 2432, DX_BIND_TYPED_SRV, 0);
  base_abi.res_heap[2] = R(0, 0xffff, 0, DX_BIND_SRV, 3);
  const ExecBindSlot slot = {0};
  ShaderOutput base = {.reflect.stage = SHADER_STAGE_VERTEX, .msc_abi = &base_abi, .msc_abi_bytes = sizeof base_abi,
                       .bind_slots = (void *)&slot, .nbind_slots = 1, .bind_plan_hash = 0x1234};
  unsigned char lib = 1;
  VariantProof vp;
  char rows[4096], learned[2048];
  int kind = classCarKind(base.reflect.stage, dent);
  OK(kind == XN_CAR_DENT && !classCarKind(SHADER_STAGE_VERTEX, burnt) && !classCarKind(SHADER_STAGE_MESH, dent));
  setenv("XNATIVE_FIXED_GUESS", "1", 1);
  line(rows, dent, 0, 0, 0, 0, "fffe:8:1664=5", "-");
  FILE *f = fmemopen(rows, strlen(rows), "r");
  OK(classNewCarFacts(f, &base, dent, kind, &vp) && vp.enabled && !vp.n_tb_specs && !vp.guess);
  fclose(f);
  line(rows, base.bind_plan_hash, 1, 1, 1, 0, "fffe:8:1664=1", "-");
  f = fmemopen(rows, strlen(rows), "r");
  OK(classNewCarFacts(f, &base, dent, kind, &vp) && vproofLookupTb(&vp, 0xfffe, 8, 1664) == 1 &&
     vproofLookupTb(&vp, 0xfffe, 8, 2432) < 0 && vproofBit(vp.float_view_mask, 0) && !vp.guess);
  fclose(f);
  spec_abi = base_abi;
  spec_abi.flags |= DXIL_ABI_F_SLOT_CLASSES | DXIL_ABI_F_VERTEX_ONCE;
  spec_abi.res_heap[0].atomic_u32 = (uint8_t)(1 + vproofLookupTb(&vp, 0xfffe, 8, 1664));
  ShaderOutput spec = base;
  spec.msc_abi = &spec_abi;
  spec.ir_bytes = &lib;
  spec.ir_len = 1;
  OK(classStageCompatible(&spec, &base, kind));
  OK(!dxTypedMiss(0, spec_abi.res_heap[0].atomic_u32, 1, 12) && dxTypedMiss(0, spec_abi.res_heap[0].atomic_u32, 5, 12));

  base.reflect.stage = spec.reflect.stage = SHADER_STAGE_MESH;
  kind = classCarKind(base.reflect.stage, burnt);
  OK(kind == XN_CAR_BURNT);
  line(rows, base.bind_plan_hash, 1, 1, 1, 0, "-", "-");
  f = fmemopen(rows, strlen(rows), "r");
  OK(!classNewCarFacts(f, &base, burnt, kind, &vp));   // only a texture fact, no buffer mode read from a user word
  fclose(f);
  strcat(rows, line(learned, base.bind_plan_hash, 1, 1, 1, 0, "fffe:8:2432=5", "-"));
  f = fmemopen(rows, strlen(rows), "r");
  OK(classNewCarFacts(f, &base, burnt, kind, &vp) && !vp.guess && !vproofBit(vp.float_view_mask, 0) &&
     vp.n_tb_specs == 1 && vproofLookupTb(&vp, 0xfffe, 8, 2432) == 5);
  fclose(f);
  OK(!classStageCompatible(&spec, &base, kind));   // sharing a memory descriptor is for vertex shaders
  spec_abi = base_abi;
  spec_abi.flags |= DXIL_ABI_F_SLOT_CLASSES;
  OK(!classStageCompatible(&spec, &base, kind));   // this translation did not fix a buffer mode
  spec_abi.res_heap[2].comp_ty = 0;
  OK(!classStageCompatible(&spec, &base, kind));   // a texture class alone does not count
  spec_abi.res_heap[2].comp_ty = 3;
  spec_abi.res_heap[1].atomic_u32 = (uint8_t)(1 + vproofLookupTb(&vp, 0xfffe, 8, 2432));
  OK(classStageCompatible(&spec, &base, kind));
  OK(!dxTypedMiss(0, spec_abi.res_heap[1].atomic_u32, 5, 12) && dxTypedMiss(0, spec_abi.res_heap[1].atomic_u32, 1, 12));
  spec.reflect.group[0]++;
  OK(!classStageCompatible(&spec, &base, kind));
  unsetenv("XNATIVE_FIXED_GUESS");
  setenv("XNATIVE_CAR_FORMATS", "0", 1);
  OK(!classCarKind(SHADER_STAGE_VERTEX, dent) && !classCarKind(SHADER_STAGE_MESH, burnt));
  unsetenv("XNATIVE_CAR_FORMATS");
}

int main(int c, char **v) {
  if (c > 2 && !strcmp(v[1], "--fault")) fault = atoi(v[2]);
  cars();
  otherCars();
  char t[4096]; VariantProof p;
  // ---- 1. facts
  static DxilAbi g, s; g.gx = 8; g.gy = g.gz = 1; g.n_res_heap = 6;
  g.res_heap[0] = R(0, 0xffff, 0, DX_BIND_CB, 0); g.res_heap[1] = R(1, 0xffff, 0, DX_BIND_SRV, 3); g.res_heap[2] = R(0xfffe, 5, 32, DX_BIND_SRV, 3); g.res_heap[3] = R(0xfffe, 5, 64, DX_BIND_UAV, 3);
  g.res_heap[4] = R(0xfffe, 5, 96, DX_BIND_TYPED_SRV, 1); g.res_heap[4].dim = 0; g.res_heap[5] = R(0xfffe, 5, 128, DX_BIND_SRV, 0);
  OK(proof(line(t, 0xabc, 2, 2, 2, 0, "fffd:5:32=1,fffd:5:64=0,fffd:5:128=1,fffd:5:999=1,fffe:5:96=3", "0:65535:0=64"), 0xabc, 2, &g, &p) && p.enabled);
  OK(vproofBit(p.float_view_mask, 1) == (fault == 1 ? 0 : 1));
  OK(vproofLookupTb(&p, V2_RAW_VIEW, 5, 32) == 1 && vproofLookupTb(&p, V2_RAW_VIEW, 5, 64) == 0);
  OK(vproofLookupTb(&p, V2_RAW_VIEW, 5, 128) < 0);   // the general form never left it open
  OK(vproofLookupTb(&p, V2_RAW_VIEW, 5, 999) < 0 && vproofLookupTb(&p, 0xfffe, 5, 32) < 0);   // no such texture; not a buffer's format
  OK(vproofLookupTb(&p, 0xfffe, 5, 96) == 3);
  OK(!proof(t, 0xabd, 2, &g, &p)); OK(!proof(t, 0xabc, 3, &g, &p));
  OK(proof(line(t, 0xabc, 2, 0, 2, 0, "-", "0:65535:0=64"), 0xabc, 2, &g, &p) && !vproofBit(p.float_view_mask, 1));   // bound empty once: no kind
  OK(!proof(line(t, 0, 0, 0, 0, 0, "fffe:5:96=3", "-"), 0, 0, &g, &p));       // no slots and no key: never
  OK(proof(line(t, 0x77, 0, 0, 0, 0, "fffe:5:96=3", "-"), classKey(0, 0, 0x77), 0, &g, &p) == (fault == 2 ? 0 : 1));   // no slots: the hash of the code
  OK(classKey(5, 2, 0x77) == 5);
  VariantProof m = {0}; vproofMergeTb(&m, V2_RAW_VIEW, 5, 32, 2); vproofMergeTb(&m, V2_RAW_VIEW, 5, 32, 1); vproofMergeTb(&m, V2_RAW_VIEW, 6, 32, 1);
  OK(vproofLookupTb(&m, V2_RAW_VIEW, 5, 32) < 0 || vproofLookupTb(&m, V2_RAW_VIEW, 5, 32) > 30); OK(vproofLookupTb(&m, V2_RAW_VIEW, 6, 32) == 0);
  for (int k = 0; k < 4; k++) {   // guesses: off, both, kinds, sizes
    char w[2] = { (char)('0' + k), 0 }; setenv("XNATIVE_FIXED_GUESS", w, 1); FILE *f = fmemopen(t, strlen(t), "r");
    OK(classFacts(f, 0x1234, 2, &g, &p) == (k != 0) && (!k || (p.enabled && p.specialize == VARIANT_MSC_SLOT_CLASSES && p.guess == (k == 1 ? 3u : k == 2 ? V2_GUESS_KINDS : V2_GUESS_SIZES)))); fclose(f);
  }
  unsetenv("XNATIVE_FIXED_GUESS");
  // ---- the layered vertex program of the version with fixed formats: the one that reads its arguments as the vertex program beside it does, or none
  { static DxilAbi va, la; static uint8_t vl[4], ll[4]; static ExecBindSlot vs[2], ls[2]; memset(&va, 7, sizeof va); la = va;
    ShaderOutput vx = { .ir_bytes = vl, .ir_len = 4, .msc_abi = &va, .msc_abi_bytes = sizeof va, .bind_plan_hash = 9, .bind_slots = vs, .nbind_slots = 2 }, own = vx;
    own.ir_bytes = ll; own.msc_abi = &la; own.bind_slots = ls;
    OK(classLayersPick(0, NULL, NULL) == CLASS_LAYERS_NONE && classLayersPick(0, &vx, &own) == CLASS_LAYERS_NONE);
    OK(classLayersPick(1, NULL, NULL) == (fault == 11 ? CLASS_LAYERS_NONE : CLASS_LAYERS_GENERAL));   // 11: the fault of 28 to 30 Dec: only the pixel program has fixed formats, and the layers are forgotten
    if (fault == 12) ((uint8_t *)&la)[40] ^= 1;
    if (fault == 13) own.bind_plan_hash++;
    if (fault == 14) ((uint8_t *)ls)[sizeof(ExecBindSlot)] ^= 1;
    OK(classLayersPick(1, &vx, &own) == CLASS_LAYERS_OWN);
    OK(classLayersPick(1, &vx, NULL) == CLASS_LAYERS_NO_FIT);                                         // never the general layered program beside a vertex program with fixed formats
    ShaderOutput q = own; q.nbind_slots = 1; OK(classLayersPick(1, &vx, &q) == CLASS_LAYERS_NO_FIT); q = own; q.msc_abi_bytes--; OK(classLayersPick(1, &vx, &q) == CLASS_LAYERS_NO_FIT);
    q = own; q.ir_len = 0; OK(classLayersPick(1, &vx, &q) == CLASS_LAYERS_NO_FIT); q = own; q.msc_abi = NULL; OK(classLayersPick(1, &vx, &q) == CLASS_LAYERS_NO_FIT); }
  // ---- what may come out
  ExecBindSlot sl[2] = {{0}}; sl[1].user_word = 3; ShaderOutput so = {0}; uint8_t lib[4] = {1}; so.ir_bytes = lib; so.ir_len = 4; so.msc_abi = &s; so.msc_abi_bytes = sizeof s; so.nbind_slots = 2; so.bind_plan_hash = 0xabc; so.bind_slots = (void *)sl;
#define FRESH() do { s = g; s.flags |= DXIL_ABI_F_SLOT_CLASSES; } while (0)
#define FITS() classCompatible(&so, &g, 0xabc, sl, 2)
  // A wide copy must reproduce the cached formats even without the file
  // of observations that originally supplied them.
  FRESH();
  s.res_heap[0].min_bytes = 64;
  s.res_heap[1].comp_ty = 0;
  s.res_heap[1].atomic_u32 = DX_SRV_NORM_UNORM;
  s.res_heap[2].comp_ty = 1;
  s.res_heap[2].min_bytes = DX_VIEW_BY_FACT;
  s.res_heap[4].atomic_u32 = 4;
  OK(FITS());
  wideClassProof(&g, &s, &p);
  OK(p.enabled && p.specialize == VARIANT_MSC_SLOT_CLASSES);
  OK(vproofLookupMinBuf(&p, 0, 0xffff, 0) == 64);
  OK(vproofBit(p.float_view_mask, 1) && vproofBit(p.unorm_view_mask, 1));
  OK(vproofLookupTb(&p, V2_RAW_VIEW, 5, 32) == 1 && vproofLookupTb(&p, V2_RAW_VIEW, 5, 64) < 0);
  OK(vproofLookupTb(&p, 0xfffe, 5, 96) == 3);
  FRESH(); OK(!FITS());                                   // nothing fixed
  FRESH(); s.res_heap[1].comp_ty = 0; OK(FITS());
  FRESH(); s.res_heap[2].comp_ty = 1; s.res_heap[2].min_bytes = fault == 3 ? 0 : DX_VIEW_BY_FACT; OK(FITS());
  FRESH(); s.res_heap[2].comp_ty = 1; OK(!FITS());        // changed without a fact: the bind would not look
  FRESH(); s.res_heap[1].comp_ty = 0; s.res_heap[5].comp_ty = fault == 4 ? 0 : 1; OK(!FITS());   // something the general form had fixed is another
  FRESH(); s.res_heap[2].min_bytes = DX_VIEW_BY_FACT; OK(!FITS());
  FRESH(); s.res_heap[4].atomic_u32 = 4; OK(FITS()); s.res_heap[4].first_byte = 97; OK(!FITS());
  FRESH(); s.res_heap[1].comp_ty = 0; s.gx = 16; OK(!FITS());
  so.nbind_slots = 0; so.bind_slots = NULL; so.bind_plan_hash = 0; FRESH(); s.res_heap[4].atomic_u32 = 4; OK(classCompatible(&so, &g, 0, NULL, 0)); OK(!classCompatible(&so, &g, 0, sl, 2));
  // ---- buffers of 16-bit parts (dim 1..4) beside whole values (dim 0): each takes only facts of its own sort, and the bind notices every other format
  so.nbind_slots = 2; so.bind_slots = (void *)sl; so.bind_plan_hash = 0xabc;
  for (unsigned dim = 0; dim < 5; dim++) for (unsigned md = 0; md < 64; md++) {
    char tb[40]; sprintf(tb, "fffe:5:96=%u", md); g.res_heap[4].dim = (uint8_t)dim;
    const int fits = dim ? md >= 32 && md < 36 : md <= 30, want = fault == 9 ? md <= 30 : fits;
    OK((proof(line(t, 0xabc, 2, 0, 0, 0, tb, "-"), 0xabc, 2, &g, &p) && vproofLookupTb(&p, 0xfffe, 5, 96) == (int)md) == want);
    FRESH(); s.res_heap[4].atomic_u32 = (uint8_t)(md + 1); OK(FITS() == fits);
    for (unsigned now = 0; now < (dim ? 4u : 31u); now++) {
      const uint32_t word = dim ? now << DX_D16_SHIFT | 1234u : now;   // the number of elements beside the class must not matter
      OK(dxTypedMiss((uint8_t)dim, (uint8_t)(md + 1), word, 1234) == (fits && (fault == 10 ? word : now) != (dim ? md - 32u : md)));
      OK(!dxTypedMiss((uint8_t)dim, (uint8_t)(md + 1), word, 0) && !dxTypedMiss((uint8_t)dim, 0, word, 1234));
    }
  }
  g.res_heap[4].dim = 0;
  // ---- 2. at the bind, against a model of what is read: (kind the code reads, texture it finds)
  for (int fact = 0; fact < 2; fact++) for (uint32_t ty = 0; ty < 4; ty++) for (int slot = 0; slot < 2; slot++) for (uint32_t at = 0; at < 2; at++) {
    if (!fact && slot == 0 && ty < 3 && at) continue;
    DxilResEntry e = R(slot ? 1 : 0xfffe, 5, 32, DX_BIND_SRV, (uint8_t)ty); e.atomic_u32 = (uint8_t)at; if (fact && !slot && ty < 3) e.min_bytes = DX_VIEW_BY_FACT;
    // The general form: an open texture (what a fact fixes was open) reads the float stand-in as floats, a fixed one the stand-in of its kind. This one: the same by its own entry.
    const uint32_t general = e.min_bytes || (slot && ty < 3) ? 3 : ty, reads_general = general == 3 ? 0 : general, reads_this = ty == 3 ? 0 : ty;
    const int same = !at && (slot ? ty == 3 : reads_general == reads_this);
    const int got = fault == 5 && !slot ? 1 : fault == 6 && !slot ? e.comp_ty == 3 && e.bp_slot < VARIANT_MAX_SLOTS : xnClassEmptyOk(&e);
    OK(got == same || (fault == 0 && slot && !same && !got));
    for (uint32_t now = 0; now < 3; now++) OK((fault == 7 ? 1 : xnClassRawOk(&e, now)) == (slot || !e.min_bytes || now == ty));
  }
  // ---- 3. giving up
  XnClassTries tr = {0}; int tried = 0;
  for (int i = 0; i < 25600; i++) if (fault == 8 || xnClassTry(&tr)) { tried++; xnClassSaw(&tr, 0); }
  OK(tried > 32 && tried <= 32 + 100);
  int i = 0; while (!xnClassTry(&tr)) i++;
  xnClassSaw(&tr, 1); OK(i < 256 && xnClassTry(&tr) && xnClassTry(&tr));   // holds again: back at once
  tr = (XnClassTries){0};
  for (tried = i = 0; i < 1000; i++) if (xnClassTry(&tr)) { tried++; xnClassSaw(&tr, i % 3 != 0); }
  OK(tried == 1000);   // one failure in three is still worth it
  printf("test_class_facts: %d checks, %d wrong\n", g_n, g_bad); return g_bad ? 1 : 0;
}
