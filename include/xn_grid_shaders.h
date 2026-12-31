// The game's two pixel shaders that sort lamps and fog shapes into the grid of light tiles. They are drawn without any target, one pixel a cell
// (35x20 at 1080p render size), and everything they write may be repeated and may come in any order:
// c6e7c24c4979fc23  light tiles: four atomic ORs of bits and an atomic smallest and largest into buffers, an atomic largest into an image, one
// constant stored into an image
// 68c70ffa32ba57f3  fog cells: four atomic ORs into images, no other store
// So their triangles may be spread over the layers of the pass (GRID_LAYERS, src/exec/xn_grid_layers.inc): what they leave in memory is the same.
#ifndef XN_GRID_SHADERS_H
#define XN_GRID_SHADERS_H
#include <stdint.h>
static inline int xnGridShader(uint64_t pixel_hash) { return pixel_hash == 0xc6e7c24c4979fc23ull || pixel_hash == 0x68c70ffa32ba57f3ull; }
#endif
