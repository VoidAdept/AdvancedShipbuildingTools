#pragma once
// =====================================================================================================
// CoSave.h -- a small file next to each save, for what the game itself cannot store
// =====================================================================================================
//
// Per-save storage ("co-save"): what the game cannot keep for a ship's parts -- a model shifted off
// its attachment nodes, nodes pointed another way -- written next to each save file as
// <save name>.sac when the game saves, and read back when that save loads. SFSE for Starfield has
// no co-save of its own, so this does what SKSE's does: one small file per save, never shared.
//
// Keys, so the data stays with that very part instance:
//   ship   -- a record per ship (its base form; matched by its parts if the game renames it),
//   module -- the blueprint part ID (kept by the game through moves, undo/redo, saves), or for a
//             part added since the last Save & Exit its model and pose until it gets one,
//   piece  -- base form plus where it sits inside the module (two identical pieces stay apart),
//   node   -- the node ID on that piece.
// Each ship keeps two states: as the builder opened it, and as it was left. Whichever matches the
// parts the game brings back is used, so leaving without saving does not bring discarded changes back.

#include "core/Math.h"

namespace sac::cosave
{
	struct NodeRec
	{
		std::uint32_t pieceBase{ 0 };
		Vec3          pieceLocal;  // the piece's origin in the module's frame
		std::uint32_t node{ 0 };
		AxisAngles    angles;
	};

	struct ModuleRec
	{
		bool                 hasPart{ false };
		std::uint32_t        part{ 0 };
		std::uint32_t        base{ 0 };  // main model's base form
		Vec3                 pos;        // root reference's position as the game keeps it (shifted)
		Vec3                 angle;      // root reference's angle, radians
		Vec3                 offset;     // model shift
		std::vector<NodeRec> nodes;
		float                scale{ 1.0f };  // the part's scale
		[[nodiscard]] bool   HasState() const noexcept { return offset.Length() > 1e-4f || !nodes.empty() || std::fabs(scale - 1.0f) > 1e-4f; }
	};

	struct ShipState
	{
		std::vector<ModuleRec> modules;
	};

	struct ShipRec
	{
		std::uint64_t uid{ 0 };
		std::uint32_t shipBase{ 0 };
		std::uint32_t shipRef{ 0 };
		ShipState     cur;   // as the builder was left
		ShipState     prev;  // as the builder opened it
	};

	// Event sinks and file watching. Call once the game's data has loaded.
	void Install();

	// Called from the game thread each frame: finishes saves detected by file activity.
	void Tick();

	[[nodiscard]] std::vector<ShipRec> Ships();
	void                               PutShip(const ShipRec& a_ship);
	[[nodiscard]] std::uint64_t        NewUid();
	// Bumped whenever the store is replaced (a save loaded, a new game): builder sessions restart.
	[[nodiscard]] std::uint32_t Generation();
	// Main menu reached: whatever comes next (a new game, a load) starts without this data.
	void Clear(std::string_view a_why);

	[[nodiscard]] inline bool SamePose(Vec3 a_pos, Vec3 a_angle, Vec3 b_pos, Vec3 b_angle) noexcept
	{
		return (a_pos - b_pos).Length() < 0.02f && EngineMatrixFromAngle(a_angle).MaxAbsDiff(EngineMatrixFromAngle(b_angle)) < 2e-3f;
	}
}
