# Changelog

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
