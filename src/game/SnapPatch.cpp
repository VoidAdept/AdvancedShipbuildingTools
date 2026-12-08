// =====================================================================================================
// SnapPatch.cpp -- teaching the builder's snapping about turned and shifted parts
// =====================================================================================================
//
// The builder's snap code assumes every part sits in one of its own orientations. When the mod turns a
// part to some other angle, the snap code would still look for that part's attachment nodes where they
// would be if the part were straight, judge which nodes may mate by the way they faced before the turn,
// and place new parts as if no turn existed. This file patches the builder's code at a handful of
// places so it sees turned (and shifted) parts as they are drawn. Parts the mod has not touched always
// get exactly the game's own answer.
//
// THE PATCHES (each one is checked byte for byte before it is written; one that does not match the
// expected code is skipped with a warning, so a game update cannot make the mod patch the wrong place)
//   1. Nearest free node      the node-position lookup in the "nearest free node" finder returns the
//                             node rotated by the part's turn (RotatedNodePosition).
//   2. Node type check        in the attachment-pair search, the types of a turned part's nodes are
//                             read for the way each node now faces (CompatibleHook).
//   2b. Builder object        the second pair search is hooked only to learn the builder object (its
//                             selection list and part table) and, with diagnostics, to count checks.
//   2c. Other type checks     every other call of the node type check (found by scanning the code; the
//                             add-part menu's filter among them) answers yes with "any node type" on
//                             while the builder is open (OtherCompatHook).
//   3. Alignment              the placement of a part snapped onto a turned node is recomputed so the
//                             two nodes really meet (AlignHook).
//   5. Reference rotation     the snap code's own calls of "rotation of a reference" return the matrix
//                             in the convention the snap code uses (SnapMatrix).
//   5d. Node taken?           whether a node of a turned/shifted part is taken is the mod's answer,
//                             from where the nodes are now (NodeTakenHook).
//   6. Reference position     where the snap code reads a reference's position, a shifted model reads
//                             as unshifted, so its nodes stay put (SnapPositionXY / SnapPositionZ).
//   7. Snap distance          the pair search's distance threshold can be scaled (g_distScale2).
//   8. Snap step              the final distance check measures sideways only for pairs with an
//                             off-angle turn, so a part held level can reach a node a tilt raised.
//   Floor step (separate)     R / F: the builder's floor change is called with the player's step.
//
// HOW A PATCH IS WRITTEN
//   Most patches replace a 5-byte CALL with a call to a small machine-code stub allocated in the SFSE
//   trampoline (memory within 2 GB of the game, so a 32-bit relative call reaches it). The stub saves
//   the registers the hook needs (e.g. which references the search is comparing), then jumps to a C++
//   function. Byte sequences are spelled out with their assembly in comments next to them.
//
// THREADING
//   The hooks run on the game thread, inside the builder's own code, many times a frame. The set of
//   turns they consult is swapped in whole by SetTurns (an atomic shared_ptr), so they never lock.
#include "game/SnapPatch.h"
#include "core/ShipGeometry.h"

#include "probe/Rtti.h"
#include "Settings.h"
#include "game/GameAddress.h"
#include "game/Status.h"

#include <fstream>

#include <intrin.h>
#include <set>
#include <tuple>

namespace sac::snap
{
	namespace
	{
		// A reference's angle (radians) as the mod's vector type.
		Vec3 FromNiAngle(const RE::TESObjectREFR* a_ref)
		{
			const auto a = a_ref->GetAngle();
			return { a.x, a.y, a.z };
		}

		using TurnMap = std::unordered_map<std::uintptr_t, Turn>;

		std::atomic<bool>                         g_installed{ false };
		// read on every position, matrix and type lookup of the pair search: no lock to take
		std::atomic<std::shared_ptr<const TurnMap>> g_turns{ std::make_shared<const TurnMap>() };
		std::atomic<bool>                           g_diag{ false };
		// Experimental "any node type": every node type mates with every other; only the distance decides.
		std::atomic<bool>                           g_anyType{ false };
		std::atomic<bool>                           g_typeHooked{ false };  // the main pair search's type check is ours
		std::atomic<bool>                           g_inBuilder{ false };  // the ship builder is open (other callers are gated on it)
		using NodeFn = const float* (*)(void* a_template, std::uint32_t a_node);
		NodeFn g_nodePosition = nullptr;
		using CompatFn = bool (*)(void* a_nodeA, void* a_nodeB);
		CompatFn g_compatible = nullptr;
		// registers of the pair search at the type check (game thread): RBX = reference of the first
		// part's piece, RDI = reference of the second's
		struct PairRegs
		{
			std::uintptr_t rbx{ 0 };
			std::uintptr_t rdi{ 0 };
		};
		PairRegs                 g_pair;
		// registers of the alignment (Starfield.exe+0x495B60) at its call of the node-frame solver:
		// R14 = reference of the part being placed, RSI = reference of the part it attaches to
		struct AlignRegs
		{
			std::uintptr_t r14{ 0 };
			std::uintptr_t rsi{ 0 };
		};
		AlignRegs g_align;
		using AlignFn = float* (*)(float* a_out, const float* a_nodeA, const float* a_nodeB, const float* a_xfB);
		AlignFn g_alignSolve = nullptr;
		using RefMatrixFn = float* (*)(const void* a_ref, float* a_out);
		RefMatrixFn g_refMatrix = nullptr;  // Starfield.exe+0xB3D160: a reference's rotation, rows at +0/+0x10/+0x20
		using RefScaleFn = float (*)(const void* a_ref);
		RefScaleFn g_refScale = nullptr;  // Starfield.exe+0xB380B0
		std::atomic<int> g_alignFixes{ 0 };
		RefMatrixFn      g_refMatrixOriginal = nullptr;  // relocated prologue + jump back
		std::atomic<bool> g_anyTurns{ false };
		// snap sensitivity: the distance check compares squared distances, so the scale is squared;
		// read by the generated stub, hence a plain float
		alignas(16) float  g_distScale2 = 1.0f;
		std::atomic<float> g_facingCos{ std::cos(18.0f * kDegToRad) };
		
		// The current set of turned pieces (by reference address). Lock-free: the whole set is replaced at once.
		std::shared_ptr<const TurnMap> Turns()
		{
			return g_turns.load(std::memory_order_acquire);
		}

		// Called in place of the node-position lookup, with the part's reference (from RDI) in R8.
		const float* RotatedNodePosition(void* a_template, std::uint32_t a_node, std::uintptr_t a_ref)
		{
			const float* p = g_nodePosition(a_template, a_node);
			if (!p) {
				return p;
			}
			const auto turns = Turns();
			const auto it = turns->find(a_ref);
			if (it == turns->end() || reinterpret_cast<const RE::TESObjectREFR*>(a_ref)->GetFormID() != it->second.formID) {
				return p;
			}
			thread_local float out[4]{};
			const Vec3         v = it->second.rotation * Vec3{ p[0], p[1], p[2] };
			out[0] = v.x;
			out[1] = v.y;
			out[2] = v.z;
			return out;
		}
	}

	namespace
	{
		// The turn recorded for a reference, if it is still the same reference (the builder reuses addresses).
		const Turn* FindTurn(const TurnMap& a_map, std::uintptr_t a_ref)
		{
			const auto it = a_map.find(a_ref);
			if (it == a_map.end() || reinterpret_cast<const RE::TESObjectREFR*>(a_ref)->GetFormID() != it->second.formID) {
				return nullptr;
			}
			return &it->second;
		}

		std::atomic<std::uint64_t> g_liveFixes{ 0 };
		std::atomic<std::uint64_t> g_activity{ 0 };  // snap searches and snap moves: a part is being placed or moved  // reads of a turned part the builder had reset, turned back

		// A turned piece's placement as the mod has it: the reference as it is if it still holds the
		// mod's turn; if it holds the builder's own placement (the builder rewrites turned parts while
		// something is dragged), the mod's turn put back on it, moved by however far the builder has
		// moved the piece. Anything else (the mod has not caught up with a change yet): as it is.
		LivePlacement LiveOf(const Turn& a_turn, const void* a_ref)
		{
			const auto* ref = reinterpret_cast<const RE::TESObjectREFR*>(a_ref);
			const auto* f = reinterpret_cast<const float*>(reinterpret_cast<std::uintptr_t>(a_ref) + 0x8C);
			const Vec3  p{ f[0], f[1], f[2] };
			const Mat3  now = EngineMatrixFromAngle(FromNiAngle(ref));
			if (!a_turn.hasPose || now.MaxAbsDiff(a_turn.turnedR) < 2e-3f || now.MaxAbsDiff(a_turn.heldR) >= 2e-3f) {
				return { now, p, false };
			}
			g_liveFixes.fetch_add(1, std::memory_order_relaxed);
			// (engine matrices map world to the piece; ReapplyTurn works with the drawn ones, their transposes)
			const auto live = geom::ReapplyTurn({ a_turn.turnedR.Transposed(), a_turn.turnedPos }, { a_turn.heldR.Transposed(), a_turn.heldPos },
				{ now.Transposed(), p });
			return { live.r.Transposed(), live.t, true };
		}

		// A turn that is not a whole number of quarter turns about the ship's axes.
		bool OffAxis(const Mat3& a_m)
		{
			for (int i = 0; i < 3; ++i) {
				for (int j = 0; j < 3; ++j) {
					const float v = std::fabs(a_m.m[i][j]);
					if (v > 0.02f && v < 0.98f) {
						return true;
					}
				}
			}
			return false;
		}

		// Which way a node faces on its part, as an axis of the part (0..5 = +X -X +Y -Y +Z -Z), from
		// where it sits relative to the middle of all the part's nodes; -1 when it sits in the middle.
		int AxisOf(Vec3 a_v)
		{
			const float ax = std::fabs(a_v.x), ay = std::fabs(a_v.y), az = std::fabs(a_v.z);
			const float big = std::max({ ax, ay, az });
			if (big < 0.25f || big < 0.6f * a_v.Length()) {
				return -1;
			}
			if (big == ax) {
				return a_v.x > 0 ? 0 : 1;
			}
			if (big == ay) {
				return a_v.y > 0 ? 2 : 3;
			}
			return a_v.z > 0 ? 4 : 5;
		}

		const char* AxisName(int a_axis);
	}

	// (Public wrappers around the geometry helpers in core/ShipGeometry.h; see SnapPatch.h.)
	Vec3 NodeFacing(Vec3 a_rotDeg) noexcept
	{
		return geom::RecordFacing(a_rotDeg);
	}

	Vec3 OrientFacing(Vec3 a_facing, Vec3 a_fromMiddle) noexcept
	{
		return geom::OrientFacing(a_facing, a_fromMiddle);
	}

	Vec3 NodeAxis(Vec3 a_v) noexcept
	{
		return geom::AxisFromMiddle(a_v);
	}

	namespace
	{
		// "stbd", "port", "fore", "aft", "up", "down" for AxisOf's 0..5 (for the log).
		const char* AxisName(int a_axis)
		{
			static constexpr const char* names[] = { "stbd", "port", "fore", "aft", "up", "down" };
			return a_axis >= 0 && a_axis < 6 ? names[a_axis] : "middle";
		}

		// For a node on a turned part: the node forms whose type rules apply where it now faces. A node
		// still facing the way it did keeps its own; a node the turn has swung round takes the type of
		// the part's node that faced that way before the turn (a fore node turned to face up mates
		// like the part's top node). Empty when no node of the part faced that way.
		struct Facing
		{
			int                         before{ -1 };
			int                         now{ -1 };
			std::vector<std::uintptr_t> forms;
		};

		// Which node types apply to a turned part's node, for any turn about any axes. The type rules
		// are written for parts in the builder's own orientation, so look at the pair as if the
		// partner's turn (if it has one) were undone: the node then faces some direction e in the ship.
		// Its type is that of the part's node that faced e before the turn (a fore node turned to face
		// up mates like the part's top node; a turn about the node's own facing keeps its type). A
		// node that would face between the part's nodes, or sits in the part's middle, matches none.
		// The node a record describes: where it sits and the way it faces (nodes can share a spot).
		bool SameNode(const NodeOverride& a_o, Vec3 a_local, Vec3 a_facing)
		{
			return (a_o.local - a_local).Length() < 0.01f && (a_o.from.Length() < 0.5f || a_o.from.Dot(a_facing) > 0.99f);
		}

		// The node types that apply to one node of a turned piece (see the comment on Facing above). A node
		// that faces the same way relative to its partner as before keeps its own type; otherwise it takes the
		// type of whichever node of the part faced that way before the turn (within the angle tolerance).
		Facing FacingOf(const Turn& a_turn, const RE::TESObjectREFR* a_ref, std::uintptr_t a_form, Vec3 a_local, Vec3 a_rotDeg, const Mat3& a_partnerTurn)
		{
			Facing     f;
			const Mat3 rel = a_partnerTurn.Transposed() * a_turn.rotation;
			Vec3 mid{};
			for (const auto& n : a_turn.nodes) {
				mid = mid + n.local;
			}
			if (!a_turn.nodes.empty()) {
				mid = mid * (1.0f / static_cast<float>(a_turn.nodes.size()));
			}
			const Vec3 natural = OrientFacing(NodeFacing(a_rotDeg), a_local - mid);
			const auto over = std::ranges::find_if(a_turn.overrides, [&](const NodeOverride& o) { return SameNode(o, a_local, natural); });
			const bool overridden = over != a_turn.overrides.end();
			if (!overridden && rel.MaxAbsDiff(Mat3::Identity()) < 1e-3f) {
				f.forms.push_back(a_form);  // turned exactly like its partner, node as it was: as the builder has them
				return f;
			}
			if (a_turn.nodes.empty()) {
				return f;
			}
			const Mat3 now = LiveOf(a_turn, a_ref).r.Transposed();  // as drawn
			const Mat3 before = a_turn.rotation.Transposed() * now;      // as the builder had it
			// which way the node faces now, in the ship, seen with the partner's turn undone (the way its
			// record says it faces; the player may have pointed it another way)
			const Vec3 dLocal = overridden ? over->dir.Normalized() : natural;
			if (dLocal.Length() < 0.5f) {
				return f;  // a node in the part's middle faces no way in particular
			}
			const Vec3 e = a_partnerTurn.Transposed() * (now * dLocal);
			f.before = AxisOf(before * dLocal);
			f.now = AxisOf(e);
			// its type: that of the part's node that faced e before any turn
			const float cosTol = g_facingCos.load(std::memory_order_relaxed);
			for (const auto& n : a_turn.nodes) {
				const Vec3 axis = n.dir.Length() > 0.5f ? n.dir : NodeAxis(n.local - mid);
				if (axis.Length() > 0.5f && (before * axis).Dot(e) > cosTol && std::ranges::find(f.forms, n.form) == f.forms.end()) {
					f.forms.push_back(n.form);
				}
			}
			return f;
		}

		struct Decision
		{
			std::uintptr_t formA, formB;
			bool           result;
		};
		std::vector<Decision> g_decisions;  // logged once each (game thread)
		std::atomic<std::uint32_t> g_measureGen{ 0 };

		// measurement: how often each pair search's type check runs, and what it answers
		struct Counters
		{
			std::atomic<std::uint64_t> mainCalls{ 0 }, mainTurned{ 0 }, mainVanillaYes{ 0 }, mainYes{ 0 }, mainNear{ 0 }, mainNearYes{ 0 };
			std::atomic<std::uint64_t> secondCalls{ 0 }, secondYes{ 0 };
		};
		Counters g_count;

		std::atomic<std::uintptr_t> g_builderObject{ 0 };  // r13 in the second pair search: its this

		// Every other call of the node type check (found by scanning the game's code): among them the add-part
		// menu's choice of which parts fit the selected node. With "any node type" on, and only while the ship
		// builder is open, each gets "yes"; otherwise the game's own answer. Each call site is logged the
		// first time it runs, so the log shows which ones the builder's menus use.
		struct OtherSite
		{
			std::uintptr_t    returnAt{ 0 };
			std::uint32_t     rva{ 0 };
			std::atomic<bool> seen{ false };
		};
		constexpr std::size_t           kMaxOtherSites = 64;
		std::array<OtherSite, kMaxOtherSites> g_otherSites;
		std::size_t                     g_otherCount = 0;  // written once at install, before any call

		bool OtherCompatHook(void* a_nodeA, void* a_nodeB)
		{
			const auto ret = reinterpret_cast<std::uintptr_t>(_ReturnAddress());
			const bool any = g_anyType.load(std::memory_order_relaxed) && g_inBuilder.load(std::memory_order_relaxed);
			for (std::size_t i = 0; i < g_otherCount; ++i) {
				auto& site = g_otherSites[i];
				if (site.returnAt == ret) {
					if (!site.seen.exchange(true, std::memory_order_relaxed)) {
						REX::INFO("Node type check: first call from Starfield.exe+0x{:X}{}", site.rva, any ? " (any node type: answered yes)" : "");
					}
					break;
				}
			}
			return any || g_compatible(a_nodeA, a_nodeB);
		}

		// the second pair search (Starfield.exe+0x48A730) keeps vanilla rules; counted only
		bool SecondCompatHook(void* a_nodeA, void* a_nodeB)
		{
			const bool r = g_anyType.load(std::memory_order_relaxed) || g_compatible(a_nodeA, a_nodeB);
			if (!g_diag.load(std::memory_order_relaxed)) {
				return r;
			}
			g_count.secondCalls.fetch_add(1, std::memory_order_relaxed);
			if (r) {
				g_count.secondYes.fetch_add(1, std::memory_order_relaxed);
			}
			return r;
		}

		// The type check of the attachment-pair search. Parts the mod has not turned get the vanilla
		// answer. For a turned part the node types are read for the way each node now faces, so a
		// fore node turned to face up no longer mates with aft nodes, and mates where a top node would.
		// The distance check right after the type check scales its threshold by g_distScale2: farther for
		// a pair with a turned part (a part held level cannot reach a node a tilt has moved up or down).
		float           g_baseDist2 = 1.0f;

		// Patch 2: called in place of the game's "may these two node types mate?" in the pair search. The stub
		// has stored the two pieces' references (RBX, RDI); the two node records are read from the search's
		// stack frame. Untouched parts get the game's answer.
		bool CompatibleHook(void* a_nodeA, void* a_nodeB, std::uintptr_t a_callerRsp)
		{
			g_activity.fetch_add(1, std::memory_order_relaxed);
			g_distScale2 = g_baseDist2;
			// experimental: any node mates with any node (equipment, top / bottom / side nodes...); the
			// distance check right after this is all that decides
			if (g_anyType.load(std::memory_order_relaxed)) {
				return true;
			}
			const bool vanilla = g_compatible(a_nodeA, a_nodeB);
			const auto turns = Turns();
			if (turns->empty()) {
				return vanilla;
			}
			const auto refA = g_pair.rbx;  // pairs with node A (record at caller RSP+0x70)
			const auto refB = g_pair.rdi;  // pairs with node B (record at caller RSP+0x158)
			const Turn* tA = FindTurn(*turns, refA);
			const Turn* tB = FindTurn(*turns, refB);
			if (!tA && !tB) {
				return vanilla;
			}
			std::uintptr_t recA = 0, recB = 0;
			std::memcpy(&recA, reinterpret_cast<const void*>(a_callerRsp + 0x70), 8);
			std::memcpy(&recB, reinterpret_cast<const void*>(a_callerRsp + 0x158), 8);
			float na[6]{}, nb[6]{};  // position, rotation (degrees)
			if (!recA || !recB || IsBadReadPtr(reinterpret_cast<const void*>(recA), 24) || IsBadReadPtr(reinterpret_cast<const void*>(recB), 24)) {
				return vanilla;
			}
			std::memcpy(na, reinterpret_cast<const void*>(recA), 24);
			std::memcpy(nb, reinterpret_cast<const void*>(recB), 24);
			const auto* ra = reinterpret_cast<const RE::TESObjectREFR*>(refA);
			const auto* rb = reinterpret_cast<const RE::TESObjectREFR*>(refB);
			const auto  formA = reinterpret_cast<std::uintptr_t>(a_nodeA);
			const auto  formB = reinterpret_cast<std::uintptr_t>(a_nodeB);
			// the types of the turned side's node as seen with the partner's turn undone; the other side
			// keeps its own
			const Mat3 none = Mat3::Identity();
			const auto hasOverride = [](const Turn* t, const float* n) {
				if (!t) {
					return false;
				}
				Vec3 mid{};
				for (const auto& m : t->nodes) {
					mid = mid + m.local;
				}
				if (!t->nodes.empty()) {
					mid = mid * (1.0f / static_cast<float>(t->nodes.size()));
				}
				const Vec3 facing = OrientFacing(NodeFacing({ n[3], n[4], n[5] }), Vec3{ n[0], n[1], n[2] } - mid);
				return std::ranges::any_of(t->overrides, [&](const NodeOverride& o) { return SameNode(o, { n[0], n[1], n[2] }, facing); });
			};
			// the side whose node is read anew: one the player re-pointed, else the turned one (A first)
			const bool   useA = tA && (hasOverride(tA, na) || !hasOverride(tB, nb));
			const Facing fa = useA ? FacingOf(*tA, ra, formA, { na[0], na[1], na[2] }, { na[3], na[4], na[5] }, tB ? tB->rotation : none) :
			                         Facing{ -1, -1, { formA } };
			const Facing fb = useA ? Facing{ -1, -1, { formB } } :
			                         FacingOf(*tB, rb, formB, { nb[0], nb[1], nb[2] }, { nb[3], nb[4], nb[5] }, tA ? tA->rotation : none);
			bool result = false;
			for (const auto x : fa.forms) {
				for (const auto y : fb.forms) {
					if (x == formA && y == formB ? vanilla : g_compatible(reinterpret_cast<void*>(x), reinterpret_cast<void*>(y))) {
						result = true;
					}
				}
			}
			// where the two nodes are, as the distance check right after this sees them
			const auto placeOf = [](const Turn* t, const RE::TESObjectREFR* r) -> LivePlacement {
				if (t) {
					return LiveOf(*t, r);
				}
				const auto p = r->GetPosition();
				return { EngineMatrixFromAngle(FromNiAngle(r)), Vec3{ p.x, p.y, p.z }, false };
			};
			const auto la = placeOf(tA, ra);
			const auto lb = placeOf(tB, rb);
			const Vec3 wa = la.position + la.r.Transposed() * Vec3{ na[0], na[1], na[2] };  // drawn
			const Vec3 wb = lb.position + lb.r.Transposed() * Vec3{ nb[0], nb[1], nb[2] };
			// The builder keeps a dragged part at one height, so it cannot bring a node up or down to one an
			// off-angle turn has lifted or lowered (a 30 degree tilt moves a node 4 m out by 2 m). For a pair
			// with such a turn, the distance check measures across only (height up to 3 m ignored); the
			// placement then lifts the part so the nodes meet.
			bool acrossOnly = false;
			if (result && ((tA && OffAxis(tA->rotation)) || (tB && OffAxis(tB->rotation)))) {
				const Vec3  d = wb - wa;
				const float across2 = d.x * d.x + d.y * d.y;
				if (std::fabs(d.z) < 3.0f) {
					g_distScale2 = g_baseDist2 * std::min(400.0f, d.Dot(d) / std::max(across2, 1e-4f));
					acrossOnly = true;
				}
			}
			if (!g_diag.load(std::memory_order_relaxed)) {
				return result;
			}
			// measurement (diagnostics only): counts, and each distinct decision between nodes close together once
			g_count.mainTurned.fetch_add(1, std::memory_order_relaxed);
			if (vanilla) {
				g_count.mainVanillaYes.fetch_add(1, std::memory_order_relaxed);
			}
			if (result) {
				g_count.mainYes.fetch_add(1, std::memory_order_relaxed);
			}
			const bool isNear = (wb - wa).Length() < 8.0f;
			if (isNear) {
				g_count.mainNear.fetch_add(1, std::memory_order_relaxed);
				if (result) {
					g_count.mainNearYes.fetch_add(1, std::memory_order_relaxed);
				}
			}
			static std::mutex logLock;
			std::scoped_lock  lock(logLock);
			// log a pair each time it comes at least 0.4 m closer than when last logged
			struct Seen
			{
				std::uintptr_t recA, recB;
				float          gap;
			};
			static std::vector<Seen> seen;
			static std::uint32_t     seenGen = 0;
			if (seenGen != g_measureGen.load(std::memory_order_relaxed)) {
				seenGen = g_measureGen.load(std::memory_order_relaxed);
				seen.clear();
				g_decisions.clear();  // a new builder session logs afresh
			}
			const float              gap = (wb - wa).Length();
			auto                     it = std::ranges::find_if(seen, [&](const Seen& x) { return x.recA == recA && x.recB == recB; });
			const bool               closer = it == seen.end() ? true : gap < it->gap - 0.4f;
			if (isNear && closer && g_alignFixes.load() < 100000 && seen.size() < 2000 && g_decisions.size() < 400) {
				if (it == seen.end()) {
					seen.push_back({ recA, recB, gap });
				} else {
					it->gap = gap;
				}
				g_decisions.push_back({ formA, formB, result });
				std::uint32_t flagA = 0, flagB = 0;
				std::memcpy(&flagA, reinterpret_cast<const void*>(formA + 0x154), 4);
				std::memcpy(&flagB, reinterpret_cast<const void*>(formB + 0x154), 4);
				// which way the partner wants a node to face: the directions (as the turned part had them
				// before the turn) of the turned part's nodes whose type it accepts
				std::string accepts;
				const Turn* t = tA && !tB ? tA : (tB && !tA ? tB : nullptr);
				if (t && !t->nodes.empty()) {
					const auto* tref = t == tA ? ra : rb;
					const auto  other = t == tA ? formB : formA;
					Vec3        mid{};
					for (const auto& n : t->nodes) {
						mid = mid + n.local;
					}
					mid = mid * (1.0f / static_cast<float>(t->nodes.size()));
					const Mat3 before = t->rotation.Transposed() * LiveOf(*t, tref).r.Transposed();
					for (int d = 0; d < 6; ++d) {
						for (const auto& n : t->nodes) {
							if (AxisOf(before * (n.dir.Length() > 0.5f ? n.dir : n.local - mid)) == d &&
								(t == tA ? g_compatible(reinterpret_cast<void*>(n.form), reinterpret_cast<void*>(other)) :
										   g_compatible(reinterpret_cast<void*>(other), reinterpret_cast<void*>(n.form)))) {
								accepts += accepts.empty() ? AxisName(d) : std::string("/") + AxisName(d);
								break;
							}
						}
					}
				}
				std::string known;
				if (t) {
					const auto own = t == tA ? formA : formB;
					known = std::format(" [{} module nodes, this node's type {}]", t->nodes.size(),
						std::ranges::any_of(t->nodes, [&](const TurnNode& n) { return n.form == own; }) ? "among them" : "NOT among them");
				}
				REX::INFO("Snap patch: type check{} {:08X}{} node ({:.2f} {:.2f} {:.2f}) faced {} now {} at ({:.2f} {:.2f} {:.2f}) with {:08X}{} node ({:.2f} {:.2f} {:.2f}) faced {} now {} at ({:.2f} {:.2f} {:.2f}); "
						  "partner takes a node facing {}; vanilla {}, now {}{}; gap {:.2f}{}",
					known, ra->GetFormID(), tA ? " turned" : "", na[0], na[1], na[2], AxisName(fa.before), AxisName(fa.now), wa.x, wa.y, wa.z, rb->GetFormID(),
					tB ? " turned" : "", nb[0], nb[1], nb[2], AxisName(fb.before), AxisName(fb.now), wb.x, wb.y, wb.z, accepts.empty() ? "(none of this part's)" : accepts,
					vanilla ? "yes" : "no", result ? "yes" : "no", ((flagA >> 3) & 1) && ((flagB >> 3) & 1) ? " (both 'any' flags set: the game accepts regardless)" : "",
					gap, acrossOnly ? std::format(" (measured across: {:.2f}; height {:.2f} left to the placement)", std::sqrt((wb - wa).x * (wb - wa).x + (wb - wa).y * (wb - wa).y), (wb - wa).z) : std::string());
			}
			return result;
		}
	}

	namespace
	{
		// The node-frame solver returns the whole placement the attaching part would need (rotation
		// rows, translation at +0x30); the builder then uses only the translation, as if no rotation
		// were needed. With a turned part on either side that translation is off by the node offset
		// swung through the turn. Recompute it so the two nodes meet with the part as it actually is.
		float* SnapMatrix(const void* a_ref, float* a_out);

		// Patch 3: called in place of the node-frame solver in the alignment step (see the comment above).
		float* AlignHook(float* a_out, const float* a_nodeA, const float* a_nodeB, const float* a_xfB)
		{
			float* out = g_alignSolve(a_out, a_nodeA, a_nodeB, a_xfB);
			const auto turns = Turns();
			const auto refA = g_align.r14;
			const auto refB = g_align.rsi;
			const Turn* tA = turns->empty() || !refA ? nullptr : FindTurn(*turns, refA);
			const Turn* tB = turns->empty() || !refB ? nullptr : FindTurn(*turns, refB);
			if (!tA && !tB) {
				return out;
			}
			if (!(tA && tA->turned) && !(tB && tB->turned)) {
				// nothing turned, only shifted: the solver is right for the part's nodes; the builder moves
				// the part by (result - where the part is), and the part is shifted off its nodes
				if (tA) {
					out[12] += tA->offset.x;
					out[13] += tA->offset.y;
					out[14] += tA->offset.z;
				}
				return out;
			}
			// where node B is in the ship: rows of B's transform, scale at +0x3C, position at +0x30
			const float sB = a_xfB[15];
			Vec3 wB{ a_xfB[12], a_xfB[13], a_xfB[14] };
			for (int i = 0; i < 3; ++i) {
				wB.x += a_nodeB[i] * a_xfB[i * 4 + 0] * sB;
				wB.y += a_nodeB[i] * a_xfB[i * 4 + 1] * sB;
				wB.z += a_nodeB[i] * a_xfB[i * 4 + 2] * sB;
			}
			// node A's offset with the placed part's own rotation
			alignas(16) float mA[16]{};
			SnapMatrix(reinterpret_cast<const void*>(refA), mA);
			const float sA = g_refScale(reinterpret_cast<const void*>(refA));
			Vec3 oA{};
			for (int i = 0; i < 3; ++i) {
				oA.x += a_nodeA[i] * mA[i * 4 + 0] * sA;
				oA.y += a_nodeA[i] * mA[i * 4 + 1] * sA;
				oA.z += a_nodeA[i] * mA[i * 4 + 2] * sA;
			}
			const Vec3 t = wB - oA;
			// measurement (diagnostics only): each change of pairing or result once
			static std::mutex             alignLock;
			static std::array<float, 5>   last{};
			const std::array<float, 5>    key{ static_cast<float>(refA & 0xFFFFFF), static_cast<float>(refB & 0xFFFFFF), std::round(t.x * 100), std::round(t.y * 100), std::round(t.z * 100) };
			std::unique_lock              lock(alignLock, std::defer_lock);
			if (g_diag.load(std::memory_order_relaxed)) {
				lock.lock();
			}
			static std::uint64_t lastLogMs = 0;
			if (lock.owns_lock() && key != last && ::GetTickCount64() - lastLogMs > 150 && g_alignFixes.fetch_add(1) < 400) {
				lastLogMs = ::GetTickCount64();
				last = key;
				REX::INFO("Snap patch: solver rotation rows ({:.2f} {:.2f} {:.2f}) ({:.2f} {:.2f} {:.2f}) ({:.2f} {:.2f} {:.2f})", out[0], out[1], out[2], out[4], out[5], out[6],
					out[8], out[9], out[10]);
				REX::INFO("Snap patch: placement of {:08X}{} on {:08X}{}: solver ({:.3f} {:.3f} {:.3f}) -> ({:.3f} {:.3f} {:.3f}); part now at ({:.3f} {:.3f} {:.3f}); "
						  "node A local ({:.2f} {:.2f} {:.2f}) rot ({:.0f} {:.0f} {:.0f}), node B local ({:.2f} {:.2f} {:.2f}) rot ({:.0f} {:.0f} {:.0f}) at ({:.3f} {:.3f} {:.3f})",
					reinterpret_cast<const RE::TESObjectREFR*>(refA)->GetFormID(), FindTurn(*turns, refA) ? " (turned)" : "",
					refB ? reinterpret_cast<const RE::TESObjectREFR*>(refB)->GetFormID() : 0, FindTurn(*turns, refB) ? " (turned)" : "", out[12], out[13],
					out[14], t.x, t.y, t.z, reinterpret_cast<const RE::TESObjectREFR*>(refA)->GetPosition().x,
					reinterpret_cast<const RE::TESObjectREFR*>(refA)->GetPosition().y, reinterpret_cast<const RE::TESObjectREFR*>(refA)->GetPosition().z,
					a_nodeA[0], a_nodeA[1], a_nodeA[2], a_nodeA[3], a_nodeA[4], a_nodeA[5], a_nodeB[0], a_nodeB[1], a_nodeB[2], a_nodeB[3], a_nodeB[4],
					a_nodeB[5], wB.x, wB.y, wB.z);
			}
			const Vec3 shift = tA ? tA->offset : Vec3{};
			out[12] = t.x + shift.x;
			out[13] = t.y + shift.y;
			out[14] = t.z + shift.z;
			return out;
		}
	}

	namespace
	{
		// The builder's snap step (Starfield.exe+0x488C10) takes, of the pairs the search found, the one
		// needing the smallest move, and only below a limit: a second distance check, on the full move.
		// A part held at one height cannot get within it of a node an off-angle turn has lifted or
		// lowered, so for such a pair the move is measured across only (the move itself, height
		// included, is left as it is: the snap lifts the part so the nodes meet).
		using NeededMoveFn = float* (*)(float* a_out, std::uintptr_t a_entryA, std::uintptr_t a_entryB, std::uint64_t a_nodeA, std::uint64_t a_nodeB);
		NeededMoveFn  g_neededMove = nullptr;  // Starfield.exe+0x495D90
		alignas(16) float g_moveHeightWeight = 1.0f;  // read by the comparison stub: 0 = height ignored
		std::atomic<std::uint64_t> g_acrossMoves{ 0 };

		// the reference of a piece of a builder part-table entry
		std::uintptr_t EntryPieceRef(std::uintptr_t a_entry, std::uint64_t a_node)
		{
			const auto index = static_cast<std::int32_t>(a_node & 0xFFFFFFFF);
			std::uintptr_t v[2]{};
			if (!a_entry || index < 0 || IsBadReadPtr(reinterpret_cast<const void*>(a_entry + 0x148), 16)) {
				return 0;
			}
			std::memcpy(v, reinterpret_cast<const void*>(a_entry + 0x148), 16);
			if (!v[0] || v[1] <= v[0] || static_cast<std::uintptr_t>(index) >= (v[1] - v[0]) / 16) {
				return 0;
			}
			const auto handle = *reinterpret_cast<const std::uint32_t*>(v[0] + static_cast<std::uintptr_t>(index) * 16);
			if (!handle) {
				return 0;
			}
			const auto ref = RE::BSPointerHandle<RE::TESObjectREFR>(handle).get();
			return reinterpret_cast<std::uintptr_t>(ref.get());
		}

		// Whether a part-table entry is among the parts the builder is moving ([builder+0x20], entry indices).
		bool IsHeldEntry(std::uintptr_t a_entry)
		{
			const auto builder = g_builderObject.load(std::memory_order_relaxed);
			if (!builder || !a_entry) {
				return false;
			}
			std::uintptr_t y = 0, table = 0, held[2]{};
			std::memcpy(&y, reinterpret_cast<const void*>(builder + 0x98), 8);
			if (!y) {
				return false;
			}
			std::memcpy(&table, reinterpret_cast<const void*>(y + 0xA30), 8);
			std::memcpy(held, reinterpret_cast<const void*>(builder + 0x20), 16);
			if (!table || a_entry < table || !held[0] || held[1] < held[0] || held[1] - held[0] > 4 * 4096) {
				return false;
			}
			const auto index = static_cast<std::int32_t>((a_entry - table) / 0x1E0);
			for (auto p = held[0]; p < held[1]; p += 4) {
				if (*reinterpret_cast<const std::int32_t*>(p) == index) {
					return true;
				}
			}
			return false;
		}

		// Whether any piece of a part-table entry is one the mod has turned.
		bool EntryTurned(std::uintptr_t a_entry)
		{
			if (!a_entry || !g_anyTurns.load(std::memory_order_relaxed)) {
				return false;
			}
			const auto turns = Turns();
			for (std::uint64_t i = 0; i < 128; ++i) {
				const auto ref = EntryPieceRef(a_entry, i);
				if (!ref) {
					break;
				}
				if (const Turn* t = FindTurn(*turns, ref); t && t->turned) {
					return true;
				}
			}
			return false;
		}

		// Measurement (diagnostics only): what the snap step does with a pair that has an off-angle turn:
		// the move it applies to the held parts and the rotation it gives a part.
		using MoveFn = void (*)(std::uintptr_t a_builder, const float* a_move);
		MoveFn g_applyMove = nullptr;  // Starfield.exe+0x489AB0
		using SetAnglesFn = std::uint64_t (*)(std::uintptr_t a_entry, const float* a_angles);
		SetAnglesFn g_setAngles = nullptr;  // Starfield.exe+0x845170
		std::atomic<int> g_stepLogs{ 0 };
		std::atomic<std::uint64_t> g_lastAcrossMs{ 0 };

		// True if the snap step recently had to measure a move sideways only (diagnostics).
		bool RecentAcross()
		{
			return g_diag.load(std::memory_order_relaxed) && ::GetTickCount64() - g_lastAcrossMs.load(std::memory_order_relaxed) < 500 &&
			       g_stepLogs.load(std::memory_order_relaxed) < 300;
		}

		// Diagnostics: logs the move the snap step applies to the held parts, then lets the game apply it.
		void ApplyMoveHook(std::uintptr_t a_builder, const float* a_move)
		{
			g_activity.fetch_add(1, std::memory_order_relaxed);
			if (RecentAcross() && a_move) {
				g_stepLogs.fetch_add(1);
				const auto* held = reinterpret_cast<const float*>(a_builder + 0x10);
				REX::INFO("Snap step: moves the held parts by ({:.3f} {:.3f} {:.3f}) (held offset ({:.3f} {:.3f} {:.3f}))", a_move[0], a_move[1], a_move[2],
					held[0], held[1], held[2]);
			}
			g_applyMove(a_builder, a_move);
		}

		// Diagnostics: logs the rotation the snap step gives a part, then lets the game apply it.
		std::uint64_t SetAnglesHook(std::uintptr_t a_entry, const float* a_angles)
		{
			// the snap step would set a part the mod has turned back to the builder's own rotation
			if (EntryTurned(a_entry)) {
				return 0;
			}
			if (RecentAcross() && a_angles) {
				g_stepLogs.fetch_add(1);
				const auto ref = EntryPieceRef(a_entry, 0);
				REX::INFO("Snap step: gives part {:08X} angles ({:.1f} {:.1f} {:.1f}) deg", ref ? reinterpret_cast<const RE::TESObjectREFR*>(ref)->GetFormID() : 0,
					a_angles[0] * 57.2958f, a_angles[1] * 57.2958f, a_angles[2] * 57.2958f);
			}
			return g_setAngles(a_entry, a_angles);
		}

		// Patch 8: called in place of the snap step's "move needed to join these two nodes". For a pair where
		// one side has an off-angle turn, the height part of the move is weighted to zero in the distance check
		// that follows (g_moveHeightWeight), so the pair is not rejected for being too far up or down.
		float* NeededMoveHook(float* a_out, std::uintptr_t a_entryA, std::uintptr_t a_entryB, std::uint64_t a_nodeA, std::uint64_t a_nodeB)
		{
			float* out = g_neededMove(a_out, a_entryA, a_entryB, a_nodeA, a_nodeB);
			g_moveHeightWeight = 1.0f;
			if (!out || !g_anyTurns.load(std::memory_order_relaxed)) {
				return out;
			}
			const auto  turns = Turns();
			const Turn* tA = FindTurn(*turns, EntryPieceRef(a_entryA, a_nodeA));
			const Turn* tB = FindTurn(*turns, EntryPieceRef(a_entryB, a_nodeB));
			if (((tA && OffAxis(tA->rotation)) || (tB && OffAxis(tB->rotation))) && std::fabs(out[2]) < 3.0f) {
				if (g_diag.load(std::memory_order_relaxed)) {
					static std::uint64_t lastMs = 0;
					static int           logs = 0;
					const auto           builder = g_builderObject.load(std::memory_order_relaxed);
					if (builder && ::GetTickCount64() - lastMs > 300 && logs < 60) {
						lastMs = ::GetTickCount64();
						++logs;
						std::uintptr_t y = 0, table = 0;
						std::memcpy(&y, reinterpret_cast<const void*>(builder + 0x98), 8);
						if (y) {
							std::memcpy(&table, reinterpret_cast<const void*>(y + 0xA30), 8);
						}
						const auto idx = [&](std::uintptr_t e) { return table && e >= table ? static_cast<long long>((e - table) / 0x1E0) : -1LL; };
						const auto form = [](std::uintptr_t r) { return r ? reinterpret_cast<const RE::TESObjectREFR*>(r)->GetFormID() : 0u; };
						const auto refA = EntryPieceRef(a_entryA, a_nodeA), refB = EntryPieceRef(a_entryB, a_nodeB);
						std::string held;
						std::uintptr_t hv[2]{};
						std::memcpy(hv, reinterpret_cast<const void*>(builder + 0x20), 16);
						for (auto p = hv[0]; p && p < hv[1] && p < hv[0] + 4 * 32; p += 4) {
							held += std::format(" {}", *reinterpret_cast<const std::int32_t*>(p));
						}
						REX::INFO("Snap step pair: A table {} ({:08X}{}, flag111 {}) node {}, B table {} ({:08X}{}, flag111 {}) node {}; move ({:.2f} {:.2f} {:.2f}); held entries:{}",
							idx(a_entryA), form(refA), tA ? " turned" : "", *reinterpret_cast<const std::uint8_t*>(a_entryA + 0x111), a_nodeA >> 32,
							idx(a_entryB), form(refB), tB ? " turned" : "", *reinterpret_cast<const std::uint8_t*>(a_entryB + 0x111), a_nodeB >> 32,
							out[0], out[1], out[2], held.empty() ? " (none)" : held);
					}
				}
				// The step moves the held parts by the move A needs. A pair can come with A the other part
				// (the builder flags a turned part it has lost track of as one of its own to place): then the
				// held part B must move the other way.
				if (!IsHeldEntry(a_entryA) && IsHeldEntry(a_entryB)) {
					out[0] = -out[0];
					out[1] = -out[1];
					out[2] = -out[2];
				}
				g_moveHeightWeight = 0.0f;
				g_acrossMoves.fetch_add(1, std::memory_order_relaxed);
				g_lastAcrossMs.store(::GetTickCount64(), std::memory_order_relaxed);
			}
			return out;
		}
	}

	namespace
	{
		// A reference's rotation for the snap code (Starfield.exe+0xB3D160). The snap code applies the
		// rows as v' = sum v[i] * row[i], i.e. the transpose of how the part is drawn; harmless for the
		// builder's own 0/180 degree yaws, but a mirror image for any other turn. For a part the mod has
		// turned, hand back the matrix in the convention the snap code uses, so it sees nodes where they
		// are drawn.
		float* RefMatrixHook(const void* a_ref, float* a_out)
		{
			float* out = g_refMatrixOriginal(a_ref, a_out);
			if (!g_anyTurns.load(std::memory_order_relaxed) || !a_ref || !out) {
				return out;
			}
			const auto turns = Turns();
			if (!FindTurn(*turns, reinterpret_cast<std::uintptr_t>(a_ref))) {
				return out;
			}
			std::swap(out[1], out[4]);
			std::swap(out[2], out[8]);
			std::swap(out[6], out[9]);
			return out;
		}
	}

	namespace
	{
		// The snap code applies a reference's rotation as v' = sum v[i] * row[i] (the transpose of how
		// the part is drawn: after a -90 X turn the drawn top nodes face fore, the snap code would put
		// them aft). Harmless for the builder's own 0/180 degree yaws. At the snap code's call sites
		// only, a part the mod has turned gets its matrix transposed, so the snap code sees its nodes
		// where they are drawn.
		RefMatrixFn g_matrixGame = nullptr;
		float*      SnapMatrix(const void* a_ref, float* a_out)
		{
			float* out = g_matrixGame(a_ref, a_out);
			if (!g_anyTurns.load(std::memory_order_relaxed) || !a_ref || !out) {
				return out;
			}
			const auto turns = Turns();
			// The snap code applies the engine matrix's rows as sum v[i] * row[i]: exactly how the part is
			// drawn (the engine's angles turn clockwise), so a turned part needs nothing; only while the
			// builder holds it unturned, the mod's turn is put back.
			if (const Turn* t = FindTurn(*turns, reinterpret_cast<std::uintptr_t>(a_ref)); t && t->turned) {
				if (const auto live = LiveOf(*t, a_ref); live.reset) {
					for (int i = 0; i < 3; ++i) {
						for (int j = 0; j < 3; ++j) {
							out[i * 4 + j] = live.r.m[i][j];
						}
					}
				}
			}
			return out;
		}
	}

	namespace
	{
		// Where the snap code should think a reference is: a shifted model's nodes stay where they were,
		// so its reference reads as if unshifted. Returned as the raw bits the patched instructions load.
		Vec3 SnapPosition(const void* a_ref)
		{
			const auto* f = reinterpret_cast<const float*>(reinterpret_cast<std::uintptr_t>(a_ref) + 0x8C);
			Vec3        p{ f[0], f[1], f[2] };
			if (g_anyTurns.load(std::memory_order_relaxed)) {
				const auto turns = Turns();
				if (const Turn* t = FindTurn(*turns, reinterpret_cast<std::uintptr_t>(a_ref))) {
					p = LiveOf(*t, a_ref).position - t->offset;
				}
			}
			return p;
		}

		// Patch 6 stubs: the x/y and z of SnapPosition, returned as the raw bits the replaced instructions loaded.
		std::uint64_t SnapPositionXY(const void* a_ref)
		{
			const Vec3    p = SnapPosition(a_ref);
			std::uint64_t bits = 0;
			std::memcpy(&bits, &p.x, 4);
			std::memcpy(reinterpret_cast<char*>(&bits) + 4, &p.y, 4);
			return bits;
		}

		std::uint32_t SnapPositionZ(const void* a_ref)
		{
			const Vec3    p = SnapPosition(a_ref);
			std::uint32_t bits = 0;
			std::memcpy(&bits, &p.z, 4);
			return bits;
		}
	}

	bool Installed() noexcept { return g_installed.load(); }

	std::uintptr_t BuilderObject() noexcept { return g_builderObject.load(std::memory_order_relaxed); }
	// The builder object is per session: forgotten when the builder opens again.
	void           ForgetBuilderObject() noexcept
	{
		g_builderObject.store(0, std::memory_order_relaxed);
		g_measureGen.fetch_add(1, std::memory_order_relaxed);  // builder opened: measurements start afresh
	}

	void SetDiagnostics(bool a_on) noexcept { g_diag.store(a_on, std::memory_order_relaxed); }

	void SetAnyNodeType(bool a_on) noexcept
	{
		if (g_anyType.exchange(a_on, std::memory_order_relaxed) != a_on) {
			REX::INFO("Any node type {}: {}", a_on ? "on" : "off", a_on ? "every attachment node mates with every other, by distance alone" :
																	   "node types are checked again");
		}
	}

	bool AnyNodeTypeAvailable() noexcept { return g_typeHooked.load(std::memory_order_acquire); }

	std::uint64_t Activity() noexcept { return g_activity.load(std::memory_order_relaxed); }

	void SetBuilderOpen(bool a_open) noexcept { g_inBuilder.store(a_open, std::memory_order_relaxed); }

	// See SnapPatch.h. The distance check compares squared distances, so the scale is stored squared.
	void SetSensitivity(float a_distanceScale, float a_angleToleranceDeg) noexcept
	{
		const float k = std::clamp(a_distanceScale, 0.1f, 10.0f);
		g_baseDist2 = k * k;
		g_facingCos.store(std::cos(std::clamp(a_angleToleranceDeg, 0.5f, 60.0f) * kDegToRad), std::memory_order_relaxed);
	}

	// Diagnostics: how many type checks each pair search made since the last report, and their answers.
	void ReportCounters()
	{
		static std::uint64_t lastAcross = 0;
		if (const auto n = g_acrossMoves.load(); n != lastAcross) {
			REX::INFO("Snap patch: {} snap moves measured across (off-angle pairs) since last", n - lastAcross);
			lastAcross = n;
		}
		static std::uint64_t lastLive = 0;
		if (const auto live = g_liveFixes.load(); live != lastLive) {
			REX::INFO("Snap patch: {} reads of turned parts the builder held unturned were given the turn (since last)", live - lastLive);
			lastLive = live;
		}
		static std::array<std::uint64_t, 8> last{};
		const std::array<std::uint64_t, 8>   now{ g_count.mainCalls.load(), g_count.mainTurned.load(), g_count.mainVanillaYes.load(), g_count.mainYes.load(),
            g_count.mainNear.load(), g_count.mainNearYes.load(), g_count.secondCalls.load(), g_count.secondYes.load() };
		if (now[1] == last[1] && now[6] == last[6]) {
			return;
		}
		REX::INFO("Snap patch counts (since last): pair search {} type checks, {} with a turned part (vanilla yes {}, now yes {}; within 8 m {}, yes {}); "
				  "second search {} type checks, yes {}",
			now[0] - last[0], now[1] - last[1], now[2] - last[2], now[3] - last[3], now[4] - last[4], now[5] - last[5], now[6] - last[6], now[7] - last[7]);
		last = now;
	}

	namespace
	{
		struct UseEntry
		{
			std::uint32_t                            formID{ 0 };
			std::unordered_map<std::uint32_t, bool> taken;
		};
		using UseMap = std::unordered_map<std::uintptr_t, UseEntry>;
		std::atomic<std::shared_ptr<const UseMap>> g_use{ std::make_shared<const UseMap>() };
		using NodeTakenFn = bool (*)(void* a_ref, std::uint32_t a_node);
		NodeTakenFn g_nodeTaken = nullptr;  // Starfield.exe+0x905170

		// In place of the game's "is this node of this reference taken?" (markers, the pair searches'
		// free-node checks): for a turned or shifted part, the mod's answer.
		bool NodeTakenHook(void* a_ref, std::uint32_t a_node)
		{
			const bool game = g_nodeTaken(a_ref, a_node);
			const auto use = g_use.load(std::memory_order_acquire);
			if (use->empty() || !a_ref) {
				return game;
			}
			const auto it = use->find(reinterpret_cast<std::uintptr_t>(a_ref));
			if (it == use->end() || reinterpret_cast<const RE::TESObjectREFR*>(a_ref)->GetFormID() != it->second.formID) {
				return game;
			}
			const auto n = it->second.taken.find(a_node);
			if (n == it->second.taken.end()) {
				return game;
			}
			if (n->second != game && g_diag.load(std::memory_order_relaxed)) {
				static std::mutex                                       lock;
				static std::set<std::tuple<std::uint32_t, std::uint32_t, bool>> seen;
				std::scoped_lock                                        l(lock);
				if (seen.size() < 500 && seen.insert({ it->second.formID, a_node, n->second }).second) {
					REX::INFO("Snap patch: node {} of {:08X} {} (the game had it {})", a_node, it->second.formID, n->second ? "taken" : "free",
						game ? "taken" : "free");
				}
			}
			return n->second;
		}
	}

	// Replaces the set of "taken" answers for turned/shifted parts' nodes (see Runtime::UpdateNodeUse).
	void SetNodeUse(const std::vector<NodeUse>& a_use)
	{
		auto map = std::make_shared<UseMap>();
		for (const auto& u : a_use) {
			auto& e = (*map)[u.ref];
			e.formID = u.formID;
			e.taken[u.node] = u.taken;
		}
		g_use.store(std::shared_ptr<const UseMap>(std::move(map)), std::memory_order_release);
	}

	// Replaces the whole set of turned pieces the hooks consult (see Runtime::Solve).
	void SetTurns(std::vector<Turn> a_turns)
	{
		g_anyTurns = !a_turns.empty();
		auto map = std::make_shared<TurnMap>();
		for (const auto& t : a_turns) {
			(*map)[t.ref] = t;
		}
		g_turns.store(std::shared_ptr<const TurnMap>(std::move(map)), std::memory_order_release);
	}


	// Writes the snap patches listed at the top of this file. Called once at plugin load if the INI's
	// bNativeSnap is on. Returns false if the first (essential) patch could not be installed.
	bool Install()
	{
		auto& trampoline = REL::GetTrampoline();

		// 1. where turned parts' attachment nodes are found
		{
			const auto site = game::At(0x843EFD);  // mov edx,esi / mov rcx,r12 / call NodePosition
			const auto target = game::At(0xA36480);
			static constexpr std::uint8_t expect[] = { 0x8B, 0xD6, 0x49, 0x8B, 0xCC, 0xE8 };
			if (std::memcmp(reinterpret_cast<const void*>(site), expect, sizeof(expect)) != 0) {
				REX::WARN("Snap patch: the builder code is not as expected (different game version?); turned parts keep vanilla snapping");
				status::Set("Snapping onto turned parts", false, "builder code not as expected");
				return false;
			}
			const auto call = site + 5;
			std::int32_t rel = 0;
			std::memcpy(&rel, reinterpret_cast<const void*>(call + 1), 4);
			if (call + 5 + rel != target) {
				REX::WARN("Snap patch: unexpected call target; not installed");
				status::Set("Snapping onto turned parts", false, "unexpected call target");
				return false;
			}
			g_nodePosition = reinterpret_cast<NodeFn>(target);

			// stub: mov r8, rdi ; mov rax, imm64 ; jmp rax
			auto* stub = static_cast<std::uint8_t*>(trampoline.allocate(16));
			const auto fn = reinterpret_cast<std::uint64_t>(&RotatedNodePosition);
			std::uint8_t code[15] = { 0x49, 0x89, 0xF8, 0x48, 0xB8 };
			std::memcpy(code + 5, &fn, 8);
			code[13] = 0xFF;
			code[14] = 0xE0;
			std::memcpy(stub, code, sizeof(code));
			trampoline.write_call<5>(call, reinterpret_cast<std::uintptr_t>(stub));
			g_installed = true;
			REX::INFO("Snap patch installed: turned parts' attachment nodes are found where they are");
			status::Set("Snapping onto turned parts", true);
		}

		// 2. the node type check in the attachment-pair search (mov rcx,rsi / call A37C80)
		const auto site2 = game::At(0x48A190);
		static constexpr std::uint8_t expect2[] = { 0x48, 0x8B, 0xCE, 0xE8 };
		std::int32_t rel2 = 0;
		std::memcpy(&rel2, reinterpret_cast<const void*>(site2 + 4), 4);
		if (std::memcmp(reinterpret_cast<const void*>(site2), expect2, sizeof(expect2)) != 0 || site2 + 3 + 5 + rel2 != game::At(0xA37C80)) {
			REX::WARN("Snap patch: pair search not as expected; turned nodes keep vanilla type rules");
			status::Set("Turned nodes mate by facing", false, "pair search not as expected");
			return true;
		}
		g_compatible = reinterpret_cast<CompatFn>(game::At(0xA37C80));
		// stub: mov rax,&g_pair / mov [rax],rbx / mov [rax+8],rdi / lea r8,[rsp+8] / mov rax,fn / jmp rax
		auto* stub2 = static_cast<std::uint8_t*>(trampoline.allocate(40));
		const auto pair = reinterpret_cast<std::uint64_t>(&g_pair);
		const auto fn2 = reinterpret_cast<std::uint64_t>(&CompatibleHook);
		std::vector<std::uint8_t> c2 = { 0x48, 0xB8 };
		c2.insert(c2.end(), reinterpret_cast<const std::uint8_t*>(&pair), reinterpret_cast<const std::uint8_t*>(&pair) + 8);
		c2.insert(c2.end(), { 0x48, 0x89, 0x18, 0x48, 0x89, 0x78, 0x08, 0x4C, 0x8D, 0x44, 0x24, 0x08, 0x48, 0xB8 });
		c2.insert(c2.end(), reinterpret_cast<const std::uint8_t*>(&fn2), reinterpret_cast<const std::uint8_t*>(&fn2) + 8);
		c2.insert(c2.end(), { 0xFF, 0xE0 });
		std::memcpy(stub2, c2.data(), c2.size());
		trampoline.write_call<5>(site2 + 3, reinterpret_cast<std::uintptr_t>(stub2));
		REX::INFO("Snap patch installed: turned parts' nodes mate by the way they now face");
		status::Set("Turned nodes mate by facing", true);
		g_typeHooked.store(true, std::memory_order_release);
		// 2b. measurement: the second pair search's type check (mov rdx,rbx / mov rcx,rdi / call A37C80)
		{
			const auto   at = game::At(0x48A9D1);
			std::int32_t r = 0;
			std::memcpy(&r, reinterpret_cast<const void*>(at + 1), 4);
			static constexpr std::uint8_t expect2b[] = { 0x48, 0x8B, 0xD3, 0x48, 0x8B, 0xCF, 0xE8 };
			if (std::memcmp(reinterpret_cast<const void*>(at - 6), expect2b, sizeof(expect2b)) == 0 && at + 5 + r == game::At(0xA37C80)) {
				// stub: mov rax,&g_builderObject / mov [rax],r13 / mov rax,fn / jmp rax (r13 holds the search's this)
				auto*      stub2b = static_cast<std::uint8_t*>(trampoline.allocate(32));
				const auto slot = reinterpret_cast<std::uint64_t>(&g_builderObject);
				const auto fn2b = reinterpret_cast<std::uint64_t>(&SecondCompatHook);
				std::vector<std::uint8_t> c{ 0x48, 0xB8 };
				c.insert(c.end(), reinterpret_cast<const std::uint8_t*>(&slot), reinterpret_cast<const std::uint8_t*>(&slot) + 8);
				c.insert(c.end(), { 0x4C, 0x89, 0x28, 0x48, 0xB8 });
				c.insert(c.end(), reinterpret_cast<const std::uint8_t*>(&fn2b), reinterpret_cast<const std::uint8_t*>(&fn2b) + 8);
				c.insert(c.end(), { 0xFF, 0xE0 });
				std::memcpy(stub2b, c.data(), c.size());
				trampoline.write_call<5>(at, reinterpret_cast<std::uintptr_t>(stub2b));
				REX::INFO("Snap patch: counting the second pair search's type checks");
			}
		}
		// 2c. every other call of the node type check in the game's code (the add-part menu's filter of which
		// parts fit a node, and any other builder use): hooked so "any node type" reaches them too. Found by
		// scanning the code section for CALLs to it; a hit counts only if the code right after it uses the
		// answer (test al,al / movzx / mov from al), so a stray byte run is never patched.
		{
			const auto base = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
			const auto target = game::At(0xA37C80);
			const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
			const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
			const auto* sec = IMAGE_FIRST_SECTION(nt);
			std::uintptr_t from = 0, to = 0;
			for (unsigned i = 0; i < nt->FileHeader.NumberOfSections; ++i) {
				if (std::memcmp(sec[i].Name, ".text", 5) == 0) {
					from = base + sec[i].VirtualAddress;
					to = from + sec[i].Misc.VirtualSize;
					break;
				}
			}
			std::vector<std::uintptr_t> sites;
			std::size_t                 rejected = 0;
			for (std::uintptr_t at = from; from && at + 8 < to; ++at) {
				if (*reinterpret_cast<const std::uint8_t*>(at) != 0xE8) {
					continue;
				}
				std::int32_t rel = 0;
				std::memcpy(&rel, reinterpret_cast<const void*>(at + 1), 4);
				if (at + 5 + rel != target) {
					continue;
				}
				const auto* n = reinterpret_cast<const std::uint8_t*>(at + 5);
				const bool  usesAl = (n[0] == 0x84 && n[1] == 0xC0) ||                                     // test al,al
				                    (n[0] == 0x0F && n[1] == 0xB6 && (n[2] & 0x07) == 0 && (n[2] & 0xC0) == 0xC0) ||  // movzx r32,al
				                    (n[0] == 0x88 && (n[1] & 0x38) == 0) ||                                  // mov r/m8,al
				                    ((n[0] & 0xF0) == 0x40 && n[1] == 0x88 && (n[2] & 0x38) == 0) ||          // REX mov r/m8,al
				                    ((n[0] & 0xF0) == 0x40 && n[1] == 0x0F && n[2] == 0xB6 && (n[3] & 0xC7) == 0xC0) ||  // REX movzx r,al
				                    ((n[0] == 0x3A || n[0] == 0x38) && (n[1] & 0x38) == 0);                    // cmp al,r/m8
				if (!usesAl) {
					++rejected;
					continue;
				}
				sites.push_back(at);
			}
			if (sites.size() > kMaxOtherSites) {
				REX::WARN("Snap patch: {} other calls of the node type check found (more than expected); the add-part menu keeps vanilla node types",
					sites.size());
			} else {
				for (const auto at : sites) {
					auto& site = g_otherSites[g_otherCount++];
					site.returnAt = at + 5;
					site.rva = static_cast<std::uint32_t>(at - base);
					trampoline.write_call<5>(at, reinterpret_cast<std::uintptr_t>(&OtherCompatHook));
				}
				std::string list;
				for (std::size_t i = 0; i < g_otherCount; ++i) {
					list += std::format("{}0x{:X}", i ? ", " : "", g_otherSites[i].rva);
				}
				REX::INFO("Snap patch: {} other calls of the node type check hooked for \"any node type\" ({}){}", g_otherCount, list.empty() ? "none" : list,
					rejected ? std::format("; {} look-alikes skipped", rejected) : std::string());
			}
		}
		// 3. the placement solve in the alignment (mov rcx,r12 / call 4956B0)
		const auto site3 = game::At(0x495D4F);
		static constexpr std::uint8_t expect3[] = { 0x49, 0x8B, 0xCC, 0xE8 };
		std::int32_t rel3 = 0;
		std::memcpy(&rel3, reinterpret_cast<const void*>(site3 + 4), 4);
		static constexpr std::uint8_t expectMatrix[] = { 0x48, 0x89, 0x5C, 0x24, 0x10, 0x57, 0x48, 0x83, 0xEC, 0x20 };
		if (std::memcmp(reinterpret_cast<const void*>(site3), expect3, sizeof(expect3)) != 0 || site3 + 3 + 5 + rel3 != game::At(0x4956B0) ||
			std::memcmp(reinterpret_cast<const void*>(game::At(0xB3D160)), expectMatrix, sizeof(expectMatrix)) != 0) {
			REX::WARN("Snap patch: alignment not as expected; parts snapped to turned nodes may land off");
			status::Set("Alignment on turned nodes", false, "alignment not as expected");
		} else {
			g_alignSolve = reinterpret_cast<AlignFn>(game::At(0x4956B0));
			g_refMatrix = reinterpret_cast<RefMatrixFn>(game::At(0xB3D160));
			g_refScale = reinterpret_cast<RefScaleFn>(game::At(0xB380B0));
			// stub: mov rax,&g_align / mov [rax],r14 / mov [rax+8],rsi / mov rax,fn / jmp rax
			auto*      stub3 = static_cast<std::uint8_t*>(trampoline.allocate(40));
			const auto align = reinterpret_cast<std::uint64_t>(&g_align);
			const auto fn3 = reinterpret_cast<std::uint64_t>(&AlignHook);
			std::vector<std::uint8_t> c3 = { 0x48, 0xB8 };
			c3.insert(c3.end(), reinterpret_cast<const std::uint8_t*>(&align), reinterpret_cast<const std::uint8_t*>(&align) + 8);
			c3.insert(c3.end(), { 0x4C, 0x89, 0x30, 0x48, 0x89, 0x70, 0x08, 0x48, 0xB8 });
			c3.insert(c3.end(), reinterpret_cast<const std::uint8_t*>(&fn3), reinterpret_cast<const std::uint8_t*>(&fn3) + 8);
			c3.insert(c3.end(), { 0xFF, 0xE0 });
			std::memcpy(stub3, c3.data(), c3.size());
			trampoline.write_call<5>(site3 + 3, reinterpret_cast<std::uintptr_t>(stub3));
			REX::INFO("Snap patch installed: parts snapped to turned nodes are placed with the nodes meeting");
			status::Set("Alignment on turned nodes", true);
		}
		// 5. the snap code's own calls of the reference rotation (pair search x4, alignment, placement)
		g_matrixGame = reinterpret_cast<RefMatrixFn>(game::At(0xB3D160));
		{
			int patched = 0;
			for (const std::uint32_t rva : { 0x489EBDu, 0x48A09Du, 0x48AC05u, 0x48AC65u, 0x495D1Du, 0x49C4AEu }) {
				const auto   at = game::At(rva);
				std::int32_t callRel = 0;
				std::memcpy(&callRel, reinterpret_cast<const void*>(at + 1), 4);
				if (*reinterpret_cast<const std::uint8_t*>(at) != 0xE8 || at + 5 + callRel != game::At(0xB3D160)) {
					REX::WARN("Snap patch: call at Starfield.exe+0x{:X} not as expected; skipped", rva);
					continue;
				}
				trampoline.write_call<5>(at, reinterpret_cast<std::uintptr_t>(&SnapMatrix));
				++patched;
			}
			REX::INFO("Snap patch installed: the snap code sees turned parts the way they are drawn ({} of 6 call sites)", patched);
			status::Set("Snap code sees turns", patched == 6, std::format("{} of 6 call sites", patched));
		}
		// (5b/5c, measurement detours on the rotation lookup and the type check, retired: their findings
		// are in, and each was one more patch on hot game code)
		// 5d. "is this node taken?" (Starfield.exe+0x905170): the markers (via 843C30), the pair search
		// (489B70 x2) and the second search's free-node check (48B9B0) ask it
		{
			g_nodeTaken = reinterpret_cast<NodeTakenFn>(game::At(0x905170));
			int patched = 0;
			for (const std::uint32_t rva : { 0x489D58u, 0x489FBCu, 0x843C95u, 0x48BB05u }) {
				const auto   at = game::At(rva);
				std::int32_t rel = 0;
				std::memcpy(&rel, reinterpret_cast<const void*>(at + 1), 4);
				if (*reinterpret_cast<const std::uint8_t*>(at) != 0xE8 || at + 5 + rel != game::At(0x905170)) {
					REX::WARN("Snap patch: node-taken call at Starfield.exe+0x{:X} not as expected; skipped", rva);
					continue;
				}
				trampoline.write_call<5>(at, reinterpret_cast<std::uintptr_t>(&NodeTakenHook));
				++patched;
			}
			REX::INFO("Snap patch installed: turned parts' nodes are free or taken by where they are now ({} of 4 call sites)", patched);
			status::Set("Free / taken nodes", patched == 4, std::format("{} of 4 call sites", patched));
		}
		// 6. where the snap code reads a reference's position (right after each of its rotation calls):
		// a shifted model's reference reads as if unshifted, so its nodes stay where they were.
		// Each site is vmovsd xmm0,[R+8Ch] (8 bytes) ... mov eax,[R+94h] (6 bytes); every volatile
		// register but xmm0 / eax is dead there (the next call follows), so each becomes a call to a
		// small stub that asks SnapPosition for the value.
		{
			struct Site
			{
				std::uint32_t xy, z;
				std::uint8_t  modrm;  // 0x87 rdi, 0x83 rbx, 0x86 rsi
			};
			static constexpr Site sites[]{ { 0x489EC2, 0x489ED3, 0x87 }, { 0x48A0A2, 0x48A0B3, 0x83 }, { 0x48AC0A, 0x48AC17, 0x87 },
				{ 0x48AC6A, 0x48AC77, 0x83 }, { 0x495D22, 0x495D2F, 0x86 }, { 0x49C4B3, 0x49C4C0, 0x83 }, { 0x843EDA, 0x843EE7, 0x87 } };
			const auto movRcx = [](std::uint8_t a_modrm) -> std::array<std::uint8_t, 3> {
				switch (a_modrm) {
				case 0x87:
					return { 0x48, 0x89, 0xF9 };  // mov rcx,rdi
				case 0x83:
					return { 0x48, 0x89, 0xD9 };  // mov rcx,rbx
				default:
					return { 0x48, 0x89, 0xF1 };  // mov rcx,rsi
				}
			};
			const auto makeStub = [&](std::uint8_t a_modrm, std::uint64_t a_fn, bool a_xy) {
				// sub rsp,28h / mov rcx,R / mov rax,fn / call rax / add rsp,28h / [vmovq xmm0,rax] / ret
				std::vector<std::uint8_t> c{ 0x48, 0x83, 0xEC, 0x28 };
				const auto                m = movRcx(a_modrm);
				c.insert(c.end(), m.begin(), m.end());
				c.insert(c.end(), { 0x48, 0xB8 });
				c.insert(c.end(), reinterpret_cast<const std::uint8_t*>(&a_fn), reinterpret_cast<const std::uint8_t*>(&a_fn) + 8);
				c.insert(c.end(), { 0xFF, 0xD0, 0x48, 0x83, 0xC4, 0x28 });
				if (a_xy) {
					c.insert(c.end(), { 0xC4, 0xE1, 0xF9, 0x6E, 0xC0 });  // vmovq xmm0,rax
				}
				c.push_back(0xC3);
				auto* stub = static_cast<std::uint8_t*>(trampoline.allocate(c.size()));
				std::memcpy(stub, c.data(), c.size());
				return reinterpret_cast<std::uintptr_t>(stub);
			};
			int patched = 0;
			for (const auto& site : sites) {
				const auto                   xy = game::At(site.xy);
				const auto                   z = game::At(site.z);
				const std::array<std::uint8_t, 8> expectXY{ 0xC5, 0xFB, 0x10, site.modrm, 0x8C, 0x00, 0x00, 0x00 };
				const std::array<std::uint8_t, 6> expectZ{ 0x8B, site.modrm, 0x94, 0x00, 0x00, 0x00 };
				if (std::memcmp(reinterpret_cast<const void*>(xy), expectXY.data(), expectXY.size()) != 0 ||
					std::memcmp(reinterpret_cast<const void*>(z), expectZ.data(), expectZ.size()) != 0) {
					REX::WARN("Snap patch: position read at Starfield.exe+0x{:X} not as expected; skipped", site.xy);
					continue;
				}
				trampoline.write_call<5>(xy, makeStub(site.modrm, reinterpret_cast<std::uint64_t>(&SnapPositionXY), true));
				REL::WriteSafeFill(xy + 5, 0x90, 3);
				trampoline.write_call<5>(z, makeStub(site.modrm, reinterpret_cast<std::uint64_t>(&SnapPositionZ), false));
				REL::WriteSafeFill(z + 5, 0x90, 1);
				++patched;
			}
			REX::INFO("Snap patch installed: shifted models keep their nodes in place ({} of 7 sites)", patched);
			status::Set("Shift keeps nodes in place", patched == 7, std::format("{} of 7 sites", patched));
		}
		// 7. snap distance: the pair search accepts a pair when its squared gap is below a threshold
		// (vmovss xmm0,[rsp+20h] / vmulss xmm4,xmm0,[rsp+30h]); a stub scales that threshold.
		{
			const auto                    at = game::At(0x48A3F7);
			static constexpr std::uint8_t expect7[] = { 0xC5, 0xFA, 0x10, 0x44, 0x24, 0x20, 0xC5, 0xFA, 0x59, 0x64, 0x24, 0x30 };
			if (std::memcmp(reinterpret_cast<const void*>(at), expect7, sizeof(expect7)) == 0) {
				// (called: rsp is 8 lower) vmovss xmm0,[rsp+28h] / vmulss xmm4,xmm0,[rsp+38h] / mov rax,&scale / vmulss xmm4,xmm4,[rax] / ret
				const auto                scale = reinterpret_cast<std::uint64_t>(&g_distScale2);
				std::vector<std::uint8_t> c{ 0xC5, 0xFA, 0x10, 0x44, 0x24, 0x28, 0xC5, 0xFA, 0x59, 0x64, 0x24, 0x38, 0x48, 0xB8 };
				c.insert(c.end(), reinterpret_cast<const std::uint8_t*>(&scale), reinterpret_cast<const std::uint8_t*>(&scale) + 8);
				c.insert(c.end(), { 0xC5, 0xDA, 0x59, 0x20, 0xC3 });
				auto* stub = static_cast<std::uint8_t*>(trampoline.allocate(c.size()));
				std::memcpy(stub, c.data(), c.size());
				trampoline.write_call<5>(at, reinterpret_cast<std::uintptr_t>(stub));
				REL::WriteSafeFill(at + 5, 0x90, sizeof(expect7) - 5);
				REX::INFO("Snap patch installed: adjustable snap distance");
				status::Set("Snap distance setting", true);
			} else {
				REX::WARN("Snap patch: snap distance check not as expected; the distance setting has no effect");
				status::Set("Snap distance setting", false, "check not as expected");
			}
		}
		// 8. the snap step's own distance check on the move (see NeededMoveHook)
		{
			const auto                    call = game::At(0x489068);
			const auto                    cmp = game::At(0x4890AD);
			static constexpr std::uint8_t expectCmp[] = { 0xC4, 0xE3, 0x69, 0x40, 0xC2, 0x7F, 0xC5, 0xF8, 0x2F, 0x84, 0x24, 0xF0, 0x01, 0x00, 0x00, 0x0F, 0x83 };
			std::int32_t                  rel = 0;
			std::memcpy(&rel, reinterpret_cast<const void*>(call + 1), 4);
			if (*reinterpret_cast<const std::uint8_t*>(call) == 0xE8 && call + 5 + rel == game::At(0x495D90) &&
				std::memcmp(reinterpret_cast<const void*>(cmp), expectCmp, sizeof(expectCmp)) == 0) {
				g_neededMove = reinterpret_cast<NeededMoveFn>(game::At(0x495D90));
				trampoline.write_call<5>(call, reinterpret_cast<std::uintptr_t>(&NeededMoveHook));
				// called in place of vdpps xmm0,xmm2,xmm2,7Fh / vcomiss xmm0,[rsp+1F0h] (xmm2 = the move;
				// xmm1, xmm3 and rax are dead here): xmm0 = x^2 + y^2 + w z^2, then the same comparison
				const auto                weight = reinterpret_cast<std::uint64_t>(&g_moveHeightWeight);
				std::vector<std::uint8_t> c{ 0xC5, 0xE8, 0x59, 0xC2,  // vmulps xmm0,xmm2,xmm2
					0xC5, 0xFA, 0x16, 0xD8,                           // vmovshdup xmm3,xmm0
					0xC5, 0xF0, 0x12, 0xC8,                           // vmovhlps xmm1,xmm1,xmm0
					0xC5, 0xFA, 0x58, 0xC3,                           // vaddss xmm0,xmm0,xmm3
					0x48, 0xB8 };                                     // mov rax,&weight
				c.insert(c.end(), reinterpret_cast<const std::uint8_t*>(&weight), reinterpret_cast<const std::uint8_t*>(&weight) + 8);
				c.insert(c.end(), { 0xC5, 0xF2, 0x59, 0x08,                      // vmulss xmm1,xmm1,[rax]
									  0xC5, 0xFA, 0x58, 0xC1,                      // vaddss xmm0,xmm0,xmm1
									  0xC5, 0xF8, 0x2F, 0x84, 0x24, 0xF8, 0x01, 0x00, 0x00,  // vcomiss xmm0,[rsp+1F8h]
									  0xC3 });
				auto* stub = static_cast<std::uint8_t*>(trampoline.allocate(c.size()));
				std::memcpy(stub, c.data(), c.size());
				trampoline.write_call<5>(cmp, reinterpret_cast<std::uintptr_t>(stub));
				REL::WriteSafeFill(cmp + 5, 0x90, 15 - 5);
				REX::INFO("Snap patch installed: the snap step reaches nodes an off-angle turn has lifted or lowered");
				status::Set("Snap step on off-angle turns", true);
				// measurement: the snap step's move and rotation of the held parts
				const auto hookCall = [&](std::uint32_t a_rva, std::uint32_t a_target, std::uintptr_t a_fn) {
					const auto   at = game::At(a_rva);
					std::int32_t r = 0;
					std::memcpy(&r, reinterpret_cast<const void*>(at + 1), 4);
					if (*reinterpret_cast<const std::uint8_t*>(at) == 0xE8 && at + 5 + r == game::At(a_target)) {
						trampoline.write_call<5>(at, a_fn);
					}
				};
				g_applyMove = reinterpret_cast<MoveFn>(game::At(0x489AB0));
				g_setAngles = reinterpret_cast<SetAnglesFn>(game::At(0x845170));
				hookCall(0x4891F9, 0x489AB0, reinterpret_cast<std::uintptr_t>(&ApplyMoveHook));
				hookCall(0x488E49, 0x845170, reinterpret_cast<std::uintptr_t>(&SetAnglesHook));
				hookCall(0x4893BF, 0x845170, reinterpret_cast<std::uintptr_t>(&SetAnglesHook));
			} else {
				REX::WARN("Snap patch: snap step not as expected; parts may not reach nodes an off-angle turn has lifted");
				status::Set("Snap step on off-angle turns", false, "snap step not as expected");
			}
		}
		return true;
	}
}

namespace sac::snap
{
	// =====================================================================================================
	// Queries for the rest of the mod
	// =====================================================================================================
	std::optional<Vec3> SnapCodeNode(std::uintptr_t a_ref, Vec3 a_local)
	{
		if (!g_matrixGame || !a_ref) {
			return std::nullopt;
		}
		alignas(16) float rows[16]{};
		if (!SnapMatrix(reinterpret_cast<const void*>(a_ref), rows)) {
			return std::nullopt;
		}
		return geom::SnapCodePlace(rows, SnapPosition(reinterpret_cast<const void*>(a_ref)), a_local);
	}

	std::optional<LivePlacement> LivePose(std::uintptr_t a_ref)
	{
		if (!a_ref || !g_anyTurns.load(std::memory_order_relaxed)) {
			return std::nullopt;
		}
		const auto turns = Turns();
		const Turn* t = FindTurn(*turns, a_ref);
		if (!t || !t->hasPose) {
			return std::nullopt;
		}
		return LiveOf(*t, reinterpret_cast<const void*>(a_ref));
	}

	// The builder object keeps a vector of the part-table entries it is moving at +0x20 (4-byte indices).
	int HeldCount() noexcept
	{
		const auto builder = g_builderObject.load(std::memory_order_relaxed);
		if (!builder) {
			return -1;
		}
		std::uintptr_t held[2]{};
		if (IsBadReadPtr(reinterpret_cast<const void*>(builder + 0x20), 16)) {
			return -1;
		}
		std::memcpy(held, reinterpret_cast<const void*>(builder + 0x20), 16);
		if (held[1] < held[0] || held[1] - held[0] > 4 * 4096) {
			return -1;
		}
		return static_cast<int>((held[1] - held[0]) / 4);
	}

	std::optional<std::vector<int>> SelectionList()
	{
		const auto builder = g_builderObject.load(std::memory_order_relaxed);
		if (!builder || IsBadReadPtr(reinterpret_cast<const void*>(builder + 0x120), 24)) {
			return std::nullopt;
		}
		std::uintptr_t list[3]{};
		std::memcpy(list, reinterpret_cast<const void*>(builder + 0x120), 24);
		if (list[1] < list[0] || list[2] < list[1] || list[1] - list[0] > 4 * 4096 || ((list[1] - list[0]) & 3) ||
			(list[0] && IsBadReadPtr(reinterpret_cast<const void*>(list[0]), list[1] - list[0]))) {
			return std::nullopt;
		}
		std::vector<int> out((list[1] - list[0]) / 4);
		if (!out.empty()) {
			std::memcpy(out.data(), reinterpret_cast<const void*>(list[0]), out.size() * 4);
		}
		return out;
	}

	std::optional<std::vector<int>> SelectedEntries()
	{
		const auto builder = g_builderObject.load(std::memory_order_relaxed);
		if (!builder || IsBadReadPtr(reinterpret_cast<const void*>(builder + 0x20), 16)) {
			return std::nullopt;
		}
		std::uintptr_t held[2]{};
		std::memcpy(held, reinterpret_cast<const void*>(builder + 0x20), 16);
		if (held[1] < held[0] || held[1] - held[0] > 4 * 4096 || (held[0] && IsBadReadPtr(reinterpret_cast<const void*>(held[0]), held[1] - held[0]))) {
			return std::nullopt;
		}
		std::vector<int> out((held[1] - held[0]) / 4);
		if (!out.empty()) {
			std::memcpy(out.data(), reinterpret_cast<const void*>(held[0]), out.size() * 4);
		}
		return out;
	}
}

namespace sac::snap
{
	namespace
	{
		using FloorFn = void (*)(void*, float);
		FloorFn g_changeFloor = nullptr;
		float   g_gameFloorStep = 0.0f;
		int     g_floorLogs = 0;

		// =====================================================================================================
		// R / F deck step
		// =====================================================================================================

		// Called in place of the builder's floor change. The normal step (the game's constant) is replaced by
		// the player's; the fast step and anything else pass through unchanged.
		void FloorHook(void* a_editor, float a_delta)
		{
			float       delta = a_delta;
			const float custom = Settings::Get().floorStep;
			if (custom > 0.0f && g_gameFloorStep > 0.0f && std::fabs(std::fabs(a_delta) - g_gameFloorStep) < 1e-4f) {
				delta = a_delta < 0.0f ? -custom : custom;  // the normal step; the fast one is left alone
			}
			if (Settings::Get().diagnostics && g_floorLogs < 40) {
				++g_floorLogs;
				REX::INFO("Floor change: {:+.3f} m{}", a_delta, delta != a_delta ? std::format(" -> {:+.3f} m (player's step)", delta) : std::string());
			}
			g_changeFloor(a_editor, delta);
		}
	}

	// The game's normal R / F step, as read from the game (shown in the settings as the default).
	float GameFloorStep() noexcept { return g_gameFloorStep; }

	// Reads the game's normal step and hooks every call of the floor change in the builder's input handler.
	// The handler's calls are found by scanning its code for CALLs to the floor change, so the hook keeps
	// working if the handler is rebuilt by an update (as long as the Address Library locates it).
	bool InstallFloorStep()
	{
		const auto base = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
		constexpr std::uint32_t kChangeFloor = 0x4D4330;
		// the step: the constant the input handler loads when the fast amount is not used (3.5 in 1.16)
		float step = 0.0f;
		std::memcpy(&step, reinterpret_cast<const void*>(game::At(0x4F044E8)), sizeof(step));
		g_gameFloorStep = step > 0.05f && step < 100.0f ? step : 3.5f;
		REX::INFO("Floor step: the game's normal R / F step is {:.3f} m{}", g_gameFloorStep, step == g_gameFloorStep ? "" : " (assumed; constant not as expected)");

		// every call of the floor change from the builder's input handling
		g_changeFloor = reinterpret_cast<FloorFn>(game::At(kChangeFloor));
		auto& trampoline = REL::GetTrampoline();
		int   patched = 0;
		const auto from = game::At(0x4B2000), to = game::At(0x4B4000);
		const bool range = game::Found(0x4B2000) && game::Found(0x4B4000) && from < to && to - from < 0x10000;
		for (std::uintptr_t at = from; range && at < to; ++at) {
			if (*reinterpret_cast<const std::uint8_t*>(at) != 0xE8) {
				continue;
			}
			std::int32_t rel = 0;
			std::memcpy(&rel, reinterpret_cast<const void*>(at + 1), 4);
			if (at + 5 + rel != game::At(kChangeFloor)) {
				continue;
			}
			trampoline.write_call<5>(at, reinterpret_cast<std::uintptr_t>(&FloorHook));
			REX::INFO("Floor step: call at Starfield.exe+0x{:X} hooked", at - base);
			++patched;
		}
		if (!patched) {
			REX::WARN("Floor step: the builder's floor change calls were not found; the R / F step setting has no effect");
		}
		status::Set("Deck step setting", patched > 0, patched > 0 ? std::format("{} calls", patched) : "floor change calls not found");
		return patched > 0;
	}
}
