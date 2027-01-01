// Each order uses the same uncut reference, including when a tile size changes.
static vector<string> orders;
static string depthInput, depthOutput;
static double epsilon = .005;
static vector<float> laterDepth;
static id<MTLBuffer> mixedDepth;
static u64 stepPixels, hiddenPixels;
static bool wants(const char *name) { return std::find(orders.begin(),orders.end(),name) != orders.end(); }
static void readOrder(const char *s) {
  std::stringstream list(s); string name;
  const char *usage = "-order needs game, plain, final, later, first or firstonly";
  if (!*s || s[strlen(s)-1] == ',') die("%s",usage);
  while (std::getline(list,name,',')) {
    if (name != "game" && name != "plain" && name != "final" && name != "later" &&
        name != "first" && name != "firstonly") die("%s",usage);
    orders.push_back(name);
  }
}
static void refuse(const char *name, const char *why) {
  printf("skipping order %s because %s\n",name,why);
  std::erase(orders,name);
}

// Only the reference needs to store depth if the game discards it. A cleared
// depth attachment can have no input image, so reserve space for it as well.
static bool storeDepth;
static const Att *depthTarget;
static vector<Out> depthImages, extraDepth;
static MTL4RenderPassDescriptor *finalPass;
static void readDepth() {
  size_t colon = depthInput.rfind(':');
  if (colon != string::npos) {
    const char *s = depthInput.c_str()+colon+1; char *end;
    epsilon = strtod(s,&end);
    if (!colon || s == end || *end || !(epsilon >= 0 && epsilon <= 1)) die("-depthfile needs FILE[:EPS] with EPS from 0 to 1");
    depthInput.resize(colon);
  }
  std::ifstream f(depthInput,std::ios::binary | std::ios::ate);
  if (!f) die("cannot open depth file %s",depthInput.c_str());
  size_t n = (size_t)pass.w*pass.h;
  if (f.tellg() != (std::streamoff)(2*n*sizeof(float))) die("%s must contain two %ux%u float images",depthInput.c_str(),pass.w,pass.h);
  laterDepth.resize(n);
  f.seekg(0);
  for (size_t at=0; at<n;) {
    job::check();
    size_t count = std::min<size_t>(n-at,1<<20);
    if (!f.read((char *)(laterDepth.data()+at),count*sizeof(float))) die("cannot read %s",depthInput.c_str());
    at += count;
  }
}
static void planDepth() {
  bool files = !depthInput.empty() || !depthOutput.empty();
  for (const Att &a : pass.att) if (a.k == 8) {
    const Tex &t = S.tex.at(a.v.root);
    if (files && (t.samples != 1 || pass.layers > 1)) die("depth files need one single-sample layer");
    if (files && t.fmt != MTLPixelFormatDepth16Unorm && t.fmt != MTLPixelFormatDepth32Float &&
        t.fmt != MTLPixelFormatDepth32Float_Stencil8) die("unsupported depth file format %u",t.fmt);
    if (t.samples != 1) {
      if (wants("final")) refuse("final","the depth image is multisampled");
      return;
    }
    depthTarget = &a;
    storeDepth = a.store == MTLStoreActionDontCare;
    u32 level = levelOf(a,t);
    unsigned layers = t.type == MTLTextureType3D ? 1 : std::max(1u,pass.layers);
    for (unsigned z=0; z<layers; ++z) {
      TKey k{a.v.root,level,a.v.s0+a.slice+z};
      auto it = std::find_if(outs.begin(),outs.end(),[&](const Out &o) {
        return !o.mem && o.k.t == k.t && o.k.level == k.level && o.k.slice == k.slice;
      });
      if (it != outs.end()) depthImages.push_back(*it);
      else {
        if (files && a.load != MTLLoadActionClear) die("no recorded depth input or clear value");
        MTLSize s = sizeAt(t,level&255);
        u32 row = (u32)s.width*(t.fmt == MTLPixelFormatDepth16Unorm ? 2 : 4);
        TPiece p{row*s.height*s.depth,row,-1};
        extraDepth.push_back({false,0,k,p,outBytes}); outBytes += (p.n+255)&~255ull;
        depthImages.push_back(extraDepth.back());
      }
    }
    if (!depthInput.empty()) readDepth();
    return;
  }
  if (files) die("depth files need a depth target");
  if (wants("final")) refuse("final","the pass has no depth target");
}
static void saveDepth() {
  go(^(Compute e) {
    waitAll(e);
    for (const Out &o : extraDepth) fromTex(e,o.k,o.p,reference,o.at);
  });
}
static void loadDepth(bool later) {
  withEncoder([C computeCommandEncoder],[&](Compute e) {
    waitAll(e);
    for (const Out &o : depthImages) toTex(e,o.k,o.p,later ? mixedDepth : reference,later ? 0 : o.at);
  });
}

// A snapshot holds the whole mip. A file holds just the pass rectangle.
struct DepthPlane {
  const uchar *input = nullptr, *output = nullptr;
  size_t start = 0, width = 0;
  bool small = false;
  explicit DepthPlane(uint layer) {
    if (depthImages.empty()) return;
    const Out &o = depthImages.at(depthImages.size() == 1 ? 0 : layer);
    const Tex &t = S.tex.at(o.k.t);
    MTLSize s = sizeAt(t,o.k.level&255);
    small = t.fmt == MTLPixelFormatDepth16Unorm;
    if (s.width < pass.w || s.height < pass.h || o.p.row != s.width*(small ? 2 : 4)) die("unsupported depth layout");
    width = s.width;
    if (t.type == MTLTextureType3D) start = (depthTarget->plane+layer)*s.height*width;
    if (S.px.count(o.k)) input = bytes(before)+o.at;
    output = bytes(reference)+o.at;
  }
  float get(size_t j, bool after) const {
    if (!output) return 0;
    const uchar *p = after ? output : input;
    if (!p) return (float)depthTarget->clear[0];
    return small ? ((const uint16_t *)p)[j]/65535.f : ((const float *)p)[j];
  }
};
static void writeDepth() {
  DepthPlane depth(0);
  std::ofstream f(depthOutput,std::ios::binary);
  if (!f) die("cannot create %s",depthOutput.c_str());
  printf("saving two %ux%u float depth images in %s\n",pass.w,pass.h,depthOutput.c_str());
  for (bool after : {false,true}) {
    vector<float> v((size_t)pass.w*pass.h);
    for (uint y=0; y<pass.h; ++y) for (uint x=0; x<pass.w; ++x)
      v[(size_t)y*pass.w+x] = depth.get(depth.start+y*depth.width+x,after);
    f.write((const char *)v.data(),v.size()*sizeof(float));
    auto middle = v.begin()+v.size()/2;
    std::nth_element(v.begin(),middle,v.end());
    auto [lo,hi] = std::minmax_element(v.begin(),v.end());
    printf("depth %s minimum %.9g, middle %.9g, maximum %.9g\n",after ? "after" : "before",*lo,*middle,*hi);
  }
  f.close(); if (!f) die("cannot write %s",depthOutput.c_str());
}

struct PixelLibrary {
  bool discard, depth, writes, early;
  bool masked() const { return discard || depth || writes; }
};
static PixelLibrary inspectLibrary(const string &name) {
  if (name == "-") return {};
  std::ifstream f(tape+"/libs/"+name+".metallib",std::ios::binary);
  if (!f) die("cannot read pixel library %s",name.c_str());
  string data; char chunk[65536];
  while (f) { job::check(); f.read(chunk,sizeof chunk); data.append(chunk,f.gcount()); }
  if (f.bad()) die("cannot read pixel library %s",name.c_str());
  auto has = [&](const char *word) { return data.find(word) != string::npos; };
  return {has("discard_fragment"),has("air.depth"),has("air.atomic") || has("air.write_texture"),has("early_fragment_tests")};
}

// Restore settings that were still at their defaults on the first draw.
static map<char,const Op *> initialState(const char *calls) {
  static Op defaults[128];
  defaults['s'].a[2] = pass.w; defaults['s'].a[3] = pass.h;
  defaults['v'].v[2] = pass.w; defaults['v'].v[3] = pass.h; defaults['v'].v[5] = 1;
  defaults['e'].v[1] = 1;
  map<char,const Op *> state;
  for (const Op &o : ops) if (strchr(calls,o.call)) {
    Op &d = defaults[(unsigned)o.call]; d.call = o.call; state[o.call] = &d;
  }
  return state;
}

// Both groups move forward through the tape, each with its own initially empty
// tables. Across a gap keep the table writes and bindings, and the last setter
// of each kind. Draws in a continuous run use the original commands unchanged.
static vector<Section> groups[2];
static void groupDraws(const vector<bool> &masked) {
  for (int g=0; g<2; ++g) {
    size_t from = 0;
    map<char,const Op *> last;
    if (g) last = initialState("vscfdFbBSeV");
    for (size_t i=0; i<draws.size();) {
      if (masked[i] != g) { ++i; continue; }
      size_t j = i+1;
      while (j<draws.size() && masked[j] == g) ++j;
      Section s{i,draws[i].op,draws[j-1].op+1,{}};
      for (size_t k=from; k<s.begin; ++k) {
        const Op &o = ops[k];
        if (strchr("axyt",o.call)) s.state.push_back(&o);
        else if (!o.draw) last[o.call] = &o;
      }
      for (auto &[key,o] : last) s.state.push_back(o);
      last.clear(); from = s.end; i = j;
      groups[g].push_back(std::move(s));
    }
  }
}

static DepthRound depthRound;
static Section recordedRound;
static const char *skipDepth(const Depth *d, const Pipe &p, PixelLibrary lib) {
  if (!pass.desc.depthAttachment.texture) return "no depth target";
  if (!d || !d->state || !d->write) return "no depth writes";
  if (d->compare != MTLCompareFunctionLess && d->compare != MTLCompareFunctionLessEqual &&
      d->compare != MTLCompareFunctionGreater && d->compare != MTLCompareFunctionGreaterEqual) return "other depth test";
  for (const Face &f : d->faces) if (f.used && f.write && (f.fail != MTLStencilOperationKeep ||
      f.depth != MTLStencilOperationKeep || f.pass != MTLStencilOperationKeep)) return "stencil writes";
  if (p.coverage == MTL4AlphaToCoverageStateEnabled) return "alpha to coverage";
  for (const Blend &b : p.colors) if (b.fmt && b.on) {
    // Blending that simply replaces the destination acts like an ordinary write.
    auto replace = [](u32 src, u32 dst, u32 op) {
      return src == MTLBlendFactorOne && dst == MTLBlendFactorZero && op == MTLBlendOperationAdd;
    };
    if ((b.mask & (MTLColorWriteMaskRed | MTLColorWriteMaskGreen | MTLColorWriteMaskBlue)) && !replace(b.src,b.dst,b.op))
      return "colour blending";
    if ((b.mask & MTLColorWriteMaskAlpha) && !replace(b.sa,b.da,b.oa)) return "alpha blending";
  }
  if (lib.discard) return "pixel discard";
  if (lib.depth) return "pixel depth output";
  if (lib.writes && !lib.early) return "memory writes without early tests";
  return nullptr;
}

static void buildDepthRound(id<MTL4Compiler> compiler) {
  Version &v = depthRound.version;
  string failure;
  size_t built = 0;
  for (auto &[key,out] : v.pipes) {
    Pipe p = pass.pipes.at(key);
    p.colors.assign(8,Blend{});
    for (const Att &a : pass.att) if (a.k < 8) {
      p.colors[a.k].fmt = a.v.fmt;
      p.colors[a.k].mask = MTLColorWriteMaskNone;
    }
    Task t = {&p,key,&v,&out,{},{}};
    for (int i=0; i<2; ++i) if (p.lib[i] != "-") t.path[i] = tape+"/libs/"+p.lib[i]+".metallib";
    @try { compilePipe(compiler,t); } @catch (NSException *e) { t.failure = e.reason.UTF8String; }
    if (!out.state) {
      char msg[80]; snprintf(msg,sizeof msg,"Metal refused depth pipeline %llx (",key);
      failure = msg+t.failure+")"; break;
    }
    ++built;
  }
  printf("built %zu depth-only pipelines\n",built);
  if (v.pipes.empty()) failure = "no draws qualify";
  if (!failure.empty()) {
    for (const char *name : {"first","firstonly"}) if (wants(name)) refuse(name,failure.c_str());
    return;
  }
  auto initial = initialState("ZvscfdFbBSe");
  for (size_t i=0; i<draws.front().op; ++i) initial.erase(ops[i].call);
  recordedRound.end = ops.size();
  for (auto &[key,o] : initial) recordedRound.state.push_back(o);
}

static bool lessDepth;
static void planOrder() {
  map<string,PixelLibrary> libs;
  bool first = wants("first") || wants("firstonly");
  map<string,size_t> skipped;
  vector<bool> masked;
  const Depth *depth = nullptr;
  const char *why = pass.desc.depthAttachment.texture ? nullptr : "the pass has no depth target";
  size_t count = 0, changes = 0;
  const char *warning = nullptr;
  bool greaterDepth = false;
  for (const Op &o : ops) {
    if (o.call == 'w') why = "the pass contains a barrier";
    if (o.call == 'Z') depth = pass.depths.count(o.a[0]) ? &pass.depths.at(o.a[0]) : nullptr;
    if (!o.draw) continue;
    u64 key = draws[masked.size()].pipe;
    bool mask = true;
    const char *skip = "unknown pipeline";
    if (pass.pipes.count(key)) {
      const Pipe &p = pass.pipes.at(key); const string &name = p.lib[2];
      if (!libs.count(name)) libs[name] = inspectLibrary(name);
      mask = libs.at(name).masked() || p.coverage == MTL4AlphaToCoverageStateEnabled;
      if (first) skip = skipDepth(depth,p,libs.at(name));
      for (const Blend &b : p.colors) if (b.fmt && b.on) why = "a draw uses blending";
    } else why = "a draw has no known pipeline";
    if (first) {
      depthRound.draw.push_back(!skip);
      if (skip) ++skipped[skip]; else depthRound.version.pipes.try_emplace(key);
    }
    if (!masked.empty() && masked.back() != mask) ++changes;
    masked.push_back(mask); count += mask;
    if (!depth || !depth->state || !depth->write) why = "a draw lacks a depth state with writes";
    if (!depth) continue;
    if (depth->faces[0].used || depth->faces[1].used) why = "a draw uses stencil";
    u32 f = depth->compare;
    lessDepth |= f == MTLCompareFunctionLess || f == MTLCompareFunctionLessEqual;
    greaterDepth |= f == MTLCompareFunctionGreater || f == MTLCompareFunctionGreaterEqual;
    if (f == MTLCompareFunctionLess || f == MTLCompareFunctionGreater)
      warning = f == MTLCompareFunctionLess ? "less" : "greater";
    else if (f != MTLCompareFunctionLessEqual && f != MTLCompareFunctionGreaterEqual) {
      why = "a draw uses a depth test other than less or greater with or without equality";
      if (f == MTLCompareFunctionEqual || f == MTLCompareFunctionNotEqual)
        warning = f == MTLCompareFunctionEqual ? "equal" : "not equal";
    }
  }
  printf("%zu plain draws, %zu masked draws, %zu changes between groups\n",draws.size()-count,count,changes);
  if (first) {
    printf("%zu of %zu draws qualify for depth first\n",(size_t)std::count(depthRound.draw.begin(),depthRound.draw.end(),true),draws.size());
    for (auto &[reason,n] : skipped) printf("  skipped %zu draws for %s\n",n,reason.c_str());
  }
  if (wants("plain")) {
    if (why) refuse("plain",why);
    else if (changes > 1 || (changes && masked.front())) groupDraws(masked);
  }
  if (wants("later")) {
    if (lessDepth == greaterDepth) die("later needs one depth direction across the draws");
    printf("later uses %s depth, EPS %g\n",lessDepth ? "less (smaller is nearer)" : "greater (larger is nearer)",epsilon);
  }
  if (wants("final") || wants("later")) {
    if (wants("final") && warning) printf("final may lose pixels because a draw uses the '%s' depth test\n",warning);
    finalPass = [pass.desc copy]; finalPass.depthAttachment.loadAction = MTLLoadActionLoad;
  }
}

// Count a pixel once even if depth and several colours changed. Compare against
// the later step alone, since the original input can also win the depth test.
static void countPixels(const vector<Grid> &grids, const vector<int> &targets) {
  const uchar *old = bytes(before), *ref = bytes(reference);
  uchar *dst = nullptr;
  if (!laterDepth.empty()) {
    const Out &o = depthImages.front();
    mixedDepth = shared(o.p.n); dst = (uchar *)mixedDepth.contents;
    memcpy(dst,(S.px.count(o.k) ? old : ref)+o.at,o.p.n);
  }
  for (uint layer=0; layer<grids.size(); ++layer) {
    const Grid &g = grids[layer]; DepthPlane depth(layer);
    for (uint y=0; y<g.height; ++y) for (uint x=0; x<g.width; ++x) {
      size_t j = depth.start+y*depth.width+x;
      float input = depth.get(j,false), end = depth.get(j,true);
      bool wrote = input != end;
      for (uint k=0; !wrote && k<g.targets && targets[k]<8; ++k) {
        Plane p = g.image[k]; u64 at = p.ref+offset(p,x,y);
        wrote = memcmp(old+at,ref+at,p.unit) != 0;
      }
      stepPixels += wrote;
      if (!dst) continue;
      float z = laterDepth[(size_t)y*g.width+x];
      if (!std::isfinite(z)) die("non-finite depth in %s",depthInput.c_str());
      z = lessDepth ? std::min(1.f,float(z*(1+epsilon))) : float(z*(1-epsilon));
      if (depth.small) z = std::round(std::clamp(z,0.f,1.f)*65535)/65535.f;
      hiddenPixels += wrote && (lessDepth ? z < end : z > end);
      float near = lessDepth ? std::min(input,z) : std::max(input,z);
      if (depth.small) ((uint16_t *)dst)[j] = (uint16_t)std::lround(near*65535);
      else ((float *)dst)[j] = near;
    }
  }
}

// Count every pixel once, even if several of its bytes changed. Include all layers.
static vector<std::pair<u64,int>> pixelChanges(const vector<Grid> &grids, const uchar *got, const uchar *ref) {
  vector<std::pair<u64,int>> changes(grids.front().targets);
  for (const Grid &g : grids) for (uint j=0; j<g.targets; ++j) {
    Plane p = g.image[j]; auto &[count,worst] = changes[j];
    for (uint y=0; y<g.height; ++y) {
      const uchar *a = got+p.at+y*p.row, *b = ref+p.ref+y*p.row;
      if (!memcmp(a,b,g.width*p.unit)) continue;
      for (uint x=0; x<g.width; ++x, a+=p.unit, b+=p.unit) if (memcmp(a,b,p.unit)) {
        ++count;
        for (uint i=0; i<p.unit; ++i) worst = std::max(worst,std::abs(a[i]-b[i]));
      }
    }
  }
  return changes;
}
