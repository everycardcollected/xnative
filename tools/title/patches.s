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
