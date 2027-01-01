#pragma once
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <vector>

// Count exact bit patterns, including signed zeros and NaNs. Keep only samples
// that differ from the first image. A pixel can first change on the last run.
namespace noise {
using Byte = unsigned char;
struct Histogram {
  std::map<std::string,int> other;
  int total = 0;
  bool add(const Byte *value, size_t stride) {
    ++total;
    auto [i,fresh] = other.try_emplace(std::string((const char *)value,stride),0);
    ++i->second; return fresh;
  }
  int offMode(int runs) const {
    int mode = runs-total;
    for (auto &[value,count] : other) mode = std::max(mode,count);
    return runs-mode;
  }
  bool seen(const Byte *game, const Byte *first, size_t stride) const {
    return !memcmp(game,first,stride) || other.count(std::string((const char *)game,stride));
  }
};
struct Image {
  size_t row, height, stride;
  std::map<size_t,Histogram> changed;
  // The key is the byte offset within one slice and depth plane.
  template<class Changed>
  void differences(const Byte *first, const Byte *now, Changed difference) const {
    for (size_t y=0; y<height; y++) {
      size_t start = row*y;
      if (!memcmp(first+start,now+start,row)) continue;
      for (size_t k=start; k<start+row; k+=stride)
        if (memcmp(first+k,now+k,stride)) difference(k);
    }
  }
  template<class Account>
  void sample(const Byte *first, const Byte *now, Account account) {
    differences(first,now,[&](size_t k) {
      auto [i,fresh] = changed.try_emplace(k);
      if (i->second.add(now+k,stride)) account(fresh);
    });
  }
};

// Warm runs are numbered 1..N. Use 0 for startup and negative numbers for
// runs after a pause. Only warm observations vote for the usual value.
struct Trials {
  struct Value { int warm = 0; std::vector<int> runs; };
  std::map<std::string,Value> values;
  size_t add(int run, const Byte *value, size_t stride) {
    auto [i,fresh] = values.try_emplace(std::string((const char *)value,stride));
    i->second.warm += run > 0;
    i->second.runs.push_back(run);
    return (fresh ? 144+stride : 0)+2*sizeof(int);
  }
  struct Result { int distinct = 1, warm = 0, paused = 0; bool startup = false; };
  // Count whole runs as well as texels. A rare first warm image must not
  // make every other run look bad. Break ties in favour of that first image.
  Result count(int n, int pauses, std::map<int,size_t> &bad) const {
    int base = n;
    Result r;
    for (const auto &[key,v] : values) {
      base -= v.warm;
      r.distinct += v.warm > 0;
    }
    const Value *mode = nullptr;
    int best = base;
    for (const auto &[key,v] : values)
      if (v.warm > best) { mode = &v; best = v.warm; }
    r.warm = n-best;
    if (mode) {
      r.startup = true; r.paused = pauses;
      for (int i=-pauses; i<=n; ++i) ++bad[i];
    }
    for (const auto &[key,v] : values) {
      if (mode && &v != mode) continue;
      for (int i : v.runs) {
        if (mode) { if (!--bad[i]) bad.erase(i); }
        else ++bad[i];
        if (!i) r.startup = !mode;
        if (i<0) r.paused += mode ? -1 : 1;
      }
    }
    return r;
  }
};

// A later draw can hide a difference. Test each prefix in order. Earlier
// prefixes are unchanged by removing a draw beyond their end.
template<class Varies, class Found>
size_t locate(size_t count, Varies varies, Found found) {
  std::set<size_t> excluded;
  if (varies(0,excluded)) return 0;
  size_t end = 1;
  while (end <= count) {
    if (excluded.count(end-1) || !varies(end,excluded)) { ++end; continue; }
    found(end,excluded.size());
    excluded.insert(end-1);
    if (excluded.size() == 8 || !varies(count,excluded)) break;
    // If removing the last draw exposes noise even though all the shorter
    // prefixes passed, a rare change escaped. Give them another trial.
    end = end == count ? 1 : end+1;
  }
  return excluded.size();
}
} // namespace noise
