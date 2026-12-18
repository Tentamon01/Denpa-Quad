# Denpa Quad

A native Windows port of the 3DS **Denpa Men** games (no emulator): the game's ARM code is translated to C++ and linked
against a hand-written runtime that provides the 3DS system services, an OpenGL renderer for the GPU, audio, input and
a virtual camera / radio-wave scanner (catching Denpa Men needs both).

> **No game data is included, and none ever will be.** You need your own legally obtained, decrypted dumps of the games.
> The translated game code (`build\gen*`) and the finished game executables (`build\denpa*.exe`) contain the game, so they
> stay on your machine. Please do not upload them.

## Status: v0.0.x, early testing

| Game | State |
| --- | --- |
| 1: The Denpa Men: They Came By Wave | Playable up to the first catching tutorial and beyond (the tutorial, radio waves, party and house screens work). Still rough: some audio crackle, no touch-screen polish, many features untested. |
| 2: The Denpa Men 2 | Not started yet (files can be extracted). |
| 3: The Denpa Men 3 | Not started yet (files can be extracted). |
| 4: Denpa Ningen no RPG FREE! | Builds, stops at a black screen. |

What works around the games:

- **Launcher** (`launcher/`): game cards with the games' own logos (read from your files), a Denpa Man designer with the
  game's real face parts and antennas, and "Send to game".
- **In the game window**: Options (rebind keys, master/music/effects volume), Game menu (save states, 5 slots),
  Cheats (Gateway / Action Replay codes in `cheats\<n>.txt`), Denpa Men > Import from launcher (game 1).
- **Graphics** (Options > Graphics, saved per game): internal resolution 1x to 5x (the 3D and the menus are drawn at the higher size and shown
  straight from the GPU), texture smoothing for 3D (bilinear, or trilinear + anisotropic), and an **experimental 60 fps patch** (game 1 only for now):
  battles and dungeons run at 30 fps on the 3DS; the patch starts each frame at the next screen refresh and halves the game's nominal frame time, so
  dungeon walking and the battle swirl keep their normal speed. Other fixed-step animations may still be too fast (being checked scene by scene), so it is off by default.
- **Hotkeys** (rebindable): Tab fast-forward (hold), F5 save state, F8 load state, F6 next slot.
- **Controls** (defaults): arrows, Z = A, X = B, A = X, S = Y, Q/E = L/R, Shift = Select, Enter = Start (Options > Controls).
  Right mouse drag turns the virtual camera; left click on the bottom screen is a touch.

## What you need

- Windows 10/11, 64-bit, with a GPU that has OpenGL 3.3
- Visual Studio 2022 Build Tools with **Desktop development with C++**
- Python 3.10+
- .NET 10 SDK (to build the launcher) or the .NET 10 Desktop Runtime (to run the released launcher)
- Your own decrypted game dumps (`.cxi` or `.3ds`) placed in the project folder, named like this:
  `The Denpa Men.cxi`, `The Denpa Men 2 .cxi`, `The Denpa Men 3 .cxi`, `z042 - Denpa Ningen no RPG FREE!.3ds`

## Build and run (game 1 as the example)

```powershell
# 1. extract the game files (stay out of version control: build\, extracted\ are ignored)
python tools\ncch.py "The Denpa Men.cxi" extracted\1
python tools\blz.py extracted\1\exefs_code extracted\1\code.bin
python tools\romfs.py "The Denpa Men.cxi" extracted\1\romfs
python tools\unpack1.py extracted\1\romfs extracted\1\unpacked    # game 1: containers used for the launcher's Denpa Man pictures
python tools\scan1.py extracted\1\romfs extracted\1\scan

# 2. translate the game code and build the runtime (takes a few minutes the first time)
.\build.ps1 -Game 1

# 3. build the launcher and start it
dotnet build launcher -c Release -o build\launcher
.\Launcher.bat          # or just: .\play1.bat
```

In the launcher, click **ROM…** on a game card, pick your decrypted file, and answer Yes to set it up (extract + build, in a progress window). PLAY unlocks when that is done. `play1.bat` starts game 1 directly.

## Folders

- `translator/` ARM11 to C++ lifter (writes `build\gen<N>`)
- `runtime/` the hand-written runtime: HLE of the 3DS services, PICA200 to OpenGL renderer, DSP audio, save states,
  cheats, options, Denpa Man import
- `launcher/` the WinForms launcher
- `tools/` extraction helpers for the game images
- `NOTES.md` working notes: formats, addresses, how things were figured out

## Reporting problems

Please include the game number, what you did, and the last lines the game window printed (run it from a terminal).
Do not attach game files or save states from the original game dumps you are not allowed to share.
