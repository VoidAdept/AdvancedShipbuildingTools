# Changelog

## 0.2.1

Fixes:
- Part scales were not applied to the ship after leaving the builder when the save held more than one
  ship. Each ship's record is now matched against the ship on its own.

## 0.2.0

New:
- **Part scale.** A new Scale window under the position window: < and > (steps of 0.01, 0.05 or 0.25)
  and Reset. A part is scaled about its origin, 0.25x to 4x, every piece of it. In the builder it is
  drawn at the new size at once; on the ship itself each scaled part is rebuilt at its new size, so
  its collision matches (after leaving the builder, after a load, and when the game loads the ship
  again). Engine effects (flames and the like) move and grow with the part. Scales are kept in the
  co-save, and Copy / Paste carry them too.
- **Parts with an interior** (habs, cockpits, bays, dockers) are not scaled: their Scale window is
  greyed out ("Module incompatible for scaling"). A new **Dangerous** section in the settings allows it
  ([Dangerous] bScaleInteriorParts, off by default: the interior is not scaled with the part). Which
  parts count: [Dangerous] sInteriorHints.
- **Turn a selection as one piece.** Ctrl-click several parts: the rings move to the middle of the
  selection and are drawn round all of it, and the turn controls (rings, arrows, typed angles) turn
  every selected part, with anything attached further out, about that middle as one connected piece.

Fixes:
- Joining or turning a group that holds turned parts (groups built at different angles) no longer
  drops connections: the snap code now moves the turned parts' attachment points with the whole
  selection, its turn included, instead of following only the drag's distance.
- Co-saves are written again: the game's "save finished" event on 1.16.244 was missed, so shifts and
  turned nodes were not kept in saves.
- Saved edits (shifts, turned nodes, scales) are found again when the builder opens: the ship can sit
  at another height in the builder than when they were recorded, and parts are now matched by model
  and place (the game renumbers parts when a ship with parts removed is saved, so Part IDs can point at
  other parts).
- Leaving the builder without saving keeps scaled parts scaled.
- The overlay's windows (now with the Scale window) still shrink together to fit one column.

Faster (with thanks to DosSantos for the profiling):
- While the add-part list (or the paint screen) is open, the mod's periodic re-reads wait, so the list
  scrolls smoothly.
- The snap graph skips re-reading every piece's links when no part was placed, moved or removed since
  the last read (a full re-read still happens every 10 s, and always without the snap patch).
- The ship model looks each node's link up directly instead of scanning every link per node.
- Link reading uses one fixed buffer instead of an allocation per block.
- The distance between linked nodes is only worked out with diagnostics on (only they use it).

## 0.1.2

New in the axis window:
- **Type an exact angle.** Click an X / Y / Z value, type the angle (a minus key flips the sign), Enter
  applies it, Esc cancels. While typing, keys go to the box, not the builder.
- **Copy / Paste** a part's turn, pivot and shift onto another part.
- **Padlocks** at the end of each X / Y / Z row, in the axis window (turn) and the position window
  (shift). A locked axis keeps its value: its ring and shift arrow on the part are hidden, its row's arrows
  and value box do nothing, and keys, typed angles, Reset and Paste leave it alone. The locks apply to
  whichever part is selected and are kept between sessions.

Undo and redo:
- The builder's own undo and redo now bring back the mod's turns, shifts and turned nodes as they were
  at that step. The mod remembers them for every layout of the ship seen in the session; a turn made
  after the last builder action goes with an undo of that action and comes back with its redo.

Fixes:
- Parts with pieces pitched just short of 90° (Antares Supra places hundreds at 89.75°) no longer get
  turned twice after an undo / redo nearby. The angle written to each piece is now exact at any pitch.
- A piece is judged "still turned" by its reference alone. A 3D that was only redrawn is written again
  instead of being taken as the part's new starting point.
- Parts placed this session (no Part ID yet, e.g. Antares Supra plating and adapter nodes) are found
  again after an undo / redo that moved them: the mod remembers every place the builder held them.
  Parts that follow a turned part keep following it by its registry entry, not by its position, so
  undoing a move of the turned part no longer drops the turn of everything attached to it.
- Turns are re-captured once the builder has finished remaking the ship after an undo / redo, not
  half-way through it (which captured every turned part twice).
- The overlay's windows shrink together to fit in one column when the screen is too short for them
  at the chosen UI scale, instead of spilling into a second column.

Faster:
- Class checks on game objects are cached: scans, part collection and the snap graph do far less work.
- The start-up scans run a few milliseconds per frame instead of stalling one frame (up to 1 s before).
- The every-300 ms node check only places the nodes it needs (it used to place every node on the ship).
- Co-save files are written on a worker thread, so a save does not wait on the disk (quitting to the
  desktop still writes before the game exits).

Experimental:
- **Any attachment type connects** (settings page, the overlay's Experimental window under "Attachment
  Rules", or [Experimental] bAnyNodeType): every attachment node mates with every other, whatever its
  type (equipment nodes, top, bottom and side nodes alike). Only the snap distance is checked. The
  add-part menu's list of parts that fit a node follows the same rule while the builder is open.

Robustness:
- A self-test at load writes one line saying which features are on for this game version. The settings
  page lists them, and the axis window says when any are off.
- [Snap] fDistanceScale and fAngleTolerance in the INI (and the settings page): how far apart nodes may
  be to snap, and how far a turned node's facing may differ and still snap like the original.
- With diagnostics and the debug overlay on, nodes where the snap code and the drawn model disagree by
  more than 5 cm get a red ring, and each command type gets its own line in the timing summary.

## 0.1.1

- New key (H by default, changeable in the settings) shows or hides the rotation and offset controls:
  the rings, the shift arrows and the axis and position windows.
- Smoother builder: the once-a-second upkeep (re-reading parts, the snap graph, the ship model) is spread
  over several frames instead of one, so it no longer causes a regular hitch.
- Faster builder start: the builder's part table is no longer searched for while the snap patches can
  find it for free (the search cost about 125 ms each time, up to eight times), the second start-up scan
  only runs when the first one missed something, and a research search that could freeze the game for 3
  seconds with diagnostics on now only runs from the debug dump key.
- The selection research code no longer compares memory every 50 ms outside diagnostics.
- With diagnostics on, the log gets a timing summary every 10 seconds (game and render threads).

## 0.1.0 (first release)

- Turn any ship part on any axis, in steps from 1° to 90°. Use the rings on the part or the axis
  window, in ship axes or the part's own axes.
- Parts attached further out swing with a turned part. It turns about the joint it hangs on, its own
  centre, or a chosen attachment point.
- Native snapping onto turned parts: attachment points are found where they are drawn, mate by the way
  they now face, and new parts are placed so the points meet.
- Turns are kept when the builder moves, re-snaps, undoes or redoes, and when a part is swapped for
  its next variant (Z). They survive Save & Exit.
- Shift a part's model up to 5 m per axis while its attachment points stay in place (kept per save).
- Individual node rotation (experimental, off by default; kept per save).
- Right-click part list: every part under the cursor, colour-highlighted, picked straight into the
  builder's own selection.
- Adjustable R / F deck step.
- Habs, cockpits, bays, dockers and landing gear can be locked to 90° steps (on by default).
- The overlay hides on the ship selection screen, the add-part list (vanilla and StarUI), the paint
  screen, and menus over the builder.
- Uses the game's own UI font; colours and sizes can be changed in the settings.
- Game addresses are resolved through the Address Library, and every patch site is checked before use.
