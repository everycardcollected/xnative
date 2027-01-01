# drawtape
Replay one recorded Metal 4 pass. Build from the repository root.

```sh
tools/drawtape/build.sh tools/drawtape/drawtape
tools/drawtape/drawtape TAPE STEP -check
tools/drawtape/drawtape TAPE STEP -noise 24
tools/drawtape/drawtape TAPE STEP -swap fast=list.txt other=second.txt -same -runs 60
tools/drawtape/drawtape TAPE STEP -geometry -runs 60 -perdraw 30
tools/drawtape/drawtape TAPE STEP -cut SMALL
MTL_CAPTURE_ENABLED=1 tools/drawtape/drawtape SMALL STEP -trace pass.gputrace
```

Record with XNATIVE_BIND_MEMO=0 and XNATIVE_QUICK_BIND=0. Use a decimal step.
Swap lines look like `ms 0123456789abcdef file.metallib` or `group 7ffa1234 32 1 1` (hex pipe ID).
Use vs, ms, ps or os. Paths start at the working directory. The first function runs. Unlisted stages stay.
Noise and later draws can hide differences in the prefix search. Draw numbers start at 1.
-check tries omitting the last effective draw and swapping a geometry library. An impossible check leaves completeness alone.
Game pages follow raytape's CPU rule. Stored targets show how many texels the game changed.
-runs alternates order. -same repeats the original. -geometry uses a 1x1 scissor and normally differs.
-perdraw omits up to 16 pipelines in turn, ranked by submitted work. Occlusion changes too.
-cut needs a new folder. Only this step is saved. See unused.txt for omissions.
P distinct nonzero page tiles excluding indirect counts and T nonzero textures start B=ceil(P/1024)+ceil(T/64) batches.
With S splits, B+2S batches take 1 to 4 replays each (A5 twice, zero twice, stop on a difference).
For D draws, budget D × [24 + 4 + 4(B+2S) + 2R] draw calls including verification and R restarts. S ≤ P+T−B.
A swap can need omitted data. Exit 0 means a match, 1 differences, 2 gaps, errors or a failed check.

## Stop a replay

Sizes: a step of a full recording takes about 10 GiB, and the display hung twice on 31 December 2026 behind such replays. Cut the step
first (`-cut`) and work on the small tape. Anything over 4 GiB needs `-large`. `-rehearse N` loads N GiB, draws nothing and gives it back.
Every step of loading and of the ending is written with its time to the error output and to `runs/lock/replay`, so a hang shows where it is.
A replay refuses to start after a restart that cut another one off (`XN_REPLAY_AFTER_HANG=1` once the cause is known), while the graphics
driver holds over 1.5 GB of kernel memory (`XN_REPLAY_KERNEL_GB`), and it gives up a load that takes over 20 s (`XN_REPLAY_LOAD_SECONDS`).

Start every replay through `watched.sh PROGRAM ARGS...` in a job of the queue. It reads the driver's and the fixed memory before and after,
and at a bad ending writes `runs/queue/no_replays`, which stops all others. The queue refuses programs without this ending.

Drawtape and raytape accept `-limit MINUTES` (default 20, including lock waits and loading).
Send TERM, INT, HUP or XCPU, or create the file named by `XN_JOB_STOP`. Stops exit with 3.
The replay waits for GPU completion even after a timeout. A stuck driver can keep it waiting.
The programs share `runs/lock/replay` under the repository root. `XN_REPLAY_LOCK` overrides the path.
They wait up to ten minutes for a live owner, then five seconds after a clean exit or thirty after
a crash or GPU timeout. Cut workers and verification take turns under the same lock.
A cut retries a GPU error once and a timeout up to three times. Raytape now uses 4 for more input.
For processor tests only, set `XN_REPLAY_WAIT_SECONDS`, `XN_REPLAY_CLEAN_SECONDS` and
`XN_REPLAY_DIRTY_SECONDS` to shorten waits. See `tools/raytape/replay_test.cpp`.

## Find changing texels

`-noise [N]` measures each version, including swaps. Each gets its first replay, N warm runs
(default 24, minimum 2) and four more after two seconds idle each. Set the pause count with `-cold K`.
Each texel votes only in warm runs. The first warm value wins a tie if it is among the most frequent.
The NOISE line counts first-run texels and whole warm and paused runs differing from those modes.
The details give zero-based coordinates, bit patterns and whether a warm run matched the game.
An additional N runs test a barrier between draws covering vertex, object, mesh and fragment work.
The search tests prefixes in order because later draws can cover earlier differences. It starts with no draws,
omits each suspect and checks the rest again, stopping after eight suspects or a repeatable remainder.
Allow up to max(300,N) runs per prefix. With 300 runs, an independent 1% chance of differing from the
first run gives a 95% chance of detection per prefix. Rarer or correlated changes can escape.
The first varying prefix shows where noise appears. Binding lists show possible access to recorded changes.
The tape cannot show actual reads, writes of unchanged bytes, or every address computed by a shader.

`-cut` learns noisy target texels from 24 ordinary replays. It saves their coordinates in noise.txt and
uses exactly that list through retries and disk verification. Other texels, pages and queries keep their usual
checks. A new noisy texel can still stop a cut. Ordinary replay checks every stored texel again.
Add `-images` to learn the noisy texels of images that shaders write as well (several pixels, one texel, the last one wins).
Combine `-noise N -cut SMALL` to learn from startup, N warm runs and four paused runs and add the barrier and prefix tests.
For a survey alone, use `-noise N -noise-only` with at most one `-swap NAME=LIST`.
Only that version runs, starting with its very first pass. This skips barriers, prefixes and bisection.
Exit 0 means the survey finished, even with noise or an intentionally different picture. Errors and gaps still fail.
Run `-noise` separately from `-loop`. The processor-only tests are in noise_test.cpp.

## Look for lost parts of a tile

```sh
tools/drawtape/drawtape TAPE STEP -loop 20 -tiles 16
tools/drawtape/drawtape TAPE STEP -loop 20 -tiles 32
tools/drawtape/drawtape TAPE STEP -loop 20 -tiles 16 -chain -chainwait none
```

Run the loop separately from cuts, timing tests and version comparisons. The usual two checks
keep the recorded tile size. The first replay supplies the reference bytes. If the two replays
differ, the loop ignores each 8x4 cell that changed in any target across eight recorded runs.
The tool prints the count. A difference from the game is reported separately. In loop mode
exit 1 means damage against the reference, 0 means none and 2 means a gap or error.

Several sizes with commas (`-tiles 32,32x16,16`) take turns, eight repeats each, and the last lines compare them: the difference in GPU time with its error, the tiles that differ in every repeat (another tile size can round a pixel differently) and those that differ only sometimes (a lost block). `-raw` makes the targets without the GPU's own compression.
Omit `-tiles` to repeat as recorded. Use 0 for Metal's choice, 16 or 32 to request square
tiles, or 32x16. The tool prints what the encoder used. A uniform target gets an empty clear pass if
the clear reproduces its exact bytes. Use `-copyclear` for copies throughout. Add `-side MS`
for a second queue that adjusts its compute work to take about MS milliseconds per job.

`-loop 20 -parts 1,4f,4s -tiles 32,16` rotates through every combination in batches of eight.
Each count splits the draws into that many passes in one command buffer. Cuts follow cumulative
vertices, indices or mesh threads (draw count if zero or unavailable). Cuts come after the draws listed.
`f` (default) waits from fragment to fragment. `s` waits for all four render stages before any can start.
GPU time runs from the first encoder's relaxed vertex timestamp before the draws to the last
encoder's relaxed fragment timestamp after the draws. Input restoration and pixel checks are outside.
The change is against the first arm. Cost per boundary uses the paired change from one pass at the
same tile size, divided by N−1. The loop adds 1 if missing. Pixel checks exclude visibility counts.
Run separately from `-chain`, `-side` and `-copyclear`. Use `-raw` as usual.

`-loop 20 -order game,plain,final -tiles 32,16` compares each order with `game` at the same tile size.
Choose orders with commas. The loop adds `game` if missing. Run separately from `-parts`.
`plain` draws plain surfaces first, keeping each group's order. The second group includes alpha to
coverage and pixel libraries containing `discard_fragment`, `air.depth`, `air.atomic` or `air.write_texture`.
The loop skips `plain` for barriers, blending, stencil or draws without less or greater depth tests
(with or without equality) and depth writes. `final` loads the reference's ending depth before drawing
in game order. It needs single-sample depth. Stencil keeps its recorded load action.
Tile counts cover all repeats. Pixel counts and largest absolute byte changes cover the first repeat
of `plain` and `final`, including cells ignored by the tile check. Equal-depth surfaces can trade places.

`-loop 20 -order game,first,firstonly` measures a depth-only round in the same render pass.
`first` then draws everything as recorded. Strict depth tests can reject equal depths on this second
round. Differences count as damage. `firstonly` stops after depth and allows differences.
Pixel shaders that write memory need early fragment tests to qualify. Both orders report first-repeat pixel changes.

`-savedepth FILE` works with or without the loop. It writes two headerless float32 images at pass
size, first the recorded input depth and then the replay's ending depth. Use one single-sample layer.
Save a later step, then run the earlier step with `-loop 20 -order game,later -depthfile FILE[:EPS]`.
Match both dimensions. The file length checks only the pixel count. EPS defaults to 0.005.
`later` takes the larger of the input and the first image times 1−EPS for greater depth tests,
or the smaller with 1+EPS for less. A changed depth or colour counts as one written pixel.
The later depth hides it if strictly nearer than its ending depth. Expected differences do not fail the run.

`-chain` loads and stores the same targets immediately after the draw. Its one triangle
covers every tile and discards every fragment. With `-chainwait ff` (the default) the second pass's pixels
wait for the first pass's pixels. With `fg` its geometry waits instead. With `none` neither waits.
The GPU time covers the recorded pass alone. The loop runs for the requested seconds after
setup. Loading does not count; `-limit` covers the whole program.

Tile coordinates start at zero in units of 16 pixels, even with 32x32 hardware tiles.
Targets 0 through 7 are colours, 8 is depth and 9 is stencil. Discarded targets are skipped.
Read the eight cells left to right, then down. A dot means no detected difference. A `b`
means all differing texels match their old bytes, `0` means all have zero bits and `x`
means anything else. If both apply, `b` wins. The final masks combine damage across targets,
with bit 0 at the top left. A target counts as written in a tile if any checked texel in
the reference differs from its value before the pass. Writes of the same value are invisible.

`tiles_test.cpp` is a standalone C++20 CPU test. Run its executable with `-metal` to print
the shader source for the offline compiler.
