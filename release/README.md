# Advanced Shipbuilding Tools

Turn and scale ship parts in Starfield's ship builder: any axis, in steps from 1 to 90 degrees, with
rings on the part and a panel of values. Parts snap onto turned parts' attachment points, keep their
turns through Save & Exit, and follow the part they hang on.

## Requirements (install separately)

- **Starfield Script Extender (SFSE)**: https://www.nexusmods.com/starfield/mods/106
- **Address Library for SFSE Plugins**: https://www.nexusmods.com/starfield/mods/3256
- **SFSE Menu Framework**: https://www.nexusmods.com/starfield/mods/18201
  (draws the rings and panels, and holds the settings page)

None of these is included in this download.

## Install

Install with a mod manager, or copy `SFSE/Plugins/AdvancedShipbuildingTools.dll` and
`AdvancedShipbuildingTools.ini` into `Starfield/Data/SFSE/Plugins/`.

## Game versions

Made and tested on Starfield 1.16.244. The mod finds the game code it patches through the Address
Library, so it follows that code when an update moves it, and checks every patch site byte for byte
before writing to it. On a game version where something no longer matches, that feature switches off
(and says so in the log) rather than patching the wrong place. The log is
`Documents/My Games/Starfield/SFSE/Logs/Advanced Shipbuilding Tools.log`.

## Use

In the ship builder, select a part: the rings and the axis panel appear.

- Drag a ring, or use the arrows and values in the panel, to turn the part.
- **Right-click** over parts to list everything under the cursor (each highlighted in its row's
  colour) and pick one.
- **R / F** move up and down a deck; the step can be changed in the Experimental window (EXP).
- **Click a value** (X, Y or Z) to type an exact angle; Enter applies it, Esc cancels.
- **Copy / Paste** a turn and shift between parts.
- **Padlock** at the end of a row: locks that turn or shift axis, so nothing changes it until it's
  unlocked.
- The builder's **undo / redo** bring back turns, shifts and turned nodes as they were at that step.
- **Scale** window: < and > change the selected part's size (0.25x to 4x), Step changes how much,
  Reset puts it back. Parts with an interior (habs, cockpits, bays, dockers) are greyed out unless
  allowed under Dangerous in the settings.
- **Ctrl-click** several parts to turn them together as one piece, about their middle.
- **H** shows or hides the rotation and offset controls (rings, shift arrows, axis and position
  windows); the key can be changed in the settings.
- Settings: open the SFSE Menu Framework (F1) -> Advanced Shipbuilding Tools.

## Settings file

`SFSE/Plugins/AdvancedShipbuildingTools.ini`, also editable in game. `bDiagnostics=1` under `[Debug]`
writes a detailed log for bug reports.

## Licence

GPL-3.0-or-later with the modding and linking exceptions, the same licence as CommonLibSF. The source
code is published on GitHub: https://github.com/VoidAdept/AdvancedShipbuildingTools
