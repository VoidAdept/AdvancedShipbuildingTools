#pragma once
#include "core/Math.h"

// =====================================================================================================
// SnapPatch.h -- patches to the builder's snap code, and what the rest of the mod tells them
// =====================================================================================================
//
// The builder's snapping assumes parts sit in its own orientations. These patches make it see parts the
// mod has turned or shifted the way they are drawn: where their nodes are, which way each node faces
// (and so what it may mate with), whether a node is taken, and how a new part must be placed to meet a
// turned node. Every part the mod has not touched gets exactly the game's answer. See SnapPatch.cpp for
// the list of patches and how they are written.
//
// The Runtime (game/Runtime.cpp) feeds the patches: SetTurns after every solve, SetNodeUse a few times
// a second. The patches hand back what only they can see: the builder object (its selection and part
// table), and where the snap code itself puts a node (for checks).
namespace sac::snap
{
	// Writes the snap patches (once, at plugin load, if bNativeSnap is on). False if the essential first
	// patch could not be written (unexpected game code); the mod then works without native snapping.
	bool Install();
	[[nodiscard]] bool Installed() noexcept;

	// R / F in the builder: its floor change (Starfield.exe+0x4D4330, delta in metres) is called with
	// the game's normal step; with Settings::floorStep set, that step is replaced by the player's.
	bool InstallFloorStep();
	[[nodiscard]] float GameFloorStep() noexcept;  // the game's normal step (0 = not found)

	// One attachment node of a turned part's snap template: where it sits on the part, and its node
	// form (BGSSnapTemplateNode*, which decides what it may mate with).
	struct TurnNode
	{
		Vec3           local;
		std::uintptr_t form{ 0 };
		Vec3           dir;  // the way it faces (from its record), in the piece's frame
	};

	// A node the player has pointed another way: the node (by where it sits on the piece) and the
	// direction it now faces, both in the piece's own frame.
	struct NodeOverride
	{
		Vec3 local;
		Vec3 dir;
		Vec3 from;  // the way it faced before (several nodes can share one spot, facing different ways)
	};

	// Everything the hooks need about one piece of a turned or shifted part.
	struct Turn
	{
		std::uintptr_t        ref{ 0 };
		std::uint32_t         formID{ 0 };  // checked: the builder frees and reuses references
		Mat3                  rotation;     // the mod's turn, in ship space
		std::vector<TurnNode> nodes;        // the part's template nodes (for which way each faces)
		Vec3                  offset;       // the mod's shift of the model, ship space (its nodes stay where they were)
		bool                  turned{ true };  // rotation is not the identity
		std::vector<NodeOverride> overrides;  // nodes of this piece pointed another way by the player
		// The placement the mod wrote on this piece (engine matrix, position) and the one the builder
		// holds it in. The builder writes its own placement back over turned parts (on every frame of a
		// drag, for the dragged part and the turned parts around it); until the mod turns them again, the
		// hooks work the turned placement out from the builder's.
		bool hasPose{ false };
		Mat3 turnedR;
		Vec3 turnedPos;
		Mat3 heldR;
		Vec3 heldPos;
	};

	// Where a turned piece is as the mod has turned it, whether or not the builder has just written its
	// own placement back: rotation (engine matrix) and position. Empty for a piece the mod has not
	// turned. a_reset tells whether the reference holds the builder's placement right now.
	struct LivePlacement
	{
		Mat3 r;
		Vec3 position;
		bool reset{ false };
	};
	[[nodiscard]] std::optional<LivePlacement> LivePose(std::uintptr_t a_ref);

	// How many parts the builder is moving right now (its held list); -1 if unknown.
	[[nodiscard]] int HeldCount() noexcept;

	// The builder's own selection: the part-table entries it has picked up (the list its snap search
	// moves, [builder+0x20]). Empty optional if the builder object is not known yet.
	[[nodiscard]] std::optional<std::vector<int>> SelectedEntries();

	// The parts the builder has selected (click, Ctrl-click adds): part-table entries ([builder+0x120], a
	// list of ints, found by measurement on 1.16.244). Empty optional if the builder object is not known.
	[[nodiscard]] std::optional<std::vector<int>> SelectionList();

	// The direction a node faces on its part, in the part's frame: the part axis (+-X, +-Y, +-Z) along
	// which it sits furthest from the middle of the part's nodes; zero for a node in the middle.
	[[nodiscard]] Vec3 NodeAxis(Vec3 a_fromMiddle) noexcept;

	// The way a node faces on its part, from the rotation in its record (degrees): the +Y axis of the
	// node's frame. Measured against the builder's own nodes: (0,0,0) at (0,4,0) faces +Y, (0,0,180) at
	// (0,-4,0) faces -Y, (0,0,90) at (4,0,0) faces +X, (0,0,-90) at (-4,0,0) faces -X, (270,0,0) on top
	// faces +Z.
	[[nodiscard]] Vec3 NodeFacing(Vec3 a_rotDeg) noexcept;

	// The record gives the axis reliably but not always the sense (a part's top and bottom nodes can
	// both read "up"): a node that sits off the part's middle along that axis faces away from it.
	[[nodiscard]] Vec3 OrientFacing(Vec3 a_facing, Vec3 a_fromMiddle) noexcept;
	// Replaces the whole set of turned pieces the hooks consult (lock-free for the hooks).
	void SetTurns(std::vector<Turn> a_turns);

	// Whether each node of a turned or shifted part is taken (another part's node sits on it), as the
	// mod sees it now. The game's own answer comes from where the nodes were before the turn, so it
	// hides the markers of nodes the turn has freed and keeps parts from snapping there.
	struct NodeUse
	{
		std::uintptr_t ref{ 0 };
		std::uint32_t  formID{ 0 };
		std::uint32_t  node{ 0 };
		bool           taken{ false };
	};
	void SetNodeUse(const std::vector<NodeUse>& a_use);

	// The builder object whose part table the snap searches read ([object+0x98]), seen by the second
	// pair search (which runs soon after the builder opens); 0 until then.
	[[nodiscard]] std::uintptr_t BuilderObject() noexcept;
	void                         ForgetBuilderObject() noexcept;

	// Snap sensitivity for every part: a multiple of the builder's own snap distance, and how far (in
	// degrees) a turned node may face off a partner's direction and still mate.
	void SetSensitivity(float a_distanceScale, float a_angleToleranceDeg) noexcept;

	// Measurements in the snap hooks (type-check log, counts, placement log): off unless diagnostics.
	void SetDiagnostics(bool a_on) noexcept;

	// Experimental: with a_on, the builder's "may these two node types mate?" answers yes for every pair,
	// so any attachment node connects to any other (equipment, top, bottom and side nodes alike) and only
	// the snap distance decides. Needs the pair-search patch (AnyNodeTypeAvailable).
	void SetAnyNodeType(bool a_on) noexcept;
	[[nodiscard]] bool AnyNodeTypeAvailable() noexcept;

	// Counts the builder's snap searches and snap moves (a part being placed or moved). Unchanged between
	// two reads: no part was placed or moved in between.
	[[nodiscard]] std::uint64_t Activity() noexcept;
	// Whether the ship builder is open: "any node type" reaches the game's other node type checks (the
	// add-part menu's list of parts that fit a node) only while it is.
	void SetBuilderOpen(bool a_open) noexcept;

	// Where the game's snap code puts a node of a reference (node position in the piece's frame): the
	// reference's position and rotation as the snap code reads them, with this patch's corrections.
	// Empty if the rotation lookup is not available.
	[[nodiscard]] std::optional<Vec3> SnapCodeNode(std::uintptr_t a_ref, Vec3 a_local);

	// measurement: logs how many type checks the pair searches made since the last call (if any)
	void ReportCounters();
}
