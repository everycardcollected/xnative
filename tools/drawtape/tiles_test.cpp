// CPU only. Pass -metal to print exactly the source supplied to Metal.
#include "tiles.h"
#include <cassert>
#include <cstdio>
#include <vector>
using namespace repeat;

static void cover(uint w, uint h) {
  uint cols = (w+15)/16, rows = (h+15)/16;
  std::vector<uchar> seen(w*h);
  for (uint t=0; t<cols*rows; ++t) for (uint c=0; c<8; ++c) for (uint i=0; i<32; ++i) {
    uint x = cellX(t%cols,c,i), y = cellY(t/cols,c,i);
    assert(tileAt(cols,rows,x/16,y/16,0) == t);
    assert((y%16)/4*2+(x%16)/8 == c);
    if (x < w && y < h) ++seen[y*w+x];
  }
  for (auto n : seen) assert(n == 1);
}
static void references() {
  // Eight runs, two layers, a partial tile and a row with spare bytes.
  for (uint n : {1,2,4,8,16}) {
    Grid g = {19,17,2,2,2,{{0,64,24*n,n},{0,8192,24*n,n}}};
    uchar base[16384] = {}, run[16384] = {}, skip[8] = {};
    for (uint i=1; i<8; ++i) {
      memset(run,0,sizeof(run));
      Plane p = g.image[i%2];
      uint x = (i%2)*8+7, y = (i/2)*4+3;
      assert(offset(p,x,y) == (24*y+x)*n);
      run[p.ref+offset(p,x,y)+n-1] = 1;
      run[64+offset(g.image[0],18,16)] = 1;
      run[64+offset(g.image[0],19,0)] = 1; // outside the pass
      ignoreChanges(g,1,base,run,skip);
    }
    assert(skip[4] == 0xfe && skip[7] == 1);
    for (uint i : {0,1,2,3,5,6}) assert(!skip[i]);
  }
}
static void masks() {
  Counts intact = countsOf(32*sampleCounts(false,true,true,true));
  Counts back = countsOf(32*sampleCounts(true,true,true,true));
  Counts zero = countsOf(12*sampleCounts(true,false,true,true));
  Counts mixed = countsOf(5*sampleCounts(true,true,false,true)+7*sampleCounts(true,false,true,true));
  assert(mark(intact) == '.' && intact.written == 32 && !intact.previous && !intact.zero);
  assert(mark(back) == 'b' && back.bad == 32 && back.previous == 32 && back.zero == 32);
  assert(mark(zero) == '0' && zero.bad == 12 && zero.zero == 12);
  assert(mark(mixed) == 'x' && mixed.bad == 12 && mixed.previous == 5 && mixed.zero == 7);
  for (uint a=0; a<256; ++a) for (uint b=0; b<256; ++b) {
    Counts cells[8] = {}; Shape s;
    s.add(cells);
    for (uint m : {a,b}) {
      for (uint i=0; i<8; ++i) cells[i] = m & (1u<<i) ? back : intact;
      s.add(cells);
    }
    assert(s.written == 2 && s.mask == (a|b) && s.same == (a == b));
  }
}
int main(int argc, char **argv) {
  if (argc == 2 && !strcmp(argv[1],"-metal")) { printf("%s%s%s",preamble,common,shaders); return 0; }
  cover(1120,624); cover(1,1); cover(19,17); cover(31,33);
  assert(tileAt(70,39,69,38,0) == 2729);
  references(); masks();
  puts("Tile, cell, reference and mask tests passed.");
}
