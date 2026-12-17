# gta-sa-port

gtarun runs the PC 1.0 US `gta_sa.exe` on macOS ARM: a JIT recompiler with HLE Win32 (`win32/`), D3D9 through DXVK and MoltenVK, and SDL3 for windows and input.

## Installs

Every install runs on the same gtarun: `build/gtarun game/<install>/gta_sa.exe`.

- `game/sa`: vanilla.
- `game/sa_mod`: SilentPatch, StreamMemory, and a patched `gta3.img` (the Iran content).
- `game/sa_plus`: fixes only, no content changes. Most folders are symlinks to `../sa`.
  - Root: SilentPatch (`SkipIntroSplashes=1`), StreamMemory, and the Silent ASI loader (`vorbisFile.dll`).
  - `scripts/`: GTASA.WidescreenFix (`SMAA=0` and `HQRadarDisc=0`, because `d3dx9_43.dll` is missing), GInputSA (`[Pad1] ControlsSet=2`, the GTA IV scheme) and SteeringFix (ours, see below).
  - `models/`: holds GInput's button textures next to symlinks to `../../sa/models/*`.

Settings and saves are shared by all installs: `game/drive_c/My Documents/GTA San Andreas User Files`.

## Controller (Logitech F710)

- Use the F710 in **X mode**. In D mode macOS's HID driver takes it over: buttons work, but rumble can't work (SDL reports none, and raw HID output reports are silently ignored).
- X mode has no macOS driver, so SDL drives the pad over libusb. Homebrew's SDL is built without libusb. gtarun links `third_party/sdl3`, built from `third_party/SDL3-3.4.18` with `-DSDL_HIDAPI_LIBUSB=ON -DSDL_HIDAPI_LIBUSB_SHARED=OFF` against Homebrew libusb. `CMakeLists.txt` prefers this build over Homebrew's.
- `win32/xinput.cpp` maps SDL gamepads to XInput 1.3 for GInput, by name and by ordinal (2, 3, 4, 5, 100).
- Pad 1 uses GInput's GTA IV scheme (`ControlsSet=2`), close to GTA V. Y, not B, goes back in menus. The button layout is still to be revisited.

## SteeringFix (`tools/modding/steeringfix.c`, built by `build_steeringfix.sh`)

- Cars, bikes and boats ease steering towards the stick by `k * timestep` per frame, so at high fps steering reached full lock ~20% later than at 30 fps. The plugin replaces the timestep loads at 0x6AD831, 0x6AD8F0 (car), 0x6BE46A, 0x6BE5C4 (bike) and 0x6F0C27 (boat) with a 30 fps-calibrated exponential step.
- `SteeringFix.ini` `[Steering] Response=<percent>` scales the speed. 100 (the 30 fps ramp) felt best; 130 felt heavier.
- Open: with the limiter off, driving still feels clearly worse than at 30 fps, though acceleration, top speed and the steering ramp now match. Next step: record both rates with the fix on (command below) and compare yaw response to steering, then look for other frame-rate-dependent handling code. CJ pedalling bikes slowly with the limiter off is likely a related frame-counted bug, not yet investigated.
- Recording: `GTARUN_WATCH=drive.txt:B7CB5C:4,B7CB84:4,B73458:2,B7CD98@58C@58C:4,B7CD98@58C@494:4,B7CD98@58C@49C:8,B7CD98@58C@44:C,B7CD98@58C@50:C` (timestep, time, pad 1 stick X, then the player vehicle's raw steer, steer angle, gas and brake, move speed, turn speed).

## Debugging

- `W32_LOG=1`: log Win32 calls to stderr. The output contains binary data, so use `grep -a`.
- `GTARUN_FULLSCREEN=0`: start windowed. The game starts fullscreen on first focus by default.
- `GTARUN_WATCH=<file>:<addr>:<len>[,...]` (hex): append those guest bytes to the file once per frame. An address can follow pointers: `B7CD98@58C@494` reads the pointer at B7CD98, adds 58C, reads that pointer and adds 494.
- `--stop-at <hex addr>`: exit when execution reaches that block. 748710 is WinMain. This runs startup with no window.
- Startup finishes fast because of the JIT cache (`gta_sa.exe.jitcache`, next to each exe). Changing the lifter source rebuilds it, so the next launch is slow.

## Pitfalls already hit

- ASI plugins locate their ini through `GetModuleFileName`. Modules under the game directory must report their real path, such as `C:\GTA\scripts\GInputSA.asi`; otherwise they silently run on defaults.
- GInput turns off the game's vibration default (it overwrites the code at 0x5744A3) and copies `Vibration=` into FrontEndMenuManager+0x20 (0xBA6768).
- x87 precision: Direct3D 9 `CreateDevice` sets single precision unless `D3DCREATE_FPU_PRESERVE` is passed. The lifter honours the precision control bits (`fprec`); CWeather depends on this, or lighting flickers.
- If the game hits a Win32 function we haven't implemented, gtarun stops with `hle: unimplemented <dll>!<name>`. Add a stub or an implementation in `win32/`.
- Never kill or launch gtarun while the user might be playing.
- JIT cache bug (open): SteeringFix once had `mov word ptr [esp+eax-3], imm16`. It ran fine when freshly compiled but crashed with a host SIGBUS on later launches, when the code came from `gta_sa.exe.jitcache`. The plugin now uses byte stores; the lifter or cache bug itself is not fixed.
