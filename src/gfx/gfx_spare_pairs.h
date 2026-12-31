// Prebuild a fallback for these guest shader pairs because native binding can reject their descriptors.
#ifndef GFX_SPARE_PAIRS_H
#define GFX_SPARE_PAIRS_H
#include <stdint.h>
static const uint64_t kSparePairs[][2] = {
    {0x0c31b7323c6dd81dull, 0x310d7d1b83a678d2ull},
    {0x0c31b7323c6dd81dull, 0x6a3e0b1609c52f98ull},
    {0x1f6db13480c0b6bfull, 0x0717386786feca75ull},
    {0x1f6db13480c0b6bfull, 0xf5aa06638c5ef71full},
    {0x233ab72b8f87fb18ull, 0xb838512574963419ull},
    {0x2bdf80be7a484f14ull, 0x474308986faf3eccull},
    {0x2bdf80be7a484f14ull, 0x511b0a07f14c1847ull},
    {0x3d97236d73a4b31eull, 0xb838512574963419ull},
    {0x3d97236d73a4b31eull, 0xf138ca2cab9b3b4bull},
    {0x3deeb09aa8db659dull, 0x36e856c341a04ea5ull},
    {0x3deeb09aa8db659dull, 0xb7f8c020cc65d6ceull},
    {0x42a649f6de157992ull, 0xc927bb96649eb6c2ull},
    {0x4abc5a7119a7d513ull, 0x36e856c341a04ea5ull},
    {0x4abc5a7119a7d513ull, 0xb7f8c020cc65d6ceull},
    {0x5017b325e5c36df2ull, 0x39b5b60382fd010full},
    {0x5017b325e5c36df2ull, 0x8b225085656359baull},
    {0x587d1a8129332aacull, 0xa0398041c9e0b804ull},
    {0x7adbaedab644329bull, 0x8622da733603d0ffull},
    {0x89e4d4fe7bf1a575ull, 0x310d7d1b83a678d2ull},
    {0x89e4d4fe7bf1a575ull, 0x6a3e0b1609c52f98ull},
    {0x89e4d4fe7bf1a575ull, 0xdb3e349ed89eb5e6ull},
    {0x9dd688108f12d4caull, 0x4e745c171d5512aaull},
    {0x9dd688108f12d4caull, 0xcfced4bf4baa7dfdull},
    {0xcfbd1153f8bb92d4ull, 0x314c55fd496844c6ull},
    {0xcfbd1153f8bb92d4ull, 0x4e745c171d5512aaull},
    {0xcfbd1153f8bb92d4ull, 0xcfced4bf4baa7dfdull},
    {0xf75dd4f0a0cb6833ull, 0x5967f25070946471ull},
    {0xf75dd4f0a0cb6833ull, 0x97e6a5a1aef0b146ull},
};
static inline int gfxSpareListed(uint64_t geometry, uint64_t pixel) {
  for (unsigned i = 0; i < sizeof kSparePairs / sizeof *kSparePairs; i++)
    if (kSparePairs[i][0] == geometry && kSparePairs[i][1] == pixel) return 1;
  return 0;
}
#endif
