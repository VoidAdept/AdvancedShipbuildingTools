# Advanced Shipbuilding Tools

An SFSE plugin for Starfield that adds the tools the ship builder is missing:

- **Free rotation.** Turn any part on any axis, in steps from 1° to 90°. Drag rings drawn on the part,
  or use the arrows in the axis window. Parts attached further out swing with it, about the joint it
  hangs on, its own centre, or any of its attachment points.
- **Snapping that understands turns.** New parts snap onto a turned part's attachment points where
  they really are, facing the way they now face.
- **Shift.** Move a part's model by up to 5 m on each axis. Its attachment points stay where they were.
- **Individual node rotation** (experimental). Point a single attachment point another way.
- **Part selection.** Right-click to list every part under the cursor. Each part is highlighted in
  its row's colour, and you pick one from the list.
- **Deck step.** Set how far R / F move up and down.
- **Exact angles, copy and paste** in the axis window: type an angle, or copy a part's turn and shift
  onto another.
- **Axis locks.** A padlock on each turn and shift axis keeps that value fixed while you change the others.
- **Undo and redo that know about turns.** The builder's own undo and redo bring back each part's turn,
  shift and turned nodes as they were at that step.
- **Part scale.** Scale a part from 0.25x to 4x; on the finished ship it is rebuilt at that size, so
  its collision matches. Parts with an interior are left alone unless allowed in the settings.
- **Turn a selection as one piece.** Ctrl-click several parts and turn them together about their
  middle, staying connected.

Turns survive Save & Exit, because the game saves them itself. Shifts, node rotations and scales are
kept in a small file next to each save.

Made and tested on **Starfield 1.16.244** (Steam). Game addresses are resolved through the Address
Library, and every patch site is checked before it is written. On another game version, anything that
no longer matches switches itself off instead of patching the wrong place.

## Requirements (players)

None of these are included; install them separately:

- [Starfield Script Extender (SFSE)](https://www.nexusmods.com/starfield/mods/106)
- [Address Library for SFSE Plugins](https://www.nexusmods.com/starfield/mods/3256)
- [SFSE Menu Framework](https://www.nexusmods.com/starfield/mods/18201) 1.2.0 or later. It draws the
  overlay and hosts the settings page.

The player-facing readme that ships with the mod is [`release/README.md`](release/README.md).

## Building

You need Visual Studio 2022 (the "Desktop development with C++" workload), git, and
[xmake](https://xmake.io) 3.x.

```powershell
pwsh ./setup.ps1                                  # once: fetches the pinned dependencies into lib/
pwsh ./setup.ps1 -Deploy "D:\MO2\mods\Advanced Shipbuilding Tools"   # optional: copy every build there
xmake                                             # build; staged in dist\ (laid out as a mod)
xmake build ast-tests; xmake run ast-tests        # unit tests for the platform-independent code
release\package.cmd                               # the release zip (DLL + INI + readme, no PDB)
```

`setup.ps1` checks out exact commits of the two libraries the mod builds against:

| Library | What for | Licence |
|---|---|---|
| [CommonLibSF (QTR fork)](https://github.com/QTR-Modding/commonlibsf) | Game types, SFSE plugin interface | GPL-3.0-or-later with modding exceptions |
| [SFSE-MCP](https://github.com/QTR-Modding/SFSE-MCP) | SFSE Menu Framework client SDK (Dear ImGui API) | MIT |

zlib and lz4 come from xmake's package repository. They are used to read the game's UI font out of
its archive.

If a deploy folder already holds an INI, the build never overwrites it.

The unit tests need no game and build with any C++20 compiler:

```sh
clang++ -std=c++20 -I src tests/CoreTests.cpp src/core/Gizmo.cpp src/core/Panel.cpp -o core-tests && ./core-tests
```

## How it works

Start with the overview at the top of [`src/plugin.cpp`](src/plugin.cpp). Each source file opens with
an explanation of its part. In short:

| Path | What it is |
|---|---|
| `src/plugin.cpp` | Entry point and load order |
| `src/game/Runtime.*` | Game-thread logic: finds the ship's parts, builds the tree of how they are joined, turns and shifts them, and keeps them that way while the builder rebuilds them |
| `src/game/SnapPatch.*` | Patches to the builder's snap code so it sees turned and shifted parts as they are drawn |
| `src/game/GameAddress.*` | Finds the game's code through the Address Library (works across game versions) |
| `src/game/CoSave.*` | Per-save file for what the game cannot store (shifts, turned nodes) |
| `src/game/ShipModel.h` | A plain-data model of the ship (parts, pieces, nodes) |
| `src/ui/Overlay.cpp` | Rings, windows, arrows and the right-click list (Dear ImGui via SFSE Menu Framework), plus mouse capture |
| `src/ui/SettingsPage.cpp` | The settings page |
| `src/ui/GameFont.cpp` | Converts the game's own UI font for the overlay (the font itself is never shipped) |
| `src/core/` | Pure maths and layout: rotations, projection, ring and arrow dragging, window layout. Unit-tested |
| `src/probe/` | Safe memory reads, RTTI class names, and a memory-graph scan used to find game objects |
| `data/` | Files shipped with the mod (the INI) |
| `docs/CHEATSHEET.md` | **Ship builder modding cheat sheet**: addresses, IDs, layouts and hook points |

## Licence

[GPL-3.0-or-later](COPYING) WITH [Modding Exception AND GPL-3.0 Linking Exception (with Corresponding Source)](EXCEPTIONS),
the same licence as CommonLibSF, which the mod links.

Specifically, the **Modded Code** is Starfield (and its variants), and the **Modding Libraries** include
[SFSE](https://github.com/ianpatt/sfse), the Address Library for SFSE Plugins and SFSE Menu Framework.

In short: you may use, change and share this mod. If you distribute a build of it, or of a mod that
includes its code, you must also make that source available under this same licence.

The SFSE-MCP SDK it builds against is MIT-licensed; the game's UI font is never included (it is converted
from the player's own copy at run time).
