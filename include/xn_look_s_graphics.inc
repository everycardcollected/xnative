// Part of xn_look_xbs.h: the list of XNATIVE_LOOK_S_GRAPHICS=1, the places whose answer "Series S" gives Series X mode the game's own Series S
// graphics preset. One row a place, by its address in the table of xn_look_xbs_sites.inc. It is one place and cannot be split, so the switch is 0 or
// 1.
static const uint32_t kXnXbsGraphics[] = {
    // +0x5b56bcc, in the function +0x5b56bc0: a call of the PLATFORM NUMBER (+0x501ad20: 1 = Series S, 2 = Series X). The function compares the
    // answer with 2 and writes the preset mark at +0x6f0 of the settings object its second argument points to: 0xbeefbabe for 2 (Series X), else
    // 0xdeadbeef (Series S). Nothing else of the call is read there. With this one call answering 1 the game takes its Series S preset: sun shadow
    // map 1280x5120 for 2048x8192, lamp shadow maps 256, the ray pass 212 dispatches; about 3.5 of 38.8 ms a frame less. None of the other places
    // that ask carries any of it.
    0x5b56bcc,
};
