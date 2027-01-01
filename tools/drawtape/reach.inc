// Inspect the game's addresses before relocation. A name here means that a
// binding overlaps an observed change. The tape cannot show which lanes read it.
namespace noise {
struct Reach {
  set<u64> pages;
  set<TKey> images;
  void address(u64 a, u64 length = 1) {
    if (!a || After.mem.empty() || peek(a)) return;
    for (auto &[g,w] : win) {
      u64 base = g*GIB + oldw[g];
      if (a-base >= GIB) continue;
      u64 va = g*GIB + (a-base);
      auto i = After.mem.lower_bound(va & ~(PAGE-1));
      for (; i != After.mem.end() && (i->first <= va || i->first-va < length); ++i)
        pages.insert(i->first);
      return;
    }
  }
  void texture(u64 id) {
    if (!id) return;
    auto it = S.view.find(id); if (it == S.view.end()) return;
    const View &v = it->second;
    for (auto i=After.px.lower_bound({v.root,0,0}); i!=After.px.end() && i->first.t==v.root; ++i) {
      TKey k = i->first;
      if ((k.level&255)-v.l0 >= v.ln || k.slice-v.s0 >= v.sn) continue;
      if (k.level>>8 && (k.level>>8 == 2) != (v.fmt == MTLPixelFormatX32_Stencil8)) continue;
      images.insert(k);
    }
  }
  void heap(u64 a, u64 n) {
    if (!n || !covered(a,n*sizeof(Heap3))) return;
    const Heap3 *h = (const Heap3 *)peek(a);
    for (u64 i=0; i<n; i++) {
      address(h[i].va,h[i].meta); texture(h[i].num);
    }
  }
  void print(const char *what) const {
    printf("  %s",what);
    if (pages.empty() && images.empty()) printf(" none");
    for (auto a : pages) printf(" page %llx",a);
    for (auto k : images) printf(" texture %llx level %u slice %u%s",k.t,k.level&255,k.slice,
                                k.level>>8 == 2 ? " stencil" : k.level>>8 ? " depth" : "");
    putchar('\n');
  }
};
struct Inputs : Reach {
  bool window = false;
  set<const Reach *> dynamic;
  void stage(const Note &note, int s, Op **a) {
    if (note.msc[s]) {
      u64 top = a[2]->a[2];
      auto it = std::find_if(J.begin(),J.end(),[&](const Job &j){return j.top == top;});
      if (it == J.end()) return;
      const Job &j = *it;
      const u64 *p = (const u64 *)peek(top);
      for (int i=0; i<8; ++i) address(p[i]);
      u64 base = j.res;
      if (j.global) {
        if (!covered(p[0],109*4)) return;
        const u32 *words = (const u32 *)peek(p[0]);
        base += 24ull*words[107];
        // msc_bind_stage puts the read and write views first, followed by
        // 1024 memory windows. The ring after them also holds other draws.
        if (covered(p[0],110*4)) {
          u64 rows = 2ull*words[109];
          static map<std::pair<u64,u64>,Reach> heaps;
          auto [h,fresh] = heaps.try_emplace(std::make_pair(j.res,rows));
          if (fresh) h->second.heap(j.res,rows);
          dynamic.insert(&h->second);
          window |= covered(j.res+rows*24,1024*24);
        }
      }
      heap(base,j.nres);
    } else {
      const GpuEnv &e = *(const GpuEnv *)peek(a[0]->a[2]);
      address(e.user); address(e.reserved); window |= e.window != 0;
      if (!s && e.reserved && (e.group_base[0]&3)) {
        u64 arg; memcpy(&arg,e.dispatch,8); address(arg,20);
      }
      if (e.views && e.nviews) {
        static map<std::pair<u64,u32>,Reach> views;
        auto [v,fresh] = views.try_emplace(std::make_pair(e.views,e.nviews));
        if (fresh && covered(e.views,sizeof(GpuViewRow)*e.nviews)) {
          auto row = (const GpuViewRow *)peek(e.views);
          for (u32 i=0; i<e.nviews; ++i) { v->second.texture(row[i].read); v->second.texture(row[i].write); }
        }
        dynamic.insert(&v->second);
      }
      if (!note.slots[s]) return;
      const Slot *slots = (const Slot *)peek(a[1]->a[2]);
      for (u32 i=0; i<note.slots[s]; i++) {
        const Slot &slot = slots[i]; if ((slot.flags&3) != 1) continue;
        if (slot.kind() == 2) { texture(slot.a); texture(slot.b); }
        else if (slot.kind() != 3) { address(slot.a,slot.len); address(slot.b,slot.len); }
      }
    }
  }
  void draw(const Op &o) {
    const auto a = o.a;
    if (o.draw == 'x') address(a[3],a[4]);
    if (o.draw == 'y') { address(a[2],a[3]); address(a[4],20); }
    if (o.draw == 'i') address(a[0],12);
    if (o.draw == 'q') address(a[1],16);
  }
  void show() const {
    print("changed resources named by arguments, indices or descriptors");
    for (auto r : dynamic) r->print("possible through dynamic heap or view indexing");
    if (window && !After.mem.empty()) {
      printf("  possible through the guest window");
      for (auto &[a,off] : After.mem) printf(" page %llx",a);
      putchar('\n');
    }
  }
};
static vector<Inputs> inputs;
} // namespace noise
