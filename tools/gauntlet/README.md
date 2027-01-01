# The gauntlet

One short, always equal drive through easy, normal and hard places of the game. It takes about 7 minutes and gives two results:

- **Typical play** uses nine places. Four drives share 51% of the score, three walks share 27.5% and two standing views share 21.5%.
- **Hard places** gives equal weight to five views. West of town at dusk and Red rocks at dusk also count in typical play. The other three are Building site hill, Street lamps at night and Rainy night downtown.

The route sets its own hour, weather and traffic density at every place, moves the camera itself, and gets into the car your save stands beside. `route.txt` holds only map coordinates, hours and weather.

## Run it

You need a Mac with Apple silicon, a built xnative (see the main README), your own copy of the game, and a save of your own from free play, not in the middle of a mission, in which you stand on foot right beside a car (the test presses Y once to get in).

```
python3 tools/gauntlet/gauntlet.py run first --save path/to/your/save/drive --cache path/to/your/shader/cache
```

- `--save` is the folder that holds the game's `saves` folder. It is copied, your own saves are never touched, and the copy is deleted at the end.
- `--cache` is the shader cache you play with. It is copied too. Without it, or with an incomplete one, shaders are made while timing; the result then says that it does not count, and a second run is right.
- Frame generation is on, as most people play: one made-up picture (Redstone Lite) between two real ones. The result names both numbers: native FPS, which is what the game itself makes while frame generation runs, and shown FPS. `--frame-generation Off` plays without it, another kind is named as in the graphics menu. Your menu file is only copied. After the run its files are checked: a run in which it was not as asked for does not count.
- `--set render_scale=quality` and the like change a launcher setting. Only results with equal settings compare.
- Leave the Mac alone while it runs, on mains power, with the game window visible.

`runs/gauntlet/results/NAME/result.txt` is the text to share. It names the Mac model, version and settings, and nothing about you or your save.

```
python3 tools/gauntlet/gauntlet.py compare before1,before2 after1,after2
```

## What every run writes down

No report and no film is needed for a run. Beside the picture times each run saves, by itself:

- `info.json`: the Mac (model, chip, cores, memory, macOS, display, power mode), the build (version, commit, uncommitted changes, compiler, check sum), what was really drawn (drawn and shown size, upscaler, frame generation, limit), the shaders, the game's version, and every flag, environment variable and menu setting that was in force. They are read from the running program itself. What cannot be read is "unknown". Folders, the user name and serial numbers are left out.
- `usage.jsonl`: once a second GPU time and processor cores of the game, its helpers (Wine's server and services, a launcher), the desktop and everything else, memory of game and helpers as Activity Monitor counts it, and heat. Every ten seconds swap, the power source and, on a laptop, the whole Mac's power. It needs no admin rights and takes about 6% of one core.

So a report can be made from it at any later time.

## A report, with or without films

```
python3 tools/gauntlet/report.py OUT --game "Ours" ours1,ours2 ours.mov --game "WinMac" wm1,wm2 wm.mov --note "WinMac has no car on the road."
```

Open `OUT/index.html` from disk. It needs no server or network. Supply one to eight games, each with one or more runs and an optional film. For two games, the headline gives the first game’s change relative to the second. The other comparisons use the first game as the reference. Failed runs stay in the run list and the raw files under `OUT/data`. Only valid runs contribute to the results. If frame generation differs, use `--mixed-frame-generation` to report the difference and proceed.

A second, smaller set of the same games without frame generation shows what it costs each of them: `--without-frame-generation "Ours" off1 --without-frame-generation "WinMac" off2`. The runs of `--game` must then have it on. Without that set nothing else changes. The films are HEVC, which Safari plays.

### More on the report

Here is a comparison with all the optional inputs. Use the same name for a game each time.

```
python3 tools/gauntlet/report.py OUT \
  --game Ours ours1,ours2 ours.mov --game WinMac wm1,wm2 wm.mov \
  --without-frame-generation Ours off1,off2 --without-frame-generation WinMac wmoff1,wmoff2 \
  --short Ours "Ours 74" --hero west-dusk --also-places tools/gauntlet/places-1.json \
  --stills --small OUT/phone.html --steps Ours steps.json \
  --history history.json --extra-file extra.json \
  --extra Ours rare1,rare2 --extra WinMac wmrare1,wmrare2
```

- **Names and routes** use the name before a comma or bracket and the version from the run. Use `--short NAME SHORT` to choose the label. Route 2 scores 12 places, including when a lap covers all 16 from Route 1. With `--also-places tools/gauntlet/places-1.json`, the fairness notes show both scores for both routes.
- **Ranges.** Each place starts after the first second. We group neighbouring pictures until their times add up to at least half a second, keeping the final short group. Each of 400 draws samples these groups with replacement within each place and run. The same weights give typical play and hard places. We repeat this for the slowest 1% and for the gaps between pictures shown on the screen when those are available. The seed is fixed.
- The range covers both the middle 95% of the draws and a two-sided 95% Student’s t interval for the mean of the run scores. Run differences already include some of the variation within a run. We use the outer limits to avoid adding it twice. This is an estimate. Two runs give only one degree of freedom. One run can only show variation within it. If either side lacks a repeat or the intervals touch or overlap, the difference is “too close to call”.
- **Slow seconds.** We slide a one-second window over the measured part of every run. A picture crossing an edge counts in proportion to its time inside. We take the slowest first, skip overlaps at the same point even across runs, and take at most two per place. The other games are checked at exactly that time. Only complete seconds count. The reading for one slow stretch describes that run. “Same second” estimates the average across runs at that point. These are selected extremes, so the ranges are a guide only.
- **Pictures** come from the films when you use `--stills` with ffmpeg available. The opening uses the first hard place unless you select another with `--hero PLACE`. Each place uses its middle frame or the second given by its optional `still` field, measured from arrival. The page uses a 1600-pixel opening image, 800-pixel place photos and 640-pixel slow moments. Without a picture the colours follow the hour of day.
- **Phone copy** uses `--small OUT/phone.html`. Share this file on its own. It includes 480-pixel place photos with `--stills` and leaves out the films. To stay below 3,000,000 bytes, the report can compress the data, lower JPEG quality and drop secondary photos. It reports an error if the measurements still do not fit.
- **GPU steps.** Use `--steps NAME FILE.json` for each side with measurements from a separate run. For example, `{"places":{"hill":[["Shadows",4.5],["Sky",1.3]]}}`. Times are in milliseconds.
- **History.** Put entries in the order to draw them. A history file looks like `[{"version":"74","date":"2026-12-30","commit":"099c66e0","typical":35.7,"worst":30.3,"typical_range":[35.4,36.0],"worst_range":[30.0,30.6],"route":1}]`. The page names versions from other routes and leaves them off the graph. To add the first game's result, use `python3 tools/gauntlet/report.py OUT --game Ours ours1,ours2 --append-history history.json`. This creates the file if needed and shows the updated history. Use `--history` alone to leave the file unchanged.
- **Extra places.** Supply a separate list with a version and places as in `places.json` and runs with matching labels. For example, `{"version":1,"places":[{"name":"fog","what":"Road in fog","seconds":8,"kind":"driving","weight":0,"worst":false}]}`. Each extra place counts equally for the separate score. With no `--extra-file`, the report looks for `extra.json` in the first extra run, beside it, in the working folder, then beside the script. The main scores always use the original route.
- **Saved reports.** A run folder from an earlier report's `data` folder can also be used as input. Choose a different output folder. Prefer original runs when available. The export rounds picture times to 0.1 ms, which can change the share below 30. It contains only summaries of shown FPS, so only variation between runs can be measured for that figure. Original logs are needed to repeat the run checks.

### Another program

A run is a folder. For a program that `gauntlet.py` does not start, it needs:

- `frames.csv` with the columns `unix_ms` and `interval_ms`, one row for each picture shown
- `scene.log` with a line `label NAME ... unix_ms=N` at the start of each place, NAME as in `places.json` (`compare.txt` has them)
- for shown FPS and evenness: `shown.csv` with the columns `shown_ns` (the clock of `CAMetalDrawable.presentedTime`) and `made` (1 for a made-up picture); WinMac writes the same into its log with `WINMAC_PACE_32=1`
- for GPU and CPU time and the details, needed for shown FPS too: start `python3 tools/gauntlet/usage.py RUN/usage.jsonl RUN/scene.log PROGRAM` beside it and make the file `RUN/usage.jsonl.stop` when the program has ended. The program's arguments or environment must name the folder RUN; that is how its process is found when several run.

## Publish

Keep the pages in a separate public reports repository. The original films and upload folder stay outside it. The commands below run locally and upload nothing.

1. Make the site from a finished report with recordings. This uses ffmpeg and cwebp. Use the same site folder and a new name for each release. Add `--site-at https://OWNER.github.io/REPO/` with the real Pages address for absolute link previews.

```sh
python3 -B tools/gauntlet/site.py add report-work/report report-work/site --name v74
```

The start page and `reports.json` list all versions. Each version keeps its own address, cover, anonymised runs and 1920×1080 WebP pictures. Open a place for the divider and choose **Full size** to scroll at 1:1. A report without a video shows the route and stills. Only `--replace` can rebuild an existing version.

2. Make the film when the machine is free. This uses ffmpeg, ffprobe and the Xcode compiler for the Mac drawing helper. The default encoder is CPU H.264. For a short trial add `--only fast-road --seconds 2` and use a separate output folder. Optional encoders are `--encoder libx265`, `--encoder hevc_videotoolbox` and `--encoder h264_videotoolbox`. The last two use hardware.

```sh
python3 -B tools/gauntlet/film.py report-work/report report-work/film-v74
```

3. Review the film, thumbnail and text. Then put it on YouTube, by this command or by hand:

```sh
python3 -B tools/gauntlet/site.py upload report-work/site v74 report-work/film-v74 --site-at https://OWNER.github.io/REPO/
```

It shows the channel, asks for its name, uploads the film unlisted (`--public` for everyone), and writes its link into the page. The same film is never sent twice, a broken upload goes on where it stopped, and nothing on the channel is ever deleted. `site.py add` does both steps with `--film FOLDER --upload`; without that switch nothing is uploaded. Once before: create a "Personal" app with a Desktop client at console.cloud.google.com/auth/overview/personal, enable YouTube Data API v3, save the client file as `.youtube/client.json` in the main checkout, and run `python3 tools/gauntlet/youtube.py login`. Git must ignore that folder.

By hand: replace `[REPORT URL]` in `description.txt` with the public address ending in `/v74/`. Upload `film.mp4` by hand on YouTube, allow embedding, and use `title.txt`, `description.txt`, `tags.txt` and `thumbnail.jpg`. Keep the full film untrimmed so its clock matches the page.

4. After an upload by hand, paste the URL or video ID into the command below. This edits only the version page and `reports.json`. If you already have the URL at step 1, add `--video URL_OR_ID` there instead.

```sh
python3 -B tools/gauntlet/site.py video report-work/site v74 URL_OR_ID
python3 -B tools/gauntlet/site.py check report-work/site
```

5. Review the privacy and size checks. Add `--forbid WORD` for extra checks. The tool warns above 800 MB total or 50 MB for one file. Push the contents of `report-work/site`, including `.nojekyll`, to the reports repository and serve its root with GitHub Pages. Keep the upload folder and original reports private.

Double-click `index.html` to check pictures and charts offline. On Pages the player contacts YouTube only after **Play film**. A blocked or local player offers a direct link instead. Check playback and the route jumps on the published page.

## What it cannot do

- It works with the one build of the game that xnative supports: the route calls the game's script functions by their address.
- Traffic and people differ from run to run, and the car is the one beside your save. `noise.json` says how far equal runs lie apart; `compare` uses it and says when a difference is too small to count. Without that file nobody has measured it yet.
- Fog, explosions and missions are not in it.
- "Below 30 FPS" counts half seconds, not single pictures. "Slowest 1%" is of single pictures.

`compare.txt` is the same route without car and figure, for scene players that cannot move those (WinMac).

## Filming a run

`recorder/build.sh FOLDER` builds "Gauntlet Recorder.app", which films only the game's window with the Mac's own video encoder. macOS asks once whether it may record the screen, and again after every new build. `recorder/film.sh APP OUT.mov LOG COMMAND...` starts a game and films it, `recorder/side_by_side.py LEFT.mov RIGHT.mov OUT.mov` puts two films next to each other, place by place. A film takes about 0.75 GB a minute. It keeps every new picture the screen gets, up to 120 a second, so made-up pictures are in it too. The folder of LOG must be new; the details of the filmed run are kept beside the film, and the report names its kind of frame generation and its pictures a second. Take speed numbers only from runs without a recording: the report refuses filmed runs as numbers.
