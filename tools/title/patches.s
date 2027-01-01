# Edits to the title's code, one group per patch name. tools/title/gen.py assembles this into
# src/app/xn_title_patch_code.inc; each `at` becomes one edit at that RVA.
.intel_syntax noprefix

.macro at name, rva
  .section .at.\name\().\rva, "ax"
  .Lat_\rva\():
.endm
#define T_(here, rva) rip + .Lat_##here - 0x##here + 0x##rva
#define T(here, rva) T_(here, rva)

# real-step: the timers' least step is 1 over the console's frame rate (1/30 s, +0x6849844), because there the game is held to that rate. Here it
# is not, and every frame shorter than 1/30 s would still move the world by 1/30 s: 1.4 times too fast at 42 FPS. Both places that apply it
# read the title's other least step instead (1/3000 s, +0x6847660), which it uses itself without a frame rate to keep.
at real_step 222605a
  vmovss xmm4, dword ptr [T(222605a, 6847660)] # the timer update +0x2226040
at real_step 2226854
  vmovss xmm1, dword ptr [T(2226854, 6847660)] # the copy of it in its caller, for the timer +0xa958358

# New code stands behind the title's own: .text's bytes in the file end at +0x5f40a00, the rest of that page (to +0x5f41000) is zero and may be run.
# What it counts stands in the zero bytes behind .data (+0xabce400, XnTpStat in xn_title_patch.h).
.macro to op, here, target            # a branch from the block at `here` to an RVA of the title
  \op .Lat_\here - 0x\here + 0x\target
.endm
#define STAT_SEARCH_ENDED  abce400

# end-search: +0x50eb750 looks up an object in the table of what the frame draws: groups of 16 places, one after the other until the key is met.
# It has no way out for a key that is not there. The title's other search of the table (+0x56c6340) ends at a group with a place that was
# never used (0x80; nothing takes out a single object, only the whole table is cleared, +0x55bfa00). Here too, and after all groups of a table without such a place.
at end_search 50eb80a
  to jmp, 50eb80a, 5f40a80
at end_search 50eb9d1
  to jmp, 50eb9d1, 5f40aa0
  .byte 0x66, 0x90
at end_search 5f40a80
  vpbroadcastb xmm0, xmm0                      # what the jump stands on
  xor   r13d, r13d                             # groups left behind; the title sets r13 only after a hit
  cmp   r10d, -1                               # groups - 1: there is no table
  to je, 5f40a80, 5f40ae0
  to jmp, 5f40a80, 50eb80f
at end_search 5f40aa0
  lea   r11, [rax + rax*8]
  shl   r11, 4
  vmovdqu xmm1, xmmword ptr [rdx + r11]
  vpsignb xmm1, xmm1, xmm1                     # only 0x80 stays below 0
  vpmovmskb r11d, xmm1
  test  r11d, r11d
  to jne, 5f40aa0, 5f40ae0
  inc   r13d
  cmp   r13d, r10d
  to ja, 5f40aa0, 5f40ae0                      # every group was looked at
  inc   eax                                    # what the jump stands on
  to jmp, 5f40aa0, 50eb80f
at end_search 5f40ae0
  lock inc dword ptr [T(5f40ae0, STAT_SEARCH_ENDED)]
  to jmp, 5f40ae0, 50eb910                     # the function's own way out with nothing to draw
