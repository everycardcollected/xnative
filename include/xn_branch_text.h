// Include BRANCH_TEXT_VER in the cache key for Metal shaders whose jump tables need the current lane mask.
#pragma once
#include <stdint.h>
#include <stdlib.h>
enum { BRANCH_TEXT_VER = 1u };
static const uint64_t kXnBranchText[] = {   // in order, for the search
  0x0123c9553353bddbull, 0x01fdbb388631e3ecull, 0x0488068f259af691ull, 0x08453180c1d1a9faull,
  0x0a056ca3dbe69a31ull, 0x0be26b18905d962cull, 0x0f51c7c32ccc750aull, 0x126a1f1682c6c3a4ull,
  0x173113a454571c5cull, 0x178a85495780bb63ull, 0x17abf28d2e791f85ull, 0x1a990eb02570e162ull,
  0x1c1a30e4b37c3cf0ull, 0x210696e5d3a937f0ull, 0x21b4644c0debe3faull, 0x221d17f52108fde7ull,
  0x2360e365506741c9ull, 0x2458d99f558d97deull, 0x26402b2a0dbed628ull, 0x2693a3c3fdeb8ed4ull,
  0x2734c36888f79810ull, 0x2bc78318c58fb754ull, 0x2d11a1b90fb61c58ull, 0x2dc938217c7ec1f8ull,
  0x2fe3447bd0827551ull, 0x305ebb34212eaed0ull, 0x311ad76f858ceaa0ull, 0x314dd9f92bb85af2ull,
  0x32b06da572f3d11eull, 0x35c21362973f53c5ull, 0x3aa6601a05045681ull, 0x3acd630780dd07dbull,
  0x3b6f831cd397d84bull, 0x3c2a7e4d71808d43ull, 0x3c2d6f5e3b17c956ull, 0x3c4077496a1a7c50ull,
  0x3e91d10e9ed8a13dull, 0x3f0a0ba744140b1full, 0x4008f9894172fecaull, 0x43f15656bae27cdfull,
  0x46465e0fb22fd617ull, 0x46adff8797d16786ull, 0x4bb58559744edb9cull, 0x4c478c167e8b795cull,
  0x4c65b0f58c2b7e2bull, 0x4c7fa9e61eeadaf2ull, 0x4cfb06335ee1e186ull, 0x4d0b1bccb50a3284ull,
  0x4e8d23f183a1dae1ull, 0x5169ff91cd09173bull, 0x5275ea231a1ca892ull, 0x5295bcca6002bc45ull,
  0x52d3f62638a8a4a1ull, 0x5506353565b16d78ull, 0x565959471dcae0e0ull, 0x573502a6dbcb8ec5ull,
  0x5756b2bd9a5b9d33ull, 0x5aec20ea54b1eb13ull, 0x5d16a15ac594ab71ull, 0x5dc41edda2c1287eull,
  0x640e201493935934ull, 0x64451202a123c45dull, 0x661a9b8256f3f62bull, 0x6710c57eabc63042ull,
  0x67644e5f9d3f7f9dull, 0x67650a3a4db06a79ull, 0x693c83dc4b2a52bbull, 0x6ad67f2cbd0dcda1ull,
  0x6f27f2f228858215ull, 0x6fdb49e52e14d0d2ull, 0x73dbfa9571b56638ull, 0x74bfc7b60ad29dd4ull,
  0x779e67d4a8211c28ull, 0x7a62b3bfcfd8c3f6ull, 0x7af6a59eb5f79fc6ull, 0x830f4338b01f8b84ull,
  0x8491daa4544ba5b9ull, 0x85ca364c53d1f58full, 0x87aaeabe738de64bull, 0x89f9fb82703f8c17ull,
  0x8a35c59168332d49ull, 0x8ec5d880473e6a9aull, 0x8f23d705d2f27f1dull, 0x902539bb53eb1da0ull,
  0x90af140a0d3f204aull, 0x933bd8759e7e667bull, 0x93da5720d52da344ull, 0x9435a2ebed8fd1e6ull,
  0x9510345f12a6c31full, 0x97891a9527e0ceb9ull, 0x99c12e11e36c66c3ull, 0x9d2187b211bbc3feull,
  0x9d2757e2ef2dad89ull, 0x9e6e2d940b7a5b26ull, 0x9f5f2485e64f993eull, 0x9fc15adf36423a00ull,
  0xa3500bb648b038eeull, 0xa4191cff6ae5b600ull, 0xa4b908a7dd5489daull, 0xa5462bba2e2a5e0bull,
  0xa603cabcd0c9fa34ull, 0xa878081b10bcfe30ull, 0xa9468dcce2ae32e9ull, 0xaaaf77aaeedc77fdull,
  0xab44152f035f998aull, 0xac9d0cd676da0c28ull, 0xac9d5ad74bf7e3a1ull, 0xad3751536374bb4cull,
  0xaf83cf4d0af372eeull, 0xb1b145d1cfae3218ull, 0xb377e8e8ca0aaf4eull, 0xb4bba14954108852ull,
  0xb5796eb79d53f437ull, 0xb58d861a35e0a330ull, 0xb89d4eb7f97e796dull, 0xba827764b7726e56ull,
  0xbb136ffa5bb3310bull, 0xbc55719e8b048b93ull, 0xbcd6beb9609da3a2ull, 0xbda6574d9586ef39ull,
  0xbf3b45859731153bull, 0xbfaa07f053e6eacfull, 0xc126fb767a4d9e53ull, 0xc2a6f43cae8f9d23ull,
  0xc6f9376b20423e9full, 0xcdab7d352eac571cull, 0xcec1b3d848494d59ull, 0xcff7f614023d2a14ull,
  0xd017e46623eb4da7ull, 0xd2ac3fc1c70d81b1ull, 0xd50cda9ed6b4db67ull, 0xd58f261e90372055ull,
  0xd67cdb7f35fba20aull, 0xd6f7ace747ac5461ull, 0xd781d8068c5c081full, 0xd804d0cf0b557486ull,
  0xd897fc2b16242283ull, 0xd976cb65b5bd635eull, 0xd9d4888a372f2126ull, 0xdb57b68702923e19ull,
  0xdcf9de7de99c4484ull, 0xdcfc1e9998f011c2ull, 0xddc38054aa7b7014ull, 0xde242cde8b13cbb8ull,
  0xde6a782410bd6548ull, 0xdf0b497f297e5e96ull, 0xdf35b8e16870a145ull, 0xe008a29c770c36b9ull,
  0xe5f7fec4b76f9d5aull, 0xe7a8378a9bfa7d66ull, 0xe812f7002ea9256bull, 0xe8fa9475e1c095d7ull,
  0xe92ec6f8e4d5f083ull, 0xe94006a27d7ba0fcull, 0xe9c3b9544d8494ffull, 0xea646611c7f8d6e1ull,
  0xebfce4e7f7da6816ull, 0xec63cb504e99fe7cull, 0xf047b0173552547aull, 0xf06c85d08903892aull,
  0xf2585ce1fb1ec675ull, 0xf36e2a24e592c55dull, 0xf4e57ae09b812d22ull, 0xf88bf13a8d2e4b4dull,
  0xfba7d127303f00feull, 0xfc04eaa3e87cdcdbull, 0xfd126450b3490d95ull, 0xfd775dc56fb0010aull,
};
static inline int xnBranchText(uint64_t guest) {
  unsigned lo = 0, hi = sizeof kXnBranchText / sizeof *kXnBranchText;
  while (lo < hi) { const unsigned m = (lo + hi) / 2u; if (kXnBranchText[m] < guest) lo = m + 1u; else hi = m; }
  return lo < sizeof kXnBranchText / sizeof *kXnBranchText && kXnBranchText[lo] == guest;
}
