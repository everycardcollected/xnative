# The version file and the play scripts

`runs/play/version-N/play.txt` says how version N is started: shader cache, shader pack, folders that must be there, flags, engine switches. The format stands in
`src/app/xn_version_file.h`. There is one reader (`src/app/xn_version_file.m`), built into `xnative_launcher`; the play script and the Play button both use it.

    <version>/build/xnative_launcher --run --profile play --version-file <version>/play.txt ...   the play script
    <version>/build/xnative_launcher --run --play --print                                         what the Play button starts

`play.txt` must be written before the version is played: without it, or with a fault in it, nothing starts and the line is named.

A checkout without a `play.txt` starts with `default-play.txt`, which is in the repository: the settings of the newest version without its folders, a cache in
`caches/play` and, when there are no saves, a new game. After writing a version's `play.txt`, run `tools/play/default_play.py runs/play/version-N/play.txt` and
commit the result; `--check` only says whether it is up to date.

`play-best.sh` is copied to `runs/play/`, with the number in its `N=` line set to the version that is played. Other scripts look for that line and for the words
`--temp $T --frames-tsv`, so both stay as they are. `play_of.sh` reads versions with and without a `play.txt`; `proof_play_of.sh OLD NEW` compares two forms of it
and copies nothing. `test_launch` starts the script and the Play button against a stand-in for the game and compares every argument and variable; what may differ is
listed in `scriptOnly()`.

## The settings file

The first start with the profile "Faster" on a `runs/play/graphics.txt` that still says `faster_start = On` first keeps the old file as
`runs/play/graphics.txt.before-faster`, then writes the new one. A copy that is already there is never written over; if none can be made, the file is left as it is.
To get the old settings back, copy it over `graphics.txt` with the game closed.

A file that is there but can't be read, is empty or cut off, or whose Kid Mode line is damaged starts the game with Kid Mode on, and the game says so. A file that
can't be read is not touched until something is chosen in the menu; then it is kept as `graphics.txt.unreadable` beside the new one.

## Slots

`runs/play/slots.txt` lists them: number = save folder | name, and the chosen one. Only the launcher writes it. Without the file there are `runs/play/t_drive`
("Slot 1") and `runs/play/t_drive_newgame` ("Slot 2"); a new slot gets `runs/play/slots/slot-N`. A start goes on with the chosen one and never copies a save
over it. Before the first start every slot gets one backup in `runs/play/backups`. In the shell: `PLAY_STORY=2 runs/play/play-best.sh`, the number or the name.
`PLAY_FRESH=1` makes a backup of its own; right before the game starts, `tools/play/start_over.py` lets the slot's `saves` and a copy of the start save change places in one step.
The old ones are then in `runs/play/backups/replaced-<name>` (nothing is deleted). If that can't be done, the log says why, nothing is changed and nothing starts.
`play-best.sh` needs a version whose launcher knows `--slot`. To put a backup back, with the game closed, move the slot's folder aside first, then
`cp -cRp runs/play/backups/<name> <folder> && chmod -R u+w <folder>`.

## Build All Shaders

Use `--env XNATIVE_CONST_READS=1` to let pixel shaders read tables as constant memory when our picture mark is their only write to device memory.
The default is `0`. Only pixel shaders that may write a picture get new cache names. Use the same setting for precompile and play.
It works with `XNATIVE_METAL_TOOLS=0` too.

`build_shaders.py` lies beside `xnative_launcher` in the version's build folder (make puts it there) and builds what the game has announced
(`worklist.declared.xnw`) and nobody has built. `count | start | stop | status`. Its state is in `<version>/shaders`, the new cache in `caches/<version>-full-number`.
When all is built and checked, it writes `<version>/cache`, one line with the new cache's folder; launcher and play script then use that instead of the `cache` line of
`play.txt`. Way back: move `<version>/cache` away. The version's own cache is never changed. A later version that wants these shaders clones the folder named there.
Both play scripts stop the build before a game. Test with stand-ins: `python3 -B tests/unit/test_build_shaders.py`.
