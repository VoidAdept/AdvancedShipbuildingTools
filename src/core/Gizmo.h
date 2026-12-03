#pragma once
// Rotation rings: geometry projected to the screen, hit-testing and drag-to-angle conversion.
// Pure logic; drawing happens in ui/Overlay.cpp.

#include <array>
#include <vector>

#include "core/Camera.h"
#include "core/Math.h"

namespace sac
{
	struct RingScreen
	{
		std::vector<Vec2>  px;       // closed loop, px[i] is at parameter t[i]
		std::vector<float> depth;
		std::vector<float> t;        // radians
		std::vector<bool>  visible;
	};

	struct GizmoGeometry
	{
		bool                      valid{ false };
		Vec2                      centerPx;
		float                     centerDepth{ 0.0f };
		float                     screenRadius{ 0.0f };  // approx. ring radius on screen, pixels
		std::array<RingScreen, 3> rings;                 // X, Y, Z
	};

	struct GizmoInput
	{
		Vec3                     center;
		float                    radius{ 1.0f };
		std::array<RingFrame, 3> frames;
		CameraSnapshot           camera;
		Vec2                     display;
	};

	[[nodiscard]] GizmoGeometry BuildGizmo(const GizmoInput& a_in, int a_segments = 96);

	struct RingHit
	{
		int   axis{ -1 };       // 0 = X, 1 = Y, 2 = Z, -1 = none
		float distance{ 0.0f };
		Vec2  tangent;          // screen direction of increasing angle at the hit point
	};

	// a_backPenaltyPx is added to the distance of segments behind the gizmo centre so the
	// visible (front) half of a ring wins when two rings cross on screen.
	[[nodiscard]] RingHit HitTestRings(const GizmoGeometry& a_geo, Vec2 a_cursor, float a_thresholdPx,
		float a_backPenaltyPx = 4.0f);

	// Converts cursor movement along the grabbed ring's tangent into a snapped absolute angle.
	class RingDrag
	{
	public:
		void Begin(int a_axis, Vec2 a_cursor, Vec2 a_tangent, float a_screenRadius, int a_startValue) noexcept;
		void End() noexcept { _axis = -1; }

		[[nodiscard]] bool Active() const noexcept { return _axis >= 0; }
		[[nodiscard]] int  ActiveAxis() const noexcept { return _axis; }

		// Returns the new absolute angle (degrees, wrapped to (-180, 180], multiple of a_step).
		[[nodiscard]] int Update(Vec2 a_cursor, int a_step) const noexcept;

		// Raw (unsnapped) delta in degrees, for display.
		[[nodiscard]] float RawDelta(Vec2 a_cursor) const noexcept;

	private:
		int   _axis{ -1 };
		Vec2  _start;
		Vec2  _tangent;
		float _radius{ 1.0f };
		int   _startValue{ 0 };
	};

	// Smallest distance from p to the segment ab.
	[[nodiscard]] float DistanceToSegment(Vec2 p, Vec2 a, Vec2 b) noexcept;

	// ---- shift arrows: one double-headed arrow per ship axis, outside the rings

	struct ArrowScreen
	{
		bool  visible{ false };
		Vec2  plusInner, plusTip;    // the + half, from near the rings out to its head
		Vec2  minusInner, minusTip;  // the - half
		Vec2  pxPerMetre;            // screen movement for one metre along +axis
		float depth{ 0.0f };         // of the + tip (larger is further)
	};

	struct ArrowGeometry
	{
		bool                       valid{ false };
		std::array<ArrowScreen, 3> axes;  // ship X, Y, Z
	};

	// a_inner / a_outer: distance of each half's start and head from the centre, metres.
	[[nodiscard]] ArrowGeometry BuildArrows(Vec3 a_center, float a_inner, float a_outer, const CameraSnapshot& a_camera, Vec2 a_display);

	// The axis whose arrow is under the cursor, or -1.
	[[nodiscard]] int HitTestArrows(const ArrowGeometry& a_geo, Vec2 a_cursor, float a_thresholdPx) noexcept;

	// Converts cursor movement along a grabbed arrow into a shift in metres, snapped to a step.
	class ArrowDrag
	{
	public:
		void Begin(int a_axis, Vec2 a_cursor, Vec2 a_pxPerMetre, float a_startValue) noexcept;
		void End() noexcept { _axis = -1; }

		[[nodiscard]] bool Active() const noexcept { return _axis >= 0; }
		[[nodiscard]] int  ActiveAxis() const noexcept { return _axis; }

		// The new value: start + movement along the arrow, a multiple of a_step, within +-a_limit.
		[[nodiscard]] float Update(Vec2 a_cursor, float a_step, float a_limit) const noexcept;

	private:
		int   _axis{ -1 };
		Vec2  _start;
		Vec2  _pxPerMetre;
		float _startValue{ 0.0f };
	};
}
