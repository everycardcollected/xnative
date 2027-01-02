# xnative

xnative runs one Xbox Series X|S game on Apple Silicon Macs. It is a single native Arm process that translates the game's x86-64 code to Arm64 and its Direct3D 12 calls to Metal 4. It does not use Wine, Rosetta, D3DMetal or a virtual machine.

It is written for this one game and is not a general Xbox emulator. The game is not included.

This is a personal project, open for other developers to read. There are no plans for releases, and issues and pull requests won't be handled. The game is playable, but there are still rendering errors and other bugs.

## How it works

- **CPU:** x86-64 code is translated to Arm64 at run time, block by block, as it is first reached. The translated code keeps x86 memory ordering, which the game's threads rely on. With an optional loader the processor keeps that order itself, see [Optional: x86 memory order in the processor](#optional-x86-memory-order-in-the-processor).
- **System:** the Windows and Xbox APIs the game calls are reimplemented on macOS, including threads and synchronization, file I/O, DirectStorage, audio and GameInput.
- **Memory:** the game's memory is mapped at its original addresses and shared with the GPU. Page protection catches writes to memory that backs a texture, so the Metal copy can be updated.
- **Graphics:** D3D12 command lists are recorded into an internal command stream. One thread encodes it as Metal 4 commands for the graphics, async compute and copy queues.
- **Shaders:** the game ships shaders as compiled AMD RDNA2 machine code. They are decoded and translated to DXIL, which Apple's Metal shader converter turns into Metal libraries. Where that route can't be used, Metal source is generated directly. Results are cached on disk.
- **Ray tracing:** the game traverses the console's BVH format inside its own shaders. xnative's own compiler rewrites those loops to use Metal's hardware ray tracing, and the scene is built as Metal acceleration structures instead of the console's BVHs.

Most of the code is C and Objective-C. Texture tracking and coherence are in Rust.

## Building

You need an Apple Silicon Mac with macOS 26.4 or later, Xcode 26 or later, Rust, and two Homebrew packages:

```bash
brew install opus ffmpeg
```

```bash
make -j4 run launcher
```

This makes `build/xnative_run` and `build/xnative_launcher`. To play you also need files that are not in this repository:

- `data/game/`: your own copy of the game
- `data/msc/libmetalirconverter.dylib`: from Apple's Metal shader converter

Then open `build/xnative_launcher` and press Play. Without saves it begins a new game. The settings come from `default-play.txt`; a `play.txt` of your own beside it goes first. The first loading can stand still for about four minutes while shaders are translated, and the first minutes of play stutter for the same reason. Later starts use what is already translated.

FSR 4 is left out of a plain build. With a copy of fsr4-native-macos in `data/fsr4`, add `XNATIVE_BUILD_FSR4=1` to the `make` command.

Some tests need recordings of the game that are not in the repository. The scripts in `tools/bench`, `tools/picture`, `tools/play` and `tools/sign` are the project's own test setup: they expect local folders such as `runs/` and `caches/` and are not made for use elsewhere, except `tools/play/get-order-loader.py` below.

It is developed on one M5 Pro with 48 GB of memory and has not been tested on anything else. It is played with a controller; there is no mouse support.

## Optional: x86 memory order in the processor

Apple's processors can keep x86 memory order themselves. The translated code then needs no extra work on each load and store, which takes load off the game's threads. xnative uses this by default when it can, and the game also runs without it.

macOS 27 allows it only for programs signed with a special entitlement from Apple, and xnative has none. It can start itself through a small signed program that does: the `wine` loader from [MetalSharp Wine](https://github.com/metalsharp/MetalSharp-Wine), by the MetalSharp project. Only that loader is used. No Windows code runs through Wine.

The loader is not included here. To add it:

1. Run `tools/play/get-order-loader.py`. It asks first, then fetches only the four small files it needs (a download of about 4 MB) out of the [MetalSharp Wine 17.0 release](https://github.com/metalsharp/MetalSharp-Wine/releases/tag/v17.0), checks the loader's checksum and signature, and puts it in `data/x86-order`. If you already have `MetalSharp-Wine-17.0-arm64.zip`, give its path and nothing is fetched. Other versions are not accepted.
2. After `make run`, `build/xnative_run --order-check` says "granted" when it works.

If the loader is missing or doesn't fit, the log says so and the game starts without it. To stop using it, delete `data/x86-order`.

Apple's permission belongs to MetalSharp's signature, not to xnative. If it is ever withdrawn, the loader stops working and the game starts without it.

MetalSharp Wine has [its own licences](https://github.com/metalsharp/MetalSharp-Wine/blob/v17.0/docs/LICENSES.md). xnative is not connected to the project.

## Code from other projects

Code, tables or ideas in xnative come from these projects. Comments in the code say where, as far as we know.

- [VIctory](https://github.com/Marvisak/VIctory), [BareMetalVI](https://github.com/BareMetalVI/BareMetalVI), [HybridMac](https://github.com/TheHandsomeShr3k/HybridMac), [WinMac](https://github.com/sahib453/WinMac)
- [larp-more-better](https://github.com/larp-more-better/larp-more-better), Legend, ragetools/openrage
- [Mesa](https://gitlab.freedesktop.org/mesa/mesa) (AMD addrlib) and AMD's machine-readable GPU ISA
- [nss-metal](https://github.com/MaximKotliar/nss-metal) and [fsr4-native-macos](https://github.com/UzenUPoZiTiV4ik/fsr4-native-macos)

It also uses Apple's Metal shader converter and MetalFX, AMD's FSR 4 and Redstone, Arm's Neural Super Sampling, ANR, FFmpeg and Opus. Their network files and libraries are not included.

## Licence

GPL-3.0-or-later, see [LICENSE](LICENSE). Parts by others keep their own licences, listed in [NOTICE](NOTICE).
