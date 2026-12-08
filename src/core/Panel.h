#pragma once
// Layout and hit-testing for the value panel (X / Y / Z rows with arrows, plus Reset / Step / Space).
// Pure logic; drawing happens in ui/Overlay.cpp.

#include <array>
#include <optional>
#include <string_view>

#include "core/Math.h"

namespace sac
{
	struct Rect
	{
		float x{ 0.0f };
		float y{ 0.0f };
		float w{ 0.0f };
		float h{ 0.0f };

		[[nodiscard]] constexpr bool Contains(Vec2 p) const noexcept
		{
			return p.x >= x && p.y >= y && p.x < x + w && p.y < y + h;
		}
		[[nodiscard]] constexpr Vec2 Min() const noexcept { return { x, y }; }
		[[nodiscard]] constexpr Vec2 Max() const noexcept { return { x + w, y + h }; }
		[[nodiscard]] constexpr Vec2 Center() const noexcept { return { x + w * 0.5f, y + h * 0.5f }; }
	};

	enum class PanelAction : std::uint8_t
	{
		kNone,
		kDecX,
		kIncX,
		kDecY,
		kIncY,
		kDecZ,
		kIncZ,
		kReset,
		kCycleStep,
		kToggleSpace,
		kToggleExperimental,  // the EXP button: show / hide the experimental window
		kToggleNodes,         // the NODES button: show / hide the node window
		kTogglePivot,     // turn about the joint (hinge) or about the part's own centre
		kTogglePivotMarker,  // show / hide the pivot point on the part
		kPrevPivotNode,      // joint pivot: the previous attachment node of the part (or the automatic joint)
		kNextPivotNode,      // joint pivot: the next one
		kEditX,              // the value boxes: type an exact angle
		kEditY,
		kEditZ,
		kCopy,               // copy this part's turn, pivot and shift
		kPaste,              // put the copied turn, pivot and shift on this part
		kLockX,              // the padlocks at the end of each row: hold that axis's angle
		kLockY,
		kLockZ,
		kBackground  // inside the panel but not on a control: swallow the click
	};

	struct PanelLayout
	{
		Rect                frame;
		Rect                title;
		std::array<Rect, 3> label;  // X, Y, Z
		std::array<Rect, 3> dec;
		std::array<Rect, 3> value;
		std::array<Rect, 3> inc;
		std::array<Rect, 3> lock;   // padlock at the end of each row
		Rect                reset;
		Rect                step;
		Rect                space;
		Rect                pivot;        // pivot toggle
		Rect                pivotMarker;  // show-the-pivot toggle, beside it
		Rect                nodePrev;     // pick the pivot node: < name >
		Rect                nodeValue;
		Rect                nodeNext;
		Rect                copy;         // Copy / Paste, the bottom row
		Rect                paste;
		Rect                experimental; // EXP toggle, in the heading
		Rect                nodes;        // NODES toggle, beside it
		float               scale{ 1.0f };
	};

	// a_anchor: panel top-left as a fraction of the display (0..1). The panel is clamped on screen.
	[[nodiscard]] PanelLayout LayoutPanel(Vec2 a_anchor, Vec2 a_display, float a_uiScale);

	[[nodiscard]] PanelAction HitPanel(const PanelLayout& a_layout, Vec2 a_cursor) noexcept;

	struct PanelState
	{
		AxisAngles angles;
		int        step{ 5 };
		Space      space{ Space::kShip };
		bool       restricted{ false };  // part is locked to 90 degree increments
		bool       pivotCentre{ false };  // turn about the part's own centre instead of its joint
		int        pivotNode{ -1 };       // joint pivot on this attachment node of the part (-1: the joint it hangs on)
	};

	// The step actually used for a part: restricted parts always move in 90 degree increments.
	[[nodiscard]] constexpr int EffectiveStep(const PanelState& s) noexcept
	{
		return s.restricted ? 90 : s.step;
	}

	// Applies a panel action. Returns true if the rotation of the part changed.
	bool ApplyPanelAction(PanelState& a_state, PanelAction a_action) noexcept;

	// ---- typed angles: click a value box, type, Enter

	// What was typed ("-37", "120", "") as an angle in (-180, 180]; nothing if it is not a whole number.
	[[nodiscard]] std::optional<int> ParseTypedAngle(std::string_view a_text) noexcept;

	// Puts a typed angle on one axis of the panel. A restricted part (90 degree lock) takes the nearest
	// quarter turn; otherwise, an angle that is not a multiple of the step switches the step to 1 degree,
	// so the part turns to exactly what was typed (the game thread snaps angles to the step).
	void ApplyTypedAngle(PanelState& a_state, Axis a_axis, int a_degrees) noexcept;


	// ---- position window (shift the model; its attachment nodes stay put) and experimental window
	// (snap sensitivity)

	enum class AdvancedAction : std::uint8_t
	{
		kNone,
		kShiftDecX,
		kShiftIncX,
		kShiftDecY,
		kShiftIncY,
		kShiftDecZ,
		kShiftIncZ,
		kShiftReset,
		kShiftStep,
		kToggleArrows,
		kDistanceDec,
		kDistanceInc,
		kAngleDec,
		kAngleInc,
		kSnapReset,
		kLockShiftX,  // the padlocks at the end of each shift row: hold that axis's shift
		kLockShiftY,
		kLockShiftZ,
		kBackground
	};

	struct PositionLayout
	{
		Rect                frame;
		Rect                title;
		std::array<Rect, 3> label;
		std::array<Rect, 3> dec;
		std::array<Rect, 3> value;
		std::array<Rect, 3> inc;
		std::array<Rect, 3> lock;
		Rect                reset;
		Rect                step;
		Rect                arrows;
		float               scale{ 1.0f };
	};

	// The scale window: the selected part's size (a factor), with < and >, Reset and Step.
	enum class ScaleAction : std::uint8_t
	{
		kNone,
		kDec,
		kInc,
		kReset,
		kStep,
		kBackground
	};

	struct ScaleLayout
	{
		Rect  frame;
		Rect  title;
		Rect  label;
		Rect  dec;
		Rect  value;
		Rect  inc;
		Rect  reset;
		Rect  step;
		float scale{ 1.0f };
	};

	inline constexpr float kMinPartScale = 0.25f;
	inline constexpr float kMaxPartScale = 4.0f;

	[[nodiscard]] ScaleAction HitScale(const ScaleLayout& a_layout, Vec2 a_cursor) noexcept;
	// 0.01 -> 0.05 -> 0.25 -> 0.01
	[[nodiscard]] float NextScaleStep(float a_step) noexcept;
	// a_value nudged by a_steps steps, on the step's grid, kept within the limits
	[[nodiscard]] float StepScale(float a_value, float a_step, int a_steps) noexcept;

	struct ExperimentalLayout
	{
		Rect                frame;
		Rect                title;
		std::array<Rect, 2> label;  // distance, angle
		std::array<Rect, 2> dec;
		std::array<Rect, 2> value;
		std::array<Rect, 2> inc;
		Rect                reset;
		float               scale{ 1.0f };
	};

	// ---- node window: point one attachment node of the part another way

	enum class NodeAction : std::uint8_t
	{
		kNone,
		kPrev,
		kNext,
		kDecX,
		kIncX,
		kDecY,
		kIncY,
		kDecZ,
		kIncZ,
		kReset,
		kStep,
		kToggleArrows,
		kTogglePickList,
		kFloorDec,
		kFloorInc,
		kFloorReset,
		kToggleAnyNode,
		kBackground
	};

	struct NodeLayout
	{
		Rect                frame;
		Rect                title;
		Rect                prev, value, next;  // which node
		std::array<Rect, 3> label;
		std::array<Rect, 3> dec;
		std::array<Rect, 3> angle;
		std::array<Rect, 3> inc;
		Rect                reset;
		Rect                step;
		Rect                arrows;
		Rect                pickHeading;  // section: Right-Click Select Menu (divider above)
		Rect                pickList;  // right-click parts list on / off
		Rect                floorHeading;  // section: Deck Control Increments (divider above)
		Rect                floorDec, floorValue, floorInc, floorReset;  // the builder's R / F height step
		Rect                rulesHeading;  // section: Attachment Rules (divider above)
		Rect                anyNode;  // any node type connects (distance only) on / off
		float               scale{ 1.0f };
		bool                rotation{ true };  // the node rotation rows are shown (off: their rects are empty)
	};

	[[nodiscard]] NodeAction HitNode(const NodeLayout& a_layout, Vec2 a_cursor) noexcept;

	// The windows, stacked in one column (axis, position, experimental) kept clear of the
	// builder's own UI: the part bar and buttons along the bottom, credits top right, the zoom scale
	// on the right edge. If the column is too tall, the experimental window moves beside it.
	struct ControlsLayout
	{
		PanelLayout        axis;
		PositionLayout     position;
		ScaleLayout        size;  // the scale window
		NodeLayout         node;
		ExperimentalLayout experimental;
		bool               showNodes{ false };
		bool               showExperimental{ false };
	};

	// a_dock: bottom-right of the column just above the builder's errors / warnings line, its right edge
	// a few pixels left of the deck scale's readout (a_anchor is then unused).
	[[nodiscard]] ControlsLayout LayoutControls(Vec2 a_anchor, Vec2 a_display, float a_uiScale, bool a_showExperimental, bool a_dock = false,
		bool a_showNodes = false, bool a_nodeRotation = true);

	[[nodiscard]] AdvancedAction HitPosition(const PositionLayout& a_layout, Vec2 a_cursor) noexcept;
	[[nodiscard]] AdvancedAction HitExperimental(const ExperimentalLayout& a_layout, Vec2 a_cursor) noexcept;

	struct AdvancedState
	{
		Vec3  offset;               // metres, ship axes
		float step{ 0.1f };         // metres
		bool  arrows{ true };
		float distanceScale{ 1.0f };
		float angleTolerance{ 18.0f };  // degrees
	};

	inline constexpr float kDefaultDistanceScale = 1.0f;
	inline constexpr float kDefaultAngleTolerance = 45.5f;  // a turned node mates like the nearest way the part's nodes faced

	inline constexpr float kMaxShift = 5.0f;  // metres on each axis

	[[nodiscard]] float NextShiftStep(float a_step) noexcept;

	// Applies an advanced-panel action. Returns true if the shift changed.
	bool ApplyAdvancedAction(AdvancedState& a_state, AdvancedAction a_action) noexcept;

	// ---- axis locks: a padlock on each turn row and each shift row
	// A locked axis keeps its value whatever else changes: rings, arrows, keys, typed angles, Reset and
	// Paste all leave it alone. The locks apply to whichever part is selected.
	struct AxisLocks
	{
		std::array<bool, 3> turn{};   // X, Y, Z angle
		std::array<bool, 3> shift{};  // X, Y, Z shift

		[[nodiscard]] int  Bits() const noexcept;  // turn in bits 0-2, shift in bits 3-5 (the INI value)
		static AxisLocks   FromBits(int a_bits) noexcept;
	};

	// a_after with each locked angle put back to its value in a_before (everything else as in a_after).
	[[nodiscard]] PanelState KeepLocked(const PanelState& a_before, PanelState a_after, const std::array<bool, 3>& a_locked) noexcept;
	// The same for a shift.
	[[nodiscard]] Vec3 KeepLockedShift(Vec3 a_before, Vec3 a_after, const std::array<bool, 3>& a_locked) noexcept;
}
