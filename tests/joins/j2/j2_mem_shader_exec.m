// mem, shader (through its C interface) and exec together on real Metal 4: compiles console compute shaders to Metal, runs them, checks the exact
// buffer and image output, and checks that GpuEnv.fault traps foreign and stale image descriptor tags.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include "exec.h"
#include "gpu_abi.h"
#include "mem.h"
#include "shader.h"
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static const char *g_op = "init";
static _Atomic int g_fatal_faults = 0;

static void fail(const char *fmt, ...) __attribute__((noreturn, format(printf, 1, 2)));
static void fail(const char *fmt, ...) {
  fprintf(stderr, "[FAIL] %s: ", g_op);
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fputc('\n', stderr);
  exit(1);
}

static void deadline(int sig) {
  (void)sig;
  const char msg[] = "[FAIL] j2 deadline\n";
  (void)write(STDERR_FILENO, msg, sizeof(msg) - 1);
  _exit(1);
}

static void on_fault(void *ctx, const char *name, const char *detail) {
  (void)ctx;
  atomic_fetch_add(&g_fatal_faults, 1);
  fprintf(stderr, "j2 exec fault [%s]: %s\n", name, detail);
}

static NSData *assemble_metallib(const uint8_t *ir, size_t ir_len, const char *tag) {
  if (ir_len >= 4 && memcmp(ir, "MTLB", 4) == 0)
    return [NSData dataWithBytes:ir length:ir_len];
  char ll_path[1024], air_path[1024], lib_path[1024];
  snprintf(ll_path, sizeof(ll_path), XN_TEST_TMP "/xn_j2_%s_%d.ll", tag, (int)getpid());
  snprintf(air_path, sizeof(air_path), XN_TEST_TMP "/xn_j2_%s_%d.air", tag, (int)getpid());
  snprintf(lib_path, sizeof(lib_path), XN_TEST_TMP "/xn_j2_%s_%d.metallib", tag, (int)getpid());
  FILE *f = fopen(ll_path, "wb");
  if (!f || fwrite(ir, 1, ir_len, f) != ir_len) fail("write %s", ll_path);
  fclose(f);

  char cmd[4352];
  snprintf(cmd, sizeof(cmd),
           "xcrun --sdk macosx metal -mmacosx-version-min=26.0 -x ir -c '%s' -o '%s' && "
           "xcrun --sdk macosx metallib '%s' -o '%s'",
           ll_path, air_path, air_path, lib_path);
  int rc = system(cmd);
  if (rc != 0) fail("metal/metallib assembly failed (rc=%d) for %s", rc, tag);
  NSData *data = [NSData dataWithContentsOfFile:@(lib_path)];
  unlink(ll_path);
  unlink(air_path);
  unlink(lib_path);
  if (!data || data.length == 0) fail("empty metallib for %s", tag);
  return data;
}

static NSData *compile_guest_shader(const char *path, ShaderReflect *reflect_out) {
  NSData *guest = [NSData dataWithContentsOfFile:@(path)];
  if (!guest || guest.length == 0) fail("cannot read guest shader %s", path);
  ShaderCompileOpts opts = {.flags = SHADER_OPT_ENGINE_ABI | SHADER_OPT_FAULT_TRAP,
                            .simd_width = 0,
                            .static_sampler_base = 0};
  ShaderOutput out = {0};
  ShaderErr err = shaderCompile((const uint8_t *)guest.bytes, guest.length, &opts, &out);
  if (err != SHADER_OK) fail("shaderCompile(%s) err=%d: %s", path, err, out.why);
  if (reflect_out) *reflect_out = out.reflect;
  NSData *lib = assemble_metallib(out.ir_bytes, out.ir_len, out.entry);
  shaderFree(&out);
  return lib;
}

static void mem_write(Mem *mem, uint64_t va, const void *src, size_t len) {
  uint64_t bad = 0;
  void *p = memHostBegin(mem, va, len, MEM_W, &bad);
  if (!p) fail("memHostBegin write %#llx failed at %#llx", (unsigned long long)va, (unsigned long long)bad);
  memcpy(p, src, len);
  memHostEnd(mem, va, len);
}

static void mem_read(Mem *mem, uint64_t va, void *dst, size_t len) {
  uint64_t bad = 0;
  void *p = memHostBegin(mem, va, len, MEM_R, &bad);
  if (!p) fail("memHostBegin read %#llx failed at %#llx", (unsigned long long)va, (unsigned long long)bad);
  memcpy(dst, p, len);
  memHostEnd(mem, va, len);
}

static void submit_and_drain(Exec *exec, ExecStream *s) {
  s->version = EXEC_VERSION;
  ExecRefusal ref = {0};
  if (execCheckWith(exec, s, &ref, 1)) fail("execCheckWith op %u: %s", ref.op, ref.what);
  if (!execSubmit(exec, 0, s)) fail("execSubmit failed");
  execDrain(exec);
}

int main(int argc, char **argv) {
  @autoreleasepool {
    int neg = (argc > 1 && strcmp(argv[1], "--neg") == 0);
    signal(SIGALRM, deadline);
    alarm(25);

    g_op = "abi_parity";
    if (shaderVerifyAbiLayout() != 0) fail("shaderVerifyAbiLayout failed");

    const char *corpus = getenv("XNATIVE_CORPUS");
    if (!corpus || !*corpus) corpus = "data/corpus";
    char buf_shader_path[512], img_shader_path[512];
    snprintf(buf_shader_path, sizeof(buf_shader_path), "%s/frames/vqis/shaders/da72acbf805a315d.compute.bin", corpus);
    snprintf(img_shader_path, sizeof(img_shader_path), "%s/frames/vqis/shaders/d45605a5d90e5ab7.compute.bin", corpus);

    g_op = "compile_shaders";
    ShaderReflect buf_ref = {0}, img_ref = {0};
    NSData *buf_lib = compile_guest_shader(buf_shader_path, &buf_ref);
    NSData *img_lib = compile_guest_shader(img_shader_path, &img_ref);
    if (buf_ref.stage != SHADER_STAGE_COMPUTE || img_ref.stage != SHADER_STAGE_COMPUTE)
      fail("unexpected stages %d/%d", buf_ref.stage, img_ref.stage);

    g_op = "init_device";
    id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
    if (!dev || ![dev supportsFamily:MTLGPUFamilyMetal4]) fail("Metal 4 device required");

    MemErr me;
    Mem *mem = memCreate((__bridge void *)dev, &me);
    if (!mem) fail("memCreate: %s", memText(me));

    uint64_t base = 0;
    uint32_t pages = 0;
    if (memReserve(mem, 0, 4 * MEM_PAGE, MEM_PAGE, MEM_LO, MEM_HI, &base) != MEM_OK) fail("memReserve");
    if (memPages(mem, 4, 1, &pages) != MEM_OK) fail("memPages");
    uint32_t plist[4] = {pages, pages + 1, pages + 2, pages + 3};
    if (memMap(mem, base, plist, 4, MEM_W) != MEM_OK) fail("memMap");

    ExecConfig cfg = {
      .flags = neg ? EXEC_CHECK_FATAL : 0,
      .queues = 1,
      .view_rows = 64,
      .sampler_rows = 8,
      .fault = on_fault,
    };
    ExecErr ee;
    Exec *exec = execCreate((__bridge void *)dev, mem, &cfg, &ee);
    if (!exec) fail("execCreate: %d", ee);

    // Map guest pages to GPU
    ExecOp map_op = {EXEC_OP_MAP, 0};
    ExecMap emap = {.va = base, .pages = 4};
    ExecStream map_s = {.nops = 1, .ops = &map_op, .nmaps = 1, .maps = &emap, .npage_list = 4, .page_list = plist};
    submit_and_drain(exec, &map_s);

    g_op = "create_pipelines";
    char why[160] = {0};
    ExecPipelineDesc bp = {.compute_lib = buf_lib.bytes, .compute_bytes = buf_lib.length,
                           .group = {buf_ref.group[0], buf_ref.group[1], buf_ref.group[2]}};
    bp.key[0] = 1;
    ExecHandle buf_pipe = execPipeline(exec, &bp, why);
    if (!buf_pipe) fail("execPipeline(buf): %s", why);

    ExecPipelineDesc ip = {.compute_lib = img_lib.bytes, .compute_bytes = img_lib.length,
                           .group = {img_ref.group[0], img_ref.group[1], img_ref.group[2]}};
    ip.key[0] = 2;
    ExecHandle img_pipe = execPipeline(exec, &ip, why);
    if (!img_pipe) fail("execPipeline(img): %s", why);

    // Test 1: Real buffer UAV compute shader via native 16-byte RDNA2 V# descriptor
    g_op = "buffer_compute_dispatch";
    uint64_t desc_va = base + 0x1000;
    uint64_t out_va  = base + 0x2000;
    uint32_t init_buf[16];
    for (int i = 0; i < 16; i++) init_buf[i] = 0xA5A5A5A5u;
    mem_write(mem, out_va, init_buf, sizeof(init_buf));

    // Native 16-byte RDNA2 V#: w0=base_lo, w1=base_hi|(stride<<16), w2=num_records, w3=XYZW+OOB=3 (raw bytes)
    uint32_t vsharp[4] = {
      (uint32_t)(out_va & 0xFFFFFFFFu),
      (uint32_t)((out_va >> 32) & 0xFFFFu), // stride = 0 (raw bytes)
      64u,                                  // 64 bytes
      4u | (5u << 3) | (6u << 6) | (7u << 9) | (3u << 28)
    };
    mem_write(mem, desc_va, vsharp, sizeof(vsharp));

    uint32_t user_words[8] = {0};
    user_words[4] = (uint32_t)(desc_va & 0xFFFFFFFFu);
    ExecOp dop = {EXEC_OP_DISPATCH, 0};
    ExecDispatch disp = {.pipeline = buf_pipe, .count = {1, 1, 1}};
    ExecBind bind = {.compute = {.user_at = 0, .user_words = 8},
                     .view_heap = desc_va & ~0xFFFFFFFFULL};
    ExecStream ds = {.nops = 1, .ops = &dop, .ndispatches = 1, .dispatches = &disp,
                     .nbinds = 1, .binds = &bind,
                     .upload = (const uint8_t *)user_words, .upload_bytes = sizeof(user_words)};
    submit_and_drain(exec, &ds);

    uint32_t got_buf[16] = {0};
    mem_read(mem, out_va, got_buf, sizeof(got_buf));
    const uint32_t want_buf[6] = {0u, 0u, 1182793728u, 0u, 1182793728u, 0u};
    for (int i = 0; i < 6; i++) {
      if (got_buf[i] != want_buf[i])
        fail("buffer word %d: got 0x%08x want 0x%08x", i, got_buf[i], want_buf[i]);
    }
    for (int i = 6; i < 16; i++) {
      if (got_buf[i] != 0xA5A5A5A5u)
        fail("buffer guard word %d clobbered: 0x%08x", i, got_buf[i]);
    }

    // Test 2: Real image UAV compute shader via GfxImageWords + GpuViewRow
    g_op = "image_compute_dispatch";
    enum { W = 16, H = 16 };
    ExecTextureDesc td = {
      .format = MTLPixelFormatRGBA8Unorm,
      .type = MTLTextureType2DArray,
      .width = W, .height = H, .depth = 1, .levels = 1, .slices = 1, .samples = 1,
      .usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite,
    };
    ExecHandle tex = execTexture(exec, &td);
    if (!tex) fail("execTexture failed");
    const uint32_t row_id = 3, gen = 7;
    execViewRow(exec, row_id, gen, 0, tex, 0, 0);

    uint64_t upload_va = base + 0x4000;
    uint32_t fill_px[W * H];
    for (int i = 0; i < W * H; i++) fill_px[i] = 0xDEADBEEFu;
    mem_write(mem, upload_va, fill_px, sizeof(fill_px));

    ExecOp cop = {EXEC_OP_COPY, 0};
    ExecCopy cp = {.kind = EXEC_COPY_TO_TEXTURE, .to_texture = tex,
                   .from_va = upload_va, .bytes = sizeof(fill_px), .row_bytes = W * 4,
                   .size = {W, H, 1}};
    ExecStream cs = {.nops = 1, .ops = &cop, .ncopies = 1, .copies = &cp};
    submit_and_drain(exec, &cs);

    uint64_t img_desc_va = base + 0x1100;
    uint32_t img_words[8] = {
      XN_DESC_IMAGE_W0, 0, 0, 0,
      row_id, gen, ~row_id, XN_DESC_IMAGE_W7
    };
    if (neg) {
      // Seeded negative control: foreign image descriptor tag must trigger fatal exec fault.
      img_words[0] ^= 1u;
    }
    mem_write(mem, img_desc_va, img_words, sizeof(img_words));

    user_words[4] = (uint32_t)(img_desc_va & 0xFFFFFFFFu);
    disp = (ExecDispatch){.pipeline = img_pipe, .count = {W / 8, H / 8, 1}};
    bind.view_heap = img_desc_va & ~0xFFFFFFFFULL;
    submit_and_drain(exec, &ds);

    if (neg) {
      if (atomic_load(&g_fatal_faults) > 0 || execCount(exec).descriptor_faults > 0) {
        fprintf(stderr, "j2_mem_shader_exec --neg: caught expected foreign descriptor fault\n");
        return 1;
      }
      fprintf(stderr, "FAIL: --neg did not catch corrupted descriptor!\n");
      return 0;
    }

    if (execCount(exec).descriptor_faults != 0)
      fail("unexpected descriptor faults on valid image dispatch: %llu",
           (unsigned long long)execCount(exec).descriptor_faults);

    uint32_t readback[W * H];
    memset(readback, 0xCC, sizeof(readback));
    uint32_t reg[6] = {0, 0, 0, W, H, 1};
    if (!execReadTexture(exec, tex, 0, 0, reg, readback, sizeof(readback)))
      fail("execReadTexture failed");
    for (int i = 0; i < W * H; i++) {
      if (readback[i] != 0u) fail("image pixel %d not cleared: 0x%08x", i, readback[i]);
    }

    // Test 3: Verify GpuEnv.fault traps foreign AND stale descriptors in positive mode
    g_op = "fault_trap_foreign";
    submit_and_drain(exec, &cs); // refill with 0xDEADBEEF
    img_words[0] ^= 1u;          // foreign tag
    mem_write(mem, img_desc_va, img_words, sizeof(img_words));
    submit_and_drain(exec, &ds);
    uint64_t faults1 = execCount(exec).descriptor_faults;
    if (faults1 == 0) fail("foreign descriptor was not trapped in GpuEnv.fault");
    if (!execReadTexture(exec, tex, 0, 0, reg, readback, sizeof(readback))) fail("execReadTexture 2");
    for (int i = 0; i < W * H; i++) {
      if (readback[i] != 0xDEADBEEFu) fail("foreign descriptor still wrote pixel %d: 0x%08x", i, readback[i]);
    }

    g_op = "fault_trap_stale";
    img_words[0] = XN_DESC_IMAGE_W0;
    img_words[5] = gen + 1; // stale generation
    mem_write(mem, img_desc_va, img_words, sizeof(img_words));
    submit_and_drain(exec, &ds);
    uint64_t faults2 = execCount(exec).descriptor_faults;
    if (faults2 <= faults1) fail("stale descriptor generation was not trapped in GpuEnv.fault");

    // Clean teardown
    g_op = "teardown";
    execRowReleaseAfterQueued(exec, row_id);
    execReleaseAfterQueued(exec, tex);
    execReleaseAfterQueued(exec, buf_pipe);
    execReleaseAfterQueued(exec, img_pipe);
    execDrain(exec);
    uint32_t unmap_list[4] = {MEM_NONE, MEM_NONE, MEM_NONE, MEM_NONE};
    map_s.page_list = unmap_list;
    submit_and_drain(exec, &map_s);
    execDestroy(exec);
    memRelease(mem, base, 4 * MEM_PAGE);
    memFree(mem, pages, 4);
    memDestroy(mem);

    alarm(0);
    printf("j2_mem_shader_exec: PASS (real buf+img guest shaders on GpuEnv, foreign+stale faults trapped=%llu)\n",
           (unsigned long long)faults2);
    return 0;
  }
}
