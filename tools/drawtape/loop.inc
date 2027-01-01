// The reference and the game checks use the ordinary, separately submitted passes.
namespace repeat {
using Compute = id<MTL4ComputeCommandEncoder>;
using Table = id<MTL4ArgumentTable>;
#include "order.inc"

struct Split {
  size_t count;
  char wait;
  vector<Section> sections;
};
static vector<Split> splits;
static size_t uncut;
static void readParts(const char *s) {
  const char *end = s+strlen(s);
  for (;;) {
    size_t n; auto p = std::from_chars(s,end,n);
    if (p.ec != std::errc() || !n) die("-parts needs positive counts like 1,4f,4s");
    s = p.ptr;
    char wait = *s == 'f' || *s == 's' ? *s++ : 'f';
    splits.push_back({n,wait,{}});
    if (!*s) return;
    if (*s++ != ',') die("-parts needs counts separated by commas, each optionally followed by f or s");
  }
}
static double duration(const char *s) {
  char *end; double n = strtod(s,&end);
  if (*end || !(n > 0) || !std::isfinite(n) || n > INT_MAX) die("expected a positive duration, got %s",s);
  return n;
}
static void checkOptions() {
  if (wants("later") != !depthInput.empty()) die("use -order later and -depthfile FILE[:EPS] together");
  if (!orders.empty()) {
    if (!seconds) die("-order needs -loop");
    if (!splits.empty()) die("run -order separately from -parts");
    if (!wants("game")) {
      printf("adding game first for the timing comparison\n");
      orders.insert(orders.begin(),"game");
    }
  }
  if (!splits.empty()) {
    if (!seconds) die("-parts needs -loop");
    if (chain || sideMs || copyClear) die("run -parts separately from -chain, -side and -copyclear");
    while (uncut < splits.size() && splits[uncut].count != 1) ++uncut;
    if (uncut == splits.size()) {
      printf("adding 1f to measure the cost of a boundary at each tile size\n");
      splits.insert(splits.begin(),Split{1,'f',{}}); uncut = 0;
    }
  }
  if (!chainWait.empty() && !chain) die("-chainwait needs -chain");
  if (!seconds) {
    if (chain || sideMs || !tileSizes.empty() || copyClear || raw) die("-chain, -side, -tiles, -raw and -copyclear need -loop");
    return;
  }
  if (chainWait.empty()) chainWait = "ff";
  if (chainWait != "ff" && chainWait != "fg" && chainWait != "none") die("-chainwait needs ff, fg or none");
}

static vector<Grid> grids;
static vector<int> targets;
static vector<Out> pictures;
static u64 pictureBytes, ntiles;
static id<MTLBuffer> layout, ignored;
static u64 memory() {
  // Only the attachments need eight copies. The pages and other textures still get restored.
  set<size_t> used;
  for (const Part &p : parts) if (p.target >= 0 && used.insert(p.output).second) {
    Out o = outs[p.output]; o.at = pictureBytes; pictures.push_back(o); pictureBytes += (o.p.n+255)&~255ull;
  }
  if (!pictureBytes) die("no stored targets to check");
  ntiles = ((pass.w+15ull)/16)*((pass.h+15ull)/16)*std::max(1u,pass.layers);
  u64 n = batch*(pictureBytes+ntiles*(1+8*sizeof(Counts)*pass.att.size()))+ntiles;
  if (!depthInput.empty()) n += depthImages.front().p.n+laterDepth.size()*sizeof(float);
  for (auto &[a,r] : S.range) if (r.name == "dirty" || r.name == "dirtyslots" || r.name == "fault") n += r.n;
  return n;
}
static uint unitOf(const Out &o) {
  const Tex &t = S.tex.at(o.k.t); MTLSize s = sizeAt(t,o.k.level&255);
  uint unit = (uint)(o.p.row/s.width);
  if ((unit != 1 && unit != 2 && unit != 4 && unit != 8 && unit != 16) || o.p.row != unit*s.width ||
      o.p.n != o.p.row*s.height*s.depth || s.width < pass.w || s.height < pass.h)
    die("unsupported layout for target %llx",o.k.t);
  return unit;
}
static void arrange() {
  map<TKey,u64> at;
  for (const Out &o : pictures) at[o.k] = o.at;
  map<int,vector<Plane>> planes;
  for (const Part &p : parts) if (p.target >= 0) {
    const Out &o = outs[p.output];
    planes[p.target].push_back({at.at(o.k)+p.start-o.at,p.start,o.p.row,unitOf(o)});
  }
  grids.resize(std::max(1u,pass.layers));
  for (auto &[k,v] : planes) {
    if (v.size() != grids.size()) die("missing layers on target %d",k);
    targets.push_back(k);
    for (size_t i=0; i<v.size(); ++i) {
      Grid &g = grids[i]; g.width = pass.w; g.height = pass.h; g.cols = (pass.w+15)/16; g.rows = (pass.h+15)/16;
      g.image[g.targets++] = v[i];
    }
  }
  layout = shared(sizeof(Grid)*grids.size()); memcpy(layout.contents,grids.data(),sizeof(Grid)*grids.size());
  ignored = shared(ntiles); memset(ignored.contents,0,ntiles); commitSet();
}
static void references(bool scatter) {
  printf("recorded twice: %s\n",scatter ? "the pass does not repeat bit for bit" : "bit for bit identical");
  uchar *skip = (uchar *)ignored.contents;
  // The first two draws are still in reference and record_. Never change reference.
  if (scatter) for (int i=1; i<8; ++i) {
    if (i > 1) replay({});
    for (uint z=0; z<grids.size(); ++z) ignoreChanges(grids[z],z,bytes(reference),bytes(record_),skip);
  }
  u64 n = 0;
  for (u64 t=0; t<ntiles; ++t) n += __builtin_popcount(skip[t]);
  u64 cells = ((pass.w+7ull)/8)*((pass.h+3ull)/4)*grids.size();
  printf("%llu of %llu cells ignored after %d recorded runs\n",n,cells,scatter ? 8 : 2);
  if (n == cells) die("no repeatable cells to compare");
}

static void waitAll(id<MTL4CommandEncoder> e) {
  if (!e) die("cannot open loop encoder");
  [e barrierAfterQueueStages:MTLStageAll beforeStages:MTLStageAll
           visibilityOptions:MTL4VisibilityOptionDevice | MTL4VisibilityOptionResourceAlias];
}
static MTLRenderPassAttachmentDescriptor *attachment(MTL4RenderPassDescriptor *q, uint k) {
  if (k < 8) return q.colorAttachments[k];
  if (k == 8) return q.depthAttachment;
  return q.stencilAttachment;
}
static uint word(const uchar *p, uint n) { uint u = 0; memcpy(&u,p,n); return u; }
static double linear(double x) { return x <= .04045 ? x/12.92 : pow((x+.055)/1.055,2.4); }
// Decode the view's channels for a clear. Check Metal's actual conversion before trusting it.
static bool clearValue(uint f, const uchar *p, uint unit, double *v) {
  const uchar zero[16] = {};
  if (!memcmp(p,zero,unit)) return true;
  if (f == MTLPixelFormatDepth32Float || f == MTLPixelFormatDepth32Float_Stencil8) f = MTLPixelFormatR32Float;
  if (f == MTLPixelFormatDepth16Unorm) f = MTLPixelFormatR16Unorm;
  if (f == MTLPixelFormatStencil8) f = MTLPixelFormatR8Uint;
  if (f == MTLPixelFormatA8Unorm) { v[3] = p[0]/255.; return true; }
  if (f >= 90 && f <= 94 && unit == 4) {
    uint u = word(p,4);
    if (f == MTLPixelFormatRG11B10Float) {
      v[0] = ufloat(u,6); v[1] = ufloat(u>>11,6); v[2] = ufloat(u>>22,5);
    } else if (f == MTLPixelFormatRGB9E5Float) {
      for (int i=0; i<3; ++i) v[i] = ldexp(double((u>>(9*i))&511),int(u>>27)-24);
    } else {
      for (int i=0; i<4; ++i) {
        uint mask = i == 3 ? 3 : 1023;
        v[i] = ((u>>(10*i))&mask)/(f == MTLPixelFormatRGB10A2Uint ? 1. : mask);
      }
      if (f == MTLPixelFormatBGR10A2Unorm) std::swap(v[0],v[2]);
    }
    return true;
  }
  // R, RG and RGBA use the same last digit for unorm, sRGB, snorm, uint, sint and float.
  uint n = f/10 == 1 || f/10 == 3 || f/10 == 7 || f/10 == 8 ? 1 :
           f/10 == 2 || f/10 == 6 || f/10 == 11 ? 2 :
           f/10 == 5 || f/10 == 10 || f/10 == 12 ? 4 : 0;
  if (!n || unit%n || unit/n > 4) return false;
  for (uint i=0; i<unit/n; ++i) {
    uint u = word(p+i*n,n); int s = n == 1 ? (int8_t)u : n == 2 ? (int16_t)u : (int)u;
    switch (f%10) {
      case 0: case 1: v[i] = u/(double)((1ull<<(8*n))-1); if (f%10 && i<3) v[i] = linear(v[i]); break;
      case 2: v[i] = std::max(-1.,s/(double)((1ull<<(8*n-1))-1)); break;
      case 3: v[i] = u; break;
      case 4: v[i] = s; break;
      case 5: { float x; memcpy(&x,&u,4); v[i] = n == 2 ? half(u) : x; break; }
      default: return false;
    }
    if (!std::isfinite(v[i])) return false;
  }
  if (f == MTLPixelFormatBGRA8Unorm || f == MTLPixelFormatBGRA8Unorm_sRGB) std::swap(v[0],v[2]);
  return true;
}

struct Clear {
  MTL4RenderPassDescriptor *desc;
  map<uint,size_t> outputs;
};
static vector<Clear> clears;
static vector<size_t> copies;
static vector<std::pair<Range *,id<MTLBuffer>>> resets;
static bool tryClear(size_t i) {
  const Out &o = outs[i]; const Tex &t = S.tex.at(o.k.t);
  for (const Att &a : pass.att) {
    uint first = a.v.s0+a.slice;
    if (a.v.root != o.k.t || levelOf(a,t) != o.k.level || o.k.slice < first ||
        o.k.slice-first >= std::max(1u,pass.layers)) continue;
    uint unit = unitOf(o);
    const uchar *p = bytes(before)+o.at;
    if (memcmp(p,p+unit,o.p.n-unit)) return false;
    double v[4] = {};
    if (!clearValue(a.k == 9 ? (uint)MTLPixelFormatStencil8 : a.v.fmt,p,unit,v)) {
      printf("target %u has a uniform value that needs a copy (format %u)\n",a.k,a.v.fmt); return false;
    }
    MTLSize s = sizeAt(t,o.k.level&255);
    if (clears.empty() || clears.back().outputs.count(a.k) || clears.back().desc.renderTargetWidth != s.width ||
        clears.back().desc.renderTargetHeight != s.height || clears.back().desc.renderTargetArrayLength != s.depth) {
      MTL4RenderPassDescriptor *q = [MTL4RenderPassDescriptor new];
      q.renderTargetWidth = s.width; q.renderTargetHeight = s.height; q.renderTargetArrayLength = s.depth;
      clears.push_back({q,{}});
    }
    Clear &c = clears.back(); c.outputs[a.k] = i;
    MTLRenderPassAttachmentDescriptor *x = attachment(c.desc,a.k);
    x.texture = attachment(pass.desc,a.k).texture; x.level = a.level; x.slice = o.k.slice-a.v.s0;
    x.loadAction = MTLLoadActionClear; x.storeAction = MTLStoreActionStore;
    if (a.k < 8) c.desc.colorAttachments[a.k].clearColor = MTLClearColorMake(v[0],v[1],v[2],v[3]);
    else if (a.k == 8) c.desc.depthAttachment.clearDepth = v[0];
    else c.desc.stencilAttachment.clearStencil = (uint)v[0];
    return true;
  }
  return false;
}
static void putInputs() {
  withEncoder([C computeCommandEncoder],[&](Compute e) {
    waitAll(e);
    for (size_t i : copies) {
      const Out &o = outs[i];
      if (o.mem) toPage(e,tile.at(o.va),before,o.at);
      else toTex(e,o.k,o.p,before,o.at);
    }
    for (auto &[r,b] : resets) [e copyFromBuffer:b sourceOffset:0 toBuffer:r->b destinationOffset:0 size:r->n];
  });
  for (const Clear &c : clears) if (!c.outputs.empty())
    withEncoder([C renderCommandEncoderWithDescriptor:c.desc],waitAll);
}
static void prepareInputs() {
  auto save = [](Range *r, const vector<u8> &v) {
    id<MTLBuffer> b = shared(r->n); memcpy(b.contents,v.data(),r->n); resets.emplace_back(r,b);
  };
  if (visibility) save(visibility,visBefore);
  for (auto &[r,v] : counters) save(r,v);
  commitSet();
  set<u64> pages;
  for (size_t i=0; i<outs.size(); ++i) {
    // Two game addresses can name the same physical page. Write it just once.
    const Out &o = outs[i];
    if (o.mem ? pages.insert(tile.at(o.va)).second : copyClear || !tryClear(i)) copies.push_back(i);
  }
  if (clears.empty()) { printf("restoring all targets by copy\n"); return; }
  g_what = "checking clear values";
  recordCommands(putInputs);
  snapshot(record_);
  for (Clear &c : clears) {
    for (auto it=c.outputs.begin(); it!=c.outputs.end();) {
      auto [k,i] = *it; const Out &o = outs[i];
      if (memcmp(bytes(before)+o.at,bytes(record_)+o.at,o.p.n)) {
        printf("target %u clear changed the bits, using a copy\n",k);
        attachment(c.desc,k).texture = nil; copies.push_back(i); it = c.outputs.erase(it);
      } else { printf("restoring target %u by clear\n",k); ++it; }
    }
  }
}

static id<MTLComputePipelineState> check, busy;
static id<MTLRenderPipelineState> discard;
static MTL4RenderPassDescriptor *second;
static void compile() {
  NSError *err = nil;
  id<MTL4Compiler> compiler = [D newCompilerWithDescriptor:[MTL4CompilerDescriptor new] error:&err];
  if (!compiler) die("loop compiler: %s",reason(err));
  MTL4LibraryDescriptor *source = [MTL4LibraryDescriptor new];
  MTLCompileOptions *options = [MTLCompileOptions new]; options.languageVersion = MTLLanguageVersion4_0; source.options = options;
  source.source = [NSString stringWithFormat:@"%s%s%s",preamble,common,shaders];
  job::check();
  id<MTLLibrary> lib = [compiler newLibraryWithDescriptor:source error:&err];
  if (!lib) die("loop shaders: %s",reason(err));
  auto function = [&](NSString *name) {
    MTL4LibraryFunctionDescriptor *f = [MTL4LibraryFunctionDescriptor new]; f.name = name; f.library = lib; return f;
  };
  auto compute = [&](NSString *name) {
    MTL4ComputePipelineDescriptor *p = [MTL4ComputePipelineDescriptor new]; p.computeFunctionDescriptor = function(name);
    job::check();
    auto state = [compiler newComputePipelineStateWithDescriptor:p compilerTaskOptions:nil error:&err];
    if (!state) die("%s: %s",name.UTF8String,reason(err)); return state;
  };
  check = compute(@"checkTiles");
  if (check.threadExecutionWidth != 32) die("the comparison needs 32 threads per SIMD group");
  if (wants("first") || wants("firstonly")) buildDepthRound(compiler);
  if (sideMs) busy = compute(@"busy");
  if (!chain) return;
  second = [MTL4RenderPassDescriptor new];
  second.renderTargetWidth = pass.w; second.renderTargetHeight = pass.h; second.renderTargetArrayLength = pass.layers;
  second.defaultRasterSampleCount = pass.samples; second.tileWidth = pass.desc.tileWidth; second.tileHeight = pass.desc.tileHeight;
  MTL4RenderPipelineDescriptor *d = [MTL4RenderPipelineDescriptor new];
  d.vertexFunctionDescriptor = function(@"corner"); d.fragmentFunctionDescriptor = function(@"discardAll");
  for (const Att &a : pass.att) {
    MTLRenderPassAttachmentDescriptor *x = attachment(second,a.k);
    x.texture = attachment(pass.desc,a.k).texture; x.level = a.level; x.slice = a.slice; x.depthPlane = a.plane;
    x.loadAction = MTLLoadActionLoad; x.storeAction = MTLStoreActionStore;
    if (a.k < 8) d.colorAttachments[a.k].pixelFormat = x.texture.pixelFormat;
  }
  job::check();
  discard = [compiler newRenderPipelineStateWithDescriptor:d compilerTaskOptions:nil error:&err];
  if (!discard) die("chain pipeline: %s",reason(err));
}
static void follow(bool first) {
  withEncoder([C renderCommandEncoderWithDescriptor:second],[&](Render r) {
    if (!r) die("no chain encoder");
    if (chainWait != "none") {
      MTLStages to = chainWait == "ff" ? MTLStageFragment : MTLStageVertex | MTLStageMesh | MTLStageObject;
      [r barrierAfterQueueStages:MTLStageFragment beforeStages:to visibilityOptions:MTL4VisibilityOptionDevice];
    }
    if (first) printf("chain wait %s, encoder %lux%lu\n",chainWait.c_str(),r.tileWidth,r.tileHeight);
    [r setRenderPipelineState:discard]; [r setViewport:(MTLViewport){0,0,double(pass.w),double(pass.h),0,1}];
    [r drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
  });
}

static Table argumentsFor(std::initializer_list<id<MTLBuffer>> buffers) {
  MTL4ArgumentTableDescriptor *d = [MTL4ArgumentTableDescriptor new]; d.maxBufferBindCount = buffers.size();
  NSError *err = nil; Table t = [D newArgumentTableWithDescriptor:d error:&err];
  if (!t) die("compute table: %s",reason(err));
  uint i = 0; for (id<MTLBuffer> b : buffers) [t setAddress:b.gpuAddress atIndex:i++]; return t;
}
static std::atomic_bool running;
struct SideTasks {
  dispatch_group_t group = dispatch_group_create();
  void join() { running = false; dispatch_group_wait(group,DISPATCH_TIME_FOREVER); }
  ~SideTasks() { join(); }
};
static void sideJob() {
  id<MTL4CommandQueue> q = [D newMTL4CommandQueue]; id<MTL4CommandBuffer> b = [D newCommandBuffer];
  id<MTL4CommandAllocator> a = [D newCommandAllocator];
  NSError *error = nil; auto pool = [D newResidencySetWithDescriptor:[MTLResidencySetDescriptor new] error:&error];
  id<MTLBuffer> data = [D newBufferWithLength:65536*sizeof(uint) options:MTLResourceStorageModeShared];
  id<MTLBuffer> steps = [D newBufferWithLength:256 options:MTLResourceStorageModeShared];
  if (!q || !b || !a || !data || !steps || !pool) die("cannot set up side queue: %s",reason(error));
  memset(data.contents,0,data.length);
  [pool addAllocation:data]; [pool addAllocation:steps]; [pool commit]; [q addResidencySet:pool];
  Table args = nil;
  @try {
    args = argumentsFor({data,steps}); dispatch_semaphore_t done = dispatch_semaphore_create(0);
    double rounds = 256, total = 0; u64 jobs = 0;
    while (running && !job::control.pollStop() && !gpuTimeout && !gpuError) @autoreleasepool {
      *(uint *)steps.contents = (uint)rounds;
      [a reset]; [b beginCommandBufferWithAllocator:a];
      @try {
        [b useResidencySet:pool];
        withEncoder([b computeCommandEncoder],[&](Compute e) {
          if (!e) die("no side encoder");
          [e setComputePipelineState:busy]; [e setArgumentTable:args];
          [e dispatchThreadgroups:MTLSizeMake(512,1,1) threadsPerThreadgroup:MTLSizeMake(128,1,1)];
        });
      } @finally { [b endCommandBuffer]; }
      MTL4CommitOptions *o = [MTL4CommitOptions new]; __block double ms = 0;
      __block NSError *failure = nil;
      [o addFeedbackHandler:^(id<MTL4CommitFeedback> f) {
        failure = f.error;
        ms = 1000*(f.GPUEndTime-f.GPUStartTime); dispatch_semaphore_signal(done);
      }];
      if (!running || job::control.pollStop() || gpuTimeout || gpuError) break;
      const id<MTL4CommandBuffer> list[] = {b}; [q commit:list count:1 options:o];
      if (dispatch_semaphore_wait(done,dispatch_time(DISPATCH_TIME_NOW,20*NSEC_PER_SEC))) {
        sideFailed = true; gpuTimeout = true;
        fprintf(stderr,"side queue timeout, waiting for completion\n");
        dispatch_semaphore_wait(done,DISPATCH_TIME_FOREVER);
      }
      ++sideCompleted;
      if (failure) { gpuError = true; die("side queue: %s",reason(failure)); }
      if (!(ms > 0)) die("no GPU time on side queue");
      total += ms; ++jobs;
      rounds = std::clamp(rounds*std::clamp(sideMs/ms,.25,4.),1.,16777216.);
    }
    if (!jobs) { if (running && !job::control.pollStop()) die("the side queue never ran"); return; }
    printf("side queue: %llu jobs, %.3f ms each, requested %g ms\n",jobs,total/jobs,sideMs);
  } @finally {
    b = nil; a = nil; args = nil;
    [q removeResidencySet:pool]; [pool removeAllAllocations]; [pool commit]; pool = nil;
    data = nil; steps = nil; q = nil;
  }
}

struct Slot {
  id<MTLBuffer> pixels, flags, details;
  Table draw[5], secondRound[5], compare;
  void setup() {
    pixels = shared(pictureBytes); flags = shared(ntiles); details = shared(ntiles*targets.size()*8*sizeof(Counts));
    compare = argumentsFor({pixels,reference,before,layout,ignored,flags,details});
  }
};
// The five tables live for the whole repeat. Restore their bindings at each stage,
// but leave table writes, draws and barriers in the original stream, exactly once.
static void divide(Split &s, const vector<double> &work) {
  s.sections.resize(s.count);
  map<char,const Op *> last;
  map<u64,const Op *> bindings;
  if (s.count == 1) { printf("1%c uncut\n",s.wait); return; }
  printf("%zu%c cut after draw%s",s.count,s.wait,s.count == 2 ? "" : "s");
  for (size_t j=1; j<s.count; ++j) {
    Section &prev = s.sections[j-1], &next = s.sections[j];
    // Pick the nearest draw boundary, leaving at least one draw for each remaining part.
    size_t lo = prev.draw+1, hi = draws.size()-(s.count-j);
    double goal = work.back()*j/s.count;
    size_t cut = std::lower_bound(work.begin()+lo,work.begin()+hi,goal)-work.begin();
    if (cut > lo && goal-work[cut-1] <= work[cut]-goal) --cut;
    printf(" %zu",cut);
    next.draw = cut;
    prev.end = next.begin = draws[cut-1].op+1;
    for (size_t k=prev.begin; k<prev.end; ++k) {
      const Op &o = ops[k];
      if (o.call == 't') {
        for (u64 m=o.a[1]; m; m &= m-1) bindings[m & -m] = &o;
      } else if (!strchr("Daxyw",o.call)) last[o.call] = &o;
    }
    // A later table binding can replace just some of the stages of an earlier one.
    set<const Op *> state;
    for (auto &[key,o] : last) state.insert(o);
    for (auto &[bit,o] : bindings) state.insert(o);
    next.state.assign(state.begin(),state.end());
  }
  putchar('\n');
}
static MTL4RenderPassDescriptor *opening, *middle, *closing;
static void planParts() {
  vector<double> work(draws.size()+1);
  for (size_t i=0; i<draws.size(); ++i) {
    if (draws[i].work < 0) break;
    work[i+1] = work[i]+draws[i].work;
  }
  bool byCount = !work.back();
  if (byCount) for (size_t i=0; i<work.size(); ++i) work[i] = i;
  printf("cut by %s\n",byCount ? "draw count" : "vertices, indices or mesh threads");
  if (visibility) printf("visibility counts are reset each repeat and left out of the pixel comparison\n");
  for (Split &s : splits) divide(s,work);
  opening = [pass.desc copy]; middle = [pass.desc copy]; closing = [pass.desc copy];
  for (const Att &a : pass.att) {
    attachment(opening,a.k).storeAction = MTLStoreActionStore;
    attachment(middle,a.k).storeAction = MTLStoreActionStore;
    attachment(middle,a.k).loadAction = MTLLoadActionLoad;
    attachment(closing,a.k).loadAction = MTLLoadActionLoad;
  }
}

static Slot slots[batch];
static id<MTL4CounterHeap> times;
static void encodeOne(int i, bool first, const Split *split, MTLSize &tiles, const string &order) {
  Slot &s = slots[i]; newTables(s.draw);
  bool reorder = order == "plain" && !groups[0].empty();
  if (reorder || order == "first") newTables(s.secondRound);
  memset(s.flags.contents,255,ntiles);  // A missing flag must never count as a match.
  putInputs();
  bool later = order == "later";
  if (order == "final" || later) loadDepth(later);
  size_t n = split ? split->count : 1;
  for (size_t j=0; j<n; ++j) {
    MTL4RenderPassDescriptor *q = n == 1 ? pass.desc : !j ? opening : j+1 == n ? closing : middle;
    if (order == "final" || later) q = finalPass;
    withEncoder([C renderCommandEncoderWithDescriptor:q],[&](Render r) {
      if (!j) {
        waitAll(r);
        if (first && (split || !order.empty())) {
          tiles = MTLSizeMake(r.tileWidth,r.tileHeight,1);
          if (split) printf("%zu%c ",n,split->wait); else printf("%s ",order.c_str());
        }
        if (first) printf("repeat tiles %lux%lu, encoder %lux%lu, %zu targets %s\n",q.tileWidth,q.tileHeight,r.tileWidth,r.tileHeight,
                          split || !order.empty() ? pass.att.size() : rawTextures.size(),raw ? "raw" : "compressed");
        [r writeTimestampWithGranularity:MTL4TimestampGranularityRelaxed afterStage:MTLRenderStageVertex intoHeap:times atIndex:2*i];
      } else {
        if (!r) die("cannot open part %zu",j+1);
        if (first && (tiles.width != r.tileWidth || tiles.height != r.tileHeight)) die("Metal changed tile size at part %zu",j+1);
        MTLStages stages = MTLStageFragment;
        if (split->wait == 's') stages |= MTLStageObject | MTLStageMesh | MTLStageVertex;
        [r barrierAfterQueueStages:stages beforeStages:stages visibilityOptions:MTL4VisibilityOptionDevice];
      }
      if (split) encode(r,{},s.draw,split->sections[j]);
      else if (order == "first" || order == "firstonly") {
        encode(r,{.depth = &depthRound},s.draw);
        if (order == "first") encode(r,{},s.secondRound,recordedRound);
      } else if (reorder) {
        for (const Section &section : groups[0]) encode(r,{},s.draw,section);
        for (const Section &section : groups[1]) encode(r,{},s.secondRound,section);
      } else encode(r,{},s.draw);
      if (j+1 == n)
        [r writeTimestampWithGranularity:MTL4TimestampGranularityRelaxed afterStage:MTLRenderStageFragment intoHeap:times atIndex:2*i+1];
    });
  }
  if (chain) follow(first);
  withEncoder([C computeCommandEncoder],[&](Compute e) {
    waitAll(e);
    for (const Out &o : pictures) fromTex(e,o.k,o.p,s.pixels,o.at);
  });
  withEncoder([C computeCommandEncoder],[&](Compute e) {
    waitAll(e); [e setComputePipelineState:check]; [e setArgumentTable:s.compare];
    [e dispatchThreadgroups:MTLSizeMake(grids[0].cols,grids[0].rows,grids.size()) threadsPerThreadgroup:MTLSizeMake(32,1,1)];
  });
}

struct Results {
  u64 runs = 0, bad = 0, damaged = 0, same = 0, written = 0, shapes[256] = {};
  double ms = 0;
  int size = -1;
  const Split *split = nullptr;
  string order;
  vector<std::pair<u64,int>> pixels;
  MTLSize tiles = {};
  vector<double> each, batches;   // GPU time of every pass, and the mean of every batch
  vector<u32> often = vector<u32>(ntiles);
  bool expected() const { return order == "later" || order == "firstonly"; }
  void read(const Slot &s) {
    if (!runs && (order == "plain" || order == "final" || order == "first" || order == "firstonly"))
      pixels = pixelChanges(grids,bytes(s.pixels),bytes(reference));
    ++runs; bool found = false; const uchar *flags = bytes(s.flags);
    const Grid &g = grids[0];
    for (uint t=0; t<ntiles; ++t) if (flags[t]) {
      if (flags[t] != 1) die("missing comparison for repeat %llu tile %u",runs,t);
      ++often[t];
      if (expected()) continue;
      ++damaged; found = true; Shape shape;
      const Counts *cells = (const Counts *)s.details.contents+t*targets.size()*8;
      if (damaged <= 40) {
        printf("repeat %llu tile %u,%u",runs,t%g.cols,t/g.cols%g.rows);
        if (grids.size() > 1) printf(" layer %u",t/g.cols/g.rows);
      }
      for (int k : targets) {
        shape.add(cells);
        if (damaged <= 40) { printf(" %d ",k); for (int j=0; j<8; ++j) putchar(mark(cells[j])); }
        cells += 8;
      }
      if (damaged <= 40) putchar('\n');
      if (!shape.mask) die("tile flagged without a difference");
      ++shapes[shape.mask];
      if (shape.written) { ++written; same += shape.same; }
    }
    bad += found;
  }
  void report(double elapsed) const {
    if (expected()) {
      printf("%.1f s, %s %llu repeats, GPU %.4f ms a pass\n",elapsed,order.c_str(),runs,runs ? ms/runs : 0);
      return;
    }
    printf("%.1f s, %llu repeats, %llu damaged repeats, %llu damaged tiles, GPU %.4f ms a pass\n",
           elapsed,runs,bad,damaged,runs ? ms/runs : 0);
  }
  std::pair<double,double> difference(const Results &first) const {
    size_t n = std::min(batches.size(),first.batches.size()); double mean = 0, square = 0;
    for (size_t i=0; i<n; ++i) { double x = batches[i]-first.batches[i]; mean += x; square += x*x; }
    if (n) mean /= n;
    double error = n > 1 ? 2*std::sqrt(std::max(0.,square/n-mean*mean)/(n-1)) : 0;
    return {mean,error};
  }
  // Another tile size can round a pixel differently: such a tile differs in every repeat. A lost block does not.
  void compare(const Results &first, const Results &uncut) const {
    u64 always = 0, some = 0; vector<double> v = each; std::sort(v.begin(),v.end());
    for (u32 n : often) if (n) ++(n == runs ? always : some);
    auto [mean,error] = difference(order.empty() ? first : uncut);
    if (!order.empty()) {
      printf("order %s %s %lux%lu %llu repeats, GPU %.4f ms a pass, middle %.4f, against game %+.4f +-%.4f ms | %llu tiles differ always, %llu sometimes",
             order.c_str(),raw ? "raw" : "compressed",tiles.width,tiles.height,runs,ms/runs,v[v.size()/2],mean,error,always,some);
      for (size_t i=0; i<pixels.size(); ++i)
        printf(" | target %d %llu pixels differ, largest byte change %d",targets[i],pixels[i].first,pixels[i].second);
      if (order == "game") printf(" | %llu pixels written",stepPixels);
      putchar('\n');
      if (order == "later") printf("  %llu pixels written, later depth hides %llu (%.2f%%)\n",
                                  stepPixels,hiddenPixels,stepPixels ? 100.*hiddenPixels/stepPixels : 0.);
      return;
    }
    if (split) {
      printf("parts %zu%c %s %lux%lu %llu repeats, GPU %.4f ms a pass, middle %.4f, against the first %+.4f +-%.4f ms",
             split->count,split->wait,raw ? "raw" : "compressed",tiles.width,tiles.height,runs,ms/runs,v[v.size()/2],mean,error);
      if (split->count > 1) printf(", %.4f ms a boundary",difference(uncut).first/(split->count-1));
      else printf(", no boundary");
      printf(" | %llu tiles differ always, %llu sometimes\n",always,some);
      return;
    }
    char name[24]; snprintf(name,sizeof name,size < 0 ? "recorded" : size == 3216 ? "32x16" : "%dx%d",size,size);
    printf("size %-8s %-10s %6llu repeats, GPU %.4f ms a pass, middle %.4f, against the first %+.4f +-%.4f ms | %llu tiles differ always, %llu sometimes\n",
           name,raw ? "raw" : "compressed",runs,runs ? ms/runs : 0,v.empty() ? 0 : v[v.size()/2],mean,error,always,some);
    uint shown = 0;
    for (u64 t=0; t<ntiles && some; ++t) if (often[t] && often[t] != runs && ++shown <= 12)
      printf("  tile %llu,%llu differs in %u of %llu\n",t%grids[0].cols,t/grids[0].cols%grids[0].rows,often[t],runs);
  }
  void summary() const {
    if (expected()) return;
    for (uint m=1; m<256; ++m) if (shapes[m]) {
      printf("mask %02x ",m);
      for (uint j=0; j<8; ++j) putchar(m & bit(j) ? '#' : '.');
      printf(" %llu\n",shapes[m]);
    }
    printf("same mask on all written targets in %llu of %llu damaged tiles with writes\n",same,written);
  }
};

static int run(bool scatter) {
  if (g_bad) printf("%llu gaps in the recording: see above whether the step still draws what the game drew\n",g_bad);
  arrange(); references(scatter); prepareInputs();
  const vector<int> sizes = tileSizes.empty() ? vector<int>{-1} : tileSizes;
  if (!splits.empty()) planParts();
  if (!orders.empty()) {
    planOrder();
    countPixels(grids,targets);
  }
  auto choose = [&](int n) {
    if (n >= 0) for (MTL4RenderPassDescriptor *q : {pass.desc,opening,middle,closing,finalPass}) if (q) {
      q.tileWidth = n == 3216 ? 32 : n; q.tileHeight = n == 3216 ? 16 : n;
    }
  };
  choose(sizes[0]);
  compile();
  if (!orders.empty()) uncut = std::find(orders.begin(),orders.end(),"game")-orders.begin();
  for (Slot &s : slots) s.setup();
  commitSet();
  MTL4CounterHeapDescriptor *d = [MTL4CounterHeapDescriptor new]; d.type = MTL4CounterHeapTypeTimestamp; d.count = batch*2;
  NSError *err = nil; times = [D newCounterHeapWithDescriptor:d error:&err];
  double frequency = [D queryTimestampFrequency];
  if (!times || !frequency) die("no pass timestamps: %s",reason(err));
  size_t perSize = std::max({size_t(1),splits.size(),orders.size()});
  vector<Results> results(sizes.size()*perSize); size_t turn = 0; g_what = "repeating the recorded pass";
  for (size_t i=0; i<results.size(); ++i) {
    results[i].size = sizes[i/perSize];
    if (!splits.empty()) results[i].split = &splits[i%perSize];
    if (!orders.empty()) results[i].order = orders[i%perSize];
  }
  double start = CACurrentMediaTime(), end = start+seconds, next = start+5;
  if (end < start+seconds) printf("setup left %.2f s for repeats before the time limit\n",std::max(0.,end-start));
  progress = "repeating the recorded pass";
  SideTasks side;
  if (sideMs) {
    running = true;
    dispatch_group_async(side.group,dispatch_get_global_queue(QOS_CLASS_USER_INITIATED,0),^{
      @autoreleasepool {
        try {
          @try { sideJob(); }
          @catch (NSException *e) { fprintf(stderr,"side queue: %s\n",e.reason.UTF8String); sideFailed = true; }
        } catch (...) { sideFailed = true; }
      }
    });
  }
  // One allocator for the whole batch. Feedback and inspection both precede reuse.
  try {
    while (CACurrentMediaTime() < end) @autoreleasepool {
      ready();
      // Move the first arm on by one in every round.
      Results &result = results[(turn+turn/results.size())%results.size()]; ++turn;
      int n = 0; double sum = 0;
      recordCommands([&] {
        choose(result.size);
        do { encodeOne(n,!result.runs && !n,result.split,result.tiles,result.order); ++n; } while (n < batch && CACurrentMediaTime() < end);
      });
      NSData *data = [times resolveCounterRange:NSMakeRange(0,2*n)];
      if (data.length < n*2*sizeof(u64)) die("missing pass timestamps");
      const u64 *stamp = (const u64 *)data.bytes;
      for (int i=0; i<n; ++i) {
        if (!stamp[2*i] || stamp[2*i+1] <= stamp[2*i]) die("invalid pass timestamps");
        double took = 1000.*(stamp[2*i+1]-stamp[2*i])/frequency;
        result.ms += took; sum += took; result.each.push_back(took);
        result.read(slots[i]);
      }
      result.batches.push_back(sum/n);
      double now = CACurrentMediaTime();
      if (now >= next && now < end) { for (const Results &r : results) r.report(now-start); next += 5; }
    }
    side.join(); ready();
  } catch (const job::Stopped &) {
    side.join();
    for (const Results &r : results) if (r.runs) { r.report(CACurrentMediaTime()-start); r.summary(); }
    throw;
  }
  bool damage = false;
  for (const Results &r : results) {
    if (!r.runs) die("no time to repeat the pass");
    r.report(CACurrentMediaTime()-start); r.summary(); damage |= r.bad != 0;
  }
  for (size_t i=0; i<results.size(); ++i) results[i].compare(results[0],results[i/perSize*perSize+uncut]);
  printf("COMPLETE, %s in the loop\n",damage ? "damage" : "no damage");
  return damage ? 1 : 0;
}
} // namespace repeat
