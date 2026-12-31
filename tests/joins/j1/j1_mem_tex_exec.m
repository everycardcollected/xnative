#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include "exec.h"
#include "mem.h"
#include "tex.h"
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

enum { WIDTH = 29, HEIGHT = 23, TILE = 4096, PART = 16384, PIXELS = WIDTH * HEIGHT };
enum { SCRATCH = 1, OLD_ALIAS = 2, NEW_ALIAS = 3, VIRTUAL_PAGES = 4, PHYSICAL_PAGES = 3 };
enum { LABEL_OFFSET = 3 * TILE, UPLOAD_OFFSET = PART, RESULT_OFFSET = 2 * PART };
enum { R8G8B8A8_UNORM = 28, LINEAR = 0, TILE_4KB_S = 5 };

typedef struct {
    const char *name;
    unsigned offset, mode, writable, height;
    TexId id;
    ExecHandle twin;
    unsigned row;
} Texture;

typedef struct {
    Mem *mem;
    Tex *tex;
    Exec *exec;
    ExecHandle sample;
    uint64_t base;
    uint32_t pages;
    unsigned backing, next_row;
    _Atomic uint64_t ticket, entered;
    _Atomic uint32_t released;
    uint8_t expect[2][MEM_PAGE];
} Fixture;

static const char *operation;

static void fail(const char *format, ...) __attribute__((noreturn, format(printf, 1, 2)));
static void fail(const char *format, ...) {
    fprintf(stderr, "[FAIL] %s: ", operation);
    va_list args;
    va_start(args, format);
    vfprintf(stderr, format, args);
    va_end(args);
    fputc('\n', stderr);
    exit(1);
}

static void deadline(int sig) {
    (void)sig;
    const char msg[] = "[FAIL] deadline: last OP did not return\n";
    (void)write(STDERR_FILENO, msg, sizeof(msg) - 1);
    _exit(1);
}

static void op(const char *name) {
    operation = name;
    fprintf(stderr, "OP %s\n", name);
    alarm(4);
}

static void mem_ok(MemErr err, const char *call) {
    if (err != MEM_OK) fail("%s: %s", call, memText(err));
}

static void bytes_equal(const uint8_t *got, const uint8_t *want, size_t n, const char *where) {
    for (size_t i = 0; i < n; i++)
        if (got[i] != want[i])
            fail("%s byte %#zx: got %#04x, expected %#04x", where, i, got[i], want[i]);
}

// One 32x32, 32-bit 4KB_S tile. Read the address bits from most to least
// significant: x4 y4 x3 y3 x2 y2 y1 y0 x1 x0, then the two byte bits.
static unsigned pixel_offset(const Texture *tex, unsigned x, unsigned y) {
    if (tex->mode == LINEAR) return tex->offset + y * 256 + x * 4;
    const unsigned order[] = {x >> 4, y >> 4, x >> 3, y >> 3, x >> 2,
                              y >> 2, y >> 1, y, x >> 1, x};
    unsigned pixel = 0;
    for (unsigned i = 0; i < sizeof(order) / sizeof(*order); i++)
        pixel = pixel * 2 + (order[i] & 1);
    return tex->offset + 4 * pixel;
}

static uint32_t mix(uint32_t x) {
    x ^= x >> 16;
    x *= 0x7feb352d;
    x ^= x >> 15;
    x *= 0x846ca68b;
    return x ^ (x >> 16);
}

static uint64_t va(const Fixture *f, unsigned page, unsigned offset) {
    return f->base + page * MEM_PAGE + offset;
}

static uint8_t *begin(Fixture *f, uint64_t address, size_t len, unsigned rights) {
    uint64_t bad;
    uint8_t *p = memHostBegin(f->mem, address, len, rights, &bad);
    if (!p) fail("memHostBegin at %#llx refused at %#llx",
                 (unsigned long long)address, (unsigned long long)bad);
    return p;
}

static void store(Fixture *f, uint64_t address, const void *bytes, size_t len) {
    memcpy(begin(f, address, len, MEM_W), bytes, len);
    memHostEnd(f->mem, address, len);
}

static void compare(Fixture *f, uint64_t address, const uint8_t *want, size_t len, const char *where) {
    bytes_equal(begin(f, address, len, MEM_R), want, len, where);
    memHostEnd(f->mem, address, len);
}

static void check_title(Fixture *f) {
    compare(f, f->base, f->expect[f->backing], MEM_PAGE, "title page");
}

static void hand_to_exec(Fixture *f, const TexJob *jobs, uint32_t n) {
    _Static_assert(sizeof(TexJob) == sizeof(ExecConvert), "job ABI");
    ExecConvert *wire = malloc(n * sizeof(*wire));
    if (!wire) fail("conversion job allocation");
    memcpy(wire, jobs, n * sizeof(*wire));
    execConvert(f->exec, wire, n);
    free(wire);
}

static void sync_textures(Fixture *f) {
    TexJob jobs[32];
    const uint32_t cap = sizeof(jobs) / sizeof(*jobs);
    uint32_t n;
    do {
        n = texSync(f->tex, jobs, cap);
        if (n) hand_to_exec(f, jobs, n < cap ? n : cap);
    } while (n > cap);
    texHanded(f->tex);
}

static void ended(void *ctx, uint64_t ticket, int failed) {
    Fixture *f = ctx;
    if (failed) return; // exec reports the device error with its ticket
    atomic_store(&f->entered, ticket);
    if (f->tex) {
        TexJob jobs[32];
        const uint32_t cap = sizeof(jobs) / sizeof(*jobs);
        uint32_t n;
        do {
            n = texEnded(f->tex, ticket, jobs, cap);
            if (n) hand_to_exec(f, jobs, n < cap ? n : cap);
        } while (n > cap);
    }
    atomic_store(&f->ticket, ticket);
}

static uint32_t mapped(void *ctx, uint64_t addr, const uint32_t *pages, uint32_t n,
                       ExecConvert *jobs, uint32_t cap) {
    Fixture *f = ctx;
    if (!f->tex) return 0;
    TexJob *out = malloc(cap * sizeof(*out));
    if (!out) fail("mapped job allocation");
    uint32_t count = texMapped(f->tex, addr, pages, n, out, cap);
    memcpy(jobs, out, (count < cap ? count : cap) * sizeof(*jobs));
    free(out);
    return count;
}

static uint64_t write_back(void *ctx, const TexJob *jobs, uint32_t n) {
    Fixture *f = ctx;
    // These traces call title memory after draining; no queue remains held.
    uint64_t before = atomic_load(&f->ticket);
    hand_to_exec(f, jobs, n);
    execDrain(f->exec);
    if (atomic_load(&f->ticket) <= before) fail("write-back produced no completed ticket");
    return atomic_load(&f->ticket);
}

static void gone(void *ctx, uint32_t twin, uint32_t stencil, uint64_t after) {
    Fixture *f = ctx;
    execRelease(f->exec, twin, after);
    if (stencil) execRelease(f->exec, stencil, after);
    atomic_fetch_add(&f->released, 1);
}

static void enqueue(Fixture *f, unsigned q, ExecStream *s) {
    s->version = EXEC_VERSION;
    ExecRefusal refused;
    if (execCheckWith(f->exec, s, &refused, 1)) fail("stream op %u: %s", refused.op, refused.what);
    if (!execSubmit(f->exec, q, s)) fail("execSubmit queue %u", q);
}

static void submit(Fixture *f, unsigned q, ExecStream *s) {
    sync_textures(f);
    enqueue(f, q, s);
    execDrain(f->exec);
}

static void gpu_map(Fixture *f, unsigned q, unsigned start, const uint32_t *pages, unsigned n) {
    ExecOp ops[] = {{EXEC_OP_MAP, 0}};
    ExecMap map = {.va = va(f, start, 0), .pages = n};
    ExecStream s = {.nops = 1, .ops = ops, .nmaps = 1, .maps = &map,
                    .npage_list = n, .page_list = pages};
    if (f->tex) sync_textures(f);
    enqueue(f, q, &s);
    execDrain(f->exec);
}

static void init(Fixture *f, const char *library) {
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    if (!device) fail("MTLCreateSystemDefaultDevice");
    MemErr me;
    f->mem = memCreate((__bridge void *)device, &me);
    if (!f->mem) fail("memCreate: %s", memText(me));
    mem_ok(memReserve(f->mem, 0, VIRTUAL_PAGES * MEM_PAGE, MEM_PAGE, MEM_LO, MEM_HI, &f->base), "memReserve");
    mem_ok(memPages(f->mem, PHYSICAL_PAGES, 1, &f->pages), "memPages");
    const uint32_t cpu[] = {f->pages, f->pages + 1, f->pages, f->pages + 2};
    mem_ok(memMap(f->mem, f->base, cpu, VIRTUAL_PAGES, MEM_W), "memMap");

    for (unsigned p = 0; p < 2; p++) {
        for (unsigned i = 0; i < MEM_PAGE; i++)
            f->expect[p][i] = (uint8_t)mix(i + p * MEM_PAGE);
        store(f, va(f, OLD_ALIAS + p, 0), f->expect[p], MEM_PAGE);
    }
    ExecConfig config = {.flags = EXEC_CHECK_FATAL, .queues = 2, .view_rows = 128,
                         .sampler_rows = 1, .ended = ended, .mapped = mapped, .ctx = f};
    ExecErr ee;
    f->exec = execCreate((__bridge void *)device, f->mem, &config, &ee);
    if (!f->exec) fail("execCreate: %d", ee);
    gpu_map(f, 0, 0, cpu, 2);
    f->tex = texCreate(f->mem);
    if (!f->tex) fail("texCreate");
    texSetRun(f->tex, write_back, f);
    texSetGone(f->tex, gone, f);
    execKernels(f->exec, texKernelSource());
    f->next_row = 1;

    NSData *lib = [NSData dataWithContentsOfFile:@(library)];
    if (!lib) fail("read sample metallib %s", library);
    ExecPipelineDesc desc = {.compute_lib = lib.bytes, .compute_bytes = lib.length, .group = {8, 8, 1}};
    char why[160];
    f->sample = execPipeline(f->exec, &desc, why);
    if (!f->sample) fail("execPipeline: %s", why);
}

static void finish(Fixture *f) {
    execDrain(f->exec);
    texDestroy(f->tex);
    f->tex = NULL;
    const uint32_t unmapped[] = {MEM_NONE, MEM_NONE};
    gpu_map(f, 0, 0, unmapped, 2);
    execRelease(f->exec, f->sample, atomic_load(&f->ticket));
    execDestroy(f->exec);
    mem_ok(memRelease(f->mem, f->base, VIRTUAL_PAGES * MEM_PAGE), "memRelease");
    mem_ok(memFree(f->mem, f->pages, PHYSICAL_PAGES), "memFree");
    memDestroy(f->mem);
}

static Texture tiled(const char *name, unsigned offset, unsigned writable) {
    return (Texture){.name = name, .offset = offset, .mode = TILE_4KB_S,
                     .writable = writable, .height = HEIGHT};
}

static void add(Fixture *f, Texture *t) {
    TexDesc title = {.format = R8G8B8A8_UNORM, .dimension = 2, .width = WIDTH, .height = t->height,
                     .depth = 1, .levels = 1, .slices = 1, .samples = 1, .mode = t->mode};
    TexFormat format;
    char why[96];
    if (texFormat(title.format, &format, why) != TEX_OK) fail("texFormat %s: %s", t->name, why);
    if (format.metal != MTLPixelFormatRGBA8Unorm || format.metal_uint != MTLPixelFormatR32Uint)
        fail("RGBA8 format/view got %u/%u", format.metal, format.metal_uint);
    ExecTextureDesc desc = {.format = format.metal, .type = MTLTextureType2D,
                            .width = WIDTH, .height = t->height, .depth = 1, .levels = 1, .slices = 1,
                            .samples = 1, .usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView};
    t->twin = execTexture(f->exec, &desc);
    if (!t->twin) fail("execTexture %s", t->name);
    t->row = f->next_row++;
    execViewRow(f->exec, t->row, 1, t->twin, 0, 0, 0);
    if (texAdd(f->tex, &title, f->base + t->offset, t->twin, 0, t->writable, &t->id) != TEX_OK)
        fail("texAdd %s", t->name);
}

static void remove_texture(Fixture *f, Texture *t) {
    const uint64_t ticket = atomic_load(&f->ticket);
    execRowRelease(f->exec, t->row, ticket);
    texRemove(f->tex, t->id, ticket);
    t->id = 0;
}

static void title_pixel(Fixture *f, const Texture *t, unsigned x, unsigned y, uint32_t value) {
    unsigned at = pixel_offset(t, x, y);
    store(f, f->base + at, &value, sizeof(value));
    memcpy(f->expect[f->backing] + at, &value, sizeof(value));
}

static void title_pixels(Fixture *f, const Texture *t, uint32_t salt) {
    size_t span = t->mode == LINEAR ? t->height * 256 : TILE;
    uint8_t *want = f->expect[f->backing];
    for (unsigned y = 0; y < t->height; y++)
        for (unsigned x = 0; x < WIDTH; x++) {
            uint32_t v = mix(salt + y * WIDTH + x);
            memcpy(want + pixel_offset(t, x, y), &v, sizeof(v));
        }
    store(f, f->base + t->offset, want + t->offset, span);
}

static void twin_pixels(Fixture *f, const Texture *t, unsigned q, unsigned x, unsigned y,
                        unsigned width, unsigned height, uint32_t salt) {
    uint32_t upload[PIXELS];
    for (unsigned j = 0; j < height; j++)
        for (unsigned i = 0; i < width; i++) {
            uint32_t v = mix(salt + j * width + i);
            upload[j * width + i] = v;
            memcpy(f->expect[f->backing] + pixel_offset(t, x + i, y + j), &v, sizeof(v));
        }
    size_t bytes = width * height * sizeof(*upload);
    const uint64_t src = va(f, SCRATCH, UPLOAD_OFFSET);
    store(f, src, upload, bytes);
    ExecOp ops[] = {{EXEC_OP_COPY, 0}};
    ExecCopy copy = {.kind = EXEC_COPY_TO_TEXTURE, .from_va = src, .to_texture = t->twin,
                     .bytes = bytes, .row_bytes = width * sizeof(*upload),
                     .to_origin = {x, y}, .size = {width, height, 1}};
    ExecStream s = {.nops = 1, .ops = ops, .ncopies = 1, .copies = &copy};
    submit(f, q, &s);
}

typedef struct {
    ExecOp op;
    ExecDispatch dispatch;
    ExecBind bind;
    struct { uint64_t out; uint32_t row, width, height, pad; } args;
    ExecStream stream;
} Sample;

static void sample_stream(Fixture *f, const Texture *t, Sample *s) {
    uint8_t poison[sizeof(uint32_t) * PIXELS];
    memset(poison, 0xa5, sizeof(poison));
    store(f, va(f, SCRATCH, RESULT_OFFSET), poison, sizeof(poison));
    *s = (Sample){.op = {EXEC_OP_DISPATCH, 0},
                  .dispatch = {.pipeline = f->sample, .count = {(WIDTH + 7) / 8, (t->height + 7) / 8, 1}},
                  .bind.compute.user_words = sizeof(s->args) / 4,
                  .args = {va(f, SCRATCH, RESULT_OFFSET), t->row, WIDTH, t->height, 0}};
    s->stream = (ExecStream){.nops = 1, .ops = &s->op, .ndispatches = 1, .dispatches = &s->dispatch,
                             .nbinds = 1, .binds = &s->bind, .upload = (const uint8_t *)&s->args,
                             .upload_bytes = sizeof(s->args)};
}

static void check_sample(Fixture *f, const Texture *t) {
    uint8_t want[sizeof(uint32_t) * PIXELS];
    for (unsigned y = 0; y < t->height; y++)
        for (unsigned x = 0; x < WIDTH; x++)
            memcpy(want + 4 * (y * WIDTH + x),
                   f->expect[f->backing] + pixel_offset(t, x, y), 4);
    compare(f, va(f, SCRATCH, RESULT_OFFSET), want, WIDTH * t->height * 4, t->name);
}

static void sample(Fixture *f, const Texture *t, unsigned q) {
    Sample s;
    sample_stream(f, t, &s);
    submit(f, q, &s.stream);
    check_sample(f, t);
}

static void convert_both(Fixture *f) {
    Texture a = tiled("tiled sample", 0, 2);
    add(f, &a);
    op("CPU tiled store, GPU sample queue 0");
    title_pixels(f, &a, 74);
    sample(f, &a, 0);

    op("GPU rows to twin queue 1, CPU page load");
    twin_pixels(f, &a, 1, 0, 0, WIDTH, HEIGHT, 116);
    check_title(f);

    op("CPU patch, partial conversion and GPU patch across queues");
    title_pixel(f, &a, 19, 18, 0xe31759bd);
    twin_pixels(f, &a, 0, 2, 7, 1, 1, 129);
    sample(f, &a, 1);
    check_title(f);
    remove_texture(f, &a);
}

static void shared(Fixture *f) {
    Texture a = tiled("CPU neighbour", 0, 0), b = tiled("GPU neighbour", TILE, 2);
    add(f, &a);
    add(f, &b);
    op("GPU writes one texture of a shared 16 KiB part");
    twin_pixels(f, &b, 0, 0, 0, WIDTH, HEIGHT, 313);
    op("CPU writes the other texture through a shared mark");
    title_pixels(f, &a, 527);
    sample(f, &a, 1);
    sample(f, &b, 0);
    check_title(f);
    remove_texture(f, &a);
    remove_texture(f, &b);
}

static void lifecycle(Fixture *f) {
    Texture a = tiled("tiled resource", 0, 2);
    Texture b = {.name = "overlapping linear resource", .height = 11, .mode = LINEAR};
    add(f, &a);
    twin_pixels(f, &a, 0, 0, 0, WIDTH, HEIGHT, 81);

    op("add overlapping resource and initialise it");
    add(f, &b);
    title_pixels(f, &b, 619);
    sample(f, &b, 1);

    op("texActivate tiled resource and initialise it on GPU");
    texActivate(f->tex, a.id);
    if (texAt(f->tex, f->base) != a.id) fail("texActivate did not change active resource");
    twin_pixels(f, &a, 0, 0, 0, WIDTH, HEIGHT, 941);
    sample(f, &a, 1);

    op("texRemove GPU-owned texture and load former title bytes");
    unsigned released = atomic_load(&f->released);
    remove_texture(f, &a);
    if (atomic_load(&f->released) != released) fail("twin released before a GPU part was written back");
    compare(f, f->base, f->expect[f->backing], TILE, "removed title texture");
    if (atomic_load(&f->released) != released + 1) fail("twin kept after last write-back");
    remove_texture(f, &b);
}

static void remap(Fixture *f, unsigned q, unsigned backing) {
    uint32_t page = f->pages + (backing ? 2 : 0);
    // Keep the old CPU map while the GPU edit and its conversions execute.
    gpu_map(f, q, 0, &page, 1);
    if (memGpuPageAt(f->mem, f->base) != page) fail("GPU page edit missing");
    uint32_t old = f->pages + (f->backing ? 2 : 0);
    if (memPageAt(f->mem, f->base) != old) fail("GPU edit changed CPU map");
    mem_ok(memMap(f->mem, f->base, &page, 1, MEM_W), "memMap replacement");
    f->backing = backing;
}

static void mapped_shared(Fixture *f) {
    Texture a = tiled("mapped sampled twin", 0, 0), b = tiled("mapped writable twin", TILE, 2);
    add(f, &a);
    add(f, &b);
    twin_pixels(f, &b, 0, 2, 5, 1, 1, 545);

    op("texMapped on two textures sharing one part");
    remap(f, 1, 1);
    sample(f, &a, 0);
    sample(f, &b, 1);

    op("old alias must be unmarked after page edit");
    MemCounts before = memCount(f->mem);
    uint32_t old = 0x09d4e37a;
    store(f, va(f, OLD_ALIAS, 0), &old, sizeof(old));
    if (memCount(f->mem).touches != before.touches) fail("old alias still marked");

    op("new alias sees GPU writes after texMapped");
    twin_pixels(f, &b, 0, 2, 5, 1, 1, 412);
    compare(f, va(f, NEW_ALIAS, 0), f->expect[1], MEM_PAGE, "new alias");
    remove_texture(f, &a);
    remove_texture(f, &b);
}

int main(int argc, char **argv) {
    @autoreleasepool {
        int neg = 0;
        const char *lib = "build/j1_sample.metallib";
        for (int i = 1; i < argc; i++) {
            if (strcmp(argv[i], "--neg") == 0) neg = 1;
            else lib = argv[i];
        }
        signal(SIGALRM, deadline);
        Fixture f = {0};
        op("init");
        init(&f, lib);
        if (neg) {
            op("seeded negative control (corrupted pixel check)");
            Texture a = tiled("neg_tiled", 0, 2);
            add(&f, &a);
            title_pixels(&f, &a, 42);
            f.expect[f.backing][pixel_offset(&a, 3, 4)] ^= 0xFF;
            sample(&f, &a, 0); // must fail in check_sample.
            finish(&f);
            fprintf(stderr, "FAIL: --neg did not catch corrupted pixel\n");
            return 0;
        }
        convert_both(&f);
        shared(&f);
        lifecycle(&f);
        mapped_shared(&f);
        op("finish");
        finish(&f);
        alarm(0);
        printf("j1_mem_tex_exec: PASS (tickets=%llu)\n", (unsigned long long)atomic_load(&f.ticket));
        return 0;
    }
}
