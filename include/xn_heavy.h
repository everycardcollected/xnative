// xn_heavy.h: the heavy shaders that get shorter forms of their own from the translator, one row each. This is the only place where such a form is switched on for a single shader.
// The translator still writes the code; a row only says which of its passes run for this shader. A row counts only for exactly the program it was checked with: the id is the hash of the game's code (gfxHash) and
// the row holds its length and the start of its SHA-256 as well. Any other program, and a changed one, gets today's form.
// XNATIVE_HEAVY=1: on. Off by default: with a shader pack these shaders come from there. The switches for all shaders (XNATIVE_ONE_LANE, XNATIVE_ROUNDS, XNATIVE_PROVEN, XNATIVE_FORMAT_TABLE) work as before, with or without it.
// XNATIVE_HEAVY_NOT=<first 8 digits>[,...]: with the table on, leaves these rows out, for a comparison.
// The passes go into the cache key through the options themselves (gfx_pso.c stageKey), so a row asks for the very file that the global switch would make.
// A new row: the program's numbers from tools/shaders/heavy_row.py HASH, the passes, why they are wanted, and the check: same bytes as today's form on which recorded steps. on = 0 keeps a row that waits for something.
// A new pass: an option bit of its own in shader.h, or, for compute programs, whose bits have run out, a bit SHADER_FORM_* there (raise FORMS_VER in gfx_pso.c when the output of one of those changes).
#pragma once
#include <CommonCrypto/CommonDigest.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "shader.h"
#include "xn_heavy_on.h"
typedef struct {
  uint64_t id, sha;       // hash of the game's code; first 8 bytes of its SHA-256
  uint32_t bytes;         // length of the game's code
  uint8_t stage, on;      // ShaderStage; 0: the row waits
  uint32_t opts, forms;   // SHADER_OPT_* of this stage; SHADER_FORM_* (compute only)
  const char *why, *check;
  uint32_t facts;         // SHADER_FORM_* of a SECOND form, beside the general one of opts and forms (which may be 0: today's). 0: no second form
} XnHeavy;
// A row with facts: the second form is right only while the shader's line in src/gfx/form_facts.tsv holds. The precompile and the game make both from the game's code, each under its own key; the check picks one before
// each dispatch, and the general form runs where a fact fails or the second form isn't ready (exec_form_facts.inc). The general form never holds one of these passes.
enum { XN_HEAVY_FACTS = SHADER_FORM_RT_STATED };   // the passes that rest on form_facts.tsv
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wmissing-field-initializers"   // most rows end before facts
static const XnHeavy kXnHeavy[] = {   // in order of the id
  {0x0123c9553353bddbull, 0x625edd7eb5982f3aull, 9980, SHADER_STAGE_COMPUTE, 1, 0, SHADER_FORM_TEXT,
   "comes out as Metal text: branches with a shared end, and six single bytes written through a descriptor in memory", "same bytes as today's form on drive14-4 step 4 (gap-eleven-8, gap-eleven-10); on cdf-3-full and cdf-4-full it writes nothing. 0.0436 ms, before 0.0616, pack 0.0320. The rules themselves: make nest, test_put_direct_gpu"},
  {0x0a7f019b4a473adfull, 0x727f287eb05d4f0dull, 6436, SHADER_STAGE_COMPUTE, 1, SHADER_OPT_ONE_LANE | SHADER_OPT_PLAIN_MUL | SHADER_OPT_FORMAT_TABLE, 0,
   "asks only its own lane; formats known only at run time. The one-lane proof refuses it (a loop mask that stands twice)",
   "libraries the same as the ones timed; today's form, which it is held against, equals the game's own maths for the motion words, 2,550 of 2,550 (computed on the CPU without the translator); the pack's 0 there is its own changed order"},
  {0x0a996e183a0695e6ull, 0x8d02ef344f64ced8ull, 11260, SHADER_STAGE_COMPUTE, 1, 0, SHADER_FORM_RT_ALL, "its rays never compared with version 73 on a recording: every triangle from the query, as up to version 73 (see bbcbacae)", "text only"},
  {0x12eeb1144e0f2c67ull, 0x7ae2618db7112014ull, 7888, SHADER_STAGE_COMPUTE, 1, 0, SHADER_FORM_RCP,
   "temporal step of the see-through layer: a fade that must reach exactly 0 and the old picture's place, x/w, at the edge of a texel. Apple's quick 1/x tips both: single texels black or with the old colour",
   "NOT the same bytes as without the row, that is the point. Recorded step eve-21, 698,880 texels, against our text with exact maths: 63 texels over 1% off before, none now, 1 value off by a last place (pack: 523 over 1%); with one of the four divisions exact 47 are left (te-3). 0.0305 to 0.0325 ms, pack 0.0345. One recording only"},
  {0x15546cd6b0b8be27ull, 0xab873d1f28186e0eull, 61564, SHADER_STAGE_COMPUTE, 1, SHADER_OPT_PROVEN | SHADER_OPT_FORMAT_TABLE, SHADER_FORM_OWN,
   "questions to the wave that are the lane's own; with once and cut as well it is slower than with this alone (gap-teach-s5: .474 to .505 ms, general form)", "same bytes as the recorded library on drive14-4 step 4 and on every other recorded step that plays it, on noise too, 67,142 values in one job (gap-teach-s6, gap-teach-b1). .423 to .402 ms in the form with fixed formats, pack .433; window server busy"},
  {0x18a7fa33f0483ed0ull, 0x44b663425c78a3d9ull, 11192, SHADER_STAGE_COMPUTE, 1, SHADER_OPT_PROVEN, SHADER_FORM_JOIN | SHADER_FORM_SLOTS | SHADER_FORM_FIRST,
   "sun shadow: the whole of it stands twice, for two sets of lanes. ms on drive14-2: .050 to .041, with its line .035; times disturbed, but alike in three runs (gap-probes-f1 to f3). With the slot table in constant memory and the first lane known beforehand, with the line, drive14-2 and drive14-3: today .049 and .055, now .031 and .031 (pack .049 and .055); gap-fog-s7v, in turns, window server busy in 6 of 21 readings but little scatter", "same bytes as today on drive14-2 and drive14-3, on noise too, and with bit 0x20 of the flag word forced, which no recording reaches, for all lanes and for half of them, there with SLOTS and FIRST too (gap-fog-force; two controls that have to differ do); lane simulator: 512 of 512 made-up cases the same (make join). SLOTS and FIRST: same bytes on both, on noise too (gap-fog-s7n); make test_first"},
  {0x19305c23ea1aba1dull, 0x3cc36a6c4fc07385ull, 15024, SHADER_STAGE_COMPUTE, 1, 0, SHADER_FORM_RT_ALL, "its rays never compared with version 73 on a recording: every triangle from the query, as up to version 73 (see bbcbacae)", "text only"},
  {0x1c860759cd539930ull, 0xfe22b7674b3c277full, 4460, SHADER_STAGE_COMPUTE, 1, SHADER_OPT_ONE_LANE | SHADER_OPT_PLAIN_MUL | SHADER_OPT_FORMAT_TABLE, 0,
   "asks only its own lane; formats known only at run time. The one-lane proof refuses it (an if with two sides)", "same bytes on s1c86-2 step 2, 0.0177 ms, pack 0.0163"},
  {0x264c58073d49c934ull, 0x40d43392737fde82ull, 2312, SHADER_STAGE_COMPUTE, 1, SHADER_OPT_ROUNDS | SHADER_OPT_PROVEN, 0,
   "a barrier in a loop that every wave leaves at its own time: Metal text without it; its barrier needs no fence for the whole device (airfence.h)", "PROVEN on top of ROUNDS: the same bytes on hair-new step 3, on noise too, 0.0296 ms against 0.0345, pack 0.0314 (gap-teach-t3, window server busy, doubled entries within 1%). ROUNDS: NOT the same bytes as the Metal text: made-up strands, 3,440,028 halves, 2,890 one or two steps of a half apart in divisions, sines and tangents (hair.md). 0.156 ms, before 1.194, pack 0.125"},
  {0x276da6ef3ac9ac81ull, 0xe766ed86883dfae2ull, 14028, SHADER_STAGE_COMPUTE, 1, 0, SHADER_FORM_RT_ALL, "its rays never compared with version 73 on a recording: every triangle from the query, as up to version 73 (see bbcbacae)", "text only"},
  {0x2f6b569e2d5bc92eull, 0xe6397c0d24b9f00dull, 14964, SHADER_STAGE_COMPUTE, 1, SHADER_OPT_PROVEN | SHADER_OPT_FORMAT_TABLE, SHADER_FORM_ONCE | SHADER_FORM_OWN | SHADER_FORM_CUT,
   "many reads through the same few descriptors out of memory, and questions to the wave that are the lane's own", "same bytes as today's form on drive14-4 step 4, and on cdf-3-full step 3 and cdf-4-full step 4 where they run it (gap-eleven-5); the rules themselves: make dxil_once, make dxil_alone. drive14-4 step 4: 0.0691 ms, before 0.0847, pack 0.0782 (gap-eleven-5, all forms in turns, Mac not quiet)"},
  {0x337729bd421114c0ull, 0x100f271195597875ull, 11964, SHADER_STAGE_COMPUTE, 1, SHADER_OPT_PROVEN | SHADER_OPT_FORMAT_TABLE, SHADER_FORM_ONCE | SHADER_FORM_OWN | SHADER_FORM_CUT,
   "many reads through the same few descriptors out of memory, and questions to the wave that are the lane's own", "same bytes as today's form on drive14-4 step 4, and on cdf-3-full step 3 and cdf-4-full step 4 where they run it (gap-eleven-5); the rules themselves: make dxil_once, make dxil_alone. drive14-4 step 4: 0.0478 and 0.0500 ms, before 0.0571 and 0.0603, pack 0.0502 and 0.0532 (gap-eleven-5, all forms in turns, Mac not quiet)"},
  {0x3cf48ec5646830d2ull, 0xf71a0c03c8ed8913ull, 15076, SHADER_STAGE_MESH, 1, SHADER_OPT_ALONE, 0,
   "one console lane a thread, proven by the translator", "simulated on the CPU against today's form: together with the two others 962 made-up cases the same, 0 different, 538 too long (pixels.md); not on recorded data, no step with mesh programs is recorded"},
  {0x3f3ccb17f6a37f03ull, 0x83a29e9f3e903674ull, 18460, SHADER_STAGE_MESH, 1, SHADER_OPT_ALONE, 0,
   "one console lane a thread, proven by the translator", "simulated on the CPU against today's form: together with the two others 962 made-up cases the same, 0 different, 538 too long (pixels.md); not on recorded data, no step with mesh programs is recorded"},
  {0x3fa00465ccf80dbfull, 0x486f5dd0f3d5f646ull, 78880, SHADER_STAGE_COMPUTE, 1, SHADER_OPT_PROVEN | SHADER_OPT_FORMAT_TABLE, SHADER_FORM_ONCE | SHADER_FORM_OWN | SHADER_FORM_CUT,
   "many reads through the same few descriptors out of memory, and questions to the wave that are the lane's own", "same bytes as today's form on drive14-4 step 4, and on cdf-3-full step 3 and cdf-4-full step 4 where they run it (gap-eleven-5); the rules themselves: make dxil_once, make dxil_alone. drive14-4 step 4: 0.232 ms, before 0.309, pack 0.274 (gap-eleven-5, all forms in turns, Mac not quiet)"},
  {0x44296406395575e3ull, 0x0002a7296b3c4686ull, 9976, SHADER_STAGE_COMPUTE, 1, 0, SHADER_FORM_RT_ALL, "its rays never compared with version 73 on a recording: every triangle from the query, as up to version 73 (see bbcbacae)", "text only"},
  {0x462ec7020ab5b00aull, 0x3b6920fed5d4c15full, 5320, SHADER_STAGE_COMPUTE, 1, 0, SHADER_FORM_RT_ONLY_HIT,
   "both ray loops only ask whether anything is hit: one any-hit question each", "same bytes as today's form with -scramble on city12-3 step 1 (jobs 8, 17) and cdf-3 step 3 (jobs 10, 19), also with the written values swapped (gap-lights-t10). 0.047 and 0.034 ms, before 0.110 and 0.041, pack 0.038 and 0.023. The second form, stated formats: same bytes 20 times each on drive14-2 and drive14-3 and once on cdf-3, noise too (gap-stated-1), .0426 to .0408 ms", SHADER_FORM_RT_STATED},
  {0x468112bca16dde74ull, 0x04fb3cc597bad3f4ull, 8648, SHADER_STAGE_COMPUTE, 1, 0, SHADER_FORM_RT_ALL, "its rays never compared with version 73 on a recording: every triangle from the query, as up to version 73 (see bbcbacae)", "text only"},
  {0x481f8423c6a7d072ull, 0x04ce77877e2eba40ull, 11136, SHADER_STAGE_COMPUTE, 0, SHADER_OPT_PROVEN, SHADER_FORM_JOIN,
   "sun shadow: the whole of it stands twice, for two sets of lanes. Waits for its timing (gap-fog-s7c)", "joined against unjoined in the lane simulator: 512 of 512 made-up cases the same (make join), but that covers the console code and not the finished library; recorded steps with the recorded slot table laid out right: gap-fog-s7d"},
  {0x491a830291ac648dull, 0x3b375136e6171e34ull, 16444, SHADER_STAGE_COMPUTE, 1, 0, SHADER_FORM_RT_ALL, "its rays never compared with version 73 on a recording: every triangle from the query, as up to version 73 (see bbcbacae)", "text only"},
  {0x4de7b558ea7333cfull, 0xc1de40ef45b9a3d9ull, 16452, SHADER_STAGE_COMPUTE, 0, SHADER_OPT_PROVEN, SHADER_FORM_JOIN,
   "sun shadow: the whole of it stands twice, for two sets of lanes. Waits for its timing (gap-fog-s7c)", "joined against unjoined in the lane simulator: 512 of 512 made-up cases the same (make join), but that covers the console code and not the finished library; recorded steps with the recorded slot table laid out right: gap-fog-s7d"},
  {0x4e0ef3bd6864cda7ull, 0xee98fc5fd5f73e11ull, 22076, SHADER_STAGE_COMPUTE, 1, 0, 0,
   "buffers with a stated format and shape: one comparison and one access", "only together with the search rule (kXnRtBranch in xn_rt_shaders.h): then 0 of 192 repeated comparisons differ on drive14-2 and drive14-3 (gap-probes-e3) and 0 of 80 (gap-stated-3), where today's own form differs from itself in 2 of 100. With stated formats and without the search rule 12 of 112 and 8 of 80 wrote a wrong field for a group of lanes: never that way (XNATIVE_RT_BRANCHES=0 needs this row off). Cause open; after any change of the text repeat it 100 times", SHADER_FORM_RT_STATED},
  {0x5494e3e45f0bf0dbull, 0x4f1feba37aead767ull, 7840, SHADER_STAGE_COMPUTE, 1, SHADER_OPT_PROVEN, SHADER_FORM_CONST,
   "one console lane a thread, proven by the translator; constant buffers in constant memory: 126 registers and 112 bytes of spill before, 103 and none after",
   "the hand-made libraries of both steps: same bytes as today's form on cdf-4 step 4 and drive14-4 step 4 (gap-const-1, gap-lane-12), .170 -> .146 ms for the constant memory, pack .104. The translator's own library: same bytes as today's form on the recorded data of cdf-4 and drive14-4 step 4, and on noise with drive14-4, 0 values differ (gap-lane-14, whose times were disturbed and don't count)"},
  {0x6123cde44945402aull, 0x815eb148e9ef2cebull, 61884, SHADER_STAGE_COMPUTE, 1, SHADER_OPT_PROVEN | SHADER_OPT_FORMAT_TABLE, SHADER_FORM_ONCE | SHADER_FORM_OWN | SHADER_FORM_CUT,
   "many reads through the same few descriptors out of memory, and questions to the wave that are the lane's own", "same bytes as today's form on drive14-4 step 4, and on cdf-3-full step 3 and cdf-4-full step 4 where they run it (gap-eleven-5); the rules themselves: make dxil_once, make dxil_alone. drive14-4 step 4: 0.0970 and 0.1365 ms, before 0.1285 and 0.1900, pack 0.1145 and 0.1644 (gap-eleven-5, all forms in turns, Mac not quiet)"},
  {0x6319bd65dcbf0ae5ull, 0x3fe0ed6fca420afdull, 10040, SHADER_STAGE_COMPUTE, 1, 0, SHADER_FORM_RT_ALL, "its rays never compared with version 73 on a recording: every triangle from the query, as up to version 73 (see bbcbacae)", "text only"},
  {0x7998bb4ef911663bull, 0x7ac74a1575a11cfcull, 59832, SHADER_STAGE_COMPUTE, 1, SHADER_OPT_PROVEN | SHADER_OPT_FORMAT_TABLE, SHADER_FORM_ONCE | SHADER_FORM_OWN | SHADER_FORM_CUT,
   "many reads through the same few descriptors out of memory, and questions to the wave that are the lane's own", "same bytes as today's form on drive14-4 step 4, and on cdf-3-full step 3 and cdf-4-full step 4 where they run it (gap-eleven-5); the rules themselves: make dxil_once, make dxil_alone. drive14-4 step 4: 0.0894 ms, before 0.1156, pack 0.1013 (gap-eleven-5, all forms in turns, Mac not quiet)"},
  {0x7bab502958b34831ull, 0x458e1636f95a771full, 15072, SHADER_STAGE_COMPUTE, 1, SHADER_OPT_PROVEN, SHADER_FORM_JOIN | SHADER_FORM_SLOTS | SHADER_FORM_FIRST,
   "sun shadow: the whole of it stands twice, for two sets of lanes. ms on drive14-2: .69 to .62 and, with its line of text_facts.tsv, to .43 (pack .42); times disturbed, but alike in three runs (gap-probes-f1 to f3). With the slot table in constant memory and the first lane known beforehand, with the line, drive14-2 and drive14-3: today .694 and .742, now .365 and .365 (pack .420 and .429); gap-fog-s7v, in turns, window server busy in 6 of 21 readings but little scatter", "same bytes as today on drive14-2 and drive14-3, on noise too, and with bit 0x20 of the flag word forced, which no recording reaches, for all lanes and for half of them, there with SLOTS and FIRST too (gap-fog-force; two controls that have to differ do); lane simulator: 512 of 512 made-up cases the same (make join). SLOTS and FIRST: same bytes on both, on noise too (gap-fog-s7n); make test_first"},
  {0x83a693ff23fa3f0eull, 0x9f46bfdf326d5757ull, 14344, SHADER_STAGE_COMPUTE, 1, 0, SHADER_FORM_RT_ALL, "its rays never compared with version 73 on a recording: every triangle from the query, as up to version 73 (see bbcbacae)", "text only"},
  {0x889268c6ef59962eull, 0x40136d6d98e19966ull, 65964, SHADER_STAGE_COMPUTE, 1, SHADER_OPT_PROVEN | SHADER_OPT_FORMAT_TABLE, SHADER_FORM_ONCE | SHADER_FORM_OWN | SHADER_FORM_CUT,
   "many reads through the same few descriptors out of memory, and questions to the wave that are the lane's own", "same bytes as today's form on drive14-4 step 4, and on cdf-3-full step 3 and cdf-4-full step 4 where they run it (gap-eleven-5); the rules themselves: make dxil_once, make dxil_alone. drive14-4 step 4: 0.1372 and 0.1290 ms, before 0.1697 and 0.1756, pack 0.1494 and 0.1526 (gap-eleven-5, all forms in turns, Mac not quiet)"},
  {0x952e06a1209ef3b5ull, 0x0683b22a46bfac7cull, 18656, SHADER_STAGE_COMPUTE, 1, 0, SHADER_FORM_RT_ALL, "its rays never compared with version 73 on a recording: every triangle from the query, as up to version 73 (see bbcbacae)", "text only"},
  {0x9b3b4265e8122ce7ull, 0x46e83e5586308594ull, 11368, SHADER_STAGE_COMPUTE, 1, 0, 0,
   "buffers with a stated format and shape: one comparison and one access", "same bytes as today's form on drive14-2 step 2 (job 2) and cdf-3 step 3 (job 4), gap-probes-d2: .156 to .148 and .134 to .127 ms, times disturbed", SHADER_FORM_RT_STATED},
  {0xa0ca56593b37d593ull, 0xfb8e97e04c164158ull, 23248, SHADER_STAGE_COMPUTE, 1, 0, 0,
   "buffers with a stated format and shape, learned from every recorded dispatch: one comparison and one access", "same bytes as today's form, on noise too, 20 times each on city12-1 and once on drive14-1 (gap-stated-1), with the search rule and without. ms with the search rule: .305 to .284 and .451 to .430, pack .135 and .210", SHADER_FORM_RT_STATED},
  {0xa15cbd782029d970ull, 0x3fd15e4c52854f1aull, 10876, SHADER_STAGE_COMPUTE, 1, 0, SHADER_FORM_RT_ALL, "its rays never compared with version 73 on a recording: every triangle from the query, as up to version 73 (see bbcbacae)", "text only"},
  {0xa403e76ec4754f54ull, 0x715c944b5872d4f8ull, 14712, SHADER_STAGE_COMPUTE, 1, 0, 0,
   "buffers with a stated format and shape, learned from every recorded dispatch: one comparison and one access", "same bytes as today's form, on noise too, 20 times each on city12-1 and once on drive14-1 (gap-stated-1), with the search rule and without. ms with the search rule: .765 to .678 and .588 to .483, pack .262 and .207; its single times scatter, the whole step's are steady (-.08 and -.10)", SHADER_FORM_RT_STATED},
  {0xa893c749f18fa47aull, 0xa902033a3e321275ull, 13916, SHADER_STAGE_COMPUTE, 1, 0, 0,
   "buffers with a stated format and shape, learned from every recorded dispatch: one comparison and one access", "same bytes as today's form, on noise too, 20 times each on drive14-2 and drive14-3 and once on cdf-3 (gap-stated-1). ms on drive14-2: .104 to .096, pack .053", SHADER_FORM_RT_STATED},
  {0xab71656851684a4dull, 0xdf39fe6ecd7373c3ull, 13628, SHADER_STAGE_COMPUTE, 1, 0, SHADER_FORM_RT_ALL, "its rays never compared with version 73 on a recording: every triangle from the query, as up to version 73 (see bbcbacae)", "text only"},
  {0xbbcbacaebe2e06c0ull, 0x32d9d98788e70de6ull, 29740, SHADER_STAGE_COMPUTE, 1, 0, SHADER_FORM_RT_ALL,
   "counts the triangles it refused and keeps distances of some, so its result depends on which ones it is shown: all of them, from the query, as up to version 73", "drive14-1, recorded memory: the same bytes as version 73's text, with the game's fast maths and with exact maths; the nearest first: 80 of 80 differ on four recordings (gap-bb-safe, gap-table-t8c)"},
  {0xbc992015478bf1caull, 0xf65481bbc5d02af9ull, 65076, SHADER_STAGE_COMPUTE, 1, SHADER_OPT_PROVEN | SHADER_OPT_FORMAT_TABLE, SHADER_FORM_ONCE | SHADER_FORM_OWN | SHADER_FORM_CUT,
   "many reads through the same few descriptors out of memory, and questions to the wave that are the lane's own", "same bytes as today's form on drive14-4 step 4, and on cdf-3-full step 3 and cdf-4-full step 4 where they run it (gap-eleven-5); the rules themselves: make dxil_once, make dxil_alone. drive14-4 step 4: 0.0907 and 0.1312 ms, before 0.1190 and 0.1718, pack 0.1065 and 0.1526 (gap-eleven-5, all forms in turns, Mac not quiet)"},
  {0xc44cdf54df105123ull, 0x5f37ad2e67b452e1ull, 3972, SHADER_STAGE_COMPUTE, 1, 0, SHADER_FORM_RT_ALL, "its rays never compared with version 73 on a recording: every triangle from the query, as up to version 73 (see bbcbacae)", "text only"},
  {0xc6e7c24c4979fc23ull, 0x5c6210acd4224aa0ull, 16964, SHADER_STAGE_PIXEL, 1, SHADER_OPT_JOIN_MANY, 0,
   "the lamp grid, 35 by 20: one long stretch stands in it ten times, 95 KB of code for 700 pixels. 120 lamps, usual / proven / proven and joined / pack: .933 / .677 / .456 / .254 ms, 200 lamps 2.557 / 1.771 / 1.277 / .644; lamps of one kind alone gain nothing (.496 to .488). Made-up scene, and DISTURBED (window server, gap-px35-2): gap-px35-3 runs it again", "0 of 10,090 grid words different on the GPU, all ten kinds of lamp alone too, four planted faults seen (gap-px35b-1). Joined against unjoined in the lane simulator (make join_many), with 14 gates in front of the copies opened and the ten write gates as they are: 1,350 of 1,536 made-up cases the same, 0 different, 186 without an answer; 3,680 lanes with 6 writes or more. Library byte for byte the one timed as `join`, without the option the one timed as `today`. It has a table of buffers of its own, with its own line in slot_facts.tsv"},
  {0xcdd3aa13383adf3eull, 0xf1e47dde8de57119ull, 13852, SHADER_STAGE_MESH, 1, SHADER_OPT_ALONE, 0,
   "one console lane a thread, proven by the translator", "simulated on the CPU against today's form: together with the two others 962 made-up cases the same, 0 different, 538 too long (pixels.md); not on recorded data, no step with mesh programs is recorded"},
  {0xd31b2a126eab1bd7ull, 0x6247ee64c925b874ull, 3360, SHADER_STAGE_COMPUTE, 1, 0, SHADER_FORM_RT_ALL, "reads clean, but two triangles at one distance go by the order: every triangle from the query, as up to version 73 (see bbcbacae)", "text only"},
  {0xd41cfa1360f604cbull, 0x8572d17dfab594aaull, 65380, SHADER_STAGE_COMPUTE, 1, SHADER_OPT_PROVEN | SHADER_OPT_FORMAT_TABLE, SHADER_FORM_ONCE | SHADER_FORM_OWN | SHADER_FORM_CUT,
   "many reads through the same few descriptors out of memory, and questions to the wave that are the lane's own", "same bytes as today's form on drive14-4 step 4, and on cdf-3-full step 3 and cdf-4-full step 4 where they run it (gap-eleven-5); the rules themselves: make dxil_once, make dxil_alone. drive14-4 step 4: 0.0758 and 0.1451 ms, before 0.1034 and 0.2060, pack 0.0905 and 0.1709 (gap-eleven-5, all forms in turns, Mac not quiet)"},
  {0xd42ca248093e118aull, 0xd11e7656bf591d05ull, 6632, SHADER_STAGE_COMPUTE, 1, 0, SHADER_FORM_RT_ALL, "its rays never compared with version 73 on a recording: every triangle from the query, as up to version 73 (see bbcbacae)", "text only"},
  {0xe0071270c47d812cull, 0x545eeeaf2d9f75f9ull, 14340, SHADER_STAGE_COMPUTE, 1, 0, SHADER_FORM_RT_ALL, "its rays never compared with version 73 on a recording: every triangle from the query, as up to version 73 (see bbcbacae)", "text only"},
  {0xe9727ec265b5bb7dull, 0xfacdd2b44bd505f1ull, 11256, SHADER_STAGE_COMPUTE, 1, 0, SHADER_FORM_RT_ALL, "its rays never compared with version 73 on a recording: every triangle from the query, as up to version 73 (see bbcbacae)", "text only"},
  {0xe9e132dd600c03e7ull, 0x2076227a653f2b76ull, 9108, SHADER_STAGE_COMPUTE, 1, SHADER_OPT_PROVEN, SHADER_FORM_CONST,
   "one console lane a thread, proven by the translator; constant buffers in constant memory",
   "the hand-made libraries of both steps: same bytes as today's form on cdf-4 step 4 (gap-const-1, gap-lane-12), .102 -> .091 ms for the constant memory, pack .048. The translator's own library: same bytes as today's form on the recorded data of cdf-4 and drive14-4 step 4, and on noise with drive14-4, 0 values differ (gap-lane-14, whose times were disturbed and don't count)"},
  {0xed6fc2160e65d367ull, 0x4b74a78ccd8074b9ull, 10876, SHADER_STAGE_COMPUTE, 1, 0, SHADER_FORM_RT_ALL, "its rays never compared with version 73 on a recording: every triangle from the query, as up to version 73 (see bbcbacae)", "text only"},
  {0xf002bae10ef2f9e5ull, 0x9d5230d4af097c6full, 17800, SHADER_STAGE_COMPUTE, 1, SHADER_OPT_PROVEN, SHADER_FORM_JOIN | SHADER_FORM_SLOTS | SHADER_FORM_FIRST,
   "sun shadow: the whole of it stands twice, for two sets of lanes. ms on drive14-2: .082 to .069, with its line .057; times disturbed, but alike in three runs (gap-probes-f1 to f3). With the slot table in constant memory and the first lane known beforehand, with the line, drive14-2 and drive14-3: today .082 and .118, now .047 and .064 (pack .081 and .119); gap-fog-s7v, in turns, window server busy in 6 of 21 readings but little scatter", "same bytes as today on drive14-2 and drive14-3, on noise too, and with bit 0x20 of the flag word forced, which no recording reaches, for all lanes and for half of them, there with SLOTS and FIRST too (gap-fog-force; two controls that have to differ do); lane simulator: 512 of 512 made-up cases the same (make join). SLOTS and FIRST: same bytes on both, on noise too (gap-fog-s7n); make test_first"},
  {0xf009e4f25170c43cull, 0x89333ec5c9523dc5ull, 6632, SHADER_STAGE_COMPUTE, 1, 0, SHADER_FORM_RT_ALL, "its rays never compared with version 73 on a recording: every triangle from the query, as up to version 73 (see bbcbacae)", "text only"},
  {0xf40d048f9dac8a0eull, 0x802df1753ac268b9ull, 15588, SHADER_STAGE_COMPUTE, 0, SHADER_OPT_PROVEN, SHADER_FORM_JOIN,
   "sun shadow: the whole of it stands twice, for two sets of lanes. Waits for its timing (gap-fog-s7c)", "joined against unjoined in the lane simulator: 512 of 512 made-up cases the same (make join), but that covers the console code and not the finished library; recorded steps with the recorded slot table laid out right: gap-fog-s7d"},
  {0xfa7f3071e39764e9ull, 0xd4cbb3962db0a008ull, 9036, SHADER_STAGE_COMPUTE, 1, SHADER_OPT_PROVEN, 0,
   "64 lanes that only ask their own half: no group memory", "same bytes as today's form on the recorded step (light, 5a195303). 0.102 ms, before 0.143, pack 0.105"},
};
#pragma clang diagnostic pop
enum { XN_HEAVY_ROWS = sizeof kXnHeavy / sizeof *kXnHeavy };
// The short list: compute programs that all get the same passes for the same reason, so a line holds only the program (id, first 8 bytes of its SHA-256, length) and all of them share the row kXnShortRow. In order of the id;
// a program stands here or above, never in both.
// Not listed although the passes run for them: 70c869c9 (Apple's compiler does not end), 08b50536, 0a234ba1, 7e9c1b84, b7fdb6e6, 79880a0b (over 5 s there, or it fails), 58f54c27, 1c860759, cc6184f1, b16559c9 (slower with them),
// 96fe4c00, 840af24a, 008eec70 (their own output depends on the order of the threads, so nothing is proven).
typedef struct { uint64_t id, sha; uint32_t bytes; } XnHeavyShort;
static const XnHeavyShort kXnShort[] = {
  {0x0bc2dbcec2d1df75ull, 0xd93be5da1f390ad6ull, 72248},   // 0.306 to 0.272 ms, pack 0.312; 1027 values the same, 3 recordings
  {0x1ca4c7a4fa90f48cull, 0xe1749ff84ce060f1ull, 17296},   // 0.397 to 0.384 ms, pack 0.364; 2631 values the same, 1 recordings
  {0x460dbcfadbd23c2eull, 0x1bf055231dd9c121ull, 11336},   // 0.037 to 0.033 ms, pack 0.037; 2496 values the same, 3 recordings
  {0x476a7552a20dd66aull, 0x01f762d3a9b7b786ull, 67424},   // 0.298 to 0.231 ms, pack 0.269; 1192 values the same, 3 recordings
  {0x4de77f26367858aaull, 0xd1a401d8dd696543ull, 11436},   // 0.053 to 0.046 ms, pack 0.055; 3898 values the same, 4 recordings
  {0x55ea83d0891016bdull, 0x03234ada8140bf55ull, 74412},   // 0.879 to 0.801 ms, pack 0.956; 6647 values the same, 3 recordings
  {0x6d0f0a858f67986dull, 0x20916856e6f13090ull, 15544},   // 0.056 to 0.048 ms, pack 0.058; 1378 values the same, 4 recordings
  {0x6d8a6d7ff8f53d7bull, 0x40bf52d8cf729eefull, 65332},   // 0.436 to 0.281 ms, pack 0.353; 14710 values the same, 3 recordings
  {0x8b0901567cff441full, 0xa8ffc2894856aceeull, 25064},   // 0.084 to 0.080 ms, pack 0.086; 107321 values the same, 3 recordings
  {0x8fdb877da3bf5decull, 0x9449848af9ff9ecaull, 64856},   // 0.219 to 0.182 ms, pack 0.190; 1146 values the same, 2 recordings
  {0x9630c72b8ef4d984ull, 0x0dc3e7295507f0c7ull, 66748},   // 0.275 to 0.220 ms, pack 0.250; 1708 values the same, 3 recordings
  {0x97054012cfd6391dull, 0x155323764ebf653bull, 14548},   // 0.081 to 0.069 ms, pack 0.104; 1325 values the same, 4 recordings
  {0xb6783ff7aa9484acull, 0x4dcb30ca16daaf1dull, 10880},   // 0.043 to 0.040 ms, pack 0.046; 2760 values the same, 4 recordings
  {0xbcd607301edc9ff6ull, 0x013174cc417c2c6full, 65492},   // 0.334 to 0.262 ms, pack 0.303; 4020 values the same, 3 recordings
  {0xc2cab29ab4ec24ceull, 0x804770a068d0bfbeull, 66444},   // 0.272 to 0.212 ms, pack 0.244; 1006 values the same, 3 recordings
  {0xc5e085c1fef51d20ull, 0x32e21ba310196d4bull, 66952},   // 0.271 to 0.211 ms, pack 0.250; 2296 values the same, 3 recordings
  {0xc7d5e1ac00f0570dull, 0x0884448186601bd3ull, 67508},   // 0.321 to 0.244 ms, pack 0.294; 1656 values the same, 3 recordings
  {0xcee529d69d345583ull, 0x0e64dc73efd7321bull, 64860},   // 0.274 to 0.207 ms, pack 0.241; 6447 values the same, 3 recordings
  {0xe042d720ff3426afull, 0xfa8287454d898fd5ull, 16040},   // 0.173 to 0.145 ms, pack 0.168; 8658 values the same, 4 recordings
  {0xe7d662cd948079cdull, 0xb02a9d2ce1473bc0ull, 67940},   // 0.259 to 0.201 ms, pack 0.245; 5667 values the same, 3 recordings
};
enum { XN_SHORT_ROWS = sizeof kXnShort / sizeof *kXnShort };
static const XnHeavy kXnShortRow = {0, 0, 0, SHADER_STAGE_COMPUTE, 1, SHADER_OPT_PROVEN | SHADER_OPT_FORMAT_TABLE, SHADER_FORM_ONCE | SHADER_FORM_OWN | SHADER_FORM_CUT,
   "many reads through the same few descriptors out of memory, and questions to the wave that are the lane's own",
   "times: gap-teach-s6, in the form with fixed formats that the game plays, each more than 3% and more than its error faster than the proven form (behind each line: that form to this one, and the pack; single jobs in the replay, window server busy). Bytes: the same as the recorded library's on data and noise on every recorded step that plays it (gap-teach-s6, gap-teach-b1), behind each line the most values one job wrote and in how many recordings; none differs. Apple's compiler takes 3.2 s at most. The rules themselves: make dxil_once, make dxil_alone", 0};
static inline const XnHeavyShort *xnShortFind(uint64_t id) {
  unsigned lo = 0, hi = XN_SHORT_ROWS;
  while (lo < hi) { const unsigned m = (lo + hi) / 2u; if (kXnShort[m].id < id) lo = m + 1u; else hi = m; }
  return lo < XN_SHORT_ROWS && kXnShort[lo].id == id ? &kXnShort[lo] : NULL;
}
static inline int xnHeavyLeftOut(uint64_t id) {
  const char *t = getenv("XNATIVE_HEAVY_NOT");
  char h[9]; snprintf(h, sizeof h, "%08x", (unsigned)(id >> 32));
  return t && strstr(t, h) != NULL;
}
// Whether a switched-on row has this id. For lines in the log only, not for a decision: it doesn't look at the code.
static inline int xnHeavyListed(uint64_t id) {
  for (unsigned i = 0; id && xnHeavyOn() && i < XN_HEAVY_ROWS; i++) if (kXnHeavy[i].id == id) return kXnHeavy[i].on && !xnHeavyLeftOut(id);
  return id && xnHeavyOn() && xnShortFind(id) && !xnHeavyLeftOut(id);
}
// Whether any switched-on row has a second form: then the check of form_facts.tsv is on from the start.
static inline int xnHeavyAnyFacts(void) {
  for (unsigned i = 0; i < XN_HEAVY_ROWS; i++) if (kXnHeavy[i].facts && xnHeavyListed(kXnHeavy[i].id)) return 1;
  return 0;
}
static inline int xnHeavyIsCode(const void *code, size_t len, uint64_t sha) {
  unsigned char d[CC_SHA256_DIGEST_LENGTH];
  CC_SHA256(code, (CC_LONG)len, d);
  uint64_t s = 0;
  for (int k = 0; k < 8; k++) s = s << 8 | d[k];
  return s == sha;
}
// The row of exactly this program, whether it is switched on or not; for a program of the short list the row they share, whose id is 0.
static inline const XnHeavy *xnHeavyRow(ShaderStage stage, uint64_t id, const void *code, size_t len) {
  for (unsigned i = 0; code && i < XN_HEAVY_ROWS; i++) {
    const XnHeavy *r = &kXnHeavy[i];
    if (r->id == id && r->stage == stage && r->bytes == len && xnHeavyIsCode(code, len, r->sha)) return r;
  }
  const XnHeavyShort *q = code && stage == SHADER_STAGE_COMPUTE ? xnShortFind(id) : NULL;
  return q && q->bytes == len && xnHeavyIsCode(code, len, q->sha) ? &kXnShortRow : NULL;
}
static inline const XnHeavy *xnHeavy(ShaderStage stage, uint64_t id, const void *code, size_t len) {
  const XnHeavy *r = xnHeavyOn() ? xnHeavyRow(stage, id, code, len) : NULL;
  return r && r->on && !xnHeavyLeftOut(id) ? r : NULL;
}
// The passes of the second form for a stage that is translated with `flags`; 0: none. What there is belongs to our own text of the ray shaders.
static inline uint32_t xnHeavyFacts(const XnHeavy *r, uint32_t flags) { return r && r->stage == SHADER_STAGE_COMPUTE && (flags & SHADER_OPT_RT_NATIVE) ? r->facts : 0u; }
