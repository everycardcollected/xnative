// One encoder from xn_draw_tape.inc. The two tapes have the same memory, tables and pictures.
#define main raytape_main
#include "../raytape/raytape.mm"
#undef main
#include <charconv>
#include <dirent.h>
#include <fstream>
#include <sstream>
#include <spawn.h>
#include <signal.h>
#include <execinfo.h>
#include <sys/time.h>
#include <sys/wait.h>
#include "tiles.h"
#include "noise.h"
using std::string;
using std::vector;
using std::map;
using std::set;

static string tape, drawsFile;
struct Messages { u64 total = 0, distinct = 0; string example; };
static map<string,Messages> messages;
static void gap(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void gap(const char *fmt, ...) {
  ++g_bad; auto &m = messages[fmt]; if (++m.total > 7) return;
  char line[1024]; va_list a; va_start(a, fmt); vsnprintf(line,sizeof line,fmt,a); va_end(a);
  if (m.total == 1) m.example = line;
  fprintf(stderr,"gap: %s\n",line);
}
static void unknown(const char *what, u64 number) {
  static set<std::pair<string,u64>> said;
  ++g_bad; auto &m = messages[what]; ++m.total;
  if (said.emplace(what,number).second && ++m.distinct <= 7) fprintf(stderr,"gap: unknown %s %llx\n",what,number);
}
static void gapSummary() {
  for (auto &[kind,m] : messages) {
    if (m.distinct && m.total > std::min<u64>(7,m.distinct))
      fprintf(stderr,"%llu unknown %s references, %llu distinct numbers\n",m.total,kind.c_str(),m.distinct);
    if (!m.distinct && m.total > 7) fprintf(stderr,"%llu gaps like '%s'\n",m.total,m.example.c_str());
  }
}
static void ignoreMissing(const char *, u64) {}
static const char *reason(NSError *err) { return err ? err.localizedDescription.UTF8String : "Metal returned nil"; }

// Read a whole line at a time. A short call must never borrow an argument from the next call.
struct Line {
  std::istringstream in;
  explicit Line(const string &s) : in(s) {}
  string word() { string w; if (!(in >> w)) throw "missing field"; return w; }
  void need(const char *s) { if (word() != s) throw "wrong field name"; }
  void end() { string w; if (in >> w) throw "extra field"; }
  template<class T> T number(int base = 10) {
    string w = word(); T v; auto p = std::from_chars(w.data(), w.data()+w.size(), v, base);
    if (p.ec != std::errc() || p.ptr != w.data()+w.size()) throw "bad number"; return v;
  }
  u32 dec() { return number<u32>(); }
  u64 hex() { return number<u64>(16); }
  double real() { string w = word(); char *p; double d = strtod(w.c_str(), &p); if (*p) throw "bad float"; return d; }
  MTLSize group() { u32 x = dec(), y = dec(), z = dec(); return MTLSizeMake(x,y,z); }
};
static string library(string s) {
  if (s.size() != 16 || s.find_first_not_of("0123456789abcdefABCDEF") != string::npos) throw "bad library name";
  for (char &c : s) c = (char)tolower(c); return s;
}
struct Blend { u32 fmt, on, src, dst, op, sa, da, oa, mask; };
struct Pipe {
  bool mesh; string lib[3]; MTLSize group; u32 samples, topology, mapping, coverage, one, indirect;
  vector<Blend> colors;
  const char *stage(int i) const { return i == 0 ? "os" : i == 2 ? "ps" : mesh ? "ms" : "vs"; }
};
struct Face { u32 used, compare, fail, depth, pass, read, write; };
struct Depth { u32 compare, write; Face faces[2]; id<MTLDepthStencilState> state; };
struct Att { u32 k; View v; u32 level, slice, plane, load, store; double clear[4]; };
struct Pass {
  u32 w, h, layers, samples, tw, th; u64 vis; u32 kind;
  vector<Att> att; map<u64,Pipe> pipes; map<u64,Depth> depths;
  MTL4RenderPassDescriptor *desc;
};
static Pass pass;
struct Note { u64 key, geom, pixel; u32 slots[2], msc[2]; };
struct Op {
  char call, draw; bool live; u32 line; u64 a[9]; double v[6];
  MTLSize grid, object, mesh;
};
struct Draw { size_t op; u64 pipe; Note note; double work = -1; };
static vector<Op> ops; static vector<Draw> draws;
static map<u64,u64> meshConstants;   // optional on h, see recorder-wishes.md
static Note readNote(Line &l) {
  Note n = {}; n.key = l.hex(); n.geom = l.hex(); n.pixel = l.hex();
  l.need("slots"); for (auto &k : n.slots) k = l.dec();
  l.need("msc"); for (auto &k : n.msc) k = l.dec();
  l.need("pack"); l.dec(); l.dec(); return n;
}
static Pipe readPipe(Line &l, const string &kind) {
  if (kind != "mesh" && kind != "vertex") throw "unknown type of pipeline";
  Pipe p = {}; p.mesh = kind == "mesh";
  for (string &s : p.lib) { s = l.word(); if (s != "-") s = library(s); }
  if (p.lib[1] == "-" || (!p.mesh && p.lib[0] != "-")) throw "wrong stages";
  l.need("group"); p.group = l.group(); l.need("samples"); p.samples = l.dec(); l.need("topology"); p.topology = l.dec();
  l.need("mapping"); p.mapping = l.dec(); l.need("alpha"); p.coverage = l.dec(); p.one = l.dec(); l.need("indirect"); p.indirect = l.dec();
  l.need("targets"); u32 n = l.dec(); if (n > 8) throw "too many targets";
  while (n--) p.colors.push_back({l.dec(),l.dec(),l.dec(),l.dec(),l.dec(),l.dec(),l.dec(),l.dec(),l.dec()});
  return p;
}
static void readPass() {
  std::ifstream f(drawsFile); if (!f) die("no %s", drawsFile.c_str());
  u64 pipe = 0, addr[5][8] = {}; int vertex = -1, mesh = -1, fragment = -1; Note note = {}; bool noted = false, ended = false;
  map<u64,Job> tops; map<u64,size_t> slots; set<u64> usedTops, envs, depths, pipes; set<u32> attachments;
  auto job = [](Job j) { j.i = (u32)J.size(); J.push_back(j); return J.size()-1; };
  // n can precede a change of pipeline, no draw, or several draws. Look at the tables at the draw itself.
  auto bind = [&](int stage) {
    int t = stage ? fragment : pass.pipes.at(pipe).mesh ? mesh : vertex;
    if (note.msc[stage]) {
      if (t != (stage ? 3 : 4)) throw "wrong table for a converted stage";
      auto h = tops.find(addr[t][2]); if (h == tops.end()) throw "missing h for this top table";
      const Job &j = h->second; if (!j.res || !j.samp || addr[t][0] != j.res || addr[t][1] != j.samp) throw "heaps disagree with h";
      if (usedTops.insert(j.top).second) job(j);
    } else {
      if (t != stage || !addr[t][0]) throw "missing environment";
      if (envs.insert(addr[t][0]).second) { Job j; j.env = addr[t][0]; job(j); }
      if (u32 n = note.slots[stage]) {
        u64 a = addr[t][1]; if (!a) throw "missing slots";
        if (!slots.count(a)) { Job j; j.slots = a; slots[a] = job(j); }
        Job &j = J[slots.at(a)]; j.nslots = std::max(j.nslots,n);
      }
    }
  };
  u32 line = 0; bool broken = false;
  for (string s; std::getline(f,s);) try {
    job::check();
    ++line; Line l(s); string tag = l.word(); Op o = {}; o.call = tag[0]; o.line = line;
    if (ended || (!pass.w && tag != "pass")) throw "call outside pass";
    if (tag == "pass") {
      if (pass.w) throw "second pass";
      pass.w = l.dec(); pass.h = l.dec(); pass.layers = l.dec(); pass.samples = l.dec(); pass.tw = l.dec(); pass.th = l.dec();
      if (!pass.w || !pass.h) throw "empty pass";
    } else if (tag == "att") {
      Att a = {}; a.k = l.dec(); if (a.k > 9 || !attachments.insert(a.k).second) throw "bad attachment";
      View &v = a.v; v.root = l.hex(); v.fmt = l.dec(); v.type = l.dec(); v.l0 = l.dec(); v.ln = l.dec(); v.s0 = l.dec(); v.sn = l.dec();
      if (v.type == MTLTextureTypeCube || v.type == MTLTextureTypeCubeArray) v.sn *= 6;
      a.level = l.dec(); a.slice = l.dec(); a.plane = l.dec(); a.load = l.dec(); a.store = l.dec();
      for (double &c : a.clear) c = l.real(); pass.att.push_back(a);
    } else if (tag == "vis") {
      if (pass.vis || !(pass.vis = l.hex())) throw "bad visibility buffer"; pass.kind = l.dec();
    } else if (tag == "pipe") {
      u64 k = l.hex(); string kind = l.word(); if (!k || !pipes.insert(k).second) throw "bad pipeline number";
      if (kind == "?") gap("line %u, unknown pipeline %llx",line,k); else pass.pipes[k] = readPipe(l,kind);
    } else if (tag == "depth") {
      u64 k = l.hex(); if (!k || !depths.insert(k).second) throw "bad depth state number";
      if ((l.in >> std::ws).peek() == '?') { l.need("?"); gap("line %u, unknown depth state %llx",line,k); }
      else {
        Depth &d = pass.depths[k]; d.compare = l.dec(); d.write = l.dec();
        for (Face &a : d.faces) a = {l.dec(),l.dec(),l.dec(),l.dec(),l.dec(),l.dec(),l.dec()};
      }
    } else if (tag == "h") {
      Job j; j.res = l.hex(); j.samp = l.hex(); j.top = l.hex(); j.nres = l.dec(); j.nsamp = l.dec(); j.global = l.dec();
      if (!(l.in >> std::ws).eof()) { l.need("meshcb"); meshConstants[j.top] = l.hex(); }
      if (j.top) {
        auto [it,fresh] = tops.emplace(j.top,j); const Job &b = it->second;
        if (!fresh && (j.res != b.res || j.samp != b.samp || j.nres != b.nres || j.nsamp != b.nsamp || j.global != b.global)) throw "top table changed";
      }
    } else if (tag == "n") {
      note = readNote(l); noted = true;
    } else if (tag == "end") ended = true;
    else {
      auto a = o.a;
      auto ints = [&](int n) { for (int i=0; i<n; i++) a[i] = l.number<u64>(); };
      auto reals = [&](int n) { for (int i=0; i<n; i++) o.v[i] = l.real(); };
      if (tag.size() == 2 && tag[0] == 'D') {
        switch (o.draw = tag[1]) {
          case 'm': case 't': case 'i':
            if (o.draw == 'i') a[0] = l.hex(); else o.grid = l.group(); o.object = l.group(); o.mesh = l.group(); break;
          case 'p': ints(5); break;
          case 'q': ints(1); a[1] = l.hex(); break;
          case 'x': ints(3); a[3] = l.hex(); a[4] = l.number<u64>(); a[5] = l.number<u64>(); a[6] = (u64)l.number<int64_t>(); a[7] = l.number<u64>(); break;
          case 'y': ints(2); a[2] = l.hex(); a[3] = l.number<u64>(); a[4] = l.hex(); break;
          default: throw "unknown draw";
        }
        if (!noted || !pipe) throw "draw without n or pipeline";
        if (auto p = pass.pipes.find(pipe); p != pass.pipes.end()) {
          if (p->second.mesh != (strchr("mti",o.draw) != nullptr)) throw "wrong pipeline for draw";
          bind(0); if (p->second.lib[2] != "-") bind(1);
        }
        draws.push_back({ops.size(),pipe,note});
      } else if (tag.size() == 1) switch (o.call) {
        case 'a': case 'x': case 'y':
          ints(2); a[2] = l.hex(); if (a[0] >= 5 || a[1] >= (o.call == 'x' ? 5 : o.call == 'y' ? 16 : 8)) throw "table index out of range";
          if (o.call == 'a') addr[a[0]][a[1]] = a[2]; break;
        case 't': ints(2); if (a[0] >= 5) throw "bad table";
          if (a[1] & MTLRenderStageVertex) vertex = (int)a[0];
          if (a[1] & MTLRenderStageMesh) mesh = (int)a[0];
          if (a[1] & MTLRenderStageFragment) fragment = (int)a[0]; break;
        case 'P': pipe = a[0] = l.hex(); if (!pipes.count(pipe)) throw "undefined pipeline"; break;
        case 'Z': a[0] = l.hex(); if (a[0] && !depths.count(a[0])) throw "undefined depth state"; break;
        case 'w': ints(3); break;
        case 'v': reals(6); break;
        case 's': ints(4); break;
        case 'c': case 'f': case 'd': case 'F': ints(1); break;
        case 'b': reals(3); break;
        case 'B': reals(4); break;
        case 'e': reals(2); break;
        case 'S': case 'V': ints(2); break;
        default: throw "unknown call";
      } else throw "unknown call";
      ops.push_back(o);
    }
    l.end();
  } catch (const char *why) { gap("line %u, %s: %s",line,why,s.c_str()); broken = true; }
  if (!ended || f.bad()) { gap("missing end in %s",drawsFile.c_str()); broken = true; }
  if (broken) die("cannot encode the pass safely");
}

// ---- versions and pipelines
struct Variant { id<MTLRenderPipelineState> state; MTLSize group; };
struct Version {
  string name; bool geometry = false;
  map<string,string> swaps; map<u64,MTLSize> groups; map<u64,Variant> pipes;
  explicit Version(string n) : name(n) {}
};
static vector<Version> versions;
static void readSwap(Version &v, const string &path) {
  std::ifstream f(path); if (!f) die("no list %s",path.c_str());
  u32 line = 0;
  for (string s; std::getline(f,s);) try {
    job::check();
    ++line; Line l(s); string what; if (!(l.in >> what) || what[0] == '#') continue;
    if (what == "group") {
      u64 k = l.hex(); MTLSize g = l.group(); l.end();
      if (!pass.pipes.count(k) || !pass.pipes.at(k).mesh) throw "no such mesh pipeline";
      if (!g.width || !g.height || !g.depth || !v.groups.emplace(k,g).second) throw "bad or repeated group";
    } else {
      if (what != "os" && what != "ms" && what != "vs" && what != "ps") throw "unknown stage";
      string key = what + library(l.word()), file; std::getline(l.in >> std::ws,file);
      if (file.empty() || !v.swaps.emplace(key,file).second) throw "missing file or repeated swap";
    }
  } catch (const char *why) { die("%s line %u: %s",path.c_str(),line,why); }
  if (f.bad()) die("cannot read %s",path.c_str());
}
struct Task {
  const Pipe *p; u64 key; Version *version; Variant *out;
  string path[3], failure;
};
template<class T> static void settings(T *d, const Pipe &p) {
  d.rasterSampleCount = p.samples; d.colorAttachmentMappingState = (MTL4LogicalToPhysicalColorAttachmentMappingState)p.mapping;
  d.alphaToCoverageState = (MTL4AlphaToCoverageState)p.coverage; d.alphaToOneState = (MTL4AlphaToOneState)p.one;
  d.supportIndirectCommandBuffers = p.indirect ? MTL4IndirectCommandBufferSupportStateEnabled : MTL4IndirectCommandBufferSupportStateDisabled;
  for (size_t i = 0; i < p.colors.size(); ++i) {
    const Blend &b = p.colors[i]; if (!b.fmt) continue;
    MTL4RenderPipelineColorAttachmentDescriptor *t = d.colorAttachments[i];
    t.pixelFormat = (MTLPixelFormat)b.fmt; t.writeMask = (MTLColorWriteMask)b.mask;
    if (!b.on) continue;
    t.blendingState = MTL4BlendStateEnabled;
    t.sourceRGBBlendFactor = (MTLBlendFactor)b.src; t.destinationRGBBlendFactor = (MTLBlendFactor)b.dst; t.rgbBlendOperation = (MTLBlendOperation)b.op;
    t.sourceAlphaBlendFactor = (MTLBlendFactor)b.sa; t.destinationAlphaBlendFactor = (MTLBlendFactor)b.da; t.alphaBlendOperation = (MTLBlendOperation)b.oa;
  }
}
static void compilePipe(id<MTL4Compiler> compiler, Task &t) {
  NSError *err = nil; MTL4LibraryFunctionDescriptor *fn[3] = {}; const Pipe &p = *t.p;
  for (int i=0; i<3; i++) if (!t.path[i].empty()) {
    job::check();
    id<MTLLibrary> lib = [D newLibraryWithURL:[NSURL fileURLWithPath:@(t.path[i].c_str())] error:&err];
    NSString *name = lib.functionNames.firstObject;
    if (!name) { t.failure = t.path[i] + " " + (lib ? "has no functions" : reason(err)); return; }
    fn[i] = [MTL4LibraryFunctionDescriptor new]; fn[i].library = lib; fn[i].name = name;
  }
  MTL4PipelineDescriptor *desc;
  if (p.mesh) {
    MTL4MeshRenderPipelineDescriptor *d = [MTL4MeshRenderPipelineDescriptor new];
    d.meshFunctionDescriptor = fn[1]; d.objectFunctionDescriptor = fn[0]; d.fragmentFunctionDescriptor = fn[2];
    d.requiredThreadsPerMeshThreadgroup = t.out->group.width ? t.out->group : p.group; settings(d,p); desc = d;
  } else {
    MTL4RenderPipelineDescriptor *d = [MTL4RenderPipelineDescriptor new];
    d.vertexFunctionDescriptor = fn[1]; d.fragmentFunctionDescriptor = fn[2]; d.inputPrimitiveTopology = (MTLPrimitiveTopologyClass)p.topology;
    settings(d,p); desc = d;
  }
  desc.label = [NSString stringWithFormat:@"pipe %llx %s",t.key,t.version->name.c_str()];
  MTL4PipelineOptions *options = [MTL4PipelineOptions new];
  options.shaderReflection = MTL4ShaderReflectionBindingInfo; desc.options = options;
  job::check();
  t.out->state = [compiler newRenderPipelineStateWithDescriptor:desc compilerTaskOptions:nil error:&err];
  if (!t.out->state) t.failure = reason(err);
}
static id<MTL4Compiler> compiler;
static void compileTasks(vector<Task> &tasks) {
  Task *work = tasks.data();
  parallel(tasks.size(),dispatch_get_global_queue(QOS_CLASS_USER_INITIATED,0),^(size_t i) {
    @autoreleasepool { @try { compilePipe(compiler,work[i]); } @catch (NSException *e) { work[i].failure = e.reason.UTF8String; } }
  });
}
static void pipelines() {
  NSError *err = nil; compiler = [D newCompilerWithDescriptor:[MTL4CompilerDescriptor new] error:&err];
  if (!compiler) die("compiler: %s",reason(err));
  vector<Task> tasks;
  for (Version &v : versions) {
    set<string> used;
    for (auto &[k,p] : pass.pipes) {
      Task t = {&p,k,&v,&v.pipes[k],{},{}};
      bool changed = v.groups.count(k); if (changed) t.out->group = v.groups.at(k);
      for (int i=0; i<3; i++) if (p.lib[i] != "-") {
        string key = p.stage(i) + p.lib[i];
        if (v.swaps.count(key)) { used.insert(key); changed = true; t.path[i] = v.swaps.at(key); }
        else t.path[i] = tape + "/libs/" + p.lib[i] + ".metallib";
      }
      if (changed || &v == &versions[0]) tasks.push_back(t);
    }
    for (auto &s : v.swaps) if (!used.count(s.first)) gap("%s: no %s on this pass",v.name.c_str(),s.first.c_str());
  }
  compileTasks(tasks);
  bool failed = false;
  for (auto &t : tasks) if (!t.out->state) { gap("%s pipeline %llx: %s",t.version->name.c_str(),t.key,t.failure.c_str()); failed = true; }
  if (failed) die("could not build the requested pipelines");
  for (Version &v : versions) for (auto &[k,p] : v.pipes) if (!p.state) p = versions[0].pipes.at(k);
  for (auto &[k,d] : pass.depths) {
    job::check();
    MTLDepthStencilDescriptor *z = [MTLDepthStencilDescriptor new]; z.depthCompareFunction = (MTLCompareFunction)d.compare; z.depthWriteEnabled = d.write;
    for (int i=0; i<2; i++) if (const Face &b = d.faces[i]; b.used) {
      MTLStencilDescriptor *s = [MTLStencilDescriptor new]; s.stencilCompareFunction = (MTLCompareFunction)b.compare;
      s.stencilFailureOperation = (MTLStencilOperation)b.fail; s.depthFailureOperation = (MTLStencilOperation)b.depth;
      s.depthStencilPassOperation = (MTLStencilOperation)b.pass; s.readMask = b.read; s.writeMask = b.write;
      if (i) z.backFaceStencil = s; else z.frontFaceStencil = s;
    }
    d.state = [D newDepthStencilStateWithDescriptor:z]; if (!d.state) gap("no depth state %llx",k);
  }
}

static bool covered(u64 a, u64 n);
#include "reach.inc"

// A table is mutable even after t. Only the last write before a draw can supply a given argument.
// The tape describes the environment and converter buffers. Reflection also sees direct bindings
// such as the converter's vertex parameters at 4 and 5, and any direct textures and samplers.
static void liveWrites() {
  struct Writes { Op *a[8], *x[5], *y[16]; } table[5] = {};
  Writes *vertex = nullptr, *mesh = nullptr, *object = nullptr, *fragment = nullptr;
  noise::Inputs *inputs = nullptr;
  auto use = [&](Op *o) {
    if (!o) return;
    o->live = true;
    if (inputs && o->call == 'a') inputs->address(o->a[2]);
    if (inputs && o->call == 'x') inputs->texture(o->a[2]);
  };
  auto reflect = [&](Writes *t, NSArray<id<MTLBinding>> *bindings) {
    if (!t) return;
    for (id<MTLBinding> b in bindings) if (b.used) {
      NSUInteger i = b.index;
      if (b.type == MTLBindingTypeBuffer && i < 8) use(t->a[i]);
      if (b.type == MTLBindingTypeSampler && i < 16) use(t->y[i]);
      if (b.type == MTLBindingTypeTexture) {
        NSUInteger n = std::max<NSUInteger>(1,[(id<MTLTextureBinding>)b arrayLength]);
        for (NSUInteger j=0; i+j<5 && j<n; j++) use(t->x[i+j]);
      }
    }
  };
  size_t index = 0;
  for (Op &o : ops) {
    u64 *a = o.a;
    switch (o.call) {
      case 'a': table[a[0]].a[a[1]] = &o; break;
      case 'x': table[a[0]].x[a[1]] = &o; break;
      case 'y': table[a[0]].y[a[1]] = &o; break;
      case 't':
        if (a[1] & MTLRenderStageVertex) vertex = table+a[0];
        if (a[1] & MTLRenderStageMesh) mesh = table+a[0];
        if (a[1] & MTLRenderStageObject) object = table+a[0];
        if (a[1] & MTLRenderStageFragment) fragment = table+a[0];
        break;
      case 'D': {
        const Draw &d = draws.at(index++); if (!pass.pipes.count(d.pipe)) break;
        const Pipe &p = pass.pipes.at(d.pipe);
        if (!noise::inputs.empty()) { inputs = &noise::inputs[index-1]; inputs->draw(o); }
        for (int s=0; s<2; ++s) {
          if (s && p.lib[2] == "-") continue;
          Writes *t = s ? fragment : p.mesh ? mesh : vertex;
          if (!t) die("line %u: no argument table for stage %d",o.line,s);
          if (inputs) inputs->stage(d.note,s,t->a);
          use(t->a[0]);
          if (d.note.msc[s] || d.note.slots[s]) use(t->a[1]);
          if (d.note.msc[s]) use(t->a[2]);
        }
        for (auto &v : versions) {
          MTLRenderPipelineReflection *r = v.pipes.at(d.pipe).state.reflection;
          if (p.mesh) reflect(mesh,r.meshBindings); else reflect(vertex,r.vertexBindings);
          if (p.lib[0] != "-") reflect(object,r.objectBindings);
          if (p.lib[2] != "-") reflect(fragment,r.fragmentBindings);
          inputs = nullptr;  // Only the first version runs in the noise test.
        }
        break;
      }
    }
  }
}

// ---- what to restore, and which parts to compare
// X holds a whole mip of a 3D texture. Its depth planes can have different store actions.
struct Part { size_t output; u64 start, n; int target; u32 z; u64 changed = 0; };
static vector<Part> parts;
static set<TKey> comparedTextures;
static id<MTLBuffer> reference;
static Range *visibility;
static vector<u8> visBefore, visGame, visBase;
static vector<std::pair<Range *,vector<u8>>> counters;
namespace repeat {
static constexpr int batch = 8;
static double seconds, sideMs;
static vector<int> tileSizes;   // -tiles: they take turns, a batch each
static bool copyClear, chain, raw;
static string chainWait;
static u64 memory();
static void waitAll(id<MTL4CommandEncoder> e);
}
static u32 levelOf(const Att &a, const Tex &t) {
  u32 plane = t.fmt == MTLPixelFormatDepth32Float_Stencil8 ? (a.k == 8 ? 1 : 2) : 0;
  return (plane << 8) | (a.v.l0 + a.level);
}
static void outputs() {
  map<TKey,map<u32,const Att *>> targets;
  for (u64 va : gone) gap("page %llx disappeared during the pass",va);
  for (auto &[k,t] : After.tex) gap("texture %llx appeared or changed shape during the pass",k);
  for (const Att &a : pass.att) {
    const View &v = a.v;
    if (!S.tex.count(v.root)) { gap("target %u has no T line for %llx",a.k,v.root); continue; }
    Tex &t = S.tex.at(v.root);
    if (!v.ln || !v.sn || v.l0 >= t.levels || v.ln > t.levels-v.l0 || a.level >= v.ln ||
        v.s0 >= sixes(t) || v.sn > sixes(t)-v.s0 || a.slice >= v.sn) die("invalid view of target %u",a.k);
    t.usage |= MTLTextureUsageRenderTarget;
    if (repeat::raw) rawTextures.insert(v.root);
    if (v.fmt != t.fmt) t.usage |= MTLTextureUsagePixelFormatView;
    if (a.store != MTLStoreActionStore && a.store != MTLStoreActionDontCare) die("target %u needs an unrecorded store or resolve action",a.k);
    bool volume = t.type == MTLTextureType3D;
    u32 layers = std::max(pass.layers,1u), depth = (u32)sizeAt(t,v.l0+a.level).depth;
    if (a.plane >= depth || layers > (volume ? depth-a.plane : v.sn-a.slice)) die("invalid layer on target %u",a.k);
    for (u32 i=0; i<layers; i++) {
      TKey k{v.root,levelOf(a,t),v.s0 + a.slice + (volume ? 0 : i)};
      targets[k][a.plane + (volume ? i : 0)] = &a;
      if (!S.px.count(k) && (a.load == MTLLoadActionLoad || a.store != MTLStoreActionDontCare))
        gap("no X for target %u texture %llx level %u slice %u",a.k,k.t,k.level,k.slice);
    }
  }
  for (auto &[va,off] : After.mem) {
    if (!S.mem.count(va)) { gap("page %llx only appeared after the pass",va); continue; }
    parts.push_back({outs.size(),outBytes,PAGE,-1,0}); outs.push_back({true,va,{},{},outBytes}); outBytes += PAGE;
  }
  for (auto &[k,p] : After.px) if (!S.px.count(k)) gap("texture %llx level %u slice %u changed without an input",k.t,k.level,k.slice);
  for (auto &[k,p] : S.px) {
    if (!targets.count(k) && !After.px.count(k)) continue;
    auto r = S.tex.find(k.t); if (r == S.tex.end() || r->second.type == MTLTextureTypeTextureBuffer) { gap("missing texture %llx",k.t); continue; }
    if (auto x = After.px.find(k); x != After.px.end() && (p.n != x->second.n || p.row != x->second.row)) die("texture %llx changed shape",k.t);
    const u32 depth = (u32)sizeAt(r->second,k.level & 255).depth;
    const u64 img = p.n / depth;
    for (u32 z=0; z<depth; z++) {
      const Att *a = targets[k].count(z) ? targets[k].at(z) : nullptr;
      if (a ? a->store == MTLStoreActionDontCare : !After.px.count(k)) continue;
      comparedTextures.insert(k);
      parts.push_back({outs.size(),outBytes+img*z,img,a ? (int)a->k : -1,z});
    }
    // Even a discarded depth image can be loaded on the next lap.
    outs.push_back({false,0,k,p,outBytes}); outBytes += (p.n+255)&~255ull;
  }
  for (const Att &a : pass.att) if (!S.tex.count(a.v.root)) die("missing attachment");
  if (pass.vis) {
    auto v = S.range.find(pass.vis); if (v == S.range.end() || v->second.name != "rtqueries" || v->second.n % 8) die("no rtqueries at %llx",pass.vis);
    visibility = &v->second;
  }
}
static bool covered(u64 a, u64 n) {
  auto r = S.range.upper_bound(a); if (r == S.range.begin()) return false; --r;
  if (a-r->first >= r->second.n || n > r->second.n-(a-r->first)) return false;
  auto p = S.buf.upper_bound(a); if (p == S.buf.begin()) return false; --p;
  u64 end = a+n;
  for (; p != S.buf.end() && p->first <= a; ++p) {
    a = std::max(a,p->first+p->second.n); if (a >= end) return true;
  }
  return false;
}
static bool large;   // -large: a step of the full recording, about 10 GB
static u64 textureBytes(const Tex &t) {
  MTLTextureDescriptor *d = [MTLTextureDescriptor new]; d.pixelFormat = (MTLPixelFormat)t.fmt; d.textureType = (MTLTextureType)t.type;
  d.width = t.w; d.height = t.h; d.depth = t.d; d.mipmapLevelCount = t.levels; d.arrayLength = t.slices;
  d.sampleCount = t.samples; d.usage = (MTLTextureUsage)t.usage; d.storageMode = MTLStorageModePrivate; d.hazardTrackingMode = MTLHazardTrackingModeUntracked;
  return [D heapTextureSizeAndAlignWithDescriptor:d].size;
}
static void budget(bool survey) {
  // Count physical tiles as give() does. The windows share their backing pages.
  set<std::pair<int64_t,int64_t>> pages;
  for (auto &[a,o] : S.mem) {
    if (a < LO || a >= 1024*GIB || a%PAGE) die("bad page %llx",a);
    pages.emplace(o,After.mem.count(a) ? After.mem.at(a) : -2);
  }
  u64 size = pages.size()*PAGE + outBytes*3 + (256ull<<20);
  if (survey) size += outBytes + (512ull<<20);
  if (repeat::seconds) size += repeat::memory();
  for (auto &[a,r] : S.range) {
    if (!r.n || r.n > 18*GIB || a+r.n < a) die("bad range %llx",a);
    size += (r.n+16383)&~16383ull;
    if (&r == visibility) size += r.n*(survey ? 4 : 3);
    if (r.name == "dirty" || r.name == "dirtyslots" || r.name == "fault") size += r.n;
  }
  for (auto &[k,t] : S.tex) {
    if (t.type == MTLTextureTypeTextureBuffer) continue;
    if (!t.w || !t.h || !t.d || !t.levels || t.levels > 32 || !t.slices || !t.samples) die("bad texture %llx",k);
    size += textureBytes(t);
  }
  fprintf(stderr,"%.2f GiB for buffers, pictures and snapshots\n",size/(double)GIB);
  if (size > 4*GIB && !large) die("over 4 GiB: use a cut tape (-cut), or say -large. The display hung twice behind replays of 10 GiB");
  if (size > 17*GIB) die("too large to leave room for Metal and the index under 20 GB");
}
static void buffers() {
  vector<std::pair<u64,Piece>> list;
  for (auto &[a,r] : S.range) r.b = shared(r.n);
  for (auto &[a,b] : S.buf) {
    auto r = S.range.upper_bound(a); if (r == S.range.begin()) { gap("C without B at %llx",a); continue; } --r;
    if (!b.n || a-r->first >= r->second.n || b.n > r->second.n-(a-r->first)) { gap("C outside B at %llx",a); continue; }
    list.emplace_back(a,b);
  }
  auto b = list.data();
  parallel(list.size(),dispatch_get_global_queue(QOS_CLASS_USER_INITIATED,0),^(size_t i) {
    pull(mut(b[i].first),b[i].second.n,b[i].second.off);
  });
  bool window = false;
  for (auto &[a,r] : S.range) {
    if (r.name == "window") { if (!covered(a,sizeof oldw)) die("incomplete window table"); memcpy(oldw,r.b.contents,sizeof oldw); window = true; }
    if (r.name == "dirty" || r.name == "dirtyslots" || r.name == "fault") {
      const u8 *p = (const u8 *)r.b.contents; counters.emplace_back(&r,vector<u8>(p,p+r.n));
    }
  }
  if (!window && !S.mem.empty()) die("missing window table");
  if (visibility) {
    if (!covered(pass.vis,visibility->n)) die("incomplete visibility counts");
    const u8 *p = peek(pass.vis); visBefore.assign(p,p+visibility->n); visGame = visBefore;
    for (auto &[a,c] : After.buf) if (a >= pass.vis && a-pass.vis < visibility->n) {
      if (c.n > visibility->n-(a-pass.vis)) die("visibility counts exceed buffer");
      pull(visGame.data()+(a-pass.vis),c.n,c.off);
    }
  }
  stage("load-map");
  if (!S.mem.empty()) mapMemory();
  table = shared(sizeof neww); memcpy(table.contents,neww,sizeof neww);
}
static void pageLoad(vector<Load> &l, u64 va) {
  u64 number = tile.at(va);
  l.push_back({PAGE,S.mem.at(va),^(id<MTL4ComputeCommandEncoder> e,id<MTLBuffer> b,u64 f) {
    toPage(e,number,b,f);
  }});
}
static void textureLoad(vector<Load> &l, TKey k, TPiece p) {
  l.push_back({p.n,p.off,^(id<MTL4ComputeCommandEncoder> e,id<MTLBuffer> b,u64 f) { toTex(e,k,p,b,f); }});
}
static void contents();
// -rehearse N: loads about N GiB of the step, draws nothing and gives it all back. For trying the ending with little before much.
static int rehearsal(int gib) {
  u64 room = (u64)gib*GIB/2, n = 0;
  std::erase_if(S.mem,[&](const auto &) { return (n += PAGE) > room; });
  n = 0; std::erase_if(S.tex,[&](const auto &t) {
    if (t.second.type == MTLTextureTypeTextureBuffer) return true;
    return (n += textureBytes(t.second)) > room;
  });
  beginLoading(); stage("load-buffers"); buffers(); contents(); endLoading(); runningStage();
  replayLock.step("rehearsal-size");
  printf("COMPLETE, rehearsal: %llu MiB held, %zu pages, %zu textures\n",(u64)D.currentAllocatedSize>>20,S.mem.size(),S.tex.size());
  return 0;
}
static void contents() {
  // There is no backing buffer on the tape for these views. A live reference will fail idOf.
  std::erase_if(S.tex,[](const auto &r) { return r.second.type == MTLTextureTypeTextureBuffer; });
  stage("load-make-textures"); buildTextures(); stage("load-residency"); commitSet(); [R requestResidency]; resident = true; stage("load-contents");
  vector<Load> l;
  for (u64 p : first) pageLoad(l,p);
  for (auto &[k,p] : S.px) {
    if (!S.tex.count(k.t) || !S.tex.at(k.t).t) continue;
    const Tex &t = S.tex.at(k.t);
    const u32 plane = k.level >> 8, l0 = k.level & 255;
    const bool both = t.fmt == MTLPixelFormatDepth32Float_Stencil8;
    if (!p.n || !p.row || p.n > 256ull<<20 || t.samples != 1 || !fits(k,p,t) || (both ? plane < 1 || plane > 2 : plane != 0))
      die("invalid X for %llx",k.t);
    MTLSize z = sizeAt(t,l0);
    const u32 unit = plane == 2 || t.fmt == 253 || t.fmt == 261 ? 1 : t.fmt == 250 ? 2 : 4;
    if (t.fmt >= 250 && (p.row != z.width*unit || p.n != p.row*z.height*z.depth)) die("bad depth or stencil size for %llx",k.t);
    textureLoad(l,k,p);
  }
  load(l); stage("load-views",loadSplit()); buildViews();
}
static void gameSnapshot() {
  parallel(outs.size(),dispatch_get_global_queue(QOS_CLASS_USER_INITIATED,0),^(size_t i) {
    const Out &o = outs[i];
    int64_t off = o.mem ? After.mem.at(o.va) : After.px.count(o.k) ? After.px.at(o.k).off : o.p.off;
    pull((u8 *)record_.contents+o.at,o.mem ? PAGE : o.p.n,off);
  });
}
static void snapshots() {
  before = shared(outBytes); record_ = shared(outBytes); reference = shared(outBytes); commitSet();
  go(^(id<MTL4ComputeCommandEncoder> e) { takeOut(e,before); });
  gameSnapshot();
}

// ---- addresses that the draw calls and the shaders use
static set<u64> indirectTiles;
static set<u64> usedBuffers;
static void keepBuffer(u64 a) {
  auto r = S.range.upper_bound(a); if (r == S.range.begin()) return; --r;
  if (a-r->first < r->second.n) usedBuffers.insert(r->first);
}
static set<u64> missingPixels;
static bool hasPixels(const View &v) {
  const Tex &t = S.tex.at(v.root);
  u32 plane = t.fmt != MTLPixelFormatDepth32Float_Stencil8 ? 0 : v.fmt == MTLPixelFormatX32_Stencil8 ? 2 : 1;
  for (u32 l=0; l<v.ln; l++) for (u32 s=0; s<v.sn; s++)
    if (!S.px.count({v.root,(plane<<8) | (v.l0+l),v.s0+s})) return false;
  return true;
}
static void needPixels(u64 id) {
  if (missingPixels.erase(id)) unknown("pixels for texture view",id);
}
static u64 oldEntries;
static void commonMiss(const char *what, u64 a) {
  if (!strcmp(what,"heap") || !strcmp(what,"texture") || !strcmp(what,"sampler")) ++oldEntries;
  else if (strcmp(what,"slots of buffers")) unknown(what,a);
}

// Inspect the recorded numbers before raytape replaces them. A global binding names the
// entire heap, but words 107 and 108 select the two ranges private to this stage.
static void checkBindings() {
  set<u64> rows;
  u64 known = 0;
  for (const Job &j : J) {
    if (j.env) {
      const GpuEnv &e = *(const GpuEnv *)peek(j.env);
      for (u64 a : {e.user,e.views,e.samplers,e.window,e.fault,e.reserved}) keepBuffer(a);
      if (e.window && !covered(e.window,sizeof oldw)) unknown("environment window",e.window);
    }
    if (const Slot *slots = slotsOf(j)) for (u32 i=0; i<j.nslots; ++i) {
      const Slot &s = slots[i];
      if (!(s.flags & 1) || (s.flags & 2)) continue;
      for (u64 a : {s.a,s.b}) if (a) {
        if (s.kind() == 2) { needPixels(a); if (!ids.count(a)) { unknown("slot texture",a); ++known; } }
        else if (s.kind() == 3) { if (!sampIds.count(a)) { unknown("slot sampler",a); ++known; } }
        else { keepBuffer(a); moved(a,"slot buffer"); }
      }
    }
    if (!j.top) continue;
    auto top = (const u64 *)peek(j.top);
    for (int i=0; i<8; ++i) keepBuffer(top[i]);
    u64 res = j.res, samp = j.samp;
    if (j.global) {
      if (!covered(top[0],109*4)) { gap("missing constants for top table %llx",j.top); continue; }
      const auto *uw = (const u32 *)peek(top[0]);
      res += (u64)uw[107]*24; samp += (u64)uw[108]*24;
    }
    auto check = [&](u64 base, u64 at, u32 count, bool sampler) {
      if (!count) return;
      if (at < base || !covered(at,(u64)count*24) || (j.global && (S.range.find(base) == S.range.end() ||
          (at-base)+(u64)count*24 > S.range.at(base).n))) { gap("missing heap range %llx at top %llx",at,j.top); return; }
      const Heap3 *h = (const Heap3 *)peek(at);
      for (u32 i=0; i<count; i++) if (rows.insert(at+24ull*i).second) {
        if (!sampler) { keepBuffer(h[i].va); needPixels(h[i].num); }
        if (!j.global) continue;   // bindJobs checks local entries itself
        const u64 was = g_bad;
        if (sampler) sampOf(h[i].va);
        else { moved(h[i].va,"bound heap address"); idOf(h[i].num); }
        known += g_bad-was;
      }
    };
    check(j.res,res,j.nres,false); check(j.samp,samp,j.nsamp,true);
  }
  bindJobs();
  // buildTables walks every common row, including the ones checked above.
  missing = commonMiss; buildTables(); missing = unknown;
  oldEntries -= std::min(oldEntries,known);
  if (oldEntries || !missingPixels.empty())
    fprintf(stderr,"%llu old entries in the heaps point to memory that is gone; no shader says whether it reads them (%zu other views lack pixels)\n",oldEntries,missingPixels.size());
}
static map<u64,double> workload;
static bool arguments(u64 at, u32 n, u32 *words) {
  // The counts can straddle pages. Keep both tiles out of the cut search.
  for (auto &[g,w] : win) if (at >= w.gpuAddress && at-w.gpuAddress < w.length) {
    u64 a = (u64)g*GIB + (at-w.gpuAddress);
    for (u32 k=0; k<n; ) {
      u64 va = a&~(PAGE-1), off = a-va, len = std::min<u64>(n-k,PAGE-off);
      if (!tile.count(va)) return false;
      indirectTiles.insert(tile.at(va)); int64_t p = S.mem.at(va);
      pull((u8 *)words+k,len,p < 0 ? -1 : p+off); a += len; k += len;
    }
    return true;
  }
  for (auto &[a,r] : S.range) if (at >= r.b.gpuAddress && at-r.b.gpuAddress < r.n) {
    u64 src = a + (at-r.b.gpuAddress); if (!covered(src,n)) return false;
    memcpy(words,peek(src),n); return true;
  }
  return false;
}
static void relocate() {
  for (auto &[n,v] : S.view) if (ids.count(n) && !hasPixels(v)) missingPixels.insert(n);
  map<u64,const Job *> tops; const u64 errors = g_bad;
  for (const Job &j : J) {
    if (j.env && !covered(j.env,sizeof(GpuEnv))) gap("env %llx is missing",j.env);
    if (j.slots && !covered(j.slots,(u64)j.nslots*sizeof(Slot))) gap("slots %llx are missing",j.slots);
    if (!j.top) continue;
    if (!covered(j.top,64) || !covered(j.res,j.global ? 1 : (u64)j.nres*24) || !covered(j.samp,j.global ? 1 : (u64)j.nsamp*24)) gap("incomplete binding at %llx",j.top);
    tops[j.top] = &j;
  }
  if (g_bad != errors) die("cannot relocate incomplete tables");
  liveWrites();
  u64 top = 0, env = 0; set<u64> fixed;
  size_t i = 0;
  for (Op &o : ops) {
    auto a = o.a;
    if (o.call == 'a' || o.call == 'x' || o.call == 'y') {
      missing = o.live ? unknown : ignoreMissing;
      if (o.call == 'a') {
        if (a[0] == 4 && a[1] == 2) top = a[2];
        if (!a[0] && !a[1]) env = a[2];
        if (o.live) keepBuffer(a[2]);
        a[2] = moved(a[2],"argument table");
      } else if (o.call == 'x') { if (o.live) needPixels(a[2]); a[2] = idOf(a[2]); }
      else a[2] = sampOf(a[2]);
      missing = unknown;
    }
    else if (o.call == 'V' && a[0] && (!visibility || a[1]%8 || a[1] >= visibility->n)) die("line %u: bad visibility offset",o.line);
    if (!o.draw) continue;
    Draw &d = draws.at(i++); if (!pass.pipes.count(d.pipe)) continue;
    int ix = o.draw == 'x' ? 3 : o.draw == 'y' ? 2 : -1;
    int arg = o.draw == 'i' ? 0 : o.draw == 'q' ? 1 : o.draw == 'y' ? 4 : -1;
    if (ix >= 0) keepBuffer(a[ix]);
    if (arg >= 0) keepBuffer(a[arg]);
    if (ix >= 0 && !(a[ix] = moved(a[ix],"index buffer"))) die("line %u: missing index buffer",o.line);
    // render_draws uses the dispatch words for the indirect pointer of expanded indexed primitives.
    if (!d.note.msc[0] && fixed.insert(env).second) {
      GpuEnv *g = (GpuEnv *)mut(env);
      if (g->reserved && (g->group_base[0]&3)) {
        u64 p; memcpy(&p,g->dispatch,8); keepBuffer(p); p = moved(p,"expanded draw"); memcpy(g->dispatch,&p,8);
      }
    }
    u32 words[5] = {};
    if (arg >= 0) {
      u64 old = a[arg]; a[arg] = moved(old,"indirect arguments");
      if (!a[arg] || !arguments(a[arg],o.draw == 'i' ? 12 : ix < 0 ? 16 : 20,words)) die("line %u: missing indirect arguments %llx",o.line,old);
      // msc_fill_dyn also stores the mesh grid address at word 120 of the user constants.
      if (o.draw == 'i' && d.note.msc[0]) {
        const Job &j = *tops.at(top);
        auto patch = [&](u64 p) {
          if (!p || !covered(p,122*4)) return false;
          u64 q; memcpy(&q,peek(p)+120*4,8); if (q == a[arg]) return true;
          if (q != old) return false;
          keepBuffer(p); memcpy(mut(p)+120*4,&a[arg],8); return true;
        };
        if (meshConstants.count(top)) {
          u64 p = meshConstants.at(top); if (p && !patch(p)) die("line %u: mesh constants disagree with draw",o.line);
        } else if (j.global) { if (!patch(*(const u64 *)peek(top))) gap("line %u: missing mesh argument copy",o.line); }
        else { const Heap3 *h = (const Heap3 *)peek(j.res); for (u32 b=0; b<j.nres; b++) if (!h[b].num && h[b].meta >= 1024) patch(h[b].va); }
      }
    }
    auto count = [](MTLSize g) { return (double)g.width*g.height*g.depth; };
    double work = o.draw == 'p' ? (double)a[2]*a[3] : o.draw == 'x' ? (double)a[1]*a[5] :
                  o.draw == 'm' ? count(o.grid)*count(o.mesh) : o.draw == 't' ? count(o.grid) :
                  o.draw == 'i' ? (double)words[0]*words[1]*words[2]*count(o.mesh) : (double)words[0]*words[1];
    d.work = work;
    workload[d.pipe] += work;
  }
  checkBindings(); commitSet();
}
static void descriptor() {
  MTL4RenderPassDescriptor *q = [MTL4RenderPassDescriptor new]; pass.desc = q;
  q.renderTargetWidth = pass.w; q.renderTargetHeight = pass.h; q.renderTargetArrayLength = pass.layers;
  q.defaultRasterSampleCount = pass.samples; q.tileWidth = pass.tw; q.tileHeight = pass.th;
  for (const Att &a : pass.att) {
    const View &v = a.v; const Tex &t = S.tex.at(v.root);
    MTLRenderPassAttachmentDescriptor *x;
    if (a.k < 8) { x = q.colorAttachments[a.k]; q.colorAttachments[a.k].clearColor = MTLClearColorMake(a.clear[0],a.clear[1],a.clear[2],a.clear[3]); }
    else if (a.k == 8) { x = q.depthAttachment; q.depthAttachment.clearDepth = a.clear[0]; }
    else { x = q.stencilAttachment; q.stencilAttachment.clearStencil = (u32)a.clear[0]; }
    bool plain = v.fmt == t.fmt && v.type == t.type && !v.l0 && !v.s0 && v.ln == t.levels && v.sn == sixes(t);
    x.texture = plain ? t.t : [t.t newTextureViewWithPixelFormat:(MTLPixelFormat)v.fmt textureType:(MTLTextureType)v.type
                                                        levels:NSMakeRange(v.l0,v.ln) slices:NSMakeRange(v.s0,v.sn)];
    if (!x.texture) die("no view of target %u",a.k);
    x.level = a.level; x.slice = a.slice; x.depthPlane = a.plane; x.loadAction = (MTLLoadAction)a.load; x.storeAction = (MTLStoreAction)a.store;
  }
  if (visibility) {
    if (moved(pass.vis,"visibility") != visibility->b.gpuAddress) die("visibility buffer does not start at %llx",pass.vis);
    q.visibilityResultBuffer = visibility->b; q.visibilityResultType = (MTLVisibilityResultType)pass.kind;
  }
}

// ---- one pass. Every table write matters, even another write of the same address before an indirect mesh draw.
using Render = id<MTL4RenderCommandEncoder>;
static void issue(Render r, const Op &o, MTLSize group) {
  const u64 *a = o.a; MTLSize g = group.width ? group : o.mesh;
  switch (o.draw) {
    case 'm': [r drawMeshThreadgroups:o.grid threadsPerObjectThreadgroup:o.object threadsPerMeshThreadgroup:g]; break;
    case 't': [r drawMeshThreads:o.grid threadsPerObjectThreadgroup:o.object threadsPerMeshThreadgroup:g]; break;
    case 'i': [r drawMeshThreadgroupsWithIndirectBuffer:a[0] threadsPerObjectThreadgroup:o.object threadsPerMeshThreadgroup:g]; break;
    case 'p': [r drawPrimitives:(MTLPrimitiveType)a[0] vertexStart:a[1] vertexCount:a[2] instanceCount:a[3] baseInstance:a[4]]; break;
    case 'q': [r drawPrimitives:(MTLPrimitiveType)a[0] indirectBuffer:a[1]]; break;
    case 'x': [r drawIndexedPrimitives:(MTLPrimitiveType)a[0] indexCount:a[1] indexType:(MTLIndexType)a[2] indexBuffer:a[3]
                    indexBufferLength:a[4] instanceCount:a[5] baseVertex:(NSInteger)a[6] baseInstance:a[7]]; break;
    case 'y': [r drawIndexedPrimitives:(MTLPrimitiveType)a[0] indexType:(MTLIndexType)a[1] indexBuffer:a[2] indexBufferLength:a[3] indirectBuffer:a[4]]; break;
  }
}
struct DepthRound {
  Version version{"depth only"};
  vector<bool> draw;  // A pipeline can be used with several depth states.
};
struct Run {
  size_t version = 0, prefix = SIZE_MAX; u64 omit = 0; size_t skipDraw = SIZE_MAX;
  size_t limit = SIZE_MAX; const set<size_t> *excluded = nullptr;
  bool wait = false; const DepthRound *depth = nullptr;
};
struct Section {
  size_t draw = 0, begin = 0, end = ops.size();
  vector<const Op *> state;
};
static void encode(Render r, const Run &run, id<MTL4ArgumentTable> __strong *tables, const Section &section = {}) {
  const Version &v = run.depth ? run.depth->version : versions[run.version];
  const MTLScissorRect tiny = {0,0,1,1}; MTLScissorRect scissor = {0,0,pass.w,pass.h};
  size_t i = section.draw; id<MTLRenderPipelineState> active = nil;
  if (v.geometry && run.prefix) [r setScissorRect:tiny];
  auto apply = [&](const Op &o) {
    const u64 *a = o.a; const double *b = o.v;
    const Version &use = i < run.prefix ? v : versions[0];
    switch (o.call) {
      case 'w': [r barrierAfterEncoderStages:(MTLStages)a[0] beforeEncoderStages:(MTLStages)a[1] visibilityOptions:(MTL4VisibilityOptions)a[2]]; break;
      case 'a': [tables[a[0]] setAddress:a[2] atIndex:a[1]]; break;
      case 'x': [tables[a[0]] setTexture:(MTLResourceID){a[2]} atIndex:a[1]]; break;
      case 'y': [tables[a[0]] setSamplerState:(MTLResourceID){a[2]} atIndex:a[1]]; break;
      case 't': [r setArgumentTable:tables[a[0]] atStages:(MTLRenderStages)a[1]]; break;
      case 'P': active = use.pipes.count(a[0]) ? use.pipes.at(a[0]).state : nil; if (active) [r setRenderPipelineState:active]; break;
      case 'Z': [r setDepthStencilState:pass.depths.count(a[0]) ? pass.depths.at(a[0]).state : nil]; break;
      case 'v': [r setViewport:(MTLViewport){b[0],b[1],b[2],b[3],b[4],b[5]}]; break;
      case 's': scissor = {a[0],a[1],a[2],a[3]}; [r setScissorRect:use.geometry ? tiny : scissor]; break;
      case 'c': [r setCullMode:(MTLCullMode)a[0]]; break;
      case 'f': [r setFrontFacingWinding:(MTLWinding)a[0]]; break;
      case 'd': [r setDepthClipMode:(MTLDepthClipMode)a[0]]; break;
      case 'F': [r setTriangleFillMode:(MTLTriangleFillMode)a[0]]; break;
      case 'b': [r setDepthBias:b[0] slopeScale:b[1] clamp:b[2]]; break;
      case 'B': [r setBlendColorRed:b[0] green:b[1] blue:b[2] alpha:b[3]]; break;
      case 'S': [r setStencilFrontReferenceValue:(u32)a[0] backReferenceValue:(u32)a[1]]; break;
      case 'e': [r setDepthTestMinBound:b[0] maxBound:b[1]]; break;
      case 'V': if (!run.depth) [r setVisibilityResultMode:(MTLVisibilityResultMode)a[0] offset:a[1]]; break;
      case 'D': {
        const Draw &d = draws[i++];
        if (run.depth && !run.depth->draw[i-1]) break;
        if (i-1 != run.skipDraw && d.pipe != run.omit && use.pipes.count(d.pipe) &&
            !(run.excluded && run.excluded->count(i-1))) {
          const Variant &p = use.pipes.at(d.pipe);
          // The split can fall between draws that shared a single P.
          if (p.state && active != p.state) { active = p.state; [r setRenderPipelineState:active]; }
          if (p.state) {
            if (run.wait && i > 1) {
              MTLStages all = MTLStageVertex | MTLStageObject | MTLStageMesh | MTLStageFragment;
              [r barrierAfterEncoderStages:all beforeEncoderStages:all
                         visibilityOptions:MTL4VisibilityOptionDevice | MTL4VisibilityOptionResourceAlias];
            }
            issue(r,o,p.group);
          }
        }
        if (i == run.prefix && v.geometry) [r setScissorRect:scissor];
        break;
      }
    }
  };
  for (const Op *o : section.state) apply(*o);
  for (size_t j=section.begin; j<section.end && i<run.limit; ++j) apply(ops[j]);
}

static void restore() { @autoreleasepool {
  go(^(id<MTL4ComputeCommandEncoder> e) { if (repeat::seconds) repeat::waitAll(e); putBack(e); });
  if (visibility) memcpy(visibility->b.contents,visBefore.data(),visBefore.size());
  for (auto &[r,v] : counters) memcpy(r->b.contents,v.data(),v.size());
} }
static const u8 *bytes(id<MTLBuffer> b) { return (const u8 *)b.contents; }
static const u8 *counts() { return bytes(visibility->b); }
static void newTables(id<MTL4ArgumentTable> __strong *tables) {
  // Start with empty tables each time. The tape only lists the nonzero entries at the start.
  MTL4ArgumentTableDescriptor *td = [MTL4ArgumentTableDescriptor new];
  td.maxBufferBindCount = 8; td.maxTextureBindCount = 5; td.maxSamplerStateBindCount = 16;
  if (repeat::seconds) td.initializeBindings = YES;
  NSError *err = nil;
  for (int k=0; k<5; k++) {
    tables[k] = [D newArgumentTableWithDescriptor:td error:&err];
    if (!tables[k]) die("table %d: %s",k,reason(err));
  }
}
static void render(Run run, const string &trace = {}) { @autoreleasepool {
  ready();
  g_what = "draw pass, version " + versions[run.version].name;
  id<MTL4ArgumentTable> tables[5]; newTables(tables); NSError *err = nil;
  MTLCaptureManager *capture = nil;
  if (!trace.empty()) {
    capture = MTLCaptureManager.sharedCaptureManager; MTLCaptureDescriptor *d = [MTLCaptureDescriptor new];
    d.captureObject = D; d.destination = MTLCaptureDestinationGPUTraceDocument; d.outputURL = [NSURL fileURLWithPath:@(trace.c_str())];
    if (![capture supportsDestination:d.destination] || ![capture startCaptureWithDescriptor:d error:&err]) die("cannot start GPU capture: %s",reason(err));
  }
  @try {
    recordCommands([&] {
      withEncoder([C renderCommandEncoderWithDescriptor:pass.desc],[&](Render r) {
        if (!r) die("no render encoder");
        static bool told;
        if (repeat::seconds) repeat::waitAll(r);
        if (repeat::seconds && !told) {
          printf("recorded tiles %ux%u, encoder %lux%lu\n",pass.tw,pass.th,r.tileWidth,r.tileHeight); told = true;
        }
        encode(r,run,tables);
      });
    });
  } @finally { [capture stopCapture]; }
  if (hung) throw Failed{};
  if (capture) printf("one pass captured in %s\n",trace.c_str());
} }
static void snapshot(id<MTLBuffer> b) { @autoreleasepool {
  go(^(id<MTL4ComputeCommandEncoder> e) { if (repeat::seconds) repeat::waitAll(e); takeOut(e,b); });
} }
static void replay(Run run) { restore(); render(run); snapshot(record_); }
static bool identical() {
  for (const Part &p : parts) if (memcmp(bytes(record_)+p.start,bytes(reference)+p.start,p.n)) return false;
  return !visibility || !memcmp(counts(),visBase.data(),visBase.size());
}

// ---- comparisons. Use raytape's rule for game pages and compare every bit between versions.
static u64 changedTexels(const u8 *a, const u8 *b, u64 n, u64 stride) {
  if (!stride || n%stride) die("invalid target row");
  if (!memcmp(a,b,n)) return 0;
  u64 changed = 0;
  for (u64 i=0; i<n; i+=stride) changed += memcmp(a+i,b+i,stride) != 0;
  return changed;
}
static void changes() {
  // Count from the game's two snapshots before record_ is reused. The row size
  // gives the stride of the actual plane, including one-byte stencil in a depth texture.
  u64 total = 0;
  for (Part &p : parts) if (p.target >= 0) {
    const Out &o = outs[p.output];
    u64 width = sizeAt(S.tex.at(o.k.t),o.k.level&255).width;
    p.changed = changedTexels(bytes(before)+p.start,bytes(record_)+p.start,p.n,o.p.row/width);
    total += p.changed;
  }
  if (!total) puts("the pass draws nothing into any target");
}
static string describePart(const Part &p, Diff d, const u8 *got, const u8 *want, bool &different) {
  const Out &o = outs[p.output]; const Tex &t = S.tex.at(o.k.t);
  const u32 fmt = o.k.level >> 8 == 2 ? (u32)MTLPixelFormatStencil8 : t.fmt;
  u32 block; u64 stride = pixelBytes(fmt,block);
  if (!stride) stride = o.p.row / sizeAt(t,o.k.level&255).width;
  if (!stride || p.n%stride) die("cannot count texels in %llx",t.num);
  Kind k = kindOf(fmt);
  if (p.n == o.p.n && o.k.level >> 8 != 2 && k.bytes == (int)stride && strchr("fhb1",k.k)) {
    d.all = p.n/stride; different |= d.bad != 0; return tell(d);
  }
  // A stencil X in a combined depth texture is one byte per texel. For integers
  // count whole texels and measure the largest change in a single channel.
  const bool packed = fmt == 90 || fmt == 91 || fmt == 94;
  const bool sign = fmt == 14 || fmt == 24 || fmt == 34 || fmt == 64 || fmt == 54 || fmt == 74 || fmt == 104 || fmt == 114 || fmt == 124;
  const int width = fmt == 250 || (fmt >= 20 && fmt <= 25) || (fmt >= 60 && fmt <= 65) || (fmt >= 110 && fmt <= 115) ? 2 :
                    (fmt >= 53 && fmt <= 55) || (fmt >= 103 && fmt <= 105) || (fmt >= 123 && fmt <= 125) || fmt == 252 || fmt == 260 ? 4 : 1;
  auto channel = [&](const u8 *p) -> double {
    u32 u = 0; memcpy(&u,p,width);
    if (k.k == 'h') return half((uint16_t)u);
    if (k.k == 'f') { float f; memcpy(&f,p,4); return f; }
    if (sign) return width == 1 ? (int8_t)u : width == 2 ? (int16_t)u : (int32_t)u;
    return u;
  };
  u64 bad = 0; double worst = 0;
  const u8 *a = got+p.start, *b = want+p.start;
  if (memcmp(a,b,p.n)) for (u64 j=0; j<p.n; j+=stride) if (memcmp(a+j,b+j,stride)) {
    ++bad;
    if (packed) {
      u32 x,y; memcpy(&x,a+j,4); memcpy(&y,b+j,4);
      for (int shift=0; shift<=30; shift+=10) worst = std::max(worst,fabs(double((x>>shift)&1023)-double((y>>shift)&1023)));
    } else for (u64 c=0; c<stride; c+=width) {
      double delta = fabs(channel(a+j+c)-channel(b+j+c));
      worst = std::max(worst,std::isfinite(delta) ? delta : INFINITY);
    }
  }
  different |= bad != 0;
  char s[160]; snprintf(s,sizeof s,"%llu of %llu %s, worst absolute change %.6g",bad,p.n/stride,block == 1 ? "texels" : "blocks",worst);
  return s;
}
static bool report(const string &label, bool game) {
  printf("%s\n",label.c_str());
  const u8 *got = bytes(game ? reference : record_), *want = bytes(game ? record_ : reference);
  vector<Diff> diff = compare(got,want,bytes(before),game);
  bool different = false; u64 pages = 0, bad = 0, words_ = 0;
  for (auto &p : parts) {
    const Out &o = outs[p.output]; Diff d = diff[p.output];
    if (o.mem) { ++pages; bad += d.bad != 0; words_ += d.bad; different |= d.bad != 0; continue; }
    string name = nameOf(o);
    if (p.target >= 0) name = "target "+std::to_string(p.target)+" "+name;
    if (p.n != o.p.n) name += " plane "+std::to_string(p.z);
    if (o.k.level >> 8) name += o.k.level >> 8 == 1 ? " depth" : " stencil";
    printf("  %s: ",name.c_str());
    if (game && p.target >= 0) printf("game changed %llu texels, ",p.changed);
    printf("%s\n",describePart(p,d,got,want,different).c_str());
  }
  if (pages) printf("  %llu of %llu pages differ, %llu words\n",bad,pages,words_);
  if (visibility) {
    const u8 *v = game ? visGame.data() : visBase.data(); u64 n = 0, worst = 0;
    for (size_t i=0; i<visBefore.size(); i+=8) {
      u64 x,y; memcpy(&x,(game ? visBase.data() : counts())+i,8); memcpy(&y,v+i,8);
      if (x != y) { if (++n <= 4) printf("  visibility offset %zu got %llu, expected %llu\n",i,x,y); worst = std::max(worst,x>y ? x-y : y-x); }
    }
    printf("  %llu of %zu visibility counts differ, worst %llu\n",n,visBefore.size()/8,worst); different |= n != 0;
  }
  printf("  %s\n",different ? "DIFFERENT" : "the same"); return different;
}
static void bisect(size_t version) {
  size_t lo = 0, hi = draws.size(); if (!hi) return;
  while (lo+1 < hi) { size_t mid = lo+(hi-lo)/2; replay({version,mid}); if (identical()) lo = mid; else hi = mid; }
  const Draw &d = draws[hi-1]; const Note &n = d.note;
  printf("  %s first differing prefix ends at draw %zu (line %u), n %08llx %016llx %016llx, pipe %llx\n",
         versions[version].name.c_str(),hi,ops[d.op].line,n.key,n.geom,n.pixel,d.pipe);
}

// ---- two deliberate changes to the recorded pass
struct Donor { Pipe pipe; Note note; };
static vector<Donor> donors() {
  vector<Donor> all; set<std::pair<bool,string>> seen;
  auto add = [&](const Pipe &p, const Note &n) {
    if (seen.emplace(p.mesh,p.lib[1]).second) all.push_back({p,n});
  };
  for (auto &d : draws) if (pass.pipes.count(d.pipe)) add(pass.pipes.at(d.pipe),d.note);
  // A step may have just one geometry shader. Other steps supply libraries, never state.
  DIR *dir = opendir(tape.c_str()); if (!dir) return all;
  set<string> files;
  while (dirent *e = readdir(dir)) {
    string s = e->d_name;
    if (e->d_type == DT_REG && s.starts_with("draws-") && s.ends_with(".txt") && s.size()>10 &&
        s.find_first_not_of("0123456789",6) == s.size()-4 && tape+"/"+s != drawsFile) files.insert(tape+"/"+s);
  }
  closedir(dir);
  for (const string &path : files) {
    std::ifstream f(path); map<u64,Pipe> pipes; Note note = {}; u64 k = 0;
    for (string s; std::getline(f,s);) try {
    job::check();
      Line l(s); string tag = l.word();
      if (tag == "pipe") { u64 id = l.hex(); string type = l.word(); if (type != "?") pipes[id] = readPipe(l,type); }
      else if (tag == "P") k = l.hex();
      else if (tag == "n") note = readNote(l);
      else if (tag[0] == 'D' && pipes.count(k)) add(pipes.at(k),note);
    } catch (const char *) { break; }   // an incomplete sibling step
  }
  return all;
}
static bool checkSwap(const Draw &d, const Donor &other) {
  const Pipe &p = pass.pipes.at(d.pipe), &q = other.pipe;
  if (p.mesh != q.mesh || p.lib[1] == q.lib[1] || d.note.msc[0] != other.note.msc[0] ||
      d.note.slots[0] < other.note.slots[0] || (p.lib[0] == "-") != (q.lib[0] == "-")) return false;
  if (p.mesh && (p.group.width != q.group.width || p.group.height != q.group.height || p.group.depth != q.group.depth)) return false;
  Version v("check"); v.pipes = versions.front().pipes; vector<Task> tasks;
  for (const auto &[k,src] : pass.pipes) if (src.mesh == p.mesh && src.lib[1] == p.lib[1]) {
    v.pipes.at(k).state = nil;
    Task t{&src,k,&v,&v.pipes.at(k),{},{}};
    for (int i=0; i<3; ++i) if (src.lib[i] != "-") t.path[i] = tape+"/libs/"+(i == 1 ? q.lib[1] : src.lib[i])+".metallib";
    tasks.push_back(t);
  }
  compileTasks(tasks);
  for (auto &t : tasks) {
    if (!t.out->state) return false;
    // Don't run a replacement that requires a direct argument the original never used.
    auto arguments = [&](id<MTLRenderPipelineState> state) {
      set<std::pair<NSUInteger,NSUInteger>> used; MTLRenderPipelineReflection *r = state.reflection;
      for (id<MTLBinding> b in (p.mesh ? r.meshBindings : r.vertexBindings)) if (b.used) used.emplace(b.type,b.index);
      return used;
    };
    auto original = arguments(versions[0].pipes.at(t.key).state);
    for (auto b : arguments(t.out->state)) if (!original.count(b)) return false;
  }
  versions.push_back(std::move(v)); replay({versions.size()-1}); versions.pop_back();
  if (identical()) return false;
  return report(string("check: swapped ")+p.stage(1)+" "+p.lib[1]+" for "+q.lib[1],false);
}
static void selfCheck(bool scatter) {
  if (scatter || g_bad) { puts("self-check not possible: the reference has gaps or does not repeat"); return; }
  if (draws.empty()) { puts("self-check not possible: no draws"); return; }
  size_t last = draws.size();
  while (last) {
    replay({0,SIZE_MAX,0,last-1});
    if (!identical()) break;
    --last;
  }
  if (!last) { puts("self-check not possible: no single draw changes a checked output"); return; }
  if (!report("check: omitted draw "+std::to_string(last),false)) die("self-check missed an observed difference");
  const vector<Donor> all = donors(); set<std::pair<bool,string>> tried;
  for (size_t i=last; i>0; --i) {
    const Draw &d = draws[i-1]; const Pipe &p = pass.pipes.at(d.pipe);
    if (!tried.emplace(p.mesh,p.lib[1]).second) continue;
    for (const Donor &q : all) @autoreleasepool { if (checkSwap(d,q)) return; }
  }
  puts("self-check not possible: no compatible mesh or vertex swap changed the result");
}

// ---- times, with the copies in separate command buffers
using Times = vector<vector<double>>;
static Times measure(const vector<Run> &runs, int n) {
  Times t(runs.size());
  progress = "timing passes";
  try {
    for (int r = -6; r<n; r++) for (size_t k=0; k<runs.size(); k++) {
      size_t i = r&1 ? runs.size()-1-k : k;
      restore(); render(runs[i]); if (r >= 0) t[i].push_back(timed());
    }
  } catch (const job::Stopped &) {
    for (size_t i=0; i<t.size(); ++i) if (!t[i].empty()) {
      printf("partial timing %s",versions[runs[i].version].name.c_str());
      if (runs[i].omit) printf(" without pipe %llx",runs[i].omit);
      printf(", %zu samples, median %.4f ms\n",t[i].size(),pick(t[i],.5));
    }
    throw;
  }
  return t;
}
static void times(int n) {
  vector<Run> runs; for (size_t i=0; i<versions.size(); i++) runs.push_back({i});
  Times t = measure(runs,n);
  printf("GPU time of the pass, %d runs each, alternating order\n",n);
  for (size_t i=0; i<t.size(); i++) {
    double m,o; against(t[0],t[i],m,o);
    printf("  %-16s %.3f ms, middle half %.3f to %.3f",versions[i].name.c_str(),pick(t[i],.5),pick(t[i],.25),pick(t[i],.75));
    if (i) {
      printf(", change %+.3f ms",m); if (n >= 20) printf(" +-%.3f",o);
      if (versions[i].geometry) printf(", 1x1 scissor, %.1f%% of full time",100*pick(t[i],.5)/pick(t[0],.5));
    }
    printf("\n");
  }
}
static void perDraw(int n) {
  struct Row { u64 pipe; size_t draws; set<std::pair<u64,u64>> shaders; double ms, off; };
  map<u64,Row> by;
  for (auto &d : draws) {
    Row &r = by[d.pipe]; r.pipe = d.pipe; ++r.draws; r.shaders.emplace(d.note.geom,d.note.pixel);
  }
  vector<Row> rows; for (auto &q : by) rows.push_back(q.second);
  std::stable_sort(rows.begin(),rows.end(),[](auto &a,auto &b) { return workload[a.pipe] > workload[b.pipe]; });
  if (rows.size() > 16) rows.resize(16);
  vector<Run> runs(1); for (auto &r : rows) runs.push_back({0,SIZE_MAX,r.pipe});
  Times t = measure(runs,n);
  for (size_t i=0; i<rows.size(); ++i) against(t[i+1],t[0],rows[i].ms,rows[i].off);
  std::sort(rows.begin(),rows.end(),[](auto &a,auto &b) { return a.ms > b.ms; });
  printf("Full pass minus pass without each pipeline, %d turns. Leaving draws out changes what is hidden behind them.\n",n);
  printf("     ms saved      pipe             draws  geometry         pixel\n");
  for (auto &r : rows) {
    printf("  %+8.4f",r.ms); if (n >= 20) printf(" +-%6.4f",r.off);
    printf("  %16llx  %6zu",r.pipe,r.draws);
    for (auto [g,p] : r.shaders) printf("  %016llx %016llx",g,p); printf("\n");
  }
}

#include "noise.inc"

// ---- cutting. Only the worker opens Metal. A timeout ends that process and leaves the range under test in the journal.
namespace trim {
static bool matches() { noise::mask.apply(); return identical(); }
static bool baseline(const string &path, bool learn, int n) {
  size_t noisy = 0; int firstChange = 0;
  bool different = false;
  if (learn && n) {
    noise::Survey survey;
    noise::Series series; series.measure(0,n,noise::pauses,&survey);
    noisy = series.warm; firstChange = series.firstChange; different = series.other;
    noise::mask.write(path,survey);
  } else replay({});
  if (learn && !n) {
    noise::Survey survey;
    survey.measure(noise::defaults,false,false);
    different = survey.other;
    noise::mask.write(path,survey);
  }
  noise::mask.read(path);
  noise::mask.apply();
  different |= report("cut reference against repeat",false);
  gameSnapshot(); noise::mask.apply();
  different |= report("cut reference against the game",true);
  if (learn && n) noise::diagnose(n,noisy,firstChange);
  return different;
}
struct Input { u64 va, tex; };  // one physical tile, or all the levels and slices of one root
static vector<Input> inputs;
static set<u64> unusedTiles, unusedTex;
static size_t settled;
static FILE *journal;
static void note(char mark, size_t lo, size_t hi) {
  if (fprintf(journal,"%c %zu %zu\n",mark,lo,hi) < 0 || fflush(journal)) die("cannot write cut progress");
}
static void remember(size_t lo, size_t hi) {
  for (size_t i=lo; i<hi; i++) {
    if (!(i%256)) job::check();
    auto [va,tex] = inputs[i]; if (va) unusedTiles.insert(tile.at(va)); else unusedTex.insert(tex);
  }
}
static void resume(const string &file) {
  std::ifstream in(file); char mark; size_t lo,hi; bool pending = false; size_t end = 0;
  while (in >> mark >> lo >> hi) {
    job::check();
    if (lo != settled || hi <= lo || hi > inputs.size()) die("invalid cut progress");
    pending = mark == '?'; end = hi;
    if (!pending) { if (mark == '-') remember(lo,hi); settled = hi; }
  }
  journal = fopen(file.c_str(),"a"); if (!journal) die("cannot open %s",file.c_str());
  if (pending) {
    fprintf(stderr,"keeping %zu inputs after GPU failure, resuming at %zu\n",end-settled,end);
    note('!',settled,end); settled = end;
  }
}
static void fill(size_t lo, size_t hi, int value, bool previous = false) {
  static int last = -1; static u64 filled = 0;
  if (value != last) { last = value; filled = 0; }
  vector<Load> original;
  // Batch copies so that even the first trial has bounded command buffers.
  vector<Out> batch;
  auto flush = [&] {
    if (batch.empty()) return;
    Out *b = batch.data(); size_t n = batch.size();
    u64 need = 0;
    for (const Out &o : batch) need = std::max(need,o.mem ? PAGE : o.p.n);
    if (need > filled) { memset((u8 *)noiseB.contents+filled,value,need-filled); filled = need; }
    go(^(id<MTL4ComputeCommandEncoder> e) {
      for (size_t i=0; i<n; ++i) {
        const Out &o = b[i];
        if (o.mem) toPage(e,tile.at(o.va),noiseB,0);
        else toTex(e,o.k,o.p,noiseB,0);
      }
    });
    batch.clear();
  };
  for (size_t i=lo; i<hi; i++) {
    if (!(i%256)) job::check();
    auto [va,tex] = inputs[i];
    if (previous && !(va ? unusedTiles.count(tile.at(va)) : unusedTex.count(tex))) continue;
    if (va) {
      if (value < 0) pageLoad(original,va); else batch.push_back({true,va,{},{},0});
    } else for (auto p=S.px.lower_bound({tex,0,0}); p!=S.px.end() && p->first.t==tex; ++p) {
      if (value < 0) textureLoad(original,p->first,p->second); else batch.push_back({false,0,p->first,p->second,0});
    }
    if (batch.size() >= 4096) flush();
  }
  flush(); if (!original.empty()) load(original);
}
static void keepZero() {
  // Restore must now start each trial with all earlier removals in effect.
  for (const Out &o : outs) if (o.mem ? unusedTiles.count(tile.at(o.va)) : unusedTex.count(o.k.t))
    memset((u8 *)before.contents+o.at,0,o.mem ? PAGE : o.p.n);
}
static bool test(size_t lo, size_t hi) {
  job::check();
  progress = "cut settled "+std::to_string(settled)+" of "+std::to_string(inputs.size())+
             " inputs, omitted "+std::to_string(unusedTiles.size())+" pages and "+std::to_string(unusedTex.size())+" textures";
  note('?',lo,hi);
  for (int value : {0xa5,0}) for (int lap=0; lap<2; lap++) {
    restore(); fill(lo,hi,value); softly = true; render({}); softly = false; snapshot(record_);
    if (!matches()) { fill(lo,hi,-1); return false; }
  }
  return true;
}
static void search(size_t lo, size_t hi) {
  if (hi <= settled) return;
  if (lo == settled) { @autoreleasepool {
    if (test(lo,hi)) {
      remember(lo,hi); keepZero(); note('-',lo,hi); settled = hi; return;
    }
    if (hi == lo+1) { note('+',lo,hi); settled = hi; return; }
  } }
  size_t mid = lo+(hi-lo)/2; search(lo,mid); search(mid,hi);
}
static void copyFile(const string &src, const string &dst) {
  NSError *err = nil;
  if (![NSFileManager.defaultManager copyItemAtPath:@(src.c_str()) toPath:@(dst.c_str()) error:&err]) die("copy %s: %s",src.c_str(),reason(err));
}
static void selectBuffers() {
  // readIndex has folded all earlier deltas into this step. Drop other frames' uploads,
  // scratch space and ray data. An address inside a buffer keeps the whole allocation.
  if (pass.vis) keepBuffer(pass.vis);
  for (auto &[a,r] : S.range) {
    if (r.name == "window" || r.name == "null" || r.name == "dirty" || r.name == "dirtyslots" || r.name == "fault" ||
        r.name == "views" || r.name == "samplers")
      usedBuffers.insert(a);
  }
  auto unused = [](const auto &piece) {
    auto r = S.range.upper_bound(piece.first);
    return r == S.range.begin() || !usedBuffers.count(std::prev(r)->first);
  };
  std::erase_if(S.buf,unused); std::erase_if(After.buf,unused);
  std::erase_if(S.range,[](const auto &r) { return !usedBuffers.count(r.first); });
  S.scene.clear(); S.obj.clear();
}
static void selectTextures() {
  // A target from an earlier pass can still be in the index without a single view.
  set<u64> roots;
  for (const Att &a : pass.att) roots.insert(a.v.root);
  for (auto &[id,v] : S.view) roots.insert(v.root);
  for (auto &[k,p] : After.px) roots.insert(k.t);
  std::erase_if(S.tex,[&](const auto &t) { return !roots.count(t.first); });
  std::erase_if(S.px,[&](const auto &p) { return !roots.count(p.first.t); });
}
static void writeTape(const string &out) {
  selectBuffers();
  std::ofstream unused(out+"/unused.txt");
  for (auto &[a,off] : S.mem) {
    listP.insert(a);  // -1 still maps a page
    if (unusedTiles.count(tile.at(a))) { unused << "M " << std::hex << a << '\n'; off = -1; }
  }
  for (u64 t : unusedTex) unused << "T " << std::hex << t << '\n';
  unused.close(); if (!unused) die("cannot write unused.txt");
  for (auto &[k,p] : S.px) if (unusedTex.count(k.t)) {
    // Keep the game's expected result if the attachment originally ended with its initial contents.
    if (comparedTextures.count(k) && !After.px.count(k) && p.off >= 0) After.px[k] = p;
    p.off = -1;
  }
  for (const Out &o : outs) if (!o.mem && !comparedTextures.count(o.k)) After.px.erase(o.k);
  cut(tape,out);
  // raytape writes the front of the rt buffers. Append the deltas behind J+, including the visibility counts.
  FILE *idx = fopen((out+"/index.txt").c_str(),"a"), *pool = fopen((out+"/pool.bin").c_str(),"ab");
  if (!idx || !pool || fseeko(pool,0,SEEK_END)) die("cannot finish cut tape");
  for (auto &[a,b] : After.buf) {
    long long at = -1;
    if (b.off >= 0) {
      at = ftello(pool); vector<u8> v(b.n); pull(v.data(),b.n,b.off);
      if (at < 0 || fwrite(v.data(),1,v.size(),pool) != v.size()) die("cannot write buffer");
    }
    fprintf(idx,"C %llx %llu %lld\n",a,b.n,at);
  }
  fputs("E\n",idx); if (ferror(idx) || fclose(idx) || fclose(pool)) die("cannot finish cut files");
  if (mkdir((out+"/libs").c_str(),0755)) die("cannot create libs");
  set<string> libs;
  for (auto &[k,p] : pass.pipes) for (auto &n : p.lib) if (n != "-") libs.insert("/libs/"+n+".metallib");
  for (auto &path : libs) copyFile(tape+path,out+path);
  copyFile(drawsFile,out+"/draws-"+std::to_string(stepNo)+".txt");
}
static void worker(const string &out) {
  if (parts.empty() && !visibility) die("nothing stored to check a cut against");
  // Never replace dispatch counts with billions of groups. Pages that already contain zeros cost no disk space.
  for (u64 a : first) if (S.mem.at(a) >= 0 && !indirectTiles.count(tile.at(a))) inputs.push_back({a,0});
  const size_t pages = inputs.size();
  u64 largest = PAGE; set<u64> roots;
  for (auto &[k,p] : S.px) { largest = std::max(largest,p.n); if (p.off >= 0) roots.insert(k.t); }
  for (u64 t : roots) inputs.push_back({0,t});
  noiseB = shared(largest); commitSet(); resume(out+"/progress.txt");
  size_t batches = (pages+1023)/1024 + (roots.size()+63)/64;
  fprintf(stderr,"cut: %zu of %zu inputs settled, %zu initial batches, at most %zu trials\n",
          settled,inputs.size(),batches,2*inputs.size()-batches);
  if (settled) { fill(0,settled,0,true); keepZero(); }
  // Limit how much a single timeout can force us to keep.
  for (size_t i=0; i<pages; i+=1024) search(i,std::min(i+1024,pages));
  for (size_t i=pages; i<inputs.size(); i+=64) search(i,std::min(i+64,inputs.size()));
  FILE *file = journal; journal = nullptr;
  if (fclose(file)) die("cannot close cut progress");
  for (int i=0; i<2; i++) { replay({}); if (!matches()) die("removed inputs changed the result together"); }
  writeTape(out);
}
static int parent(char **argv, char **env, const string &out, int n) {
  if (mkdir(out.c_str(),0755)) die("cut needs a new folder %s: %s",out.c_str(),strerror(errno));
  string lock = job::lockPath(argv[0],argv[1]).string();
  job::Retries retries;
  vector<string> args{argv[0],argv[1],argv[2],"--cut-worker",out};
  if (n) { args.push_back("-noise"); args.push_back(std::to_string(n)); }
  if (noise::images) args.push_back("-images");
  for (;;) {
    int status = job::child(args,env,lock);
    if (!status) break;
    if (status != 75 && status != 76) return status;
    if (!retries.again(status)) die("cut stopped at the GPU retry limit");
    fprintf(stderr,"cut restarting after GPU %s, waiting for the replay lock and cooldown\n",status==75 ? "timeout" : "error");
    args = {argv[0],argv[1],argv[2],"--resume-cut",out};
  }
  fprintf(stderr,"checking the cut tape from disk\n");
  return job::child({argv[0],out,argv[2],"--verify-cut"},env,lock);
}
} // namespace trim

#include "loop.inc"

static int positive(const char *s) {
  int n; const char *end = s+strlen(s); auto p = std::from_chars(s,end,n);
  if (p.ec != std::errc() || p.ptr != end || n < 1) die("expected a positive number, got %s",s);
  return n;
}
static void died(int s) {   // a silent end is no answer
  char m[48]; const int n = snprintf(m,sizeof m,"drawtape died of signal %d\n",s); write(STDERR_FILENO,m,n);
  void *at[48]; backtrace_symbols_fd(at,backtrace(at,48),STDERR_FILENO); signal(s,SIG_DFL); raise(s);
}
static int runTape(int argc, char **argv, char **env) {
  for (int s : {SIGSEGV,SIGBUS,SIGABRT,SIGTRAP,SIGILL,SIGFPE}) signal(s,died);
  if (argc < 3) die("drawtape TAPE STEP [-limit MINUTES] [-check] [-noise [N] [-noise-only] [-cold N]] [-savedepth FILE] [-swap [NAME=]LIST ...] [-runs N] [-same] [-geometry] [-perdraw N] [-trace FILE.gputrace] [-cut OUT]\n"
                    "drawtape TAPE STEP -loop SECONDS [-tiles 0|16|32|32x16[,...]] [-parts N[f|s][,...]] [-order game,plain,final,later,first,firstonly] [-depthfile FILE[:EPS]] [-savedepth FILE] [-raw] [-copyclear] [-side MS] [-chain [-chainwait ff|fg|none]]");
  tape = argv[1]; u32 step = positive(argv[2]); drawsFile = tape+"/draws-"+std::to_string(step)+".txt";
  int runs = 0, per = 0; bool worker = false, check = false; string trace, out;
  int samples = 0, noiseArgs = 0, rehearse = 0; bool verify = false, learn = false;
  int cold = 0; bool only = false;
  versions.emplace_back("recorded"); vector<std::pair<size_t,string>> plans;
  for (int i=3; i<argc; ++i) {
    string a = argv[i];
    auto next = [&]() { if (++i == argc || !*argv[i]) die("%s needs a value",a.c_str()); return argv[i]; };
    if (a == "-check") check = true;
    else if (a == "-noise-only") only = true;
    else if (a == "-images") { noise::images = true; ++noiseArgs; }
    else if (a == "-large") { large = true; ++noiseArgs; }
    else if (a == "-rehearse") rehearse = positive(next());
    else if (a == "-cold") cold = positive(next());
    else if (a == "--verify-cut") verify = large = true;
    else if (a == "-noise") {
      if (samples) die("give -noise only once");
      samples = noise::defaults; ++noiseArgs;
      if (i+1 < argc && isdigit((unsigned char)argv[i+1][0]) && !strchr(argv[i+1],'=')) {
        samples = positive(next()); ++noiseArgs;
      }
      if (samples < 2 || samples == INT_MAX) die("-noise needs at least two runs and fewer than %d",INT_MAX);
    }
    else if (a == "-runs") runs = positive(next());
    else if (a == "-loop") repeat::seconds = repeat::duration(next());
    else if (a == "-parts") repeat::readParts(next());
    else if (a == "-order") repeat::readOrder(next());
    else if (a == "-savedepth") repeat::depthOutput = next();
    else if (a == "-depthfile") repeat::depthInput = next();
    else if (a == "-side") repeat::sideMs = repeat::duration(next());
    else if (a == "-tiles") {
      std::stringstream list(next()); string n;
      while (std::getline(list,n,',')) {
        if (n != "0" && n != "16" && n != "32" && n != "32x16") die("-tiles needs 0, 16, 32 or 32x16, or several of them with commas");
        repeat::tileSizes.push_back(n == "32x16" ? 3216 : atoi(n.c_str()));
      }
    }
    else if (a == "-chain") repeat::chain = true;
    else if (a == "-chainwait") repeat::chainWait = next();
    else if (a == "-copyclear") repeat::copyClear = true;
    else if (a == "-raw") repeat::raw = true;
    else if (a == "-perdraw") per = positive(next());
    else if (a == "-same") versions.emplace_back("same");
    else if (a == "-geometry") versions.emplace_back("geometry").geometry = true;
    else if (a == "-trace") trace = next();
    else if (a == "-cut" || a == "--cut-worker" || a == "--resume-cut") {
      if (!out.empty()) die("one cut at a time");
      worker = a != "-cut"; learn = a == "--cut-worker"; out = next();
    }
    else {
      if (a == "-swap") a = next(); else if (a.find('=') == string::npos || a[0] == '-') die("unknown option %s",a.c_str());
      size_t k = a.find('=');
      if (!k || (k != string::npos && k+1 == a.size())) die("expected NAME=LIST");
      string name = k == string::npos ? "swap"+std::to_string(plans.size()+1) : a.substr(0,k);
      plans.emplace_back(versions.size(),k == string::npos ? a : a.substr(k+1)); versions.emplace_back(name);
    }
  }
  repeat::checkOptions();
  if ((only || cold) && (!samples || !out.empty())) die("-noise-only and -cold need -noise without -cut");
  if (cold > 10000) die("too many pauses");
  if (!cold) cold = noise::pauses;
  if (only && (runs || per || check || !trace.empty() || !repeat::depthOutput.empty() || versions.size()!=1+plans.size() || plans.size()>1))
    die("use -noise-only with at most one swap and no other experiments");
  if (repeat::seconds && (!out.empty() || runs || per || versions.size() != 1 || samples))
    die("run -loop separately from noise, cuts, timing tests and version comparisons");
  if (verify && argc != 4) die("cut verification must run alone");
  set<string> names;
  for (auto &v : versions) if (!names.insert(v.name).second) die("repeated version name %s",v.name.c_str());
  if (!trace.empty()) {
    const char *cap = getenv("MTL_CAPTURE_ENABLED"); if (!cap || strcmp(cap,"1")) die("-trace needs MTL_CAPTURE_ENABLED=1 in the environment");
  }
  if (!out.empty() && !worker) {
    int status = trim::parent(argv,env,out,samples); if (status || argc == 5+noiseArgs) return status;
    samples = 0;  // The worker has already run the requested diagnostics.
  }
  replayLock.acquire(job::lockPath(argv[0],argv[1]));
  const double start = CACurrentMediaTime();
  P = open((tape+"/pool.bin").c_str(),O_RDONLY); if (P < 0) die("no pool.bin in %s",tape.c_str());
  readIndex(tape+"/index.txt",step); if (!J.empty()) die("this is a compute step");
  readPass(); for (auto &[i,path] : plans) readSwap(versions[i],path);
  // Compile and draw only the requested shaders. No recorded warm-up first.
  if (only && !plans.empty()) versions.erase(versions.begin());
  if (samples && !only) noise::inputs.resize(draws.size());
  if (worker) { large = true; trim::selectTextures(); }
  for (const auto &s : repeat::splits) if (s.count > draws.size()) die("-parts %zu needs at least %zu draws, got %zu",s.count,s.count,draws.size());
  fprintf(stderr,"step %u, %ux%u, %zu draws, %zu pipelines, %zu pages, %zu textures\n",
          stepNo,pass.w,pass.h,draws.size(),pass.pipes.size(),S.mem.size(),S.tex.size());
  missing = unknown; g_keep = [NSMutableArray new];
  job::check(); D = MTLCreateSystemDefaultDevice(); Q = [D newMTL4CommandQueue]; A = [D newCommandAllocator]; C = [D newCommandBuffer];
  NSError *err = nil; R = [D newResidencySetWithDescriptor:[MTLResidencySetDescriptor new] error:&err];
  if (!D || !Q || !A || !C || !R) die("cannot start Metal 4: %s",reason(err));
  [Q addResidencySet:R]; setOnQueue = true;
  if (rehearse) return rehearsal(rehearse);
  outputs();
  if (!repeat::orders.empty() || !repeat::depthOutput.empty()) repeat::planDepth();
  budget(samples != 0);
  progress = "compiling pipelines"; stage("load-pipelines"); pipelines();
  progress = "loading buffers and textures"; beginLoading(); stage("load-buffers"); buffers(); contents(); endLoading();
  progress = "preparing the recorded pass"; relocate(); descriptor(); snapshots(); changes();
  progress = "comparing the recorded pass"; runningStage();
  fprintf(stderr,"ready in %.1f s, %zu outputs, %llu MB a snapshot, %llu gaps\n",CACurrentMediaTime()-start,outs.size(),outBytes>>20,g_bad);
  if (only && g_bad) { printf("INCOMPLETE, %llu gaps\n",g_bad); return 2; }

  restore();
  if (repeat::storeDepth) pass.desc.depthAttachment.storeAction = MTLStoreActionStore;
  render({},trace); snapshot(reference);
  if (repeat::storeDepth) pass.desc.depthAttachment.storeAction = MTLStoreActionDontCare;
  if (repeat::extraDepth.size()) repeat::saveDepth();
  if (!repeat::depthOutput.empty()) repeat::writeDepth();
  if (visibility) visBase.assign(counts(),counts()+visBefore.size());
  bool different, scatter = false;
  if (worker || verify) {
    different = trim::baseline((verify ? tape : out)+"/noise.txt",learn,samples);
    if (worker) {
      if (different || g_bad) fprintf(stderr,"no cut written, the pass must match and repeat outside the mask without gaps\n");
      else trim::worker(out);
    }
  } else {
    different = report(versions[0].name+" against the game",true);
    if (repeat::seconds && different) printf("The reference differs from the game. The loop checks against the recorded replay.\n");
    if (samples) {
      noise::Series series;
      scatter = series.measure(0,samples,cold);
      if (only) {
        job::check();
        if (g_bad) printf("INCOMPLETE, %llu gaps\n",g_bad);
        else puts("COMPLETE, noise measured");
        return g_bad ? 2 : 0;
      }
      scatter |= noise::diagnose(samples,series.warm,series.firstChange);
    } else {
      replay({}); scatter = report("recorded twice",false);
      if (repeat::seconds) return repeat::run(scatter);
    }
    different |= scatter;
    if (scatter) printf("The pass does not repeat. A differing prefix may be noise.\n");
  }
  for (size_t i=1; i<versions.size(); ++i) {
    replay({i});
    bool changed = report(versions[i].name+" against recorded",false);
    if (samples) {
      noise::Series series;
      different |= series.measure(i,samples,cold);
      different |= noise::diagnose(samples,series.warm,series.firstChange,i);
    }
    if (changed) { different = true; bisect(i); }
  }
  if (runs) times(runs);
  if (per) perDraw(per);
  if (check) selfCheck(scatter);
  job::check();
  if (g_bad) printf("INCOMPLETE, %llu gaps\n",g_bad);
  else printf("COMPLETE, %s\n",different ? "differences" : "the same");
  return g_bad ? 2 : different ? 1 : 0;
}
static void releaseDraw() {
  if (trim::journal) { fclose(trim::journal); trim::journal = nullptr; }
  if (g_bad) gapSummary();
  for (auto &s : repeat::slots) {
    for (auto t : s.draw) keepForRelease(t);
    for (auto t : s.secondRound) keepForRelease(t);
    keepForRelease(s.compare);
    s = {};
  }
  repeat::layout = nil; repeat::ignored = nil; repeat::mixedDepth = nil;
  repeat::resets.clear(); reference = nil;
  for (auto &c : repeat::clears) keepForRelease(c.desc);
  for (auto q : {pass.desc,repeat::second,repeat::finalPass,repeat::opening,repeat::middle,repeat::closing}) keepForRelease(q);
  repeat::clears.clear(); repeat::second = nil; repeat::finalPass = nil;
  repeat::opening = nil; repeat::middle = nil; repeat::closing = nil;
  keepForRelease(repeat::check); keepForRelease(repeat::busy); keepForRelease(repeat::discard);
  repeat::times = nil; repeat::check = nil; repeat::busy = nil; repeat::discard = nil;
  auto pipelines = [](Version &v) { for (auto &[key,p] : v.pipes) keepForRelease(p.state); };
  for (auto &v : versions) pipelines(v);
  pipelines(repeat::depthRound.version); repeat::depthRound.version.pipes.clear();
  for (auto &[key,d] : pass.depths) keepForRelease(d.state);
  pass.desc = nil; pass.depths.clear(); versions.clear(); compiler = nil;
}
int main(int argc, char **argv, char **env) {
  setvbuf(stdout,nullptr,_IOLBF,0); errorExit = 2;
  return replayMain(argc,argv,[&](int n,char **args){ return runTape(n,args,env); },releaseDraw);
}
