// Processor-only tests for the comparisons and draw search.
#include "noise.h"
#include <cassert>
#include <vector>

int main() {
  using namespace noise;
  Byte base[16] = {}, now[16] = {};
  Image image{8,2,4,{}};
  int values = 0, pixels = 0;
  auto sample = [&] {
    image.sample(base,now,[&](bool fresh){ ++values; pixels += fresh; });
  };
  sample(); assert(!pixels);
  now[15] = 128; sample(); sample(); sample();
  now[15] = 0; now[12] = 1; now[4] = 2; sample();
  assert(pixels == 2 && values == 3);
  auto &a = image.changed.at(12), &b = image.changed.at(4);
  assert(a.offMode(6) == 3 && b.offMode(6) == 1);
  assert(a.seen(base,base,4) && a.seen(now+12,base,4) && !a.seen(now+4,base,4));
  assert(a.other.size() == 2 && b.other.size() == 1);
  now[12] = 0; now[15] = 128;
  assert(a.seen(now+12,base,4));

  // Startup is the only outlier. Pauses don't get a vote in the warm mode.
  std::map<int,size_t> bad;
  Trials t;
  t.add(0,now+12,4);
  auto r = t.count(1000,4,bad);
  assert(r.startup && !r.paused && !r.warm && r.distinct==1 && bad.size()==1 && bad.at(0)==1);
  t.add(-1,now+12,4); t.add(-3,now+12,4);
  t.add(1000,now+4,4); bad.clear(); r = t.count(1000,4,bad);
  assert(r.startup && r.paused==2 && r.warm==1 && r.distinct==2 && bad.size()==4 && bad.at(1000)==1);
  // Run one is exceptional. The other warm runs agree with startup.
  bad.clear();
  Trials u;
  for (int i : {-2,0,2,3,4}) u.add(i,now+12,4);
  r = u.count(4,2,bad);
  assert(!r.startup && r.paused==1 && r.warm==1 && r.distinct==2 && bad.size()==2);
  u.count(4,2,bad);
  assert(bad.at(-1)==2 && bad.at(1)==2);
  Trials tie;
  for (int i : {-1,0,2}) tie.add(i,now+12,4);
  bad.clear(); r = tie.count(2,1,bad);
  assert(r.startup && r.paused==1 && r.warm==1 && bad.size()==3 && !bad.count(1));

  std::vector<size_t> found;
  auto name = [&](size_t end, size_t removed) {
    assert(removed == found.size()); found.push_back(end);
  };
  // Draw three hides the noise from draw two. Draw five adds its own.
  size_t n = locate(7,[](size_t end, const std::set<size_t> &skip) {
    return (end == 2 && !skip.count(1)) || (end >= 5 && !skip.count(4));
  },name);
  assert(n == 2 && found[0] == 2 && found[1] == 5);
  found.clear();
  assert(locate(4,[](size_t,auto &){ return false; },name) == 0);
  assert(locate(4,[](size_t,auto &){ return true; },name) == 0);
  assert(locate(12,[](size_t end,auto &skip){ return end > skip.size(); },name) == 8);
  assert(found.front() == 1 && found.back() == 8);
}
