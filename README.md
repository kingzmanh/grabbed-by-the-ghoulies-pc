# Grabbed by the Ghoulies — PC Native

A native Windows version of *Grabbed by the Ghoulies* (Rare / Microsoft Game Studios, Xbox, 2003).
No emulator: the game's original x86 code runs directly on the PC's CPU, and a small runtime replaces
the Xbox system around it (kernel, Direct3D 8, DirectSound, controllers, file system) with Windows,
Direct3D 9, XAudio2 and XInput.

**This repository contains no game files.** You need your own copy of the game:

- **Grabbed by the Ghoulies (USA)** for the original Xbox, as a disc image (`.iso`, either XISO or a
  full Redump image) or an already extracted game folder.

*Grabbed by the Ghoulies* © Microsoft, developed by Rare. This is a fan preservation project and is not
affiliated with or endorsed by either of them.

<p align="center">
  <img src="docs/gameplay.png" width="49%" alt="Cooper in the Grand Hallway, widescreen, with character shadows">
  <img src="docs/pause.png" width="49%" alt="Pause book in widescreen">
</p>

## Installing

Run **`Grabbed by the Ghoulies Setup.exe`**, point it at your disc image or game folder, choose a folder and
press **Install**.

<p align="center"><img src="docs/setup.png" width="420" alt="The setup window"></p>

The setup checks that your copy is the supported USA release. It then extracts the disc, writes the PC
executable with the game's own icon (taken from your copy), and adds desktop and Start menu shortcuts plus an
entry in Windows' installed apps.
About 2.7 GB of disk space is needed.

- No admin rights are needed. The default folder is `%USERPROFILE%\Games\Grabbed by the Ghoulies`.
- Saves and settings are kept next to the game. Uninstalling asks whether to keep them.

Scripted install:
`"Grabbed by the Ghoulies Setup.exe" /S /source <iso|folder> /dir <folder> [/nodesktop] [/nostartmenu]`.
Scripted removal: `Uninstall.exe /uninstall /S [/delsaves]`.

### Updating

1. Download the newest `Grabbed-by-the-Ghoulies-PC-Setup.exe` from the
   [releases page](https://github.com/kingzmanh/grabbed-by-the-ghoulies-pc/releases/latest) and close the game.
2. Run it and choose the folder the game is installed in.
3. Leave the game box empty and press **Update**. Saves and settings are kept.

## Playing

- **Widescreen 16:9** uses the game's own wide mode: wider view and adapted HUD. The 4:3 menus and hint
  screens are filled to the full width too (both can be switched off).
- **60 fps**: choose 30 fps (the original) or 60 fps under *Video > Frame Rate* in the game window, also while
  playing.
- **Video menu** (in the game window): internal resolution from 1x (640×480) up to 6x, aspect ratio,
  upscale filter, FXAA, contrast-adaptive sharpening, anisotropic filtering.
- **Alt+Enter**: borderless fullscreen. **F12**: screenshot.
- Settings are saved in `Grabbed by the Ghoulies.ini`. Audio options (volume, reverb) are in its `[audio]` section.

### Controls

Up to 4 controllers, hot-pluggable. Xbox/XInput pads take the first ports, then PlayStation pads in the
order they connect. The keyboard always feeds player 1 as well.

| Xbox | Xbox One / 360 / Series pad | PlayStation (DualShock 4 / DualSense / Edge, USB or Bluetooth) |
|---|---|---|
| A / B / X / Y | A / B / X / Y | Cross / Circle / Square / Triangle |
| White / Black | LB / RB | L1 / R1 |
| L / R trigger | LT / RT | L2 / R2 (analog) |
| Start / Back | Menu / View | Options / Share-Create or touchpad click |
| Thumb clicks | LS / RS | L3 / R3 |

Rumble works on all of them, and PlayStation pads also get a Ghoulies-green lightbar. PlayStation pads are
read directly over HID, so DS4Windows or Steam Input are not needed.

| Xbox | Keyboard |
|---|---|
| Left stick | W A S D |
| Right stick | Numpad 8 / 4 / 2 / 6 |
| D-pad | Arrow keys |
| A / B / X / Y | Space or J / K / U / I |
| Black / White | O / P |
| L / R trigger | Q / E |
| Start / Back | Enter / Esc |

## How it works

| Part | Where |
|---|---|
| Fixed-base EXE whose image reserves the Xbox address range (0x11000–0x577000), so the XBE runs at its original addresses | `src/stub` |
| XBE loader, Xbox kernel exports on Win32 (memory, threads, events, files, timers), fake KPCR per thread | `src/rt/xbe.c`, `kernel.c`, `kfile.c`, `thread.c` |
| Library entry points found with XbSymbolDatabase, patched with jumps to PC implementations | `src/rt/hooks.c`, `src/rt/gen_tables.h`, `tools/gen_tables.py` |
| Direct3D 8 (Xbox) → Direct3D 9: render states, NV2A register-combiner pixel shaders and Xbox vertex shaders translated to HLSL, swizzled textures, render targets at any internal scale, widescreen | `src/rt/d3d_*.cpp` |
| DirectSound → XAudio2: the game's XACT engine runs unchanged on a native voice/stream mixer (envelopes, mixbins, 3D/HRTF math from the title) | `src/rt/dsound.cpp` |
| The Xbox audio DSP's program (I3DL2 room reverb, crosstalk, speaker mixdown): taken from the game while it runs (Microsoft's resident program from the game's DSound library, the game's own effects image decrypted with the XDK scheme), each DSP56300 instruction decoded once into a handler table | `src/rt/gp_dsp.c`, `src/rt/dsp/`, reference tool `tools/dsp/ref/` |
| Controllers: XInput, DualShock 4 / DualSense over HID, keyboard | `src/rt/xapi.c`, `src/rt/pad.c` |
| Window, menus, settings | `src/rt/window.c` |
| Installer: XDVDFS (XISO / Redump) reader, version check, game icon from the XBE's save image (written into the installed exe), shortcuts, uninstaller; the runtime is embedded | `src/setup/setup.c`, `res/setup.rc.in` |

### Character viewer

`tools/models` reads the game's `.bnl` bundles and exports every character model, with textures and
cel-shading ramps, to glTF (`python tools/models/export_models.py`, using your extracted disc).
`CharacterViewer/View Characters.bat` opens a browser viewer for switching between them quickly.

## Building

Needs Visual Studio 2022 or later with the C++ desktop workload (32-bit MSVC), CMake and Ninja.

```bat
build.bat
```

The output goes to `build\bin` (`Grabbed by the Ghoulies.exe`, `ghoulies.dll`), and the installer to
`build\dist`. The game is a 32-bit Xbox program, so the port must be built 32-bit. For development,
put the extracted disc in a `disc` folder next to the project (it is searched upward from the exe), or set
`[paths] disc=` in the ini. `tools/hidden_test.ps1` runs the game hidden and muted with an input bot and
periodic screenshots.

## Credits

- DSP56300 instruction semantics from [xemu](https://github.com/xemu-project/xemu) (espes, GPL-2.0), used in
  `src/rt/dsp/` and the offline reference in `tools/dsp/ref/`.
- [XbSymbolDatabase](https://github.com/Cxbx-Reloaded/XbSymbolDatabase) (MIT) to find the XDK library functions.
- `ref/xboxkrnl.h` from [nxdk](https://github.com/XboxDev/nxdk) (CC0).
- Model format notes from [project-grabbed](https://github.com/x1nixmzeng/project-grabbed) by x1nixmzeng.
- The character viewer uses [three.js](https://threejs.org) (MIT).

## License

GPL-2.0-or-later (see `LICENSE`), because the audio DSP part includes code from xemu under that license.
`ref/xboxkrnl.h` and `ref/xboxkrnl.exe.def` are CC0 (nxdk). This license covers our code only: the game itself
is not included and remains © Microsoft / Rare.
