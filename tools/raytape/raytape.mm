// raytape.mm: runs a compute step recorded in a game (src/exec/xn_ray_tape.inc) again, outside it, with any versions of its shaders. versions.py writes the plans and is what a person calls.
//   raytape TAPE STEP NAME=PLAN ...    STEP: its number on the tape. PLAN: a file with one line a job, "<job> <library> env|msc <x> <y> <z>" (group size; msc: bound as the converter's code wants it, env: our own text)
//     Every job runs on the state the first version has left; the others run on the same state, so that a difference stays with its job.
//     -jobs FILE    only the jobs named there are compared (all run)       -runs N   times the whole step N times with each version, in turn there and back, and with -jobs those jobs alone
//     -touch LIST   the version is made of libraries by text.py: loads only what LIST names, adds what the jobs wanted besides; exit code 4 while they still want more (cut.py repeats it)
//     -trim LIST OUT   writes a tape with this step alone and only what LIST names
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <map>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include "gpu_abi.h"
#include "replay.h"
typedef uint64_t u64; typedef uint32_t u32; typedef uint8_t u8;
static const u64 LO = 0x8000000000ull, PAGE = job::pageBytes, GIB = 1ull << 30;
struct Heap3 { u64 va, num, meta; };
struct Piece { u64 n = 0; int64_t off = -1; };
struct Tex { u64 num; u32 fmt, type, w, h, d, levels, slices, samples, usage; id<MTLTexture> t; };
struct View { u64 num, root; u32 fmt, type, l0, ln, s0, sn, z[4]; };
struct Samp { u64 num; u32 v[8]; float lo, hi, bias; u32 cmp, border, red; };
struct Range { u64 at, n; std::string name; id<MTLBuffer> b; };
struct TKey { u64 t; u32 level, slice; bool operator<(const TKey &o) const { return t != o.t ? t < o.t : level != o.level ? level < o.level : slice < o.slice; } };
struct TPiece { u64 n; u32 row; int64_t off; };
struct Obj { u64 num, va; u32 tris, opq, non; u64 corners, numbers; u32 upd, flags; id<MTLAccelerationStructure> as; };
struct Scene { u64 num, va; u32 n, cap; u64 rows; id<MTLAccelerationStructure> as; };
struct Job { u32 i = 0; u64 guest = 0, env = 0, res = 0, samp = 0, top = 0, args = 0, newEnv = 0, newRes = 0, newSamp = 0, newTop = 0, newArgs = 0, slots = 0; u32 nres = 0, nsamp = 0, nslots = 0; int global = 0; unsigned long g[3] = {0}, t[3] = {0}; std::string line; };
struct State { std::map<u64, int64_t> mem; std::map<u64, Piece> buf; std::map<u64, Range> range; std::map<u64, Tex> tex; std::map<u64, View> view; std::map<u64, Samp> samp; std::map<TKey, TPiece> px; std::map<u64, Obj> obj; std::map<u32, Scene> scene; };
static id<MTLDevice> D; static int P = -1; static u64 g_bad;
static id<MTL4CommandQueue> Q; static id<MTL4CommandAllocator> A; static id<MTL4CommandBuffer> C; static id<MTLResidencySet> R;
static int errorExit = 1;
static void (*missing)(const char *, u64);   // drawtape also reports holes in the common tables
static job::Lock replayLock;
// Each step of loading and of giving back says when it begins, on the error output and in the lock file.
static void stage(const char *mark, const std::string &more = "") {
  replayLock.step(mark);
  const double t = job::wall(); const time_t whole = (time_t)t; struct tm at; localtime_r(&whole,&at);
  fprintf(stderr,"[%02d:%02d:%06.3f] %s%s%s\n",at.tm_hour,at.tm_min,at.tm_sec+(t-whole),mark,more.empty() ? "" : ": ",more.c_str());
  fflush(stderr); fsync(fileno(stderr));
}
static std::string mib(u64 n) { return std::to_string(n>>20)+" MiB"; }
static void beginLoading() { job::control.loadUntil = job::now()+job::seconds("XN_REPLAY_LOAD_SECONDS",20); }
static void endLoading() { job::control.loadUntil = 0; }
static std::string progress;
static u64 completed, sideCompleted, loaded, mappingOps;
static std::atomic<bool> gpuTimeout, gpuError, sideFailed;
static bool resident, setOnQueue;
// A failed load can leave additions we must cancel before the first removal commit.
static std::vector<id<MTLAllocation>> pending;
static void addAllocation(id<MTLAllocation> a) {
  pending.push_back(a);
  [R addAllocation:a];
}
static void commitSet() { [R commit]; pending.clear(); }
struct Failed {};
[[noreturn]] static void die(const char *f, ...) {
  va_list a; va_start(a,f); vfprintf(stderr,f,a); fputc('\n',stderr); va_end(a);
  throw Failed{};
}
// A dispatch block must return normally. Re-throw on the calling thread only
// after every reader or compiler has finished using the shared objects.
static void parallel(size_t n, dispatch_queue_t q, void (^work)(size_t)) {
  job::check();
  __block std::exception_ptr failure;
  std::atomic_bool flag{false}; auto *failed = &flag;
  dispatch_apply(n,q,^(size_t i) {
    if (failed->load()) return;
    @autoreleasepool {
      try {
        @try { job::check(); work(i); }
        @catch (NSException *e) { die("parallel task: %s",e.description.UTF8String); }
      } catch (...) { if (!failed->exchange(true)) failure = std::current_exception(); }
    }
  });
  if (failure) std::rethrow_exception(failure);
  job::check();
}
// what is on the GPU, for the message when it does not end
static std::string g_what; static bool g_noise, softly, hung; static double ran_ms;
static void ready() {
  job::check();
  if (sideFailed || hung || gpuError || gpuTimeout) throw Failed{};
}
static void submit() {
  ready();
  MTL4CommitOptions *o = [MTL4CommitOptions new]; dispatch_semaphore_t s = dispatch_semaphore_create(0); __block NSError *x = nil; __block double ms = 0;
  [o addFeedbackHandler:^(id<MTL4CommitFeedback> f) { x = f.error; ms = (f.GPUEndTime - f.GPUStartTime) * 1e3; dispatch_semaphore_signal(s); }];
  const id<MTL4CommandBuffer> l[] = {C}; ready(); [Q commit:l count:1 options:o];
  // A timeout is a reason to retire the queue. The driver still owns its
  // buffers until feedback, even if a signal or a stop file arrives meanwhile.
  int limit = softly ? 6 : 20;
  if (dispatch_semaphore_wait(s,dispatch_time(DISPATCH_TIME_NOW,limit*NSEC_PER_SEC))) {
    gpuTimeout = true;
    fprintf(stderr,"GPU timeout after %d s: %s%s, waiting for completion\n",limit,g_what.c_str(),g_noise ? ", ON NOISE" : "");
    fsync(fileno(stderr)); replayLock.step("gpu-timeout");
    dispatch_semaphore_wait(s,DISPATCH_TIME_FOREVER);
  }
  ++completed; ran_ms = ms;
  if (x) { gpuError = true; fprintf(stderr,"GPU: %s: %s\n",g_what.c_str(),x.description.UTF8String); }
  if (x || gpuTimeout) { if (!softly) throw Failed{}; hung = true; }
  job::check();
}
template<class Work> static void recordCommands(Work work) {
  [A reset]; [C beginCommandBufferWithAllocator:A];
  @try { [C useResidencySet:R]; work(); }
  @finally { [C endCommandBuffer]; }
  submit();
}
template<class Encoder, class Work> static void withEncoder(Encoder e, Work work) {
  @try { work(e); }
  @finally { [e endEncoding]; }
}
static void go(void (^w)(id<MTL4ComputeCommandEncoder>)) { @autoreleasepool {
  ready();
  g_what = "no shader, a copy of the state or of the results";
  recordCommands([&] {
    auto e = [C computeCommandEncoder];
    if (!e) die("no compute encoder");
    withEncoder(e,w);
  });
} }
static double timed() { if (!(ran_ms > 0)) die("the GPU reported no time: this program is broken, use none of its times"); return ran_ms; }
static id<MTLBuffer> shared(u64 n) { job::check(); id<MTLBuffer> b = [D newBufferWithLength:std::max(n, (u64)256) options:MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked]; if (!b) die("no memory for %llu bytes", n); addAllocation(b); return b; }
static void pull(void *to, u64 n, int64_t off) {
  for (u64 k=0; k<n;) {
    job::check(); u64 count = std::min<u64>(n-k,4ull<<20);
    if (off<0) { memset((u8 *)to+k,0,count); k += count; continue; }
    ssize_t r = pread(P,(u8 *)to+k,count,off+k);
    if (r<0 && errno==EINTR) continue;
    if (r<=0) die("the tape ends too early at %lld",(long long)off);
    k += r;
  }
}

// ---- the index -------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------
static State S, After; static std::vector<u64> gone; static std::vector<Job> J; static u32 stepNo; static u64 stepKey;
static bool isRt(const State &s, u64 at) { auto r = s.range.upper_bound(at); if (r == s.range.begin()) return false; --r; return at < r->first + r->second.n && r->second.name.compare(0, 2, "rt") == 0; }
static u32 pixelBytes(u32 f, u32 &block) {   // 0: not known here
  block = 1; if ((f >= 130 && f <= 135) || (f >= 140 && f <= 143) || (f >= 150 && f <= 153)) { block = 4; return f <= 131 || f == 140 || f == 141 ? 8 : 16; }
  return f == 1 || (f >= 10 && f <= 14) ? 1 : (f >= 20 && f <= 43) ? 2 : (f >= 53 && f <= 94) ? 4 : (f >= 102 && f <= 115) ? 8 : (f >= 123 && f <= 125) ? 16 : 0;
}
static u32 sixes(const Tex &t) { return t.slices * (t.type == MTLTextureTypeCube || t.type == MTLTextureTypeCubeArray ? 6 : 1); }
static bool fits(const View &v, const Tex &t) {
  auto kind = [](u32 y) { return y == MTLTextureType1D || y == MTLTextureType1DArray ? 1 : y == MTLTextureType3D ? 3 : y == MTLTextureType2DMultisample || y == MTLTextureType2DMultisampleArray ? 4 : y == MTLTextureTypeTextureBuffer ? 5 : 2; };
  u32 a, b; const u32 x = pixelBytes(v.fmt, a), y = pixelBytes(t.fmt, b); return v.l0 + v.ln <= t.levels && v.s0 + v.sn <= sixes(t) && kind(v.type) == kind(t.type) && (v.fmt == t.fmt || (x == y && a == b && (a == 1 || v.fmt / 2 == t.fmt / 2)));
}
static bool fits(const TKey &k, const TPiece &p, const Tex &t) {
  const u32 l = k.level & 255; if (l >= t.levels || k.slice >= sixes(t)) return false; u32 b; const u64 x = pixelBytes(t.fmt, b); if (!x) return true;
  const u64 w = std::max(t.w >> l, 1u), h = std::max(t.h >> l, 1u), z = t.type == MTLTextureType3D ? std::max(t.d >> l, 1u) : 1, row = (w + b - 1) / b * x; return p.row == row && p.n == row * ((h + b - 1) / b) * z;
}
// A new buffer lies where old ones lay (another place, another picture): they are gone, and their bytes must not be written over the new ones.
static u64 replaced; static void place(State &s, u64 a, u64 n, const char *name) {
  auto r = s.range.lower_bound(a); if (r != s.range.begin()) { auto p = std::prev(r); if (p->first + p->second.n > a) r = p; }
  while (r != s.range.end() && r->first < a + n) {
    if (r->first == a && r->second.n == n) { ++r; continue; }
    s.buf.erase(s.buf.lower_bound(r->first), s.buf.lower_bound(r->first + r->second.n)); r = s.range.erase(r); replaced++;
  }
  s.range[a] = {a, n, name, nil};
}
static void readIndex(const std::string &path, u32 want) {
  FILE *f = fopen(path.c_str(), "r"); if (!f) die("no %s", path.c_str()); char *l = NULL; size_t cap = 0; bool after = false, found = false;
  while ((job::check(),getline(&l, &cap, f)) > 0) {
    unsigned long long a, b, c, d; long long o; u32 n; State &s = after ? After : S;
    if (l[0] == 'J' && l[1] == '-') { if (after) break; sscanf(l, "J- %u %llx", &n, &a); found = n == want; stepNo = n; stepKey = a; J.clear(); continue; }
    if (l[0] == 'J') { if (found) { after = true; After.range = S.range; } continue; }
    if (l[0] == 'D') { Job j; unsigned long long gu, e, r, sm, t, ar; if (sscanf(l, "D %u %llx env %llx res %llx samp %llx top %llx n %u %u global %d groups %lu %lu %lu threads %lu %lu %lu args %llx", &j.i, &gu, &e, &r, &sm, &t, &j.nres, &j.nsamp, &j.global, &j.g[0], &j.g[1], &j.g[2], &j.t[0], &j.t[1], &j.t[2], &ar) != 16) die("bad line: %s", l); if (const char *q = strstr(l, " slots ")) { unsigned long long at; if (sscanf(q, " slots %llx %u", &at, &j.nslots) == 2) j.slots = at; }
      j.guest = gu; j.env = e; j.res = r; j.samp = sm; j.top = t; j.args = ar; j.line = l; J.push_back(j); continue; }
    switch (l[0]) {
      case 'M': if (sscanf(l, "M %llx %lld", &a, &o) == 2) s.mem[a] = o; break;
      case 'G': if (sscanf(l, "G %llx", &a) == 1) { if (after) gone.push_back(a); else s.mem.erase(a); } break;
      case 'B': { char nm[32]; if (sscanf(l, "B %llx %llu %31s", &a, &b, nm) == 3) { if (!after) place(S, a, b, nm); else s.range[a] = {a, b, nm, nil}; if (after) S.range[a] = {a, b, nm, nil}; } break; }
      case 'C': if (sscanf(l, "C %llx %llu %lld", &a, &b, &o) == 3) { (after && !isRt(After, a) ? S : s).buf[a] = {b, o}; } break;   // our own tables are read once, behind the job
      case 'T': { Tex t = {}; if (sscanf(l, "T %llx %u %u %u %u %u %u %u %u %u", &a, &t.fmt, &t.type, &t.w, &t.h, &t.d, &t.levels, &t.slices, &t.samples, &t.usage) == 10) { t.num = a; s.tex[a] = t; } break; }
      case 'X': { TKey q; u32 row; if (sscanf(l, "X %llx %u %u %llu %u %lld", &a, &q.level, &q.slice, &b, &row, &o) == 6) { q.t = a; s.px[q] = {b, row, o}; } break; }
      case 'V': { View v = {}; if (sscanf(l, "V %llx %llx %u %u %u %u %u %u %u %u %u %u", &a, &b, &v.fmt, &v.type, &v.l0, &v.ln, &v.s0, &v.sn, &v.z[0], &v.z[1], &v.z[2], &v.z[3]) == 12) { v.num = a; v.root = b; s.view[a] = v; } break; }
      case 'S': { Samp v = {}; if (sscanf(l, "S %llx %u %u %u %u %u %u %u %g %g %g %u %u %u", &a, v.v, v.v + 1, v.v + 2, v.v + 3, v.v + 4, v.v + 5, v.v + 6, &v.lo, &v.hi, &v.bias, &v.cmp, &v.border, &v.red) == 14) { v.num = a; S.samp[a] = v; } break; }
      case 'L': { Scene v = {}; if (sscanf(l, "L %llx %llx %u %u %llx", &a, &b, &v.n, &v.cap, &c) == 5) { v.num = a; v.va = b; v.rows = c; u32 slot = 0; bool had = false; for (auto &q : s.scene) if (!had) { if (q.second.va == v.va) { slot = q.first; had = true; } else slot = q.first + 1; } s.scene[slot] = v; } break; }
      case 'A': { Obj v = {}; if (sscanf(l, "A %llx %llx %u %u %u %llx %llx %u %x", &a, &b, &v.tris, &v.opq, &v.non, &c, &d, &v.upd, &v.flags) == 9) { v.num = a; v.va = b; v.corners = c; v.numbers = d; s.obj[b] = v; } break; }
    }
  }
  fclose(f); free(l); if (!after) die("step %u is not on the tape", want);
  // Over many pictures the game makes a new texture where an old one lay: what is left of the old one's views and pixels does not fit the new one.
  u64 odd = 0; for (auto v = S.view.begin(); v != S.view.end();) { auto t = S.tex.find(v->second.root); if (t != S.tex.end() && !fits(v->second, t->second)) { odd++; v = S.view.erase(v); } else ++v; }
  for (auto x = S.px.begin(); x != S.px.end();) { auto t = S.tex.find(x->first.t); if (t != S.tex.end() && !fits(x->first, x->second, t->second)) { odd++; x = S.px.erase(x); } else ++x; }
  if (replaced) fprintf(stderr, "%llu buffers were replaced by new ones at the same place\n", replaced);
  if (odd) fprintf(stderr, "%llu views and pictures belonged to textures that are gone\n", odd);
}
// One 3 GiB sparse window per GiB in use. Tiles keep their numbers across heaps.
static std::map<u32, id<MTLBuffer>> win;
static id<MTLBuffer> nowhere, table;
static u64 oldw[1024], neww[1024], capacityTiles;
struct Backing { id<MTLHeap> heap; id<MTLBuffer> lens; };
static std::vector<Backing> pieces;
static std::unordered_map<u64, u64> tile;
static std::vector<u64> first;
static void toPage(id<MTL4ComputeCommandEncoder> e, u64 number, id<MTLBuffer> b, u64 at) {
  auto p = job::locateTile(number);
  [e copyFromBuffer:b sourceOffset:at toBuffer:pieces.at(p.piece).lens destinationOffset:p.offset*PAGE size:PAGE];
}
static void fromPage(id<MTL4ComputeCommandEncoder> e, u64 number, id<MTLBuffer> b, u64 at) {
  auto p = job::locateTile(number);
  [e copyFromBuffer:pieces.at(p.piece).lens sourceOffset:p.offset*PAGE toBuffer:b destinationOffset:at size:PAGE];
}
static const u8 *peek(u64 at) { auto r = S.range.upper_bound(at); if (r == S.range.begin()) return NULL; --r; if (at >= r->first + r->second.n || !r->second.b || r->second.b.storageMode != MTLStorageModeShared) return NULL; return (const u8 *)r->second.b.contents + (at - r->first); }
// What a Metal text reads from buffer 1 (access2.h, NativeSlot): kind 1 constants, 2 texture, 3 sampler, 4 buffer.
struct Slot { u64 a, b; u32 len, fmt, flags, gen; u32 kind() const { return flags >> 8 & 15; } }; static Slot *slotsOf(const Job &j) { if (!j.slots || !j.nslots) return NULL; Slot *s = (Slot *)const_cast<u8 *>(peek(j.slots)); if (!s) die("job %u: its slots are not on the tape", j.i); return s; }
static std::set<u64> listP, named; static std::set<u32> listR; static bool listed;
static void readList(const std::string &p) { listed = true; FILE *f = fopen(p.c_str(), "r"); if (!f) return; unsigned long long a; char k; while ((job::check(),fscanf(f, " %c %llx", &k, &a)) == 2) if (k == 'P') { listP.insert(a); named.insert(a); } else listR.insert((u32)a); fclose(f); }
static std::map<u32, std::vector<u64>> rowTex;   // which left out textures a row leads to, noted before the replay writes its own numbers into the rows
static std::set<u64> namedTex(const std::set<u64> *note = NULL) {   // the textures the list and the jobs' own tables name
  std::set<u64> roots; auto id = [&](u64 i) { auto v = S.view.find(i); if (v != S.view.end()) roots.insert(v->second.root); }; const Range *views = NULL, *hp = NULL; for (auto &r : S.range) { if (r.second.name == "views") views = &r.second; if (r.second.name == "heap") hp = &r.second; }
  const GpuViewRow *w = views ? (const GpuViewRow *)views->b.contents : NULL; const Heap3 *h = hp ? (const Heap3 *)hp->b.contents : NULL; const u64 all = views ? views->n / sizeof *w : 0; u64 rows = all;
  // The library format's table: what each row reads, then what each row writes, then the fixed entries. Where the writes start is where most rows agree.
  if (h) { u64 most = 0; for (u64 n = all; n >= 1024; n /= 2) { u64 k = 0; for (u64 r = 1; r < 8192 && r < n && n + r < hp->n / 24; r++) k += w[r].write && h[n + r].num == w[r].write; if (k > most) { most = k; rows = n; } } if (!most) die("the table's writes are not found"); }
  auto row = [&](u32 r) { if (r >= rows * 2) { if (h && r < hp->n / 24) id(h[r].num); return; } if (r >= rows) r -= (u32)rows; id(w[r].read); id(w[r].write); if (h) { id(h[r].num); id(h[rows + r].num); } };
  if (note) { for (u64 r = 0; r < (h ? std::max(rows * 2, (u64)hp->n / 24) : rows); r++) { roots.clear(); row((u32)r); for (u64 t : roots) if (note->count(t)) rowTex[(u32)r].push_back(t); } return roots; }
  row(0); for (u32 r : listR) row(r);
  if (h) for (u64 i = rows * 2; i < rows * 2 + 1056 && i < hp->n / 24; i++) id(h[i].num);
  for (auto &b : S.buf) if (hp && b.first >= hp->at && b.first < hp->at + hp->n && b.second.n < (1 << 20) && b.first != hp->at) for (u64 i = (b.first - hp->at) / 24, e = i + b.second.n / 24; i < e; i++) id(h[i].num);
  for (const Job &j : J) if (!j.global && j.res) { auto r = S.range.upper_bound(j.res); if (r == S.range.begin()) continue; --r; if (j.res + j.nres * 24ull <= r->first + r->second.n) { const Heap3 *q = (const Heap3 *)((const u8 *)r->second.b.contents + (j.res - r->first)); for (u32 i = 0; i < j.nres; i++) id(q[i].num); } }
  for (const Job &j : J) if (const Slot *q = slotsOf(j)) for (u32 i = 0; i < j.nslots; i++) if (q[i].kind() == 2) { id(q[i].a); id(q[i].b); }
  return roots;
}
// While it looks for what the jobs read, a large texture nobody has asked for stays out: all of them together take more than 8 GB. A row that leads to one ends the lap with exit code 3, and the next start loads it.
static std::set<u64> leftOut;
static void lean() {
  std::map<u64, u64> size; for (auto &x : S.px) size[x.first.t] += x.second.n; const std::set<u64> roots = namedTex(); u64 n = 0;
  std::vector<std::pair<u64, u64>> big; for (auto &x : size) if (x.second > (1 << 20) && !roots.count(x.first)) big.push_back({x.second, x.first}); std::sort(big.rbegin(), big.rend());
  for (auto &x : big) if (n < 7ull << 29 && S.tex.erase(x.second)) { leftOut.insert(x.second); n += x.first; }   // the largest 3.5 GB: every one that is asked for after all costs another start
  for (auto t = S.px.begin(); t != S.px.end();) t = leftOut.count(t->first.t) ? S.px.erase(t) : std::next(t); fprintf(stderr, "%zu large textures left out until a job asks for them, %llu MB\n", leftOut.size(), n >> 20); namedTex(&leftOut);
}
static u64 askedFor() { std::set<u64> t; for (u32 r : listR) { auto q = rowTex.find(r); if (q != rowTex.end()) t.insert(q->second.begin(), q->second.end()); } return t.size(); }
static void filter() {   // only what the list names stays
  const std::set<u64> roots = namedTex();
  for (auto t = S.tex.begin(); t != S.tex.end();) t = roots.count(t->first) ? std::next(t) : S.tex.erase(t);
  for (auto t = S.px.begin(); t != S.px.end();) t = roots.count(t->first.t) ? std::next(t) : S.px.erase(t);
  for (auto t = S.view.begin(); t != S.view.end();) t = roots.count(t->second.root) ? std::next(t) : S.view.erase(t);
}
static std::vector<u64> allPages;
// The pages the jobs' tables and constants point to straight away. Without them the loops of some shaders never end.
static std::set<u64> seeded;
static void seed() {
  std::set<u64> known; for (auto &m : S.mem) known.insert(m.first); auto see = [&](u64 v) { u64 a = v & ~(PAGE - 1); if (!known.count(a)) { a = 0; for (u32 g = 0; g < 1024 && !a; g++) { const u64 h = (u64)g * GIB + oldw[g]; if (v >= h && v < h + GIB) a = ((u64)g * GIB + (v - h)) & ~(PAGE - 1); } } if (a && known.count(a)) { listP.insert(a); if (known.count(a + PAGE)) listP.insert(a + PAGE); } };
  auto at = [&](u64 a, u64 &left) -> const u8 * { auto r = S.range.upper_bound(a); if (r == S.range.begin()) return NULL; --r; if (a >= r->first + r->second.n) return NULL; left = r->first + r->second.n - a; return (const u8 *)r->second.b.contents + (a - r->first); };
  auto scan = [&](u64 a, u64 n) { u64 left = 0; const u8 *p = a ? at(a, left) : NULL; if (p) for (u64 i = 0; i + 8 <= std::min(n, left); i += 4) { u64 v; memcpy(&v, p + i, 8); see(v); } };
  for (const Job &j : J) { scan(j.env, 256); scan(j.res, (u64)j.nres * 24); scan(j.slots, (u64)j.nslots * sizeof(Slot)); u64 left = 0; const u8 *t = at(j.top, left); if (t && left >= 64) for (int i = 0; i < 8; i++) { u64 v; memcpy(&v, t + i * 8, 8); see(v); scan(v, 1024); } t = at(j.env, left); if (t && left >= sizeof(GpuEnv)) scan(((const GpuEnv *)t)->user, 1024); }
  std::set<u64> all = listP; listP.clear(); for (const Job &j : J) if (j.args) see(j.args); for (u64 a : listP) named.insert(a); seeded = listP; listP.insert(all.begin(), all.end());   // the argument buffers: no shader reads them
  fprintf(stderr, "%zu pages to begin with, %zu hold arguments\n", listP.size(), seeded.size());
}
static std::map<u64, int64_t> fullMem; static u64 tiles; static bool grows;
// Pages with the same content share a tile, unless the job wrote them: the game maps much of its memory twice, and a quarter is zeros. The same before and the same behind the step: one page of the game under two addresses.
static std::set<u64> alone;   // pages that get a place of their own although the step leaves them as they were: -scramble writes into them
static void give(u64 p) {
  if (alone.count(p) && !After.mem.count(p)) { tile[p] = tiles++; first.push_back(p); return; }
  static std::unordered_map<int64_t, u64> by; static std::map<std::pair<int64_t, int64_t>, u64> twin; auto a = After.mem.find(p); const int64_t was = S.mem[p];
  if (a != After.mem.end()) { auto k = twin.emplace(std::make_pair(was, a->second), tiles); if (k.second) { tiles++; first.push_back(p); } tile[p] = k.first->second; } else { auto k = by.emplace(was, tiles); if (k.second) { tiles++; first.push_back(p); } tile[p] = k.first->second; }
}
static id<MTLSharedEvent> mappings;
static u64 mappingTicket, answered;
static std::map<u32,job::Mapped> mapped;
using Mapping = MTL4UpdateSparseBufferMappingOperation;

// Once the queue has an update, even a stop or a GPU error must wait for it.
static void signalMapping(const char *mark) {
  for (;;) {
    replayLock.loop(mark,mappingTicket+1);
    try {
      [Q signalEvent:mappings value:mappingTicket+1];
      ++mappingTicket;
      return;
    } catch (...) {
      fprintf(stderr,"cannot signal GPU memory mappings (%s %llu), retrying in 10 s\n",mark,mappingTicket+1);
      sleep(10);
    }
  }
}
static void drainMappings(const char *what = "wait-map") {
  while (answered < mappingTicket) {
    replayLock.loop(what,mappingTicket);
    double due = job::now()+10;
    try {
      if ([mappings waitUntilSignaledValue:mappingTicket timeoutMS:10000]) { answered = mappingTicket; break; }
    } catch (...) {
      fprintf(stderr,"mapping wait failed (%s %llu)\n",what,mappingTicket);
    }
    while (job::now()<due) usleep(100000);
    fprintf(stderr,"waiting for GPU memory mappings to finish (%s %llu)\n",what,mappingTicket);
  }
}
static void mapPages(const std::vector<u64> &pages) {   // sorted
  if (pages.empty()) return;
  if (!mappings && !(mappings = [D newSharedEvent])) die("no event for sparse mapping");
  for (auto &[window,buffer] : win) {
    const u64 at = (u64)window*GIB;
    std::map<size_t,std::vector<Mapping>> byPiece;
    for (auto p = std::lower_bound(pages.begin(),pages.end(),at); p!=pages.end() && *p<at+3*GIB; ++p) {
      auto t = job::locateTile(tile.at(*p));
      auto &ops = byPiece[t.piece];
      size_t q = (*p-at)/PAGE;
      if (!ops.empty() && NSMaxRange(ops.back().bufferRange)==q &&
          ops.back().heapOffset+ops.back().bufferRange.length==t.offset) ++ops.back().bufferRange.length;
      else ops.push_back({MTLSparseTextureMappingModeMap,NSMakeRange(q,1),t.offset});
    }
    for (auto &[piece,ops] : byPiece) {
      ready();
      auto &ranges = mapped[window];
      replayLock.loop("map-window",window);
      [Q updateBufferMappings:buffer heap:pieces.at(piece).heap operations:ops.data() count:ops.size()];
      signalMapping("signal-map");
      mappingOps += ops.size();
      for (auto &op : ops) ranges.add(op.bufferRange.location,op.bufferRange.length);
    }
  }
  drainMappings();
}
static void mapMemory() {
  fullMem = S.mem;
  for (auto &m : S.mem) allPages.push_back(m.first);
  if (listed) std::erase_if(S.mem,[](const auto &m) { return !listP.count(m.first); });
  if (S.mem.empty() && !allPages.empty()) S.mem[allPages.front()] = -1;
  std::vector<u64> pages;
  for (auto &m : S.mem) pages.push_back(m.first);
  for (u64 p : pages) give(p);
  capacityTiles = tiles + (grows ? 4096 : 0);
  MTLHeapDescriptor *h = [MTLHeapDescriptor new];
  h.type = MTLHeapTypePlacement; h.storageMode = MTLStorageModePrivate;
  h.maxCompatiblePlacementSparsePageSize = MTLSparsePageSize64; h.hazardTrackingMode = MTLHazardTrackingModeUntracked;
  for (u64 base=0; base<capacityTiles; base+=job::pieceTiles) {
    job::check();
    h.size = std::min<u64>(capacityTiles-base,job::pieceTiles)*PAGE;
    Backing &b = pieces.emplace_back();
    b.heap = [D newHeapWithDescriptor:h];
    if (!b.heap) die("no heap of %llu MB",(u64)h.size>>20);
    addAllocation(b.heap);
    b.lens = [b.heap newBufferWithLength:h.size options:MTLResourceStorageModePrivate | MTLResourceHazardTrackingModeUntracked offset:0];
    if (!b.lens) die("no view of the heap");
  }
  id<MTLBuffer> (^sparse)(u64) = ^(u64 n) { id<MTLBuffer> b = [D newBufferWithLength:n options:MTLResourceStorageModePrivate | MTLResourceHazardTrackingModeUntracked placementSparsePageSize:MTLSparsePageSize64]; if (!b) die("no sparse buffer"); addAllocation(b); return b; };
  nowhere = sparse(4 * GIB); std::set<u32> g; for (u64 p : allPages) g.insert((u32)(p / GIB));
  for (u32 b : g) win[b] = sparse(3 * GIB);
  std::set<u32> ends; for (u32 b : g) for (u32 k = 1; k <= 2; k++) if (b >= k && !win.count(b - k) && (u64)(b - k) * GIB >= LO) ends.insert(b - k);   // reads that start in an empty GiB and reach into this one
  for (u32 b : ends) win[b] = sparse(3 * GIB);
  for (u32 i = 0; i < 1024; i++) neww[i] = (win.count(i) ? win[i].gpuAddress : nowhere.gpuAddress) - (u64)i * GIB;
  mapPages(pages);
}
// One recorded address, ours or the game's, to where it is now. 0 stays 0.
static u64 moved(u64 a, const char *who, bool quiet = false) {
  if (!a) return 0; auto r = S.range.upper_bound(a); if (r != S.range.begin()) { --r; if (a < r->first + r->second.n && r->second.b) return r->second.b.gpuAddress + (a - r->first); }
  for (int pass = 0; pass < 2; pass++) for (u32 g = 0; g < 1024; g++) { const u64 h = (u64)g * GIB + oldw[g]; const bool live = win.count(g); if (!live && pass == 0) continue; if (a >= h && a < h + (pass ? 4 * GIB : GIB)) return (u64)g * GIB + neww[g] + (a - h); }
  if (missing) missing(who, a);
  else if (!quiet) { static std::map<std::string, int> said; if (said[who]++ < 4) fprintf(stderr, "unknown address %llx in %s\n", a, who); g_bad++; } return 0;
}
static std::unordered_map<u64, u64> ids; static u64 lostIds, zeroIds;
static u64 idOf(u64 i) { if (!i) return 0; auto k = ids.find(i); if (k != ids.end()) return k->second; if (missing) missing("texture", i); lostIds++; return zeroIds; }
static std::unordered_map<u64, u64> sampIds; static u64 sampOf(u64 i) { auto k = sampIds.find(i); if (k != sampIds.end()) return k->second; if (i) { if (missing) missing("sampler", i); lostIds++; } return 0; }   // numbered apart from the textures: the same number stands for both
// ---- loading in stages of 256 MiB --------------------------------------------------------------------------------------------------------------------------------------------------------------------
struct Load { u64 n; int64_t off; void (^put)(id<MTL4ComputeCommandEncoder>, id<MTLBuffer>, u64 at); };
static id<MTLBuffer> st, argumentCopy, x3, x4, x5;
static double loadRead, loadCopy;   // seconds from the drive, seconds on the GPU
static std::string loadSplit() { char t[80]; snprintf(t,sizeof t,"%llu MiB, %.1f s drive, %.1f s GPU",loaded>>20,loadRead,loadCopy); return t; }
static void load(std::vector<Load> &l) {
  const u64 ROOM = job::groupBytes; if (!st) { st = shared(ROOM); commitSet(); }
  for (size_t i = 0; i < l.size();) { const double t0 = CACurrentMediaTime(); size_t e = i; u64 used = 0; std::vector<u64> at; while (e < l.size() && used + l[e].n <= ROOM) { at.push_back(used); used += (l[e].n + 255) & ~255ull; e++; } if (e == i) die("a piece of %llu bytes", l[i].n);
    job::check(); u8 *c = (u8 *)st.contents; Load *L = l.data(); u64 *T = at.data(); parallel(e - i, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^(size_t k) { pull(c + T[k], L[i + k].n, L[i + k].off); }); const double read = CACurrentMediaTime(); loadRead += read - t0;
    go(^(id<MTL4ComputeCommandEncoder> x) { for (size_t k = i; k < e; k++) L[k].put(x, st, T[k - i]); }); loaded += used; loadCopy += CACurrentMediaTime() - read; i = e; }
}
static MTLSize sizeAt(const Tex &t, u32 l) { return MTLSizeMake(std::max(t.w >> l, 1u), std::max(t.h >> l, 1u), t.type == MTLTextureType3D ? std::max(t.d >> l, 1u) : 1); }
static MTLBlitOption planeOf(u32 level) { return level >> 8 == 1 ? MTLBlitOptionDepthFromDepthStencil : level >> 8 == 2 ? MTLBlitOptionStencilFromDepthStencil : MTLBlitOptionNone; }
static u64 imageOf(const TPiece &p, const Tex &t, u32 l) { return p.n / sizeAt(t, l).depth; }
static void toTex(id<MTL4ComputeCommandEncoder> e, const TKey &k, const TPiece &p, id<MTLBuffer> b, u64 at) { const Tex &t = S.tex[k.t]; const u32 l = k.level & 255; [e copyFromBuffer:b sourceOffset:at sourceBytesPerRow:p.row sourceBytesPerImage:imageOf(p, t, l) sourceSize:sizeAt(t, l) toTexture:t.t destinationSlice:k.slice destinationLevel:l destinationOrigin:MTLOriginMake(0, 0, 0) options:planeOf(k.level)]; }
static void fromTex(id<MTL4ComputeCommandEncoder> e, const TKey &k, const TPiece &p, id<MTLBuffer> b, u64 at) { const Tex &t = S.tex[k.t]; const u32 l = k.level & 255; [e copyFromTexture:t.t sourceSlice:k.slice sourceLevel:l sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:sizeAt(t, l) toBuffer:b destinationOffset:at destinationBytesPerRow:p.row destinationBytesPerImage:imageOf(p, t, l) options:planeOf(k.level)]; }

static std::set<u64> rawTextures;   // drawtape -raw: made without the GPU's own compression
static void buildTextures() {
  std::map<u64, std::pair<bool, u32>> need; for (auto &v : S.view) if (S.tex.count(v.second.root)) { Tex &t = S.tex[v.second.root]; if (v.second.fmt != t.fmt) need[t.num].first = true; }
  for (auto &x : S.tex) { job::check(); Tex &t = x.second; if (t.type == MTLTextureTypeTextureBuffer) { fprintf(stderr, "texture %llx lies in a buffer: left out\n", t.num); continue; } MTLTextureDescriptor *d = [MTLTextureDescriptor new]; d.pixelFormat = (MTLPixelFormat)t.fmt; d.textureType = (MTLTextureType)t.type; d.width = t.w; d.height = t.h; d.depth = t.d; d.mipmapLevelCount = t.levels; d.arrayLength = t.slices;
    d.sampleCount = t.samples; d.usage = (MTLTextureUsage)(t.usage | (need[t.num].first ? MTLTextureUsagePixelFormatView : 0)); d.storageMode = MTLStorageModePrivate; d.hazardTrackingMode = MTLHazardTrackingModeUntracked; d.allowGPUOptimizedContents = !rawTextures.count(x.first); t.t = [D newTextureWithDescriptor:d]; if (!t.t) die("no texture %llx", t.num); addAllocation(t.t); }
}
static NSMutableArray *g_keep;
static void buildViews() {
  for (auto &x : S.view) { job::check(); const View &v = x.second; auto r = S.tex.find(v.root); if (r == S.tex.end() || !r->second.t) continue; const Tex &t = r->second; const u32 all6 = t.slices * (t.type == MTLTextureTypeCube || t.type == MTLTextureTypeCubeArray ? 6 : 1);
    const bool plain = v.fmt == t.fmt && v.type == t.type && !v.l0 && v.ln == t.levels && !v.s0 && v.sn == all6 && v.z[0] == 2 && v.z[1] == 3 && v.z[2] == 4 && v.z[3] == 5;
    id<MTLTexture> n = plain ? t.t : [t.t newTextureViewWithPixelFormat:(MTLPixelFormat)v.fmt textureType:(MTLTextureType)v.type levels:NSMakeRange(v.l0, v.ln) slices:NSMakeRange(v.s0, v.sn) swizzle:MTLTextureSwizzleChannelsMake((MTLTextureSwizzle)v.z[0], (MTLTextureSwizzle)v.z[1], (MTLTextureSwizzle)v.z[2], (MTLTextureSwizzle)v.z[3])];
    if (!n) die("no view %llx", v.num); [g_keep addObject:n]; ids[v.num] = n.gpuResourceID._impl; }
  for (auto &x : S.samp) { job::check(); const Samp &v = x.second; MTLSamplerDescriptor *d = [MTLSamplerDescriptor new]; d.sAddressMode = (MTLSamplerAddressMode)v.v[0]; d.tAddressMode = (MTLSamplerAddressMode)v.v[1]; d.rAddressMode = (MTLSamplerAddressMode)v.v[2]; d.magFilter = (MTLSamplerMinMagFilter)v.v[3]; d.minFilter = (MTLSamplerMinMagFilter)v.v[4];
    d.mipFilter = (MTLSamplerMipFilter)v.v[5]; d.maxAnisotropy = v.v[6]; d.lodMinClamp = v.lo; d.lodMaxClamp = v.hi; d.lodBias = v.bias; d.compareFunction = (MTLCompareFunction)v.cmp; d.borderColor = (MTLSamplerBorderColor)v.border; d.reductionMode = (MTLSamplerReductionMode)v.red; d.supportArgumentBuffers = YES;
    id<MTLSamplerState> n = [D newSamplerStateWithDescriptor:d]; if (!n) die("no sampler"); [g_keep addObject:n]; sampIds[x.first] = n.gpuResourceID._impl; }
}
static u8 *mut(u64 at) { return const_cast<u8 *>(peek(at)); }
static std::set<u64> usedObjs; static std::map<u64, u64> asId; static u64 noneId, instN, instOn, instBad;
static void buildRays() {
  auto hashAt = S.range.end(), tab = S.range.end(); for (auto r = S.range.begin(); r != S.range.end(); ++r) { if (r->second.name == "rthash") hashAt = r; if (r->second.name == "rttable") tab = r; } if (hashAt == S.range.end() || tab == S.range.end()) die("no ray table on the tape");
  GpuRtBlasEntry *h = (GpuRtBlasEntry *)hashAt->second.b.contents; GpuRtTable *T = (GpuRtTable *)tab->second.b.contents; std::unordered_map<u64, GpuRtBlasEntry> byVa; for (u32 i = 0; i < XN_RT_BLAS_HASH_SIZE; i++) if (h[i].guest_va > 1) byVa[h[i].guest_va] = h[i];
  for (u32 s = 0; s < XN_RT_MAX_TLAS; s++) if (T->tlas[s].guest_va && T->tlas[s].inst_meta_gpu) { const GpuRtInstMeta *m = (const GpuRtInstMeta *)peek(T->tlas[s].inst_meta_gpu); if (!m) { fprintf(stderr, "scene %u has no rows on the tape\n", s); g_bad++; continue; } for (u32 i = 0; i < T->tlas[s].inst_count; i++) if (m[i].blas_base_shr8) usedObjs.insert((u64)m[i].blas_base_shr8 << 8); }
  // the objects, from the triangles they were built from
  static float one[9] = {0, 0, 0, 0, 0, 0, 0, 0, 0}; id<MTLBuffer> none = shared(64); memcpy(none.contents, one, 36);
  struct B { u64 num; MTL4PrimitiveAccelerationStructureDescriptor *d; id<MTLAccelerationStructure> as; u64 scratch; }; std::vector<B> list;
  auto add = [&](u64 num, u64 corners, u32 tris, u32 opq, u32 non, u32 flags) { NSMutableArray *p = [NSMutableArray new]; const u32 first = opq && non ? opq : tris;
    for (int k = 0; k < (opq && non ? 2 : 1); k++) { MTL4AccelerationStructureTriangleGeometryDescriptor *g = [MTL4AccelerationStructureTriangleGeometryDescriptor new]; g.vertexFormat = MTLAttributeFormatFloat3; g.vertexStride = 12; g.triangleCount = k ? non : first; g.vertexBuffer = MTL4BufferRangeMake(corners + (k ? (u64)first * 36 : 0), (u64)(k ? non : first) * 36);
      g.opaque = opq && non ? !k : (opq && !non); g.allowDuplicateIntersectionFunctionInvocation = NO; [p addObject:g]; }
    MTL4PrimitiveAccelerationStructureDescriptor *d = [MTL4PrimitiveAccelerationStructureDescriptor new]; d.geometryDescriptors = p; d.usage = flags & 1 ? (MTLAccelerationStructureUsage)(MTLAccelerationStructureUsageRefit | (flags & 8 ? MTLAccelerationStructureUsagePreferFastBuild : flags & 4 ? MTLAccelerationStructureUsagePreferFastIntersection : 0)) : MTLAccelerationStructureUsagePreferFastBuild; if (getenv("RAYTAPE_OTHER_TREE")) d.usage = MTLAccelerationStructureUsagePreferFastBuild;
    const MTLAccelerationStructureSizes z = [D accelerationStructureSizesWithDescriptor:d]; id<MTLAccelerationStructure> a = [D newAccelerationStructureWithSize:z.accelerationStructureSize]; if (!a) die("no ray object"); addAllocation(a); [g_keep addObject:a]; list.push_back({num, d, a, z.buildScratchBufferSize}); asId[num] = a.gpuResourceID._impl; };
  add(~0ull, none.gpuAddress, 1, 0, 1, 0); u64 lost = 0, tris = 0;
  for (u64 va : usedObjs) { job::check(); auto o = S.obj.find(va); auto e = byVa.find(va); if (o == S.obj.end() || e == byVa.end() || e->second.mtl_res_id != o->second.num) { lost++; continue; } const u64 c = moved(o->second.corners, "corners"); if (!c) { lost++; continue; } add(va, c, o->second.tris, o->second.opq, o->second.non, o->second.flags); tris += o->second.tris; }
  noneId = asId[~0ull];
  u64 big = job::groupBytes;
  for (auto &b : list) big = std::max(big,b.scratch);
  id<MTLBuffer> sc = [D newBufferWithLength:big options:MTLResourceStorageModePrivate];
  if (!sc) die("no scratch buffer for ray objects");
  addAllocation(sc); commitSet(); B *L = list.data();
  for (size_t i = 0; i < list.size();) { size_t e = i; u64 used = 0; std::vector<u64> at; while (e < list.size() && used + list[e].scratch <= big && e - i < 2000) { at.push_back(used); used += (list[e].scratch + 255) & ~255ull; e++; } u64 *Q2 = at.data();
    go(^(id<MTL4ComputeCommandEncoder> x) { for (size_t k = i; k < e; k++) [x buildAccelerationStructure:L[k].as descriptor:L[k].d scratchBuffer:MTL4BufferRangeMake(sc.gpuAddress + Q2[k - i], std::max(L[k].scratch, (u64)256))]; }); i = e; }
  [R removeAllocation:sc]; [R removeAllocation:none]; commitSet();
  sc = nil; none = nil;
  fprintf(stderr, "%zu ray objects with %llu triangles built, %llu not on the tape\n", list.size() - 1, tris, lost);
  // the scenes
  for (u32 s = 0; s < XN_RT_MAX_TLAS; s++) @autoreleasepool { GpuRtTlasEntry &t = T->tlas[s]; if (!t.guest_va || !t.inst_meta_gpu) continue; const GpuRtInstMeta *m = (const GpuRtInstMeta *)peek(t.inst_meta_gpu); const float *rows = (const float *)peek(t.rows_gpu); if (!m || !rows) { fprintf(stderr, "scene %u: no rows\n", s); t.mtl_res_id = 0; g_bad++; continue; }
    u32 cap = t.inst_count; for (auto &q : S.scene) if (q.second.va == t.guest_va) cap = std::max(cap, q.second.cap); id<MTLBuffer> ib = shared((u64)std::max(cap, 1u) * sizeof(MTLIndirectAccelerationStructureInstanceDescriptor)); auto *I = (MTLIndirectAccelerationStructureInstanceDescriptor *)ib.contents;
    for (u32 i = 0; i < cap; i++) { float *r = (float *)&I[i].transformationMatrix; for (int j = 0; j < 12; j++) r[j] = j == 0 || j == 5 || j == 10; I[i].options = (MTLAccelerationStructureInstanceOptions)0; I[i].mask = 0; I[i].intersectionFunctionTableOffset = 0; I[i].userID = 0; I[i].accelerationStructureID._impl = noneId;
      if (i >= t.inst_count) continue; instN++; const u64 va = (u64)m[i].blas_base_shr8 << 8; auto a = asId.find(va); bool ok = va && a != asId.end() && (m[i].pad & 1); if (!ok) { if (va && (m[i].word0 >> 24)) instBad++; continue; }
      double q[9], dt; for (int j = 0; j < 9; j++) q[j] = rows[i * 12 + j / 3 * 4 + j % 3]; dt = q[0] * (q[4] * q[8] - q[5] * q[7]) - q[1] * (q[3] * q[8] - q[5] * q[6]) + q[2] * (q[3] * q[7] - q[4] * q[6]); if (!std::isfinite(dt) || dt == 0) { instBad++; continue; }
      memcpy(r, rows + i * 12, 48); I[i].options = (MTLAccelerationStructureInstanceOptions)(m[i].word1 >> 24 & 15); I[i].mask = m[i].word0 >> 24; I[i].userID = i; I[i].accelerationStructureID._impl = a->second; instOn++; }
    MTL4InstanceAccelerationStructureDescriptor *d = [MTL4InstanceAccelerationStructureDescriptor new]; d.instanceDescriptorType = MTLAccelerationStructureInstanceDescriptorTypeIndirect; d.instanceTransformationMatrixLayout = MTLMatrixLayoutRowMajor; d.instanceDescriptorStride = sizeof(MTLIndirectAccelerationStructureInstanceDescriptor); d.instanceCount = cap;
    d.instanceDescriptorBuffer = MTL4BufferRangeMake(ib.gpuAddress, ib.length); d.usage = MTLAccelerationStructureUsagePreferFastIntersection | MTLAccelerationStructureUsageRefit; const MTLAccelerationStructureSizes z = [D accelerationStructureSizesWithDescriptor:d]; id<MTLAccelerationStructure> a = [D newAccelerationStructureWithSize:z.accelerationStructureSize]; id<MTLBuffer> sb = [D newBufferWithLength:std::max((u64)z.buildScratchBufferSize, (u64)256) options:MTLResourceStorageModePrivate];
    if (!a || !sb) die("no memory for ray scene %u",s);
    addAllocation(a); addAllocation(sb); commitSet(); [g_keep addObject:a];
    go(^(id<MTL4ComputeCommandEncoder> x) { [x buildAccelerationStructure:a descriptor:d scratchBuffer:MTL4BufferRangeMake(sb.gpuAddress, sb.length)]; });
    [R removeAllocation:sb]; [R removeAllocation:ib]; commitSet();
    t.mtl_res_id = a.gpuResourceID._impl;
  }
  fprintf(stderr, "%llu objects in the scenes, %llu in use, %llu refused\n", instN, instOn, instBad);
  // the tables name the new ones (the metas last: they were read above)
  for (u32 i = 0; i < XN_RT_BLAS_HASH_SIZE; i++) if (h[i].guest_va > 1) { auto a = asId.find(h[i].guest_va); h[i].mtl_res_id = a == asId.end() ? noneId : a->second; h[i].prim_ptrs_gpu = moved(h[i].prim_ptrs_gpu, "hash", !usedObjs.count(h[i].guest_va)); h[i].geom_bases_gpu = moved(h[i].geom_bases_gpu, "hash bases", !usedObjs.count(h[i].guest_va)); }
  for (u32 s = 0; s < XN_RT_MAX_TLAS; s++) { GpuRtTlasEntry &t = T->tlas[s]; if (!t.guest_va || !t.inst_meta_gpu) continue; GpuRtInstMeta *m = (GpuRtInstMeta *)mut(t.inst_meta_gpu); if (m) for (u32 i = 0; i < t.inst_count; i++) { m[i].blas_prim_ptrs = moved(m[i].blas_prim_ptrs, "scene rows"); m[i].blas_geom_bases = moved(m[i].blas_geom_bases, "scene bases"); }
    t.inst_meta_gpu = moved(t.inst_meta_gpu, "scene"); t.rows_gpu = moved(t.rows_gpu, "scene matrices"); }
  T->blas_hash_gpu = moved(T->blas_hash_gpu, "ray table");
}
static void buildTables() {
  auto find = [&](const char *n) -> Range * { for (auto &r : S.range) if (r.second.name == n) return &r.second; return NULL; };
  if (Range *v = find("views")) { GpuViewRow *r = (GpuViewRow *)v->b.contents; for (u64 i = 0; i < v->n / sizeof *r; i++) { if (!(i%4096)) job::check(); r[i].read = idOf(r[i].read); r[i].write = idOf(r[i].write); } }
  lostIds = 0; if (Range *v = find("samplers")) { GpuSamplerRow *r = (GpuSamplerRow *)v->b.contents; for (u64 i = 0; i < v->n / sizeof *r; i++) { if (!(i%4096)) job::check(); r[i].sampler = sampOf(r[i].sampler); r[i].compare = sampOf(r[i].compare); } }
  lostIds = 0; auto entry = [&](Heap3 &h, const char *who, bool quiet) { if (h.num) h.num = idOf(h.num); if (h.va) h.va = moved(h.va, who, quiet); };
  // Join touching or overlapping pieces before rounding to whole entries. A 1 MiB cut can split an entry.
  for (Range *v : {find("heap"), find("sampheap")}) if (v) {
    Heap3 *h = (Heap3 *)v->b.contents; const bool samp = v->name == "sampheap";
    for (auto b = S.buf.lower_bound(v->at); b != S.buf.end() && b->first < v->at + v->n;) {
      const u64 lo = b->first; u64 hi = lo;
      do { hi = std::max(hi, b->first + b->second.n); ++b; } while (b != S.buf.end() && b->first <= hi && b->first < v->at + v->n);
      for (u64 i = (lo - v->at + 23) / 24, e = std::min(hi - v->at, v->n) / 24; i < e; i++) {
        if (!(i%4096)) job::check();
        if (samp) h[i].va = sampOf(h[i].va); else entry(h[i], "heap", true);
      }
    }
  }
  std::set<u64> done; for (Job &j : J) {   // what the jobs were bound to
    if (GpuEnv *e = (GpuEnv *)mut(j.env)) { if (done.insert(j.env).second) { e->user = moved(e->user, "env user", true); e->window = table.gpuAddress; e->views = moved(e->views, "env views"); e->samplers = moved(e->samplers, "env samplers"); e->fault = moved(e->fault, "env fault"); e->reserved = moved(e->reserved, "env ray table"); } } else if (j.env) die("job %u: its env is not on the tape", j.i);
    j.newEnv = moved(j.env, "env"); j.newRes = moved(j.res, "resources"); j.newSamp = moved(j.samp, "samplers"); if (Slot *q = slotsOf(j)) { j.newSamp = moved(j.slots, "slots"); if (done.insert(j.slots).second) for (u32 i = 0; i < j.nslots; i++) { Slot &s = q[i]; const u32 k = s.kind(); const u64 was = lostIds;
        if (k == 2) { if (s.a) s.a = idOf(s.a); if (s.b) s.b = idOf(s.b); } else if (k == 3) { if (s.a) s.a = sampOf(s.a); if (s.b) s.b = sampOf(s.b); } else { if (s.a) s.a = moved(s.a, "slots of buffers", !(s.flags & 1)); if (s.b) s.b = moved(s.b, "slots of buffers", true); }
        if (!missing && lostIds != was && s.flags & 1) { fprintf(stderr, "job %u slot %u: a texture or sampler is not on the tape\n", j.i, i); g_bad++; } } } j.newTop = moved(j.top, "top table"); j.newArgs = moved(j.args, "arguments"); }
}
static void bindJobs() {   // the converter's own tables
  std::set<u64> done; for (Job &j : J) { if (!j.top) continue; u64 *t = (u64 *)mut(j.top); if (!t) die("job %u: its top table is not on the tape", j.i);
    auto range = [&](u64 at, u32 n, bool samp) { Heap3 *h = (Heap3 *)mut(at); if (!n || !done.insert(at).second) return; if (!h) { fprintf(stderr, "job %u: a table is not on the tape\n", j.i); g_bad++; return; } for (u32 i = 0; i < n; i++) if (samp) h[i].va = sampOf(h[i].va); else { if (h[i].num) h[i].num = idOf(h[i].num); if (h[i].va) h[i].va = moved(h[i].va, "job resources"); } };
    if (!j.global) { range(j.res, j.nres, false); range(j.samp, j.nsamp, true); }
    if (done.insert(j.top).second) for (int i = 0; i < 8; i++) if (t[i]) t[i] = moved(t[i], "top table", i > 1); }
}
// ---- outputs -------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------
struct Out { bool mem; u64 va; TKey k; TPiece p; u64 at; };   // at: its place in every snapshot
static std::vector<Out> outs; static u64 outBytes; static id<MTLBuffer> before, record_;
static void takeOut(id<MTL4ComputeCommandEncoder> e, id<MTLBuffer> to) { for (auto &o : outs) if (o.mem) fromPage(e,tile.at(o.va),to,o.at); else fromTex(e, o.k, o.p, to, o.at); }
static void putBack(id<MTL4ComputeCommandEncoder> e) { for (auto &o : outs) if (o.mem) toPage(e,tile.at(o.va),before,o.at); else toTex(e, o.k, o.p, before, o.at); }
static id<MTLBuffer> marks;   // airmark.py: buffer 29
struct Shader { id<MTLComputePipelineState> p; bool own; MTLSize t; }; struct Form { std::string name; std::vector<Shader> s; };
static id<MTL4ArgumentTable> argt;
static void shoot(id<MTL4ComputeCommandEncoder> e, const Form &f, size_t i) {
  const Job &j = J[i]; const Shader &s = f.s[i]; if (!s.p) return;
  { char w[80]; snprintf(w, sizeof w, "job %u %016llx, version ", j.i, j.guest); g_what = w + f.name; }
  [argt setAddress:s.own ? j.newEnv : j.newRes atIndex:0]; [argt setAddress:j.newSamp atIndex:1]; [argt setAddress:j.newTop atIndex:2]; if (marks) [argt setAddress:marks.gpuAddress atIndex:29]; [e setArgumentTable:argt]; [e setComputePipelineState:s.p];
  if (j.newArgs) [e dispatchThreadgroupsWithIndirectBuffer:j.newArgs threadsPerThreadgroup:s.t]; else [e dispatchThreadgroups:MTLSizeMake(j.g[0], j.g[1], j.g[2]) threadsPerThreadgroup:s.t];
}
static void rest(id<MTL4ComputeCommandEncoder> e) { [e barrierAfterEncoderStages:MTLStageAll beforeEncoderStages:MTLStageAll visibilityOptions:MTL4VisibilityOptionDevice | MTL4VisibilityOptionResourceAlias]; }
static void whole(id<MTL4ComputeCommandEncoder> e, const Form &f) { for (size_t i = 0; i < J.size(); i++) { shoot(e, f, i); rest(e); } g_what = "the whole step, version " + f.name; }
static float half(uint16_t h) { const u32 s = (h & 0x8000u) << 16, e = h >> 10 & 31, m = h & 1023; if (!e) return (s ? -1.f : 1.f) * m / 16777216.f; const u32 b = s | (e == 31 ? 255u << 23 : (e + 112) << 23) | m << 13; float f; memcpy(&f, &b, 4); return f; }
struct Kind { char k; int n; int bytes; };   // f float32, h half, u uint32 (or unknown), b byte, 1 11-11-10
static Kind kindOf(u32 f) { switch (f) { case 125: return {'f', 4, 16}; case 105: return {'f', 2, 8}; case 55: case 252: case 260: return {'f', 1, 4}; case 115: return {'h', 4, 8}; case 65: return {'h', 2, 4}; case 25: return {'h', 1, 2}; case 92: return {'1', 3, 4}; case 70: case 71: case 80: case 81: return {'b', 4, 4}; case 10: case 13: case 253: return {'b', 1, 1}; case 90: return {'x', 3, 4}; case 23: return {'s', 1, 2}; case 123: return {'u', 1, 16}; case 103: return {'u', 1, 8}; case 30: return {'b', 2, 2}; default: return {'u', 1, 4}; } }
static float ufloat(u32 v, int m) { const u32 e = v >> m & 31, x = v & ((1u << m) - 1); return e ? ldexpf(1.f + (float)x / (1u << m), (int)e - 15) : ldexpf((float)x / (1u << m), -14); }
static std::string nameOf(const Out &o) { char b[160]; if (o.mem) { snprintf(b, sizeof b, "memory %llx", o.va); return b; } const Tex &t = S.tex[o.k.t]; snprintf(b, sizeof b, "texture %llx %ux%ux%u format %u level %u slice %u", t.num, t.w, t.h, t.type == MTLTextureType3D ? t.d : t.slices, t.fmt, o.k.level & 255, o.k.slice); return b; }
struct Diff { u64 bad = 0, big = 0, all = 0, writ = 0; double mean = 0, worst = 0; bool words = false; };   // of one output: values that differ, of those by more than 1% (words: all), values, values the job wrote
static std::vector<Diff> compare(const u8 *x, const u8 *y, const u8 *was, bool game) {   // y: what x should be
  std::vector<Diff> all(outs.size()); Diff *A_ = all.data();
  parallel(outs.size(), dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^(size_t at_) { const Out &o = outs[at_]; const u64 n = o.mem ? PAGE : o.p.n; const u8 *p = x + o.at, *q = y + o.at, *w = was + o.at; if (!memcmp(p, q, n)) return;
    if (o.mem && game) {   // the game's own threads write memory too: words the version left alone do not count
      u64 bad = 0; for (u64 i = 0; i < n; i += 4) { u32 A0, B0, W0; memcpy(&A0, p + i, 4); memcpy(&B0, q + i, 4); memcpy(&W0, w + i, 4); bad += A0 != B0 && A0 != W0; } if (!bad) return; }
    const Kind k = o.mem ? Kind{'u', 1, 4} : kindOf(S.tex[o.k.t].fmt); u64 bad = 0, all2 = 0, writ = 0; double worst = 0, sum = 0, big = 0;
    for (u64 i = 0; i + k.bytes <= n; i += k.bytes) { all2++; writ += memcmp(q + i, w + i, k.bytes) != 0; if (!memcmp(p + i, q + i, k.bytes)) continue; bad++; double d = 0;
      for (int c = 0; c < k.n; c++) { float u, v; if (k.k == 'f') { memcpy(&u, p + i + c * 4, 4); memcpy(&v, q + i + c * 4, 4); } else if (k.k == 'h') { uint16_t g, h; memcpy(&g, p + i + c * 2, 2); memcpy(&h, q + i + c * 2, 2); u = half(g); v = half(h); } else if (k.k == 'b') { u = p[i + c] / 255.f; v = q[i + c] / 255.f; }
        else if (k.k == 'x') { u32 g, h; memcpy(&g, p + i, 4); memcpy(&h, q + i, 4); u = (g >> 10 * c & 1023) / 1023.f; v = (h >> 10 * c & 1023) / 1023.f; }
        else if (k.k == '1') { u32 g, h; memcpy(&g, p + i, 4); memcpy(&h, q + i, 4); u = c == 2 ? ufloat(g >> 22, 5) : ufloat(g >> 11 * c & 2047, 6); v = c == 2 ? ufloat(h >> 22, 5) : ufloat(h >> 11 * c & 2047, 6); } else { u = v = 0; } if (!std::isfinite(u) != !std::isfinite(v)) d = INFINITY; else if (std::isfinite(u)) d = std::max(d, (double)fabsf(u - v) / std::max({fabsf(u), fabsf(v), 1e-3f})); }
      worst = std::max(worst, d); sum += std::min(d, 1.0); big += d > 0.01; }
    A_[at_] = {bad, k.k == 'u' || k.k == 's' ? bad : (u64)big, all2, writ, bad ? sum / bad : 0, worst, k.k == 'u' || k.k == 's'}; });
  return all;
}
static Diff total(const std::vector<Diff> &d) { Diff t; for (auto &x : d) { t.bad += x.bad; t.big += x.big; t.writ += x.writ; t.worst = std::max(t.worst, x.worst); } return t; }
static std::string tell(const Diff &d) { char b[200]; if (d.words) snprintf(b, sizeof b, "%llu of %llu words", d.bad, d.all); else snprintf(b, sizeof b, "%llu of %llu texels, %llu by more than 1%%, mean %.2g, worst %.2g", d.bad, d.all, d.big, d.mean, d.worst); return b; }
// one byte a texel: which value became which, the most frequent first
static void pairs(const Out &o, const std::string &from, const u8 *was, const std::string &name, const u8 *is) {
  if (o.mem || kindOf(S.tex[o.k.t].fmt).bytes != 1) return; std::vector<u64> n(65536); u64 all = 0, one = 0; for (u64 i = 0; i < o.p.n; i++) { const int a = was[o.at + i], b = is[o.at + i]; if (a != b) { n[a << 8 | b]++; all++; one += abs(a - b) == 1; } }
  std::vector<u32> k; for (u32 i = 0; i < 65536; i++) if (n[i]) k.push_back(i); std::sort(k.begin(), k.end(), [&](u32 a, u32 b) { return n[a] > n[b]; });
  printf("        %s to %s: %zu different pairs, %llu of %llu texels only one step apart\n", from.c_str(), name.c_str(), k.size(), one, all); for (size_t i = 0; i < k.size() && i < 24; i++) printf("          %3u to %3u: %llu\n", k[i] >> 8, k[i] & 255, n[k[i]]);
}
// WORDS=n: the first n differing words of an output, with what the first version wrote and what was there before the job
static void words(const Out &o, const u8 *first, const u8 *got, const u8 *old) {
  static const u64 most = getenv("WORDS") ? strtoull(getenv("WORDS"), nullptr, 0) : 0; const u64 bytes = o.mem ? PAGE : o.p.n; u64 said = 0;
  for (u64 i = 0; i + 4 <= bytes && said < most; i += 4) { u32 a, b, c; memcpy(&a, first + o.at + i, 4); memcpy(&b, got + o.at + i, 4); memcpy(&c, old + o.at + i, 4); if (a != b && ++said) printf("        WORD %s%llx first %08x this %08x before %08x\n", o.mem ? "" : "texture ", o.mem ? o.va + i : i, a, b, c); }
}
static u64 markLo; static u32 markPages, markRows;
static int wanted(const std::string &file, bool say) {
  const u32 *m = (const u32 *)marks.contents + 16; const std::set<u64> known(allPages.begin(), allPages.end()); u64 newP = 0, newR = 0, odd = 0; FILE *f = fopen(file.c_str(), "a"); if (!f) die("cannot write %s", file.c_str());
  for (u64 a : seeded) fprintf(f, "P %llx\n", a); seeded.clear();
  for (u32 i = 0; i < markPages; i++) if (m[i / 32] >> (i & 31) & 1) { const u64 a = markLo + (u64)i * PAGE; u64 va = 0; for (auto &w : win) if (a >= w.second.gpuAddress && a < w.second.gpuAddress + w.second.length) va = (u64)w.first * GIB + (a - w.second.gpuAddress); if (!va || !known.count(va)) { odd++; continue; } if (named.insert(va).second) fprintf(f, "P %llx\n", va); if (listP.insert(va).second) newP++; }
  for (u32 i = 0; i < markRows; i++) if (m[(markPages + i) / 32] >> (i & 31) & 1) if (listR.insert(i).second) { newR++; fprintf(f, "R %x\n", i); }
  fclose(f); if (say || newP || newR) printf("touched: %zu pages of %zu loaded (%llu new), %zu rows (%llu new), %llu pages the game had not mapped\n", named.size(), listP.size(), newP, listR.size(), newR, odd); return newP || newR ? 3 : 0;
}
static void cut(const std::string &from, const std::string &to) {   // the job alone, with what the list names
  mkdir(to.c_str(), 0755); FILE *in = fopen((from + "/index.txt").c_str(), "r"), *out = fopen((to + "/index.txt").c_str(), "w"); const int po = open((to + "/pool.bin").c_str(), O_RDWR | O_CREAT | O_TRUNC, 0644); if (!in || !out || po < 0) die("cannot write %s", to.c_str());
  std::unordered_map<int64_t, int64_t> moved_; int64_t end = 0; auto put = [&](int64_t off, u64 n) -> long long { if (off < 0) return -1; auto k = moved_.find(off); if (k != moved_.end()) return k->second; std::vector<u8> b(n); pull(b.data(), n, off); if (pwrite(po, b.data(), n, end) != (ssize_t)n) die("disk"); const int64_t at = end; moved_[off] = at; end += (n + 4095) & ~4095ull; return at; };
  char *l = NULL; size_t cap = 0; bool mine = false; while ((job::check(),getline(&l, &cap, in)) > 0) { u32 n; if (l[0] == 'J' && l[1] == '-') { sscanf(l, "J- %u", &n); mine = n == stepNo; if (mine) fputs(l, out); } } fclose(in); free(l);
  for (auto &r : S.range) fprintf(out, "B %llx %llu %s\n", r.first, r.second.n, r.second.name.c_str()); for (auto &b : S.buf) fprintf(out, "C %llx %llu %lld\n", b.first, b.second.n, put(b.second.off, b.second.n));
  for (auto &t : S.tex) { const Tex &x = t.second; fprintf(out, "T %llx %u %u %u %u %u %u %u %u %u\n", x.num, x.fmt, x.type, x.w, x.h, x.d, x.levels, x.slices, x.samples, x.usage); }
  for (auto &t : S.px) fprintf(out, "X %llx %u %u %llu %u %lld\n", t.first.t, t.first.level, t.first.slice, t.second.n, t.second.row, put(t.second.off, t.second.n));
  for (auto &t : S.view) { const View &v = t.second; fprintf(out, "V %llx %llx %u %u %u %u %u %u %u %u %u %u\n", v.num, v.root, v.fmt, v.type, v.l0, v.ln, v.s0, v.sn, v.z[0], v.z[1], v.z[2], v.z[3]); }
  for (auto &t : S.samp) { const Samp &v = t.second; fprintf(out, "S %llx %u %u %u %u %u %u %u %.9g %.9g %.9g %u %u %u\n", v.num, v.v[0], v.v[1], v.v[2], v.v[3], v.v[4], v.v[5], v.v[6], v.lo, v.hi, v.bias, v.cmp, v.border, v.red); }
  for (auto &t : S.scene) fprintf(out, "L %llx %llx %u %u %llx\n", t.second.num, t.second.va, t.second.n, t.second.cap, t.second.rows); for (auto &t : S.obj) { const Obj &o = t.second; fprintf(out, "A %llx %llx %u %u %u %llx %llx %u %x\n", o.num, o.va, o.tris, o.opq, o.non, o.corners, o.numbers, o.upd, o.flags); }
  u64 np = 0; for (auto &m : S.mem) if (listP.count(m.first)) { np++; fprintf(out, "M %llx %lld\n", m.first, put(m.second, PAGE)); }
  for (Job &j : J) fputs(j.line.c_str(), out); fprintf(out, "J+ %u\n", stepNo); for (auto &m : After.mem) if (listP.count(m.first)) fprintf(out, "M %llx %lld\n", m.first, put(m.second, PAGE)); for (auto &t : After.px) if (S.tex.count(t.first.t)) fprintf(out, "X %llx %u %u %llu %u %lld\n", t.first.t, t.first.level, t.first.slice, t.second.n, t.second.row, put(t.second.off, t.second.n));
  u64 lone = 0; { FILE *q = fopen((from + "/index.txt").c_str(), "r"); char *z = NULL; size_t zc = 0; bool in2 = false; unsigned long long t; while ((job::check(),getline(&z, &zc, q)) > 0) { u32 n; if (z[0] == 'J') in2 = z[1] == '+' && sscanf(z, "J+ %u", &n) == 1 && n == stepNo; else if (in2 && z[0] == 'X' && sscanf(z, "X %llx", &t) == 1 && !S.tex.count(t)) { if (lone++ < 20) fprintf(stderr, "  changed in the game, touched by no job here: %s", z); } } fclose(q); }
  if (lone) fprintf(stderr, "%llu texture parts changed in the game and are touched by no job here\n", lone);
  fclose(out); close(po); fprintf(stderr, "%llu pages, %zu textures, %lld MB written to %s\n", np, S.tex.size(), (long long)end >> 20, to.c_str());
}
static NSMutableDictionary *made;
static NSMutableSet *slotted;   // libraries that read slots from buffer 1: without them on the tape they would run on nothing
static std::vector<Shader> readPlan(const std::string &file, bool touch) {
  FILE *f = fopen(file.c_str(), "r"); if (!f) die("no plan %s", file.c_str()); std::vector<Shader> v(J.size()); std::vector<std::string> path(J.size()); char lib[1024], kind[8]; u32 i, x, y, z; while ((job::check(),fscanf(f, "%u %1023s %7s %u %u %u", &i, lib, kind, &x, &y, &z)) == 6) { size_t k = 0; while (k < J.size() && J[k].i != i) k++; if (k == J.size()) continue; path[k] = lib; v[k].own = !strcmp(kind, "env"); v[k].t = MTLSizeMake(x, y, z); } fclose(f);
  static NSLock *lk; if (!made) { slotted = [NSMutableSet new]; made = [NSMutableDictionary new]; lk = [NSLock new]; } Shader *V = v.data(); std::string *Pa = path.data(); std::map<std::string, std::vector<size_t>> by; for (size_t k = 0; k < J.size(); k++) if (!path[k].empty()) by[path[k]].push_back(k);
  std::vector<std::string> names; for (auto &b : by) names.push_back(b.first); std::string *N = names.data(); auto *B = &by; NSMutableDictionary *M = made; NSLock *L = lk; (void)Pa;
  parallel(names.size(), dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^(size_t n) { @autoreleasepool { NSString *key = @(N[n].c_str()); [L lock]; id<MTLComputePipelineState> p = M[key]; [L unlock]; NSError *x = nil;
    if (!p) { id<MTLLibrary> l = [D newLibraryWithURL:[NSURL fileURLWithPath:key] error:&x]; NSString *fnn = l.functionNames.firstObject; id<MTLFunction> fn = nil; if (fnn && !touch) fn = [l newFunctionWithName:fnn];
      else if (fnn) { MTLFunctionConstantValues *v2 = [MTLFunctionConstantValues new]; const u64 at = marks.gpuAddress + 64; const u32 k[2] = {markPages, markRows}; [v2 setConstantValue:&at type:MTLDataTypeUInt2 atIndex:60]; [v2 setConstantValue:&markLo type:MTLDataTypeUInt2 atIndex:61]; [v2 setConstantValue:k type:MTLDataTypeUInt2 atIndex:62]; fn = [l newFunctionWithName:fnn constantValues:v2 error:&x]; }
      job::check(); MTLComputePipelineReflection *rf = nil; p = fn ? [D newComputePipelineStateWithFunction:fn options:MTLPipelineOptionBindingInfo reflection:&rf error:&x] : nil; bool sl = false; for (id<MTLBinding> b in rf.bindings) sl |= b.type == MTLBindingTypeBuffer && b.index == 1 && b.used; if (!p) fprintf(stderr, "%s: %s\n", N[n].c_str(), x.localizedDescription.UTF8String); else { [L lock]; M[key] = p; if (sl) [slotted addObject:key]; [L unlock]; } }
    for (size_t k : B->at(N[n])) V[k].p = p; } });
  size_t left = 0; for (size_t k = 0; k < J.size(); k++) if (v[k].p && v[k].own && !J[k].slots && [slotted containsObject:@(path[k].c_str())]) { v[k].p = nil; left++; } if (left) fprintf(stderr, "%s: %zu jobs left out, NOT TESTED: they read slots, which this tape does not hold (recorded before 29 Dec 2026, 21:30)\n", file.c_str(), left);
  return v;
}
static double pick(std::vector<double> v, double q) { if (v.empty()) return 0; std::sort(v.begin(), v.end()); return v[(size_t)(q * (v.size() - 1))]; }
// Two rows of times taken in turn: the middle of the differences and how far it may be off (95%), from the middles of blocks of ten.
static void against(const std::vector<double> &a, const std::vector<double> &b, double &mid, double &off) {
  std::vector<double> d, m; for (size_t i = 0; i < a.size(); i++) d.push_back(b[i] - a[i]); for (size_t i = 0; i + 10 <= d.size(); i += 10) m.push_back(pick(std::vector<double>(d.begin() + i, d.begin() + i + 10), .5)); mid = pick(d, .5); double av = 0, q = 0; for (double x : m) av += x / m.size(); for (double x : m) q += (x - av) * (x - av); off = m.size() > 1 ? 1.96 * sqrt(q / (m.size() - 1) / m.size()) : 0;
}
// The group count an indirect job reads, at this moment.
static bool asked(u64 at, u32 *q) {
  if (!argumentCopy) { argumentCopy = shared(256); commitSet(); } id<MTLBuffer> to = argumentCopy; id<MTLBuffer> from = nil; for (auto &w : win) if (at >= w.second.gpuAddress && at + 12 <= w.second.gpuAddress + w.second.length) from = w.second; for (auto &r : S.range) if (r.second.b && at >= r.second.b.gpuAddress && at + 12 <= r.second.b.gpuAddress + r.second.b.length) from = r.second.b;
  if (!from) return false; go(^(id<MTL4ComputeCommandEncoder> e) { [e copyFromBuffer:from sourceOffset:at - from.gpuAddress toBuffer:to destinationOffset:0 size:12]; }); memcpy(q, to.contents, 12); return true;
}
// ---- -scramble: a job that writes what is there already shows itself on noise -----------------------------------------------------------------------------------------------------------------------
struct Noise { std::vector<u64> pages; std::set<u64> tex; u32 shared = 0; }; static std::map<u32, Noise> scr; static std::vector<u64> rowRoot[2]; static std::map<u32, std::set<u64>> slotRoot[2]; static id<MTLBuffer> noiseB;
static void rowRoots() {   // which texture a row reads, and which it writes, before the numbers are changed for ours
  const Range *views = NULL, *hp = NULL; for (auto &r : S.range) { if (r.second.name == "views") views = &r.second; if (r.second.name == "heap") hp = &r.second; } if (!views) return;
  const GpuViewRow *w = (const GpuViewRow *)views->b.contents; const Heap3 *h = hp ? (const Heap3 *)hp->b.contents : NULL; const u64 all = views->n / sizeof *w; u64 rows = all, most = 0;
  if (h) for (u64 n = all; n >= 1024; n /= 2) { u64 k = 0; for (u64 r = 1; r < 8192 && r < n && n + r < hp->n / 24; r++) k += w[r].write && h[n + r].num == w[r].write; if (k > most) { most = k; rows = n; } }
  auto root = [&](u64 i) -> u64 { auto v = S.view.find(i); return v == S.view.end() ? 0 : v->second.root; }; for (u64 r = 0; r < rows; r++) { rowRoot[0].push_back(root(w[r].read)); rowRoot[1].push_back(root(w[r].write)); }
  for (const Job &j : J) if (const Slot *q = slotsOf(j)) for (u32 i = 0; i < j.nslots; i++) if (q[i].kind() == 2) for (int k = 0; k < 2; k++) if (const u64 t = root(k ? q[i].b : q[i].a); t && q[i].flags & (k ? 8 : 4)) slotRoot[k][j.i].insert(t);
}
static void writesOf(const Job &j, FILE *f) {   // one job's marks
  const u32 *m = (const u32 *)marks.contents + 16; auto bit = [&](u64 i) { return m[i / 32] >> (i & 31) & 1; }; std::set<u64> known(allPages.begin(), allPages.end()), pg[2], tx[2];
  for (int k = 0; k < 2; k++) { for (u32 i = 0; i < markPages; i++) if (bit((k ? (u64)markPages + markRows : 0) + i)) { const u64 a = markLo + (u64)i * PAGE; u64 va = 0; for (auto &w : win) if (a >= w.second.gpuAddress && a < w.second.gpuAddress + w.second.length) va = (u64)w.first * GIB + (a - w.second.gpuAddress); if (va && known.count(va)) pg[k].insert(va); }
    const u64 n = rowRoot[k].size(); for (u64 r = 0; r < n; r++) if (bit(markPages + r + (k ? n : 0)) && rowRoot[k][r]) tx[k].insert(rowRoot[k][r]); if (auto s = slotRoot[k].find(j.i); s != slotRoot[k].end()) tx[k].insert(s->second.begin(), s->second.end()); }
  // its own group count: the address is the GPU's, not the game's. With noise in it the job would be asked for hundreds of millions of groups and never end.
  if (j.args) { u64 a = 0; for (u32 g = 0; g < 1024 && !a; g++) { const u64 h = (u64)g * GIB + oldw[g]; if (j.args >= h && j.args < h + GIB && known.count(((u64)g * GIB + (j.args - h)) & ~(PAGE - 1))) a = ((u64)g * GIB + (j.args - h)) & ~(PAGE - 1); }
    if (a) { if (pg[1].count(a) && !pg[0].count(a)) fprintf(stderr, "job %u writes beside its own group count, page %llx: no noise there\n", j.i, a); pg[0].insert(a); } }
  u32 both = 0; fprintf(f, "J %u\n", j.i); for (u64 p : pg[1]) if (pg[0].count(p)) both++; else fprintf(f, "W %llx\n", p); for (u64 t : tx[1]) if (tx[0].count(t)) both++; else fprintf(f, "T %llx\n", t); fprintf(f, "N %x\n", both);
}
static void readNoise(const char *p) { FILE *f = fopen(p, "r"); if (!f) die("cannot read %s", p); char k; unsigned long long a; Noise *n = NULL; char l[80]; while (fgets(l, 80, f)) { job::check(); if (l[0] == 'J') n = &scr[(u32)atoi(l + 2)]; else if (n && sscanf(l, "%c %llx", &k, &a) == 2) { if (k == 'W') { n->pages.push_back(a); alone.insert(a); } else if (k == 'T') n->tex.insert(a); else n->shared = (u32)a; } } fclose(f); }
static void scramble(id<MTL4ComputeCommandEncoder> e, const Noise &n) {
  for (u64 p : n.pages) if (tile.count(p)) toPage(e,tile.at(p),noiseB,0);
  for (auto &o : outs) if (!o.mem && n.tex.count(o.k.t)) toTex(e, o.k, o.p, noiseB, 0);
}
using Allocations = NSArray<id<MTLAllocation>>;
static void printCounts(Allocations *all) {
  u64 bytes = 0, largest = 0;
  id<MTLAllocation> big = nil;
  size_t index = 0;
  for (id<MTLAllocation> a in all) {
    replayLock.loop("allocation-size",index++);
    u64 n = a.allocatedSize;
    bytes += n;
    if (n>largest) { largest = n; big = a; }
  }
  char label[96];
  const char *kind = "none";
  if ([(id)big conformsToProtocol:@protocol(MTLHeap)]) kind = "placement heap";
  else if ([(id)big conformsToProtocol:@protocol(MTLTexture)]) {
    kind = "texture";
    for (auto &[num,t] : S.tex) if (big == (id)t.t) {
      snprintf(label,sizeof label,"texture %llx, %ux%u",num,t.w,t.h); kind = label; break;
    }
  } else if ([(id)big conformsToProtocol:@protocol(MTLBuffer)]) {
    kind = [(id<MTLBuffer>)big sparseBufferTier] ? "sparse buffer" : "buffer";
    if (big == (id)st) kind = "staging buffer";
    if (big == (id)before || big == (id)record_) kind = "snapshot";
    for (auto &[at,r] : S.range) if (big == (id)r.b) {
      snprintf(label,sizeof label,"recorded %s at %llx",r.name.c_str(),at); kind = label; break;
    }
  } else if (big) kind = "acceleration structure";
  fprintf(stderr,"  %lu allocations, %llu bytes, largest %llu bytes (%s), %llu mapping operations, %llu command buffers\n",
          (unsigned long)all.count,bytes,largest,kind,mappingOps,completed+sideCompleted);
}
static void runningStage() {
  stage("running");
  @autoreleasepool {
    replayLock.step("running-counts");
    printCounts(R.allAllocations);
    replayLock.step("counts-pool");
  }
  replayLock.step("running");
}
// An output that comes out the same when the shader runs twice must come out the same from another version, to the last value. One that scatters may differ by up to twice its scatter and 8 values.
static bool over(u64 bad, u64 self) { return self ? bad > 2 * self + 8 : bad > 0; }
static int rayRun(int argc, char **argv) {
  setvbuf(stdout, NULL, _IOLBF, 0); const double t0 = CACurrentMediaTime(); std::vector<std::pair<std::string, std::string>> in; int runs = 0; std::string touch, trim, writes; std::set<u32> only; if (argc < 4) die("raytape TAPE STEP NAME=PLAN ... [-limit MINUTES]; see the top of raytape.mm");
  replayLock.acquire(job::lockPath(argv[0],argv[1]));
  for (int i = 3; i < argc; i++) { std::string a = argv[i];
    if ((a=="-runs" || a=="-jobs" || a=="-writes" || a=="-scramble" || a=="-touch" || a=="-trim") &&
        argc-i <= (a=="-trim" ? 2 : 1)) die("missing argument to %s",a.c_str());
    if (a == "-runs") runs = atoi(argv[++i]); else if (a == "-jobs") { FILE *f = fopen(argv[++i], "r"); u32 n; while (f && fscanf(f, "%u", &n) == 1) { job::check(); only.insert(n); } if (f) fclose(f); } else if (a == "-writes") writes = argv[++i]; else if (a == "-scramble") readNoise(argv[++i]); else if (a == "-touch") readList(touch = argv[++i]); else if (a == "-trim") { readList(argv[++i]); trim = argv[++i]; }
    else { const size_t q = a.find('='); if (q == std::string::npos) die("what is %s?", a.c_str()); in.push_back({a.substr(0, q), a.substr(q + 1)}); } }
  if (in.empty() && trim.empty()) die("missing replay plan");
  progress = "reading the tape";
  const std::string T = argv[1]; P = open((T + "/pool.bin").c_str(), O_RDONLY); if (P < 0) die("no tape in %s", T.c_str()); readIndex(T + "/index.txt", (u32)atoi(argv[2])); g_keep = [NSMutableArray new];
  fprintf(stderr, "step %u %016llx: %zu jobs, %zu pages (%zu MB), %zu textures, %zu views, %zu objects\n", stepNo, stepKey, J.size(), S.mem.size(), S.mem.size() / 16, S.tex.size(), S.view.size(), S.obj.size());
  job::check(); D = MTLCreateSystemDefaultDevice(); Q = [D newMTL4CommandQueue]; A = [D newCommandAllocator]; C = [D newCommandBuffer]; R = [D newResidencySetWithDescriptor:[MTLResidencySetDescriptor new] error:nil]; if (!D || !Q || !A || !C || !R) die("cannot start Metal"); [Q addResidencySet:R]; setOnQueue = true;
  progress = "loading buffers and textures"; beginLoading(); stage("load-buffers");
  for (auto &r : S.range) { if (r.second.name == "window") for (auto &p : S.buf) if (p.first == r.first) pull(oldw, 8192, p.second.off); r.second.b = shared(r.second.n); }
  { std::vector<std::pair<u64, Piece>> l(S.buf.begin(), S.buf.end()); auto *L = l.data(); parallel(l.size(), dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^(size_t i) { auto r = S.range.upper_bound(L[i].first); if (r == S.range.begin()) return; --r; const u64 at = L[i].first - r->first; if (at + L[i].second.n <= r->second.n) pull((u8 *)r->second.b.contents + at, L[i].second.n, L[i].second.off); }); }
  if (!touch.empty()) { grows = true; seed(); lean(); } if (listed && !grows) filter();   if (!trim.empty()) { cut(T, trim); return 0; }
  if (!writes.empty()) rowRoots(); stage("load-map"); mapMemory(); table = shared(8192); memcpy(table.contents, neww, 8192); stage("load-make-textures"); buildTextures(); stage("load-residency"); commitSet(); [R requestResidency]; resident = true; stage("load-contents");
  auto fill = [&](size_t from, bool pictures) { std::vector<Load> l; for (size_t i = from; i < first.size(); i++) { const u64 p = first[i]; const u64 number = tile.at(p); l.push_back({PAGE, S.mem[p], ^(id<MTL4ComputeCommandEncoder> e, id<MTLBuffer> b, u64 f) { toPage(e,number,b,f); }}); }
    if (pictures) for (auto &x : S.px) if (S.tex.count(x.first.t) && S.tex[x.first.t].t) { const TKey k = x.first; const TPiece p = x.second; l.push_back({p.n, p.off, ^(id<MTL4ComputeCommandEncoder> e, id<MTLBuffer> b, u64 f) { toTex(e, k, p, b, f); }}); } load(l); }; fill(0, true);
  stage("load-views", loadSplit()); buildViews(); buildRays(); bindJobs(); buildTables(); commitSet(); endLoading(); runningStage(); fprintf(stderr, "loaded in %.1f s, %llu MB of memory, %zu textures, %llu unknown addresses\n", CACurrentMediaTime() - t0, capacityTiles * PAGE >> 20, S.tex.size(), g_bad);
  argt = [D newArgumentTableWithDescriptor:({ MTL4ArgumentTableDescriptor *d = [MTL4ArgumentTableDescriptor new]; d.maxBufferBindCount = 31; d; }) error:nil];
  if (!touch.empty() || !writes.empty()) { u64 lo = win.empty() ? 0 : ~0ull, hi = 0; for (auto &w : win) { lo = std::min(lo, (u64)w.second.gpuAddress); hi = std::max(hi, (u64)w.second.gpuAddress + w.second.length); } markLo = lo; markPages = ((u32)((hi - lo) / PAGE) + 31) & ~31u; markRows = 1 << 20; marks = shared((2ull * markPages + markRows) / 8 + 128); memset(marks.contents, 0, marks.length); u64 *h = (u64 *)marks.contents; h[0] = lo; h[1] = markPages; if (!writes.empty()) { h[5] = rowRoot[0].size(); h[6] = (u64)markPages + markRows; } const Range *hp = NULL, *vp = NULL; for (auto &r : S.range) { if (r.second.name == "heap") hp = &r.second; if (r.second.name == "views") vp = &r.second; } h[2] = hp ? hp->b.gpuAddress : 0; h[4] = vp ? vp->b.gpuAddress : 0; h[3] = hp && vp ? std::min<u64>(markRows, vp->n / sizeof(GpuViewRow)) : 0; commitSet(); }
  // RAYTAPE_FORCE=SHADER,SHADER,...: jobs of these that the game asked for no work do 64 groups instead (cut.py and compare.py both, with -scramble): real inputs, a made-up amount of work
  if (const char *want = getenv("RAYTAPE_FORCE")) { size_t n = 0; for (Job &j : J) { char h[20]; snprintf(h, sizeof h, "%016llx", j.guest); u32 q[3]; if (!j.newArgs || !strstr(want, h) || !asked(j.newArgs, q) || (q[0] && q[1] && q[2])) continue;
      const bool flat = !q[0] && !q[1]; j.g[0] = flat ? 8 : q[0] ? q[0] : 64; j.g[1] = flat ? 8 : q[1] ? q[1] : 64; j.g[2] = q[2] ? q[2] : 1; j.newArgs = 0; n++; } printf("%zu idle jobs are made to work\n", n); }
  std::vector<Form> forms; for (auto &f : in) { progress = "compiling "+f.first; forms.push_back({f.first, readPlan(f.second, !touch.empty() || !writes.empty())}); size_t n = 0; for (auto &s : forms.back().s) n += s.p != nil; fprintf(stderr, "%s: %zu of %zu jobs have a shader\n", f.first.c_str(), n, J.size()); }
  progress = "comparing the recorded jobs";
  // A job that wants more runs again at once, with the new pages; the lap after that starts from the game's state, because such a job may have written nonsense before. It is over when a whole lap wants nothing.
  if (!touch.empty()) { softly = true; int laps = 0; u64 again = 0; do { if (again) fill(0, true); again = 0; if (++laps > 12) { fflush(stdout); return 4; }
      for (size_t i = 0; i < J.size(); i++) {
        progress = "touch lap "+std::to_string(laps)+", job "+std::to_string(i+1)+", "+std::to_string(listP.size())+" pages";
        go(^(id<MTL4ComputeCommandEncoder> e) { shoot(e, forms[0], i); }); std::set<u64> old = listP; const int k = wanted(touch, hung || i + 1 == J.size()); if (!k && !hung) continue;
        if (hung) { printf("job %u %016llx timed out or failed\n", J[i].i, J[i].guest); fflush(stdout); return gpuTimeout ? 75 : 76; }
        static double told; if (CACurrentMediaTime() - told > 5) { told = CACurrentMediaTime(); fprintf(stderr, "%.0f s: lap %d, job %u %016llx wants more, %llu times so far, %zu pages\n", told - t0, laps, J[i].i, J[i].guest, again, listP.size()); }
        const size_t from = first.size(); std::vector<u64> more; for (u64 p : listP) if (!old.count(p)) { more.push_back(p); S.mem[p] = fullMem[p]; give(p); } if (tiles > capacityTiles || ++again > 5000) { fflush(stdout); return 4; }
        mapPages(more); fill(from, false); memset((u8 *)marks.contents + 64, 0, marks.length - 64); i--; }
      printf("lap %d: %llu times a job wanted more, %.1f s\n", laps, again, CACurrentMediaTime() - t0); if (const u64 n = askedFor()) { printf("%llu large textures are asked for: once more with them\n", n); fflush(stdout); return 4; } } while (again);
    fflush(stdout); return 0; }
  if (!writes.empty()) { FILE *f = fopen(writes.c_str(), "w"); if (!f) die("cannot write %s", writes.c_str()); for (size_t i = 0; i < J.size(); i++) { memset((u8 *)marks.contents + 64, 0, marks.length - 64); go(^(id<MTL4ComputeCommandEncoder> e) { shoot(e, forms[0], i); }); if (only.count(J[i].i)) writesOf(J[i], f); } fclose(f); fflush(stdout); return 0; }
  // what is compared: all that the game's step changed, and what a job writes on noise
  for (auto &m : S.mem) if (After.mem.count(m.first)) { outs.push_back({true, m.first, {}, {}, outBytes}); outBytes += PAGE; }
  for (auto &x : S.px) if (S.tex.count(x.first.t) && S.tex[x.first.t].t && After.px.count(x.first)) { outs.push_back({false, 0, x.first, x.second, outBytes}); outBytes += (x.second.n + 255) & ~255ull; }
  { std::set<u64> t; for (auto &n : scr) t.insert(n.second.tex.begin(), n.second.tex.end()); for (u64 p : alone) if (S.mem.count(p) && !After.mem.count(p)) { outs.push_back({true, p, {}, {}, outBytes}); outBytes += PAGE; }
    u64 big = PAGE; for (auto &x : S.px) if (t.count(x.first.t) && S.tex.count(x.first.t) && S.tex[x.first.t].t) { big = std::max(big, x.second.n); if (!After.px.count(x.first)) { outs.push_back({false, 0, x.first, x.second, outBytes}); outBytes += (x.second.n + 255) & ~255ull; } }
    if (!scr.empty()) { noiseB = shared(big); u32 *q = (u32 *)noiseB.contents, s = 1; for (u64 i = 0; i < big / 4; i++) { s = s * 1664525u + 1013904223u; q[i] = 0x38003800u | (s >> 5 & 0x07ff07ffu); } } }   // halves of 0.5 to 1, so that no format holds a NaN
  before = shared(outBytes); record_ = shared(outBytes); id<MTLBuffer> start = before, x0 = shared(outBytes), x1 = shared(outBytes), x2 = shared(outBytes); commitSet(); go(^(id<MTL4ComputeCommandEncoder> e) { takeOut(e, start); });
  // a number the game gave to a texture of another size within the step: its last picture is another texture's, nothing to hold the jobs to
  std::set<size_t> reborn; for (size_t k = 0; k < outs.size(); k++) if (!outs[k].mem) if (auto a = After.px.find(outs[k].k); a != After.px.end() && (a->second.n != outs[k].p.n || a->second.row != outs[k].p.row)) reborn.insert(k);
  if (!reborn.empty()) printf("%zu outputs belong to textures the game replaced in this step: the versions are compared there, the game is not\n", reborn.size());
  parallel(outs.size(), dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^(size_t i) { if (reborn.count(i)) return; const Out &o = outs[i]; int64_t off; if (o.mem) { auto a = After.mem.find(o.va); off = a == After.mem.end() ? S.mem.find(o.va)->second : a->second; } else { auto a = After.px.find(o.k); off = a == After.px.end() ? o.p.off : a->second.off; } pull((u8 *)record_.contents + o.at, o.mem ? PAGE : o.p.n, off); });
  printf("%zu outputs, %llu MB\n", outs.size(), outBytes >> 20);
  // the whole step against the game, and twice
  auto run = [&](const Form &f, id<MTLBuffer> to) { before = start; go(^(id<MTL4ComputeCommandEncoder> e) { putBack(e); }); go(^(id<MTL4ComputeCommandEncoder> e) { whole(e, f); }); const double ms = ran_ms; go(^(id<MTL4ComputeCommandEncoder> e) { takeOut(e, to); }); return ms; };
  auto bytes = [](id<MTLBuffer> b) { return (const u8 *)b.contents; };
  run(forms[0], x0); run(forms[0], x1); const std::vector<Diff> toGame = compare(bytes(x0), bytes(record_), bytes(start), true), twice = compare(bytes(x1), bytes(x0), bytes(start), false); std::vector<std::string> writers(outs.size());
  // Job by job on the state the first version left. Each job runs twice with the first version: what differs then is decided by the order in which its threads arrive, and no version can be held to it.
  { before = start; go(^(id<MTL4ComputeCommandEncoder> e) { putBack(e); }); id<MTLBuffer> was = shared(outBytes), base = x1, got = x2; commitSet(); memcpy(was.contents, start.contents, outBytes); std::vector<u64> bad(forms.size()), exact(forms.size()), order(forms.size()), idle(forms.size());
    auto one = [&](const Form &f, size_t i, id<MTLBuffer> to) { before = was; go(^(id<MTL4ComputeCommandEncoder> e) { putBack(e); }); go(^(id<MTL4ComputeCommandEncoder> e) { shoot(e, f, i); }); go(^(id<MTL4ComputeCommandEncoder> e) { takeOut(e, to); }); };
    // a version with the very file of the first one runs too in the jobs asked for by name: it shows how often that shader gives another result by itself. In the others it is left out, and compare.py says so
    auto compared = [&](size_t f, size_t i) { return forms[f].s[i].p && (forms[f].s[i].p != forms[0].s[i].p || only.count(J[i].i)); };
    for (size_t i = 0; i < J.size(); i++) @autoreleasepool { progress = "checking job "+std::to_string(i+1)+" of "+std::to_string(J.size()); one(forms[0], i, base); std::vector<Diff> w = compare(bytes(base), bytes(was), bytes(was), false); u64 n = 0; for (size_t k = 0; k < outs.size(); k++) if (w[k].bad) { n++; if (writers[k].size() < 60) writers[k] += " " + std::to_string(J[i].i); }
      bool any = only.empty() || only.count(J[i].i); if (any) { any = !only.empty(); for (size_t f = 1; f < forms.size(); f++) any |= forms[f].s[i].p && forms[f].s[i].p != forms[0].s[i].p; }
      one(forms[0], i, got); const std::vector<Diff> self = compare(bytes(got), bytes(base), bytes(was), false); const Diff st = total(self); if (!n && J[i].newArgs) { u32 q[3]; if (asked(J[i].newArgs, q)) printf("job %u %016llx writes nothing and is asked for %u x %u x %u groups\n", J[i].i, J[i].guest, q[0], q[1], q[2]); else printf("job %u %016llx writes nothing, its group count is not found\n", J[i].i, J[i].guest); }
      if (any || st.bad) printf("job %u %016llx: writes %llu outputs; run twice: %s", J[i].i, J[i].guest, n, st.bad ? "" : "the same\n"); if ((any || st.bad) && st.bad) printf("%llu values differ, the order of its threads decides\n", st.bad);
      for (size_t f = 1; any && f < forms.size(); f++) { if (!compared(f, i)) continue; one(forms[f], i, got); const std::vector<Diff> d = compare(bytes(got), bytes(base), bytes(was), false); const Diff t = total(d); if (!t.bad) { exact[f]++; printf("    %s: %s\n", forms[f].name.c_str(), n ? "THE SAME, byte for byte" : "NOT TESTED, the job writes nothing"); if (!n) { exact[f]--; idle[f]++; } continue; }
        u64 beyond = 0, firm = 0; for (size_t k = 0; k < outs.size(); k++) { beyond += over(d[k].bad, self[k].bad); if (!self[k].bad) firm += d[k].bad; } if (beyond) bad[f]++; else order[f]++; printf("    %s: %s, %llu values differ (%llu with the same shader twice)", forms[f].name.c_str(), beyond ? "DIFFERENT" : "NOT PROVEN THE SAME, no more than the same shader twice", t.bad, st.bad); if (firm) printf("; %llu of them where the same shader twice changes nothing", firm); printf("\n"); int said = 0;
        for (size_t k = 0; k < outs.size(); k++) if ((beyond ? over(d[k].bad, self[k].bad) : d[k].bad > 0) && said++ < 12) { printf("      %s: %s; same shader twice: %llu\n", nameOf(outs[k]).c_str(), tell(d[k]).c_str(), self[k].bad); pairs(outs[k], forms[0].name, bytes(base), forms[f].name, bytes(got)); words(outs[k], bytes(base), bytes(got), bytes(was)); } }
      if (auto s = scr.find(J[i].i); s != scr.end()) { const Noise &N = s->second; if (!x3) { x3 = shared(outBytes); x4 = shared(outBytes); x5 = shared(outBytes); commitSet(); }
        auto on = [&](const Form &f, id<MTLBuffer> to) { before = was; go(^(id<MTL4ComputeCommandEncoder> e) { putBack(e); }); go(^(id<MTL4ComputeCommandEncoder> e) { scramble(e, N); }); if (to == x3) { go(^(id<MTL4ComputeCommandEncoder> e) { takeOut(e, x3); }); return; } g_noise = true; go(^(id<MTL4ComputeCommandEncoder> e) { shoot(e, f, i); }); g_noise = false; go(^(id<MTL4ComputeCommandEncoder> e) { takeOut(e, to); }); };
        on(forms[0], x3); on(forms[0], x4); const Diff wr = total(compare(bytes(x4), bytes(x3), bytes(x3), false)); on(forms[0], x5); const std::vector<Diff> tw = compare(bytes(x5), bytes(x4), bytes(x3), false);
        printf("job %u %016llx on noise (%zu pages, %zu textures; %u more it also reads, left alone): %s writes %llu values, run twice %llu differ\n", J[i].i, J[i].guest, N.pages.size(), N.tex.size(), N.shared, forms[0].name.c_str(), wr.bad, total(tw).bad);
        for (size_t f = 1; f < forms.size(); f++) { if (!compared(f, i)) continue; on(forms[f], x5); const std::vector<Diff> d = compare(bytes(x5), bytes(x4), bytes(x3), false); const Diff t = total(d); printf("    %s on noise: %s, %llu values differ\n", forms[f].name.c_str(), !wr.bad && !t.bad ? "NOT TESTED, neither writes" : !t.bad ? "THE SAME, byte for byte" : "DIFFERENT", t.bad); int said = 0;
          for (size_t k = 0; k < outs.size(); k++) if (over(d[k].bad, tw[k].bad) && said++ < 8) { printf("      %s: %s; same shader twice: %llu\n", nameOf(outs[k]).c_str(), tell(d[k]).c_str(), tw[k].bad); if (!outs[k].mem) continue;
            const u32 *q = (const u32 *)(bytes(x4) + outs[k].at), *o = (const u32 *)(bytes(x5) + outs[k].at), *w = (const u32 *)(bytes(x3) + outs[k].at); int n = 0; for (u32 y = 0; y < PAGE / 4 && n < 8; y++) if (o[y] != q[y]) { n++; float a, b; memcpy(&a, q + y, 4); memcpy(&b, o + y, 4); printf("        word %u: %s %08x (%g), %s %08x (%g)%s%s\n", y, forms[0].name.c_str(), q[y], a, forms[f].name.c_str(), o[y], b, q[y] == w[y] ? ", the first left it alone" : "", o[y] == w[y] ? ", the second left it alone" : ""); } } } }
      before = base; go(^(id<MTL4ComputeCommandEncoder> e) { putBack(e); }); std::swap(was, base); }
    for (size_t f = 1; f < forms.size(); f++) printf("%s against %s: %llu jobs the same byte for byte, %llu not proven the same (they differ no more than the same shader does twice), %llu DIFFER, %llu not tested\n", forms[f].name.c_str(), forms[0].name.c_str(), exact[f], order[f], bad[f], idle[f]); before = start; }
  { printf("Shader by shader, what the job wrote last against the game's own output:\n"); for (size_t i = 0; i < J.size(); i++) { u64 n[3] = {0}; const std::string me = " " + std::to_string(J[i].i); for (size_t k = 0; k < outs.size(); k++) { const std::string &w = writers[k]; if (reborn.count(k) || w.size() < me.size() || w.compare(w.size() - me.size(), me.size(), me)) continue; n[!toGame[k].bad ? 0 : toGame[k].big <= 2 * twice[k].big + 8 && twice[k].bad ? 1 : 2]++; }
      printf("  job %u %016llx: %s (%llu the same, %llu within what the step does twice, %llu differ)\n", J[i].i, J[i].guest, n[2] ? "NOT the game's" : n[0] + n[1] ? "the game's" : "nothing to compare", n[0], n[1], n[2]); } }
  { u64 same_ = 0, loose = 0, off = 0; for (size_t k = 0; k < outs.size(); k++) { if (reborn.count(k)) continue; if (!toGame[k].bad) { same_++; continue; } if (toGame[k].big <= 2 * twice[k].big + 8 && twice[k].bad) { loose++; continue; } if (off++ < 40) printf("  %s, written by jobs%s: %s; the step twice: %s\n", nameOf(outs[k]).c_str(), writers[k].c_str(), tell(toGame[k]).c_str(), twice[k].bad ? tell(twice[k]).c_str() : "the same"); }
    printf("whole step, %s against the game: %llu outputs the same byte for byte, %llu differ no more than the step does when it runs twice, %llu DIFFER\n", forms[0].name.c_str(), same_, loose, off); }
  if (runs > 0) { const size_t n = forms.size(); std::vector<std::vector<double>> t(n); for (int r = -6; r < runs; r++) for (size_t k = 0; k < n; k++) { progress = "timing round "+std::to_string(r+1)+" of "+std::to_string(runs); const size_t i = r & 1 ? n - 1 - k : k; go(^(id<MTL4ComputeCommandEncoder> e) { putBack(e); }); go(^(id<MTL4ComputeCommandEncoder> e) { whole(e, forms[i]); }); if (r >= 0) t[i].push_back(timed()); }
    printf("GPU time of the whole step, %d runs each, in turn, every job alone on the GPU:\n", runs); for (size_t i = 0; i < n; i++) { double m, o; against(t[0], t[i], m, o); printf("  %-12s %.3f ms, middle half %.3f to %.3f", forms[i].name.c_str(), pick(t[i], .5), pick(t[i], .25), pick(t[i], .75)); if (i) printf("; against %s %+.3f +-%.3f ms", forms[0].name.c_str(), m, o); printf("\n"); }
    // single jobs, each on the state the first version leaves
    go(^(id<MTL4ComputeCommandEncoder> e) { putBack(e); }); id<MTLBuffer> was = x0; for (size_t i = 0; i < J.size(); i++) @autoreleasepool { if (!only.count(J[i].i)) { go(^(id<MTL4ComputeCommandEncoder> e) { shoot(e, forms[0], i); }); continue; } go(^(id<MTL4ComputeCommandEncoder> e) { takeOut(e, was); }); before = was; std::vector<std::vector<double>> t(n);
      for (int r = -6; r < runs; r++) for (size_t k = 0; k < n; k++) { progress = "timing job "+std::to_string(i+1)+", round "+std::to_string(r+1); const size_t f = r & 1 ? n - 1 - k : k; if (!forms[f].s[i].p) continue; go(^(id<MTL4ComputeCommandEncoder> e) { putBack(e); }); go(^(id<MTL4ComputeCommandEncoder> e) { shoot(e, forms[f], i); }); if (r >= 0) t[f].push_back(timed()); }
      printf("job %u %016llx:", J[i].i, J[i].guest); for (size_t f = 0; f < n; f++) if (!t[f].empty()) { double m, o; against(t[0], t[f], m, o); printf("  %s %.4f ms", forms[f].name.c_str(), pick(t[f], .5)); if (f) printf(" (%+.4f +-%.4f)", m, o); } printf("\n"); go(^(id<MTL4ComputeCommandEncoder> e) { putBack(e); }); go(^(id<MTL4ComputeCommandEncoder> e) { shoot(e, forms[0], i); }); }
  }
  fprintf(stderr, "%.1f s in all\n", CACurrentMediaTime() - t0); fflush(stdout); return 0;
}

static double freeGB() {
  vm_statistics64_data_t v; mach_msg_type_number_t n = HOST_VM_INFO64_COUNT; static const mach_port_t host = mach_host_self();
  return host_statistics64(host,HOST_VM_INFO64,(host_info64_t)&v,&n) ? -1 : double(v.free_count)*vm_kernel_page_size/(1<<30);
}

// Each batch with its time goes to the file XN_REPLAY_UNMAP_LOG names (watched.sh sets it), at the latest every half second onto the disk.
static void unmapPages() {
  if (!mappingTicket) return;
  stage("unmapping",std::to_string(win.size())+" windows");
  const char *path = getenv("XN_REPLAY_UNMAP_LOG");
  FILE *log = path && *path ? fopen(path,"a") : nullptr;
  if (log) fprintf(log,"# replay %d, step %u\n# time\twindow\tbatch\tranges\tpages\tms\tfree GB\n",getpid(),stepNo);
  size_t batches = 0; double total = 0, slowest = 0, flushed = 0;
  for (auto &[window,ranges] : mapped) {
    replayLock.loop("unmap-window",window);
    id<MTLBuffer> buffer = win.at(window);
    char mark[32]; snprintf(mark,sizeof mark,"unmap-%u",window);
    size_t batch = 0;
    ranges.batches([&](const job::Mapped::Run *runs,size_t n) {
      @autoreleasepool {
        Mapping ops[job::Mapped::maxOps];
        for (size_t i=0; i<n; ++i)
          ops[i] = {MTLSparseTextureMappingModeUnmap,NSMakeRange(runs[i].start,runs[i].count),0};
        u64 pages = 0; for (size_t i=0; i<n; ++i) pages += runs[i].count;
        const double began = CACurrentMediaTime();
        replayLock.loop(mark,++batch);
        [Q updateBufferMappings:buffer heap:nil operations:ops count:n];
        signalMapping("signal-unmap");
        drainMappings("wait-unmap");
        const double end = CACurrentMediaTime(), ms = (end-began)*1e3;
        ++batches; total += ms; slowest = std::max(slowest,ms);
        if (log) {
          fprintf(log,"%.3f\t%u\t%zu\t%zu\t%llu\t%.2f\t%.2f\n",job::wall(),window,batch,n,pages,ms,freeGB()); fflush(log);
          if (end-flushed > .5) { fsync(fileno(log)); flushed = end; }
        }
        replayLock.loop("unmap-pool",batch);
      }
    });
  }
  mapped.clear();
  if (log) { fsync(fileno(log)); fclose(log); }
  fprintf(stderr,"  %zu batches in %.2f s, the longest %.0f ms\n",batches,total/1e3,slowest);
}

// Keep the last reference to each view, pipeline and table until its group is due.
static void keepForRelease(id object) { if (object) [g_keep addObject:object]; }
static void releaseViews() {
  while (g_keep.count) {
    @autoreleasepool {
      NSUInteger count = g_keep.count, n = std::min<NSUInteger>(count,256);
      replayLock.loop("views",count);
      [g_keep removeObjectsInRange:NSMakeRange(count-n,n)];
      replayLock.loop("views-pool",count);
    }
    usleep(10000);
  }
  g_keep = nil;
}
static void giveBack(NSMutableArray<id<MTLAllocation>> *all, const char *mark) {
  replayLock.step(mark);
  u64 total = 0;
  for (NSUInteger i=0; i<all.count; ++i) {
    replayLock.loop("group-size",i);
    total += all[i].allocatedSize;
  }
  stage(mark,std::to_string(all.count)+" of them, "+mib(total));
  const double start = CACurrentMediaTime(); double worst = 0; int groups = 0;
  while (all.count) {
    const double t = CACurrentMediaTime();
    @autoreleasepool {
      replayLock.loop(mark,groups+1);
      NSUInteger end = all.count;
      size_t from = job::groupStart(end,[&](size_t i) {
        replayLock.loop("allocation-size",i);
        return all[i].allocatedSize;
      });
      for (NSUInteger i=from; i<end; ++i) {
        replayLock.loop("contains",i);
        if ([R containsAllocation:all[i]]) {
          replayLock.loop("remove",i);
          [R removeAllocation:all[i]];
        }
      }
      replayLock.loop("commit",groups+1); [R commit];
      replayLock.loop("release",groups+1); [all removeObjectsInRange:NSMakeRange(from,end-from)];
      replayLock.loop("group-pool",groups+1);
    }
    const double took = CACurrentMediaTime()-t; worst = std::max(worst,took); ++groups;
    if (took > 1) fprintf(stderr,"  group %d took %.1f s\n",groups,took);
    usleep(10000);
  }
  fprintf(stderr,"  %d groups in %.2f s, the slowest %.0f ms\n",groups,CACurrentMediaTime()-start,worst*1000);
}
static void releaseReplay(void (*releaseDraw)()) {
  if (P >= 0) { close(P); P = -1; }
  if (!D) return;
  replayLock.step("release-size");
  stage("releasing",mib(D.currentAllocatedSize)+" held");
  NSMutableArray<id<MTLAllocation>> *textures = [NSMutableArray new], *buffers = [NSMutableArray new], *sparse = [NSMutableArray new], *rest = [NSMutableArray new];
  @autoreleasepool {
    replayLock.step("list-allocations");
    Allocations *all = R.allAllocations;   // Includes additions since the last commit.
    printCounts(all);
    for (id<MTLAllocation> a in all) {
      if ([(id)a conformsToProtocol:@protocol(MTLTexture)]) [textures addObject:a];
      else if ([(id)a conformsToProtocol:@protocol(MTLHeap)]) [rest addObject:a];
      else if ([(id)a conformsToProtocol:@protocol(MTLBuffer)] && [(id<MTLBuffer>)a sparseBufferTier]) [sparse addObject:a];
      else [buffers addObject:a];
    }
    replayLock.step("list-pool");
  }
  unmapPages();
  replayLock.step("command-buffer"); C = nil;
  replayLock.step("allocator"); A = nil;
  if (setOnQueue) {
    replayLock.step("detach-set"); [Q removeResidencySet:R]; setOnQueue = false;
  }
  if (!pending.empty()) {
    replayLock.step("cancel-additions");
    for (size_t i=0; i<pending.size(); ++i) {
      replayLock.loop("cancel-add",i);
      [R removeAllocation:pending[i]];
    }
    pending.clear();
  }
  stage("views-and-pipelines");
  @autoreleasepool {
    keepForRelease(argt); argt = nil;
    for (id key in made) keepForRelease(made[key]);
    made = nil; slotted = nil;
    if (releaseDraw) releaseDraw();
    for (auto &piece : pieces) keepForRelease(piece.lens);
    pieces.clear();
    replayLock.step("owners-pool");
  }
  releaseViews();
  st = nil; argumentCopy = nil; before = nil; record_ = nil;
  x3 = nil; x4 = nil; x5 = nil; marks = nil; noiseB = nil;
  S.range.clear(); After.range.clear(); win.clear();
  table = nil; nowhere = nil;
  S.obj.clear(); S.scene.clear(); After.obj.clear(); After.scene.clear();
  S.tex.clear(); After.tex.clear();
  giveBack(textures,"textures");
  giveBack(buffers,"buffers");
  giveBack(sparse,"sparse-buffers");
  giveBack(rest,"heap");
  if (R) {
    stage("residency-set");
    if (resident) [R endResidency];
    replayLock.step("drop-set"); R = nil;
  }
  replayLock.step("drop-event"); mappings = nil;
  replayLock.step("queue-size");
  stage("queue",mib(D.currentAllocatedSize)+" still held");
}

template<class Run>
static int replayMain(int argc, char **argv, Run run, void (*releaseDraw)() = nullptr) {
  int status = errorExit;
  bool released = false;
  @autoreleasepool {
    bool reported = false;
    auto reportStop = [&] {
      const char *why = job::control.pollStop();
      if (!why || reported) return;
      reported = true;
      fprintf(stderr,"stopped: %s\n",why);
      fprintf(stderr,"%llu command buffers finished, %llu MiB loaded, %llu gaps%s%s\n",
              completed,loaded>>20,g_bad,progress.empty() ? "" : ", ",progress.c_str());
    };
    try {
      @try {
        @autoreleasepool {
          try {
            @try {
              job::signals(); job::control.options(argc,argv); job::check();
              status = run(argc,argv);
            } @catch (NSException *e) { fprintf(stderr,"Metal: %s\n",e.description.UTF8String); }
          } catch (const job::Stopped &) { status = 3; }
            catch (const Failed &) {}
            catch (const std::exception &e) { fprintf(stderr,"replay: %s\n",e.what()); }
            catch (...) { fprintf(stderr,"unexpected replay error\n"); }
          drainMappings();
          replayLock.step("run-pool");
        }
        reportStop();
        @autoreleasepool {
          releaseReplay(releaseDraw);
          replayLock.step("release-pool");
        }
        @autoreleasepool {
          replayLock.step("drop-queue"); Q = nil;
          replayLock.step("queue-pool");
        }
        if (D) {
          replayLock.step("device-size");
          stage("after-queue",mib(D.currentAllocatedSize)+" still held");
          replayLock.step("drop-device"); D = nil;
        }
        replayLock.step("kernel-size");
        char left[64]; snprintf(left,sizeof left,"graphics driver's kernel memory %.2f GB",job::kernelGB());
        stage("released",left);
        released = true;
      } @catch (NSException *e) {
        fprintf(stderr,"releasing Metal: %s\n",e.description.UTF8String); status = errorExit;
      }
    } catch (const std::exception &e) {
      fprintf(stderr,"releasing Metal: %s\n",e.what()); status = errorExit;
    } catch (...) {
      fprintf(stderr,"unexpected error releasing Metal\n"); status = errorExit;
    }
    if (released && hung) status = gpuTimeout ? 75 : 76;
    reportStop(); // A request can arrive while Metal releases memory.
    if (reported) status = 3;
    if (released) replayLock.step("final-pool");
  }
  fflush(nullptr);
  if (released) replayLock.finish(gpuTimeout);
  // Behind this line only the kernel's own end of the process is left.
  fprintf(stderr,"replay ends, status %d\n",status); fflush(stderr); fsync(fileno(stderr));
  return status;
}
int main(int argc, char **argv) { return replayMain(argc,argv,rayRun); }
