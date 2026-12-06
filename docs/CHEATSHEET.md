# Ship builder modding cheat sheet

This page covers what you need to hook Starfield's ship builder from an SFSE plugin, as worked out
while making Advanced Shipbuilding Tools. All addresses are for **Starfield 1.16.244** (Steam) and are
given as offsets into `Starfield.exe` (RVAs). Each one also has an **Address Library ID**, which stays
the same across game versions. Resolve addresses through the ID (see `src/game/GameAddress.cpp`), and
check the bytes before patching.

> Everything below was found by reverse engineering. It is accurate for 1.16.244 as far as this mod
> could test it. Field names in quotes are our names, not Bethesda's.

---

## 1. Telling where you are

| What | Where | Notes |
|---|---|---|
| Builder menu | `RE::UI::GetMenu("SpaceshipEditorMenu")` | Detect it with a `MenuOpenCloseEvent` sink. Some UI mods use other names, so match `*ShipBuilder*` or `*Spaceship*Editor*` |
| Builder screen ("mode") | `u32` at **menu + 0x1150** | 0 ship selection · 1 building · 2 / 4 a part held or selected · 3 add-part list (vanilla and StarUI) · 5 paint |
| Menus over the builder | any other `MenuOpenCloseEvent` while the builder is open | Ignore `CursorMenu`, `FaderMenu`, `HUDMessagesMenu`, `LoadingMenu` |
| Builder 3D scene root | `BSSceneNode` named **"Spaceship Editor"** (no parent) | Everything the builder draws hangs below it |
| Builder camera | `NiCamera` reachable from the menu object, or the world root's camera (ID **887308**, `Main::WorldRoot`) | CommonLibSF's table has 0 for 887308 on 1.16.244, but the Address Library has it |

The menu also holds its state objects inline. Their C++ classes include
`SpaceshipEditor::ModuleModeState_*` (Edit, Color...), e.g. `ModuleModeState_Color` at menu + 0x1528.

## 2. The ship's parts

While the builder is open, the ship is a set of ordinary world references (`TESObjectREFR`) in a
private **working cell**. Find it as the cell whose references carry a blueprint Part ID and are drawn
under the "Spaceship Editor" root.

| Thing | How to recognise / read it |
|---|---|
| Part ("module") | A group of references: an **origin marker** plus its pieces |
| Origin marker | Base form **0x3B** (plain marker) with no Part ID. It is created just before the part's pieces, so sorting by form ID puts it first. **The builder never turns it**, so any turn on it was made by a mod |
| Blueprint Part ID | `ExtraBlueprintPartOriginData`: `u32` at extra + **0x18**. Every piece of a saved part shares it. New parts have none until Save & Exit |
| Main model | The piece at the part's origin, else the largest. Ignore `*_Plug_*` face caps, decals (`BGSProjectedDecal`) and lights (`TESObjectLIGH`) |
| Model names | Don't rely on them. Vanilla uses `SMOD_*`; DLC and mods use `SFBGS050_SMOD_*`, `Qualic_SMOD_*`, `EMOD_*`, or no name at all |
| Saved ship | `PlayerCharacter::GetHomeShip()` → base `BGSGenericBaseForm::GetBlueprintCells()` |
| Changes discarded | The builder unloads the whole ship and reloads it: the part list goes empty while references still exist |
| Reference position | floats at ref + **0x8C** (x, y) and + **0x94** (z) |

`ExtraDataList` is a singly linked chain: its head is at list + 0x08, and each `BSExtraData` links on
through + 0x08. The payload starts after a 0x18-byte header.

### The builder's own part table

| Field | Layout |
|---|---|
| Builder object **B** | `this` of the second pair search (register R13 at `0x48A9D1`) |
| B + **0x20** | vector of `int` part-table indices: the parts being moved (empty after a click with no drag) |
| B + **0x98** → table **T** | |
| T + **0xA30** | vector of entries, **0x1E0** bytes each, one per part |
| entry + **0x148** | vector of pieces, 16 bytes each: `{ u32 reference handle, …, +8 snap template* }` |
| entry + **0x160** | vector of nodes in use, 8 bytes each: `{ u32 piece index, u32 node ID }` |
| T + **0xC48** / + **0xC60** | The builder's "which parts are joined" list: neighbouring entry indices (i32), plus where each entry's run starts |

A snap template also lists nodes a part does not use (for example those of its other flips). The
entry's node list tells you which nodes are live.

Other fields of an entry, read from a live entry (1.16.244):

| Offset | What it holds |
|---|---|
| entry + **0x08** | four flag bytes (`01 01 01 01` normally). They change while undo / redo remakes the ship |
| entry + **0x10** | the part's root position, ship space (3 floats) |
| entry + **0xC0** / **0xD0** | an axis-aligned bounding box: centre, then half-extents (3 floats each) |
| entry + **0x1B0** / **0x1C0** | a second copy of that box |

There is **no rotation** in the entry. Turning a part (with the mod, 0° to −90°) changed no word of
its entry; only moving it did (+0x10, +0xC0). The builder keeps each piece's angle on the reference
itself. Two consequences:
- The builder's bounding box stays the unturned one after the mod turns a part. Anything the builder
  checks against that box (overlap) sees the part as it was before the turn.
- On undo / redo the builder remakes every part. The table first empties (handles 0, flags change),
  then fills again with new references a few hundred ms later. Wait for it to settle before reading
  the parts: `Runtime::BuilderRebuilding` does this.

## 3. Attachment nodes ("snap nodes")

| Thing | Layout |
|---|---|
| Template | `BGSSnapTemplateComponent` embedded in the base form (`BGSMovableStatic`: at **+0x38**); component + 0x08 → `BGSSnapTemplate` |
| Template node map | at template + **0x98**: `{ node ID, record* }` pairs. The parent template at + **0xF8** has more nodes |
| Node record | `float pos[3]` (metres, piece frame), `float rot[3]` (degrees), + **0x18** `BGSSnapTemplateNode*` (the node's type) |
| Node facing | The +Y axis of the record's rotation (Rx·Ry·Rz, transposed). The axis is reliable but the sense is not: take the direction pointing away from the middle of the part's nodes |
| Links | `ExtraSnapLinks` on each piece: tables of `{ u32 other ref form ID, pairs* begin, end, cap }`, each pair `{ my node ID, their node ID }` |
| Stale links | The builder reuses reference handles, so a link can name a new part somewhere else. Only trust a link if its two nodes are within ~0.5 m |

### Functions

| Function | RVA | ID | Signature / notes |
|---|---|---|---|
| Node position | `0xA36480` | 60066 | `const float* (snapTemplate*, u32 nodeId)` → pos[3], rot[3] |
| Node type | `0xA36410` | 60065 | `BGSSnapTemplateNode* (snapTemplate*, u32 nodeId)` |
| Node types compatible? | `0xA37C80` | 60089 | `bool (nodeA*, nodeB*)` |
| Node taken? | `0x905170` | 56885 | called by the markers and both pair searches |
| Reference rotation | `0xB3D160` | 63286 | `float* (ref*, float out[12])`: three rows at +0, +0x10, +0x20 |
| Reference scale | `0xB380B0` | 63258 | `float (ref*)` |

## 4. The snap code

| Function | RVA | ID | Role |
|---|---|---|---|
| Snap step | `0x488C10` | 42969 | Of the pairs found, takes the one needing the smallest move, below a limit |
| Move held parts | `0x489AB0` | 42974 | Applies the snap move |
| Pair search | `0x489B70` | 42975 | Finds node pairs that may join (type check, then distance) |
| Second search | `0x48A730` | 42976 | Used for validation |
| Free-node check | `0x48B9B0` | 42981 | Used by the second search |
| Node-frame solver | `0x4956B0` | 43099 | Returns a full placement; the builder only uses the translation (at +0x30) |
| Alignment | `0x495B60` | 43100 | Places a part onto a node |
| Needed move | `0x495D90` | 43101 | The move to join two nodes |
| Placement | `0x49C220` | 43162 | |
| Markers | `0x843C30` | 54174 | Free-node markers |
| Nearest free node | `0x843D10` | 54176 | Uses part position + node offset, **ignoring the part's rotation** |
| Set part angles | `0x845170` | 54182 | |

**Rotation convention.** The snap code applies a reference's rotation as `v' = Σ v[i]·row[i]`, which
is the transpose of how the part is drawn. That is harmless for the builder's own 0/180° yaws, but it
mirrors any other turn.

### Patch sites used by this mod

Every site is checked byte for byte before writing (see `src/game/SnapPatch.cpp`).

| Site | Original code | Purpose |
|---|---|---|
| `0x843EFD` | `mov edx,esi; mov rcx,r12; call 0xA36480` | Node position, rotated by the part's turn |
| `0x48A190` | `mov rcx,rsi; call 0xA37C80` | Type check (RBX / RDI = the two pieces' refs; node records at caller RSP+0x70 / +0x158) |
| `0x48A9D1` | `mov rdx,rbx; mov rcx,rdi; call 0xA37C80` | Second search's type check (R13 = builder object B) |
| `0x495D4F` | `mov rcx,r12; call 0x4956B0` | Alignment solve (R14 = part placed, RSI = part attached to) |
| `0x489EBD 0x48A09D 0x48AC05 0x48AC65 0x495D1D 0x49C4AE` | `call 0xB3D160` | The snap code's rotation lookups |
| `0x489D58 0x489FBC 0x843C95 0x48BB05` | `call 0x905170` | "Node taken?" |
| xy/z pairs `489EC2/489ED3 48A0A2/48A0B3 48AC0A/48AC17 48AC6A/48AC77 495D22/495D2F 49C4B3/49C4C0 843EDA/843EE7` | `vmovsd xmm0,[R+8Ch]` / `mov eax,[R+94h]` | The snap code's position reads |
| `0x48A3F7` | `vmovss xmm0,[rsp+20h]; vmulss xmm4,xmm0,[rsp+30h]` | Pair search distance threshold (squared) |
| `0x489068` / `0x4890AD` | `call 0x495D90` / `vdpps xmm0,xmm2,xmm2,7Fh; vcomiss xmm0,[rsp+1F0h]; jae` | Snap step's distance check on the move |

## 5. Other useful addresses

| What | RVA | ID | Notes |
|---|---|---|---|
| Floor change (R / F) | `0x4D4330` | 43837 | `void (editor*, float delta)`. Adds delta to `[this+0xF2C]`, clamped to ±50 (×0.25 for weapons) |
| Normal R / F step | `0x4F044E8` | 500263 | float, 3.5 m. The fast step is INI `fShipBuilderFastFloorChangeAmount:Spaceship` (2.0) |
| R / F input handler | `0x4B1FF0`–`0x4B3F10` | 43401 / 43439 | Calls the floor change |
| Object highlight | `0x18C5E40` | 100069 | `void (highlighter, NiAVObject*, const float rgba[4])`. An all-zero colour removes it. It runs as a deferred job |
| Highlighter | `0x5E71728` | 883606 | data: pointer to the highlighter object |
| Console selection | `0x1EA5E60` | 113588 | Calls the highlight at `0x1EA6191`: a good check that the function is still there |

## 6. Conventions and gotchas

- **Ship axes:** +Y fore, +X starboard, +Z up.
- **Angles:** a reference's angle is engine Euler in radians. `EngineMatrixFromAngle(angle)` gives a
  matrix whose rows are the 3D's `world.rotate`. That is the *transpose* of the drawn rotation, so a
  ship-space turn Q applies as `E' = E · Qᵀ`. A panel X angle of +30° tips the nose down.
- **The builder rebuilds parts constantly.** It moves references and makes new ones on drag, undo,
  redo and re-snap, and it reuses addresses. Re-check every stored pointer by RTTI class and form ID.
- **While anything is dragged**, the builder writes its own placement back over nearby parts every
  frame.
- **Selection:** the builder only selects what is clicked. To select a part for it, click (a real OS
  click) at a spot where that part is in front.
- **Paint (J), add part (G), flight check (C)** each toggle a sub-screen. The mode field (section 1)
  tells you which one is open.
- **Saves:** the game keeps each piece's position and angle, so turns survive Save & Exit. Anything
  else (such as a model moved away from its own nodes) needs a file of your own next to the save. SFSE
  for Starfield has no co-save. This mod watches the game's file imports (`CreateFileW`, `MoveFileExW`,
  `ReplaceFileW`...) to learn which `.sfs` is being written or read.
- **Angles near 90° pitch:** decompose the engine matrix with `atan2` for the pitch and keep the
  roll and yaw terms until the pitch is truly 90°. An `asin` with a cut-off (|sin| > 0.99999 → gimbal
  lock) loses up to 0.25° for pieces at 89.75°, which some part packs use a lot. See
  `EulerXYZFromMatrix` in `src/core/Math.h`.
- **RTTI:** from any object, `vtable[-1]` → CompleteObjectLocator → class name and bases (see
  `src/probe/Rtti.cpp`). This is the safest way to identify objects found by walking memory. Cache the answer per
  vtable pointer (a class's vtable never moves): the mod asks thousands of times per scan.
