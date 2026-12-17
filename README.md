# gtarun

gtarun runs the original Windows PC release of **Grand Theft Auto: San Andreas** natively on Apple Silicon Macs. It does not use Wine, Rosetta or a decompilation. It loads the unmodified `gta_sa.exe`, recompiles its 32-bit x86 code to ARM64 at run time, and provides the Windows APIs the game calls.

**This repository contains no game files.** You need your own copy of the game: see [Game files](#game-files).

## How it works

- **x86 lifter** (`recomp/`): Zydis decodes guest instructions, and each block is lifted to LLVM IR. The lifter covers integer ops with EFLAGS, string ops, locked read-modify-write, x87 (including the precision-control bits) and SSE/SSE2.
- **Tiered JIT** (`runtime/`):
  - Tier 1 compiles blocks quickly. Hot code is recompiled at O2 on a background thread, as regions that keep loops and local branches together, with direct calls inlined up to three deep.
  - At startup the executable and its DLLs are scanned statically and precompiled in the background.
  - Compiled code is cached next to the exe and reused only while the guest bytes still match, so code patched by mods is recompiled.
- **Win32 layer** (`win32/`): the PE loader (relocations, imports, TLS), threads and TEBs, the guest heap, and native implementations of the kernel32, user32, advapi32, winmm, ole32, ws2_32, dsound, dinput8, xinput and d3d9 functions the game and common plugins use.
  - Windows and input come from SDL3.
  - DirectSound buffers are mixed into CoreAudio.
  - Direct3D 9 calls go to [DXVK](https://github.com/doitsujin/dxvk), built natively for macOS, which runs on Vulkan via MoltenVK on Metal.
- **Verification** (`tests/`):
  - `difftest` JIT-compiles random instruction forms and compares registers, flags, x87, XMM and MXCSR with the Unicorn emulator.
  - `GTARUN_VERIFY=N` runs the first N executions of each block in Unicorn too, and reports any difference.

The game runs from the menu into gameplay with SilentPatch, CLEO 5 and ASI plugins loaded. Measured on an M1:
- Booting to Direct3D takes 2.5 s with a cold JIT cache (18.6 s before the tiered JIT) and 0.4 s with a warm one.
- The intro runs at 85–100 fps.

## Requirements

- An Apple Silicon Mac. It was developed on an M1 running macOS 15.
- Homebrew packages:

  ```sh
  brew install cmake ninja meson pkg-config glslang llvm lld zydis zycore-c sdl3 unicorn molten-vk vulkan-loader
  ```

## Build

```sh
git clone --recursive https://github.com/thebornster/gtarun.git
cd gtarun

# DXVK, built natively; gtarun loads it from build/dxvk at run time
meson setup build/dxvk third_party/dxvk --native-file third_party/meson-arm64-native.ini --buildtype release
ninja -C build/dxvk

# gtarun, tools and tests
cmake -S . -B build -G Ninja
cmake --build build
ctest --test-dir build
```

`third_party/dxvk` is a submodule pinned to a commit of the [generalsx-project macOS fork of DXVK](https://github.com/generalsx-project/dxvk/tree/generalsx-macos-v2.6).

Optional: Xbox 360-style pads in X mode, such as the Logitech F710, need SDL built with libusb. Build SDL3 from source with `-DSDL_HIDAPI_LIBUSB=ON -DSDL_HIDAPI_LIBUSB_SHARED=OFF` and install it to `third_party/sdl3`; CMake prefers that build over Homebrew's.

## Game files

Use your own legally obtained copy of the Windows PC release. gtarun targets the **v1.0 US `gta_sa.exe`**, and other executables are not supported. Copy the game folder into `game/<name>/`, which git ignores.

```sh
build/gtarun game/<name>/gta_sa.exe
```

Settings and saves go to `game/drive_c/My Documents/GTA San Andreas User Files`. `tools/app/make_app.sh` wraps an install in a macOS app bundle.

Do not open issues or pull requests that contain game files.

## Options

| Variable or flag | Effect |
|---|---|
| `GTARUN_FULLSCREEN=0` | start windowed (Cmd+Enter or Alt+Enter toggles fullscreen) |
| `GTARUN_FPS=1` | print the average FPS and the slowest frame each second |
| `GTARUN_VERIFY=N` | lockstep-check each block's first N executions against Unicorn |
| `GTARUN_PROFILE=<dir>` | F11 records a 15 s profile into `<dir>` |
| `GTARUN_SHOT=<dir>` | save every 300th frame as a BMP |
| `GTARUN_WATCH=<file>:<addr>:<len>[,...]` | append guest memory to a file every frame |
| `W32_LOG=1` | log Win32 calls to stderr |
| `--interp`, `--no-cache`, `--stop-at <hex>` | interpret only, skip the JIT cache, exit at an address |

## Tools

- `tools/modding/`: scripts to patch `.img` archives and `.txd` textures and to build small ASI plugins, plus SteeringFix, a plugin that makes vehicle steering independent of the frame rate.
- `tools/tehran/`: scripts that generate a Tehran district as game models from OpenStreetMap data. The input data is not included. Download it yourself and respect each source's licence (see [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)).

## Legal

gtarun's own code is released under the [MIT License](LICENSE). gtarun is an independent project. It is not affiliated with or endorsed by Rockstar Games or Take-Two Interactive, who own Grand Theft Auto: San Andreas. This repository contains no code or assets from the game. Third-party components and data sources are listed in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
