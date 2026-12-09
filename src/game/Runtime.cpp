// =====================================================================================================
// Runtime.cpp -- the game-thread half of Advanced Shipbuilding Tools
// =====================================================================================================
//
// This is the largest file in the mod. Everything that reads or writes the game's own objects is
// here; the overlay (ui/Overlay.cpp) only ever sees the plain-data FrameSnapshot this file publishes,
// and only ever talks back by queueing Commands. Keeping engine access on one thread avoids races
// with the game, which is not thread-safe.
//
// HOW THE SHIP BUILDER LOOKS FROM THE INSIDE
//   * The builder is a menu (SpaceshipEditorMenu). While it is open, the ship being edited lives as
//     ordinary world references (TESObjectREFR) in a private "working" cell. Each ship part ("module")
//     is a small group of references: a root marker (the part's origin) plus one or more pieces, at
//     least one of which is an SMOD_ model (the visible mesh).
//   * Parts join at attachment nodes ("snap nodes"). Each part's template lists its nodes (position and
//     facing per node ID); each placed part records which of its nodes are linked to which neighbour
//     (ExtraSnapLinks). Those links make the ship a graph; we treat it as a tree rooted at the cockpit.
//   * The builder only knows the 90-degree orientations it offers. A part the mod turns is turned by
//     writing the references' angles and their 3D transforms directly. The builder never learns about
//     it, so whenever it rebuilds a part (moving it, undo, re-snapping) we put the turn back.
//
// THE MAIN LOOP (Tick, once per game frame while the builder is open)
//   1. ProcessMenuEvents  -- builder opened / closed, other menus over it.
//   2. ProcessCommands    -- what the player did in the overlay (turn, shift, pick a part...).
//   3. Find the parts     -- scan the working cell, group references into modules (BuildModules).
//   4. BuildSnapGraph     -- who is attached to whom, and through which node (the hinge of each part).
//   5. Solve / MaintainRotations -- re-apply every turn; parts further out follow the parts they hang on.
//   6. Publish            -- copy what the overlay needs into the FrameSnapshot.
//
// SAFETY
//   Engine memory is read through rtti::SafeRead / SafeCopy (probe/Rtti.h), which survive bad pointers,
//   and objects are checked by their RTTI class name before use. Addresses of game functions and data
//   come from game::At (game/GameAddress.h), which resolves them through the Address Library so they
//   follow game updates; anything not found there is skipped rather than guessed.
//
// WORDS USED THROUGHOUT
//   module / part   one ship part as the player sees it (a cockpit, a hab, a landing gear...)
//   piece           one reference inside a module (a module has one or more)
//   root / primary  the module's top reference, usually its origin marker
//   node            an attachment point; "turned node" = one the player has pointed another way
//   hinge           the node joining a module to the part it hangs on; a turn pivots about it
//   turn / rotation the extra rotation the mod applies on top of what the builder placed
//   shift / offset  the extra movement the mod applies to a model (its nodes stay where they were)
//   registry        the list of every module the mod has turned or shifted this session (_registry)
#include "game/Runtime.h"

#include "Settings.h"
#include "probe/GraphScan.h"
#include "probe/Rtti.h"
#include "game/SnapPatch.h"
#include "game/GameAddress.h"
#include "core/Palette.h"
#include "core/ShipGeometry.h"

#include <fstream>
#include <tuple>
#include <sstream>

namespace sac
{
	namespace
	{
		// The builder's current screen, read from the SpaceshipEditorMenu object. Values seen on 1.16.244:
		// 0 choosing a ship, 1 building, 2 / 4 holding or having selected a part, 3 the add-part list,
		// 5 the paint screen. The overlay is hidden on 0, 3 and 5 (see ReadBuilderMode and Publish).
		constexpr std::uintptr_t kBuilderModeOffset = 0x1150;  // SpaceshipEditorMenu: u32 mode
		constexpr std::uint32_t  kAddPartMode = 3;             // the add-part list is open
		constexpr std::uint32_t  kShipSelectMode = 0;          // choosing a ship, before the editor is entered
		constexpr std::uint32_t  kPaintMode = 5;               // the paint (colour) screen for the selected parts
		std::string DirName(Vec3 a_d);

		// The game's object highlight, as the console uses it on its selected reference (1.16):
		// HighlightNode(highlighter, node, colour RGBA 0..1); colour all zero takes it off.
		bool HighlightNode(RE::NiAVObject* a_node, const float (&a_rgba)[4])
		{
			static const bool           known = [] {
				// the console's call of it, as found: check it is still there in this game version
				const auto     at = game::At(0x1EA6191);
				std::uint8_t   op = 0;
				std::int32_t   rel = 0;
				const bool     ok = rtti::SafeCopy(at, &op, 1) && rtti::SafeCopy(at + 1, &rel, 4) && op == 0xE8 && at + 5 + rel == game::At(0x18C5E40);
				REX::INFO("Object highlight: {}", ok ? "found" : "not found in this game version (no part highlights)");
				return ok;
			}();
			if (!known || !a_node) {
				return false;
			}
			std::uintptr_t highlighter = 0;
			if (!rtti::SafeReadPtr(game::At(0x5E71728), highlighter) || !highlighter) {
				return false;
			}
			using func_t = void (*)(std::uintptr_t, RE::NiAVObject*, const float*);
			reinterpret_cast<func_t>(game::At(0x18C5E40))(highlighter, a_node, a_rgba);
			return true;
		}

		// Milliseconds since Windows started: the clock used for every "how long ago" check in this file.
		std::uint64_t NowMs() noexcept { return ::GetTickCount64(); }

		// Lower-case copy of a string (ASCII), for case-insensitive name checks.
		std::string Lower(std::string_view s)
		{
			std::string out(s);
			std::ranges::transform(out, out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
			return out;
		}

		// True for the menus that are the ship builder itself (the name differs between game versions and UI
		// mods, so it is matched loosely: "ShipBuilder..." or "Spaceship...Editor...").
		bool IsBuilderMenu(std::string_view a_name)
		{
			const auto n = Lower(a_name);
			return n.find("shipbuilder") != std::string::npos ||
			       (n.find("spaceship") != std::string::npos && n.find("editor") != std::string::npos);
		}

		// ---- Conversions between the engine's math types (RE::Ni*) and the mod's own (core/Math.h) ----
		Mat3 FromNi(const RE::NiMatrix3& a_m) noexcept
		{
			Mat3 r;
			for (std::size_t i = 0; i < 3; ++i) {
				for (std::size_t j = 0; j < 3; ++j) {
					r.m[i][j] = a_m[i][j];
				}
			}
			return r;
		}

		// Back to the engine's matrix type (the engine pads each row to four floats; the padding is kept).
		RE::NiMatrix3 ToNi(const Mat3& a_m, const RE::NiMatrix3& a_template) noexcept
		{
			RE::NiMatrix3 r = a_template;  // keeps the padding (w) lanes as the engine had them
			for (std::size_t i = 0; i < 3; ++i) {
				for (std::size_t j = 0; j < 3; ++j) {
					r[i][j] = a_m.m[i][j];
				}
			}
			return r;
		}

		Vec3 FromNi(const RE::NiPoint3& p) noexcept { return { p.x, p.y, p.z }; }

		// World rotation of an object's parent (identity for an object with no parent).
		Mat3 ParentWorld(const RE::NiAVObject* a_obj) noexcept
		{
			return a_obj && a_obj->parent ? FromNi(a_obj->parent->world.rotate) : Mat3::Identity();
		}

		// True when the address still holds a world reference with this form ID. The builder frees and reuses
		// references freely, so every stored address is re-checked like this before use.
		bool IsLiveReference(std::uintptr_t a_address, std::uint32_t a_formID)
		{
			if (!a_address || !rtti::IsA(reinterpret_cast<const void*>(a_address), "TESObjectREFR")) {
				return false;
			}
			return reinterpret_cast<const RE::TESObjectREFR*>(a_address)->GetFormID() == a_formID;
		}

		// The reference's base form, read without trusting the pointer.
		RE::TESBoundObject* SafeBase(const RE::TESObjectREFR* a_ref)
		{
			std::uintptr_t base = 0;
			const auto     field = reinterpret_cast<std::uintptr_t>(std::addressof(a_ref->data.objectReference));
			if (!rtti::SafeReadPtr(field, base) || !rtti::IsA(reinterpret_cast<const void*>(base), "TESForm")) {
				return nullptr;
			}
			return reinterpret_cast<RE::TESBoundObject*>(base);
		}

		// The form's editor ID (its name in the Creation Kit), or "" if it has none or it cannot be read.
		std::string SafeEditorID(const RE::TESForm* a_form)
		{
			const char* edid = a_form ? a_form->GetFormEditorID() : nullptr;
			if (!edid || !rtti::IsReadable(reinterpret_cast<std::uintptr_t>(edid), 1)) {
				return {};
			}
			return std::string(edid, strnlen(edid, 256));
		}

		// One-line description of a reference for the log: form ID, base form name and C++ class.
		std::string DescribeReference(const RE::TESObjectREFR* a_ref)
		{
			const auto* base = SafeBase(a_ref);
			std::string edid = SafeEditorID(base);
			if (edid.empty()) {
				edid = base ? std::format("base {:08X}", base->GetFormID()) : "no base";
			}
			return std::format("{:08X} {} [{}]", a_ref->GetFormID(), edid, rtti::ClassName(a_ref));
		}

		// True when the address holds a 3D scene-graph object (NiAVObject).
		bool IsLiveNode(std::uintptr_t a_address)
		{
			return a_address && rtti::IsA(reinterpret_cast<const void*>(a_address), "NiAVObject");
		}

		// Copies a C string from game memory, stopping at a_max characters; "" if it cannot be read.
		std::string SafeCString(const char* a_text, std::size_t a_max = 256)
		{
			if (!a_text || !rtti::IsReadable(reinterpret_cast<std::uintptr_t>(a_text), 1)) {
				return {};
			}
			return std::string(a_text, strnlen(a_text, a_max));
		}

		// A 3D object's name (models are named after their file, e.g. "SMOD_Hab_Mk1"), "" if none.
		std::string NodeName(const RE::NiAVObject* a_node)
		{
			return a_node ? SafeCString(a_node->name.c_str()) : std::string{};
		}

		// NiNode's children array. CommonLibSF's NiNode layout is unverified for 1.16.244, so the array
		// is located at runtime: a real child array is one whose entries all point back at the node
		// through NiAVObject::parent. The layout found is cached.
		struct ChildLayout
		{
			std::ptrdiff_t dataOffset{ -1 };  // offset of the T* data pointer
			std::ptrdiff_t sizeOffset{ -1 };  // offset of the u32 element count
		};
		ChildLayout g_childLayout;

		// True if a_child is a 3D object whose parent pointer is a_parent (used to prove a child array is real).
		bool ParentIs(std::uintptr_t a_child, std::uintptr_t a_parent)
		{
			if (!rtti::IsA(reinterpret_cast<const void*>(a_child), "NiAVObject")) {
				return false;
			}
			std::uintptr_t parent = 0;
			const auto*    obj = reinterpret_cast<const RE::NiAVObject*>(a_child);
			return rtti::SafeReadPtr(reinterpret_cast<std::uintptr_t>(std::addressof(obj->parent)), parent) &&
			       parent == a_parent;
		}

		// Reads a node's children using a guessed layout and checks that they point back at the node. With
		// a_verifyAll every child is checked (used while guessing); otherwise the first few are enough.
		bool ReadChildren(std::uintptr_t a_node, const ChildLayout& a_layout, std::vector<std::uintptr_t>& a_out,
			bool a_verifyAll)
		{
			std::uintptr_t data = 0;
			std::uint32_t  size = 0;
			if (!rtti::SafeReadPtr(a_node + a_layout.dataOffset, data) ||
				!rtti::SafeCopy(a_node + a_layout.sizeOffset, &size, sizeof(size))) {
				return false;
			}
			if (!data || size == 0 || size > 4096) {
				return false;
			}
			a_out.assign(size, 0);
			if (!rtti::SafeCopy(data, a_out.data(), size * sizeof(std::uintptr_t))) {
				return false;
			}
			const std::size_t check = a_verifyAll ? a_out.size() : std::min<std::size_t>(a_out.size(), 4);
			std::size_t       good = 0;
			for (std::size_t i = 0; i < check; ++i) {
				good += a_out[i] && ParentIs(a_out[i], a_node) ? 1 : 0;
			}
			return good == check || (!a_verifyAll && good > 0);
		}

		// Finds where NiNode keeps its children by trying the usual array shapes at every offset in the
		// object until one reads back as real children. Runs once; the result is cached in g_childLayout.
		bool DiscoverChildLayout(std::uintptr_t a_node)
		{
			// {T* data; u32 a; u32 b} or {u32 a; u32 b; T* data}; the count is a or b.
			std::vector<std::uintptr_t> tmp;
			for (std::ptrdiff_t off = 0x40; off <= 0x200; off += 8) {
				const ChildLayout guesses[]{ { off, off + 8 }, { off, off + 12 }, { off + 8, off }, { off + 8, off + 4 } };
				for (const auto& g : guesses) {
					if (ReadChildren(a_node, g, tmp, true)) {
						g_childLayout = g;
						REX::INFO("NiNode children array: data at +0x{:X}, count at +0x{:X} ({} children on the root)",
							g.dataOffset, g.sizeOffset, tmp.size());
						return true;
					}
				}
			}
			return false;
		}

		// Finds the children array of a_node using one child we know is in it.
		bool DiscoverChildLayoutFrom(std::uintptr_t a_node, std::uintptr_t a_child)
		{
			REX::INFO("Locating children of {:X} [{}] via known child {:X} '{}' [{}]", a_node,
				rtti::ClassName(reinterpret_cast<const void*>(a_node)), a_child,
				NodeName(reinterpret_cast<const RE::NiAVObject*>(a_child)),
				rtti::ClassName(reinterpret_cast<const void*>(a_child)));
			std::string hierarchy;
			for (const auto& b : rtti::Hierarchy(reinterpret_cast<const void*>(a_node))) {
				hierarchy += b + " ";
			}
			REX::INFO("  root hierarchy: {}", hierarchy);
			REX::INFO("  IsA NiNode: {}", rtti::IsA(reinterpret_cast<const void*>(a_node), "NiNode"));

			std::array<std::uintptr_t, 0x80> mem{};
			if (!rtti::SafeCopy(a_node, mem.data(), sizeof(mem))) {
				REX::WARN("  root unreadable");
				return false;
			}
			for (std::size_t i = 0; i < mem.size(); ++i) {
				const auto q = mem[i];
				if (q == a_child) {
					REX::INFO("  child stored inline at +0x{:X}", i * 8);
					continue;
				}
				if (q < 0x10000 || (q & 7) != 0) {
					continue;
				}
				std::array<std::uintptr_t, 256> arr{};
				std::size_t got = sizeof(arr);
				while (got >= 64 && !rtti::SafeCopy(q, arr.data(), got)) {
					got /= 2;
				}
				if (got < 64) {
					continue;
				}
				for (std::size_t k = 0; k < got / 8; ++k) {
					if (arr[k] != a_child) {
						continue;
					}
					const auto off = static_cast<std::ptrdiff_t>(i * 8);
					REX::INFO("  child found at index {} of array at +0x{:X} -> {:X}", k, off, q);
					// Pick the neighbouring u32 that is a plausible element count.
					for (const std::ptrdiff_t so : { off + 8, off + 12, off - 8, off - 4, off + 16, off + 20 }) {
						if (so < 0 || so + 4 > static_cast<std::ptrdiff_t>(sizeof(mem))) {
							continue;
						}
						std::uint32_t n = 0;
						std::memcpy(&n, reinterpret_cast<const std::uint8_t*>(mem.data()) + so, sizeof(n));
						if (n > k && n <= 4096) {
							ChildLayout g{ off, so };
							std::vector<std::uintptr_t> tmp;
							if (ReadChildren(a_node, g, tmp, false)) {
								g_childLayout = g;
								REX::INFO("NiNode children array: data at +0x{:X}, count at +0x{:X} ({} children)", off, so, n);
								return true;
							}
						}
					}
				}
			}
			REX::WARN("  known child not found in the first 0x400 bytes of the root; pointer map follows");
			for (std::size_t i = 0; i < mem.size(); ++i) {
				const auto name = rtti::ClassName(reinterpret_cast<const void*>(mem[i]));
				REX::INFO("  +0x{:03X} {:016X} {}", i * 8, mem[i], name);
			}
			return false;
		}

		// The children of a 3D node, or nothing if it is not a node or cannot be read safely.
		std::vector<std::uintptr_t> SafeChildren(std::uintptr_t a_node)
		{
			std::vector<std::uintptr_t> out;
			if (!rtti::IsA(reinterpret_cast<const void*>(a_node), "NiNode")) {
				return out;
			}
			if (g_childLayout.dataOffset < 0 && !DiscoverChildLayout(a_node)) {
				return out;
			}
			if (!ReadChildren(a_node, g_childLayout, out, false)) {
				out.clear();
			}
			std::erase(out, std::uintptr_t{ 0 });
			return out;
		}

		// Ship part models are named "SMOD_..." (Ship MODule).
		bool IsPartName(std::string_view a_name)
		{
			return a_name.find("SMOD_") != std::string_view::npos || a_name.find("smod_") != std::string_view::npos;
		}

		// ---- References in cells (the builder's parts and the saved blueprint) ----

		// True when the address holds a cell (TESObjectCELL).
		bool IsLiveCell(std::uintptr_t a_address)
		{
			return a_address && rtti::IsA(reinterpret_cast<const void*>(a_address), "TESObjectCELL");
		}

		// Every reference in a cell, copied out safely; non-references are dropped.
		std::vector<std::uintptr_t> CellReferences(std::uintptr_t a_cell)
		{
			std::vector<std::uintptr_t> out;
			if (!IsLiveCell(a_cell)) {
				return out;
			}
			const auto* cell = reinterpret_cast<const RE::TESObjectCELL*>(a_cell);
			const auto  size = cell->references.size();
			const auto* data = cell->references.data();
			if (!data || size == 0 || size > 20000) {
				return out;
			}
			out.assign(size, 0);
			if (!rtti::SafeCopy(reinterpret_cast<std::uintptr_t>(data), out.data(), size * sizeof(std::uintptr_t))) {
				out.clear();
			}
			std::erase_if(out, [](std::uintptr_t r) { return !r || !rtti::IsA(reinterpret_cast<const void*>(r), "TESObjectREFR"); });
			return out;
		}

		// The cell a reference sits in, or 0.
		std::uintptr_t ParentCellOf(std::uintptr_t a_ref)
		{
			std::uintptr_t cell = 0;
			const auto*    ref = reinterpret_cast<const RE::TESObjectREFR*>(a_ref);
			if (!rtti::SafeReadPtr(reinterpret_cast<std::uintptr_t>(std::addressof(ref->parentCell)), cell)) {
				return 0;
			}
			return IsLiveCell(cell) ? cell : 0;
		}

		// Blueprint Part ID from ExtraBlueprintPartOriginData (BSExtraData header is 0x18 bytes).
		std::optional<std::uint32_t> PartIDOf(const RE::TESObjectREFR* a_ref, std::uint32_t* a_raw2 = nullptr)
		{
			const auto* list = a_ref->extraDataList.get();
			if (!list || !rtti::IsReadable(reinterpret_cast<std::uintptr_t>(list), 0x20)) {
				return std::nullopt;
			}
			const auto* extra = list->GetByType(RE::ExtraDataType::kBlueprintPartOriginData);
			if (!extra || !rtti::IsA(extra, "ExtraBlueprintPartOriginData")) {
				return std::nullopt;
			}
			std::uint32_t v[2]{};
			if (!rtti::SafeCopy(reinterpret_cast<std::uintptr_t>(extra) + 0x18, v, sizeof(v))) {
				return std::nullopt;
			}
			if (a_raw2) {
				*a_raw2 = v[1];
			}
			return v[0];
		}

		// A reference's own scale: an integer percentage at +0xD0 on 1.16.244 (what the game builds its 3D and
		// collision from). Read and written only on that version.
		constexpr std::size_t kRefScaleOffset = 0xD0;

		std::uint16_t RefScale100(const RE::TESObjectREFR* a_ref)
		{
			std::uint16_t pct = 100;
			if (game::IsReferenceVersion()) {
				std::memcpy(&pct, reinterpret_cast<const std::uint8_t*>(a_ref) + kRefScaleOffset, sizeof(pct));
			}
			return pct;
		}

		void SetRefScale100(RE::TESObjectREFR* a_ref, std::uint16_t a_pct)
		{
			if (game::IsReferenceVersion()) {
				std::memcpy(reinterpret_cast<std::uint8_t*>(a_ref) + kRefScaleOffset, &a_pct, sizeof(a_pct));
			}
		}

		// An effect (engine flames and the like: a movable static with a particle effect, named ..._FX_...).
		// Particles do not scale, and switching the reference off and on loses the effect: such a piece only
		// moves with its part's scale, at its own size.
		bool IsEffectPiece(const RE::TESObjectREFR* a_ref)
		{
			std::string name;
			if (const auto obj = a_ref->Get3D()) {
				name = NodeName(obj.get());
			}
			if (const auto* b = SafeBase(a_ref); b && name.find("FX") == std::string::npos) {
				name += " " + SafeEditorID(b);
			}
			for (auto& ch : name) {
				ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
			}
			return name.find("_FX_") != std::string::npos || name.find("FX_") == 0 || name.find(" FX_") != std::string::npos ||
			       name.find("_FX") != std::string::npos;
		}

		std::uint16_t ScaledPercent(std::uint16_t a_pct, float a_scale)
		{
			return static_cast<std::uint16_t>(std::clamp(std::lround(static_cast<float>(a_pct) * a_scale), 1L, 1000L));
		}

		// "EditorID (FormID)" for the log.
		std::string FormLabel(const RE::TESForm* a_form)
		{
			if (!a_form) {
				return "none";
			}
			auto edid = SafeEditorID(a_form);
			return edid.empty() ? std::format("{:08X}", a_form->GetFormID()) : std::format("{} ({:08X})", edid, a_form->GetFormID());
		}

		// True if a 3D object sits anywhere below a_root in the scene graph (walks up its parents).
		bool IsUnder(const RE::NiAVObject* a_obj, std::uintptr_t a_root)
		{
			std::uintptr_t node = reinterpret_cast<std::uintptr_t>(a_obj);
			for (int hops = 0; hops < 64 && node; ++hops) {
				if (node == a_root) {
					return true;
				}
				std::uintptr_t parent = 0;
				if (!IsLiveNode(node) ||
					!rtti::SafeReadPtr(reinterpret_cast<std::uintptr_t>(std::addressof(reinterpret_cast<const RE::NiAVObject*>(node)->parent)), parent)) {
					return false;
				}
				node = parent;
			}
			return false;
		}

		// ---- Diagnostics: writing cells and references to the log (only with bDiagnostics=1) ----
		Vec3 ToDegrees(const RE::NiPoint3& a) { return { a.x * kRadToDeg, a.y * kRadToDeg, a.z * kRadToDeg }; }

		// One reference on one log line: base form, Part ID, position, angle, and how its 3D compares.
		void LogCellReference(std::size_t a_index, RE::TESObjectREFR* a_ref, std::uintptr_t a_sceneRoot)
		{
			const auto*   base = SafeBase(a_ref);
			std::uint32_t raw2 = 0;
			const auto    part = PartIDOf(a_ref, &raw2);
			const auto    pos = a_ref->GetPosition();
			const auto    deg = ToDegrees(a_ref->GetAngle());
			std::string   third = "no 3D";
			if (const auto obj = a_ref->Get3D()) {
				const Mat3 engine = EngineMatrixFromAngle(FromNi(a_ref->GetAngle()));
				third = std::format("3D {:X} '{}' [{}] in builder {} | angle->local diff {:.4f}, ->world diff {:.4f}",
					reinterpret_cast<std::uintptr_t>(obj.get()), NodeName(obj.get()), rtti::ClassName(obj.get()),
					a_sceneRoot && IsUnder(obj.get(), a_sceneRoot) ? "yes" : "no",
					engine.MaxAbsDiff(FromNi(obj->local.rotate)), engine.MaxAbsDiff(FromNi(obj->world.rotate)));
			}
			REX::INFO("  [{}] {:08X} base {} [{}] part {} pos ({:.3f}, {:.3f}, {:.3f}) angle deg ({:.2f}, {:.2f}, {:.2f}) {}",
				a_index, a_ref->GetFormID(), FormLabel(base), base ? rtti::ClassName(base) : "",
				part ? std::format("{} (+0x1C {:08X})", *part, raw2) : "-", pos.x, pos.y, pos.z, deg.x, deg.y, deg.z, third);
		}

		// A cell's summary on one log line, then (if it holds ship parts) its references.
		void LogCell(std::uintptr_t a_cell, std::string_view a_origin, std::uintptr_t a_sceneRoot, std::size_t a_maxRefs)
		{
			const auto* cell = reinterpret_cast<const RE::TESObjectCELL*>(a_cell);
			const auto  refs = CellReferences(a_cell);
			std::size_t withPart = 0;
			std::size_t shown = 0;
			for (const auto r : refs) {
				auto* ref = reinterpret_cast<RE::TESObjectREFR*>(r);
				withPart += PartIDOf(ref) ? 1 : 0;
				if (a_sceneRoot) {
					if (const auto obj = ref->Get3D(); obj && IsUnder(obj.get(), a_sceneRoot)) {
						++shown;
					}
				}
			}
			REX::INFO("Cell {:X} {} flags {:08X} via {}: {} references, {} with a Part ID, {} shown in the builder",
				a_cell, FormLabel(cell), cell->cellFlags.underlying(), a_origin, refs.size(), withPart, shown);
			if (withPart == 0 && shown == 0) {
				return;
			}
			for (std::size_t i = 0; i < refs.size() && i < a_maxRefs; ++i) {
				LogCellReference(i, reinterpret_cast<RE::TESObjectREFR*>(refs[i]), a_sceneRoot);
			}
		}

		// Every extra-data entry of a reference: ExtraDataList keeps a singly linked chain whose head
		// is at +0x08 (BaseExtraList::m_head); each BSExtraData links on through +0x08.
		template <class F>
		void ForEachExtra(const RE::TESObjectREFR* a_ref, F&& a_fn)
		{
			const auto list = reinterpret_cast<std::uintptr_t>(a_ref->extraDataList.get());
			std::uintptr_t node = 0;
			if (!list || !rtti::SafeReadPtr(list + 0x08, node)) {
				return;
			}
			for (int i = 0; i < 96 && node; ++i) {
				if (!rtti::IsA(reinterpret_cast<const void*>(node), "BSExtraData")) {
					return;
				}
				a_fn(node);
				if (!rtti::SafeReadPtr(node + 0x08, node)) {
					return;
				}
			}
		}

		// The first extra-data entry of a reference whose C++ class is a_class (e.g. "ExtraSnapLinks"), or 0.
		std::uintptr_t FindExtra(const RE::TESObjectREFR* a_ref, std::string_view a_class)
		{
			std::uintptr_t found = 0;
			ForEachExtra(a_ref, [&](std::uintptr_t a_extra) {
				if (!found && rtti::ClassName(reinterpret_cast<const void*>(a_extra)) == a_class) {
					found = a_extra;
				}
			});
			return found;
		}

		// A block of memory as hex words, with any that look like sensible floats also shown as numbers
		// (diagnostics: used to find which fields of an engine object hold positions and angles).
		std::string HexFloats(std::uintptr_t a_addr, std::size_t a_bytes)
		{
			std::vector<std::uint32_t> w(a_bytes / 4);
			if (!rtti::SafeCopy(a_addr, w.data(), w.size() * 4)) {
				return "(unreadable)";
			}
			std::string out;
			for (std::size_t i = 0; i < w.size(); ++i) {
				float f;
				std::memcpy(&f, &w[i], 4);
				out += std::format(" +{:X}:{:08X}", i * 4, w[i]);
				if (std::isfinite(f) && std::fabs(f) > 1e-6f && std::fabs(f) < 1e6f) {
					out += std::format("({:.4g})", f);
				}
			}
			return out;
		}

		// Places a 3D object at a world transform, whatever its parent.
		// The engine stores a 3D object's transform relative to its parent, so to put it at a world position
		// and rotation we convert through the parent's world transform first, then let the engine update.
		void SetWorld(RE::NiAVObject* a_obj, const Mat3& a_rotate, Vec3 a_translate)
		{
			Mat3  pr = Mat3::Identity();
			Vec3  pt{};
			float ps = 1.0f;
			if (const auto* parent = a_obj->parent) {
				pr = FromNi(parent->world.rotate);
				pt = FromNi(parent->world.translate);
				ps = parent->world.scale > 1e-6f ? parent->world.scale : 1.0f;
			}
			const Mat3 inv = pr.Transposed();
			const Vec3 local = (inv * (a_translate - pt)) * (1.0f / ps);
			a_obj->local.rotate = ToNi(inv * a_rotate, a_obj->local.rotate);
			a_obj->local.translate = RE::NiPoint3{ local.x, local.y, local.z };
			RE::NiUpdateData update{};
			a_obj->Update(&update);
		}

		bool LooksLikeSnapModules(std::uintptr_t a_y);

		// The form ID of the reference's base object (what it is an instance of), or 0.
		std::uint32_t BaseFormID(const RE::TESObjectREFR* a_ref)
		{
			const auto* base = SafeBase(a_ref);
			return base ? base->GetFormID() : 0;
		}

		// The piece's origin in its module's frame: the same wherever the module is moved or turned.
		std::optional<Vec3> PieceLocal(std::uintptr_t a_root, std::uint32_t a_rootID, std::uintptr_t a_piece, std::uint32_t a_pieceID)
		{
			if (!IsLiveReference(a_root, a_rootID) || !IsLiveReference(a_piece, a_pieceID)) {
				return std::nullopt;
			}
			const auto* root = reinterpret_cast<const RE::TESObjectREFR*>(a_root);
			const auto* piece = reinterpret_cast<const RE::TESObjectREFR*>(a_piece);
			const Mat3  w = EngineMatrixFromAngle(FromNi(root->GetAngle()));
			return w.Transposed() * (FromNi(piece->GetPosition()) - FromNi(root->GetPosition()));
		}

		// A recorded piece is this one: the same reference, or (the builder having made new ones, or a
		// save having been loaded) the same model at the same place in the module.
		template <class T>
		bool SamePiece(const T& a_rec, std::uint32_t a_formID, std::uint32_t a_base, const std::optional<Vec3>& a_local)
		{
			if (a_formID && a_rec.piece == a_formID) {
				return true;
			}
			if (!a_rec.pieceBase || a_rec.pieceBase != a_base) {
				return false;
			}
			return !a_rec.hasLocal || !a_local || (a_rec.pieceLocal - *a_local).Length() < 0.03f;
		}

		// The same part instance: its blueprint part ID, or for a part not saved into the blueprint
		// yet, its model where it is.
		bool SameModule(const cosave::ModuleRec& a, const cosave::ModuleRec& b)
		{
			if (a.base != b.base) {
				return false;
			}
			if (a.hasPart && b.hasPart) {
				return a.part == b.part;
			}
			return cosave::SamePose(a.pos, a.angle, b.pos, b.angle);
		}

		// The same model sitting in the same place with the same angle: the same part. Part IDs are not
		// compared: the game renumbers parts when the builder saves a ship with parts removed, so a recorded
		// Part ID can name a different part later.
		bool SameModuleAndPose(const cosave::ModuleRec& a, const cosave::ModuleRec& b)
		{
			return a.base == b.base && cosave::SamePose(a.pos, a.angle, b.pos, b.angle);
		}

		// The main scene camera, through the game's world root (Main::WorldRoot, Address Library ID 887308;
		// CommonLibSF's table has 0 for it on 1.16.244). Everything is checked by RTTI before use.
		std::uintptr_t WorldRootCamera()
		{
			static const std::uintptr_t slot = game::ById(887308);
			std::uintptr_t              sceneGraph = 0;
			std::uintptr_t              camera = 0;
			if (!slot || !rtti::SafeReadPtr(slot, sceneGraph) || !rtti::IsReadable(sceneGraph, 0x88)) {
				REX::WARN("WorldRoot slot {:X} -> {:X} (unreadable)", slot, sceneGraph);
				return 0;
			}
			// Report what is actually there, to locate the camera if the layout moved.
			REX::INFO("WorldRoot slot {:X} -> {:X} [{}]", slot, sceneGraph, rtti::ClassName(reinterpret_cast<const void*>(sceneGraph)));
			for (std::uintptr_t off = 0x08; off <= 0x180; off += 8) {
				std::uintptr_t p = 0;
				if (rtti::SafeReadPtr(sceneGraph + off, p)) {
					const auto name = rtti::ClassName(reinterpret_cast<const void*>(p));
					if (!name.empty()) {
						REX::INFO("  +0x{:X} -> {:X} [{}]", off, p, name);
						if (!camera && rtti::IsA(reinterpret_cast<const void*>(p), "NiCamera")) {
							camera = p;
						}
					}
				}
			}
			return camera;
		}

		// Receives the game's "menu opened / closed" events and forwards them to the Runtime, which queues
		// them (they arrive on engine threads) and handles them on the next Tick.
		// The game loading 3D: the home ship's own (it was loaded back in, e.g. a new area), or a scaled
		// piece's. Only noted here; the game thread checks the scaled parts once loading has gone quiet.
		// (No cell-loaded event: its Address Library ID is unknown for this game version.)
		class ShipLoadSink final : public RE::BSTEventSink<RE::TESObjectLoadedEvent>
		{
		public:
			RE::BSEventNotifyControl ProcessEvent(const RE::TESObjectLoadedEvent& a_event, RE::BSTEventSource<RE::TESObjectLoadedEvent>*) override
			{
				if (a_event.loaded) {
					Runtime::Get().NoteShipLoad(a_event.formID);
				}
				return RE::BSEventNotifyControl::kContinue;
			}
		};

		class MenuSink final : public RE::BSTEventSink<RE::MenuOpenCloseEvent>
		{
		public:
			RE::BSEventNotifyControl ProcessEvent(const RE::MenuOpenCloseEvent& a_event,
				RE::BSTEventSource<RE::MenuOpenCloseEvent>*) override
			{
				const char* name = a_event.menuName.c_str();
				Runtime::Get().OnMenuEvent(name ? name : "", a_event.opening);
				return RE::BSEventNotifyControl::kContinue;
			}
		};
	}

	// =====================================================================================================
	// Runtime: lifetime, the queues between threads, and the main loop
	// =====================================================================================================

	// The single Runtime instance (created on first use).
	Runtime& Runtime::Get() noexcept
	{
		static Runtime instance;
		return instance;
	}

	// Called once the game's data has loaded (SFSE kPostDataLoad). Listens for menus opening and closing,
	// sets up the per-save store, and asks SFSE to run Tick() on the game thread every frame.
	void Runtime::Install()
	{
		const auto& settings = Settings::Get();
		_step = settings.stepDegrees;
		_space = settings.defaultSpace;

		if (auto* ui = RE::UI::GetSingleton()) {
			static MenuSink sink;
			ui->RegisterSink<RE::MenuOpenCloseEvent>(&sink);

			// Log the names of the game's ship-related menus: they help when a game update renames them.
			for (const auto& entry : ui->menuMap) {
				const char* name = entry.key.c_str();
				if (name && Lower(name).find("ship") != std::string::npos) {
					REX::INFO("Registered menu: {}", name);
				}
			}
		} else {
			REX::WARN("UI singleton unavailable; ship builder detection disabled");
		}

		cosave::Install();

		{
			static ShipLoadSink loads;
			// checked first: a missing Address Library ID is fatal in CommonLibSF's own lookup
			if (game::ById(64151) != 0) {
				if (auto* src = RE::TESObjectLoadedEvent::GetEventSource()) {
					src->RegisterSink(&loads);
					REX::INFO("Part scale: watching for the ship being loaded back in");
				}
			} else {
				REX::WARN("Part scale: the object-loaded event is not in this game version's Address Library; scaled parts are put back after a load or leaving the builder only");
			}
		}

		if (const auto* tasks = SFSE::GetTaskInterface()) {
			tasks->AddPermanentTask([] { Runtime::Get().Tick(); });
			REX::INFO("Game-thread tick installed");
		} else {
			REX::WARN("SFSE task interface unavailable; the overlay will drive the tick instead");
		}
	}

	// Any thread: queue a command from the overlay for the next Tick. The queue is capped so a stuck
	// game thread cannot make it grow without end.
	void Runtime::Enqueue(const Command& a_command)
	{
		std::scoped_lock lock(_commandLock);
		if (_commands.size() < 256) {
			_commands.push_back(a_command);
		}
	}

	// Any thread: a copy of what the overlay should draw, as of the last Tick.
	FrameSnapshot Runtime::Snapshot() const
	{
		std::scoped_lock lock(_snapshotLock);
		return _snapshot;
	}

	// Writes a line to the log and remembers it as the latest event (shown in the debug overlay).
	void Runtime::Note(std::string a_text)
	{
		REX::INFO("{}", a_text);
		_lastEvent = std::move(a_text);
	}

	// Engine thread: a menu opened or closed. Only builder menus (and, while the builder is open, menus
	// shown over it) matter; they are queued for ProcessMenuEvents on the game thread. Returning to the
	// main menu also clears the per-save store, since another save is about to be loaded.
	void Runtime::OnMenuEvent(std::string_view a_menu, bool a_opening)
	{
		if (a_opening && a_menu == "MainMenu") {
			cosave::Clear("main menu: a new game or another save starts without this one's data");
		}
		if (Settings::Get().diagnostics) {
			REX::INFO("Menu {}: {}", a_opening ? "opened" : "closed", a_menu);
		}
		if (!IsBuilderMenu(a_menu) && !_builderOpen.load(std::memory_order_acquire)) {
			return;
		}
		std::scoped_lock lock(_menuLock);
		_menuEvents.push_back({ std::string(a_menu), a_opening });
	}

	// Game thread: handles the queued menu events. The builder opening or closing resets the session;
	// any other menu opening over the builder (a confirmation box, the flight check...) hides the controls
	// until it closes. Menus that are always present behind the builder are ignored.
	void Runtime::ProcessMenuEvents()
	{
		std::vector<MenuEvent> events;
		{
			std::scoped_lock lock(_menuLock);
			events.swap(_menuEvents);
		}
		// Menus the builder shows over itself that are not the builder (cursor and fades are not)
		static constexpr std::string_view kBackground[]{ "CursorMenu", "FaderMenu", "HUDMessagesMenu", "LoadingMenu", "ShipBuilderMenu" };
		for (const auto& e : events) {
			if (IsBuilderMenu(e.name)) {
				if (e.opening) {
					HandleBuilderOpened(e.name);
				} else {
					HandleBuilderClosed(e.name);
				}
				continue;
			}
			if (std::ranges::find(kBackground, std::string_view(e.name)) != std::end(kBackground)) {
				continue;
			}
			if (e.opening) {
				if (std::ranges::find(_overMenus, e.name) == _overMenus.end()) {
					_overMenus.push_back(e.name);
				}
			} else {
				std::erase(_overMenus, e.name);
			}
			REX::INFO("Menu over the builder {}: {} (controls {})", e.opening ? "opened" : "closed", e.name,
				_overMenus.empty() ? "shown" : "hidden");
		}
	}

	// A new builder session: forget everything learned about the previous one (parts, addresses, the
	// selection, turned parts) -- the builder makes fresh references every time it opens.
	void Runtime::HandleBuilderOpened(const std::string& a_menu)
	{
		_liveScaleAt = {};
		_liveScaled.clear();
		_builderMenu = a_menu;
		_openedAtMs = NowMs();
		_autoScanned = false;
		_autoDumped = false;
		_firstScanEditing = false;
		_sceneRoot = 0;
		_candidates.clear();
		_cameras.clear();
		_cameraSource = 0;
		_candidateIndex = -1;
		_target = {};
		_overwrites = 0;
		_workCells.clear();
		_cellRetries = 0;
		_cameraRetries = 0;
		_lastCellScanMs = 0;
		_blueprintDumpAt = {};
		_rotations.clear();
		_modulePtr.clear();
		_moduleID.clear();
		_watch.clear();
		_watchBuiltMs = 0;
		_slots.clear();
		_selectionSlot = 0;
		_selection = {};
		_hoverSlot = 0;
		_hoverDisagree = 0;
		_badHoverSlots.clear();
		_hover = {};
		_selectedModule = 0;
		_registry.clear();
		_history.clear();
		_historyOrder.clear();
		_wasRebuilding = false;
		_restorePending = false;
		_rebuildWaitingForParts = false;
		_lastMaintainMs = 0;
		_partsSignature = 0;
		_snapLogged = false;
		_graph.clear();
		_graphRoot = 0;
		_scanJob.reset();
		_templateNodes.clear();
		_solveDirty = false;
		_graphSignature = 0;
		_graphSettled = false;
		_lastGraphMs = 0;
		_cockpitScore.clear();
		_graphReported = false;
		_hadModules = false;
		_spAngleOffset = -1;
		_lastClickMs = 0;
		_lastPick = 0;
		_shiftTried.clear();
		_overMenus.clear();
		_snapModules = 0;
		_moveTrack.clear();
		snap::ForgetBuilderObject();
		_snapModuleTries = 0;
		_upkeepPhase = 0;
		_snapModuleScanMs = 0;
		_activeNodes.clear();
		_handleForm.clear();
		_activeLogged = false;
		_shipUid = 0;
		_shipResolved = false;
		_shipBase = 0;
		_shipRef = 0;
		_restoreFrom.clear();
		_restoreAlt.clear();
		_openState.clear();
		_resolveCount = 0;
		_lastSyncMs = 0;
		_builderOpen.store(true, std::memory_order_release);
		Note(std::format("Ship builder opened ({})", _builderMenu));
	}

	// The builder closed (Save & Exit or discard). The turns stay on the ship: the game saved them when
	// it wrote the ship back. Last changes go to the per-save store, highlights come off, the snap
	// patches are told there is nothing turned any more, and the session state is dropped.
	void Runtime::HandleBuilderClosed(const std::string& a_menu)
	{
		if (a_menu != _builderMenu) {
			return;
		}
		// No undo here: the turns are meant to stay on the saved ship.
		if (_target.applied) {
			Note(std::format("Ship builder closed with {} rotated by ({}, {}, {})", _target.label,
				_target.panel.angles.x, _target.panel.angles.y, _target.panel.angles.z));
		} else {
			Note("Ship builder closed");
		}
		for (const auto& rec : _rotations) {
			REX::INFO("  rotated this session: {:08X} part {} {} -> angle deg ({:.2f}, {:.2f}, {:.2f})", rec.formID,
				rec.hasPartID ? std::to_string(rec.partID) : "-", rec.label, rec.angle.x * kRadToDeg,
				rec.angle.y * kRadToDeg, rec.angle.z * kRadToDeg);
		}
		// scaled parts: put their scale on the ship the game builds from the blueprint (and again a bit later,
		// in case the ship is still being made)
		_liveScaleAt = { NowMs() + 1500, NowMs() + 5000, NowMs() + 12000 };
		// Check the saved blueprint once the game has written it back (and again a bit later).
		if (Settings::Get().readBlueprintCells && Settings::Get().diagnostics) {
			_blueprintDumpAt = { NowMs() + 4000, NowMs() + 20000 };
		}
		ClearTints();
		_builderMode = 0;
		_builderModeKnown = false;
		_builderModeSeenEditing = false;
		SyncCoSave("builder closed");
		snap::SetTurns({});
		snap::SetNodeUse({});
		_model = {};
		_pieceTableIndex.clear();
		_offset3DSeen.clear();
		_modelIssues.clear();
		_modelSummary.clear();
		_entryWatchFor = 0;
		_entryPrev.clear();
		_builderSelectionKnown = false;
		_builderSelection.clear();
		_moduleNames.clear();
		_moduleNameFinal.clear();
		_entryLogs = 0;
		_builderOpen.store(false, std::memory_order_release);
		_sceneRoot = 0;
		_workCells.clear();
		_candidates.clear();
		_cameras.clear();
		_candidateIndex = -1;
		_target = {};
	}

	// Game thread, every frame. See the overview at the top of this file for the order of work. Most
	// scans run at most once a second; the per-frame work (commands, camera, selection, keeping turns
	// applied, publishing) is cheap.
	void Runtime::Tick()
	{
		cosave::Tick();
		ProcessMenuEvents();
		// snap distance and facing tolerance for turned nodes ([Snap] in the INI; defaults: the builder's own
		// distance, and the nearest way the part's nodes faced)
		snap::SetSensitivity(Settings::Get().snapDistanceScale, Settings::Get().snapAngleTolerance);
		snap::SetDiagnostics(Settings::Get().diagnostics);
		snap::SetAnyNodeType(Settings::Get().anyNodeType);
		snap::SetBuilderOpen(_builderOpen.load(std::memory_order_acquire));

		for (auto& at : _blueprintDumpAt) {
			if (at && NowMs() >= at && !_builderOpen.load(std::memory_order_acquire)) {
				at = 0;
				DumpHomeBlueprint("after the builder closed");
			}
		}

		if (!_builderOpen.load(std::memory_order_acquire)) {
			CheckLiveScales();
		}

		if (!_builderOpen.load(std::memory_order_acquire)) {
			if (_publishedOpen) {
				Publish();
			}
			return;
		}

		const auto& settings = Settings::Get();
		// With diagnostics on, every stage below is timed and a summary is logged every 10 s.
		core::Profiler* const prof = settings.diagnostics ? &_prof : nullptr;
		{
			core::Profiler::Timer tickTimer(prof, "tick");
			TickBuilder(settings, prof);
		}
		if (prof) {
			prof->Frame();
			if (NowMs() - _profReportMs > 10000) {
				_profReportMs = NowMs();
				REX::INFO("{}", prof->Report("Perf, game thread, ms"));
			}
		}
	}

	// The builder-open part of Tick, timed stage by stage when a_prof is set.
	//
	// The heavier upkeep (re-reading the parts, the snap graph, the ship model...) runs about once a
	// second. It is split into phases run on successive frames, so its cost is spread over several frames
	// instead of landing on one (a visible hitch).
	void Runtime::TickBuilder(const Settings& settings, core::Profiler* a_prof)
	{
		using Timer = core::Profiler::Timer;
		if (!_autoScanned && NowMs() - _openedAtMs > 1500) {
			_autoScanned = true;
			_firstScanEditing = _builderModeKnown && _builderMode != kShipSelectMode;
			Timer t(a_prof, "first scan");
			ScanCameras();
			ScanBuilder(false, false, true);
		}
		if (_scanJob) {
			Timer t(a_prof, "scan slice");
			ContinueScan();
		}
		// A second scan once the builder has settled (parts loaded), if the first one missed something (it is
		// a short hitch, so not when it found everything), or with diagnostics on for the full log.
		if (!_autoDumped && !_scanJob && NowMs() - _openedAtMs > 6000) {
			_autoDumped = true;
			if (settings.diagnostics || !_firstScanEditing || _workCells.empty() || _cameras.empty()) {
				Timer t(a_prof, "second scan");
				// a deep scan whenever the camera is still missing
				ScanBuilder(settings.diagnostics, _cameras.empty(), true);
			}
		}

		// While the add-part list (or the paint screen) is open nothing is placed or moved: the periodic
		// re-reads wait (scrolling the list stays smooth); an upkeep already under way finishes.
		const bool listOpen = _builderModeKnown && (_builderMode == kAddPartMode || _builderMode == kPaintMode);

		// Parts come and go while building; re-read the working cells about once a second (not on a frame
		// where an upkeep phase runs).
		bool busyFrame = false;
		if (_upkeepPhase == 0 && !listOpen && NowMs() - _lastPartsMs > 1000) {
			Timer t(a_prof, "collect parts");
			busyFrame = true;
			if (!_workCells.empty()) {
				CollectCellParts(false);
			} else if (_sceneRoot) {
				CollectParts(false);
			}
		}
		// The working cells may not be reachable yet when the builder first opens; retry a few times.
		// (keeps trying every 5 s while the builder is open: the ship selection screen and slow ship
		// loads both delay the working cell; a scan costs about 20 ms)
		if (_autoDumped && !_scanJob && !listOpen && _workCells.empty() && NowMs() - _lastCellScanMs > 5000) {
			++_cellRetries;
			_lastCellScanMs = NowMs();  // (a sliced scan sets it again when it finishes)
			Timer t(a_prof, "cell rescan");
			ScanBuilder(false, false, true);
		}

		// No camera, no picking or rings: keep looking (deep scans, a short hitch each, every 4 s).
		if (_autoDumped && !_scanJob && !listOpen && _cameras.empty() && _cameraRetries < 8 && NowMs() - _lastCellScanMs > 4000) {
			++_cameraRetries;
			Timer t(a_prof, "camera rescan");
			ScanCameras();
			ScanBuilder(false, true);
			if (_cameras.empty()) {
				REX::WARN("Builder camera still not found (try {} of 8)", _cameraRetries);
			}
		}

		// The once-a-second upkeep, one phase per frame.
		if (_upkeepPhase == 0 && !busyFrame && !listOpen && NowMs() - _lastGraphMs > 1000 && !_candidates.empty()) {
			_lastGraphMs = NowMs();
			_upkeepPhase = 1;
		}
		switch (_upkeepPhase) {
		case 1:
			{
				// Phase 1: the builder's part table, which nodes are in use, and the tree of parts. Where each
				// turned module (and everything following one) is now is recorded first, to keep it there if a
				// hinge changes under it.
				Timer      t(a_prof, "upkeep 1 graph");
				const auto before = TurnedPlacements();
				if (!_snapModules) {
					// the builder object the game's own validation search ran with (the snap patches see it as
					// soon as a part is moved); without the snap patches, a search of the menu (a short hitch
					// each, so only a few tries)
					std::uintptr_t y = 0;
					if (const auto obj = snap::BuilderObject(); obj && rtti::SafeReadPtr(obj + 0x98, y) && LooksLikeSnapModules(y)) {
						_snapModules = y;
						REX::INFO("Builder part table found from the builder's validation search ({:X})", y);
					} else if (!snap::Installed() && _snapModuleTries < 3 && NowMs() - _snapModuleScanMs > 4000) {
						FindSnapModules();
					}
				}
				ReadActiveNodes();
				BuildSnapGraph();
				const bool restored = RestoreShifts();
				if (KeepTurnedInPlace(before) || restored) {
					Solve();
				}
				_upkeepPhase = 2;
				break;
			}
		case 2:
			{
				// Phase 2: parts placed onto turned parts since last time.
				Timer t(a_prof, "upkeep 2 attach");
				if (snap::Installed() && settings.diagnostics) {
					snap::ReportCounters();
				}
				TrackMoves();
				if (AdoptLateAttachments()) {
					Solve();
				}
				_upkeepPhase = 3;
				break;
			}
		case 3:
			{
				// Phase 3: the ship model (parts, pieces, nodes).
				Timer t(a_prof, "upkeep 3 model");
				BuildModel();
				_upkeepPhase = 4;
				break;
			}
		case 4:
			{
				// Phase 4: names for new parts, and model heights after snaps.
				Timer t(a_prof, "upkeep 4 names");
				RefreshModuleNames();
				KeepModelsAtHeight();
				if (settings.diagnostics) {
					CheckModel();
				}
				_upkeepPhase = 0;
				break;
			}
		default:
			_upkeepPhase = 0;
			break;
		}
		if (settings.diagnostics && NowMs() - _entryWatchMs > 250) {
			_entryWatchMs = NowMs();
			WatchPartEntry();
		}

		// changes reach the per-save store soon after they are made (refs may be gone once the builder closes)
		if (_shipResolved && NowMs() - _lastSyncMs > 300) {
			Timer t(a_prof, "save sync");
			SyncCoSave("tick");
			UpdateNodeUse();
			DumpMarkers();
		}

		{
			Timer t(a_prof, "commands");
			ProcessCommands();
		}
		{
			Timer t(a_prof, "camera+mode");
			RefreshCamera();
			ReadBuilderMode();
		}
		{
			Timer t(a_prof, "selection");
			FollowBuilderSelection();
			WatchSelection();
		}
		{
			Timer t(a_prof, "maintain turns");
			MaintainRotations();
		}
		{
			Timer t(a_prof, "target");
			RefreshTarget();
		}
		{
			Timer t(a_prof, "publish");
			Publish();
		}
	}

	// Carries out what the player asked for in the overlay since the last frame. Each command type is
	// described in Runtime.h (CommandType).
	void Runtime::ProcessCommands()
	{
		std::vector<Command> commands;
		{
			std::scoped_lock lock(_commandLock);
			commands.swap(_commands);
		}

		// with diagnostics, each command type is timed on its own line of the perf report
		static constexpr std::string_view kCommandStage[]{ "cmd panel", "cmd prev", "cmd next", "cmd pick nearest", "cmd dump",
			"cmd camera", "cmd apply mode", "cmd sticky", "cmd click", "cmd shift", "cmd deselect", "cmd node turn", "cmd list",
			"cmd select", "cmd pick hover", "cmd pick close" };
		core::Profiler* const prof = Settings::Get().diagnostics ? &_prof : nullptr;
		for (const auto& cmd : commands) {
			const auto stage = static_cast<std::size_t>(cmd.type);
			core::Profiler::Timer timed(prof, stage < std::size(kCommandStage) ? kCommandStage[stage] : std::string_view("cmd other"));
			switch (cmd.type) {
			// New angles, step, axis space or pivot from the axis panel or the rings. Angles snap to the step.
			// When only the pivot changes, the part must not jump: where it is now is recorded first and the new
			// pivot is chosen so the same placement results (KeepTurnedInPlace).
			case CommandType::kSetPanel:
				{
					_step = cmd.panel.step;
					_space = cmd.panel.space;
					if (!_target.captured) {
						break;
					}
					PanelState next = cmd.panel;
					next.restricted = _target.panel.restricted;
					next.angles = Quantize(next.angles, EffectiveStep(next));
					if (next.pivotNode >= static_cast<int>(PivotNodes().size())) {
						next.pivotNode = -1;
					}
					const bool nodeChanged = next.pivotNode != _target.panel.pivotNode && !_target.isNode;
					const bool pivotChanged = (next.pivotCentre != _target.panel.pivotCentre || nodeChanged) && !_target.isNode;
					if (nodeChanged && next.pivotNode >= 0) {
						_target.nodePivotRel = PivotNodes()[static_cast<std::size_t>(next.pivotNode)].rel;
					}
					const bool changed = !(next.angles == _target.panel.angles) || next.space != _target.panel.space || pivotChanged;
					// where it is now, to keep it there when only the pivot changes
					std::vector<std::pair<std::uint32_t, Affine>> before;
					if (pivotChanged) {
						before = TurnedPlacements();  // the part and everything following it
						if (std::ranges::none_of(before, [&](const auto& b) { return b.first == _target.formID; })) {
							before.emplace_back(_target.formID, ChainFor(_target.formID, true));
						}
						if (next.pivotCentre) {
							// the part's centre as it is now, taken back to the original layout
							const auto* reg = RegistryFind(_target.formID);
							const Vec3  pivot = reg ? reg->pivot : _target.pivot;
							const Vec3  shift = reg ? reg->offset : _target.offset;
							Vec3        centre = pivot;
							if (_target.primary && rtti::IsA(reinterpret_cast<const void*>(_target.primary), "TESObjectREFR")) {
								if (const auto obj = reinterpret_cast<RE::TESObjectREFR*>(_target.primary)->Get3D()) {
									const Affine f = ChainFor(_target.formID, true);
									centre = f.r.Transposed() * (FromNi(obj->worldBound.center) - shift - f.t);
								}
							}
							_target.centreRel = centre - pivot;
						}
					}
					_target.panel = next;
					if (changed) {
						ApplyToTarget();
					}
					if (pivotChanged) {
						if (KeepTurnedInPlace(before)) {
							Solve();
						}
						if (auto* reg = RegistryFind(_target.formID)) {
							_target.pieces = reg->pieces;  // the selection's copy follows the shift
							_target.pivot = reg->pivot;
						}
						Note(std::format("{} now turns about {}", _target.label,
							next.pivotCentre ? std::string("its own centre") :
							next.pivotNode >= 0 ? std::format("node {} (ID {})", PivotNodeName(next.pivotNode), PivotNodes()[static_cast<std::size_t>(next.pivotNode)].id) :
												  std::string("its joint")));
					}
				}
				break;
			case CommandType::kSetScale:
				{
					if (!_target.captured || _target.isNode) {
						break;
					}
					const float next = std::clamp(std::round(cmd.value * 100.0f) / 100.0f, kMinPartScale, kMaxPartScale);
					if (_target.hasInterior && !Settings::Get().scaleInteriors && std::fabs(next - 1.0f) > 1e-4f) {
						Note(std::format("{} has an interior: scaling it is off (mod settings, Dangerous)", _target.label));
						break;
					}
					if (std::fabs(next - _target.scale) > 1e-4f) {
						_target.scale = next;
						ApplyToTarget();
					}
				}
				break;
			// The builder dropped its selection (Tab, or clicking empty space): drop ours too.
			case CommandType::kDeselect:
				if (_target.captured || _target.ref) {
					Note(std::format("Deselected {}", _target.label));
				}
				_target = {};
				_candidateIndex = -1;
				break;
			// Point one attachment node of the selected part another way (Individual Node Rotation). Turns are
			// stored per piece and node ID; the piece is also remembered by its model and its place in the part,
			// so the turn survives the builder replacing the reference.
			case CommandType::kSetNodeTurn:
				{
					if (!_target.captured || _target.isNode) {
						break;
					}
					const auto& nodes = PivotNodes();
					if (cmd.node < 0 || cmd.node >= static_cast<int>(nodes.size())) {
						break;
					}
					const auto& n = nodes[static_cast<std::size_t>(cmd.node)];
					const AxisAngles a = Quantize(cmd.nodeAngles, 1);
					const auto pieceBase = IsLiveReference(n.piece, n.pieceFormID) ? BaseFormID(reinterpret_cast<const RE::TESObjectREFR*>(n.piece)) : 0;
					const auto local = PieceLocal(_target.ref, _target.formID, n.piece, n.pieceFormID);
					auto       it = std::ranges::find_if(_target.nodeTurns, [&](const Target::NodeTurn& x) {
                        return x.node == n.id && SamePiece(x, n.pieceFormID, pieceBase, local);
                    });
					if (a.IsZero()) {
						if (it == _target.nodeTurns.end()) {
							break;
						}
						_target.nodeTurns.erase(it);
					} else if (it == _target.nodeTurns.end()) {
						_target.nodeTurns.push_back({ n.pieceFormID, n.id, a, pieceBase, local.value_or(Vec3{}), local.has_value() });
					} else if (it->angles == a) {
						break;
					} else {
						it->angles = a;
						it->piece = n.pieceFormID;  // the current reference
						if (local) {
							it->pieceLocal = *local;
							it->hasLocal = true;
						}
					}
					ApplyToTarget();
					Note(std::format("Node {} of {} pointed ({}, {}, {})", PivotNodeName(cmd.node), _target.label, a.x, a.y, a.z));
				}
				break;
			// Shift the selected part's model (Experimental). Each axis is limited to +/- 5 m, 1 mm resolution.
			case CommandType::kSetOffset:
				{
					if (!_target.captured || _target.isNode) {
						break;
					}
					const auto clamp5 = [](float v) { return std::clamp(std::round(v * 1000.0f) / 1000.0f, -5.0f, 5.0f); };
					const Vec3 next{ clamp5(cmd.offset.x), clamp5(cmd.offset.y), clamp5(cmd.offset.z) };
					if ((next - _target.offset).Length() > 1e-5f) {
						_target.offset = next;
						ApplyToTarget();
					}
				}
				break;
			// Debug keys: step through the parts found, or pick the one nearest the cursor.
			case CommandType::kPrevCandidate:
			case CommandType::kNextCandidate:
				{
					if (_candidates.empty()) {
						ScanBuilder(false);
					}
					const int n = static_cast<int>(_candidates.size());
					if (n == 0) {
						Note("No part candidates found (press the dump key and check the log)");
						break;
					}
					const int dir = cmd.type == CommandType::kNextCandidate ? 1 : -1;
					SelectCandidate(_candidateIndex < 0 ? 0 : ((_candidateIndex + dir) % n + n) % n);
				}
				break;
			case CommandType::kPickNearest:
				{
					if (_candidates.empty()) {
						ScanBuilder(false);
					}
					int   best = -1;
					float bestDist = 1e30f;
					for (int i = 0; i < static_cast<int>(_candidates.size()); ++i) {
						const auto pos = CandidatePosition(_candidates[i]);
						if (!pos) {
							continue;
						}
						const auto p = Project(_camera, *pos, cmd.display);
						if (!p.visible) {
							continue;
						}
						const float d = (p.px - cmd.cursor).Length();
						if (d < bestDist) {
							bestDist = d;
							best = i;
						}
					}
					if (best >= 0) {
						SelectCandidate(best);
					} else {
						Note("No visible candidate near the cursor");
					}
				}
				break;
			// Debug key: write the full scan and the ship model to the log.
			case CommandType::kDump:
				ScanBuilder(true);
				if (!_workCells.empty()) {
					FindEditorModel();  // research search: freezes the game for up to 3 s, so only on request
				}
				BuildModel();
				DumpModel("dump key");
				break;
			// Debug key: if more than one camera was found, try the next one for drawing.
			case CommandType::kCycleCamera:
				if (_cameras.empty()) {
					ScanCameras();
				}
				if (_cameras.empty()) {
					Note("No cameras found");
					break;
				}
				_cameraSource = (_cameraSource + 1) % static_cast<int>(_cameras.size());
				Note(std::format("Camera {} of {}: {}", _cameraSource, _cameras.size(), _cameras[_cameraSource].origin));
				break;
			// Debug key: switch how turns are written (3D only, 3D and reference angle, reference only).
			case CommandType::kCycleApplyMode:
				RestoreTarget();
				_applyMode = static_cast<ApplyMode>((static_cast<int>(_applyMode) + 1) % static_cast<int>(ApplyMode::kCount));
				if (_target.captured && !_target.panel.angles.IsZero()) {
					ApplyToTarget();
				}
				Note(std::format("Apply mode: {}", ToString(_applyMode)));
				break;
			// The builder received a left click: it may have selected a part (OnClick).
			case CommandType::kClick:
				OnClick(cmd.cursor, cmd.display);
				break;
			// Right-click: list every part under the cursor, nearest first (at most 16), and highlight each in
			// its row's colour so the player can tell them apart.
			case CommandType::kListUnderCursor:
				{
					ClearTints();
					_pickList.clear();
					for (const auto& [entry, address] : ModulesAt(cmd.cursor, cmd.display)) {
						for (const auto& c : _candidates) {
							if (c.address == address) {
								PickItem item{ c.formID, ModuleName(c), _target.captured && _target.formID == c.formID };
								_tinted.push_back({ c.formID, _pickList.size(), c.pieces });
								_pickList.push_back(std::move(item));
							}
						}
						if (_pickList.size() >= 16) {
							break;
						}
					}
					_pickListAt = cmd.cursor;
					++_pickListSerial;
					ApplyTints();
				}
				break;
			// The list row under the cursor changed: that part's highlight is drawn strongest.
			case CommandType::kPickHover:
				if (_tintHover != cmd.formID) {
					_tintHover = cmd.formID;
					ApplyTints();
				}
				break;
			// The right-click list closed without a pick: highlights off.
			case CommandType::kPickClose:
				ClearTints();
				break;
			// A part was picked from the right-click list. We select it ourselves, and also make the builder select
			// it: the builder only selects what is clicked, so we find a spot on screen where this part is in front
			// (and that is not under the list) and the overlay sends a real click there (see RunSyntheticClick).
			case CommandType::kSelectFormID:
				ClearTints();
				for (const auto& c : _candidates) {
					if (c.formID == cmd.formID) {
						SelectModule(c.address, "picked from the list");
						// the builder selects what is clicked: click the part where it is in front
						if (const auto at = ClickPointFor(c, cmd.display, cmd.avoidMin, cmd.avoidMax)) {
							_synthClickAt = *at;
							++_synthClickSerial;
							if (Settings::Get().diagnostics) {
								REX::INFO("Picked {}: clicking it for the builder at ({:.0f}, {:.0f})", c.label, at->x, at->y);
							}
						} else {
							Note(std::format("{}: no spot where it is in front to click; the builder keeps its own selection", c.label));
						}
						break;
					}
				}
				break;
			// Debug key: re-apply the turn every frame (to see whether something is overwriting it).
			case CommandType::kToggleSticky:
				_sticky = !_sticky;
				Note(std::format("Sticky re-apply {}", _sticky ? "on" : "off"));
				break;
			}
		}
	}

	// =====================================================================================================
	// Finding the parts
	// =====================================================================================================

	// Walks the object graph reachable from the builder menu object (probe::ScanFrom: a breadth-first
	// pointer walk that identifies objects by RTTI) to find three things:
	//   * the builder's camera (needed to draw rings in the right place and to pick parts under the cursor),
	//   * the "Spaceship Editor" scene root (all builder 3D hangs below it),
	//   * the cells holding the ship's references (the working cells).
	// The quick scan has a 150 ms budget; a deep scan (once, or while no camera has been found) allows
	// 900 ms and causes one short hitch. a_verbose writes everything found to the log.
	void Runtime::ScanBuilder(bool a_verbose, bool a_deep, bool a_sliced)
	{
		auto* ui = RE::UI::GetSingleton();
		if (!ui || _builderMenu.empty()) {
			return;
		}
		const auto  menu = ui->GetMenu(RE::BSFixedString(_builderMenu.c_str()));
		const void* root = menu.get();
		if (!root) {
			Note(std::format("Menu object for {} not found", _builderMenu));
			return;
		}

		const auto&        settings = Settings::Get();
		probe::ScanOptions options;
		options.maxDepth = settings.scanDepth;
		options.bytesPerObject = static_cast<std::size_t>(settings.scanBytes);
		// A deep scan (one-off hitch) is needed to reach the builder camera: the quick one runs out of
		// time after a few hundred objects.
		const bool deep = a_verbose || a_deep;
		options.budgetMs = deep ? 900.0 : 150.0;
		options.maxObjects = deep ? 12000 : 6000;
		const auto camerasBefore = _cameras.size();
		if (a_sliced) {
			// spread over the next frames (ContinueScan), a few ms each, instead of one long stall
			_scanJob = std::make_unique<probe::ScanJob>(root, _builderMenu, options);
			_scanVerbose = a_verbose;
			_scanCamerasBefore = camerasBefore;
			_scanRoot = reinterpret_cast<std::uintptr_t>(root);
			return;
		}
		FinishScanBuilder(probe::ScanFrom(root, _builderMenu, options), a_verbose, camerasBefore, reinterpret_cast<std::uintptr_t>(root));
	}

	// Steps a sliced builder scan; when it is done, its results are used as a single-frame scan's are.
	void Runtime::ContinueScan()
	{
		constexpr double kSliceMs = 4.0;
		if (!_scanJob || !_scanJob->Step(kSliceMs)) {
			return;
		}
		auto job = std::move(_scanJob);
		FinishScanBuilder(job->TakeResult(), _scanVerbose, _scanCamerasBefore, _scanRoot);
	}

	// What a builder scan found: cameras, the scene root, the working cells and the parts in them.
	void Runtime::FinishScanBuilder(probe::ScanResult a_result, bool a_verbose, std::size_t a_camerasBefore, std::uintptr_t a_root)
	{
		const auto& result = a_result;
		const auto  camerasBefore = a_camerasBefore;
		const auto* root = reinterpret_cast<const void*>(a_root);
		_lastCellScanMs = NowMs();

		const std::uintptr_t previous = _target.ref;

		std::vector<std::uintptr_t> nodes;
		std::vector<std::uintptr_t> cells;
		std::vector<std::uintptr_t> refs;
		for (const auto& obj : result.objects) {
			if (obj.isCamera) {
				AddCamera(obj.address, "menu " + obj.path);
			} else if (obj.isAVObject) {
				nodes.push_back(obj.address);
			} else if (obj.isReference) {
				refs.push_back(obj.address);
			} else if (obj.className == "TESObjectCELL" && IsLiveCell(obj.address)) {
				cells.push_back(obj.address);
			}
		}
		if (!_sceneRoot) {
			FindSceneRoot(nodes);
		}
		if (_cameras.size() > camerasBefore) {
			REX::INFO("Builder camera found ({} total) via {}", _cameras.size(), _cameras.back().origin);
		}

		if (a_verbose) {
			REX::INFO("==== Ship builder scan ({}) root {:X}: {} objects in {:.0f} ms{} ====", _builderMenu,
				reinterpret_cast<std::uintptr_t>(root), result.objects.size(), result.elapsedMs,
				result.truncated ? " (truncated)" : "");
			for (const auto& obj : result.objects) {
				// Skip the UI script noise; keep everything that could be game state.
				if (obj.className.empty() || obj.className.starts_with("Scaleform::") || obj.className.find("UIValue") != std::string::npos ||
					obj.className.starts_with("BGSWeaponData::")) {
					continue;
				}
				REX::INFO("[d{}] {:X} {}  <- {}", obj.depth, obj.address, obj.className, obj.path);
			}
		}

		ScanCells(cells, refs, a_verbose);

		if (!_workCells.empty()) {
			CollectCellParts(a_verbose);
			if (_watch.empty()) {
				BuildWatch();  // baseline for spotting the builder's selection field
			}
		} else if (_sceneRoot) {
			CollectParts(a_verbose);
		} else {
			// Fallback: references and named nodes reached from the menu.
			_candidates.clear();
			for (const auto& obj : result.objects) {
				if (obj.isReference) {
					auto* ref = reinterpret_cast<RE::TESObjectREFR*>(obj.address);
					_candidates.push_back({ obj.address, ref->GetFormID(), DescribeReference(ref), obj.depth, false, 0.0f });
				} else if (obj.isAVObject && !obj.isCamera) {
					const auto* node = reinterpret_cast<const RE::NiAVObject*>(obj.address);
					const float radius = node->worldBound.radius;
					const auto  name = NodeName(node);
					if (!name.empty() && radius > 0.05f && radius <= 500.0f) {
						_candidates.push_back({ obj.address, 0, std::format("node '{}' r={:.2f} [{}]", name, radius, obj.className),
							obj.depth, true, radius });
					}
				}
			}
		}

		_candidateIndex = -1;
		for (int i = 0; i < static_cast<int>(_candidates.size()); ++i) {
			if (previous != 0 && _candidates[i].address == previous) {
				_candidateIndex = i;
			}
		}

		Note(std::format("Scan: {} objects, {} cells, {} working cells, {} parts, {} cameras in {:.0f} ms{}",
			result.objects.size(), cells.size(), _workCells.size(), _candidates.size(), _cameras.size(), result.elapsedMs,
			result.truncated ? " (truncated)" : ""));

		if (a_verbose) {
			for (std::size_t i = 0; i < _cameras.size(); ++i) {
				REX::INFO("camera #{} {:X} {} via {}", i, _cameras[i].address,
					rtti::ClassName(reinterpret_cast<const void*>(_cameras[i].address)), _cameras[i].origin);
			}
			// Is the working copy the saved blueprint, or a separate copy? Compare the cells.
			DumpHomeBlueprint("while the builder is open");
			REX::INFO("==== end of scan ====");
		}
	}

	// Picks the working cells out of every cell found: those holding references that carry a blueprint
	// Part ID and are drawn under the builder's scene root. Cells are also reached through the parent cell
	// of any reference the scan found.
	void Runtime::ScanCells(const std::vector<std::uintptr_t>& a_cells, const std::vector<std::uintptr_t>& a_refs, bool a_verbose)
	{
		std::vector<std::pair<std::uintptr_t, std::string>> all;
		const auto add = [&](std::uintptr_t a_cell, std::string a_origin) {
			if (a_cell && std::ranges::find(all, a_cell, &std::pair<std::uintptr_t, std::string>::first) == all.end()) {
				all.emplace_back(a_cell, std::move(a_origin));
			}
		};
		for (const auto c : a_cells) {
			add(c, "menu scan");
		}
		for (const auto r : a_refs) {
			add(ParentCellOf(r), std::format("parent cell of {:08X}", reinterpret_cast<const RE::TESObjectREFR*>(r)->GetFormID()));
		}

		std::vector<std::uintptr_t> work;
		if (a_verbose) {
			REX::INFO("---- Cells ({}) ----", all.size());
		}
		for (const auto& [cell, origin] : all) {
			std::size_t shown = 0;
			for (const auto r : CellReferences(cell)) {
				auto* ref = reinterpret_cast<RE::TESObjectREFR*>(r);
				if (const auto obj = ref->Get3D(); obj && PartIDOf(ref) && (!_sceneRoot || IsUnder(obj.get(), _sceneRoot))) {
					++shown;
				}
			}
			if (shown > 0) {
				work.push_back(cell);
			}
			if (a_verbose) {
				LogCell(cell, origin, _sceneRoot, 400);
			}
		}
		if (!work.empty() || _workCells.empty()) {
			if (work != _workCells) {
				Note(std::format("Builder working cells: {}", work.size()));
			}
			_workCells = std::move(work);
		}
	}

	// Re-reads the working cells and rebuilds the module list when it changed (a cheap signature of the
	// reference addresses decides). Also keeps the lookup tables from any piece, 3D object, form ID or
	// Part ID to its module, and notices when the builder threw the ship away and reloaded it (changes
	// discarded), in which case every turn made since opening is forgotten.
	bool Runtime::CollectCellParts(bool a_verbose)
	{
		_lastPartsMs = NowMs();
		std::erase_if(_workCells, [](std::uintptr_t c) { return !IsLiveCell(c); });
		if (_workCells.empty()) {
			return false;
		}

		std::vector<std::uintptr_t> refs;
		for (const auto cell : _workCells) {
			const auto r = CellReferences(cell);
			refs.insert(refs.end(), r.begin(), r.end());
		}
		// Regroup only when the set of references changed (parts added, removed or replaced).
		std::uint64_t signature = refs.size();
		std::size_t   loaded = 0;
		for (const auto r : refs) {
			signature = signature * 1099511628211ull ^ r;
			loaded += reinterpret_cast<RE::TESObjectREFR*>(r)->Get3D() ? 1 : 0;
		}
		signature ^= std::uint64_t(loaded) << 40;
		signature ^= std::uint64_t(TableSize()) << 48;  // the builder's part table, once known, decides the modules
		if (!a_verbose && signature == _partsSignature && !_candidates.empty()) {
			return true;
		}
		_partsSignature = signature;

		std::vector<Candidate> parts;
		BuildModules(refs, parts, a_verbose);
		ReconcileWithTable(refs, parts);

		const std::uintptr_t selected = _target.ref;
		const bool           changed = parts.size() != _candidates.size();
		_candidates = std::move(parts);
		_modulePtr.clear();
		_moduleID.clear();
		_modulePart.clear();
		for (const auto& c : _candidates) {
			_moduleID[c.formID] = c.address;
			if (c.hasPartID) {
				_modulePart[c.partID] = c.address;
			}
			for (const auto piece : c.pieces) {
				auto* ref = reinterpret_cast<RE::TESObjectREFR*>(piece);
				_modulePtr[piece] = c.address;
				_moduleID[ref->GetFormID()] = c.address;
				if (const auto obj = ref->Get3D()) {
					_modulePtr[reinterpret_cast<std::uintptr_t>(obj.get())] = c.address;
				}
			}
		}
		_candidateIndex = -1;
		for (int i = 0; i < static_cast<int>(_candidates.size()); ++i) {
			if (selected && _candidates[i].address == selected) {
				_candidateIndex = i;
			}
		}
		if (changed || a_verbose) {
			Note(std::format("Ship modules: {} (from {} references)", _candidates.size(), refs.size()));
		}
		// Changes discarded: the builder unloads the whole ship and reloads it from its saved state.
		// Rotations made since then are gone with it -- don't put them back on the reloaded parts.
		if (_candidates.empty() && _hadModules && !refs.empty()) {
			if (!_registry.empty()) {
				REX::INFO("Ship reloaded by the builder (changes discarded): {} rotations dropped", _registry.size());
			}
			_registry.clear();
			_rotations.clear();
			_target = {};
			snap::SetTurns({});
			_candidateIndex = -1;
			// the reloaded ship is the ship as opened: its parts come back as they were then
			_shiftTried.clear();
			if (_shipResolved) {
				_restoreFrom = _openState;
				_restoreAlt.clear();
			}
		}
		_hadModules = !_candidates.empty();
		_graphSignature = 0;
		_graphSettled = false;
		_lastGraphMs = 0;  // rebuild the snap graph now
		if (!_snapLogged && !_candidates.empty() && Settings::Get().diagnostics) {
			_snapLogged = true;
			LogSnapData();
		}
		return true;
	}

	// Groups the working cell's references into modules (ship parts).
	//
	// The builder does not keep an obvious "this reference belongs to that part" link, so the grouping
	// uses what is reliable:
	//   * Every piece of a part that is already part of the saved ship carries the same blueprint Part ID.
	//   * A part's origin marker (base form 0x3B, a plain marker) has no Part ID, but it is created just
	//     before the part's pieces, so sorted by form ID it comes right before them.
	//   * Parts added this session have no Part ID yet; they are grouped by the marker that starts them.
	// Each module then gets a root (its origin marker, else its main model) and a main model (the model at
	// the origin, else the largest). Face caps ("_Plug_" models) never stand for a part, and a group with
	// nothing but face caps is a connector, not a part.
	void Runtime::BuildModules(const std::vector<std::uintptr_t>& a_refs, std::vector<Candidate>& a_out, bool a_verbose)
	{
		struct Info
		{
			std::uintptr_t               address{ 0 };
			std::uint32_t                formID{ 0 };
			std::uint32_t                baseID{ 0 };
			std::optional<std::uint32_t> part;
			bool                         model{ false };  // visible piece shown in the builder
			bool                         plug{ false };   // a face cap (SMOD_Plug_*): never the module itself
			float                        radius{ 0.0f };
			std::string                  name;
		};
		std::vector<Info> refs;
		refs.reserve(a_refs.size());
		for (const auto r : a_refs) {
			auto* ref = reinterpret_cast<RE::TESObjectREFR*>(r);
			Info  info;
			info.address = r;
			info.formID = ref->GetFormID();
			info.baseID = BaseFormID(ref);
			info.part = PartIDOf(ref);
			if (const auto obj = ref->Get3D()) {
				info.name = NodeName(obj.get());
				info.radius = obj->worldBound.radius;
				// A model is any visible piece except decals, lights and markers. Names are not used:
				// modules from DLC and mods are called SFBGS050_SMOD_..., Qualic_SMOD_..., EMOD_... or nothing.
				const auto* base = SafeBase(ref);
				const auto  cls = base ? rtti::ClassName(base) : std::string{};
				info.model = info.baseID != 0x3B && cls != "BGSProjectedDecal" && cls != "TESObjectLIGH" &&
				             (!_sceneRoot || IsUnder(obj.get(), _sceneRoot));
				info.plug = info.name.find("_Plug_") != std::string::npos;
			}
			refs.push_back(std::move(info));
		}
		// Creation order: a module's references are created together, its origin marker first.
		std::ranges::sort(refs, {}, &Info::formID);
		std::unordered_map<std::uintptr_t, std::size_t> byAddress;
		for (std::size_t i = 0; i < refs.size(); ++i) {
			byAddress[refs[i].address] = i;
		}

		// Extra-data relations, logged for reference (they do not define modules: only 7 of 2,518
		// ExtraGroupedPackin entries pointed at another reference in the first test).
		std::map<std::string, std::pair<int, int>> linkStats;
		if (a_verbose) {
			for (std::size_t i = 0; i < refs.size(); ++i) {
				ForEachExtra(reinterpret_cast<const RE::TESObjectREFR*>(refs[i].address), [&](std::uintptr_t a_extra) {
					auto& stat = linkStats[rtti::ClassName(reinterpret_cast<const void*>(a_extra))];
					++stat.first;
					std::array<std::uint64_t, 12> payload{};
					if (rtti::SafeCopy(a_extra + 0x18, payload.data(), sizeof(payload)) &&
						std::ranges::any_of(payload, [&](std::uint64_t v) { return byAddress.contains(v); })) {
						++stat.second;
					}
				});
			}
		}

		// Modules. The blueprint Part ID is the module's identity: the main model, its face caps
		// (plugs), lights, decals and interior pieces all carry it. A module's origin marker (base
		// 0x3B, no Part ID) is created just before its pieces, so it joins the module that follows
		// it. Parts added this session have no Part ID yet: they are grouped by their marker.
		std::map<std::string, std::vector<std::size_t>> groups;
		std::map<std::string, std::size_t>              rootOf;
		std::string                                     newGroup;  // run of a marker with no Part ID after it
		for (std::size_t i = 0; i < refs.size(); ++i) {
			const auto& r = refs[i];
			if (r.part) {
				const auto key = std::format("P{}", *r.part);
				groups[key].push_back(i);
				newGroup.clear();
				continue;
			}
			if (r.baseID == 0x3B) {
				// The next reference decides: the marker belongs to that module.
				std::string key;
				for (std::size_t j = i + 1; j < refs.size() && j < i + 8; ++j) {
					if (refs[j].baseID == 0x3B) {
						break;
					}
					if (refs[j].part) {
						key = std::format("P{}", *refs[j].part);
						break;
					}
				}
				if (key.empty()) {
					key = std::format("N{:08X}", r.formID);
					newGroup = key;
				} else {
					newGroup.clear();
				}
				groups[key].push_back(i);
				rootOf[key] = i;
				continue;
			}
			if (!newGroup.empty()) {
				groups[newGroup].push_back(i);  // a piece of a module added this session
			}
			// otherwise: builder props (floor grid, lights, direction markers)
		}

		std::size_t multiModel = 0;
		for (const auto& [key, members] : groups) {
			Candidate c;
			for (const auto m : members) {
				c.pieces.push_back(refs[m].address);
				if (refs[m].model) {
					c.models.push_back(refs[m].address);
				}
				if (!c.hasPartID && refs[m].part) {
					c.partID = *refs[m].part;
					c.hasPartID = true;
				}
			}
			// Builder props have no Part ID and no marker; groups of face caps only are connectors.
			if (c.models.empty() || std::ranges::all_of(c.models, [&](std::uintptr_t m) { return refs[byAddress[m]].plug; })) {
				continue;
			}
			multiModel += c.models.size() > 1 ? 1 : 0;
			// Root: the origin marker if there is one, else the main model.
			const auto rootIt = rootOf.find(key);
			// Main model: the one at the module's origin, else the largest.
			const Vec3 origin = rootIt != rootOf.end() ?
			                        FromNi(reinterpret_cast<const RE::TESObjectREFR*>(refs[rootIt->second].address)->GetPosition()) :
			                        Vec3{};
			float bestScore = 1e30f;
			for (const auto m : c.models) {
				const auto& info = refs[byAddress[m]];
				const Vec3  pos = FromNi(reinterpret_cast<const RE::TESObjectREFR*>(m)->GetPosition());
				const bool  isPlug = info.plug;
				float       score = -info.radius;  // larger first
				if (rootIt != rootOf.end() && (pos - origin).Length() < 0.05f) {
					score -= 1e6f;  // at the origin: the module's own model
				}
				if (isPlug) {
					score += 1e5f;  // face caps never stand for the module
				}
				if (score < bestScore) {
					bestScore = score;
					c.primary = m;
				}
			}
			const std::size_t root = rootIt != rootOf.end() ? rootIt->second : byAddress[c.primary];
			c.address = refs[root].address;
			c.formID = refs[root].formID;
			c.isNode = false;
			c.radius = refs[byAddress[c.primary]].radius;
			const auto& primary = refs[byAddress[c.primary]];
			c.label = std::format("{} part {} [{:08X}]", primary.name, c.hasPartID ? std::to_string(c.partID) : "new", c.formID);
			a_out.push_back(std::move(c));
		}

		if (a_verbose) {
			REX::INFO("---- Modules: {} from {} references ({} made of several models) ----", a_out.size(), refs.size(), multiModel);
			for (const auto& [cls, stat] : linkStats) {
				if (stat.second > 0) {
					REX::INFO("  extra {}: {} seen, {} point at another reference here", cls, stat.first, stat.second);
				}
			}
			for (const auto& c : a_out) {
				const auto& root = refs[byAddress[c.address]];
				std::string models;
				for (const auto m : c.models) {
					models += std::format("{} [{:08X}] ", refs[byAddress[m]].name, refs[byAddress[m]].formID);
				}
				REX::INFO("  module {:08X} root base {:08X} part {} pieces {} models: {}", c.formID, root.baseID,
					c.hasPartID ? std::to_string(c.partID) : "new", c.pieces.size(), models);
			}
		}
	}

	// Diagnostics only: lists the saved ship's blueprint cells and checks that the parts' positions and the
	// turns applied this session arrived in the saved ship as the builder had them.
	void Runtime::DumpHomeBlueprint(std::string_view a_why)
	{
		if (!Settings::Get().readBlueprintCells || !Settings::Get().diagnostics) {
			return;
		}
		auto* player = RE::PlayerCharacter::GetSingleton();
		if (!player) {
			return;
		}
		const auto ship = player->GetHomeShip();
		if (!ship) {
			REX::INFO("---- Home ship blueprint ({}): no home ship ----", a_why);
			return;
		}
		auto* base = SafeBase(ship.get());
		REX::INFO("---- Home ship blueprint ({}): ship {:08X} base {} [{}] ----", a_why, ship->GetFormID(), FormLabel(base),
			base ? rtti::ClassName(base) : "");
		if (!base || !rtti::IsA(base, "BGSGenericBaseForm")) {
			REX::WARN("  home ship base is not a BGSGenericBaseForm");
			return;
		}
		const auto cells = static_cast<RE::BGSGenericBaseForm*>(base)->GetBlueprintCells();
		REX::INFO("  {} blueprint cell(s)", cells.size());
		for (const auto& cell : cells) {
			const auto address = reinterpret_cast<std::uintptr_t>(cell.get());
			const bool working = std::ranges::find(_workCells, address) != _workCells.end();
			LogCell(address, working ? "home ship blueprint (also a builder working cell)" : "home ship blueprint", _sceneRoot, 400);
		}
		// The position check: where each part's main model is in the saved ship, against where the builder
		// had it when it closed (the nearest model of the same form)
		{
			int moved = 0, same = 0, missing = 0;
			for (const auto& at : _modelsAt) {
				float              best = 1e9f;
				const RE::TESObjectREFR* found = nullptr;
				for (const auto& cell : cells) {
					for (const auto r : CellReferences(reinterpret_cast<std::uintptr_t>(cell.get()))) {
						const auto* ref = reinterpret_cast<const RE::TESObjectREFR*>(r);
						if (BaseFormID(ref) != at.base) {
							continue;
						}
						const float d = (FromNi(ref->GetPosition()) - at.pos).Length();
						if (d < best) {
							best = d;
							found = ref;
						}
					}
				}
				if (!found || best > 12.0f) {
					++missing;
					continue;
				}
				const Vec3  p = FromNi(found->GetPosition());
				const Vec3  a = FromNi(found->GetAngle());
				const float turn = EngineMatrixFromAngle(a).MaxAbsDiff(EngineMatrixFromAngle(at.angle));
				if (best > 0.01f || turn > 1e-3f) {
					++moved;
					REX::INFO("  POSITION CHECK MOVED: {} builder ({:.3f} {:.3f} {:.3f}) angle deg ({:.1f} {:.1f} {:.1f}) -> saved ({:.3f} {:.3f} {:.3f}) angle deg "
							  "({:.1f} {:.1f} {:.1f}): by ({:.3f} {:.3f} {:.3f})",
						at.label, at.pos.x, at.pos.y, at.pos.z, at.angle.x * kRadToDeg, at.angle.y * kRadToDeg, at.angle.z * kRadToDeg, p.x, p.y, p.z,
						a.x * kRadToDeg, a.y * kRadToDeg, a.z * kRadToDeg, p.x - at.pos.x, p.y - at.pos.y, p.z - at.pos.z);
				} else {
					++same;
				}
			}
			REX::INFO("  POSITION CHECK: {} parts as the builder had them, {} moved, {} not matched", same, moved, missing);
		}
		// The save check: did the rotations applied this session reach the saved blueprint?
		for (const auto& rec : _rotations) {
			bool found = false;
			for (const auto& cell : cells) {
				for (const auto r : CellReferences(reinterpret_cast<std::uintptr_t>(cell.get()))) {
					const auto* ref = reinterpret_cast<const RE::TESObjectREFR*>(r);
					const auto  part = PartIDOf(ref);
					// The module's main model in the saved blueprint: same Part ID and same base form.
					const bool match = rec.hasPartID && part && *part == rec.partID && BaseFormID(ref) == rec.baseID;
					if (!match) {
						continue;
					}
					found = true;
					const auto  a = ref->GetAngle();
					const float diff = EngineMatrixFromAngle(FromNi(a)).MaxAbsDiff(EngineMatrixFromAngle(rec.angle));
					const bool  same = diff < 1e-3f;
					REX::INFO("  SAVE CHECK {}: {} part {} saved angle deg ({:.2f}, {:.2f}, {:.2f}), applied ({:.2f}, {:.2f}, {:.2f}) (matrix diff {:.4f})",
						same ? "KEPT" : "LOST", rec.label, rec.hasPartID ? std::to_string(rec.partID) : "-", a.x * kRadToDeg,
						a.y * kRadToDeg, a.z * kRadToDeg, rec.angle.x * kRadToDeg, rec.angle.y * kRadToDeg, rec.angle.z * kRadToDeg, diff);
				}
			}
			if (!found) {
				REX::INFO("  SAVE CHECK: {} not found in the saved blueprint", rec.label);
			}
		}
	}

	// =====================================================================================================
	// The selected part
	// =====================================================================================================

	// Makes the a_index-th module the target of the controls. A part turned earlier this session comes back
	// with its turn, shift and pivot settings (from the registry); a part first seen turned (an earlier
	// session) has its turn worked out from how it sits.
	void Runtime::SelectCandidate(int a_index)
	{
		if (a_index < 0 || a_index >= static_cast<int>(_candidates.size())) {
			return;
		}
		const auto& c = _candidates[a_index];
		_candidateIndex = a_index;
		_overwrites = 0;
		// A module rotated earlier comes back with its angles (the registry keeps it current).
		for (const auto& t : _registry) {
			if (FindModule(t) == a_index) {
				_target = t;
				Note(std::format("Selected #{}: {} (rotated {}, {}, {})", a_index, c.label, _target.panel.angles.x,
					_target.panel.angles.y, _target.panel.angles.z));
				return;
			}
		}
		_target = {};
		_target.ref = c.address;
		_target.formID = c.formID;
		_target.isNode = c.isNode;
		_target.label = c.label;
		Note(std::format("Selected #{}: {} ({} pieces)", a_index, c.label, c.pieces.size()));
	}

	// The selected module's root reference, if it still exists.
	RE::TESObjectREFR* Runtime::TargetRef() const
	{
		return !_target.isNode && IsLiveReference(_target.ref, _target.formID) ?
		           reinterpret_cast<RE::TESObjectREFR*>(_target.ref) :
		           nullptr;
	}

	// The 3D object that stands for the selected module (its main model's 3D); a_ref receives the root.
	RE::NiAVObject* Runtime::TargetObject(RE::TESObjectREFR** a_ref) const
	{
		if (a_ref) {
			*a_ref = nullptr;
		}
		if (_target.isNode) {
			return IsLiveNode(_target.ref) ? reinterpret_cast<RE::NiAVObject*>(_target.ref) : nullptr;
		}
		auto* root = TargetRef();
		if (!root) {
			return nullptr;
		}
		if (a_ref) {
			*a_ref = root;
		}
		// The module's main model: its bounds and rotation stand for the whole module.
		auto* shown = root;
		if (_target.primary && _target.primary != _target.ref &&
			rtti::IsA(reinterpret_cast<const void*>(_target.primary), "TESObjectREFR")) {
			shown = reinterpret_cast<RE::TESObjectREFR*>(_target.primary);
		}
		return shown->Get3D().get();  // owned by the reference's loaded data
	}

	// True while a found part still exists in the game (the builder frees parts it rebuilds).
	bool Runtime::CandidateAlive(const Candidate& a_c) const
	{
		return a_c.isNode ? IsLiveNode(a_c.address) : IsLiveReference(a_c.address, a_c.formID);
	}

	// Where a found part is (its root's position, or a node's bound centre).
	std::optional<Vec3> Runtime::CandidatePosition(const Candidate& a_c) const
	{
		if (!CandidateAlive(a_c)) {
			return std::nullopt;
		}
		if (a_c.isNode) {
			return FromNi(reinterpret_cast<const RE::NiAVObject*>(a_c.address)->worldBound.center);
		}
		return FromNi(reinterpret_cast<const RE::TESObjectREFR*>(a_c.address)->GetPosition());
	}

	// Parts named in the INI's restricted list (by default habs, cockpits, bays, dockers and landing gear,
	// whose interiors and functions expect the builder's own orientations) can be locked to 90-degree
	// steps. Matching is a case-insensitive "name contains" test against the part's editor ID and model.
	// A part with an interior (rooms you walk through): by name, like IsRestricted, from the [Dangerous]
	// hints list; checked whether or not 90-degree locking is on.
	bool Runtime::HasInterior(RE::TESObjectREFR* a_ref) const
	{
		if (!a_ref) {
			return false;
		}
		auto edid = SafeEditorID(SafeBase(a_ref));
		if (const auto obj = a_ref->Get3D()) {
			edid += " " + NodeName(obj.get());
		}
		const auto       name = Lower(edid);
		std::string_view hints = Settings::Get().interiorHints;
		while (!name.empty() && !hints.empty()) {
			const auto comma = hints.find(',');
			auto       hint = hints.substr(0, comma);
			while (!hint.empty() && hint.front() == ' ') {
				hint.remove_prefix(1);
			}
			while (!hint.empty() && hint.back() == ' ') {
				hint.remove_suffix(1);
			}
			if (!hint.empty() && name.find(Lower(hint)) != std::string::npos) {
				return true;
			}
			if (comma == std::string_view::npos) {
				break;
			}
			hints.remove_prefix(comma + 1);
		}
		return false;
	}

	bool Runtime::IsRestricted(RE::TESObjectREFR* a_ref) const
	{
		const auto& settings = Settings::Get();
		if (!settings.lockRestrictedModules || !a_ref) {
			return false;
		}
		auto edid = SafeEditorID(SafeBase(a_ref));
		if (const auto obj = a_ref->Get3D()) {
			edid += " " + NodeName(obj.get());  // SMOD_* model name, e.g. SMOD_Hab_..., SMOD_LandingGear_...
		}
		if (edid.empty()) {
			return false;
		}
		const auto name = Lower(edid);
		std::string_view hints = settings.restrictedHints;
		while (!hints.empty()) {
			const auto comma = hints.find(',');
			auto       hint = hints.substr(0, comma);
			while (!hint.empty() && hint.front() == ' ') {
				hint.remove_prefix(1);
			}
			while (!hint.empty() && hint.back() == ' ') {
				hint.remove_suffix(1);
			}
			if (!hint.empty() && name.find(Lower(hint)) != std::string::npos) {
				return true;
			}
			if (comma == std::string_view::npos) {
				break;
			}
			hints.remove_prefix(comma + 1);
		}
		return false;
	}

	// Finds the builder's own 3D scene root by climbing from any 3D node the scan found until one named
	// "Spaceship Editor" is reached. Everything the builder draws hangs below it.
	void Runtime::FindSceneRoot(const std::vector<std::uintptr_t>& a_nodes)
	{
		// Climb from every node found in the menu graph; the builder's scene root is a BSSceneNode
		// called "Spaceship Editor" with no parent.
		for (const auto start : a_nodes) {
			std::uintptr_t node = start;
			std::uintptr_t below = 0;
			for (int hops = 0; hops < 64 && IsLiveNode(node); ++hops) {
				const auto* obj = reinterpret_cast<const RE::NiAVObject*>(node);
				if (NodeName(obj) == "Spaceship Editor") {
					_sceneRoot = node;
					Note(std::format("Builder scene root found at {:X}", node));
					if (below && g_childLayout.dataOffset < 0) {
						DiscoverChildLayoutFrom(node, below);
					}
					return;
				}
				below = node;
				std::uintptr_t parent = 0;
				if (!rtti::SafeReadPtr(reinterpret_cast<std::uintptr_t>(std::addressof(obj->parent)), parent) || !parent) {
					break;
				}
				node = parent;
			}
		}
	}

	// Fallback used only if the working cells cannot be found: walk the builder's 3D scene and treat
	// every SMOD_ node as a part. Parts found this way can be turned, but without hinges or snapping.
	void Runtime::CollectParts(bool a_verbose)
	{
		_lastPartsMs = NowMs();
		if (!IsLiveNode(_sceneRoot)) {
			_sceneRoot = 0;
			return;
		}

		struct Item
		{
			std::uintptr_t node;
			int            depth;
		};
		std::vector<Item>      stack{ { _sceneRoot, 0 } };
		std::vector<Candidate> parts;
		std::size_t            visited = 0;

		if (a_verbose) {
			REX::INFO("---- Builder scene tree (top levels) ----");
		}
		while (!stack.empty() && visited < 20000) {
			const Item it = stack.back();
			stack.pop_back();
			++visited;
			const auto* obj = reinterpret_cast<const RE::NiAVObject*>(it.node);
			const auto  name = NodeName(obj);
			if (a_verbose && it.depth <= 3) {
				REX::INFO("{}{} [{}] r={:.2f}", std::string(it.depth * 2, ' '), name,
					rtti::ClassName(obj), obj->worldBound.radius);
			}
			if (IsPartName(name)) {
				parts.push_back({ it.node, 0, std::format("{} r={:.2f}", name, obj->worldBound.radius), it.depth, true,
					obj->worldBound.radius });
				continue;  // a part's children are its meshes
			}
			if (it.depth >= 24) {
				continue;
			}
			for (const auto child : SafeChildren(it.node)) {
				if (IsLiveNode(child)) {
					stack.push_back({ child, it.depth + 1 });
				}
			}
		}

		const std::uintptr_t selected = _candidateIndex >= 0 && _candidateIndex < static_cast<int>(_candidates.size()) ?
		                                    _candidates[_candidateIndex].address :
		                                    0;
		const bool changed = parts.size() != _candidates.size();
		_candidates = std::move(parts);
		_candidateIndex = -1;
		for (int i = 0; i < static_cast<int>(_candidates.size()); ++i) {
			if (selected && _candidates[i].address == selected) {
				_candidateIndex = i;
			}
		}
		if (changed || a_verbose) {
			Note(std::format("Ship parts: {} (scene nodes visited: {})", _candidates.size(), visited));
		}
		if (a_verbose) {
			REX::INFO("---- Ship parts ----");
			for (std::size_t i = 0; i < _candidates.size(); ++i) {
				const auto* obj = reinterpret_cast<const RE::NiAVObject*>(_candidates[i].address);
				const auto& w = obj->world.translate;
				REX::INFO("#{} {:X} {} world ({:.2f}, {:.2f}, {:.2f}) parent '{}' [{}]", i, _candidates[i].address,
					_candidates[i].label, w.x, w.y, w.z, NodeName(obj->parent),
					obj->parent ? rtti::ClassName(obj->parent) : "none");
			}
		}
	}

	// ---- The camera (for drawing in 3D and picking under the cursor) ----

	// Remembers a camera found by a scan (each only once).
	void Runtime::AddCamera(std::uintptr_t a_address, std::string a_origin)
	{
		for (const auto& cam : _cameras) {
			if (cam.address == a_address) {
				return;
			}
		}
		_cameras.push_back({ a_address, std::move(a_origin) });
	}

	// Looks for the main scene camera (through the game's world root). Camera #0 is that one; cameras found
	// in the builder menu by ScanBuilder are added after it.
	void Runtime::ScanCameras()
	{
		if (const auto camera = WorldRootCamera()) {
			AddCamera(camera, "WorldRoot (ID 887308)");
		} else {
			REX::WARN("World root camera not found (ID 887308 did not lead to a SceneGraph with an NiCamera)");
		}
		for (std::size_t i = 0; i < _cameras.size(); ++i) {
			REX::INFO("Camera #{} {:X} {} via {}", i, _cameras[i].address,
				rtti::ClassName(reinterpret_cast<const void*>(_cameras[i].address)), _cameras[i].origin);
		}
		if (_cameraSource >= static_cast<int>(_cameras.size())) {
			_cameraSource = 0;
		}
	}

	// Every frame: copies the current camera's world-to-screen matrix for the overlay.
	void Runtime::RefreshCamera()
	{
		_camera = {};
		if (_cameras.empty()) {
			return;
		}
		if (_cameraSource >= static_cast<int>(_cameras.size())) {
			_cameraSource = 0;
		}
		const auto address = _cameras[_cameraSource].address;
		if (!rtti::IsA(reinterpret_cast<const void*>(address), "NiCamera")) {
			return;
		}
		const auto* cam = reinterpret_cast<const RE::NiCamera*>(address);
		std::memcpy(_camera.worldToCam, cam->worldToCam, sizeof(_camera.worldToCam));
		_camera.valid = true;
	}

	// Every frame: keeps the selection pointing at the right module. The builder replaces a part's
	// references whenever it rebuilds it, so the selected module is found again by identity (FindModule).
	// A newly selected module is captured: its pieces and their original placements are recorded so turns
	// can always be computed from where it started. A part turned in an earlier session is recognised and
	// its turn shown.
	void Runtime::RefreshTarget()
	{
		if (!_target.ref) {
			return;
		}
		if (_target.isNode) {
			auto* obj = TargetObject();
			if (!obj) {
				Note(std::format("Target {} is gone", _target.label));
				_target = {};
				_candidateIndex = -1;
			} else if (!_target.captured) {
				_target.originalLocal = FromNi(obj->local.rotate);
				_target.captured = true;
				_target.panel = {};
				_target.panel.step = _step;
				_target.panel.space = _space;
			}
			return;
		}

		// The builder may have rebuilt the module (new references); follow it.
		const int index = FindModule(_target);
		if (index < 0) {
			if (!TargetRef()) {
				Note(std::format("Target {} is gone", _target.label));
				_target = {};
				_candidateIndex = -1;
			}
			return;
		}
		_candidateIndex = index;
		if (_target.captured) {
			// Rotated modules are kept current by MaintainRotations; an unrotated selection just
			// follows a rebuild to its new references.
			if (_candidates[index].address != _target.ref && _target.panel.angles.IsZero()) {
				CaptureModule(_target, _candidates[index], false);
			}
			return;
		}
		CaptureModule(_target, _candidates[index], false);
		_target.captured = true;
		_target.panel = {};
		_target.panel.step = _step;
		_target.panel.space = _space;
		auto* primary = rtti::IsA(reinterpret_cast<const void*>(_target.primary), "TESObjectREFR") ?
		                    reinterpret_cast<RE::TESObjectREFR*>(_target.primary) :
		                    TargetRef();
		_target.panel.restricted = primary ? IsRestricted(primary) : false;
		_target.hasInterior = primary ? HasInterior(primary) : false;
		if (_target.inferred) {
			// Rotated in an earlier session: show it, and keep it (and its default pose) registered.
			// (it hinges on its joint like any other part: the builder keeps the joint attached anyway)
			_target.panel.angles = _target.inferredAngles;
			_target.panel.space = Space::kShip;
			_target.applied = true;
			FixInferredHinge(_target);
			RememberRotation(_target);
			Note(std::format("Captured {}: already rotated ({}, {}, {}) in an earlier edit", _target.label,
				_target.inferredAngles.x, _target.inferredAngles.y, _target.inferredAngles.z));
			return;
		}
		Note(std::format("Captured {} ({} pieces){}", _target.label, _target.pieces.size(),
			_target.panel.restricted ? " (locked to 90 deg)" : ""));
	}

	namespace
	{
		std::string ModuleTitleForLog(std::string_view a_label) { return std::string(a_label.substr(0, a_label.find(" part "))); }
	}

	// =====================================================================================================
	// Turning parts
	// =====================================================================================================

	// Puts the panel's settings (angles, pivot, shift, node turns) on the selected module.
	//
	// Steps:
	//   1. Re-capture the module, in case the builder reset some of its pieces since the last change.
	//   2. Every module attached further out (its children in the snap tree) is registered to follow this
	//      one, so the whole arm swings together. A module the builder already holds turned (it was snapped
	//      on after an earlier turn) is recorded as "baked" so the new turn replaces the old instead of
	//      adding to it.
	//   3. The selection is written into the registry (the list of every turned module).
	//   4. Solve() then places every registered module.
	void Runtime::ApplyToTarget()
	{
		if (!_target.captured) {
			return;
		}
		if (_target.isNode) {
			auto* obj = TargetObject();
			if (!obj) {
				return;
			}
			const Mat3 newLocal = ComposeLocal(_target.originalLocal, _target.panel.angles, _target.panel.space);
			obj->local.rotate = ToNi(newLocal, obj->local.rotate);
			RE::NiUpdateData update{};
			obj->Update(&update);
			_target.expectedLocal = newLocal;
			_target.applied = true;
			_target.appliedAtMs = NowMs();
			return;
		}

		// Bring the captured originals up to date first: the builder may have reset pieces since.
		if (const int index = FindModule(_target); index >= 0) {
			CaptureModule(_target, _candidates[index], true);
		}
		// Everything attached further out follows this turn. Modules not yet following are taken in as
		// they are now; if the builder holds them already turned (snapped on after an earlier turn of
		// this module), that turn is recorded as baked so the new turn replaces it instead of adding.
		// the selection's registry ID (followers point at it)
		if (auto* reg = RegistryFind(_target.formID)) {
			if (!reg->uid) {
				reg->uid = _nextUid++;
			}
			_target.uid = reg->uid;
		} else if (!_target.uid) {
			_target.uid = _nextUid++;
		}
		if (!_target.panel.angles.IsZero() && _graph.contains(_target.formID)) {
			const Affine before = ChainFor(_target.formID, true);
			const auto   key = ModuleKey(_target.formID);
			std::vector<std::uint32_t> stack(_graph[_target.formID].children.begin(), _graph[_target.formID].children.end());
			// a group's other tops (it touches the ship in several places) follow too, with what hangs off them
			if (_groupLeader == _target.formID) {
				stack.insert(stack.end(), _groupTops.begin(), _groupTops.end());
			}
			std::size_t added = 0;
			while (!stack.empty() && !key.empty()) {
				const auto id = stack.back();
				stack.pop_back();
				for (const auto child : _graph[id].children) {
					stack.push_back(child);
				}
				if (RegistryFind(id)) {
					continue;
				}
				for (const auto& c : _candidates) {
					if (c.formID != id) {
						continue;
					}
					Target nt;
					nt.bakedR = before.r;
					nt.bakedT = before.t;
					CaptureModule(nt, c, false);
					nt.captured = true;
					nt.present = true;
					nt.panel = {};
					nt.panel.step = _step;
					nt.panel.space = Space::kShip;
					nt.followKey = key;
					nt.followUid = _target.uid;
					nt.uid = _nextUid++;
					_registry.push_back(std::move(nt));
					++added;
					break;
				}
			}
			if (added) {
				REX::INFO("{} more attached modules follow {}", added, _target.label);
			}
		}
		if (auto* t = RegistryFind(_target.formID)) {
			const auto pieces = t->pieces;
			const auto follow = t->followKey;
			const auto followUid = t->followUid;
			const auto heldAt = t->heldAt;
			const Mat3 bakedR = t->bakedR;
			const Vec3 bakedT = t->bakedT;
			*t = _target;
			t->followUid = followUid;
			t->heldAt = heldAt;
			t->pieces = pieces;  // the registry's capture is the authoritative original
			for (const auto& piece : t->pieces) {
				if (piece.address == t->ref) {
					t->pivot = piece.position;  // and so is the origin it turns about
				}
			}
			const bool known = t->neighborsKnown;
			const auto neighbors = t->neighborsAtTurn;
			t->followKey = follow;
			t->bakedR = bakedR;
			t->bakedT = bakedT;
			t->neighborsKnown = known;
			t->neighborsAtTurn = neighbors;
		} else {
			_registry.push_back(_target);
		}
		if (auto* t = RegistryFind(_target.formID); t && !t->neighborsKnown && !t->panel.angles.IsZero() && _graph.contains(t->formID)) {
			t->neighborsKnown = true;
			for (const auto n : _adj[t->formID]) {
				if (auto key = ModuleKey(n); !key.empty()) {
					t->neighborsAtTurn.push_back(std::move(key));
				}
			}
		}
		Solve();

		auto it = std::ranges::find(_rotations, _target.formID, &RotationRecord::formID);
		if (it == _rotations.end()) {
			_rotations.push_back({ _target.formID, _target.partID, _target.hasPartID, _target.label, {}, _target.primaryBaseID });
			it = std::prev(_rotations.end());
		}
		it->angle = _target.primaryNewAngle;

		const auto g = _graph.find(_target.formID);
		if (g != _graph.end() && (_hingeLogs % 20) == 0) {
			// measurement: where the module sits in the snap tree, and what turns with it
			const auto name = [&](std::uint32_t a_id) -> std::string {
				for (const auto& c : _candidates) {
					if (c.formID == a_id) {
						return std::format("{} [{:08X}]", ModuleTitleForLog(c.label), a_id);
					}
				}
				return std::format("[{:08X}]", a_id);
			};
			std::string up;
			for (std::uint32_t id = g->second.parent, hops = 0; id && hops < 16; ++hops) {
				up += " <- " + name(id);
				const auto pg = _graph.find(id);
				id = pg == _graph.end() ? 0 : pg->second.parent;
			}
			std::string down;
			for (const auto child : g->second.children) {
				down += " " + name(child);
			}
			std::string followers;
			const auto  key = ModuleKey(_target.formID);
			for (const auto& t : _registry) {
				if (!key.empty() && t.followKey == key) {
					followers += std::format(" {}{}", name(t.formID), t.Baked() ? " (baked)" : "");
				}
			}
			std::string adj;
			if (const auto a = _adj.find(_target.formID); a != _adj.end()) {
				for (const auto n : a->second) {
					adj += " " + name(n);
				}
			}
			REX::INFO("  tree of {}: parent chain{}; children:{}; connected to:{}; following it:{}", name(_target.formID), up.empty() ? " (root)" : up,
				down.empty() ? " none" : down, adj.empty() ? " none" : adj, followers.empty() ? " none" : followers);
		}
		if (g != _graph.end() && g->second.hasHinge && (++_hingeLogs % 20) == 1) {
			const Vec3 h = OriginalHinge(_target);
			REX::INFO("  hinge of {}: node {} on {:08X} local ({:.3f} {:.3f} {:.3f}) -> ({:.3f} {:.3f} {:.3f}); module origin ({:.3f} {:.3f} {:.3f}) [{}]",
				_target.label, g->second.myNode, g->second.hingePiece, g->second.hingeLocal.x, g->second.hingeLocal.y, g->second.hingeLocal.z, h.x, h.y,
				h.z, _target.pivot.x, _target.pivot.y, _target.pivot.z, g->second.hingeHow);
		}
		Note(std::format("Applied ({}, {}, {}) {} to {}{}", _target.panel.angles.x, _target.panel.angles.y, _target.panel.angles.z,
			_target.panel.space == Space::kShip ? "ship" : "local", _target.label,
			_target.panel.pivotCentre ? std::string(" (about its own centre)") :
			_target.panel.pivotNode >= 0 ? std::format(" (about node {})", PivotNodeName(_target.panel.pivotNode)) :
			g != _graph.end() && g->second.hasHinge && !_target.pivotAtOrigin ?
				std::format(" (hinged on node {}, {} attached modules follow)", g->second.myNode, g->second.children.size()) :
				std::format(" (about its origin: {})", g == _graph.end() ? "not in the snap graph" : g->second.links == 0 ? "no connections found" : g->second.hingeHow)) +
				(_target.offset.Length() > 1e-4f ? std::format("; model shifted ({:.2f}, {:.2f}, {:.2f}) m", _target.offset.x, _target.offset.y, _target.offset.z) : std::string()));
	}

	// Finds a registered module again among the parts found now. In order of reliability:
	//   1. the same root reference (not rebuilt);
	//   2. the same blueprint Part ID (parts already saved keep it through moves, undo and redo);
	//   3. for parts added this session (no Part ID yet): the same main model at the same origin.
	// Returns its index in _candidates, or -1.
	int Runtime::FindModule(const Target& a_t) const
	{
		// 1. the same root reference (the module was not rebuilt)
		for (int i = 0; i < static_cast<int>(_candidates.size()); ++i) {
			if (_candidates[i].address == a_t.ref && _candidates[i].formID == a_t.formID) {
				return i;
			}
		}
		// 2. the same blueprint Part ID (saved modules keep it through moves, undo and redo)
		if (a_t.hasPartID) {
			for (int i = 0; i < static_cast<int>(_candidates.size()); ++i) {
				if (_candidates[i].hasPartID && _candidates[i].partID == a_t.partID) {
					return i;
				}
			}
		}
		// 3. modules added this session: the same main model at the same origin -- where the builder holds
		//    it, or where the mod last put it (some parts come back from undo / redo still turned)
		const Vec3 heldAt = a_t.bakedR * a_t.pivot + a_t.bakedT;
		std::optional<Vec3> leftAt;
		if (const auto root = std::ranges::find(a_t.pieces, a_t.ref, &Piece::address); root != a_t.pieces.end() && root->applied) {
			leftAt = root->rotPosition;
		}
		for (int i = 0; i < static_cast<int>(_candidates.size()); ++i) {
			const auto& c = _candidates[i];
			if (c.hasPartID || !c.primary || !IsLiveReference(c.address, c.formID) ||
				!rtti::IsA(reinterpret_cast<const void*>(c.primary), "TESObjectREFR")) {
				continue;
			}
			const auto* root = reinterpret_cast<const RE::TESObjectREFR*>(c.address);
			const Vec3  at = FromNi(root->GetPosition());
			if (BaseFormID(reinterpret_cast<const RE::TESObjectREFR*>(c.primary)) == a_t.primaryBaseID &&
				((at - heldAt).Length() < 0.05f || (leftAt && (at - *leftAt).Length() < 0.05f))) {
				return i;
			}
		}
		// 4. modules added this session, after an undo or redo of a move: the same main model at a place
		//    the builder held it earlier this session, and not already another entry's module (identical
		//    parts are common: plating sets). The most recent place first.
		for (auto h = a_t.heldAt.rbegin(); h != a_t.heldAt.rend(); ++h) {
			for (int i = 0; i < static_cast<int>(_candidates.size()); ++i) {
				const auto& c = _candidates[i];
				if (c.hasPartID || !c.primary || c.formID == a_t.formID || RegistryFind(c.formID) || !IsLiveReference(c.address, c.formID) ||
					!rtti::IsA(reinterpret_cast<const void*>(c.primary), "TESObjectREFR")) {
					continue;
				}
				const Vec3 at = FromNi(reinterpret_cast<const RE::TESObjectREFR*>(c.address)->GetPosition());
				if (BaseFormID(reinterpret_cast<const RE::TESObjectREFR*>(c.primary)) == a_t.primaryBaseID && (at - *h).Length() < 0.05f) {
					return i;
				}
			}
		}
		return -1;
	}

	// Records a module's pieces and where each is: the reference data (position and angle) and the 3D
	// transform. These are the "originals" every turn is computed from. With a_keepOriginals, pieces already
	// captured keep their recorded originals unless the builder has visibly reset them (then the new
	// placement is the new original). Also notices a module that is already turned (from an earlier
	std::size_t Runtime::CaptureModule(Target& a_t, const Candidate& a_c, bool a_keepOriginals)
	{
		std::vector<Piece> old = std::move(a_t.pieces);
		a_t.pieces.clear();
		a_t.ref = a_c.address;
		a_t.formID = a_c.formID;
		a_t.isNode = a_c.isNode;
		a_t.label = a_c.label;
		a_t.partID = a_c.partID;
		a_t.hasPartID = a_c.hasPartID;
		a_t.primary = a_c.primary ? a_c.primary : a_c.address;
		if (rtti::IsA(reinterpret_cast<const void*>(a_t.primary), "TESObjectREFR")) {
			a_t.primaryBaseID = BaseFormID(reinterpret_cast<const RE::TESObjectREFR*>(a_t.primary));
		}

		std::size_t reset = 0;
		a_t.remadeTurned = 0;
		a_t.redrawn = 0;
		const auto  pieces = a_c.pieces.empty() ? std::vector<std::uintptr_t>{ a_c.address } : a_c.pieces;
		for (const auto address : pieces) {
			if (!rtti::IsA(reinterpret_cast<const void*>(address), "TESObjectREFR")) {
				continue;
			}
			auto* ref = reinterpret_cast<RE::TESObjectREFR*>(address);
			Piece now;
			now.address = address;
			now.formID = ref->GetFormID();
			now.baseID = BaseFormID(ref);
			now.position = FromNi(ref->GetPosition());
			now.angle = FromNi(ref->GetAngle());
			now.scale100 = RefScale100(ref);
			now.effect = IsEffectPiece(ref);
			const auto obj = ref->Get3D();
			if (obj) {
				now.has3D = true;
				now.worldRotate = FromNi(obj->world.rotate);
				now.worldTranslate = FromNi(obj->world.translate);
				now.localScale = obj->local.scale;
			}
			// Still turned the way the mod left it? Then the builder at most moved it (dragging a
			// module moves its pieces every frame): shift the captured original by the same amount and
			// leave the rotation alone. Only a piece whose orientation was reset is its new original.
			const auto it = std::ranges::find_if(old, [&](const Piece& p) { return p.address == address && p.formID == now.formID; });
			// The reference decides: the builder rebuilds a piece's 3D from its reference, and resets the
			// reference when it resets the piece. So a piece whose reference still holds the angle the mod wrote
			// is still turned, whatever its 3D shows; a 3D that no longer matches was only redrawn (from the
			// reference, or by the builder while something is dragged) and is written again by Solve.
			const bool turned = a_keepOriginals && it != old.end() && it->applied &&
			                    EngineMatrixFromAngle(now.angle).MaxAbsDiff(EngineMatrixFromAngle(it->rotAngle)) < 2e-3f;
			if (turned && it->has3D && (!now.has3D || now.worldRotate.MaxAbsDiff(it->rotWorldRotate) >= 2e-3f)) {
				++a_t.redrawn;
			}
			// A new reference: the builder remade the piece (undo and redo remake the whole ship). Usually it
			// remakes it as it holds it, unturned. But some parts (e.g. those of mods that place their pieces
			// in their own way) come back exactly as the mod left them, turn included; taking that as the
			// original would turn them a second time. A remade piece of the same kind sitting just where, and
			// just how, the mod last put one of this module's pieces is that piece, still turned: it keeps
			// that piece's original.
			auto remade = old.end();
			if (a_keepOriginals && it == old.end()) {
				remade = std::ranges::find_if(old, [&](const Piece& p) {
					return p.applied && !p.claimed && p.baseID && p.baseID == now.baseID &&
					       (now.position - p.rotPosition).Length() < 0.02f &&
					       EngineMatrixFromAngle(now.angle).MaxAbsDiff(EngineMatrixFromAngle(p.rotAngle)) < 2e-3f;
				});
			}
			if (remade != old.end()) {
				remade->claimed = true;
				Piece kept = *remade;
				kept.address = address;
				kept.formID = now.formID;
				kept.claimed = false;
				kept.rotPosition = now.position;
				kept.rotAngle = now.angle;
				if (kept.has3D && now.has3D) {
					// the turn the mod gave the old 3D, carried to the new 3D (ApplyTransform writes original * R^T,
					// so the original is what is there now * R, and R = written^T * original from the old piece)
					kept.worldRotate = now.worldRotate * remade->rotWorldRotate.Transposed() * remade->worldRotate;
					// ApplyTransform keeps the 3D a fixed way off the reference (both get the module's shift); keep
					// the remade 3D's own offset from its reference, which need not match the old one's
					kept.worldTranslate = kept.position + (now.worldTranslate - now.position);
					kept.rotWorldRotate = now.worldRotate;
					kept.rotWorldTranslate = now.worldTranslate;
				} else {
					kept.has3D = now.has3D;
					kept.worldRotate = now.worldRotate;
					kept.worldTranslate = now.worldTranslate;
					kept.rotWorldRotate = now.worldRotate;
					kept.rotWorldTranslate = now.worldTranslate;
				}
				a_t.pieces.push_back(kept);
				++a_t.remadeTurned;
				continue;
			}
			if (turned) {
				Piece kept = *it;
				kept.position = kept.position + (now.position - it->rotPosition);
				kept.rotPosition = now.position;
				if (kept.has3D && now.has3D) {
					kept.worldTranslate = kept.worldTranslate + (now.worldTranslate - it->rotWorldTranslate);
					kept.rotWorldTranslate = now.worldTranslate;
				}
				a_t.pieces.push_back(kept);
			} else {
				// new, or reset by the builder: this is how the builder holds it (unturned, or with the
				// turn it was snapped on with -- undo that to get the original)
				if (a_t.Baked()) {
					const Mat3 back = a_t.bakedR.Transposed();
					now.position = back * (now.position - a_t.bakedT);
					// rotations: the engine matrix (rows of the 3D's rotate) is the transpose of how the
					// part is drawn, so a ship-space turn Q acts on it from the right, as Q^T
					now.angle = AngleFromEngineMatrix(EngineMatrixFromAngle(now.angle) * a_t.bakedR);
					if (now.has3D) {
						now.worldRotate = now.worldRotate * a_t.bakedR;
						now.worldTranslate = back * (now.worldTranslate - a_t.bakedT);
					}
				}
				a_t.pieces.push_back(now);
				++reset;
			}
		}
		// A module rotated in an earlier session: its origin marker (base 0x3B) is never turned by the
		// builder, so whatever turn it has is the mod's. Undo it on the captured state to recover the
		// module's default pose; the panel then shows the rotation and Reset works.
		a_t.inferred = false;
		if (!a_keepOriginals || old.empty()) {
			const auto rootIt = std::ranges::find(a_t.pieces, a_t.ref, &Piece::address);
			if (rootIt != a_t.pieces.end() && rtti::IsA(reinterpret_cast<const void*>(a_t.ref), "TESObjectREFR") &&
				BaseFormID(reinterpret_cast<const RE::TESObjectREFR*>(a_t.ref)) == 0x3B) {
				const Mat3 turn = EngineMatrixFromAngle(rootIt->angle);
				if (turn.MaxAbsDiff(Mat3::Identity()) > 1e-3f) {
					// the root's engine matrix is Q^T for the drawn turn Q the mod made: undo Q
					const Mat3 back = turn;
					const Vec3 pivot = rootIt->position;
					const Vec3 pivot3D = rootIt->has3D ? rootIt->worldTranslate : pivot;
					for (auto& piece : a_t.pieces) {
						piece.applied = true;  // what is there now is what the mod (in that session) wrote
						piece.rotPosition = piece.position;
						piece.rotAngle = piece.angle;
						piece.rotWorldRotate = piece.worldRotate;
						piece.rotWorldTranslate = piece.worldTranslate;
						piece.position = pivot + back * (piece.position - pivot);
						piece.angle = AngleFromEngineMatrix(EngineMatrixFromAngle(piece.angle) * turn.Transposed());
						if (piece.has3D) {
							piece.worldRotate = piece.worldRotate * turn.Transposed();
							piece.worldTranslate = pivot3D + back * (piece.worldTranslate - pivot3D);
						}
					}
					const Vec3 deg = AngleFromEngineMatrix(turn) * kRadToDeg;
					a_t.inferredAngles = { static_cast<int>(std::lround(deg.x)), static_cast<int>(std::lround(deg.y)),
						static_cast<int>(std::lround(deg.z)) };
					a_t.inferred = true;
				}
			}
		}

		// The module turns about its root's original position and axes.
		for (const auto& piece : a_t.pieces) {
			if (piece.address == a_t.ref) {
				a_t.pivot = piece.position;
				a_t.rootAngle = EngineMatrixFromAngle(piece.angle);
				a_t.originalAngle = piece.angle;
			}
		}
		// where the builder holds it now, added to where it has held it before (FindModule)
		const Vec3 held = a_t.bakedR * a_t.pivot + a_t.bakedT;
		if (std::ranges::none_of(a_t.heldAt, [&](const Vec3& p) { return (p - held).Length() < 0.02f; })) {
			a_t.heldAt.push_back(held);
			if (a_t.heldAt.size() > 32) {
				a_t.heldAt.erase(a_t.heldAt.begin());
			}
		}
		if (auto* obj = TargetObject(); obj && &a_t == &_target) {
			a_t.originalLocal = FromNi(obj->local.rotate);
		}
		return reset + (old.size() != a_t.pieces.size() ? 1 : 0);
	}

	// Writes a single turn onto every piece of a module, about its origin, in ship axes or the module's
	// own axes. Both the reference data (what the game saves) and the 3D transform (what is drawn) are
	// written. What was written is remembered per piece, so a later reset by the builder can be spotted.
	// (Solve/ApplyTransform is the general version used for parts in a chain; this one is for a lone part.)
	std::size_t Runtime::ApplyModule(Target& a_t, ApplyMode a_mode)
	{
		// The whole module turns about its origin: ship axes, or the module's own axes.
		Mat3 q = OffsetMatrix(a_t.panel.angles);
		if (a_t.panel.space == Space::kLocal) {
			q = a_t.rootAngle * q * a_t.rootAngle.Transposed();
		}
		const Vec3 pivot = a_t.pivot;
		Vec3       pivot3D = pivot;
		for (const auto& piece : a_t.pieces) {
			if (piece.address == a_t.ref && piece.has3D) {
				pivot3D = piece.worldTranslate;
			}
		}

		std::size_t moved = 0;
		for (auto& piece : a_t.pieces) {
			if (!piece.formID || !IsLiveReference(piece.address, piece.formID)) {
				continue;
			}
			auto* ref = reinterpret_cast<RE::TESObjectREFR*>(piece.address);
			if (a_mode != ApplyMode::kLocal3D) {
				const Vec3 angle = AngleFromEngineMatrix(q * EngineMatrixFromAngle(piece.angle));
				const Vec3 pos = pivot + q * (piece.position - pivot);
				ref->data.angle = RE::NiPoint3{ angle.x, angle.y, angle.z };
				ref->data.location = RE::NiPoint3{ pos.x, pos.y, pos.z };
				if (piece.address == a_t.primary) {
					a_t.primaryNewAngle = angle;
				}
			}
			const auto obj = ref->Get3D();
			if (a_mode != ApplyMode::kRefOnly && piece.has3D && obj) {
				SetWorld(obj.get(), q * piece.worldRotate, pivot3D + q * (piece.worldTranslate - pivot3D));
			}
			// Remember exactly what is there now, to spot a later reset by the builder.
			piece.applied = true;
			piece.rotPosition = FromNi(ref->GetPosition());
			piece.rotAngle = FromNi(ref->GetAngle());
			if (obj) {
				piece.rotWorldRotate = FromNi(obj->world.rotate);
				piece.rotWorldTranslate = FromNi(obj->world.translate);
			}
			++moved;
		}
		a_t.applied = true;
		a_t.appliedAtMs = NowMs();
		return moved;
	}

	// Puts a module into the registry (or updates its entry) and asks for everything to be re-placed.
	void Runtime::RememberRotation(const Target& a_t)
	{
		if (auto* t = RegistryFind(a_t.formID)) {
			const auto uid = t->uid;
			const auto followUid = t->followUid;
			auto       heldAt = t->heldAt;
			*t = a_t;
			if (!t->uid) {
				t->uid = uid ? uid : _nextUid++;
			}
			if (!t->followUid) {
				t->followUid = followUid;
			}
			for (const auto& p : heldAt) {  // keep every place it was held
				if (std::ranges::none_of(t->heldAt, [&](const Vec3& q) { return (q - p).Length() < 0.02f; })) {
					t->heldAt.push_back(p);
				}
			}
		} else {
			_registry.push_back(a_t);
			if (!_registry.back().uid) {
				_registry.back().uid = _nextUid++;
			}
		}
		_solveDirty = true;
	}

	// Every 50 ms: checks each turned module. When the builder has rebuilt or reset it (moved, undone,
	// re-snapped), it is captured again and everything is re-placed by Solve(). A turned module that has
	// vanished keeps its record (it may come back with undo), and is watched for a variant taking its
	// place (AdoptVariants).
	void Runtime::MaintainRotations()
	{
		// often: while anything is dragged the builder writes its own placement over turned parts on every
		// frame (the snap hooks cover the frames in between)
		if (NowMs() - _lastMaintainMs < 50) {
			return;
		}
		_lastMaintainMs = NowMs();
		if (BuilderRebuilding()) {
			_wasRebuilding = true;
			return;  // the ship is being remade: capture once it has settled
		}
		if (_wasRebuilding) {
			// undo, redo (or a reload): once the new parts are collected, the layout's own turns come back
			_wasRebuilding = false;
			_restorePending = true;
			_rebuildEndedMs = NowMs();
		}
		bool changed = _solveDirty;
		for (auto& t : _registry) {
			const int index = FindModule(t);
			if (index < 0) {
				if (t.present) {
					t.present = false;
					REX::INFO("{} is not in the builder now (removed or undone); its rotation is kept", t.label);
					// perhaps swapped for its next variant: watch for a part taking its place
					if (!t.panel.angles.IsZero()) {
						Vec3 rootAt = t.pivot;
						if (const auto it = std::ranges::find(t.pieces, t.ref, &Piece::address); it != t.pieces.end()) {
							rootAt = it->applied ? it->rotPosition : it->position;
						}
						_pendingVariants.push_back({ t.formID, t.label, rootAt, NowMs() + 3000 });
					}
				}
				continue;
			}
			const bool wasAbsent = !t.present;
			t.present = true;
			const auto reset = CaptureModule(t, _candidates[index], true);
			// (remade pieces have new addresses, which the snap patches must learn: re-solve for those too)
			if (reset > 0 || wasAbsent || t.remadeTurned > 0 || t.redrawn > 0) {
				changed = true;
				static std::unordered_map<std::uint32_t, std::uint64_t> lastNote;
				if (!t.panel.angles.IsZero() && (wasAbsent || reset > 1 || NowMs() - lastNote[t.formID] > 2000)) {
					lastNote[t.formID] = NowMs();
					Note(std::format("Kept the rotation of {} after a builder change ({} pieces reset{}{}{})", t.label, reset,
						t.remadeTurned ? std::format(", {} remade still turned", t.remadeTurned) : std::string(),
						t.redrawn ? std::format(", {} redrawn", t.redrawn) : std::string(),
						wasAbsent ? ", module back" : ""));
				}
			}
		}
		AdoptVariants();
		FollowHistory();
		changed = changed || _solveDirty;
		if (changed && !_registry.empty()) {
			Solve();
		}
	}

	// =====================================================================================================
	// Undo and redo: the mod's changes follow the builder's history
	// =====================================================================================================
	//
	// The builder's undo and redo remake the whole ship as it was at that step. They know nothing of what
	// the mod did, so on their own they would leave every turn, shift and turned node as it is now. The mod
	// therefore remembers, for every layout of the ship seen this session (which parts, and where the
	// builder holds them), the turns, shifts and turned nodes the ship had while it looked like that. When
	// undo or redo brings a layout back, its state is put back with it. The latest state seen at a layout
	// is the one kept, so a turn made after the last builder action goes away with an undo of that action
	// and comes back with its redo.

	namespace
	{
		// The same turn, shift and turned nodes (what a player would see as "the same").
		template <class NodeTurns>
		bool SameEdits(const PanelState& a, Vec3 a_off, const NodeTurns& a_nodes, const PanelState& b, Vec3 b_off, const NodeTurns& b_nodes)
		{
			if (!(a.angles == b.angles) || a.space != b.space || a.pivotCentre != b.pivotCentre || a.pivotNode != b.pivotNode ||
				(a_off - b_off).Length() > 1e-5f || a_nodes.size() != b_nodes.size()) {
				return false;
			}
			for (std::size_t i = 0; i < a_nodes.size(); ++i) {
				if (a_nodes[i].node != b_nodes[i].node || a_nodes[i].pieceBase != b_nodes[i].pieceBase || !(a_nodes[i].angles == b_nodes[i].angles)) {
					return false;
				}
			}
			return true;
		}

		template <class States>
		bool SameStates(const States& a, const States& b)
		{
			if (a.size() != b.size()) {
				return false;
			}
			for (std::size_t i = 0; i < a.size(); ++i) {
				if (a[i].key != b[i].key || !SameEdits(a[i].panel, a[i].offset, a[i].nodeTurns, b[i].panel, b[i].offset, b[i].nodeTurns) ||
					std::fabs(a[i].scale - b[i].scale) > 1e-4f) {
					return false;
				}
			}
			return true;
		}
	}

	// A part's identity across the builder remaking it: its blueprint Part ID, or (for a part added since
	// the last Save & Exit, which has none yet) its main model and where the builder holds its root, to 5 cm.
	std::string Runtime::ModuleKeyFor(const Candidate& a_c) const
	{
		std::uint32_t base = 0;
		if (a_c.primary && rtti::IsA(reinterpret_cast<const void*>(a_c.primary), "TESObjectREFR")) {
			base = BaseFormID(reinterpret_cast<const RE::TESObjectREFR*>(a_c.primary));
		}
		if (a_c.hasPartID) {
			return std::format("P{:08X}/{:08X}", a_c.partID, base);
		}
		Vec3 at;
		if (const auto* t = RegistryFind(a_c.formID); t && t->captured) {
			at = t->pivot;  // as the builder holds it (the mod may have moved it)
		} else if (rtti::IsA(reinterpret_cast<const void*>(a_c.address), "TESObjectREFR")) {
			at = FromNi(reinterpret_cast<const RE::TESObjectREFR*>(a_c.address)->GetPosition());
		} else {
			return {};
		}
		const auto q = [](float v) { return static_cast<long>(std::lround(v * 20.0f)); };
		return std::format("B{:08X}@{},{},{}", base, q(at.x), q(at.y), q(at.z));
	}

	// The ship's layout as the builder holds it: every part's identity and the builder's own placement of
	// its root (not the mod's), to 5 cm. Nothing while a part is gone or half made.
	std::optional<std::uint64_t> Runtime::LayoutFingerprint() const
	{
		std::vector<std::string> keys;
		for (const auto& c : _candidates) {
			if (c.isNode) {
				continue;
			}
			if (!IsLiveReference(c.address, c.formID)) {
				return std::nullopt;
			}
			auto key = ModuleKeyFor(c);
			if (key.empty()) {
				return std::nullopt;
			}
			if (c.hasPartID) {  // a Part ID stays through moves: add where the builder holds it
				Vec3 at;
				if (const auto* t = RegistryFind(c.formID); t && t->captured) {
					at = t->pivot;
				} else {
					at = FromNi(reinterpret_cast<const RE::TESObjectREFR*>(c.address)->GetPosition());
				}
				const auto q = [](float v) { return static_cast<long>(std::lround(v * 20.0f)); };
				key += std::format("@{},{},{}", q(at.x), q(at.y), q(at.z));
			}
			keys.push_back(std::move(key));
		}
		if (keys.empty()) {
			return std::nullopt;
		}
		std::ranges::sort(keys);
		std::uint64_t h = 1469598103934665603ull;
		for (const auto& k : keys) {
			for (const char ch : k) {
				h = (h ^ static_cast<unsigned char>(ch)) * 1099511628211ull;
			}
			h = (h ^ 0xFF) * 1099511628211ull;
		}
		return h;
	}

	// The mod's own changes on the ship now: every part with a turn, shift or turned node of its own (parts
	// that only follow a turned part are left out: they follow again by themselves).
	std::vector<Runtime::ModuleState> Runtime::CurrentModState() const
	{
		std::vector<ModuleState> out;
		for (const auto& c : _candidates) {
			if (c.isNode) {
				continue;
			}
			const Target* t = _target.captured && _target.formID == c.formID ? &_target : RegistryFind(c.formID);
			if (!t || !t->present || (t->panel.angles.IsZero() && t->offset.Length() < 1e-4f && t->nodeTurns.empty() && !t->Scaled())) {
				continue;
			}
			out.push_back({ ModuleKeyFor(c), t->panel, t->offset, t->nodeTurns, t->scale });
		}
		std::ranges::sort(out, {}, &ModuleState::key);
		return out;
	}

	// Puts a remembered state back: parts in it get its turn, shift and turned nodes; parts the mod has
	// changed that are not in it go back to none. Solve then places everything.
	void Runtime::RestoreModState(const std::vector<ModuleState>& a_state)
	{
		std::unordered_map<std::string, const ModuleState*> wanted;
		for (const auto& m : a_state) {
			wanted[m.key] = &m;
		}
		std::size_t changed = 0;
		const auto  put = [&](Target& t, const ModuleState* m) {
            const PanelState before = t.panel;
            const Vec3       offset = t.offset;
            const auto       nodes = t.nodeTurns;
            const bool       restricted = t.panel.restricted;
            const float      scale = t.scale;
            if (m) {
                t.panel = m->panel;
                t.panel.restricted = restricted;
                t.offset = m->offset;
                t.nodeTurns = m->nodeTurns;
                t.scale = m->scale;
            } else {
                t.panel.angles = {};
                t.offset = {};
                t.nodeTurns.clear();
                t.scale = 1.0f;
            }
            if (!SameEdits(t.panel, t.offset, t.nodeTurns, before, offset, nodes) || std::fabs(t.scale - scale) > 1e-4f) {
                ++changed;
                t.hingeKnown = false;
            }
		};
		std::unordered_set<std::string> done;
		for (const auto& c : _candidates) {
			if (c.isNode) {
				continue;
			}
			const auto key = ModuleKeyFor(c);
			const auto it = wanted.find(key);
			const ModuleState* m = it == wanted.end() ? nullptr : it->second;
			if (auto* t = RegistryFind(c.formID)) {
				if (!m && !t->followKey.empty() && t->panel.angles.IsZero() && t->offset.Length() < 1e-4f && t->nodeTurns.empty() && !t->Scaled()) {
					continue;  // only following another part: it follows again by itself
				}
				put(*t, m);
				done.insert(key);
				if (_target.captured && _target.formID == t->formID) {
					_target.panel = t->panel;
					_target.offset = t->offset;
					_target.nodeTurns = t->nodeTurns;
					_target.scale = t->scale;
					_target.hingeKnown = false;
				}
			} else if (m) {
				// a part the mod has not touched since the builder remade it: take it on, then give it its state
				Target taken;
				CaptureModule(taken, c, false);
				taken.captured = true;
				put(taken, m);
				RememberRotation(taken);
				done.insert(key);
				if (_target.captured && _target.formID == c.formID) {
					_target = taken;
				}
			}
		}
		_solveDirty = true;
		if (changed) {
			Note(std::format("Undo / redo: {} part{} back to their turns, shifts and nodes at this step", changed, changed == 1 ? "" : "s"));
		}
	}

	// Each maintenance pass: remembers the mod's state under the ship's current layout, or, right after
	// undo / redo (once the remade parts have been collected), puts back the state that layout had.
	void Runtime::FollowHistory()
	{
		constexpr std::size_t kMaxLayouts = 300;
		if (_candidates.empty()) {
			return;
		}
		if (_restorePending) {
			if (_lastPartsMs <= _rebuildEndedMs) {
				return;  // the parts list still names the old references
			}
			const auto fp = LayoutFingerprint();
			if (!fp) {
				return;
			}
			_restorePending = false;
			if (const auto it = _history.find(*fp); it != _history.end()) {
				if (!SameStates(it->second, CurrentModState())) {
					RestoreModState(it->second);
				}
			}
			return;  // remembered from the next pass on
		}
		const auto fp = LayoutFingerprint();
		if (!fp) {
			return;
		}
		auto state = CurrentModState();
		auto [it, fresh] = _history.try_emplace(*fp);
		it->second = std::move(state);
		if (fresh) {
			_historyOrder.push_back(*fp);
			if (_historyOrder.size() > kMaxLayouts) {
				_history.erase(_historyOrder.front());
				_historyOrder.pop_front();
			}
		}
	}

	// "Next variant" (Z) swaps a part for another model in the same place. The new part arrives with the
	// old part's turn already on its origin marker, but the mod does not yet know it is turned, so its
	// nodes and its neighbours' would stop matching. For three seconds after a turned part vanishes, a new
	// part appearing at the same origin is taken on as turned, with the same angles.
	void Runtime::AdoptVariants()
	{
		if (_pendingVariants.empty()) {
			return;
		}
		std::erase_if(_pendingVariants, [&](const PendingVariant& a_p) {
			if (NowMs() > a_p.until) {
				REX::INFO("No variant took the place of {}", a_p.oldLabel);
				return true;
			}
			for (const auto& c : _candidates) {
				if (c.isNode || c.formID == a_p.oldFormID || RegistryFind(c.formID) || !rtti::IsA(reinterpret_cast<const void*>(c.address), "TESObjectREFR")) {
					continue;
				}
				const auto* root = reinterpret_cast<const RE::TESObjectREFR*>(c.address);
				const Vec3  at = FromNi(root->GetPosition());
				if ((at - a_p.rootAt).Length() > 0.05f) {
					continue;
				}
				// in its place: take it on as turned (its root marker carries the turn, as after a reload)
				Target t;
				CaptureModule(t, c, false);
				t.captured = true;
				if (!t.inferred) {
					REX::INFO("{} took the place of {} unturned; nothing to adopt", c.label, a_p.oldLabel);
					return true;
				}
				t.panel = {};
				t.panel.step = _step;
				t.panel.space = Space::kShip;
				t.panel.angles = t.inferredAngles;
				t.applied = true;
				if (auto* primary = rtti::IsA(reinterpret_cast<const void*>(t.primary), "TESObjectREFR") ?
				                        reinterpret_cast<RE::TESObjectREFR*>(t.primary) :
				                        nullptr) {
					t.panel.restricted = IsRestricted(primary);
				}
				FixInferredHinge(t);
				RememberRotation(t);
				Note(std::format("{} swapped for its variant {}: the rotation ({}, {}, {}) carried over", a_p.oldLabel, c.label, t.inferredAngles.x,
					t.inferredAngles.y, t.inferredAngles.z));
				if (_target.formID == c.formID || !_target.ref) {
					_target = t;  // the builder keeps the variant selected
				}
				return true;
			}
			return false;
		});
	}

	// Puts the selected module back exactly as it was captured (debug: used when switching apply modes).
	void Runtime::RestoreTarget()
	{
		if (!_target.applied) {
			return;
		}
		if (_target.isNode) {
			if (auto* obj = TargetObject()) {
				obj->local.rotate = ToNi(_target.originalLocal, obj->local.rotate);
				RE::NiUpdateData update{};
				obj->Update(&update);
			}
			_target.applied = false;
			return;
		}
		for (const auto& piece : _target.pieces) {
			if (!piece.formID || !IsLiveReference(piece.address, piece.formID)) {
				continue;
			}
			auto* ref = reinterpret_cast<RE::TESObjectREFR*>(piece.address);
			ref->data.angle = RE::NiPoint3{ piece.angle.x, piece.angle.y, piece.angle.z };
			ref->data.location = RE::NiPoint3{ piece.position.x, piece.position.y, piece.position.z };
			if (piece.has3D) {
				if (const auto pobj = ref->Get3D()) {
					SetWorld(pobj.get(), piece.worldRotate, piece.worldTranslate);
				}
			}
		}
		_target.applied = false;
	}

	// =====================================================================================================
	// Following the builder's selection and picking parts under the cursor
	// =====================================================================================================

	namespace
	{
		// True for C++ classes that belong to the ship builder (whose fields may hold the selection).
		bool IsBuilderClass(std::string_view a_name)
		{
			for (const auto key : { "SpaceshipEditor", "ModuleMode", "ShipBuilder", "Spaceship3D", "Hangar", "Blueprint" }) {
				if (a_name.find(key) != std::string_view::npos) {
					return true;
				}
			}
			return false;
		}

		// True for values that could be pointers to heap objects (aligned, in user space, not into the exe).
		bool LooksLikeHeap(std::uintptr_t v) noexcept
		{
			return v >= 0x10000 && v <= 0x00007FFFFFFFFFF0ull && (v & 7) == 0 && !rtti::GameImage().Contains(v);
		}
	}

	// The module a piece reference or its 3D object belongs to (0 if none).
	std::uintptr_t Runtime::ModuleFromValue(std::uintptr_t a_value) const
	{
		if (const auto it = _modulePtr.find(a_value); it != _modulePtr.end()) {
			return it->second;
		}
		return 0;
	}

	// Like ModuleFromValue, but also accepts any 3D object inside a part (a mesh, a sub-node): climbs its
	// parents until it reaches one that belongs to a module.
	std::uintptr_t Runtime::ModuleFromAny(std::uint64_t a_value) const
	{
		if (const auto m = ModuleFromValue(a_value)) {
			return m;
		}
		// A mesh or sub-node the builder picked: climb to the module's own node.
		if (!LooksLikeHeap(a_value) || !rtti::IsA(reinterpret_cast<const void*>(a_value), "NiAVObject")) {
			return 0;
		}
		std::uintptr_t node = a_value;
		for (int hops = 0; hops < 12 && node; ++hops) {
			if (const auto m = ModuleFromValue(node)) {
				return m;
			}
			std::uintptr_t parent = 0;
			if (!rtti::SafeReadPtr(reinterpret_cast<std::uintptr_t>(std::addressof(reinterpret_cast<const RE::NiAVObject*>(node)->parent)), parent)) {
				return 0;
			}
			node = parent;
		}
		return 0;
	}

	// The module under the cursor: the cursor's ray is tested against each part model's bounding sphere,
	// and the one the ray enters first wins. (Spheres are coarse; ModulesAt tests the pieces of geometry.)
	std::uintptr_t Runtime::PickModuleAt(Vec2 a_cursor, Vec2 a_display) const
	{
		if (!_camera.valid) {
			return 0;
		}
		const auto& w = _camera.worldToCam;
		Vec3        right{ w[0][0], w[0][1], w[0][2] };
		const float rightLen = right.Length();
		const float depthScale = Vec3{ w[3][0], w[3][1], w[3][2] }.Length();
		if (rightLen < 1e-6f || depthScale < 1e-6f) {
			return 0;
		}
		right = right * (1.0f / rightLen);

		std::uintptr_t best = 0;
		float          bestEntry = 1e30f;
		for (const auto& c : _candidates) {
			for (const auto model : c.models) {
			if (!rtti::IsA(reinterpret_cast<const void*>(model), "TESObjectREFR")) {
				continue;
			}
			const auto obj = reinterpret_cast<RE::TESObjectREFR*>(model)->Get3D();
			if (!obj) {
				continue;
			}
			const Vec3  center = FromNi(obj->worldBound.center);
			const float radius = obj->worldBound.radius;
			if (!(radius > 0.01f)) {
				continue;
			}
			const auto pc = Project(_camera, center, a_display);
			const auto pr = Project(_camera, center + right * radius, a_display);
			if (!pc.visible || !pr.visible) {
				continue;
			}
			const float rpx = (pr.px - pc.px).Length();
			const float d = rpx > 1.0f ? (a_cursor - pc.px).Length() / rpx : 2.0f;
			if (d >= 1.0f) {
				continue;
			}
			// Where the cursor ray enters this module's bounding sphere; the nearest entry wins.
			const float entry = pc.depth / depthScale - radius * std::sqrt(1.0f - d * d);
			if (entry < bestEntry) {
				bestEntry = entry;
				best = c.address;
			}
			}
		}
		return best;
	}

	// Every module under the cursor, nearest first, as (distance where the ray enters it, module).
	// Tested piece by piece of geometry: a model's overall bound also takes in its attachment and marker
	// nodes, which reach well outside what you can see, so it would catch clicks next to the part.
	std::vector<std::pair<float, std::uintptr_t>> Runtime::ModulesAt(Vec2 a_cursor, Vec2 a_display) const
	{
		std::vector<std::pair<float, std::uintptr_t>> out;
		if (!_camera.valid) {
			return out;
		}
		const auto& w = _camera.worldToCam;
		Vec3        right{ w[0][0], w[0][1], w[0][2] };
		const float rightLen = right.Length();
		const float depthScale = Vec3{ w[3][0], w[3][1], w[3][2] }.Length();
		if (rightLen < 1e-6f || depthScale < 1e-6f) {
			return out;
		}
		right = right * (1.0f / rightLen);
		// where the cursor ray enters a sphere (1e30: it misses)
		const auto enter = [&](Vec3 a_center, float a_radius) {
			if (!(a_radius > 0.01f)) {
				return 1e30f;
			}
			const auto pc = Project(_camera, a_center, a_display);
			const auto pr = Project(_camera, a_center + right * a_radius, a_display);
			if (!pc.visible || !pr.visible) {
				return 1e30f;
			}
			const float rpx = (pr.px - pc.px).Length();
			const float d = rpx > 1.0f ? (a_cursor - pc.px).Length() / rpx : 2.0f;
			return d < 1.0f ? pc.depth / depthScale - a_radius * std::sqrt(1.0f - d * d) : 1e30f;
		};
		for (const auto& c : _candidates) {
			float best = 1e30f;
			for (const auto model : c.models) {
				if (!rtti::IsA(reinterpret_cast<const void*>(model), "TESObjectREFR")) {
					continue;
				}
				const auto obj = reinterpret_cast<RE::TESObjectREFR*>(model)->Get3D();
				if (!obj) {
					continue;
				}
				// The model's own bound takes in everything under it (snap and marker nodes far out
				// included): test its pieces of geometry, each with its own tight bound.
				if (enter(FromNi(obj->worldBound.center), obj->worldBound.radius) > 1e29f) {
					continue;
				}
				for (const auto& [centre, radius] : GeometryOf(model, 600)) {
					best = std::min(best, enter(centre, radius));
				}
			}
			if (best < 1e29f) {
				out.emplace_back(best, c.address);
			}
		}
		std::ranges::sort(out);
		return out;
	}

	// A screen point where clicking would hit this module and nothing in front of it, avoiding the screen
	// edges and the given rectangle (the right-click list). The module's largest pieces on screen are tried
	// first; up to 40 points are tested.
	std::optional<Vec2> Runtime::ClickPointFor(const Candidate& a_c, Vec2 a_display, Vec2 a_avoidMin, Vec2 a_avoidMax) const
	{
		if (!_camera.valid || a_display.x < 1.0f) {
			return std::nullopt;
		}
		// its pieces of geometry, biggest on screen first; the first spot where it is the nearest part wins
		struct Spot
		{
			Vec2  at;
			float size;
		};
		std::vector<Spot> spots;
		const auto&       w = _camera.worldToCam;
		Vec3              right{ w[0][0], w[0][1], w[0][2] };
		right = right.Length() > 1e-6f ? right * (1.0f / right.Length()) : Vec3{ 1, 0, 0 };
		const float margin = a_display.y * 0.03f;
		for (const auto model : a_c.models) {
			for (const auto& [centre, radius] : GeometryOf(model, 300)) {
				const auto pc = Project(_camera, centre, a_display);
				const auto pr = Project(_camera, centre + right * radius, a_display);
				if (!pc.visible || !pr.visible) {
					continue;
				}
				const Vec2 p = pc.px;
				if (p.x < margin || p.y < margin || p.x > a_display.x - margin || p.y > a_display.y - margin) {
					continue;
				}
				if (p.x >= a_avoidMin.x && p.y >= a_avoidMin.y && p.x <= a_avoidMax.x && p.y <= a_avoidMax.y) {
					continue;
				}
				spots.push_back({ p, (pr.px - pc.px).Length() });
			}
		}
		std::ranges::sort(spots, std::greater{}, &Spot::size);
		int tested = 0;
		for (const auto& spot : spots) {
			if (++tested > 40) {
				break;
			}
			const auto under = ModulesAt(spot.at, a_display);
			if (!under.empty() && under.front().second == a_c.address) {
				return spot.at;
			}
		}
		return std::nullopt;
	}

	// The bounding spheres (world centre, radius) of a model's visible pieces of geometry: the leaves of
	// its 3D tree whose class is a geometry or triangle shape. Markers, lights and empty nodes are skipped.
	std::vector<std::pair<Vec3, float>> Runtime::GeometryOf(std::uintptr_t a_model, std::size_t a_max) const
	{
		std::vector<std::pair<Vec3, float>> out;
		if (!rtti::IsA(reinterpret_cast<const void*>(a_model), "TESObjectREFR")) {
			return out;
		}
		const auto obj = reinterpret_cast<RE::TESObjectREFR*>(a_model)->Get3D();
		if (!obj) {
			return out;
		}
		std::vector<std::uintptr_t> stack{ reinterpret_cast<std::uintptr_t>(obj.get()) };
		int                         visited = 0;
		while (!stack.empty() && visited < 600 && out.size() < a_max) {
			const auto node = stack.back();
			stack.pop_back();
			++visited;
			const auto kids = SafeChildren(node);
			if (!kids.empty()) {
				stack.insert(stack.end(), kids.begin(), kids.end());
				continue;
			}
			const auto cls = rtti::ClassName(reinterpret_cast<const void*>(node));
			if (cls.find("Geometry") == std::string::npos && cls.find("TriShape") == std::string::npos) {
				continue;  // a marker, light or empty node: nothing you could see
			}
			const auto* leaf = reinterpret_cast<const RE::NiAVObject*>(node);
			if (leaf->worldBound.radius > 0.01f) {
				out.emplace_back(FromNi(leaf->worldBound.center), leaf->worldBound.radius);
			}
		}
		if (out.empty() && obj->worldBound.radius > 0.01f) {
			out.emplace_back(FromNi(obj->worldBound.center), obj->worldBound.radius);  // no geometry found: the model's bound
		}
		return out;
	}

	// Makes a module the selection (a_why is for the log).
	void Runtime::SelectModule(std::uintptr_t a_ref, std::string_view a_why)
	{
		// a new selection ends a group (FollowBuilderSelection sets it again for a group)
		_groupLeader = 0;
		_groupTops.clear();
		_groupMembers.clear();
		_groupSize = 0;
		_selectedModule = a_ref;
		if (_target.ref == a_ref) {
			return;
		}
		for (int i = 0; i < static_cast<int>(_candidates.size()); ++i) {
			if (_candidates[i].address == a_ref) {
				SelectCandidate(i);
				Note(std::format("Following {} ({})", _candidates[i].label, a_why));
				return;
			}
		}
	}

	// Research code kept for diagnostics: judges whether a memory field in the builder's objects is its
	// "selected part" field, by how often it changed to the part that was clicked. Adopting such a field is
	// switched off (kAdoptSelectionField): in testing, the best candidate also followed drags and snap
	// targets, and the controls jumped between parts. Selection uses clicks and the hover field instead.
	bool Runtime::ConsiderSlot(std::uintptr_t a_slot, SlotStat& a_stat)
	{
		if (a_stat.pickChecked || !_lastPickMs) {
			return false;
		}
		const auto gap = a_stat.lastChangeMs > _lastPickMs ? a_stat.lastChangeMs - _lastPickMs : _lastPickMs - a_stat.lastChangeMs;
		if (gap > 1500) {
			return false;  // this field's change and the last click are unrelated
		}
		a_stat.pickChecked = true;
		a_stat.pickMatches += a_stat.lastModule == _lastPick ? 1 : 0;
		if (Settings::Get().diagnostics) REX::INFO("  selection candidate {} -> {:08X}{}{} (click changes {}, matched cursor {}, changes without a click {})",
			a_stat.label, a_stat.moduleFormID,
			a_stat.indirect >= 0 ? std::format(" via +0x{:X}", a_stat.indirect) : "", a_stat.formID ? " (form ID)" : "",
			a_stat.clickChanges, a_stat.pickMatches, a_stat.outsideChanges);
		// Adoption is off: in testing a field that follows drags and snap targets was taken for the
		// selection and the rings jumped between modules. Click picking and the hover field are used.
		constexpr bool kAdoptSelectionField = false;
		if (kAdoptSelectionField && a_stat.outsideChanges == 0 &&
			((a_stat.clickChanges >= 2 && a_stat.pickMatches >= 2) || (a_stat.clickChanges >= 4 && a_stat.pickMatches >= 1))) {
			_selectionSlot = a_slot;
			_selection = a_stat;
			Note(std::format("Builder selection field found: {}{}", a_stat.label,
				a_stat.indirect >= 0 ? std::format(" (via +0x{:X})", a_stat.indirect) : ""));
			SelectModule(a_stat.lastModule, "builder selection");
			return true;
		}
		return false;
	}

	// The builder received a left click. Works out which part was clicked and selects it:
	//   * the part under the cursor is computed from the camera and the parts' geometry (PickModuleAt);
	//   * once found, the builder's own "part under the cursor" field (the hover field) is preferred, since
	//     the builder picks by the exact mesh; it is dropped if it disagrees with the cursor twice running;
	//   * a double-click on empty space deselects.
	// The hover field is learned here: a field in the builder's objects that held the clicked part at
	// four clicks out of four becomes the hover field.
	void Runtime::OnClick(Vec2 a_cursor, Vec2 a_display)
	{
		_lastClickMs = NowMs();
		if (_candidates.empty() || _workCells.empty()) {
			return;
		}
		if (_watch.empty()) {
			BuildWatch();
		}

		const auto readModule = [&](std::uintptr_t a_slot, const SlotStat& a_stat) -> std::uintptr_t {
			std::uint64_t v = 0;
			if (!rtti::SafeCopy(a_slot, &v, sizeof(v))) {
				return 0;
			}
			if (a_stat.partID || a_stat.formID) {
				const auto& map = a_stat.partID ? _modulePart : _moduleID;
				const auto  it = map.find(static_cast<std::uint32_t>(v));
				return it != map.end() ? it->second : 0;
			}
			if (a_stat.indirect >= 0) {
				std::uintptr_t inner = 0;
				return v && rtti::SafeReadPtr(v + a_stat.indirect, inner) ? ModuleFromAny(inner) : 0;
			}
			return ModuleFromAny(v);
		};

		_lastPick = PickModuleAt(a_cursor, a_display);
		_lastPickMs = NowMs();
		// a double-click on empty space drops the selection
		if (!_lastPick) {
			if (_emptyClickMs && NowMs() - _emptyClickMs < 450 && (_target.captured || _target.ref)) {
				Note(std::format("Deselected {} (double-click on empty space)", _target.label));
				_target = {};
				_candidateIndex = -1;
				_emptyClickMs = 0;
				return;
			}
			_emptyClickMs = NowMs();
		} else {
			_emptyClickMs = 0;
		}

		// Learned: the builder's own hover field names the clicked module exactly (mesh picking).
		// It must keep agreeing with what is under the cursor: twice wrong in a row and it is dropped.
		if (_hoverSlot && !_selectionSlot) {
			const auto m = readModule(_hoverSlot, _hover);
			if (m && _lastPick && m != _lastPick) {
				if (++_hoverDisagree >= 2) {
					Note(std::format("Builder hover field {} disagreed with the cursor twice: dropped", _hover.label));
					_badHoverSlots.insert(_hoverSlot);
					_hoverSlot = 0;
					_hover = {};
					_hoverDisagree = 0;
				}
			} else if (m) {
				_hoverDisagree = 0;
			}
			if (_hoverSlot && m) {
				SelectModule(m, "builder hover");
				return;
			}
		}
		if (Settings::Get().diagnostics) REX::INFO("Click at ({:.0f}, {:.0f}): module under cursor {}", a_cursor.x, a_cursor.y,
			_lastPick ? std::format("{:08X}", reinterpret_cast<const RE::TESObjectREFR*>(_lastPick)->GetFormID()) : "none");

		// Fields that changed during this click before the pick was known are judged now.
		for (auto& [slot, st] : _slots) {
			if (!_selectionSlot && !st.pickChecked && NowMs() - st.lastChangeMs < 1500 && ConsiderSlot(slot, st)) {
				break;
			}
		}

		// Hover learning: which field holds the module under the cursor at the moment of a click?
		if (!_hoverSlot && !_selectionSlot && _lastPick) {
			// what the watched blocks hold now (the cursor is still over the clicked part); with diagnostics on,
			// WatchSelection keeps these copies current itself
			if (!Settings::Get().diagnostics) {
				for (auto& b : _watch) {
					b.prev.assign(b.size / 8, 0);
					if (!rtti::SafeCopy(b.address, b.prev.data(), b.size)) {
						b.prev.clear();
					}
				}
			}
			for (const auto& b : _watch) {
				for (std::size_t i = 0; i < b.prev.size(); ++i) {
					const auto v = b.prev[i];
					if (!LooksLikeHeap(v)) {
						continue;
					}
					const auto m = ModuleFromAny(v);
					if (!m) {
						continue;
					}
					const std::uintptr_t slot = b.address + i * 8;
					auto&                st = _slots[slot];
					if (st.label.empty()) {
						st.label = std::format("{}+0x{:X}", b.label, i * 8);
					}
					if (m == _lastPick) {
						++st.hoverMatches;
					} else {
						++st.hoverMisses;
					}
					if (st.hoverMatches >= 4 && st.hoverMisses == 0 && st.indirect < 0 && !st.formID && !st.partID && !_badHoverSlots.contains(slot)) {
						_hoverSlot = slot;
						_hover = st;
						Note(std::format("Builder hover field found: {} ({} matches, {} misses)", st.label, st.hoverMatches,
							st.hoverMisses));
						break;
					}
				}
				if (_hoverSlot) {
					break;
				}
			}
			if (_hoverSlot) {
				if (const auto m = readModule(_hoverSlot, _hover)) {
					SelectModule(m, "builder hover");
					return;
				}
			}
		}

		// Until the builder's own selection or hover field is known, the module under the cursor is selected.
		if (!_selectionSlot && _lastPick) {
			SelectModule(_lastPick, "under the cursor");
		}
	}

	// Research support for OnClick / WatchSelection: lists the memory blocks of the builder menu and the
	// builder objects reachable from it (up to 400 blocks, three levels deep), whose fields are then
	// compared between frames to learn which of them name the part under the cursor or the selection.
	void Runtime::BuildWatch()
	{
		_watch.clear();
		_watchBuiltMs = NowMs();
		auto* ui = RE::UI::GetSingleton();
		if (!ui || _builderMenu.empty()) {
			return;
		}
		const auto           menu = ui->GetMenu(RE::BSFixedString(_builderMenu.c_str()));
		const std::uintptr_t root = reinterpret_cast<std::uintptr_t>(menu.get());
		if (!root) {
			return;
		}

		std::unordered_set<std::uintptr_t> seen{ root };
		struct Item
		{
			std::uintptr_t address;
			std::size_t    size;
			std::string    label;
			int            depth;
		};
		std::deque<Item> queue{ { root, 0x2000, "SpaceshipEditorMenu", 0 } };
		std::vector<std::uint64_t> buf;
		std::size_t                inlineCount = 0;
		while (!queue.empty() && _watch.size() < 400) {
			const Item it = queue.front();
			queue.pop_front();
			_watch.push_back({ it.address, it.size, it.label, {} });
			if (it.depth >= 3) {
				continue;
			}
			buf.assign(it.size / 8, 0);
			std::size_t got = it.size;
			while (got >= 64 && !rtti::SafeCopy(it.address, buf.data(), got)) {
				got /= 2;
			}
			for (std::size_t i = 0; i < got / 8; ++i) {
				const auto v = buf[i];
				// Inline sub-objects of the menu (its state objects may be members, not pointers).
				if (it.depth == 0 && i > 0 && rtti::GameImage().Contains(v)) {
					const auto name = rtti::ClassName(reinterpret_cast<const void*>(it.address + i * 8));
					if (!name.empty() && inlineCount++ < 200) {
						REX::INFO("  menu +0x{:X}: inline {}", i * 8, name);
					}
					continue;
				}
				if (!LooksLikeHeap(v) || seen.contains(v)) {
					continue;
				}
				const auto name = rtti::ClassName(reinterpret_cast<const void*>(v));
				if (!name.empty() && IsBuilderClass(name)) {
					seen.insert(v);
					queue.push_back({ v, 0x600, std::format("{}+0x{:X}->{}", it.label, i * 8, name), it.depth + 1 });
				} else if (name.empty() && it.depth <= 1 && IsBuilderClass(it.label) && rtti::IsReadable(v, 0x400)) {
					// arrays and plain structs owned by a builder object (e.g. a selection list)
					seen.insert(v);
					_watch.push_back({ v, 0x400, std::format("{}+0x{:X}->[raw]", it.label, i * 8), {} });
				}
			}
		}
		REX::INFO("Selection watch: {} blocks", _watch.size());
		for (const auto& b : _watch) {
			if (b.label.find("[raw]") == std::string::npos) {
				REX::INFO("  watch {:X} {}", b.address, b.label);
			}
		}
	}

	// Every 50 ms: compares the watched blocks with last time. A field that changes to a part (as a
	// pointer, a 3D object of the part, its form ID, its Part ID, or one pointer away) shortly after a
	// click is a selection candidate; one that changes with no click is just following the cursor.
	// See ConsiderSlot for how candidates are judged.
	void Runtime::WatchSelection()
	{
		// Learned: read the builder's selection field directly.
		if (_selectionSlot) {
			std::uintptr_t value = 0;
			std::uintptr_t module = 0;
			if (_selection.formID || _selection.partID) {
				std::uint32_t id = 0;
				if (rtti::SafeCopy(_selectionSlot, &id, sizeof(id))) {
					const auto& map = _selection.formID ? _moduleID : _modulePart;
					if (const auto it = map.find(id); it != map.end()) {
						module = it->second;
					}
				}
			} else if (rtti::SafeReadPtr(_selectionSlot, value)) {
				if (_selection.indirect >= 0) {
					std::uintptr_t inner = 0;
					module = value && rtti::SafeReadPtr(value + _selection.indirect, inner) ? ModuleFromAny(inner) : 0;
				} else {
					module = ModuleFromAny(value);
				}
			}
			if (module && module != _selectedModule) {
				SelectModule(module, "builder selection");
			}
			return;
		}

		// The comparisons below only feed the research into the builder's selection field (adopting it is
		// switched off, see ConsiderSlot), so they run only with diagnostics on, and only until the hover
		// field has been learned. The hover learning itself copies the blocks at each click (OnClick).
		if (!Settings::Get().diagnostics || _hoverSlot) {
			return;
		}
		if (_watch.empty() || NowMs() - _lastWatchMs < 50) {
			return;
		}
		_lastWatchMs = NowMs();
		const auto edge = _mouseEdgeMs.load(std::memory_order_acquire);
		const bool afterClick = (edge && NowMs() - edge < 1500) || (_lastClickMs && NowMs() - _lastClickMs < 1500);
		const bool justOpened = NowMs() - _watchBuiltMs < 500;

		std::vector<std::uint64_t> now;
		for (auto& b : _watch) {
			now.assign(b.size / 8, 0);
			if (!rtti::SafeCopy(b.address, now.data(), b.size)) {
				b.prev.clear();
				continue;
			}
			if (!justOpened && b.prev.size() == now.size()) {
				for (std::size_t i = 0; i < now.size(); ++i) {
					if (now[i] == b.prev[i]) {
						continue;
					}
					const std::uintptr_t slot = b.address + i * 8;
					std::uintptr_t       module = ModuleFromAny(now[i]);
					std::ptrdiff_t       indirect = -1;
					bool                 formID = false;
					bool                 partID = false;
					if (!module) {
						// 32-bit form IDs (either half of the qword)
						for (int half = 0; half < 2 && !module; ++half) {
							const auto id = static_cast<std::uint32_t>(now[i] >> (32 * half));
							if (const auto it = _moduleID.find(id); id && it != _moduleID.end()) {
								module = it->second;
								formID = true;
							}
						}
					}
					if (!module && now[i] < 0x10000) {
						// a blueprint Part ID
						if (const auto it = _modulePart.find(static_cast<std::uint32_t>(now[i])); it != _modulePart.end()) {
							module = it->second;
							partID = true;
						}
					}
					if (!module && LooksLikeHeap(now[i])) {
						// one level of indirection: a small object that holds the module
						std::array<std::uintptr_t, 16> inner{};
						if (rtti::SafeCopy(now[i], inner.data(), sizeof(inner))) {
							for (std::size_t k = 0; k < inner.size(); ++k) {
								if (const auto m = ModuleFromAny(inner[k])) {
									module = m;
									indirect = static_cast<std::ptrdiff_t>(k * 8);
									break;
								}
							}
						}
					}
					if (!module) {
						continue;
					}
					auto& st = _slots[slot];
					if (st.label.empty()) {
						st.label = std::format("{}+0x{:X}", b.label, i * 8);
					}
					if (module == st.lastModule) {
						continue;
					}
					st.lastModule = module;
					for (const auto& c : _candidates) {
						if (c.address == module) {
							st.moduleFormID = c.formID;
						}
					}
					if (!afterClick) {
						++st.outsideChanges;  // e.g. the module under the hover cursor: not the selection
						continue;
					}
					st.indirect = indirect;
					st.formID = formID;
					st.partID = partID;
					++st.clickChanges;
					st.lastChangeMs = NowMs();
					st.pickChecked = false;
					// Judge against the module under the cursor once this click's pick is known.
					if (_lastPickMs >= edge && _lastPickMs + 1500 > NowMs() && ConsiderSlot(slot, st)) {
						return;
					}
				}
			}
			b.prev = now;
		}
	}

	// Diagnostics only (research): looks through the builder's objects for its own record of each part --
	// a block holding the part's origin as floats or a pointer to one of its references.
	void Runtime::FindEditorModel()
	{
		auto* ui = RE::UI::GetSingleton();
		if (!ui || _builderMenu.empty() || _candidates.empty()) {
			return;
		}
		const auto menu = ui->GetMenu(RE::BSFixedString(_builderMenu.c_str()));
		if (!menu) {
			return;
		}

		// What the editor's own record of a module must contain: the module's origin (as floats) or
		// a pointer to one of its references.
		struct Key
		{
			Vec3          pos;
			std::uint32_t formID;
			std::string   label;
		};
		std::vector<Key>                                     keys;
		std::unordered_multimap<std::int32_t, std::size_t>   byX;  // x quantised to 1/64
		std::unordered_map<std::uintptr_t, std::string>      pointers;
		for (const auto& c : _candidates) {
			if (!IsLiveReference(c.address, c.formID)) {
				continue;
			}
			const auto* root = reinterpret_cast<const RE::TESObjectREFR*>(c.address);
			const Vec3  pos = FromNi(root->GetPosition());
			if (std::fabs(pos.x) + std::fabs(pos.y) + std::fabs(pos.z) > 0.5f) {
				byX.emplace(static_cast<std::int32_t>(std::lround(pos.x * 64.0f)), keys.size());
				keys.push_back({ pos, c.formID, c.label });
			}
			pointers[c.address] = std::format("root of {}", c.label);
			if (c.primary) {
				pointers[c.primary] = std::format("model of {}", c.label);
			}
		}

		std::vector<std::string>                     posHits;
		std::vector<std::string>                     ptrHits;
		std::map<std::string, int>                   holders;  // class (or parent path) -> hits
		const auto skip = [](const std::string& a_class) {
			return a_class == "TESObjectREFR" || a_class.find("Node") != std::string::npos ||
			       a_class.find("Geometry") != std::string::npos || a_class.starts_with("bhk") ||
			       a_class.starts_with("Scaleform::");
		};
		probe::ScanOptions options;
		options.maxDepth = 5;
		options.bytesPerObject = 0x800;
		options.rawBytes = 0x400;
		options.maxObjects = 40000;
		options.budgetMs = 3000.0;
		options.onBlock = [&](std::uintptr_t a_address, const std::string& a_path, const std::string& a_class,
							  const std::uint64_t* a_data, std::size_t a_count) {
			if (skip(a_class)) {
				return;
			}
			const auto dump = [&](std::size_t a_byte) {
				std::string out;
				const auto* f = reinterpret_cast<const float*>(a_data);
				const std::size_t nf = a_count * 2;
				const std::size_t first = a_byte / 4 >= 8 ? a_byte / 4 - 8 : 0;
				for (std::size_t k = first; k < std::min(nf, a_byte / 4 + 16); ++k) {
					std::uint32_t bits;
					std::memcpy(&bits, f + k, 4);
					out += std::format("{}{}:{:08X}({:.3g}) ", k * 4 == a_byte ? "*" : "", k * 4, bits, f[k]);
				}
				return out;
			};
			const auto where = std::format("{:X} [{}] {}", a_address, a_class.empty() ? "raw" : a_class, a_path);
			// floats: module origins
			const auto*       f = reinterpret_cast<const float*>(a_data);
			const std::size_t nf = a_count * 2;
			for (std::size_t k = 0; k + 2 < nf; ++k) {
				if (!std::isfinite(f[k])) {
					continue;
				}
				const auto range = byX.equal_range(static_cast<std::int32_t>(std::lround(f[k] * 64.0f)));
				for (auto it = range.first; it != range.second; ++it) {
					const auto& key = keys[it->second];
					if (std::fabs(f[k] - key.pos.x) < 1e-3f && std::fabs(f[k + 1] - key.pos.y) < 1e-3f &&
						std::fabs(f[k + 2] - key.pos.z) < 1e-3f) {
						++holders[a_class.empty() ? "raw <- " + a_path.substr(0, a_path.rfind(" -> ")) : a_class];
						if (posHits.size() < 80) {
							posHits.push_back(std::format("origin of {} at +0x{:X} in {} | {}", key.label, k * 4, where, dump(k * 4)));
						}
					}
				}
			}
			// pointers: module references
			for (std::size_t i = 0; i < a_count; ++i) {
				if (const auto it = pointers.find(a_data[i]); it != pointers.end()) {
					++holders[(a_class.empty() ? "raw <- " + a_path.substr(0, a_path.rfind(" -> ")) : a_class) + " (pointer)"];
					if (ptrHits.size() < 80) {
						ptrHits.push_back(std::format("{} at +0x{:X} in {} | {}", it->second, i * 8, where, dump(i * 8)));
					}
				}
			}
		};
		const auto result = probe::ScanFrom(menu.get(), _builderMenu, options);
		REX::INFO("---- Editor model search: {} modules, {} objects in {:.0f} ms{} ----", keys.size(), result.objects.size(),
			result.elapsedMs, result.truncated ? " (truncated)" : "");
		for (const auto& [holder, n] : holders) {
			REX::INFO("  holder {} : {} hits", holder, n);
		}
		for (const auto& h : posHits) {
			REX::INFO("  {}", h);
		}
		for (const auto& h : ptrHits) {
			REX::INFO("  {}", h);
		}
	}

	// =====================================================================================================
	// Diagnostics: writing the snap data (attachment nodes and links) to the log
	// =====================================================================================================
	// These helpers only run with bDiagnostics=1. They were used to work out the layouts that the hinge
	// code below reads; they are kept because they make it quick to check those layouts after a game update.

	namespace
	{
		// What a value points at, for the log: class name, and a form's or node's name ("" if not an object).
		std::string Describe(std::uintptr_t a_value)
		{
			if (a_value < 0x10000 || (a_value & 7) != 0) {
				return {};
			}
			const auto* p = reinterpret_cast<const void*>(a_value);
			const auto  cls = rtti::ClassName(p);
			if (cls.empty()) {
				return {};
			}
			if (rtti::IsA(p, "TESForm")) {
				const auto* form = reinterpret_cast<const RE::TESForm*>(a_value);
				return std::format("{} {}", cls, FormLabel(form));
			}
			if (rtti::IsA(p, "NiAVObject")) {
				return std::format("{} '{}'", cls, NodeName(reinterpret_cast<const RE::NiAVObject*>(a_value)));
			}
			return cls;
		}

		// 16 bytes per line: two qwords (with what they point at) and the same bytes as four floats.
		void LogMemory(std::string_view a_label, std::uintptr_t a_address, std::size_t a_bytes)
		{
			std::vector<std::uint64_t> q((a_bytes + 7) / 8);
			std::size_t                got = q.size() * 8;
			while (got >= 16 && !rtti::SafeCopy(a_address, q.data(), got)) {
				got /= 2;
			}
			if (got < 16) {
				REX::INFO("    {} {:X}: unreadable", a_label, a_address);
				return;
			}
			REX::INFO("    {} {:X} ({} bytes):", a_label, a_address, got);
			for (std::size_t i = 0; i + 1 < got / 8; i += 2) {
				float f[4];
				std::memcpy(f, &q[i], 16);
				const auto d0 = Describe(q[i]);
				const auto d1 = Describe(q[i + 1]);
				REX::INFO("      +{:03X} {:016X} {:016X} | {:9.3f} {:9.3f} {:9.3f} {:9.3f}{}{}", i * 8, q[i], q[i + 1], f[0], f[1], f[2],
					f[3], d0.empty() ? "" : std::format(" | [0] {}", d0), d1.empty() ? "" : std::format(" | [8] {}", d1));
			}
		}

		// Forms that a reference's extra data points at (pack-in source, module form, snap data).
		void CollectForms(std::uintptr_t a_object, std::size_t a_bytes, std::vector<std::uintptr_t>& a_out)
		{
			std::vector<std::uint64_t> q(a_bytes / 8);
			if (!rtti::SafeCopy(a_object, q.data(), q.size() * 8)) {
				return;
			}
			for (const auto v : q) {
				if (v > 0x10000 && (v & 7) == 0 && rtti::IsA(reinterpret_cast<const void*>(v), "TESForm") &&
					std::ranges::find(a_out, v) == a_out.end()) {
					a_out.push_back(v);
				}
			}
		}

		// Components of a form: polymorphic BaseFormComponents found in the form object or in a
		// plain array it points to.
		std::vector<std::uintptr_t> FindComponents(std::uintptr_t a_form)
		{
			std::vector<std::uintptr_t> out;
			std::array<std::uint64_t, 96> q{};
			if (!rtti::SafeCopy(a_form, q.data(), sizeof(q))) {
				return out;
			}
			const auto add = [&](std::uint64_t v) {
				if (v > 0x10000 && (v & 7) == 0 && rtti::IsA(reinterpret_cast<const void*>(v), "BaseFormComponent") &&
					std::ranges::find(out, v) == out.end()) {
					out.push_back(v);
				}
			};
			for (std::size_t i = 1; i < q.size(); ++i) {
				add(q[i]);
				// an array of component pointers
				if (q[i] > 0x10000 && (q[i] & 7) == 0 && rtti::ClassName(reinterpret_cast<const void*>(q[i])).empty()) {
					std::array<std::uint64_t, 48> arr{};
					if (rtti::SafeCopy(q[i], arr.data(), sizeof(arr))) {
						for (const auto v : arr) {
							add(v);
						}
					}
				}
			}
			return out;
		}

		// Diagnostics: a snap template's memory, its node array and node records, and its parent template.
		void LogSnapTemplate(std::uintptr_t a_template, int a_depth)
		{
			if (!a_template || a_depth > 3 || !rtti::IsA(reinterpret_cast<const void*>(a_template), "BGSSnapTemplate")) {
				return;
			}
			const auto* form = reinterpret_cast<const RE::TESForm*>(a_template);
			REX::INFO("  snap template {} (depth {})", FormLabel(form), a_depth);
			LogMemory("template", a_template, 0x128);
			// node array (BSTArray at +0xE8): dump its buffer
			std::uintptr_t data = 0;
			std::uint32_t  sizes[2]{};
			if (rtti::SafeReadPtr(a_template + 0xE8, data) && rtti::SafeCopy(a_template + 0xF0, sizes, sizeof(sizes)) && data) {
				REX::INFO("    node array: data {:X}, u32 at +0xF0 = {}, +0xF4 = {}", data, sizes[0], sizes[1]);
				LogMemory("nodes", data, std::min<std::size_t>(0x40u * std::max(sizes[0], sizes[1]) + 0x40, 0x800));
			}
			// The node map (template+0x98 in 1.16.244): entries hold a node index and a pointer to the
			// node's data (origin, rotation, node type). Dump each node object and one level below it.
			static int templatesDumped = 0;
			if (templatesDumped++ < 8) {
				std::uintptr_t map = 0;
				(void)rtti::SafeReadPtr(a_template + 0x98, map);
				std::array<std::uint64_t, 64> m{};
				std::size_t                   got = sizeof(m);
				while (got >= 64 && !rtti::SafeCopy(map, m.data(), got)) {
					got /= 2;
				}
				int nodes = 0;
				for (std::size_t i = 0; i + 1 < got / 8 && nodes < 16; ++i) {
					const auto v = m[i];
					// node index (small int) followed by a heap pointer
					if (m[i] == 0 || m[i] > 0x400 || m[i + 1] < 0x10000 || (m[i + 1] & 7) || m[i + 1] == map ||
						!rtti::IsReadable(m[i + 1], 0x40)) {
						continue;
					}
					(void)v;
					++nodes;
					LogMemory(std::format("node {} data", m[i]), m[i + 1], 0xC0);
					std::array<std::uint64_t, 24> nd{};
					if (rtti::SafeCopy(m[i + 1], nd.data(), sizeof(nd))) {
						int sub = 0;
						for (const auto w : nd) {
							if (w > 0x10000 && (w & 7) == 0 && w != m[i + 1] && !rtti::GameImage().Contains(w) &&
								rtti::ClassName(reinterpret_cast<const void*>(w)).empty() && rtti::IsReadable(w, 0x40) && sub++ < 3) {
								LogMemory(std::format("node {} ->", m[i]), w, 0x80);
							}
						}
					}
				}
				REX::INFO("    node map {:X}: {} nodes dumped", map, nodes);
			}
			std::uintptr_t parent = 0;
			if (rtti::SafeReadPtr(a_template + 0xF8, parent) && parent) {
				LogSnapTemplate(parent, a_depth + 1);
			}
		}
	}

	// Diagnostics: for up to 40 parts, writes the main model's placement, its snap links, the forms its
	// extra data points at and their snap templates (node positions and rotations) to the log.
	void Runtime::LogSnapData()
	{
		REX::INFO("==== Snap data v2: {} modules ====", _candidates.size());
		// Every reference in the working cells by form ID, and which module it belongs to.
		std::unordered_map<std::uint32_t, std::string> owner;
		for (const auto& c : _candidates) {
			for (const auto piece : c.pieces) {
				if (rtti::IsA(reinterpret_cast<const void*>(piece), "TESObjectREFR")) {
					owner[reinterpret_cast<const RE::TESObjectREFR*>(piece)->GetFormID()] = c.label;
				}
			}
		}
		std::unordered_set<std::uintptr_t> templatesSeen;
		std::unordered_set<std::uintptr_t> formsSeen;
		std::size_t                        n = 0;
		for (const auto& c : _candidates) {
			if (n++ >= 40 || !c.primary || !rtti::IsA(reinterpret_cast<const void*>(c.primary), "TESObjectREFR")) {
				continue;
			}
			const auto* model = reinterpret_cast<const RE::TESObjectREFR*>(c.primary);
			const auto  pos = model->GetPosition();
			const auto  ang = model->GetAngle();
			REX::INFO("-- {} model {:08X} pos ({:.3f}, {:.3f}, {:.3f}) angle deg ({:.1f}, {:.1f}, {:.1f})", c.label, model->GetFormID(), pos.x,
				pos.y, pos.z, ang.x * kRadToDeg, ang.y * kRadToDeg, ang.z * kRadToDeg);

			std::vector<std::uintptr_t> forms;
			if (const auto* base = SafeBase(model)) {
				forms.push_back(reinterpret_cast<std::uintptr_t>(base));
			}
			ForEachExtra(model, [&](std::uintptr_t a_extra) {
				const auto cls = rtti::ClassName(reinterpret_cast<const void*>(a_extra));
				if (cls.find("ackIn") != std::string::npos || cls.find("ackin") != std::string::npos) {
					CollectForms(a_extra + 0x18, 0x68, forms);
				}
				if (cls != "ExtraSnapLinks") {
					return;
				}
				// The link table: find blocks it points to, then entries that name a reference here:
				// { u32 form ID, T* begin, T* end, T* capacity } with the node pairs in [begin, end).
				std::array<std::uint64_t, 12> head{};
				if (!rtti::SafeCopy(a_extra + 0x18, head.data(), sizeof(head))) {
					return;
				}
				for (const auto block : head) {
					if (block < 0x10000 || (block & 7) || !rtti::ClassName(reinterpret_cast<const void*>(block)).empty()) {
						continue;
					}
					std::array<std::uint64_t, 64> t{};
					std::size_t                   got = sizeof(t);
					while (got >= 64 && !rtti::SafeCopy(block, t.data(), got)) {
						got /= 2;
					}
					for (std::size_t k = 0; k + 3 < got / 8; ++k) {
						const auto id = static_cast<std::uint32_t>(t[k]);
						const auto it = owner.find(id);
						if (it == owner.end()) {
							continue;
						}
						const std::uint64_t b = t[k + 1], e = t[k + 2];
						std::string         pairs;
						if (b > 0x10000 && e >= b && e - b <= 0x100) {
							std::vector<std::uint32_t> words((e - b) / 4);
							if (!words.empty() && rtti::SafeCopy(b, words.data(), words.size() * 4)) {
								for (std::size_t w = 0; w < words.size(); ++w) {
									pairs += std::format("{}{:08X}", w ? " " : "", words[w]);
								}
							}
						}
						REX::INFO("   link -> {:08X} ({}) at table+0x{:X}, pairs [{}], extra u32 {:08X}", id, it->second, k * 8, pairs,
							static_cast<std::uint32_t>(t[std::min<std::size_t>(k + 4, got / 8 - 1)]));
					}
				}
			});

			// Snap template: an embedded BGSSnapTemplateComponent (vtable inside the form object).
			for (const auto form : forms) {
				if (!formsSeen.insert(form).second) {
					REX::INFO("   form {} (see above)", FormLabel(reinterpret_cast<const RE::TESForm*>(form)));
					continue;
				}
				std::string hierarchy;
				for (const auto& h : rtti::Hierarchy(reinterpret_cast<const void*>(form))) {
					hierarchy += h + " ";
				}
				REX::INFO("   form {}: {}", FormLabel(reinterpret_cast<const RE::TESForm*>(form)), hierarchy);
				for (std::size_t off = 8; off < 0x400; off += 8) {
					std::uintptr_t vt = 0;
					if (!rtti::SafeReadPtr(form + off, vt) || !rtti::GameImage().Contains(vt)) {
						continue;
					}
					const auto cls = rtti::ClassName(reinterpret_cast<const void*>(form + off));
					if (cls.find("Snap") == std::string::npos && cls.find("Component") == std::string::npos) {
						continue;
					}
					std::uintptr_t a = 0, b = 0;
					(void)rtti::SafeReadPtr(form + off + 8, a);
					(void)rtti::SafeReadPtr(form + off + 16, b);
					REX::INFO("     +0x{:X} {} -> {} / {}", off, cls, Describe(a), Describe(b));
					if (cls == "BGSSnapTemplateComponent" && a && templatesSeen.insert(a).second) {
						LogSnapTemplate(a, 0);
					}
				}
			}
		}
		REX::INFO("==== end of snap data ====");
	}

	// =====================================================================================================
	// Hinges: attachment nodes, links, the tree of parts and the solver
	// =====================================================================================================
	//
	// Every part's base form has a snap template listing its attachment nodes (BGSSnapTemplate: node ID ->
	// position in metres and rotation in degrees, relative to the part's model). Every placed piece has an
	// ExtraSnapLinks record listing, for each neighbour, which of its nodes meets which of theirs. From the
	// links we build a graph of parts, make it a tree rooted at the cockpit, and give each part a hinge:
	// the node that joins it to its parent. Turning a part then pivots it about its hinge, and every part
	// further out in the tree is carried along by the same turn.

	namespace
	{
		// BGSSnapTemplateComponent built into a base form (BGSMovableStatic keeps it at +0x38 in 1.16.244).
		std::uintptr_t SnapTemplateOf(std::uintptr_t a_form)
		{
			for (std::size_t off = 8; off < 0x100; off += 8) {
				std::uintptr_t vt = 0;
				if (!rtti::SafeReadPtr(a_form + off, vt) || !rtti::GameImage().Contains(vt)) {
					continue;
				}
				if (rtti::ClassName(reinterpret_cast<const void*>(a_form + off)) == "BGSSnapTemplateComponent") {
					std::uintptr_t tmpl = 0;
					return rtti::SafeReadPtr(a_form + off + 8, tmpl) && rtti::IsA(reinterpret_cast<const void*>(tmpl), "BGSSnapTemplate") ? tmpl : 0;
				}
			}
			return 0;
		}

		// Reads one node record: position (3 floats, metres), rotation (3 floats, degrees), and at +0x18 a
		// pointer to the node's type (BGSSnapTemplateNode). Rejects anything that is not finite or not sensible.
		bool ReadNodeRecord(std::uintptr_t a_record, Vec3& a_pos, Vec3& a_rot)
		{
			std::uintptr_t type = 0;
			float          f[6]{};
			if (!rtti::SafeReadPtr(a_record + 0x18, type) || !rtti::IsA(reinterpret_cast<const void*>(type), "BGSSnapTemplateNode") ||
				!rtti::SafeCopy(a_record, f, sizeof(f))) {
				return false;
			}
			for (const float v : f) {
				if (!std::isfinite(v) || std::fabs(v) > 1000.0f) {
					return false;
				}
			}
			a_pos = { f[0], f[1], f[2] };
			a_rot = { f[3], f[4], f[5] };
			return true;
		}

		// Reads every node of a snap template. The template's node map holds { node ID, record* } pairs; rather
		// than rely on its exact offset, every plain block the template points at is searched for such pairs,
		// and each record is checked with ReadNodeRecord. A template can inherit from a parent template
		// (+0xF8); the parent's nodes are read too (the child's win).
		void ReadTemplateNodes(std::uintptr_t a_tmpl, int a_depth, std::unordered_map<std::uint32_t, Vec3>& a_pos,
			std::unordered_map<std::uint32_t, Vec3>& a_rot, std::unordered_map<std::uint32_t, std::uintptr_t>& a_rec)
		{
			if (!a_tmpl || a_depth > 3 || !rtti::IsA(reinterpret_cast<const void*>(a_tmpl), "BGSSnapTemplate")) {
				return;
			}
			std::array<std::uint64_t, 37> head{};
			if (!rtti::SafeCopy(a_tmpl, head.data(), sizeof(head))) {
				return;
			}
			for (std::size_t h = 1; h < head.size(); ++h) {
				const auto block = head[h];
				if (block < 0x10000 || (block & 7) || rtti::GameImage().Contains(block) ||
					!rtti::ClassName(reinterpret_cast<const void*>(block)).empty()) {
					continue;
				}
				std::vector<std::uint64_t> m(512);
				std::size_t                got = m.size() * 8;
				while (got >= 64 && !rtti::SafeCopy(block, m.data(), got)) {
					got /= 2;
				}
				for (std::size_t i = 0; i + 1 < got / 8; ++i) {
					if (m[i] == 0 || m[i] > 0x1000 || m[i + 1] < 0x10000 || (m[i + 1] & 7)) {
						continue;
					}
					Vec3 pos, rot;
					const auto id = static_cast<std::uint32_t>(m[i]);
					if (!a_pos.contains(id) && ReadNodeRecord(m[i + 1], pos, rot)) {
						a_pos[id] = pos;
						a_rot[id] = rot;
						a_rec[id] = m[i + 1];
					}
				}
			}
			std::uintptr_t parent = 0;
			if (rtti::SafeReadPtr(a_tmpl + 0xF8, parent) && parent) {
				ReadTemplateNodes(parent, a_depth + 1, a_pos, a_rot, a_rec);
			}
		}

		// One snap link: my node meets their node on a reference of another part.
		struct LinkEntry
		{
			std::uint32_t other;  // form ID of a reference in the other module
			std::uint32_t mine;   // my node
			std::uint32_t theirs; // their node
		};

		// Reads a piece's ExtraSnapLinks: tables of { u32 other reference's form ID, pairs* begin, pairs* end,
		// ... } where each pair is { my node ID, their node ID }. Only links to references of known parts
		// (a_owner) are kept, one per (neighbour, my node).
		std::vector<LinkEntry> ReadLinks(const RE::TESObjectREFR* a_model, const std::unordered_map<std::uint32_t, std::uint32_t>& a_owner)
		{
			std::vector<LinkEntry> out;
			ForEachExtra(a_model, [&](std::uintptr_t a_extra) {
				if (rtti::ClassName(reinterpret_cast<const void*>(a_extra)) != "ExtraSnapLinks") {
					return;
				}
				std::array<std::uint64_t, 12> head{};
				if (!rtti::SafeCopy(a_extra + 0x18, head.data(), sizeof(head))) {
					return;
				}
				for (const auto block : head) {
					if (block < 0x10000 || (block & 7) || !rtti::ClassName(reinterpret_cast<const void*>(block)).empty()) {
						continue;
					}
					std::array<std::uint64_t, 256> t;  // 2 KB on the stack, not a fresh allocation per block
					std::size_t                    got = t.size() * 8;
					while (got >= 64 && !rtti::SafeCopy(block, t.data(), got)) {
						got /= 2;
					}
					for (std::size_t k = 0; k + 2 < got / 8; ++k) {
						const auto id = static_cast<std::uint32_t>(t[k]);
						if (!a_owner.contains(id)) {
							continue;
						}
						const std::uint64_t b = t[k + 1], e = t[k + 2];
						if (b < 0x10000 || e < b + 8 || e - b > 0x100) {
							continue;
						}
						std::uint32_t pair[2]{};
						if (rtti::SafeCopy(b, pair, sizeof(pair)) &&
							std::ranges::none_of(out, [&](const LinkEntry& l) { return l.other == id && l.mine == pair[0]; })) {
							out.push_back({ id, pair[0], pair[1] });
						}
					}
				}
			});
			return out;
		}

		// Lower-case copy of a string (ASCII).
		std::string LowerCopy(std::string_view a_s)
		{
			std::string out(a_s);
			std::ranges::transform(out, out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
			return out;
		}
	}

	// Where a piece is: its reference, or for a piece the mod has turned and the builder has just put
	// back to its own placement (it does so while anything is dragged), where the mod has it.
	std::pair<Vec3, Mat3> PiecePlacement(const RE::TESObjectREFR* a_ref)
	{
		if (const auto live = snap::LivePose(reinterpret_cast<std::uintptr_t>(a_ref))) {
			return { live->position, live->r.Transposed() };
		}
		return { FromNi(a_ref->GetPosition()), DrawnMatrix(FromNi(a_ref->GetAngle())) };
	}

	// Where a node sits on its piece, asked of the game itself: the same function the builder's snap code
	// calls (Starfield.exe+0xA36480 on 1.16.244: (snap template, node ID) -> pointer to the node's
	std::optional<Vec3> GameNodePosition(std::uintptr_t a_ref, std::uint32_t a_node)
	{
		static const auto fn = []() -> const float* (*)(const void*, std::uint32_t) {
			static constexpr std::uint8_t expect[] = { 0x89, 0x54, 0x24, 0x10, 0x53, 0x55, 0x57 };
			return std::memcmp(reinterpret_cast<const void*>(game::At(0xA36480)), expect, sizeof(expect)) == 0 ?
			           reinterpret_cast<const float* (*)(const void*, std::uint32_t)>(game::At(0xA36480)) :
			           nullptr;
		}();
		if (!fn || !rtti::IsA(reinterpret_cast<const void*>(a_ref), "TESObjectREFR")) {
			return std::nullopt;
		}
		const auto* base = SafeBase(reinterpret_cast<const RE::TESObjectREFR*>(a_ref));
		const auto  tmpl = base ? SnapTemplateOf(reinterpret_cast<std::uintptr_t>(base)) : 0;
		if (!tmpl) {
			return std::nullopt;
		}
		const float* p = fn(reinterpret_cast<const void*>(tmpl), a_node);
		if (!p || !rtti::IsReadable(reinterpret_cast<std::uintptr_t>(p), 24)) {
			return std::nullopt;
		}
		return Vec3{ p[0], p[1], p[2] };
	}

	// The way the node faces on its piece, from the same record (its rotation, degrees, follows the
	// position): what the snap rule uses.
	std::optional<Vec3> GameNodeFacing(std::uintptr_t a_ref, std::uint32_t a_node)
	{
		static const auto fn = []() -> const float* (*)(const void*, std::uint32_t) {
			static constexpr std::uint8_t expect[] = { 0x89, 0x54, 0x24, 0x10, 0x53, 0x55, 0x57 };
			return std::memcmp(reinterpret_cast<const void*>(game::At(0xA36480)), expect, sizeof(expect)) == 0 ?
			           reinterpret_cast<const float* (*)(const void*, std::uint32_t)>(game::At(0xA36480)) :
			           nullptr;
		}();
		if (!fn || !rtti::IsA(reinterpret_cast<const void*>(a_ref), "TESObjectREFR")) {
			return std::nullopt;
		}
		const auto* base = SafeBase(reinterpret_cast<const RE::TESObjectREFR*>(a_ref));
		const auto  tmpl = base ? SnapTemplateOf(reinterpret_cast<std::uintptr_t>(base)) : 0;
		if (!tmpl) {
			return std::nullopt;
		}
		const float* p = fn(reinterpret_cast<const void*>(tmpl), a_node);
		if (!p || !rtti::IsReadable(reinterpret_cast<std::uintptr_t>(p), 24)) {
			return std::nullopt;
		}
		return snap::NodeFacing({ p[3], p[4], p[5] });
	}

	// The node's type form (BGSSnapTemplateNode) as the builder's type check gets it: Starfield.exe+0xA36410
	std::uintptr_t GameNodeForm(std::uintptr_t a_ref, std::uint32_t a_node)
	{
		static const auto fn = []() -> void* (*)(const void*, std::uint32_t) {
			static constexpr std::uint8_t expect[] = { 0x48, 0x89, 0x5C, 0x24, 0x18, 0x89, 0x54, 0x24, 0x10, 0x56 };
			return std::memcmp(reinterpret_cast<const void*>(game::At(0xA36410)), expect, sizeof(expect)) == 0 ?
			           reinterpret_cast<void* (*)(const void*, std::uint32_t)>(game::At(0xA36410)) :
			           nullptr;
		}();
		if (!fn || !rtti::IsA(reinterpret_cast<const void*>(a_ref), "TESObjectREFR")) {
			return 0;
		}
		const auto* base = SafeBase(reinterpret_cast<const RE::TESObjectREFR*>(a_ref));
		const auto  tmpl = base ? SnapTemplateOf(reinterpret_cast<std::uintptr_t>(base)) : 0;
		return tmpl ? reinterpret_cast<std::uintptr_t>(fn(reinterpret_cast<const void*>(tmpl), a_node)) : 0;
	}

	// Every attachment node of a piece's model, read from its snap template (cached per template).
	const std::unordered_map<std::uint32_t, Runtime::SnapNode>& Runtime::NodesOf(std::uintptr_t a_modelRef)
	{
		static const std::unordered_map<std::uint32_t, SnapNode> none;
		if (!rtti::IsA(reinterpret_cast<const void*>(a_modelRef), "TESObjectREFR")) {
			return none;
		}
		const auto* base = SafeBase(reinterpret_cast<const RE::TESObjectREFR*>(a_modelRef));
		const auto  tmpl = base ? SnapTemplateOf(reinterpret_cast<std::uintptr_t>(base)) : 0;
		if (!tmpl) {
			return none;
		}
		if (const auto it = _templateNodes.find(tmpl); it != _templateNodes.end()) {
			return it->second;
		}
		std::unordered_map<std::uint32_t, Vec3>           pos, rot;
		std::unordered_map<std::uint32_t, std::uintptr_t> rec;
		ReadTemplateNodes(tmpl, 0, pos, rot, rec);
		auto& nodes = _templateNodes[tmpl];
		for (const auto& [id, p] : pos) {
			nodes[id] = { p, rot[id], rec[id] };
		}
		return nodes;
	}

	// A name for a module that survives the builder rebuilding the ship: its blueprint part ID, or
	// for a part added this session its model and where the builder put it.
	std::string Runtime::ModuleKey(std::uint32_t a_rootFormID) const
	{
		for (const auto& c : _candidates) {
			if (c.formID != a_rootFormID) {
				continue;
			}
			if (c.hasPartID) {
				return std::format("P{}", c.partID);
			}
			if (!IsLiveReference(c.address, c.formID) || !rtti::IsA(reinterpret_cast<const void*>(c.primary), "TESObjectREFR")) {
				return {};
			}
			// position from the registry's original if the mod has moved it
			Vec3 pos = FromNi(reinterpret_cast<const RE::TESObjectREFR*>(c.address)->GetPosition());
			if (const auto* t = RegistryFind(a_rootFormID)) {
				pos = t->pivot;
			}
			return std::format("B{:08X}@{:.1f},{:.1f},{:.1f}", BaseFormID(reinterpret_cast<const RE::TESObjectREFR*>(c.primary)), pos.x, pos.y, pos.z);
		}
		return {};
	}

	// Builds the tree of parts from the snap links (once a second, only when the links changed):
	//   1. Read every piece's links and note which part each reference belongs to.
	//   2. Drop stale links: the builder reuses reference handles, so a piece can keep a link to a part that
	//      is long gone and whose handle now names a new part somewhere else. A link counts only if its two
	//      nodes really are within 0.5 m of each other.
	//   3. Choose the root: the part most like a cockpit (by name), ties broken by number of connections.
	//   4. Breadth-first from the root: each part's parent is the neighbour it was reached from, and its
	//      hinge is the node of the joint between them (its own node preferred, else the parent's).
	//   5. Parts still without a hinge use any joint with a readable node, so a turn never swings a part off
	//      the neighbour holding it (the builder would pull it back).
	void Runtime::BuildSnapGraph()
	{
		// Reading every piece's links is most of this pass's cost, and nearly always finds nothing new.
		// Links only change when a part is placed, moved or removed: the parts (signature), the nodes in
		// use (the builder's part table) and the snap patch's count of snap searches and moves. When none
		// changed since a read that was itself made after things went quiet, the read is skipped (still
		// done every 10 s to be safe; always without the snap patch).
		std::uint64_t quiet = _partsSignature ^ (std::uint64_t(_candidates.size()) << 52);
		for (const auto& [piece, nodes] : _activeNodes) {
			std::uint64_t h = piece;
			for (const auto n : nodes) {
				h += (std::uint64_t(n) + 1) * 0x9E3779B97F4A7C15ull;  // order-free
			}
			quiet ^= h * 1099511628211ull;
		}
		const std::uint64_t activity = snap::Installed() ? snap::Activity() : 0;
		const bool          same = snap::Installed() && quiet == _graphQuietSig && activity == _graphActivity;
		if (same && _graphSettled && !_graph.empty() && NowMs() - _graphReadMs < 10000) {
			return;
		}
		_graphSettled = same;  // this read is made with nothing moving since the last one
		_graphQuietSig = quiet;
		_graphActivity = activity;
		_graphReadMs = NowMs();

		// which module every reference belongs to (links name a reference in the other module)
		std::unordered_map<std::uint32_t, std::uint32_t>  owner;
		std::unordered_map<std::uint32_t, std::uintptr_t> address;
		for (const auto& c : _candidates) {
			for (const auto piece : c.pieces) {
				if (rtti::IsA(reinterpret_cast<const void*>(piece), "TESObjectREFR")) {
					const auto id = reinterpret_cast<const RE::TESObjectREFR*>(piece)->GetFormID();
					owner[id] = c.formID;
					address[id] = piece;
				}
			}
		}

		// Every link of every piece (plugs and frames carry links as well as the main model).
		struct Link
		{
			std::uint32_t from;       // module
			std::uint32_t fromPiece;  // piece form ID
			std::uint32_t to;         // other module
			std::uint32_t toPiece;
			std::uint32_t mine;
			std::uint32_t theirs;
		};
		std::vector<Link>   links;
		std::uint64_t       signature = _candidates.size();
		for (const auto& c : _candidates) {
			for (const auto piece : c.pieces) {
				if (!rtti::IsA(reinterpret_cast<const void*>(piece), "TESObjectREFR")) {
					continue;
				}
				const auto* ref = reinterpret_cast<const RE::TESObjectREFR*>(piece);
				for (const auto& l : ReadLinks(ref, owner)) {
					const auto other = owner.at(l.other);
					if (other == c.formID) {
						continue;
					}
					links.push_back({ c.formID, ref->GetFormID(), other, l.other, l.mine, l.theirs });
					signature = (signature * 1099511628211ull) ^ (std::uint64_t(c.formID) << 32 | other) ^ (std::uint64_t(l.mine) << 16 | l.theirs);
				}
			}
		}
		if (signature == _graphSignature && !_graph.empty()) {
			return;  // nothing changed
		}
		_graphSignature = signature;

		_rawLinks.clear();
		for (const auto& l : links) {
			_rawLinks.push_back({ l.from, l.fromPiece, l.to, l.toPiece, l.mine, l.theirs });
		}
		// A link only counts if its two nodes actually meet. The builder reuses reference handles, so a
		// piece can keep a link to a part long gone that now names a new part somewhere else entirely.
		std::size_t stale = 0;
		{
			const auto nodeAt = [&](std::uint32_t a_module, std::uint32_t a_piece, std::uint32_t a_node) -> std::optional<Vec3> {
				const auto at = address.find(a_piece);
				if (at == address.end() || !rtti::IsA(reinterpret_cast<const void*>(at->second), "TESObjectREFR")) {
					return std::nullopt;
				}
				const auto local = GameNodePosition(at->second, a_node);
				if (!local) {
					return std::nullopt;
				}
				const auto* ref = reinterpret_cast<const RE::TESObjectREFR*>(at->second);
				auto [pos, rot] = PiecePlacement(ref);
				if (const auto* t = RegistryFind(a_module)) {
					pos = pos - t->offset;  // a shifted model's nodes stay where they were
				}
				return pos + rot * *local;
			};
			std::erase_if(links, [&](const Link& l) {
				const auto a = nodeAt(l.from, l.fromPiece, l.mine);
				const auto b = nodeAt(l.to, l.toPiece, l.theirs);
				if (a && b && (*a - *b).Length() > 0.5f) {
					++stale;
					return true;
				}
				return false;
			});
		}

		_nodeLinks.clear();
		for (const auto& l : links) {
			_nodeLinks.push_back({ l.from, l.fromPiece, l.to, l.toPiece, l.mine, l.theirs });
		}
		std::unordered_map<std::uint32_t, std::vector<std::uint32_t>> adj;
		for (const auto& l : links) {
			auto& a = adj[l.from];
			if (std::ranges::find(a, l.to) == a.end()) {
				a.push_back(l.to);
			}
			auto& b = adj[l.to];
			if (std::ranges::find(b, l.from) == b.end()) {
				b.push_back(l.from);
			}
		}

		_graph.clear();
		_graphRoot = 0;
		for (const auto& c : _candidates) {
			auto& g = _graph[c.formID];
			g.links = adj[c.formID].size();
			// Cockpit: pieces whose form editor ID or model name say so (scored once per module).
			auto score = _cockpitScore.find(c.formID);
			if (score == _cockpitScore.end()) {
				int n = 0;
				for (const auto piece : c.pieces) {
					if (!rtti::IsA(reinterpret_cast<const void*>(piece), "TESObjectREFR")) {
						continue;
					}
					auto* ref = reinterpret_cast<RE::TESObjectREFR*>(piece);
					auto  name = SafeEditorID(SafeBase(ref));
					if (const auto obj = ref->Get3D()) {
						name += " " + NodeName(obj.get());
					}
					n += Lower(name).find("cockpit") != std::string::npos ? 1 : 0;
				}
				score = _cockpitScore.emplace(c.formID, n).first;
			}
			g.cockpit = score->second;
		}

		// Root: the module most like a cockpit; ties and other groups by connections.
		std::vector<std::uint32_t> order;
		for (const auto& c : _candidates) {
			order.push_back(c.formID);
		}
		std::ranges::stable_sort(order, [&](std::uint32_t a, std::uint32_t b) {
			const auto& ga = _graph[a];
			const auto& gb = _graph[b];
			if (ga.cockpit != gb.cockpit) {
				return ga.cockpit > gb.cockpit;
			}
			return ga.links > gb.links;
		});

		// The hinge of a child: the node joining it to its parent. Both sides of a joint sit on the
		// same point, so either side's node will do; the child's own node is preferred.
		const auto hingeFor = [&](std::uint32_t a_child, std::uint32_t a_parent, GraphNode& a_g) {
			struct Try
			{
				std::uint32_t module;
				std::uint32_t piece;
				std::uint32_t node;
				const char*   how;
			};
			std::vector<Try> tries;
			for (const auto& l : links) {
				if (l.from == a_child && l.to == a_parent) {
					tries.push_back({ a_child, l.fromPiece, l.mine, "own node" });
				}
			}
			for (const auto& l : links) {
				if (l.from == a_parent && l.to == a_child) {
					tries.push_back({ a_parent, l.fromPiece, l.mine, "parent node" });
				}
			}
			for (const auto& l : links) {
				if (l.from == a_child && l.to == a_parent) {
					tries.push_back({ a_child, l.fromPiece, l.theirs, "own node (pair reversed)" });
				}
				if (l.from == a_parent && l.to == a_child) {
					tries.push_back({ a_parent, l.fromPiece, l.theirs, "parent node (pair reversed)" });
				}
			}
			for (const auto& t : tries) {
				const auto at = address.find(t.piece);
				if (at == address.end()) {
					continue;
				}
				// the game's own lookup first (the template scan can pair an ID with the wrong record)
				std::optional<Vec3> local = GameNodePosition(at->second, t.node);
				const auto&         nodes = NodesOf(at->second);
				if (!local) {
					if (const auto it = nodes.find(t.node); it != nodes.end()) {
						local = it->second.position;
					}
				}
				if (local) {
					a_g.hasHinge = true;
					a_g.myNode = t.node;
					a_g.hingeModule = t.module;
					a_g.hingePiece = t.piece;
					a_g.hingePieceAddr = at->second;
					a_g.hingeLocal = *local;
					a_g.hingeHow = t.how;
					return;
				}
			}
			a_g.hingeHow = tries.empty() ? "no link" : "node not in template";
		};

		std::unordered_set<std::uint32_t> seen;
		std::size_t                       hinges = 0;
		for (const auto start : order) {
			if (seen.contains(start)) {
				continue;
			}
			if (!_graphRoot) {
				_graphRoot = start;
			}
			std::deque<std::uint32_t> queue{ start };
			seen.insert(start);
			while (!queue.empty()) {
				const auto cur = queue.front();
				queue.pop_front();
				for (const auto next : adj[cur]) {
					if (seen.contains(next)) {
						continue;
					}
					seen.insert(next);
					queue.push_back(next);
					auto& child = _graph[next];
					child.parent = cur;
					_graph[cur].children.push_back(next);
					hingeFor(next, cur, child);
					hinges += child.hasHinge ? 1 : 0;
				}
			}
		}
		_adj = adj;
		// Modules still without a hinge (the root, or a joint whose node is not in the template that
		// way round): any connection with a readable node will do, so a turn never swings the part
		// off the neighbour it is attached to (the builder would pull it back).
		for (auto& [id, g] : _graph) {
			if (g.hasHinge) {
				continue;
			}
			for (const auto n : adj[id]) {
				GraphNode probe;
				hingeFor(id, n, probe);
				if (probe.hasHinge) {
					g.hasHinge = true;
					g.myNode = probe.myNode;
					g.hingeModule = probe.hingeModule;
					g.hingePiece = probe.hingePiece;
					g.hingePieceAddr = probe.hingePieceAddr;
					g.hingeLocal = probe.hingeLocal;
					g.hingeHow = "fallback joint";
					++hinges;
					break;
				}
			}
		}
		_usedNodes.clear();
		for (const auto& c : _candidates) {
			if (!rtti::IsA(reinterpret_cast<const void*>(c.primary), "TESObjectREFR")) {
				continue;
			}
			const auto primaryID = reinterpret_cast<const RE::TESObjectREFR*>(c.primary)->GetFormID();
			for (const auto& l : links) {
				if (l.from == c.formID && l.fromPiece == primaryID) {
					_usedNodes[c.formID].insert(l.mine);
				}
			}
		}

		// Measurement: links touching a turned module -- do the two nodes really meet?
		{
			int shown = 0;
			for (const auto& l : links) {
				const auto* tf = RegistryFind(l.from);
				const auto* tt = RegistryFind(l.to);
				const bool  turned = (tf && !tf->panel.angles.IsZero()) || (tt && !tt->panel.angles.IsZero());
				if (!turned || shown >= 12) {
					continue;
				}
				const auto af = address.find(l.fromPiece);
				const auto at = address.find(l.toPiece);
				if (af == address.end() || at == address.end()) {
					continue;
				}
				const auto& nf = NodesOf(af->second);
				const auto& nt = NodesOf(at->second);
				const auto  itf = nf.find(l.mine);
				const auto  itt = nt.find(l.theirs);
				if (itf == nf.end() || itt == nt.end()) {
					continue;
				}
				const auto* rf = reinterpret_cast<const RE::TESObjectREFR*>(af->second);
				const auto* rt = reinterpret_cast<const RE::TESObjectREFR*>(at->second);
				const Vec3  wf = FromNi(rf->GetPosition()) + DrawnMatrix(FromNi(rf->GetAngle())) * itf->second.position;
				const Vec3  wt = FromNi(rt->GetPosition()) + DrawnMatrix(FromNi(rt->GetAngle())) * itt->second.position;
				++shown;
				REX::INFO("  link at a turned module: {:08X} node {} at ({:.3f} {:.3f} {:.3f}) <-> {:08X} node {} at ({:.3f} {:.3f} {:.3f}): gap {:.3f}",
					l.fromPiece, l.mine, wf.x, wf.y, wf.z, l.toPiece, l.theirs, wt.x, wt.y, wt.z, (wt - wf).Length());
			}
		}

		const auto labelOf = [&](std::uint32_t id) -> std::string {
			for (const auto& c : _candidates) {
				if (c.formID == id) {
					return c.label;
				}
			}
			return "none";
		};
		REX::INFO("Snap graph: {} modules, {} links ({} stale links ignored), root {} (cockpit score {}), {} of {} joints with a hinge node", _graph.size(),
			links.size(), stale, labelOf(_graphRoot), _graphRoot ? _graph[_graphRoot].cockpit : 0, hinges,
			_graph.empty() ? 0 : _graph.size() - 1);
		if (!_graphReported || Settings::Get().diagnostics) {
			_graphReported = true;
			for (const auto& c : _candidates) {
				const auto& g = _graph[c.formID];
				std::size_t linkPieces = 0;
				std::unordered_set<std::uint32_t> pieces;
				for (const auto& l : links) {
					if (l.from == c.formID) {
						pieces.insert(l.fromPiece);
					}
				}
				linkPieces = pieces.size();
				REX::INFO("  {} | {} pieces, {} links on {} pieces, template nodes {}, cockpit {} | parent {} | hinge {}{}",
					c.label, c.pieces.size(), g.links, linkPieces, NodesOf(c.primary).size(), g.cockpit,
					g.parent ? labelOf(g.parent) : std::string("(root)"), g.hasHinge ? std::format("node {} ", g.myNode) : std::string(),
					g.parent ? g.hingeHow : "");
			}
		}
		_solveDirty = true;
	}

	// The registry entry (turned or shifted module) with this root form ID, or nullptr.
	Runtime::Target* Runtime::RegistryFind(std::uint32_t a_rootFormID)
	{
		for (auto& t : _registry) {
			if (t.formID == a_rootFormID) {
				return &t;
			}
		}
		return nullptr;
	}

	const Runtime::Target* Runtime::RegistryFind(std::uint32_t a_rootFormID) const
	{
		for (const auto& t : _registry) {
			if (t.formID == a_rootFormID) {
				return &t;
			}
		}
		return nullptr;
	}

	// What the per-save store records about a part as it is now: its identity (Part ID or model), where its
	std::optional<cosave::ModuleRec> Runtime::LiveModule(const Candidate& a_c) const
	{
		if (a_c.isNode || !a_c.primary || !IsLiveReference(a_c.address, a_c.formID) ||
			!rtti::IsA(reinterpret_cast<const void*>(a_c.primary), "TESObjectREFR")) {
			return std::nullopt;
		}
		const auto*       root = reinterpret_cast<const RE::TESObjectREFR*>(a_c.address);
		cosave::ModuleRec m;
		m.hasPart = a_c.hasPartID;
		m.part = a_c.partID;
		m.base = BaseFormID(reinterpret_cast<const RE::TESObjectREFR*>(a_c.primary));
		m.pos = FromNi(root->GetPosition());
		m.angle = FromNi(root->GetAngle());
		if (const auto* t = RegistryFind(a_c.formID); t && t->present) {
			m.offset = t->offset;
			m.scale = t->scale;
			for (const auto& n : t->nodeTurns) {
				cosave::NodeRec r{ n.pieceBase, n.pieceLocal, n.node, n.angles };
				if (!n.hasLocal) {
					const auto p = std::ranges::find(t->pieces, n.piece, &Piece::formID);
					const auto local = p != t->pieces.end() ? PieceLocal(a_c.address, a_c.formID, p->address, p->formID) : std::nullopt;
					if (!local) {
						continue;
					}
					r.pieceLocal = *local;
				}
				if (r.pieceBase) {
					m.nodes.push_back(r);
				}
			}
		}
		return m;
	}

	// =====================================================================================================
	// The per-save store: what the game cannot keep (shifts, turned nodes)
	// =====================================================================================================
	//
	// The game saves each part's position and angle, so turns survive on their own. Two things do not:
	//   * a shift moves the part's model but must leave its attachment nodes where they were -- the game
	//     only saves the moved position, so on reload the nodes would move too;
	//   * a turned node exists only in the mod.
	// These are kept in a small file next to each save (see game/CoSave.h). Each ship has two recorded
	// states: as the builder last opened it, and as it was left. Leaving without saving restores the ship
	// as opened, so whichever state matches the parts the game brings back is the one used.

	// Works out which ship is in the builder (its BGSSpaceship base form, or failing that, the recorded ship
	void Runtime::ResolveShip()
	{
		_shipResolved = true;
		_shipBase = 0;
		_shipRef = 0;
		for (const auto cell : _workCells) {
			for (const auto ref : CellReferences(cell)) {
				const auto* base = SafeBase(reinterpret_cast<const RE::TESObjectREFR*>(ref));
				if (base && rtti::IsA(base, "BGSSpaceship")) {
					_shipBase = base->GetFormID();
					_shipRef = reinterpret_cast<const RE::TESObjectREFR*>(ref)->GetFormID();
					break;
				}
			}
			if (_shipBase) {
				break;
			}
		}
		std::vector<cosave::ModuleRec> live;
		for (const auto& c : _candidates) {
			if (auto m = LiveModule(c)) {
				live.push_back(std::move(*m));
			}
		}
		// The builder does not always hold the ship at the same height (or place): a record made in another
		// builder session can sit a fixed way off this one. The offset most parts agree on (same Part ID and
		// model, to 1 cm) is put on the record before it is compared.
		const auto frameShift = [&](const std::vector<cosave::ModuleRec>& a_state) {
			std::map<std::tuple<int, int, int>, int> votes;
			for (const auto& m : a_state) {
				if (!m.hasPart) {
					continue;
				}
				for (const auto& l : live) {
					if (l.hasPart && l.part == m.part && l.base == m.base) {
						const Vec3 d = l.pos - m.pos;
						++votes[{ static_cast<int>(std::lround(d.x * 100)), static_cast<int>(std::lround(d.y * 100)), static_cast<int>(std::lround(d.z * 100)) }];
						break;
					}
				}
			}
			if (votes.empty()) {
				return Vec3{};
			}
			const auto best = std::ranges::max_element(votes, {}, [](const auto& v) { return v.second; });
			return Vec3{ std::get<0>(best->first) / 100.0f, std::get<1>(best->first) / 100.0f, std::get<2>(best->first) / 100.0f };
		};
		const auto shifted = [](std::vector<cosave::ModuleRec> a_state, Vec3 a_by) {
			for (auto& m : a_state) {
				m.pos = m.pos + a_by;
			}
			return a_state;
		};
		auto ships = cosave::Ships();
		for (auto& sr : ships) {
			const Vec3 by = frameShift(sr.cur.modules.empty() ? sr.prev.modules : sr.cur.modules);
			if (by.Length() > 0.005f) {
				REX::INFO("Ship record {}: the builder holds the ship ({:.2f} {:.2f} {:.2f}) off where it was recorded; allowed for", sr.uid, by.x, by.y,
					by.z);
				sr.cur.modules = shifted(std::move(sr.cur.modules), by);
				sr.prev.modules = shifted(std::move(sr.prev.modules), by);
			}
		}
		const auto score = [&](const std::vector<cosave::ModuleRec>& a_state) {
			int n = 0;
			for (const auto& m : a_state) {
				if (std::ranges::any_of(live, [&](const cosave::ModuleRec& l) { return SameModuleAndPose(m, l); })) {
					++n;
				}
			}
			return n;
		};
		const cosave::ShipRec*    chosen = nullptr;
		std::string               how;
		for (const auto& s : ships) {
			if (_shipBase && s.shipBase == _shipBase) {
				chosen = &s;
				how = "by ship";
				break;
			}
		}
		if (!chosen) {
			// the game may give the ship a new form: the record whose parts are these parts
			int best = 0;
			for (const auto& s : ships) {
				const int         sc = std::max(score(s.cur.modules), score(s.prev.modules));
				const std::size_t size = std::max(s.cur.modules.size(), s.prev.modules.size());
				// half the record is enough: a different ship's record matches next to nothing, while parts still
				// loading and parts the game has re-placed since can leave a fair share of this ship's unmatched
				if (sc >= 3 && static_cast<std::size_t>(sc) * 2 >= size && sc > best) {
					best = sc;
					chosen = &s;
					how = std::format("by its parts ({} of {})", sc, size);
				}
			}
		}
		_restoreFrom.clear();
		_restoreAlt.clear();
		if (!chosen) {
			_shipUid = cosave::NewUid();
			REX::INFO("Ship {:08X} (base {:08X}, {} parts): nothing recorded for it in this save", _shipRef, _shipBase, live.size());
			// why not: each record's match, and a few of its parts beside this ship's part of the same Part ID
			const auto withID = std::ranges::count_if(live, [](const cosave::ModuleRec& l) { return l.hasPart; });
			for (const auto& sr : ships) {
				REX::INFO("  record {}: {} parts as left ({} match), {} as opened ({} match); this ship has {} parts with a Part ID", sr.uid,
					sr.cur.modules.size(), score(sr.cur.modules), sr.prev.modules.size(), score(sr.prev.modules), withID);
				int shown = 0;
				for (const auto& m : sr.cur.modules) {
					if (!m.hasPart || shown >= 6) {
						continue;
					}
					++shown;
					const auto l = std::ranges::find_if(live, [&](const cosave::ModuleRec& x) { return x.hasPart && x.part == m.part; });
					if (l == live.end()) {
						REX::INFO("    part {} base {:08X} at ({:.3f} {:.3f} {:.3f}): no part with that Part ID here", m.part, m.base, m.pos.x, m.pos.y, m.pos.z);
						continue;
					}
					REX::INFO("    part {} base {:08X} at ({:.3f} {:.3f} {:.3f}) angle ({:.4f} {:.4f} {:.4f}); here base {:08X} at ({:.3f} {:.3f} {:.3f}) "
							  "angle ({:.4f} {:.4f} {:.4f})",
						m.part, m.base, m.pos.x, m.pos.y, m.pos.z, m.angle.x, m.angle.y, m.angle.z, l->base, l->pos.x, l->pos.y, l->pos.z, l->angle.x,
						l->angle.y, l->angle.z);
				}
			}
			return;
		}
		_shipUid = chosen->uid;
		{
			// the recorded parts not found here as recorded (for the log): model, place and why
			std::string missing;
			int         n = 0;
			for (const auto& m : chosen->cur.modules) {
				if (std::ranges::any_of(live, [&](const cosave::ModuleRec& l) { return SameModuleAndPose(m, l); })) {
					continue;
				}
				if (++n > 12) {
					continue;
				}
				const auto same = std::ranges::find_if(live, [&](const cosave::ModuleRec& l) { return SameModule(m, l); });
				missing += std::format(" [{} {:08X} ({:.2f} {:.2f} {:.2f}){}{}]", m.hasPart ? std::to_string(m.part) : "new", m.base, m.pos.x, m.pos.y,
					m.pos.z, m.HasState() ? " edited" : "",
					same != live.end() ? std::format(" here at ({:.2f} {:.2f} {:.2f})", same->pos.x, same->pos.y, same->pos.z) : " not here");
			}
			if (n) {
				REX::INFO("Ship record {}: {} recorded parts not found as recorded:{}{}", chosen->uid, n, missing, n > 12 ? " ..." : "");
			}
		}
		const int  cur = score(chosen->cur.modules), prev = score(chosen->prev.modules);
		const bool usePrev = prev > cur;  // left without saving: the ship is as it was opened
		_restoreFrom = usePrev ? chosen->prev.modules : chosen->cur.modules;
		_restoreAlt = usePrev ? chosen->cur.modules : chosen->prev.modules;
		REX::INFO("Ship {:08X} (base {:08X}, {} parts): record found {}; parts as left last time {}, as opened last time {}: using {}", _shipRef,
			_shipBase, live.size(), how, cur, prev, usePrev ? "as opened (changes were not saved)" : "as left");
	}

	// =====================================================================================================
	// Part scale on the ship itself
	// =====================================================================================================
	//
	// Outside the builder the ship is its parts placed as references in the world, built from the ship's
	// blueprint at each part's own size: the game keeps no scale (one written into the blueprint is gone
	// after a save). So each scaled part's pieces are found on the live ship and scaled there:
	//   * the part's pieces in the blueprint carry its Part ID (a part placed this session gets one when the
	//     builder closes; it is found by its main model at its place);
	//   * the blueprint is in the ship's frame, a fixed offset from the builder's (the builder holds the ship
	//     a little higher): the models that appear once in a part, in both, agree on it;
	//   * blueprint -> world is the ship's place and turn; each blueprint piece is the live reference of the
	//     same model at that spot;
	//   * each is scaled about the part's origin (its root, as the builder had it), and switched off and on
	//     the next frame, which rebuilds its 3D and collision at the new size.
	// Done when the builder closes, after a load, and whenever a check finds a scaled piece gone or reset
	// (the ship's 3D unloaded and loaded again, e.g. a new area).

	void Runtime::ApplyLiveScales(const char* a_why)
	{
		if (!game::IsReferenceVersion()) {
			return;
		}
		// the scaled parts, as the co-save store has them (each ship as the builder left it); which record is
		// this ship's is settled below, against the blueprint
		const auto ships = cosave::Ships();
		bool       anyScaled = false;
		for (const auto& ship : ships) {
			for (const auto& m : ship.cur.modules) {
				anyScaled = anyScaled || std::fabs(m.scale - 1.0f) > 1e-4f;
			}
		}
		_liveGeneration = cosave::Generation();
		if (!anyScaled) {
			_liveScaled.clear();
			return;
		}
		auto* player = RE::PlayerCharacter::GetSingleton();
		const auto ship = player ? player->GetHomeShip() : nullptr;
		auto* shipBase = ship ? SafeBase(ship.get()) : nullptr;
		if (!ship || !ship->parentCell || !ship->Get3D() || !shipBase || !rtti::IsA(shipBase, "BGSGenericBaseForm")) {
			return;  // not loaded yet: the check tries again
		}
		_liveCell = reinterpret_cast<std::uintptr_t>(ship->parentCell);
		_homeShipID.store(ship->GetFormID());
		// the blueprint: each piece's Part ID, model, place (ship frame) and own scale
		struct BP
		{
			std::uint32_t part;
			std::uint32_t base;
			Vec3          pos;
			std::uint16_t pct;
		};
		std::vector<BP> bp;
		for (const auto& cell : static_cast<RE::BGSGenericBaseForm*>(shipBase)->GetBlueprintCells()) {
			for (const auto r : CellReferences(reinterpret_cast<std::uintptr_t>(cell.get()))) {
				if (!rtti::IsA(reinterpret_cast<const void*>(r), "TESObjectREFR")) {
					continue;
				}
				const auto* ref = reinterpret_cast<const RE::TESObjectREFR*>(r);
				if (const auto id = PartIDOf(ref)) {
					bp.push_back({ *id, BaseFormID(ref), FromNi(ref->GetPosition()), RefScale100(ref) });
				}
			}
		}
		// builder frame -> blueprint frame: the offset the parts' main models agree on (to 1 cm), from the
		// models found once in a ship's record and once in the blueprint (Part IDs are not trusted: the game
		// renumbers parts when a ship with parts removed is saved). Each ship record is tried (a save can
		// hold several ships); the one most parts agree with is this ship's.
		std::vector<cosave::ModuleRec> scaled;
		Vec3                           delta{};
		int                            bestVotes = 0;
		for (const auto& rec : ships) {
			const auto& all = rec.cur.modules;
			std::map<std::tuple<int, int, int>, int> votes;
			for (const auto& m : all) {
				if (std::ranges::count_if(all, [&](const cosave::ModuleRec& o) { return o.base == m.base; }) != 1) {
					continue;
				}
				const BP* only = nullptr;
				int       n = 0;
				for (const auto& b : bp) {
					if (b.base == m.base) {
						only = &b;
						++n;
					}
				}
				if (n == 1) {
					const Vec3 d = only->pos - m.pos;
					++votes[{ static_cast<int>(std::lround(d.x * 100)), static_cast<int>(std::lround(d.y * 100)), static_cast<int>(std::lround(d.z * 100)) }];
				}
			}
			if (votes.empty()) {
				continue;
			}
			const auto best = std::ranges::max_element(votes, {}, [](const auto& v) { return v.second; });
			if (best->second > bestVotes) {
				bestVotes = best->second;
				delta = { std::get<0>(best->first) / 100.0f, std::get<1>(best->first) / 100.0f, std::get<2>(best->first) / 100.0f };
				scaled.clear();
				for (const auto& m : all) {
					if (std::fabs(m.scale - 1.0f) > 1e-4f) {
						scaled.push_back(m);
					}
				}
			}
		}
		if (bestVotes < 3) {
			REX::INFO("Part scale ({}): no ship record lines up with the blueprint ({} parts agree); scale not applied", a_why, bestVotes);
			return;
		}
		// the live ship: its cell's references, by model
		std::unordered_multimap<std::uint32_t, RE::TESObjectREFR*> live;
		for (const auto r : CellReferences(_liveCell)) {
			if (rtti::IsA(reinterpret_cast<const void*>(r), "TESObjectREFR")) {
				auto* ref = reinterpret_cast<RE::TESObjectREFR*>(r);
				live.emplace(BaseFormID(ref), ref);
			}
		}
		const Vec3 shipPos = FromNi(ship->GetPosition());
		const auto sa = ship->GetAngle();
		const Mat3 w = DrawnMatrix({ sa.x, sa.y, sa.z });
		const auto liveAt = [&](std::uint32_t a_base, const Vec3& a_at, float a_within) -> RE::TESObjectREFR* {
			RE::TESObjectREFR* hit = nullptr;
			float              bestD = a_within;
			const auto [lo, hi] = live.equal_range(a_base);
			for (auto it = lo; it != hi; ++it) {
				const float d = (FromNi(it->second->GetPosition()) - a_at).Length();
				if (d < bestD) {
					bestD = d;
					hit = it->second;
				}
			}
			return hit;
		};
		using disable_t = void (*)(RE::TESObjectREFR*);
		const auto disable = game::ById(63387);
		if (!disable) {
			return;
		}
		std::vector<std::pair<std::uint32_t, std::uint16_t>> done;
		std::size_t                                          rebuilt = 0, parts = 0;
		for (const auto& m : scaled) {
			// its Part ID now: the blueprint's for its main model at its place (the recorded one may be stale)
			std::optional<std::uint32_t> part;
			float                        bestD = 0.1f;
			for (const auto& b : bp) {
				const float d = (b.pos - (m.pos + delta)).Length();
				if (b.base == m.base && d < bestD) {
					bestD = d;
					part = b.part;
				}
			}
			if (!part) {
				REX::INFO("Part scale ({}): a part at ({:.2f} {:.2f} {:.2f}) is not in the blueprint", a_why, m.pos.x, m.pos.y, m.pos.z);
				continue;
			}
			// the blueprint frame either way round: the one that finds more pieces on the live ship
			const auto pieces = [&](const Mat3& a_m) {
				std::vector<std::pair<const BP*, RE::TESObjectREFR*>> out;
				for (const auto& b : bp) {
					if (b.part != *part) {
						continue;
					}
					const Vec3 unscaled = shipPos + a_m * b.pos;
					const Vec3 pivot = shipPos + a_m * (m.pos + delta);
					// as built (at its own size), or as the mod left it (scaled)
					auto* ref = liveAt(b.base, unscaled, 0.15f);
					if (!ref) {
						ref = liveAt(b.base, pivot + (unscaled - pivot) * m.scale, 0.15f);
					}
					if (ref && std::ranges::none_of(out, [&](const auto& o) { return o.second == ref; })) {
						out.emplace_back(&b, ref);
					}
				}
				return out;
			};
			auto       a = pieces(w);
			auto       b = pieces(w.Transposed());
			const bool useA = a.size() >= b.size();
			const Mat3 mtx = useA ? w : w.Transposed();
			auto&      found = useA ? a : b;
			const Vec3 pivot = shipPos + mtx * (m.pos + delta);
			std::size_t changed = 0;
			std::size_t effects = 0;
			for (const auto& [blue, ref] : found) {
				const bool          effect = IsEffectPiece(ref);
				const std::uint16_t pct = effect ? blue->pct : ScaledPercent(blue->pct, m.scale);
				const Vec3          to = pivot + ((shipPos + mtx * blue->pos) - pivot) * m.scale;
				done.emplace_back(ref->GetFormID(), pct);
				if (RefScale100(ref) == pct && (FromNi(ref->GetPosition()) - to).Length() < 0.01f) {
					const auto obj = effect ? ref->Get3D() : nullptr;
					if (!obj || std::fabs(obj->local.scale - static_cast<float>(blue->pct) / 100.0f * m.scale) < 1e-3f) {
						continue;  // already so
					}
				}
				if (effect) {
					// moved, not rebuilt (that loses the effect); its 3D moved with it and drawn at the part's
					// scale (the reference's own size times it: the same however often this runs)
					const Vec3 from = FromNi(ref->GetPosition());
					ref->data.location = RE::NiPoint3{ to.x, to.y, to.z };
					if (const auto obj = ref->Get3D()) {
						obj->local.scale = static_cast<float>(blue->pct) / 100.0f * m.scale;
						SetWorld(obj.get(), FromNi(obj->world.rotate), FromNi(obj->world.translate) + (to - from));
					}
					++effects;
					continue;
				}
				SetRefScale100(ref, pct);
				ref->data.location = RE::NiPoint3{ to.x, to.y, to.z };
				reinterpret_cast<disable_t>(disable)(ref);
				_liveReenable.push_back(ref->GetFormID());
				++changed;
			}
			rebuilt += changed;
			++parts;
			REX::INFO("Part scale ({}): part {} x{:.2f}: {} pieces on the ship, {} rebuilt at the new size, {} effects moved", a_why, *part, m.scale,
				found.size(), changed, effects);
		}
		_liveScaled = std::move(done);
		{
			std::scoped_lock lock(_liveIDsLock);
			_liveIDs.clear();
			for (const auto& [id, pct] : _liveScaled) {
				_liveIDs.insert(id);
			}
		}
		if (!_liveReenable.empty()) {
			_liveReenableAt = NowMs() + 250;
		}
		(void)rebuilt;
		(void)parts;
	}

	// Outside the builder, every frame: switches rebuilt pieces back on, runs the timed passes (after the
	// builder closes, after a load), and after the ship (or a cell) is loaded checks once that the scaled
	// pieces are still scaled.
	void Runtime::CheckLiveScales()
	{
		const auto now = NowMs();
		if (_liveReenableAt && now >= _liveReenableAt) {
			_liveReenableAt = 0;
			using enable_t = void (*)(RE::TESObjectREFR*, bool);
			const auto enable = game::ById(63386);
			for (const auto id : _liveReenable) {
				auto* form = RE::TESForm::LookupByID(id);
				if (enable && form && rtti::IsA(form, "TESObjectREFR")) {
					reinterpret_cast<enable_t>(enable)(static_cast<RE::TESObjectREFR*>(form), false);
				}
			}
			_liveReenable.clear();
		}
		for (auto& at : _liveScaleAt) {
			if (at && now >= at) {
				at = 0;
				ApplyLiveScales("builder closed");
			}
		}
		if (cosave::Generation() != _liveGeneration) {
			// a save loaded (or a new game): the ship comes back at its own size
			_liveScaleAt = { now + 3000, now + 10000, 0 };
			_liveGeneration = cosave::Generation();
			_liveScaled.clear();
			_liveLoadSeenMs.store(0);
			return;
		}
		// the ship (or a cell) was loaded: once loading has gone quiet, one check that the scaled pieces are
		// still scaled (pieces loaded back in come at their own size)
		const auto seen = _liveLoadSeenMs.load();
		if (!seen || _liveReenableAt || now - seen < 1500) {
			return;
		}
		_liveLoadSeenMs.store(0);
		if (_liveScaled.empty()) {
			return;
		}
		auto*      player = RE::PlayerCharacter::GetSingleton();
		const auto ship = player ? player->GetHomeShip() : nullptr;
		if (!ship || !ship->parentCell || !ship->Get3D()) {
			return;
		}
		bool redo = reinterpret_cast<std::uintptr_t>(ship->parentCell) != _liveCell;
		for (const auto& [id, pct] : _liveScaled) {
			auto* form = RE::TESForm::LookupByID(id);
			if (!form || !rtti::IsA(form, "TESObjectREFR") || RefScale100(static_cast<RE::TESObjectREFR*>(form)) != pct) {
				redo = true;
				break;
			}
		}
		if (redo) {
			ApplyLiveScales("ship reloaded");
		}
	}

	// When the builder has finished loading the ship, each part is matched against the record. A part that
	bool Runtime::RestoreShifts()
	{
		if (!_shipResolved) {
			// once the builder has finished loading the ship (the part list has stopped growing)
			if (_candidates.empty() || _candidates.size() != _resolveCount) {
				_resolveCount = _candidates.size();
				return false;
			}
			ResolveShip();
		}
		bool added = false;
		for (int index = 0; index < static_cast<int>(_candidates.size()); ++index) {
			const auto& c = _candidates[static_cast<std::size_t>(index)];
			if (_shiftTried.contains(c.formID)) {
				continue;
			}
			const auto live = LiveModule(c);
			if (!live) {
				continue;
			}
			_shiftTried.insert(c.formID);
			// this part's record: in the state the ship matches, else the other one where it has the same
			// pose, else (its pose unknown to either) its nodes only
			const auto find = [&](const std::vector<cosave::ModuleRec>& a_state, bool a_pose) -> const cosave::ModuleRec* {
				for (const auto& m : a_state) {
					if (a_pose ? SameModuleAndPose(m, *live) : SameModule(m, *live)) {
						return &m;
					}
				}
				return nullptr;
			};
			bool                     poseKnown = true;
			const cosave::ModuleRec* rec = find(_restoreFrom, true);
			if (!rec) {
				rec = find(_restoreAlt, true);
			}
			if (!rec) {
				rec = find(_restoreFrom, false);
				poseKnown = false;
			}
			// as first seen this session (what leaving without saving goes back to)
			cosave::ModuleRec seen = *live;
			if (rec) {
				seen.offset = poseKnown ? rec->offset : Vec3{};
				seen.nodes = rec->nodes;
				seen.scale = poseKnown ? rec->scale : 1.0f;
			}
			if (std::ranges::none_of(_openState, [&](const cosave::ModuleRec& o) { return SameModule(o, seen); })) {
				_openState.push_back(seen);
			}
			if (!rec || !rec->HasState() || std::ranges::any_of(_registry, [&](const Target& t) { return FindModule(t) == index; })) {
				continue;
			}
			Target nt;
			CaptureModule(nt, c, false);
			const Vec3 offset = poseKnown ? rec->offset : Vec3{};
			for (auto& p : nt.pieces) {
				if (!p.applied) {
					// what is there now is what the mod wrote (so a later builder reset is told apart)
					p.applied = true;
					p.rotPosition = p.position;
					p.rotAngle = p.angle;
					p.rotWorldRotate = p.worldRotate;
					p.rotWorldTranslate = p.worldTranslate;
				}
				p.position = p.position - offset;
				p.worldTranslate = p.worldTranslate - offset;
			}
			nt.pivot = nt.pivot - offset;
			nt.offset = offset;
			nt.scale = poseKnown ? rec->scale : 1.0f;
			// nodes: on the piece with that model at that place in the module
			for (const auto& n : rec->nodes) {
				for (const auto& p : nt.pieces) {
					if (!IsLiveReference(p.address, p.formID) || BaseFormID(reinterpret_cast<const RE::TESObjectREFR*>(p.address)) != n.pieceBase ||
						NodesOf(p.address).empty()) {
						continue;
					}
					const auto local = PieceLocal(c.address, c.formID, p.address, p.formID);
					if (local && (*local - n.pieceLocal).Length() < 0.03f) {
						nt.nodeTurns.push_back({ p.formID, n.node, n.angles, n.pieceBase, *local, true });
						break;
					}
				}
			}
			if (nt.offset.Length() < 1e-4f && nt.nodeTurns.empty() && !nt.Scaled()) {
				continue;
			}
			nt.captured = true;
			nt.present = true;
			nt.panel = {};
			nt.panel.step = _step;
			nt.panel.space = Space::kShip;
			nt.panel.restricted = IsRestricted(reinterpret_cast<RE::TESObjectREFR*>(c.primary));
			if (nt.inferred) {
				nt.panel.angles = nt.inferredAngles;
				FixInferredHinge(nt);
			}
			REX::INFO("{}: from this save, shifted ({:.2f}, {:.2f}, {:.2f}) m, {} of {} turned nodes found; put back{}", nt.label, nt.offset.x,
				nt.offset.y, nt.offset.z, nt.nodeTurns.size(), rec->nodes.size(), poseKnown ? "" : " (part moved outside the builder: shift not restored)");
			if (_target.captured && !_target.isNode && _target.formID == nt.formID) {
				_target = nt;  // already selected: the selection's copy must carry these, or the next change drops them
			}
			nt.uid = _nextUid++;
			if (_target.captured && !_target.isNode && _target.formID == nt.formID) {
				_target.uid = nt.uid;
			}
			_registry.push_back(std::move(nt));
			added = true;
		}
		return added;
	}

	// Diagnostics only: writes the selected turned part's 3D tree (every named object, where it is) beside
	void Runtime::DumpMarkers()
	{
		if (!Settings::Get().diagnostics || !_target.captured || _target.isNode) {
			return;
		}
		const auto* t = RegistryFind(_target.formID);
		if (!t || !t->present) {
			return;
		}
		const auto key = std::format("{:08X} {} {} {}", t->formID, t->panel.angles.x, t->panel.angles.y, t->panel.angles.z);
		if (key == _markersDumped) {
			return;
		}
		_markersDumped = key;
		REX::INFO("==== 3D of {} (turned {}, {}, {}) ====", t->label, t->panel.angles.x, t->panel.angles.y, t->panel.angles.z);
		for (const auto& n : PivotNodes()) {
			if (!IsLiveReference(n.piece, n.pieceFormID)) {
				continue;
			}
			const auto* ref = reinterpret_cast<const RE::TESObjectREFR*>(n.piece);
			const Vec3  at = FromNi(ref->GetPosition()) - t->offset + DrawnMatrix(FromNi(ref->GetAngle())) * n.local;
			REX::INFO("  node {} on {:08X}: mod has it at ({:.2f} {:.2f} {:.2f})", n.id, n.pieceFormID, at.x, at.y, at.z);
		}
		for (const auto& p : t->pieces) {
			if (!IsLiveReference(p.address, p.formID)) {
				continue;
			}
			const auto obj = reinterpret_cast<RE::TESObjectREFR*>(p.address)->Get3D();
			if (!obj) {
				continue;
			}
			const Mat3 r = FromNi(obj->world.rotate);
			REX::INFO("  piece {:08X} 3D '{}' at ({:.2f} {:.2f} {:.2f}) rows ({:.2f} {:.2f} {:.2f}) ({:.2f} {:.2f} {:.2f}) ({:.2f} {:.2f} {:.2f})", p.formID,
				NodeName(obj.get()), obj->world.translate.x, obj->world.translate.y, obj->world.translate.z, r.m[0][0], r.m[0][1], r.m[0][2], r.m[1][0],
				r.m[1][1], r.m[1][2], r.m[2][0], r.m[2][1], r.m[2][2]);
			std::vector<std::pair<std::uintptr_t, int>> stack{ { reinterpret_cast<std::uintptr_t>(obj.get()), 0 } };
			int                                         shown = 0;
			while (!stack.empty() && shown < 150) {
				const auto [node, depth] = stack.back();
				stack.pop_back();
				for (const auto child : SafeChildren(node)) {
					const auto* c = reinterpret_cast<const RE::NiAVObject*>(child);
					const auto  name = NodeName(c);
					if (!name.empty()) {
						++shown;
						REX::INFO("    {}{} [{}] world ({:.2f} {:.2f} {:.2f}) local ({:.2f} {:.2f} {:.2f})", std::string(static_cast<std::size_t>(depth) * 2, ' '),
							name, rtti::ClassName(reinterpret_cast<const void*>(child)), c->world.translate.x, c->world.translate.y, c->world.translate.z,
							c->local.translate.x, c->local.translate.y, c->local.translate.z);
					}
					if (depth < 8) {
						stack.emplace_back(child, depth + 1);
					}
				}
			}
		}
	}

	// Tells the snap patches which attachment nodes of turned or shifted parts are taken. A node is taken
	// when the game has it linked to another part's node AND the two still meet where both are now. (The
	// game goes by the links alone, but a turn can leave a link behind on a node that no longer meets
	// anything; that node must be free for new parts.) A part being placed has no links yet, so it never
	void Runtime::UpdateNodeUse()
	{
		const bool any = std::ranges::any_of(_registry, [](const Target& t) { return t.present; });
		if (!any) {
			snap::SetNodeUse({});
			return;
		}
		const auto key = [](std::uint32_t a_piece, std::uint32_t a_node) { return (std::uint64_t(a_piece) << 32) | a_node; };
		// Only two kinds of node matter: the live nodes of turned or shifted modules, and the nodes the game
		// links them to. Their positions are worked out on demand (the old version placed every node of every
		// piece of the ship, every 300 ms).
		struct PieceInfo
		{
			std::uintptr_t address;
			const Target*  t;
		};
		std::unordered_map<std::uint32_t, PieceInfo> pieces;  // piece form ID -> where it is, and its module's state
		std::vector<std::tuple<std::uintptr_t, std::uint32_t, std::uint32_t>> turnedNodes;  // piece, form, node
		for (const auto& c : _candidates) {
			if (c.isNode) {
				continue;
			}
			const auto* t = RegistryFind(c.formID);
			for (const auto piece : c.pieces) {
				if (!rtti::IsA(reinterpret_cast<const void*>(piece), "TESObjectREFR")) {
					continue;
				}
				const auto formID = reinterpret_cast<const RE::TESObjectREFR*>(piece)->GetFormID();
				if (!IsLiveReference(piece, formID)) {
					continue;
				}
				pieces[formID] = { piece, t };
				if (t && t->present) {
					for (const auto& [id, n] : NodesOf(piece)) {
						if (IsActiveNode(formID, id)) {
							turnedNodes.emplace_back(piece, formID, id);
						}
					}
				}
			}
		}
		// links indexed both ways: (piece, node) -> the (piece, node) at the other end
		std::unordered_multimap<std::uint64_t, std::uint64_t> partners;
		partners.reserve(_rawLinks.size() * 2);
		for (const auto& l : _rawLinks) {
			partners.emplace(key(l.fromPiece, l.mine), key(l.toPiece, l.theirs));
			partners.emplace(key(l.toPiece, l.theirs), key(l.fromPiece, l.mine));
		}
		std::unordered_map<std::uint64_t, std::optional<Vec3>> where;  // memo
		const auto at = [&](std::uint64_t a_key) -> std::optional<Vec3> {
			if (const auto it = where.find(a_key); it != where.end()) {
				return it->second;
			}
			std::optional<Vec3> out;
			const auto pieceID = static_cast<std::uint32_t>(a_key >> 32);
			const auto node = static_cast<std::uint32_t>(a_key & 0xFFFFFFFF);
			if (const auto p = pieces.find(pieceID); p != pieces.end()) {
				const auto* ref = reinterpret_cast<const RE::TESObjectREFR*>(p->second.address);
				auto [pos, w] = PiecePlacement(ref);
				if (p->second.t) {
					pos = pos - p->second.t->offset;  // a shifted model's nodes stay where they were
				}
				auto local = GameNodePosition(p->second.address, node);
				if (!local) {
					const auto& nodes = NodesOf(p->second.address);
					if (const auto n = nodes.find(node); n != nodes.end()) {
						local = n->second.position;
					}
				}
				if (local) {
					out = pos + w * *local;
				}
			}
			where.emplace(a_key, out);
			return out;
		};
		std::vector<snap::NodeUse> use;
		use.reserve(turnedNodes.size());
		for (const auto& [piece, formID, node] : turnedNodes) {
			const auto k = key(formID, node);
			const auto here = at(k);
			bool       taken = false;
			if (here) {
				const auto [lo, hi] = partners.equal_range(k);
				for (auto it = lo; it != hi && !taken; ++it) {
					const auto other = at(it->second);
					taken = other && (*here - *other).Length() < 0.5f;
				}
			}
			use.push_back({ piece, formID, node, taken });
		}
		snap::SetNodeUse(use);
	}

	// Copies this session's state of the ship into the per-save store (written to disk when the game saves).
	// Skipped while any part's reference is gone: the builder is mid-change, and the last complete picture
	// is better than a partial one.
	void Runtime::SyncCoSave(std::string_view a_why)
	{
		if (!_shipResolved || !_shipUid || _candidates.empty()) {
			return;
		}
		cosave::ShipRec r;
		r.uid = _shipUid;
		r.shipBase = _shipBase;
		r.shipRef = _shipRef;
		for (const auto& c : _candidates) {
			if (c.isNode) {
				continue;
			}
			if (!IsLiveReference(c.address, c.formID)) {
				return;  // the builder is changing the ship (or closing): keep the last complete picture
			}
			if (auto m = LiveModule(c)) {
				r.cur.modules.push_back(std::move(*m));
			}
		}
		r.prev.modules = _openState;
		cosave::PutShip(r);
		if (Settings::Get().diagnostics) {
			_modelsAt.clear();
			for (const auto& c : _candidates) {
				if (!c.isNode && c.primary && rtti::IsA(reinterpret_cast<const void*>(c.primary), "TESObjectREFR")) {
					const auto* m = reinterpret_cast<const RE::TESObjectREFR*>(c.primary);
					_modelsAt.push_back({ BaseFormID(m), FromNi(m->GetPosition()), FromNi(m->GetAngle()), c.label });
				}
			}
		}
		_lastSyncMs = NowMs();
		if (a_why != "tick" && Settings::Get().diagnostics) {
			REX::INFO("Co-save store updated ({}): {} parts, {} with a shift or turned nodes", a_why, r.cur.modules.size(),
				std::ranges::count_if(r.cur.modules, &cosave::ModuleRec::HasState));
		}
	}

	namespace
	{
		// =====================================================================================================
		// The builder's own table of parts
		// =====================================================================================================
		//
		// The builder keeps a table of parts that its snap search reads (Starfield.exe+0x489B70 and +0x48A730 on
		// 1.16.244 read it through [this+0x98]). Layout as found:
		//   table object + 0xA30   vector of entries, 0x1E0 bytes each, one per part
		//   entry + 0x148          vector of the part's pieces, 16 bytes each: { u32 reference handle, ...,
		//                          +8 snap template* }
		//   entry + 0x160          vector of the nodes the snap search uses, 8 bytes each: { u32 piece index,
		//                          u32 node ID }
		// A snap template also lists nodes the part does not use (e.g. those of its other flips), so this list
		// is how we know which nodes are really live.
		struct Vec
		{
			std::uintptr_t begin, end;
		};

		// Reads a {begin, end} vector and checks it is plausible for the element size given.
		bool ReadVec(std::uintptr_t a_at, std::size_t a_stride, std::size_t a_max, Vec& a_out)
		{
			std::uintptr_t v[2]{};
			if (!rtti::SafeCopy(a_at, v, sizeof(v))) {
				return false;
			}
			if (v[0] == 0 && v[1] == 0) {
				a_out = {};
				return true;
			}
			if (v[0] < 0x10000 || v[1] < v[0] || (v[1] - v[0]) % a_stride || (v[1] - v[0]) / a_stride > a_max) {
				return false;
			}
			a_out = { v[0], v[1] };
			return true;
		}

		// True if a_y looks like the builder's table object: the entry vector at +0xA30 reads as 0x1E0-byte
		// entries whose piece and node vectors also read correctly (the first eight entries are checked).
		bool LooksLikeSnapModules(std::uintptr_t a_y)
		{
			Vec mods{};
			if (a_y < 0x10000 || (a_y & 7) || !ReadVec(a_y + 0xA30, 0x1E0, 4000, mods) || mods.begin == mods.end) {
				return false;
			}
			const std::size_t n = std::min<std::size_t>((mods.end - mods.begin) / 0x1E0, 8);
			for (std::size_t i = 0; i < n; ++i) {
				const auto e = mods.begin + i * 0x1E0;
				Vec        pieces{}, nodes{};
				if (!ReadVec(e + 0x148, 16, 5000, pieces) || !ReadVec(e + 0x160, 8, 5000, nodes)) {
					return false;
				}
				if (pieces.begin == pieces.end) {
					return false;
				}
				std::uintptr_t tmpl = 0;
				std::uint32_t  handle = 0;
				if (!rtti::SafeCopy(pieces.begin, &handle, 4) || !rtti::SafeReadPtr(pieces.begin + 8, tmpl) || !handle) {
					return false;
				}
			}
			return true;
		}
	}

	// Searches the objects reachable from the builder menu for the part table (LooksLikeSnapModules), either
	// directly or through a pointer at +0x98. Usually the table is found sooner and cheaper through the
	// builder object the snap patch saw (see Tick); this search is the fallback, tried up to 8 times.
	void Runtime::FindSnapModules()
	{
		_snapModuleScanMs = NowMs();
		++_snapModuleTries;
		auto* ui = RE::UI::GetSingleton();
		if (!ui || _builderMenu.empty()) {
			return;
		}
		const auto menu = ui->GetMenu(RE::BSFixedString(_builderMenu.c_str()));
		if (!menu) {
			return;
		}
		std::uintptr_t found = 0;
		std::string    where;
		probe::ScanOptions options;
		options.maxDepth = 4;
		options.bytesPerObject = 0x600;
		options.budgetMs = 120.0;
		options.maxObjects = 8000;
		options.onBlock = [&](std::uintptr_t a_address, const std::string& a_path, const std::string&, const std::uint64_t* a_data, std::size_t a_count) {
			if (found) {
				return;
			}
			if (a_count > 0x98 / 8 && LooksLikeSnapModules(static_cast<std::uintptr_t>(a_data[0x98 / 8]))) {
				found = static_cast<std::uintptr_t>(a_data[0x98 / 8]);
				where = a_path + " +0x98";
			} else if (LooksLikeSnapModules(a_address)) {
				found = a_address;
				where = a_path;
			}
		};
		const auto result = probe::ScanFrom(menu.get(), _builderMenu, options);
		if (!found) {
			REX::INFO("Builder part table not found yet (try {}, {} objects in {:.0f} ms)", _snapModuleTries, result.objects.size(), result.elapsedMs);
			return;
		}
		_snapModules = found;
		REX::INFO("Builder part table found: {} ({:X})", where, found);
	}

	// Reads, from the builder's part table, which nodes of each piece its snap search uses, and each
	// piece's place in the table. Pieces are named by reference handle in the table; handles are turned
	// into form IDs (cached). A table that names none of the ship's parts is the wrong object and is ignored.
	void Runtime::ReadActiveNodes()
	{
		if (!_snapModules) {
			return;
		}
		Vec mods{};
		if (!ReadVec(_snapModules + 0xA30, 0x1E0, 4000, mods)) {
			_snapModules = 0;  // gone: look again
			_activeNodes.clear();
			return;
		}
		std::unordered_map<std::uint32_t, std::unordered_set<std::uint32_t>> active;
		std::unordered_map<std::uint32_t, int>                               tableIndex;
		std::size_t total = 0;
		for (auto e = mods.begin; e < mods.end; e += 0x1E0) {
			Vec pieces{}, nodes{};
			if (!ReadVec(e + 0x148, 16, 5000, pieces) || !ReadVec(e + 0x160, 8, 5000, nodes)) {
				continue;
			}
			std::vector<std::uint32_t> forms;
			for (auto p = pieces.begin; p < pieces.end; p += 16) {
				std::uint32_t handle = 0;
				std::uint32_t form = 0;
				if (rtti::SafeCopy(p, &handle, 4) && handle) {
					if (const auto it = _handleForm.find(handle); it != _handleForm.end()) {
						form = it->second;
					} else {
						const auto ref = RE::BSPointerHandle<RE::TESObjectREFR>(handle).get();
						form = ref ? ref->GetFormID() : 0;
						_handleForm[handle] = form;
					}
				}
				forms.push_back(form);
				if (form) {
					active.try_emplace(form);  // a piece the builder lists, with or without nodes in use
					tableIndex[form] = static_cast<int>((e - mods.begin) / 0x1E0);
				}
			}
			std::vector<std::uint64_t> list((nodes.end - nodes.begin) / 8);
			if (!list.empty() && !rtti::SafeCopy(nodes.begin, list.data(), list.size() * 8)) {
				continue;
			}
			for (const auto v : list) {
				const auto idx = static_cast<std::int32_t>(v & 0xFFFFFFFF);
				const auto id = static_cast<std::uint32_t>(v >> 32);
				if (idx >= 0 && static_cast<std::size_t>(idx) < forms.size() && forms[static_cast<std::size_t>(idx)]) {
					active[forms[static_cast<std::size_t>(idx)]].insert(id);
					++total;
				}
			}
		}
		// the references this session knows: if none of them is in the table, it is not the right one
		const bool matches = std::ranges::any_of(_candidates, [&](const Candidate& c) { return active.contains(c.formID) || active.contains(
			c.primary && rtti::IsA(reinterpret_cast<const void*>(c.primary), "TESObjectREFR") ? reinterpret_cast<const RE::TESObjectREFR*>(c.primary)->GetFormID() : 0); });
		if (!matches && !_candidates.empty()) {
			if (!_activeLogged) {
				REX::WARN("Builder part table at {:X} names none of the ship's parts; not used", _snapModules);
				_activeLogged = true;
			}
			_activeNodes.clear();
			return;
		}
		if (!_activeLogged) {
			_activeLogged = true;
			REX::INFO("Builder part table: {} parts, {} pieces listed, {} nodes in use", (mods.end - mods.begin) / 0x1E0, active.size(), total);
		}
		_activeNodes = std::move(active);
		_pieceTableIndex = std::move(tableIndex);
	}

	// True if the builder uses this node of this piece (or the piece is not in the table, so we cannot tell).
	bool Runtime::IsActiveNode(std::uint32_t a_pieceFormID, std::uint32_t a_node) const
	{
		const auto it = _activeNodes.find(a_pieceFormID);
		return it == _activeNodes.end() || it->second.contains(a_node);  // not listed: no way to tell, keep it
	}

	// The selected part's attachment nodes, for choosing a pivot and for Individual Node Rotation. Only
	// nodes the builder really uses, only those on the part's main model (interior pack-ins carry nodes of
	// their own), each named by the way it faces in the ship (fore, aft, port, starboard, top, bottom, or
	// middle) and sorted that way. Several nodes can share a spot facing different ways; each is kept.
	// Recomputed at most once a second.
	const std::vector<Runtime::PivotNode>& Runtime::PivotNodes()
	{
		if (_pivotNodesFor == _target.formID && NowMs() - _pivotNodesMs < 1000) {
			return _pivotNodes;
		}
		_pivotNodesFor = _target.formID;
		_pivotNodesMs = NowMs();
		_pivotNodes.clear();
		if (!_target.captured || _target.isNode) {
			return _pivotNodes;
		}
		const Target& src = RegistryFind(_target.formID) ? *RegistryFind(_target.formID) : _target;
		struct Found
		{
			Vec3           at;
			std::uint32_t  id;
			const Piece*   piece;
			Vec3           local;
			Vec3           facing;  // piece frame, from the node's record (zero if unknown)
		};
		std::vector<Found> found;
		for (const auto& piece : src.pieces) {
			if (!IsLiveReference(piece.address, piece.formID)) {
				continue;
			}
			for (const auto& [id, n] : NodesOf(piece.address)) {
				if (!IsActiveNode(piece.formID, id)) {
					continue;  // the template has it, the builder does not use it on this part
				}
				const Vec3 local = GameNodePosition(piece.address, id).value_or(n.position);
				const Vec3 at = piece.position + DrawnMatrix(piece.angle) * local;  // original layout
				const Vec3 facing = GameNodeFacing(piece.address, id).value_or(Vec3{});
				// several nodes can share a spot, facing different ways
				if (std::ranges::none_of(found, [&](const Found& f) { return (f.at - at).Length() < 0.01f && (f.facing - facing).Length() < 0.1f; })) {
					found.push_back({ at, id, &piece, local, facing });
				}
			}
		}
		if (found.empty()) {
			return _pivotNodes;
		}
		Vec3 mid{};
		for (const auto& f : found) {
			mid = mid + f.at;
		}
		mid = mid * (1.0f / static_cast<float>(found.size()));
		// Only the part's own attachment nodes: those on its main model. Its other pieces (interior
		// pack-ins, doorways, fittings) carry snap nodes of their own that are not the part's. They still
		// count towards the middle above, as they do for the snap rule.
		const bool mainOnly = std::ranges::any_of(found, [&](const Found& f) { return f.piece->address == src.primary; });
		for (const auto& f : found) {
			if (mainOnly && f.piece->address != src.primary) {
				continue;
			}
			// the way it faces, as the snap rule sees it: from its record, else from where it sits
			const Mat3 w = DrawnMatrix(f.piece->angle);
			const bool known = f.facing.Length() > 0.5f;
			const Vec3 fromMid = f.local - w.Transposed() * (mid - f.piece->position);
			const Vec3 axis = known ? snap::OrientFacing(f.facing, fromMid) : snap::NodeAxis(fromMid);
			// named by that direction in the ship (original layout), or by where it sits
			const Vec3  d = known ? w * axis : f.at - mid;
			const float ax = std::fabs(d.x), ay = std::fabs(d.y), az = std::fabs(d.z);
			const float big = std::max({ ax, ay, az });
			int         dir = 6;  // middle
			if (big >= (known ? 0.5f : 0.25f)) {
				dir = big == ay ? (d.y > 0 ? 0 : 1) : big == ax ? (d.x < 0 ? 2 : 3) : (d.z > 0 ? 4 : 5);
			}
			_pivotNodes.push_back({ f.at - src.pivot, dir, f.id, f.piece->formID, f.piece->address, f.local, axis });
		}
		std::ranges::stable_sort(_pivotNodes, [](const PivotNode& a, const PivotNode& b) { return a.dir != b.dir ? a.dir < b.dir : a.id < b.id; });
		return _pivotNodes;
	}

	// The name shown in the panel for a pivot node, e.g. "2/6 aft"; "Auto" for none (the joint).
	std::string Runtime::PivotNodeName(int a_index)
	{
		const auto& nodes = PivotNodes();
		if (a_index < 0 || a_index >= static_cast<int>(nodes.size())) {
			return "Auto";
		}
		static constexpr const char* kDir[]{ "fore", "aft", "port", "stbd", "top", "bottom", "middle" };
		return std::format("{}/{} {}", a_index + 1, nodes.size(), kDir[nodes[static_cast<std::size_t>(a_index)].dir]);
	}

	// Where every turned module, and every module following one, is placed now (as transforms from the
	// original layout); turned modules first, then followers ordered by how far down the chain they are,
	// since a module's placement depends on the modules above it. Used with KeepTurnedInPlace.
	std::vector<std::pair<std::uint32_t, Runtime::Affine>> Runtime::TurnedPlacements() const
	{
		std::vector<std::pair<int, std::uint32_t>> order;
		for (const auto& t : _registry) {
			if (!t.present || (t.panel.angles.IsZero() && t.followKey.empty())) {
				continue;
			}
			int depth = 0;
			for (const Target* cur = &t; cur && !cur->followKey.empty() && depth < 64; ++depth) {
				cur = Leader(*cur);
			}
			order.emplace_back(depth, t.formID);
		}
		std::ranges::stable_sort(order, {}, &std::pair<int, std::uint32_t>::first);
		std::vector<std::pair<std::uint32_t, Affine>> out;
		for (const auto& [depth, id] : order) {
			out.emplace_back(id, ChainFor(id, true));
		}
		return out;
	}

	// A turned module turns about its hinge. When the hinge itself changes (it was turned in free space and
	// has since been snapped on, so it now hinges on that connection; or another connection became its
	// hinge; or the player picked another pivot), the same angles about the new hinge would put it
	// somewhere else. So its recorded original is shifted by whatever keeps it exactly where it was. Two
	// shifts are tried (in the frame of the parts above, or in its own turned frame), because the new hinge
	// either moves with the module or stays with the part it joins; whichever puts it back within 1 cm is
	bool Runtime::KeepTurnedInPlace(const std::vector<std::pair<std::uint32_t, Affine>>& a_before)
	{
		bool moved = false;
		for (const auto& [formID, f0] : a_before) {  // turned modules before those following them
			auto* t = RegistryFind(formID);
			if (!t || !t->present) {
				continue;
			}
			const auto root = std::ranges::find(t->pieces, t->ref, &Piece::address);
			if (root == t->pieces.end()) {
				continue;
			}
			const Vec3 x = root->position;
			const Vec3 want = f0(x);
			const Affine f1 = ChainFor(formID, true);
			const Vec3   diff = want - f1(x);
			if (diff.Length() < 1e-3f) {
				continue;
			}
			// the hinge either moves with the module (its own node, or its origin) or stays with the
			// module it joins: try both, keep whichever puts it back
			const Mat3 above = ChainFor(formID, false).r;
			const std::array<Vec3, 2> candidates{ above.Transposed() * diff, f1.r.Transposed() * diff };
			const auto pieces = t->pieces;
			const Vec3 pivot = t->pivot;
			float      best = diff.Length();
			Vec3       bestShift{};
			for (const auto& d : candidates) {
				t->pieces = pieces;
				for (auto& p : t->pieces) {
					p.position = p.position + d;
					p.worldTranslate = p.worldTranslate + d;
				}
				t->pivot = pivot + d;
				const float r = (want - ChainFor(formID, true)(x + d)).Length();
				if (r < best) {
					best = r;
					bestShift = d;
				}
			}
			t->pieces = pieces;
			t->pivot = pivot;
			if (best < 0.01f) {
				for (auto& p : t->pieces) {
					p.position = p.position + bestShift;
					p.worldTranslate = p.worldTranslate + bestShift;
				}
				t->pivot = pivot + bestShift;
				moved = true;
				REX::INFO("Pivot under {} changed: kept it in place (original shifted by {:.3f} {:.3f} {:.3f})", t->label, bestShift.x, bestShift.y,
					bestShift.z);
			} else {
				REX::INFO("Pivot under {} changed: could not keep it in place (off by {:.3f} m)", t->label, best);
			}
		}
		return moved;
	}

	// The point a module turns about, in its original (unturned) layout: its own centre or the node the
	// player picked, if either was chosen in the panel; otherwise the joint it hangs on (GraphHinge). The
	// joint is fixed when the turn begins, so links that the turn itself pulls apart cannot move the hinge
	// part-way through a turn.
	Vec3 Runtime::OriginalHinge(const Target& a_t) const
	{
		if (a_t.panel.pivotCentre) {
			return a_t.pivot + a_t.centreRel;  // turning on the spot about the part's own centre
		}
		if (a_t.panel.pivotNode >= 0) {
			return a_t.pivot + a_t.nodePivotRel;  // about the attachment node the player picked
		}
		if (a_t.hingeKnown) {
			return a_t.pivot + a_t.hingeRel;
		}
		const Vec3 hinge = GraphHinge(a_t);
		// fixed only once the snap graph knows the module (not while the builder is still opening)
		if (!a_t.panel.angles.IsZero() && (a_t.pivotAtOrigin || _graph.contains(a_t.formID))) {
			a_t.hingeKnown = true;
			a_t.hingeRel = hinge - a_t.pivot;
			REX::INFO("{} turns on {} ({:.2f} {:.2f} {:.2f}); kept for this turn", a_t.label, (hinge - a_t.pivot).Length() < 1e-4f ? "its origin" : "its joint",
				hinge.x, hinge.y, hinge.z);
		}
		return hinge;
	}

	// The joint a module hangs on, from the snap graph as it is now, placed by the carrying piece's
	// original position (or its current one if that piece's part has not been turned). Without a hinge,
	// a module turns about its origin.
	Vec3 Runtime::GraphHinge(const Target& a_t) const
	{
		const auto g = _graph.find(a_t.formID);
		if (a_t.pivotAtOrigin || g == _graph.end() || !g->second.hasHinge) {
			return a_t.pivot;
		}
		const auto& h = g->second;
		// the carrying piece in its original (unturned) place: from the registry if its module has
		// been turned, otherwise as it is
		if (const auto* owner = RegistryFind(h.hingeModule)) {
			for (const auto& piece : owner->pieces) {
				if (piece.formID == h.hingePiece) {
					return piece.position + DrawnMatrix(piece.angle) * h.hingeLocal;
				}
			}
		}
		if (IsLiveReference(h.hingePieceAddr, h.hingePiece)) {
			const auto* ref = reinterpret_cast<const RE::TESObjectREFR*>(h.hingePieceAddr);
			return FromNi(ref->GetPosition()) + DrawnMatrix(FromNi(ref->GetAngle())) * h.hingeLocal;
		}
		return a_t.pivot;
	}

	// A module's own turn as a rotation matrix, in the original frame. The panel's angles are read in ship
	// axes as the player sees them now (that is, after the turns of the parts above, a_above), or in the
	Mat3 Runtime::OwnTurn(const Target& a_t, const Mat3& a_above) const
	{
		// the drawn turn: the panel's angles in the engine's convention (an X angle of +30 tips the nose
		// down), so as a drawn rotation the transpose of the engine matrix of those angles
		const Mat3 off = OffsetMatrix(a_t.panel.angles).Transposed();
		if (a_t.panel.space == Space::kLocal) {
			// about the part's own axes: the columns of its drawn rotation (rootAngle is its engine matrix)
			return a_t.rootAngle.Transposed() * off * a_t.rootAngle;
		}
		return a_above.Transposed() * off * a_above;
	}

	// The registry entry a follow key names (see ModuleKey), or nullptr.
	const Runtime::Target* Runtime::Leader(const Target& a_t) const
	{
		if (a_t.followUid) {
			for (const auto& t : _registry) {
				if (t.uid == a_t.followUid) {
					return &t;
				}
			}
			return nullptr;
		}
		return RegistryByKey(a_t.followKey);
	}

	const Runtime::Target* Runtime::RegistryByKey(const std::string& a_key) const
	{
		if (a_key.empty()) {
			return nullptr;
		}
		for (const auto& t : _registry) {
			if (ModuleKey(t.formID) == a_key) {
				return &t;
			}
		}
		return nullptr;
	}

	// Where a module ends up: the turns of every module it follows, from the top of the chain down, each
	// about its own hinge in the original layout, then (with a_includeSelf) the module's own turn. Returned
	Runtime::Affine Runtime::ChainFor(std::uint32_t a_rootFormID, bool a_includeSelf) const
	{
		std::vector<const Target*> chain;
		const Target*              t = RegistryFind(a_rootFormID);
		if (a_includeSelf && t) {
			chain.push_back(t);
		}
		for (const Target* cur = t; cur && !cur->followKey.empty() && chain.size() < 64;) {
			cur = Leader(*cur);
			if (cur) {
				chain.push_back(cur);
			}
		}
		std::ranges::reverse(chain);
		Affine f;
		for (const auto* c : chain) {
			if (c->panel.angles.IsZero()) {
				continue;
			}
			const Mat3 q = OwnTurn(*c, f.r);
			const Vec3 p = OriginalHinge(*c);
			// f := f o H, H(x) = p + q (x - p)
			f.t = f.r * (p - q * p) + f.t;
			f.r = f.r * q;
		}
		return f;
	}

	// Writes a placement (from ChainFor) onto every piece of a module, plus the module's shift. The
	// reference data (what the game saves) and the 3D (what is drawn) are both written. Rotations: the
	// engine matrix of a reference's angle is the transpose of how it is drawn, so a turn R acts on it from
	// the right as R^T. What was written is remembered per piece, to spot a later reset by the builder.
	std::size_t Runtime::ApplyTransform(Target& a_t, const Affine& a_f, ApplyMode a_mode)
	{
		std::size_t moved = 0;
		for (auto& piece : a_t.pieces) {
			if (!piece.formID || !IsLiveReference(piece.address, piece.formID)) {
				continue;
			}
			auto* ref = reinterpret_cast<RE::TESObjectREFR*>(piece.address);
			// the part's size: each piece's place moves out from (or in to) the pivot, before the turn
			const float s = a_t.scale;
			const Vec3  scaled = a_t.pivot + (piece.position - a_t.pivot) * s;
			const bool  effect = piece.effect;
			if (game::IsReferenceVersion()) {
				SetRefScale100(ref, effect ? piece.scale100 : ScaledPercent(piece.scale100, s));
			}
			if (a_mode != ApplyMode::kLocal3D) {
				const Vec3 angle = AngleFromEngineMatrix(EngineMatrixFromAngle(piece.angle) * a_f.r.Transposed());
				const Vec3 pos = a_f(scaled) + a_t.offset;
				ref->data.angle = RE::NiPoint3{ angle.x, angle.y, angle.z };
				ref->data.location = RE::NiPoint3{ pos.x, pos.y, pos.z };
				if (piece.address == a_t.primary) {
					a_t.primaryNewAngle = angle;
				}
				if (_spAngleOffset >= 0) {
					if (const auto sp = FindExtra(ref, "ExtraStartingPosition")) {
						const float m = _spAngleDegrees ? kRadToDeg : 1.0f;
						float*      p = reinterpret_cast<float*>(sp + 0x20);
						float*      a = reinterpret_cast<float*>(sp + _spAngleOffset);
						p[0] = pos.x, p[1] = pos.y, p[2] = pos.z;
						a[0] = angle.x * m, a[1] = angle.y * m, a[2] = angle.z * m;
					}
				}
			}
			const auto obj = ref->Get3D();
			if (a_mode != ApplyMode::kRefOnly && piece.has3D && obj) {
				// the 3D sits a fixed way off the reference (the builder can keep a part's 3D in a space of
				// its own): turn the reference's position, and keep the 3D that same way off it
				const Vec3 off3D = piece.worldTranslate - piece.position;
				obj->local.scale = piece.localScale * s;  // effects too: their 3D (the reference keeps its own size)
				SetWorld(obj.get(), piece.worldRotate * a_f.r.Transposed(), a_f(scaled) + a_t.offset + off3D);
			}
			piece.applied = true;
			piece.rotPosition = FromNi(ref->GetPosition());
			piece.rotAngle = FromNi(ref->GetAngle());
			if (obj) {
				piece.rotWorldRotate = FromNi(obj->world.rotate);
				piece.rotWorldTranslate = FromNi(obj->world.translate);
			}
			++moved;
		}
		a_t.applied = true;
		a_t.appliedAtMs = NowMs();
		return moved;
	}

	// The solver: places every registered module from its captured original by the chain of hinges above
	// it, forgets modules that are back where they started, and tells the snap patches which references
	// are turned and how (so the builder's snapping sees turned parts the way they are drawn).
	void Runtime::Solve()
	{
		_solveDirty = false;
		// a module back at no turn picks its joint afresh when next turned
		for (auto& t : _registry) {
			if (t.panel.angles.IsZero()) {
				t.hingeKnown = false;
			}
		}
		// 2. place every registered module
		for (auto& t : _registry) {
			if (t.present) {
				ApplyTransform(t, ChainFor(t.formID, true), _applyMode);
			}
		}
		// 3. forget modules that are back in their original place for good
		std::erase_if(_registry, [&](const Target& t) {
			if (!t.panel.angles.IsZero() || t.Baked() || t.offset.Length() > 1e-4f || !t.nodeTurns.empty() || t.Scaled()) {
				return false;
			}
			const auto f = ChainFor(t.formID, false);
			return f.r.MaxAbsDiff(Mat3::Identity()) < 1e-5f && f.t.Length() < 1e-5f;
		});
		// 4. tell the snap patch which references are turned, and by how much
		{
			std::vector<snap::Turn> turns;
			for (const auto& t : _registry) {
				if (!t.present) {
					continue;
				}
				// the turn relative to how the builder holds the module
				const Mat3 rel = ChainFor(t.formID, true).r * t.bakedR.Transposed();
				const bool turned = rel.MaxAbsDiff(Mat3::Identity()) >= 1e-6f;
				if (!turned && t.offset.Length() < 1e-4f && t.nodeTurns.empty() && !t.Scaled()) {
					continue;
				}
				// every node of the whole module, in ship space (a piece's own template may hold only a few)
				struct ShipNode
				{
					Vec3           at;
					std::uintptr_t form;
					Vec3           dir;  // ship space
				};
				std::vector<ShipNode> moduleNodes;
				for (const auto& piece : t.pieces) {
					if (!rtti::IsA(reinterpret_cast<const void*>(piece.address), "TESObjectREFR")) {
						continue;
					}
					const auto* ref = reinterpret_cast<const RE::TESObjectREFR*>(piece.address);
					const Vec3  pos = FromNi(ref->GetPosition());
					const auto  a = ref->GetAngle();
					const Mat3  w = DrawnMatrix({ a.x, a.y, a.z });
					for (const auto& [id, n] : NodesOf(piece.address)) {
						if (!IsActiveNode(piece.formID, id)) {
							continue;  // not in use on this part (the template lists it for another flip)
						}
						// the game's own lookups: what the type check and the pair search see
						const auto form = GameNodeForm(piece.address, id);
						const auto at = GameNodePosition(piece.address, id);
						const Vec3 dir = w * GameNodeFacing(piece.address, id).value_or(Vec3{});
						// several nodes may share a spot (facing different ways, of different types)
						if (form && at && std::ranges::none_of(moduleNodes, [&](const ShipNode& m) {
								return (m.at - (pos + w * *at)).Length() < 0.01f && m.form == form && (m.dir - dir).Length() < 0.1f;
							})) {
							moduleNodes.push_back({ pos + w * *at, form, dir });
						}
					}
				}
				// each node faces away from the part's middle along the axis its record gives
				if (!moduleNodes.empty()) {
					Vec3 centre{};
					for (const auto& m : moduleNodes) {
						centre = centre + m.at;
					}
					centre = centre * (1.0f / static_cast<float>(moduleNodes.size()));
					for (auto& m : moduleNodes) {
						m.dir = snap::OrientFacing(m.dir, m.at - centre);
					}
				}
				const Affine chain = ChainFor(t.formID, true);
				for (const auto& piece : t.pieces) {
					snap::Turn turn{ piece.address, piece.formID, rel, {}, t.offset, turned };
					if (_applyMode != ApplyMode::kLocal3D) {
						// what ApplyTransform writes on the reference, and how the builder holds the piece
						const Mat3 orig = EngineMatrixFromAngle(piece.angle);
						turn.hasPose = true;
						turn.turnedR = EngineMatrixFromAngle(AngleFromEngineMatrix(orig * chain.r.Transposed()));
						turn.turnedPos = chain(t.pivot + (piece.position - t.pivot) * t.scale) + t.offset;
						turn.heldR = orig * t.bakedR.Transposed();
						turn.heldPos = t.bakedR * piece.position + t.bakedT;
					}
					if (rtti::IsA(reinterpret_cast<const void*>(piece.address), "TESObjectREFR") && !NodesOf(piece.address).empty()) {
						// each node in this piece's own frame, so the hook can compare it with the piece's node
						const auto* ref = reinterpret_cast<const RE::TESObjectREFR*>(piece.address);
						const Vec3  pos = FromNi(ref->GetPosition());
						const auto  a = ref->GetAngle();
						const Mat3  wt = DrawnMatrix({ a.x, a.y, a.z }).Transposed();
						for (const auto& n : moduleNodes) {
							turn.nodes.push_back({ wt * (n.at - pos), n.form, wt * n.dir });
						}
						// this piece's nodes the player pointed another way
						if (!t.nodeTurns.empty() && !turn.nodes.empty()) {
							Vec3 mid{};
							for (const auto& n : turn.nodes) {
								mid = mid + n.local;
							}
							mid = mid * (1.0f / static_cast<float>(turn.nodes.size()));
							const auto pieceBase = BaseFormID(reinterpret_cast<const RE::TESObjectREFR*>(piece.address));
							const auto pieceLocal = PieceLocal(t.ref, t.formID, piece.address, piece.formID);
							for (const auto& nt : t.nodeTurns) {
								// by reference, or by model and place in the module once the builder has rebuilt it
								if (!SamePiece(nt, piece.formID, pieceBase, pieceLocal)) {
									continue;
								}
								if (const auto local = GameNodePosition(piece.address, nt.node)) {
									const auto facing = GameNodeFacing(piece.address, nt.node);
									const Vec3 axis = facing && facing->Length() > 0.5f ? snap::OrientFacing(*facing, *local - mid) : snap::NodeAxis(*local - mid);
									if (axis.Length() > 0.5f) {
										turn.overrides.push_back({ *local, OffsetMatrix(nt.angles) * axis, axis });
									}
								}
							}
						}
					}
					turns.push_back(std::move(turn));
				}
			}
			snap::SetTurns(std::move(turns));
		}
		// 5. the selection's copy
		if (_target.captured && !_target.isNode) {
			if (const auto* t = RegistryFind(_target.formID)) {
				const auto panel = _target.panel;
				_target = *t;
				_target.panel = panel;
			}
		}
	}

	// =====================================================================================================
	// Builder screen, highlights, and parts placed onto turned parts
	// =====================================================================================================

	// Every 50 ms: reads which screen the builder is on (the u32 at SpaceshipEditorMenu + 0x1150; values
	// listed at the top of this file). Values above 64 are taken as "not a mode": on a game version where
	// the field has moved, nothing is hidden by mistake.
	void Runtime::ReadBuilderMode()
	{
		if (!_builderOpen.load(std::memory_order_acquire)) {
			_builderMode = 0;
			_builderModeKnown = false;
			return;
		}
		if (NowMs() < _builderModeAt) {
			return;
		}
		_builderModeAt = NowMs() + 50;
		auto* ui = RE::UI::GetSingleton();
		if (!ui) {
			return;
		}
		const auto    menu = ui->GetMenu(RE::BSFixedString(_builderMenu.c_str()));
		std::uint32_t mode = 0;
		const bool known =
			menu && rtti::SafeCopy(reinterpret_cast<std::uintptr_t>(menu.get()) + kBuilderModeOffset, &mode, sizeof(mode)) && mode <= 64;
		if (!known) {
			mode = 0;  // not readable or not a mode: assume building (nothing hidden)
		}
		_builderModeKnown = known;
		_builderModeSeenEditing = _builderModeSeenEditing || (known && mode == 1);
		if (mode != _builderMode) {
			if (Settings::Get().diagnostics) {
				REX::INFO("Builder mode {} -> {}{}", _builderMode, mode, mode == kAddPartMode ? " (add-part list: controls hidden)" : mode == kPaintMode ? " (paint screen: controls hidden)" : "");
			}
			_builderMode = mode;
		}
	}

	// Highlights every part listed in the right-click menu in its row's colour, using the game's own object
	// highlight (the one the console uses). The row under the cursor is drawn strongest, the others faint.
	void Runtime::ApplyTints()
	{
		for (const auto& t : _tinted) {
			const auto  rgb = PickRGB(t.colour);
			const float a = _tintHover == 0 ? 0.25f : (_tintHover == t.formID ? 0.6f : 0.04f);
			const float rgba[4]{ ((rgb >> 16) & 0xFF) / 255.0f, ((rgb >> 8) & 0xFF) / 255.0f, (rgb & 0xFF) / 255.0f, a };
			for (const auto p : t.pieces) {
				if (!rtti::IsA(reinterpret_cast<const void*>(p), "TESObjectREFR")) {
					continue;
				}
				if (const auto obj = reinterpret_cast<RE::TESObjectREFR*>(p)->Get3D()) {
					HighlightNode(obj.get(), rgba);
				}
			}
		}
	}

	// Takes every highlight off (a colour of all zeros removes it).
	void Runtime::ClearTints()
	{
		static constexpr float kOff[4]{ 0.0f, 0.0f, 0.0f, 0.0f };
		for (const auto& t : _tinted) {
			for (const auto p : t.pieces) {
				if (!rtti::IsA(reinterpret_cast<const void*>(p), "TESObjectREFR")) {
					continue;
				}
				if (const auto obj = reinterpret_cast<RE::TESObjectREFR*>(p)->Get3D()) {
					HighlightNode(obj.get(), kOff);
				}
			}
		}
		_tinted.clear();
		_tintHover = 0;
	}

	// Notes which modules the builder itself has just moved (the part being placed or dragged), by watching
	// their origins. The mod's own turns move modules too, so a turned module counts as moved by the
	void Runtime::TrackMoves()
	{
		const auto now = NowMs();
		for (const auto& c : _candidates) {
			if (c.isNode || !IsLiveReference(c.address, c.formID)) {
				continue;
			}
			const Vec3 p = FromNi(reinterpret_cast<const RE::TESObjectREFR*>(c.address)->GetPosition());
			auto [it, added] = _moveTrack.try_emplace(c.formID, MoveTrack{ p, 0 });
			if (!added && (it->second.pos - p).Length() > 0.01f) {
				// the mod's own turns move modules too: only the builder's moves count (a turned module
				// moved by the builder is away from where the mod last put it)
				const auto* t = RegistryFind(c.formID);
				const auto  root = t ? std::ranges::find(t->pieces, c.address, &Piece::address) : std::vector<Piece>::const_iterator{};
				if (!t || (root != t->pieces.end() && root->applied && (root->rotPosition - p).Length() > 0.01f)) {
					it->second.movedMs = now;
				}
				it->second.pos = p;
			}
		}
	}

	// A part snapped onto a turned part after it was turned must follow that turn:
	//   * Without the snap patches, the builder only lets it snap onto the turned part's nodes where they
	//     would be if the part were straight; the new part is adopted as it is and swings into line.
	//   * With the snap patches, it snaps onto the node where it now is, but the builder holds it straight.
	//     After a quarter turn that already fits. After any other turn it sits at an angle, so it is adopted:
	//     its original is where the node was before the turn, and the builder's placement is recorded as
	//     "baked" so that when the builder writes it back (every frame of a drag) nothing jumps.
	// Only the part just placed counts -- not a part the turned one was itself placed onto, and not one the
	// builder rebuilt (undo, redo).
	bool Runtime::AdoptLateAttachments()
	{
		const bool patched = snap::Installed();
		const auto now = NowMs();
		const auto movedRecently = [&](std::uint32_t a_id) {
			const auto it = _moveTrack.find(a_id);
			return it != _moveTrack.end() && it->second.movedMs && now - it->second.movedMs < 3000;
		};
		const auto axisAligned = [](const Mat3& a_m) {
			for (const auto& row : a_m.m) {
				for (const float v : row) {
					if (std::fabs(v) > 1e-3f && std::fabs(std::fabs(v) - 1.0f) > 1e-3f) {
						return false;
					}
				}
			}
			return true;
		};
		bool adopted = false;
		const std::size_t count = _registry.size();
		for (std::size_t i = 0; i < count; ++i) {
			if (!_registry[i].uid) {
				_registry[i].uid = _nextUid++;
			}
			const auto t = _registry[i];  // copy: the registry grows below
			if (t.panel.angles.IsZero() || !t.neighborsKnown || !_graph.contains(t.formID)) {
				continue;
			}
			const Affine chain = ChainFor(t.formID, true);
			if (patched && axisAligned(chain.r)) {
				continue;
			}
			const auto key = ModuleKey(t.formID);
			for (const auto n : _adj[t.formID]) {
				if (RegistryFind(n) || n == _graph[t.formID].parent) {
					continue;
				}
				const auto nkey = ModuleKey(n);
				if (nkey.empty() || std::ranges::find(t.neighborsAtTurn, nkey) != t.neighborsAtTurn.end()) {
					continue;
				}
				// only the part just placed onto the turned one follows; not a part the turned one was
				// placed onto, nor one the builder rebuilt (undo, redo)
				if (patched && (!movedRecently(n) || movedRecently(t.formID))) {
					continue;
				}
				for (const auto& c : _candidates) {
					if (c.formID != n) {
						continue;
					}
					Target nt;
					CaptureModule(nt, c, false);
					if (patched) {
						// it sits on the turned node: its original (as if the turned part were straight) is
						// where that node was before the turn
						const auto link = std::ranges::find_if(_nodeLinks, [&](const NodeLink& l) { return l.from == n && l.to == t.formID; });
						const auto turnedPiece = link == _nodeLinks.end() ? t.pieces.end() : std::ranges::find(t.pieces, link->toPiece, &Piece::formID);
						if (turnedPiece == t.pieces.end() || !IsLiveReference(turnedPiece->address, turnedPiece->formID)) {
							continue;
						}
						const auto local = GameNodePosition(turnedPiece->address, link->theirs);
						if (!local) {
							continue;
						}
						const auto* ref = reinterpret_cast<const RE::TESObjectREFR*>(turnedPiece->address);
						const auto [refPos, refRot] = PiecePlacement(ref);
						const Vec3  nodeNow = refPos - t.offset + refRot * *local;
						const Vec3  straight = chain.r.Transposed() * (nodeNow - chain.t);
						const Vec3  delta = straight - nodeNow;
						for (auto& p : nt.pieces) {
							if (!p.applied) {
								// what is there now is what the builder put there (so a later reset is told apart)
								p.applied = true;
								p.rotPosition = p.position;
								p.rotAngle = p.angle;
								p.rotWorldRotate = p.worldRotate;
								p.rotWorldTranslate = p.worldTranslate;
							}
							p.position = p.position + delta;
							p.worldTranslate = p.worldTranslate + delta;
						}
						nt.pivot = nt.pivot + delta;
						// the builder holds it where it was snapped (on the turned node): the original moved
						// by -delta. Recorded as baked, so whenever the builder writes that placement back
						// (as it does on every frame of a drag) it is read as this same original.
						nt.bakedR = Mat3::Identity();
						nt.bakedT = delta * -1.0f;
					}
					nt.captured = true;
					nt.present = true;
					nt.panel = {};
					nt.panel.step = _step;
					nt.panel.space = Space::kShip;
					nt.followKey = key;
					nt.followUid = t.uid;
					nt.uid = _nextUid++;
					REX::INFO("{} was snapped onto turned {}: it follows the turn", nt.label, t.label);
					_registry.push_back(std::move(nt));
					adopted = true;
					break;
				}
			}
		}
		return adopted;
	}

	// =====================================================================================================
	// Handing over to the overlay
	// =====================================================================================================

	// Copies everything the overlay needs into the FrameSnapshot: whether to draw at all (builder open, no
	// menu or add-part/paint/ship-selection screen over it), the camera, and the selected part -- where its
	// rings go, its panel values, its pivot, and each attachment node with the way it faces.
	void Runtime::Publish()
	{
		FrameSnapshot s;
		s.pickList = _pickList;
		s.pickListSerial = _pickListSerial;
		s.pickListAt = _pickListAt;
		s.synthClickSerial = _synthClickSerial;
		s.synthClickAt = _synthClickAt;
		s.floorStepGame = snap::GameFloorStep();
		s.builderOpen = _builderOpen.load(std::memory_order_acquire);
		// the add-part list, or the ship selection before the editor is entered (mode 0, when read). The
		// mode's place in the menu is known for 1.16.244; on another version it is trusted once it has
		// read as "editing" (1)
		const bool modeTrusted = _builderModeKnown && (game::IsReferenceVersion() || _builderModeSeenEditing);
		s.otherMenuOpen = !_overMenus.empty() || (modeTrusted && (_builderMode == kAddPartMode || _builderMode == kShipSelectMode || _builderMode == kPaintMode));
		s.builderMenu = _builderMenu;
		s.camera = _camera;
		s.cameraSource = _cameraSource;
		s.cameraCount = static_cast<int>(_cameras.size());
		s.candidateIndex = _candidateIndex;
		s.candidateCount = static_cast<int>(_candidates.size());
		s.applyMode = _applyMode;
		s.sticky = _sticky;
		s.overwriteCount = _overwrites;
		s.lastEvent = _lastEvent;

		if (s.builderOpen) {
			if (_target.captured) {
				if (const auto* obj = TargetObject()) {
					s.target.valid = true;
					// Stable id for the overlay: form ID for references, low address bits for nodes.
					s.target.formID = _target.isNode ? static_cast<std::uint32_t>(_target.ref >> 4) : _target.formID;
					s.target.label = _target.label;
					for (const auto& c : _candidates) {
						if (c.formID == _target.formID) {
							s.target.label = ModuleName(c);
						}
					}
					s.target.radius = obj->worldBound.radius > 0.01f ? obj->worldBound.radius : 2.0f;
					{
						// what the rings are drawn from, when the selection or its size changes
						static std::uint32_t lastForm = 0;
						static float         lastRadius = 0.0f;
						if (Settings::Get().diagnostics &&
							(_target.formID != lastForm || std::fabs(s.target.radius - lastRadius) > lastRadius * 0.2f + 0.5f)) {
							lastForm = _target.formID;
							lastRadius = s.target.radius;
							REX::INFO("Rings for {}: radius {:.2f} about ({:.2f} {:.2f} {:.2f}); 3D local scale {:.3f}, world scale {:.3f}, part scale {:.2f}",
								_target.label, s.target.radius, obj->worldBound.center.x, obj->worldBound.center.y, obj->worldBound.center.z,
								obj->local.scale, obj->world.scale, _target.scale);
						}
					}
					s.target.panel = _target.panel;
					s.target.offset = _target.offset;
					s.target.scale = _target.scale;
				s.target.scaleLocked = _target.hasInterior && !Settings::Get().scaleInteriors;
					if (_target.isNode) {
						s.target.center = FromNi(obj->worldBound.center);
						s.target.parentWorld = ParentWorld(obj);
						s.target.originalLocal = _target.originalLocal;
					} else {
						// Rings sit on the middle of the part as it is now (it still turns about its
						// hinge), in ship axes or the module's axes as it sits now.
						const Affine above = ChainFor(_target.formID, false);
						s.target.center = ChainFor(_target.formID, true)(_target.pivot);
						if (_target.primary && rtti::IsA(reinterpret_cast<const void*>(_target.primary), "TESObjectREFR")) {
							if (const auto primary3D = reinterpret_cast<RE::TESObjectREFR*>(_target.primary)->Get3D()) {
								s.target.center = FromNi(primary3D->worldBound.center);
							}
						}
						// a group: rings round all of it (its middle, and far enough out to take in every part)
						if (_groupLeader == _target.formID && _groupMembers.size() > 1) {
							std::vector<std::pair<Vec3, float>> bounds;
							for (const auto id : _groupMembers) {
								for (const auto& c : _candidates) {
									if (c.formID == id && c.primary && rtti::IsA(reinterpret_cast<const void*>(c.primary), "TESObjectREFR")) {
										if (const auto o = reinterpret_cast<const RE::TESObjectREFR*>(c.primary)->Get3D()) {
											bounds.emplace_back(FromNi(o->worldBound.center), o->worldBound.radius);
										}
										break;
									}
								}
							}
							if (bounds.size() > 1) {
								Vec3 mid{};
								for (const auto& b : bounds) {
									mid = mid + b.first;
								}
								mid = mid * (1.0f / static_cast<float>(bounds.size()));
								float r = 0.0f;
								for (const auto& b : bounds) {
									r = std::max(r, (b.first - mid).Length() + b.second);
								}
								s.target.center = mid;
								s.target.radius = r;
							}
						}
						s.target.parentWorld = Mat3::Identity();
						s.target.originalLocal = above.r * _target.rootAngle;
						// the point it turns about, where it is now (a shifted model turns about its shifted pivot)
						const Target& src = RegistryFind(_target.formID) ? *RegistryFind(_target.formID) : _target;
						s.target.hasPivot = true;
						s.target.pivot = ChainFor(_target.formID, true)(OriginalHinge(src)) + src.offset;
						const auto g = _graph.find(_target.formID);
						s.target.pivotNodeCount = static_cast<int>(PivotNodes().size());
						for (int i = 0; i < static_cast<int>(PivotNodes().size()); ++i) {
							const auto& n = PivotNodes()[static_cast<std::size_t>(i)];
							if (!IsLiveReference(n.piece, n.pieceFormID)) {
								continue;
							}
							const auto* ref = reinterpret_cast<const RE::TESObjectREFR*>(n.piece);
							const Mat3  w = DrawnMatrix(FromNi(ref->GetAngle()));
							TargetView::NodeView v;
							v.pos = FromNi(ref->GetPosition()) - src.offset + w * n.local;  // nodes stay put when the model is shifted
							const auto base = BaseFormID(ref);
							const auto local = PieceLocal(_target.ref, _target.formID, n.piece, n.pieceFormID);
							const auto turn = std::ranges::find_if(src.nodeTurns, [&](const Target::NodeTurn& x) {
								return x.node == n.id && SamePiece(x, n.pieceFormID, base, local);
							});
							if (turn != src.nodeTurns.end()) {
								v.turned = true;
								v.angles = turn->angles;
							}
							v.dir = (w * (OffsetMatrix(v.angles) * n.axis)).Normalized();
							v.frame = w;
							v.axis = n.axis;
							v.name = PivotNodeName(i);
							s.target.nodes.push_back(std::move(v));
						}
						s.target.pivotNodeName = PivotNodeName(src.panel.pivotNode);
						s.target.pivotHow = src.panel.pivotCentre                                                   ? "centre" :
						                    src.panel.pivotNode >= 0                                                 ? "node" :
						                    (src.pivotAtOrigin || g == _graph.end() || !g->second.hasHinge) ? "origin" :
						                                                                                      "joint";
					}
				}
			}
			if (Settings::Get().showDebugOverlay) {  // numbered part markers, and nodes the model check found off
				s.nodeMismatches = _nodeMismatches;
				const std::size_t limit = std::min<std::size_t>(_candidates.size(), 96);
				s.candidates.reserve(limit);
				for (std::size_t i = 0; i < limit; ++i) {
					if (const auto pos = CandidatePosition(_candidates[i])) {
						s.candidates.push_back({ *pos, static_cast<int>(i) });
					}
				}
			}
		}

		_publishedOpen = s.builderOpen;
		std::scoped_lock lock(_snapshotLock);
		_snapshot = std::move(s);
	}

	namespace
	{
		// =====================================================================================================
		// The ship model (used for checks and for drawing the attachment nodes)
		// =====================================================================================================

		// A node's record as the game's snap code reads it (Starfield.exe+0xA36480): position, then rotation in
		std::optional<std::pair<Vec3, Vec3>> GameNodeRecord(std::uintptr_t a_ref, std::uint32_t a_node)
		{
			static const auto fn = []() -> const float* (*)(const void*, std::uint32_t) {
				static constexpr std::uint8_t expect[] = { 0x89, 0x54, 0x24, 0x10, 0x53, 0x55, 0x57 };
				return std::memcmp(reinterpret_cast<const void*>(game::At(0xA36480)), expect, sizeof(expect)) == 0 ?
				           reinterpret_cast<const float* (*)(const void*, std::uint32_t)>(game::At(0xA36480)) :
				           nullptr;
			}();
			if (!fn || !rtti::IsA(reinterpret_cast<const void*>(a_ref), "TESObjectREFR")) {
				return std::nullopt;
			}
			const auto* base = SafeBase(reinterpret_cast<const RE::TESObjectREFR*>(a_ref));
			const auto  tmpl = base ? SnapTemplateOf(reinterpret_cast<std::uintptr_t>(base)) : 0;
			if (!tmpl) {
				return std::nullopt;
			}
			const float* p = fn(reinterpret_cast<const void*>(tmpl), a_node);
			if (!p || !rtti::IsReadable(reinterpret_cast<std::uintptr_t>(p), 24)) {
				return std::nullopt;
			}
			return std::pair{ Vec3{ p[0], p[1], p[2] }, Vec3{ p[3], p[4], p[5] } };
		}

		// A ship direction in words: fore/aft (Y), stbd/port (X), up/down (Z), or between axes.
		std::string DirName(Vec3 a_d)
		{
			const float ax = std::fabs(a_d.x), ay = std::fabs(a_d.y), az = std::fabs(a_d.z);
			const float big = std::max({ ax, ay, az });
			const char* name = big == ay ? (a_d.y > 0 ? "fore" : "aft") : big == ax ? (a_d.x > 0 ? "stbd" : "port") : (a_d.z > 0 ? "up" : "down");
			if (big < 0.5f) {
				return "none";
			}
			return big > 0.999f ? name : std::format("~{} ({:.2f} {:.2f} {:.2f})", name, a_d.x, a_d.y, a_d.z);
		}
	}

	// Rebuilds the ship model (game/ShipModel.h): every part, its pieces and every attachment node of each
	// piece, with where each is and which way it faces in the ship. Built from the references, their 3D, the
	void Runtime::BuildModel()
	{
		model::Ship ship;
		ship.builtMs = NowMs();
		// each node's link, looked up by (piece, node) instead of a pass over every link per node
		std::unordered_map<std::uint64_t, std::pair<std::uint32_t, std::uint32_t>> linkOf;
		linkOf.reserve(_rawLinks.size() * 2);
		for (const auto& l : _rawLinks) {
			linkOf.try_emplace(std::uint64_t(l.fromPiece) << 32 | l.mine, l.toPiece, l.theirs);
			linkOf.try_emplace(std::uint64_t(l.toPiece) << 32 | l.theirs, l.fromPiece, l.mine);
		}
		ship.fromTable = !_activeNodes.empty();
		std::uint64_t sig = 1469598103934665603ull;
		const auto    mix = [&](std::uint64_t v) { sig = (sig ^ v) * 1099511628211ull; };
		for (const auto& c : _candidates) {
			if (c.isNode || !IsLiveReference(c.address, c.formID) || !rtti::IsA(reinterpret_cast<const void*>(c.address), "TESObjectREFR")) {
				continue;
			}
			model::Part part;
			part.rootFormID = c.formID;
			part.partID = c.partID;
			part.hasPartID = c.hasPartID;
			part.label = c.label;
			const auto* root = reinterpret_cast<const RE::TESObjectREFR*>(c.address);
			part.pose = geom::RefPose(FromNi(root->GetPosition()), FromNi(root->GetAngle()));
			if (const auto* t = RegistryFind(c.formID); t && t->present) {
				part.shift = t->offset;
				part.turnedByMod = !t->panel.angles.IsZero() || !t->followKey.empty() || !t->nodeTurns.empty();
			}
			mix(c.formID);
			for (const auto address : c.pieces) {
				if (!rtti::IsA(reinterpret_cast<const void*>(address), "TESObjectREFR")) {
					continue;
				}
				const auto* ref = reinterpret_cast<const RE::TESObjectREFR*>(address);
				const auto  formID = ref->GetFormID();
				if (!IsLiveReference(address, formID)) {
					continue;
				}
				model::Piece piece;
				piece.ref = address;
				piece.formID = formID;
				piece.baseID = BaseFormID(ref);
				piece.primary = address == c.primary;
				piece.angle = FromNi(ref->GetAngle());
				piece.pose = geom::RefPose(FromNi(ref->GetPosition()), piece.angle);
				if (const auto live = snap::LivePose(address); live && live->reset) {
					// the builder holds it unturned this moment: where the mod has it
					piece.pose = { live->r.Transposed(), live->position };
					piece.angle = AngleFromEngineMatrix(live->r);
				}
				if (const auto obj = ref->Get3D()) {
					piece.has3D = true;
					piece.pose3D = { FromNi(obj->world.rotate).Transposed(), FromNi(obj->world.translate) };
					piece.offset3D = piece.pose3D.t - piece.pose.t;
					piece.boundCentre = FromNi(obj->worldBound.center) - piece.offset3D;
					piece.boundRadius = obj->worldBound.radius;
					_offset3DSeen.try_emplace(formID, piece.offset3D);
				}
				if (const auto it = _pieceTableIndex.find(formID); it != _pieceTableIndex.end() && part.tableIndex < 0) {
					part.tableIndex = it->second;
				}
				mix(formID);
				for (const auto& [id, n] : NodesOf(address)) {
					model::Node node;
					node.id = id;
					node.form = GameNodeForm(address, id);
					node.active = IsActiveNode(formID, id);
					if (const auto rec = GameNodeRecord(address, id)) {
						node.local = rec->first;
						node.recordRot = rec->second;
					} else {
						node.local = n.position;
						node.recordRot = n.rotation;
					}
					if (const auto link = linkOf.find(std::uint64_t(formID) << 32 | id); link != linkOf.end()) {
						node.linkPiece = link->second.first, node.linkNode = link->second.second;
					}
					mix((std::uint64_t(id) << 1) | std::uint64_t(node.active ? 1 : 0));
					piece.nodes.push_back(node);
				}
				std::ranges::sort(piece.nodes, {}, &model::Node::id);
				part.pieces.push_back(std::move(piece));
			}
			model::Derive(part);
			ship.parts.push_back(std::move(part));
		}
		// how far apart each linked pair of nodes is now (only the diagnostics' model check uses it)
		if (Settings::Get().diagnostics) {
			for (auto& part : ship.parts) {
				for (auto& piece : part.pieces) {
					for (auto& n : piece.nodes) {
						if (n.linkPiece) {
							if (const auto* other = ship.NodeOf(n.linkPiece, n.linkNode)) {
								n.linkGap = (other->world - n.world).Length();
							}
						}
					}
				}
			}
		}
		ship.generation = sig;
		const bool changed = ship.generation != _model.generation;
		_model = std::move(ship);
		if (changed && Settings::Get().diagnostics) {
			std::size_t pieces = 0, links = 0;
			for (const auto& p : _model.parts) {
				pieces += p.pieces.size();
				for (const auto& piece : p.pieces) {
					links += std::ranges::count_if(piece.nodes, [](const model::Node& n) { return n.linkPiece != 0; });
				}
			}
			REX::INFO("Ship model: {} parts, {} pieces, {} nodes ({} in use{}), {} node links", _model.parts.size(), pieces,
				_model.NodeCount(false), _model.NodeCount(true), _model.fromTable ? "" : ", builder part table not read: all counted", links);
		}
	}

	// Diagnostics: the model against the game. For every node in use, where the game's snap code puts
	// it and which way it faces there; for every piece, how its 3D is turned against its reference and
	// whether its 3D has moved off its reference since it was first seen. Logs what changed since the
	// last check.
	void Runtime::CheckModel()
	{
		_nodeMismatches.clear();
		std::map<std::string, std::string> issues;
		std::size_t                        nodesChecked = 0, piecesChecked = 0, noSnapView = 0;
		for (const auto& part : _model.parts) {
			for (const auto& piece : part.pieces) {
				const std::string where = std::format("{} piece {:08X}", part.label, piece.formID);
				if (piece.has3D) {
					++piecesChecked;
					const float rot = geom::RotationDiffDeg(piece.pose.r, piece.pose3D.r);
					if (rot > 1.0f) {
						issues[std::format("{:08X} 3D turn", piece.formID)] = std::format("{}: 3D is turned {:.1f} deg off its reference", where, rot);
					}
					const auto [seen, fresh] = _offset3DSeen.try_emplace(piece.formID, piece.offset3D);
					const float drift = (piece.offset3D - seen->second).Length();
					if (!fresh && drift > 0.01f) {
						issues[std::format("{:08X} 3D offset", piece.formID)] = std::format(
							"{}: 3D has moved {:.3f} m off its reference since first seen (offset ({:.2f} {:.2f} {:.2f}) -> ({:.2f} {:.2f} {:.2f}))", where,
							drift, seen->second.x, seen->second.y, seen->second.z, piece.offset3D.x, piece.offset3D.y, piece.offset3D.z);
					}
				}
				for (const auto& n : piece.nodes) {
					if (!n.active) {
						continue;
					}
					++nodesChecked;
					const auto at = snap::SnapCodeNode(piece.ref, n.local);
					const auto ahead = snap::SnapCodeNode(piece.ref, n.local + n.facing);
					if (!at || !ahead) {
						++noSnapView;
						continue;
					}
					const std::string key = std::format("{:08X}/{}", piece.formID, n.id);
					const float       gap = (*at - n.world).Length();
					const Vec3        snapFacing = *ahead - *at;
					const float       turn = geom::AngleDeg(snapFacing, n.worldFacing);
					if (gap > 0.05f || turn > 1.0f) {
						_nodeMismatches.push_back(n.world);  // a red mark on the debug overlay
					}
					if (gap > 0.01f || turn > 1.0f) {
						issues[key] = std::format("{} node {}: model at ({:.2f} {:.2f} {:.2f}) facing {}; snap code at ({:.2f} {:.2f} {:.2f}) facing {} ({:.3f} m, {:.1f} deg apart)",
							where, n.id, n.world.x, n.world.y, n.world.z, DirName(n.worldFacing), at->x, at->y, at->z, DirName(snapFacing), gap, turn);
					}
					if (n.linkPiece && n.linkGap > 0.05f) {
						issues[key + " link"] = std::format("{} node {}: linked to {:08X} node {}, which is {:.2f} m away", where, n.id, n.linkPiece, n.linkNode, n.linkGap);
					}
				}
			}
		}
		std::size_t logged = 0;
		for (const auto& [key, text] : issues) {
			const auto it = _modelIssues.find(key);
			if ((it == _modelIssues.end() || it->second != text) && logged++ < 40) {
				REX::INFO("MODEL CHECK: {}", text);
			}
		}
		for (const auto& [key, text] : _modelIssues) {
			if (!issues.contains(key) && logged++ < 40) {
				REX::INFO("MODEL CHECK ok again: {}", text);
			}
		}
		_modelIssues = std::move(issues);
		const auto summary = std::format("{} nodes, {} pieces checked; {} differ{}", nodesChecked, piecesChecked, _modelIssues.size(),
			noSnapView ? std::format(" ({} nodes without a snap-code view)", noSnapView) : std::string());
		if (summary != _modelSummary) {
			_modelSummary = summary;
			REX::INFO("MODEL CHECK: {}", summary);
		}
	}

	// Writes the whole ship model to the log (debug dump key).
	void Runtime::DumpModel(std::string_view a_why) const
	{
		REX::INFO("Ship model ({}): {} parts, {} nodes in use", a_why, _model.parts.size(), _model.NodeCount(true));
		for (const auto& part : _model.parts) {
			const Vec3 a = AngleFromEngineMatrix(part.pose.r.Transposed()) * kRadToDeg;
			REX::INFO("  PART {} table {} at ({:.2f} {:.2f} {:.2f}) angle ({:.1f} {:.1f} {:.1f}) size {:.2f} x {:.2f} x {:.2f} m{}{}", part.label, part.tableIndex,
				part.pose.t.x, part.pose.t.y, part.pose.t.z, a.x, a.y, a.z, part.boxMax.x - part.boxMin.x, part.boxMax.y - part.boxMin.y,
				part.boxMax.z - part.boxMin.z, part.turnedByMod ? " TURNED" : "",
				part.shift.Length() > 1e-4f ? std::format(" shifted ({:.2f} {:.2f} {:.2f})", part.shift.x, part.shift.y, part.shift.z) : std::string());
			for (const auto& piece : part.pieces) {
				const Vec3 pa = piece.angle * kRadToDeg;
				REX::INFO("    piece {:08X} base {:08X}{} in part at ({:.2f} {:.2f} {:.2f}) angle ({:.1f} {:.1f} {:.1f}) bound r {:.2f}{}", piece.formID, piece.baseID,
					piece.primary ? " MAIN" : "", piece.local.x, piece.local.y, piece.local.z, pa.x, pa.y, pa.z, piece.boundRadius,
					piece.has3D ? std::format(" 3D offset ({:.2f} {:.2f} {:.2f})", piece.offset3D.x, piece.offset3D.y, piece.offset3D.z) : " no 3D");
				for (const auto& n : piece.nodes) {
					if (!n.active) {
						continue;
					}
					REX::INFO("      node {} at ({:.2f} {:.2f} {:.2f}) rec ({:.0f} {:.0f} {:.0f}) faces {} -> ship ({:.2f} {:.2f} {:.2f}) {}{}", n.id, n.local.x, n.local.y,
						n.local.z, n.recordRot.x, n.recordRot.y, n.recordRot.z, DirName(n.facing), n.world.x, n.world.y, n.world.z, DirName(n.worldFacing),
						n.linkPiece ? std::format(" linked {:08X}/{} gap {:.2f}", n.linkPiece, n.linkNode, n.linkGap) : std::string());
				}
			}
		}
	}

	// Diagnostics only (research): logs the selected part's entry in the builder's part table in full when
	// first seen, then each change, marking any floats that match the part's position or angle. This is
	// how the table's layout above was worked out; it is kept to re-check the layout after game updates.
	void Runtime::WatchPartEntry()
	{
		constexpr std::size_t kSize = 0x1E0;
		if (!_snapModules || !_target.captured || _target.isNode || _entryLogs > 400) {
			return;
		}
		const auto* part = _model.PartOf(_target.formID);
		if (!part || part->tableIndex < 0) {
			return;
		}
		Vec mods{};
		if (!ReadVec(_snapModules + 0xA30, kSize, 4000, mods)) {
			return;
		}
		const auto at = mods.begin + static_cast<std::uintptr_t>(part->tableIndex) * kSize;
		if (at + kSize > mods.end) {
			return;
		}
		std::vector<std::uint8_t> now(kSize);
		if (!rtti::SafeCopy(at, now.data(), kSize)) {
			return;
		}
		// what to look for: each piece's reference and 3D position, and its angle (radians and degrees)
		struct Want
		{
			Vec3        v;
			std::string name;
		};
		std::vector<Want> want;
		for (const auto& piece : part->pieces) {
			if (!piece.primary && piece.formID != part->rootFormID) {
				continue;
			}
			const std::string who = piece.primary ? "main" : "root";
			want.push_back({ piece.pose.t, who + " ref pos" });
			want.push_back({ piece.angle, who + " ref angle (rad)" });
			want.push_back({ piece.angle * kRadToDeg, who + " ref angle (deg)" });
			if (piece.has3D) {
				want.push_back({ piece.pose3D.t, who + " 3D pos" });
			}
		}
		const auto tag = [&](std::size_t a_off, const std::uint8_t* a_bytes) {
			std::string out;
			if (a_off + 12 > kSize) {
				return out;
			}
			float f[3];
			std::memcpy(f, a_bytes + a_off, 12);
			for (const auto& w : want) {
				if (std::fabs(f[0] - w.v.x) < 0.01f && std::fabs(f[1] - w.v.y) < 0.01f && std::fabs(f[2] - w.v.z) < 0.01f &&
					(std::fabs(w.v.x) + std::fabs(w.v.y) + std::fabs(w.v.z)) > 0.05f) {
					out += " = " + w.name;
				}
			}
			return out;
		};
		// the builder's own record of which parts are joined (Y+0xC60: start of each entry's run in the
		// list at Y+0xC48 of neighbouring entry indices); what decides "connected" for it
		{
			std::uintptr_t offs = 0, list = 0;
			std::string    adj;
			if (rtti::SafeReadPtr(_snapModules + 0xC60, offs) && rtti::SafeReadPtr(_snapModules + 0xC48, list) && offs && list) {
				std::int32_t range[2]{};
				if (rtti::SafeCopy(offs + static_cast<std::uintptr_t>(part->tableIndex) * 4, range, 8) && range[0] >= 0 && range[1] >= range[0] &&
					range[1] - range[0] < 64) {
					for (auto k = range[0]; k < range[1]; ++k) {
						std::int32_t n = -1;
						(void)rtti::SafeCopy(list + static_cast<std::uintptr_t>(k) * 4, &n, 4);
						std::string name = "?";
						for (const auto& other : _model.parts) {
							if (other.tableIndex == n) {
								name = other.label;
							}
						}
						adj += std::format(" [{}] {};", n, name);
					}
				}
				std::uint8_t flag = 0;
				(void)rtti::SafeCopy(at + 0x111, &flag, 1);
				adj = std::format("flag111 {}, joined to{}", flag, adj.empty() ? " nothing" : adj);
			}
			if (adj != _entryAdjacency || _entryWatchFor != _target.formID) {
				_entryAdjacency = adj;
				REX::INFO("PART JOINS {} (table {}): {}", part->label, part->tableIndex, adj);
			}
		}
		const bool fresh = _entryWatchFor != _target.formID || _entryWatchAt != at || _entryPrev.size() != kSize;
		if (fresh) {
			_entryWatchFor = _target.formID;
			_entryWatchAt = at;
			++_entryLogs;
			REX::INFO("PART ENTRY {} (table {} at {:X}):", part->label, part->tableIndex, at);
			for (std::size_t off = 0; off < kSize; off += 16) {
				std::uint32_t u[4];
				float         f[4];
				std::memcpy(u, now.data() + off, 16);
				std::memcpy(f, now.data() + off, 16);
				std::string tags;
				for (std::size_t k = 0; k < 16; k += 4) {
					if (const auto t = tag(off + k, now.data()); !t.empty()) {
						tags += std::format(" [+{:X}{}]", off + k, t);
					}
				}
				REX::INFO("  +{:03X}: {:08X} {:08X} {:08X} {:08X} | {:.3g} {:.3g} {:.3g} {:.3g}{}", off, u[0], u[1], u[2], u[3], f[0], f[1], f[2], f[3], tags);
			}
			// one level down: pointers in the entry whose targets hold the part's position
			for (std::size_t off = 0; off + 8 <= kSize; off += 8) {
				std::uintptr_t ptr = 0;
				std::memcpy(&ptr, now.data() + off, 8);
				if (ptr < 0x10000 || (ptr & 3) || !rtti::IsReadable(ptr, 0x200)) {
					continue;
				}
				std::vector<std::uint8_t> target(0x200);
				if (!rtti::SafeCopy(ptr, target.data(), target.size())) {
					continue;
				}
				for (std::size_t k = 0; k + 12 <= target.size(); k += 4) {
					float f[3];
					std::memcpy(f, target.data() + k, 12);
					for (const auto& w : want) {
						if (w.name.find("pos") != std::string::npos && std::fabs(f[0] - w.v.x) < 0.01f && std::fabs(f[1] - w.v.y) < 0.01f &&
							std::fabs(f[2] - w.v.z) < 0.01f && w.v.Length() > 0.05f) {
							REX::INFO("  [+{:X}] -> {:X} +{:X} = {}", off, ptr, k, w.name);
						}
					}
				}
			}
			_entryPrev = std::move(now);
			return;
		}
		// what changed since the last look
		std::string changes;
		int         count = 0;
		for (std::size_t off = 0; off < kSize; off += 4) {
			if (std::memcmp(now.data() + off, _entryPrev.data() + off, 4) != 0) {
				std::uint32_t a, b;
				float         fa, fb;
				std::memcpy(&a, _entryPrev.data() + off, 4);
				std::memcpy(&b, now.data() + off, 4);
				std::memcpy(&fa, &a, 4);
				std::memcpy(&fb, &b, 4);
				if (count++ < 24) {
					changes += std::format(" +{:X}: {:08X}->{:08X} ({:.3g}->{:.3g}){}", off, a, b, fa, fb, tag(off, now.data()));
				}
			}
		}
		if (count) {
			++_entryLogs;
			model::Piece main;
			for (const auto& piece : part->pieces) {
				if (piece.primary) {
					main = piece;
				}
			}
			REX::INFO("PART ENTRY {} changed ({} words; ref ({:.2f} {:.2f} {:.2f}), 3D ({:.2f} {:.2f} {:.2f})):{}", part->label, count, main.pose.t.x,
				main.pose.t.y, main.pose.t.z, main.pose3D.t.x, main.pose3D.t.y, main.pose3D.t.z, changes);
			_entryPrev = std::move(now);
		}
	}

	// Snapping onto a node that an off-angle turn has raised or lowered moves the held part up or down: the
	// builder moves the part's references, but the model it shows (kept in a space of its own) stays at the
	// height it was dragged at. Dragging only ever moves that model sideways, so once nothing is held, a
	// model whose height has come apart from its reference's is put back level with it.
	void Runtime::KeepModelsAtHeight()
	{
		if (snap::HeldCount() != 0) {
			return;
		}
		for (const auto& part : _model.parts) {
			for (const auto& piece : part.pieces) {
				if (!piece.has3D) {
					continue;
				}
				const auto seen = _offset3DSeen.find(piece.formID);
				if (seen == _offset3DSeen.end()) {
					continue;
				}
				const float dz = piece.offset3D.z - seen->second.z;
				if (std::fabs(dz) < 0.01f || std::fabs(dz) > 6.0f || !IsLiveReference(piece.ref, piece.formID)) {
					continue;
				}
				const auto obj = reinterpret_cast<RE::TESObjectREFR*>(piece.ref)->Get3D();
				if (!obj) {
					continue;
				}
				SetWorld(obj.get(), FromNi(obj->world.rotate), FromNi(obj->world.translate) - Vec3{ 0.0f, 0.0f, dz });
				REX::INFO("{}: piece {:08X}'s model was {:.2f} m off its height; put level with it", part.label, piece.formID, dz);
			}
		}
	}

	// A part turned in an earlier session is read back as its turn plus its unturned layout, with the turn
	// undone about its origin (the saved game holds nothing more). Turned again about its joint, that layout
	// would land somewhere else, so the turn is undone about the joint instead (the joint does not move under
	void Runtime::FixInferredHinge(Target& a_t)
	{
		if (!a_t.inferred || a_t.hingeKnown || a_t.panel.pivotCentre || a_t.panel.pivotNode >= 0) {
			return;
		}
		const auto g = _graph.find(a_t.formID);
		const auto root = std::ranges::find(a_t.pieces, a_t.ref, &Piece::address);
		if (a_t.pivotAtOrigin || g == _graph.end() || !g->second.hasHinge || root == a_t.pieces.end() ||
			!IsLiveReference(g->second.hingePieceAddr, g->second.hingePiece)) {
			a_t.hingeKnown = true;  // no joint known: it turns about its origin, as it was read back
			a_t.hingeRel = {};
			return;
		}
		const auto& h = g->second;
		const auto [pos, rot] = PiecePlacement(reinterpret_cast<const RE::TESObjectREFR*>(h.hingePieceAddr));
		const Vec3 joint = pos + rot * h.hingeLocal;
		// the root's engine matrix is Q^T for the drawn turn Q: (I - Q^T) (joint - origin) moves the
		// layout undone about the origin to the one undone about the joint
		const Mat3 qt = EngineMatrixFromAngle(root->rotAngle);
		const Vec3 v = joint - a_t.pivot;
		const Vec3 delta = v - qt * v;
		for (auto& piece : a_t.pieces) {
			piece.position = piece.position + delta;
			piece.worldTranslate = piece.worldTranslate + delta;
		}
		a_t.pivot = a_t.pivot + delta;
		a_t.hingeKnown = true;
		a_t.hingeRel = joint - a_t.pivot;
		REX::INFO("{}: turned in an earlier session; turns on its joint ({:.2f} {:.2f} {:.2f}), layout moved ({:.2f} {:.2f} {:.2f}) to match", a_t.label,
			joint.x, joint.y, joint.z, delta.x, delta.y, delta.z);
	}

	// Follows the builder's own selection: the snap patches see the builder object, whose selection list
	// holds the part-table entries of the parts being moved. Whenever that list changes, its first part
	// becomes our selection. (The list is empty after a click without a drag, so clicks are still handled by
	void Runtime::FollowBuilderSelection()
	{
		// several parts selected (Ctrl-click): the builder's selection list; otherwise the parts it carries
		auto sel = snap::SelectionList();
		if (!sel || sel->size() < 2) {
			if (sel && sel->size() < 2 && _groupSize > 1) {
				// the multi-selection ended
				_groupLeader = 0;
				_groupTops.clear();
				_groupMembers.clear();
				_groupSize = 0;
				_builderSelection.clear();
			}
			sel = snap::SelectedEntries();
		}
		if (!sel || _candidates.empty() || _model.parts.empty()) {
			return;
		}
		if (!_builderSelectionKnown) {
			_builderSelectionKnown = true;
			REX::INFO("Following the builder's own selection");
		}
		// (a group dropped by a click on one of its parts is taken up again while the builder still has it)
		if (*sel == _builderSelection && (sel->size() < 2 || _groupLeader != 0)) {
			return;
		}
		_builderSelection = *sel;
		if (sel->empty()) {
			return;  // the list only holds parts being moved: a click without a drag leaves it empty
		}
		// the parts selected, by module root form ID
		std::vector<std::uint32_t> members;
		for (const int index : *sel) {
			for (const auto& part : _model.parts) {
				if (part.tableIndex == index && part.rootFormID &&
					std::ranges::any_of(_candidates, [&](const Candidate& c) { return c.formID == part.rootFormID && !c.isNode; })) {
					members.push_back(part.rootFormID);
				}
			}
		}
		if (members.empty()) {
			if (Settings::Get().diagnostics) {
				REX::INFO("Builder selection {} not matched to a module yet", [&] { std::string l; for (const int i : *sel) { l += std::format(" {}", i); } return l; }());
			}
			return;
		}
		// Several picked up together (a double-click group): they turn as one piece. The part turned is the
		// group's top -- the one joined to the rest of the ship (its parent in the snap tree is outside the
		// group) -- so the group turns about that joint, and everything else in it (and anything attached
		// further out) follows. Several tops (the group touches the ship in several places): the one
		// nearest the root of the tree; the others follow it.
		std::uint32_t leader = members.front();
		std::ranges::sort(members);
		members.erase(std::unique(members.begin(), members.end()), members.end());
		if (members.size() > 1) {
			const auto inGroup = [&](std::uint32_t a_id) { return std::ranges::find(members, a_id) != members.end(); };
			const auto depth = [&](std::uint32_t a_id) {
				int d = 0;
				for (auto g = _graph.find(a_id); g != _graph.end() && g->second.parent && d < 256; g = _graph.find(g->second.parent)) {
					++d;
				}
				return d;
			};
			std::vector<std::uint32_t> tops;
			for (const auto id : members) {
				const auto g = _graph.find(id);
				if (g == _graph.end() || !g->second.parent || !inGroup(g->second.parent)) {
					tops.push_back(id);
				}
			}
			if (!tops.empty()) {
				leader = *std::ranges::min_element(tops, {}, depth);
			}
			// every other part of the group follows the leader (with whatever hangs off them)
			std::vector<std::uint32_t> others;
			for (const auto id : members) {
				if (id != leader) {
					others.push_back(id);
				}
			}
			for (const auto& c : _candidates) {
				if (c.formID == leader && !c.isNode) {
					SelectModule(c.address, std::format("group of {}, turned about its middle", members.size()));
					break;
				}
			}
			_groupLeader = leader;
			_groupMembers = members;
			_groupSize = members.size();
			// parts of the group already in the registry (turned, shifted, scaled) are made to follow the
			// leader now; the rest are taken in when the group is first turned
			if (_target.formID == leader && _target.panel.angles.IsZero()) {
				if (auto* reg = RegistryFind(leader)) {
					if (!reg->uid) {
						reg->uid = _nextUid++;
					}
					_target.uid = reg->uid;
				} else if (!_target.uid) {
					_target.uid = _nextUid++;
				}
				const auto key = ModuleKey(leader);
				for (const auto id : others) {
					auto* t = RegistryFind(id);
					if (t && !key.empty() && t->followUid != _target.uid && (t->followKey.empty() || std::ranges::find(members, [&] {
							const Target* l = Leader(*t);
							return l ? l->formID : 0u;
						}()) == members.end())) {
						t->followKey = key;
						t->followUid = _target.uid;
					}
				}
			}
			_groupTops = std::move(others);
			// the group turns about its middle: the middle of its parts' models
			if (_target.formID == leader && _target.panel.angles.IsZero()) {
				Vec3        sum{};
				std::size_t n = 0;
				for (const auto id : members) {
					for (const auto& c : _candidates) {
						if (c.formID != id || !c.primary || !rtti::IsA(reinterpret_cast<const void*>(c.primary), "TESObjectREFR")) {
							continue;
						}
						if (const auto obj = reinterpret_cast<const RE::TESObjectREFR*>(c.primary)->Get3D()) {
							sum = sum + FromNi(obj->worldBound.center);
							++n;
						}
						break;
					}
				}
				if (n) {
					const Vec3 middle = sum * (1.0f / static_cast<float>(n));
					_target.hingeKnown = true;
					_target.hingeRel = middle - _target.pivot;
					if (auto* reg = RegistryFind(leader)) {
						reg->hingeKnown = true;
						reg->hingeRel = middle - reg->pivot;
					}
					REX::INFO("Group of {} selected: turns about its middle ({:.2f} {:.2f} {:.2f})", members.size(), middle.x, middle.y, middle.z);
				}
			}
			return;
		}
		for (const auto& c : _candidates) {
			if (c.formID == leader && !c.isNode) {
				SelectModule(c.address, "builder selection");
				return;
			}
		}
		if (Settings::Get().diagnostics) {
			REX::INFO("Builder selection {} not matched to a module yet", [&] { std::string l; for (const int i : *sel) { l += std::format(" {}", i); } return l; }());
		}
	}

	// True while the builder is remaking the ship (undo, redo, a reload of the blueprint). Undo and redo
	// rebuild every part: first the old references are reset and the table emptied, a few hundred ms later
	// the new ones appear. Capturing turns in between picks up half torn-down parts and then has to do it all
	// again. The sign: the table's size changes, or at least half its entries (and at least 4) now hold
	// different references than 50 ms ago. Dragging one part changes one entry, so it does not count.
	// Captures wait until the table has been still for kSettleMs.
	bool Runtime::BuilderRebuilding()
	{
		constexpr std::uint64_t kSettleMs = 250;
		Vec mods{};
		std::vector<std::uint32_t> now;
		if (_snapModules && ReadVec(_snapModules + 0xA30, 0x1E0, 4000, mods)) {
			now.reserve((mods.end - mods.begin) / 0x1E0);
			for (auto e = mods.begin; e < mods.end; e += 0x1E0) {
				Vec           pieces{};
				std::uint32_t handle = 0;
				if (!ReadVec(e + 0x148, 16, 5000, pieces) || pieces.begin == pieces.end || !rtti::SafeCopy(pieces.begin, &handle, 4)) {
					handle = 0;
				}
				now.push_back(handle);
			}
		}
		if (!now.empty() && !_tableHandles.empty()) {
			std::size_t changed = 0;
			const std::size_t n = std::min(now.size(), _tableHandles.size());
			for (std::size_t i = 0; i < n; ++i) {
				changed += now[i] != _tableHandles[i] ? 1 : 0;
			}
			const auto zeroes = static_cast<std::size_t>(std::ranges::count(now, 0u));
			const bool rebuilt = std::max(now.size(), _tableHandles.size()) - n > 1 || (changed >= 4 && changed * 2 >= n) ||
			                     zeroes * 2 >= now.size();
			if (rebuilt) {
				if (NowMs() >= _rebuildSettleUntil && !_rebuildWaitingForParts) {
					_rebuildSeenMs = NowMs();
					if (Settings::Get().diagnostics) {
						REX::INFO("Builder is rebuilding the ship ({} of {} table entries changed); turns are re-captured once it settles", changed, n);
					}
				}
				_rebuildSettleUntil = NowMs() + kSettleMs;
				_rebuildWaitingForParts = true;
			}
		}
		_tableHandles = std::move(now);
		if (NowMs() < _rebuildSettleUntil) {
			return true;
		}
		// still settled: also wait for the parts list to be read again (until then it names the old,
		// half torn-down references), but never more than 3 s
		if (_rebuildWaitingForParts) {
			if (_lastPartsMs > _rebuildSettleUntil - kSettleMs || NowMs() - _rebuildSeenMs > 3000) {
				_rebuildWaitingForParts = false;
			} else {
				return true;
			}
		}
		return false;
	}

	// Number of entries in the builder's part table (0 while it is not known).
	std::size_t Runtime::TableSize() const
	{
		Vec mods{};
		return _snapModules && ReadVec(_snapModules + 0xA30, 0x1E0, 4000, mods) ? (mods.end - mods.begin) / 0x1E0 : 0;
	}

	// Checks the modules found by BuildModules against the builder's own part table, once it is known. The
	// table is the list of parts the game itself works with, vanilla or modded, each entry listing one
	// part's references. Grouping by Part ID and creation order can merge or miss parts that some mods build
	// differently (models not called SMOD_, pieces not created in order) and can take in props that are not
	// parts at all. So: a group holding pieces of several entries is split, entries no group holds become
	// parts, and groups holding no entry's piece are dropped.
	void Runtime::ReconcileWithTable(const std::vector<std::uintptr_t>& a_refs, std::vector<Candidate>& a_parts)
	{
		Vec mods{};
		if (!_snapModules || !ReadVec(_snapModules + 0xA30, 0x1E0, 4000, mods) || mods.begin == mods.end) {
			return;
		}
		// each entry's pieces, and which entry each reference is in
		std::vector<std::vector<std::uintptr_t>>        entries;
		std::unordered_map<std::uintptr_t, std::size_t> owner;
		for (auto e = mods.begin; e < mods.end; e += 0x1E0) {
			Vec pieces{};
			std::vector<std::uintptr_t> list;
			if (ReadVec(e + 0x148, 16, 5000, pieces)) {
				for (auto p = pieces.begin; p < pieces.end; p += 16) {
					std::uint32_t handle = 0;
					if (!rtti::SafeCopy(p, &handle, 4) || !handle) {
						continue;
					}
					const auto ref = RE::BSPointerHandle<RE::TESObjectREFR>(handle).get();
					if (ref) {
						const auto address = reinterpret_cast<std::uintptr_t>(ref.get());
						owner.try_emplace(address, entries.size());
						list.push_back(address);
					}
				}
			}
			entries.push_back(std::move(list));
		}
		// origin markers (base 0x3B) are not listed: each joins the entry whose piece sits on it
		std::vector<std::uintptr_t> markers;
		for (const auto r : a_refs) {
			if (BaseFormID(reinterpret_cast<const RE::TESObjectREFR*>(r)) == 0x3B) {
				markers.push_back(r);
			}
		}

		const auto make = [&](std::vector<std::uintptr_t> a_pieces, std::size_t a_entry) -> std::optional<Candidate> {
			Candidate c;
			float     best = -1.0f;
			for (const auto p : a_pieces) {
				const auto* ref = reinterpret_cast<const RE::TESObjectREFR*>(p);
				const auto  obj = ref->Get3D();
				const auto* base = SafeBase(ref);
				const auto  cls = base ? rtti::ClassName(base) : std::string{};
				if (obj && BaseFormID(ref) != 0x3B && cls != "BGSProjectedDecal" && cls != "TESObjectLIGH") {
					c.models.push_back(p);
					// the entry's first piece is the one its nodes are counted on: the module's own model
					const float score = obj->worldBound.radius + (p == entries[a_entry].front() ? 1e6f : 0.0f);
					if (score > best) {
						best = score;
						c.primary = p;
					}
				}
				if (!c.hasPartID) {
					if (const auto id = PartIDOf(ref)) {
						c.partID = *id;
						c.hasPartID = true;
					}
				}
			}
			if (!c.primary) {
				return std::nullopt;
			}
			// the origin marker at the main model, if any: the module's root (what the rest keys on)
			const Vec3 at = FromNi(reinterpret_cast<const RE::TESObjectREFR*>(c.primary)->GetPosition());
			std::uintptr_t root = 0;
			for (const auto p : a_pieces) {
				if (BaseFormID(reinterpret_cast<const RE::TESObjectREFR*>(p)) == 0x3B) {
					root = p;
				}
			}
			if (!root) {
				for (const auto m : markers) {
					if (!owner.contains(m) && (FromNi(reinterpret_cast<const RE::TESObjectREFR*>(m)->GetPosition()) - at).Length() < 0.05f) {
						root = m;
						a_pieces.insert(a_pieces.begin(), m);
						owner[m] = a_entry;
						break;
					}
				}
			}
			c.pieces = std::move(a_pieces);
			c.address = root ? root : c.primary;
			c.formID = reinterpret_cast<const RE::TESObjectREFR*>(c.address)->GetFormID();
			c.isNode = false;
			const auto obj = reinterpret_cast<const RE::TESObjectREFR*>(c.primary)->Get3D();
			c.radius = obj ? obj->worldBound.radius : 1.0f;
			c.label = std::format("{} part {} [{:08X}]", obj ? NodeName(obj.get()) : std::string("?"), c.hasPartID ? std::to_string(c.partID) : "new", c.formID);
			return c;
		};

		std::vector<Candidate>  out;
		std::vector<bool>       covered(entries.size(), false);
		std::size_t             dropped = 0, split = 0, added = 0;
		for (auto& c : a_parts) {
			std::map<std::size_t, std::vector<std::uintptr_t>> byEntry;
			std::vector<std::uintptr_t>                       loose;
			for (const auto p : c.pieces) {
				if (const auto it = owner.find(p); it != owner.end()) {
					byEntry[it->second].push_back(p);
				} else {
					loose.push_back(p);
				}
			}
			if (byEntry.empty()) {
				++dropped;  // a prop: no module of the builder's
				continue;
			}
			if (byEntry.size() == 1) {
				covered[byEntry.begin()->first] = true;
				out.push_back(std::move(c));
				continue;
			}
			// several modules taken as one: one each (the loose pieces, the marker among them, go with
			// the module holding the group's main model)
			++split;
			const auto mainEntry = owner.contains(c.primary) ? owner[c.primary] : byEntry.begin()->first;
			for (auto& [entry, pieces] : byEntry) {
				if (covered[entry]) {
					continue;
				}
				if (entry == mainEntry) {
					pieces.insert(pieces.begin(), loose.begin(), loose.end());
				}
				if (auto m = make(pieces, entry)) {
					covered[entry] = true;
					out.push_back(std::move(*m));
				}
			}
		}
		// modules no group found
		for (std::size_t i = 0; i < entries.size(); ++i) {
			if (covered[i] || entries[i].empty()) {
				continue;
			}
			if (auto m = make(entries[i], i)) {
				out.push_back(std::move(*m));
				++added;
			}
		}
		if (dropped || split || added) {
			REX::INFO("Modules checked against the builder's part table ({} entries): {} props dropped, {} merged groups split, {} modules added; {} modules",
				entries.size(), dropped, split, added, out.size());
		}
		a_parts = std::move(out);
	}

	// The name shown for a part in the right-click list and the panel (computed once per part).
	std::string Runtime::ModuleName(const Candidate& a_c)
	{
		if (const auto it = _moduleNames.find(a_c.formID); it != _moduleNames.end()) {
			return it->second;  // a guess is tried again by RefreshModuleNames
		}
		return ComputeModuleName(a_c);
	}

	// Names any part not named yet (called once a second).
	void Runtime::RefreshModuleNames()
	{
		if (!_snapModules) {
			return;
		}
		for (const auto& c : _candidates) {
			if (!c.isNode && !_moduleNameFinal.contains(c.formID)) {
				ComputeModuleName(c);
			}
		}
	}

	// A readable name from the part's model file name ("SFBGS050_SMOD_Cockpit_Nova_TBD" -> "Cockpit Nova
	// TBD"); a part whose root model has no name of its own ("Export_Root") takes its first named piece's.
	// (The names shown in the game's part info window could not be located in memory reliably, so model
	std::string Runtime::ComputeModuleName(const Candidate& a_c)
	{
		const auto readable = [](std::string a_model) {
			for (const std::string_view prefix : { "SFBGS050_", "SFBGS", "Qualic_", "SMOD_", "smod_", "EMOD_", "emod_" }) {
				if (a_model.starts_with(prefix)) {
					a_model.erase(0, prefix.size());
				}
			}
			if (a_model == "Export_Root") {
				a_model.clear();
			}
			std::ranges::replace(a_model, '_', ' ');
			const auto first = a_model.find_first_not_of(' ');
			return first == std::string::npos ? std::string() : a_model.substr(first);
		};
		std::string name = readable(a_c.label.substr(0, a_c.label.find(" part ")));
		for (const auto p : a_c.pieces) {
			if (!name.empty()) {
				break;
			}
			if (rtti::IsA(reinterpret_cast<const void*>(p), "TESObjectREFR")) {
				if (const auto obj = reinterpret_cast<RE::TESObjectREFR*>(p)->Get3D()) {
					name = readable(NodeName(obj.get()));
				}
			}
		}
		if (name.empty()) {
			name = std::format("Unnamed part {}", a_c.hasPartID ? std::to_string(a_c.partID) : std::format("{:08X}", a_c.formID));
		}
		_moduleNames[a_c.formID] = name;
		_moduleNameFinal.insert(a_c.formID);
		return name;
	}
}
