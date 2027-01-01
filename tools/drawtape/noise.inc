// Only stored target texels can enter a cut mask, and with -images those of images written through a shader:
// where several pixels write one texel the last one wins, which is chance. A page or a query always has to repeat.
namespace noise {
static constexpr int defaults = 24;
static constexpr int pauses = 4;
static bool images;
static bool counted(const Part &p) {
  if (p.target >= 0) return true;
  if (!images || outs[p.output].mem) return false;
  const Out &o = outs[p.output]; auto size = sizeAt(S.tex.at(o.k.t),o.k.level&255);
  return o.p.row%size.width == 0 && o.p.row*size.height == p.n;
}
struct Plane {
  const Part &part;
  size_t offset;
  Image image;
  const Out &out() const { return outs[part.output]; }
};
struct Targets {
  vector<Plane> planes;
  size_t length = 0;
  Targets() {
    for (const Part &p : parts) if (counted(p)) {
      const Out &o = outs[p.output];
      auto size = sizeAt(S.tex.at(o.k.t),o.k.level&255);
      size_t row = o.p.row, stride = row/size.width;
      if (!stride || stride*size.width != row || row*size.height != p.n) die("bad target layout for -noise");
      planes.push_back({p,length,{row,size.height,stride,{}}}); length += p.n;
    }
  }
  void save(vector<u8> &first) const {
    first.resize(length);
    for (const Plane &p : planes) memcpy(first.data()+p.offset,bytes(record_)+p.part.start,p.part.n);
  }
  bool differs(const vector<u8> &first) const {
    for (const Plane &p : planes)
      if (memcmp(first.data()+p.offset,bytes(record_)+p.part.start,p.part.n)) return true;
    return false;
  }
};

struct Survey : Targets {
  size_t noisy = 0, cost = 0;
  bool other = false;
  // The ordinary comparison has already made the first two recorded runs.
  // A barrier run needs its own first image, since it can differ consistently.
  void measure(int n, bool wait, bool list, size_t version = 0) {
    Run run{version}; run.wait = wait;
    vector<u8> first;
    if (wait) { replay(run); save(first); }
    for (int i=1; i<n; ++i) {
      progress = "noise after "+std::to_string(i)+" runs, "+std::to_string(noisy)+" changing texels";
      if (i>1 || wait) replay(run);
      for (Plane &p : planes) {
        const u8 *base = wait ? first.data()+p.offset : bytes(reference)+p.part.start;
        p.image.sample(base,bytes(record_)+p.part.start,[&](bool fresh) {
          noisy += fresh;
          cost += fresh ? 256 : 112;
          if (cost > 512ull<<20) die("over 512 MiB of distinct noisy values");
        });
      }
      if (!wait) {
        for (auto &p : parts) if (!counted(p) && memcmp(bytes(reference)+p.start,bytes(record_)+p.start,p.n)) other = true;
        if (visibility && memcmp(counts(),visBase.data(),visBase.size())) other = true;
      }
    }
    printf("%s: %zu changing target texels in %d runs\n",wait ? "all render stages wait between draws" : "recorded",noisy,n);
    if (other) puts("  pages, other textures or visibility counts also failed to repeat");
    if (!list) return;
    for (const Plane &p : planes) {
      const Out &o = p.out(); const Image &im = p.image;
      int64_t off = After.px.count(o.k) ? After.px.at(o.k).off : o.p.off;
      const u8 *base = wait ? first.data()+p.offset : bytes(reference)+p.part.start;
      vector<u8> game(im.stride);
      for (auto &[k,h] : im.changed) {
        pull(game.data(),im.stride,off < 0 ? -1 : off+(int64_t)(p.part.start-o.at+k));
        printf("  target %d slice %u plane %u x %zu y %zu, %zu values, %d/%d off mode, game value %s\n",
               p.part.target,o.k.slice,p.part.z,k%im.row/im.stride,k/im.row,h.other.size()+1,h.offMode(n),n,
               h.seen(game.data(),base+k,im.stride) ? "seen" : "absent");
      }
    }
  }
};

// The caller has just drawn this version once. Keep the recorded replay
// intact for comparisons with other versions and for the ordinary bisect.
struct Series : Targets {
  size_t warm = 0;
  int firstChange = 0;
  bool other = false;
  bool measure(size_t version, int n, int pauses, Survey *mask = nullptr) {
    if (!length) die("no stored target texels to measure");
    const string &name = versions[version].name;
    printf("Noise for %s, first replay separate, %d warm runs and %d after two seconds idle each\n",
           name.c_str(),n,pauses);
    vector<u8> base(outBytes), vis;
    auto saveBase = [&](const u8 *src) {
      if (outBytes) memcpy(base.data(),src,outBytes);
      if (visibility) vis.assign(counts(),counts()+visBefore.size());
    };
    saveBase(bytes(version ? record_ : reference));
    vector<map<size_t,Trials>> changes(planes.size());
    size_t cost = 0, sites = 0;
    auto sample = [&](int run) {
      const u8 *now = bytes(record_);
      for (size_t i=0; i<planes.size(); ++i) {
        const auto &p = planes[i];
        const u8 *a = base.data()+p.part.start, *b = now+p.part.start;
        // At startup the first warm image is still in the readback buffer.
        if (!run) std::swap(a,b);
        p.image.differences(a,b,[&](size_t k) {
          auto [it,fresh] = changes[i].try_emplace(k);
          sites += fresh;
          cost += (fresh ? 256 : 0)+it->second.add(run,b+k,p.image.stride);
          if (cost > 512ull<<20) die("over 512 MiB of noisy samples");
          if (run>0 && !firstChange) firstChange = run;
        });
      }
      for (auto &p : parts) if (!counted(p) && memcmp(base.data()+p.start,now+p.start,p.n)) other = true;
      if (visibility && memcmp(counts(),vis.data(),vis.size())) other = true;
    };
    Run run{version};
    replay(run); sample(0); saveBase(bytes(record_));
    for (int i=2; i<=n; ++i) {
      progress = name+" warm run "+std::to_string(i)+", "+std::to_string(sites)+" changing texels so far";
      replay(run); sample(i);
    }
    for (int i=1; i<=pauses; ++i) {
      progress = name+" after pause "+std::to_string(i)+", "+std::to_string(sites)+" changing texels so far";
      restore();
      // Restore submits GPU work. Pause after it completes and before rendering.
      double until = job::now()+2;
      while (job::now()<until) { job::check(); usleep(20000); }
      job::check(); render(run); snapshot(record_); sample(-i);
    }
    std::map<int,size_t> bad;
    for (size_t i=0; i<planes.size(); ++i) {
      const Plane &p = planes[i]; const Out &o = p.out(); const Image &im = p.image;
      int64_t off = After.px.count(o.k) ? After.px.at(o.k).off : o.p.off;
      vector<u8> game(im.stride);
      for (const auto &[k,h] : changes[i]) {
        job::check();
        auto r = h.count(n,pauses,bad);
        warm += r.warm != 0;
        if (mask) { ++mask->noisy; mask->planes[i].image.changed.try_emplace(k); }
        pull(game.data(),im.stride,off < 0 ? -1 : off+(int64_t)(p.part.start-o.at+k));
        auto g = h.values.find(string((const char *)game.data(),im.stride));
        bool baseMatches = !memcmp(game.data(),base.data()+p.part.start+k,im.stride);
        const char *seen = baseMatches || (g!=h.values.end() && g->second.warm) ? "seen in warm runs" :
                           g!=h.values.end() ? "seen only on startup or after a pause" : "absent";
        printf("  target %d slice %u plane %u x %zu y %zu, %zu values overall, warm %d values, %d/%d off mode, game value %s, first %s, paused %d/%d off mode\n",
               p.part.target,o.k.slice,p.part.z,k%im.row/im.stride,k/im.row,h.values.size()+1,r.distinct,r.warm,n,
               seen,r.startup ? "differs" : "matches",r.paused,pauses);
      }
    }
    int hit = 0, cold = 0;
    printf("  first replay, %zu texels off warm mode\n",bad[0]);
    for (int i=1; i<=pauses; ++i) {
      printf("  after pause %d, %zu texels off warm mode\n",i,bad[-i]);
      cold += bad[-i] != 0;
    }
    for (auto [i,k] : bad) if (i>0) { ++hit; printf("  warm run %d, %zu texels off warm mode\n",i,k); }
    printf("NOISE %s first=%zu texels warm=%d/%d runs (%zu texels) paused=%d/%d runs other=%s\n",
           name.c_str(),bad[0],hit,n,warm,cold,pauses,other ? "varies" : "stable");
    if (other) puts("  pages, other textures or visibility counts also failed to repeat");
    return sites || other;
  }
};

// A cut may restart with different snapshot offsets. Identify each texel by
// attachment and subresource, and never learn from a trial or the cut tape.
struct Mask {
  vector<std::pair<u64,size_t>> spans;
  void write(const string &path, const Survey &s) {
    std::ofstream f(path);
    f << stepNo << ' ' << s.noisy << '\n';
    for (const Plane &p : s.planes) for (auto &[k,h] : p.image.changed) {
      TKey t = p.out().k;
      f << p.part.target << ' ' << std::hex << t.t << std::dec << ' ' << t.level << ' ' << t.slice << ' '
        << p.part.z << ' ' << k%p.image.row/p.image.stride << ' ' << k/p.image.row << '\n';
    }
    f.close(); if (!f) die("cannot write %s",path.c_str());
  }
  void read(const string &path) {
    const bool was = images; images = true; Targets targets; images = was;
    std::ifstream f(path);
    u32 step; size_t n;
    if (!(f >> step >> n) || step != stepNo || n > targets.length) die("invalid mask %s",path.c_str());
    for (size_t i=0; i<n; ++i) {
      job::check();
      int target; TKey t; u32 z; size_t x,y;
      if (!(f >> target >> std::hex >> t.t >> std::dec >> t.level >> t.slice >> z >> x >> y)) die("short cut mask");
      auto it = std::find_if(targets.planes.begin(),targets.planes.end(),[&](const Plane &p) {
        TKey k = p.out().k;
        return target == p.part.target && t.t == k.t && t.level == k.level && t.slice == k.slice && z == p.part.z;
      });
      if (it == targets.planes.end()) die("cut mask names a missing target");
      auto &im = it->image;
      if (x >= im.row/im.stride || y >= im.height) die("cut mask outside target");
      u64 at = it->part.start + y*im.row + x*im.stride;
      if (!spans.empty() && at <= spans.back().first) die("cut mask out of order");
      spans.emplace_back(at,im.stride);
    }
    if (!(f >> std::ws).eof()) die("extra cut mask data");
    printf("cut ignores %zu noisy target texels, all other comparisons unchanged\n",spans.size());
  }
  // Only change the disposable comparison copy. Never modify an input or the reference.
  void apply() const {
    for (auto [at,n] : spans) memcpy((u8 *)record_.contents+at,bytes(reference)+at,n);
  }
};
static Mask mask;

static bool diagnose(int n, size_t normal, int firstChange, size_t version = 0) {
  if (!Targets().length) { puts("no stored target texels to test"); return false; }
  {
    Survey waited; waited.measure(n,true,true,version);
    printf("changing texels, %s warm %zu, with waits %zu\n",versions[version].name.c_str(),normal,waited.noisy);
  }
  const int trials = std::max(300,n);
  printf("Testing prefixes in order, up to %d runs each, stopping at the first difference.\n"
         "One in %d is visible. At %.2f%% independent chance of differing from run one, detection is 95%% per prefix.\n",
         trials,trials,100*(1-pow(.05,1./(trials-1))));
  Targets targets; vector<u8> first;
  int lap = 0;
  // Reuse a witnessed difference at the full length. If it was rare we
  // might otherwise miss it on a second visit to the very same prefix.
  map<size_t,int> witnessed;
  if (firstChange && !draws.empty()) witnessed[0] = firstChange;
  bool unstable = false;
  auto varies = [&](size_t end, const set<size_t> &excluded) {
    if (end == draws.size() && witnessed.count(excluded.size())) {
      lap = witnessed.at(excluded.size()); unstable = true; return true;
    }
    if (end && !(end%32)) fprintf(stderr,"noise: testing prefix %zu of %zu\n",end,draws.size());
    progress = "testing prefix "+std::to_string(end)+" of "+std::to_string(draws.size())+
               ", "+std::to_string(excluded.size())+" suspect draws found";
    Run run{version}; run.limit = end == draws.size() ? SIZE_MAX : end; run.excluded = &excluded;
    replay(run); targets.save(first);
    for (lap=2; lap<=trials; lap++) {
      replay(run);
      if (targets.differs(first)) {
        unstable = true;
        if (end == draws.size()) witnessed[excluded.size()] = lap;
        if (!end) printf("Even the empty prefix varies on run %d. Cannot attribute noise to a draw.\n",lap);
        return true;
      }
    }
    if (end == draws.size()) printf("remaining pass repeated %d times with %zu draws omitted\n",trials,excluded.size());
    return false;
  };
  auto found = [&](size_t end, size_t removed) {
    const Draw &d = draws[end-1]; const Note &note = d.note;
    printf("first varying prefix %zu (%zu draws kept), run %d, draw %zu line %u pipe %llx, n %08llx %016llx %016llx",
           end,end-removed,lap,end,ops[d.op].line,d.pipe,note.key,note.geom,note.pixel);
    if (pass.pipes.count(d.pipe)) {
      const Pipe &p = pass.pipes.at(d.pipe);
      for (int s=0; s<3; s++) if (p.lib[s] != "-") printf(" %s %s",p.stage(s),p.lib[s].c_str());
    }
    putchar('\n'); inputs.at(end-1).show();
  };
  size_t named = locate(draws.size(),varies,found);
  if (named == 8) puts("stopped after eight draws");
  else if (named && witnessed.count(named)) puts("the remainder varied, but no shorter prefix reproduced it");
  if (named) puts("A varying prefix identifies where noise becomes visible. An earlier draw may supply its inputs.");
  return unstable;
}
} // namespace noise
