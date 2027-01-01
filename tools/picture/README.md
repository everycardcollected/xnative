# The picture check of each new version

One untimed game of about 6 minutes (`game.sh VERSION TAG`, queue kind gpu), then `picture_check.py judge TAG` writes `runs/research/picture-check/TAG/VERDICT.md`; its first line is CLEAN (exit 0), DAMAGED (1: something was found, or a change nobody accepted) or NOT CHECKED (2: a part of the check did not work, so nothing is proven). It names the step for early starts, shaders and lighting; for a short fault it shows the pictures, the step has to be found.

For versions that change drawing, shaders, waits or memory; there it holds the shipping. File it with `--kind gpu --games 1`. Pictures are kept only where something was found.

| What | How | What it cannot see |
|---|---|---|
| Short faults in any picture | `XNATIVE_FLASH_WATCH`: every finished picture, small, with the depth and the game's own motion. A piece counts when it shows for one to three pictures something that is on neither side of it. `XNATIVE_DARK_WATCH`: the same for large black areas | faults that stay for four pictures or more; anything while the game loads after a jump (listed only); light and shade on the player's own car; pieces under about 24 pixels of 1080p; slight shades; faults that only the made (generated) pictures have |
| Drawing steps that start too early, or whose input is overwritten too soon | `set WAIT_CHECK`: one step at a time is drawn as in play and twice more behind full waits. Same, same, different = it ran at the wrong time. A planted fault in each game must be noticed. The check also keeps which pipeline every draw really got: a draw that got another one in the repeat (a version that became ready in between) makes the step "not to be judged, versions changed"; a draw that only one of them has is a fault of its own. `set READY_AT_FRAME 1` (on by default) keeps the versions of a picture as they are to its end | compute and ray steps; steps that write memory or images beside their targets; a race that happens to be won each time. The counts by reason are in the SUM line |
| Shaders that are another file than in the reference | the game writes out every shader it really runs | shaders this game never ran |
| Lighting | four light steps recorded in three places run again outside the game with exactly those shaders; every output must be the same, byte for byte | everything but these four steps |

Two games never show the same traffic, people and noise, so two drives are never compared with each other.

A change on purpose: `picture_check.py accept TAG "reason"` makes the shaders and the lighting of that game the new reference (`runs/picture-reference`, reasons in `ACCEPTED.md`, the older reference is kept). Short faults and steps at the wrong time cannot be accepted, only repaired.

`flash.py TAG|FOLDER|small.bin` judges saved pictures with the same rule, to try another rule or to look at an old game. Without motion (saved screenshots) it raises many false alarms.

## How much it notices

Expect it to be quiet: 7,000 pictures of a game without faults gave no false alarm, and 16,000 kept pictures of two other games gave none on the drives. A false alarm is still possible: look at the sheet before anything is held back.

Planted into real pictures of a game, 100 of each, at 12 cells:

| size in 1080p | 60 px | 120 px | 240 px | 480 px |
|---|---|---|---|---|
| black | 0% | 36% | 53% | 88% |
| wrong texture | 0% | 24% | 60% | 86% |
| loud colour | 3% | 69% | 83% | 87% |
| half as bright | 0% | 0% | 26% | 45% |
| lost tile | 0% | 2% | 19% | 60% |

Early starts: with all waits of a step taken away 124 of 954 were noticed, nearly all in steps whose draw arguments the GPU itself writes (that test can hang the GPU and is not part of the check). With only the waits of the pixels taken away 0 of 3,095 were noticed: such a mistake it would probably not see. Whether it sees later work overwriting what a step still reads has not been tested; only that the comparison works is proven in each game.

## Overhead wires
Ours are laid over the finished picture by a pass that can run and show nothing, as in versions 74 to 82. So the game counts them (`XNATIVE_WIRES_COUNT=1`, off in play): a picture shows wires when they darken 200 pixels or more. DAMAGED when fewer than half of the pictures show wires (version 82: 0%, version 83: 86%), or when any wire is drawn the game's way because our program does not know it. NOT CHECKED when fewer than 1,000 pictures were counted or the counter missed pixels; it proves itself by counting the picture's top row, which must come to the full width.
It counts pixels, not places: wires in the wrong place or too bold are for the eye.
