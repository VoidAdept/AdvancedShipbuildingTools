// Gizmo.cpp -- the rotation rings and shift arrows as screen geometry, and turning mouse drags into
// angles and distances (see Gizmo.h). No game code here: the unit tests run it on any machine.
#include "core/Gizmo.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace sac
{
	namespace
	{
		// Rings never get grabbed with less leverage than this, so an edge-on ring stays usable.
		constexpr float kMinDragRadiusPx = 40.0f;
	}

	// Projects the three rings (circles about the part's centre, each in its gimbal plane, see Math.h) to
	// the screen as polylines of a_segments points each, noting which points are on the far side.
	GizmoGeometry BuildGizmo(const GizmoInput& a_in, int a_segments)
	{
		GizmoGeometry geo;
		const auto    c = Project(a_in.camera, a_in.center, a_in.display);
		if (!c.visible || a_segments < 8) {
			return geo;
		}
		geo.centerPx = c.px;
		geo.centerDepth = c.depth;

		float radiusSum = 0.0f;
		int   radiusCount = 0;

		for (int k = 0; k < 3; ++k) {
			const RingFrame& f = a_in.frames[k];
			RingScreen&      r = geo.rings[k];
			r.px.reserve(a_segments);
			r.depth.reserve(a_segments);
			r.t.reserve(a_segments);
			r.visible.reserve(a_segments);
			for (int i = 0; i < a_segments; ++i) {
				const float t = (2.0f * kPi * static_cast<float>(i)) / static_cast<float>(a_segments);
				const Vec3  w = a_in.center + (f.u * std::cos(t) + f.v * std::sin(t)) * a_in.radius;
				const auto  p = Project(a_in.camera, w, a_in.display);
				r.px.push_back(p.px);
				r.depth.push_back(p.depth);
				r.t.push_back(t);
				r.visible.push_back(p.visible);
				if (p.visible) {
					radiusSum += (p.px - c.px).Length();
					++radiusCount;
				}
			}
		}

		geo.screenRadius = radiusCount > 0 ? radiusSum / static_cast<float>(radiusCount) : 0.0f;
		geo.valid = radiusCount > 0;
		return geo;
	}

	// Distance from a point to a line segment, in pixels.
	float DistanceToSegment(Vec2 p, Vec2 a, Vec2 b) noexcept
	{
		const Vec2  ab = b - a;
		const float len2 = ab.Dot(ab);
		if (len2 <= 1e-12f) {
			return (p - a).Length();
		}
		const float t = std::clamp((p - a).Dot(ab) / len2, 0.0f, 1.0f);
		return (p - (a + ab * t)).Length();
	}

	// The ring under the cursor (within a_thresholdPx of its line), preferring the front halves: points on
	// the far side count as a_backPenaltyPx further away. Also returns the ring's direction at that spot,
	// which is the direction a drag along the ring turns it.
	RingHit HitTestRings(const GizmoGeometry& a_geo, Vec2 a_cursor, float a_thresholdPx, float a_backPenaltyPx)
	{
		RingHit best;
		if (!a_geo.valid) {
			return best;
		}
		float bestScore = std::numeric_limits<float>::max();

		for (int k = 0; k < 3; ++k) {
			const RingScreen& r = a_geo.rings[k];
			const std::size_t n = r.px.size();
			for (std::size_t i = 0; i < n; ++i) {
				const std::size_t j = (i + 1) % n;
				if (!r.visible[i] || !r.visible[j]) {
					continue;
				}
				const float d = DistanceToSegment(a_cursor, r.px[i], r.px[j]);
				if (d > a_thresholdPx) {
					continue;
				}
				const bool  back = 0.5f * (r.depth[i] + r.depth[j]) > a_geo.centerDepth;
				const float score = d + (back ? a_backPenaltyPx : 0.0f);
				if (score < bestScore) {
					const Vec2 dir = (r.px[j] - r.px[i]).Normalized();
					if (dir.Length() < 0.5f) {
						continue;  // degenerate segment
					}
					bestScore = score;
					best.axis = k;
					best.distance = d;
					best.tangent = dir;
				}
			}
		}
		return best;
	}

	// A drag on a ring: moving the cursor along the ring's tangent turns it as if dragging a point on the
	// rim, so one ring radius of movement is one radian.
	void RingDrag::Begin(int a_axis, Vec2 a_cursor, Vec2 a_tangent, float a_screenRadius, int a_startValue) noexcept
	{
		_axis = a_axis;
		_start = a_cursor;
		_tangent = a_tangent.Normalized();
		_radius = std::max(a_screenRadius, kMinDragRadiusPx);
		_startValue = a_startValue;
	}

	float RingDrag::RawDelta(Vec2 a_cursor) const noexcept
	{
		if (!Active()) {
			return 0.0f;
		}
		const float alongPx = (a_cursor - _start).Dot(_tangent);
		return (alongPx / _radius) * kRadToDeg;
	}

	int RingDrag::Update(Vec2 a_cursor, int a_step) const noexcept
	{
		if (!Active()) {
			return _startValue;
		}
		return WrapDegrees(SnapDegrees(static_cast<float>(_startValue) + RawDelta(a_cursor), a_step));
	}

	// Projects the six shift arrows (+/- X, Y, Z from the part's centre, from a_inner to a_outer metres).
	ArrowGeometry BuildArrows(Vec3 a_center, float a_inner, float a_outer, const CameraSnapshot& a_camera, Vec2 a_display)
	{
		ArrowGeometry geo;
		const auto    c = Project(a_camera, a_center, a_display);
		if (!c.visible) {
			return geo;
		}
		static constexpr Vec3 kAxes[3]{ { 1.0f, 0.0f, 0.0f }, { 0.0f, 1.0f, 0.0f }, { 0.0f, 0.0f, 1.0f } };
		for (int k = 0; k < 3; ++k) {
			const Vec3 e = kAxes[k];
			const auto pi = Project(a_camera, a_center + e * a_inner, a_display);
			const auto pt = Project(a_camera, a_center + e * a_outer, a_display);
			const auto mi = Project(a_camera, a_center - e * a_inner, a_display);
			const auto mt = Project(a_camera, a_center - e * a_outer, a_display);
			auto&      a = geo.axes[k];
			a.visible = pi.visible && pt.visible && mi.visible && mt.visible;
			if (!a.visible) {
				continue;
			}
			a.plusInner = pi.px;
			a.plusTip = pt.px;
			a.minusInner = mi.px;
			a.minusTip = mt.px;
			a.depth = pt.depth;
			// screen motion per metre at the centre (the drag is a local, linear approximation)
			const auto one = Project(a_camera, a_center + e * 0.5f, a_display);
			a.pxPerMetre = one.visible ? (one.px - c.px) * 2.0f : (pt.px - pi.px) * (1.0f / std::max(a_outer - a_inner, 1e-3f));
			geo.valid = true;
		}
		return geo;
	}

	// The arrow under the cursor (index 0..5), or -1.
	int HitTestArrows(const ArrowGeometry& a_geo, Vec2 a_cursor, float a_thresholdPx) noexcept
	{
		int   best = -1;
		float bestDist = a_thresholdPx;
		for (int k = 0; k < 3; ++k) {
			const auto& a = a_geo.axes[k];
			if (!a.visible) {
				continue;
			}
			const float d = std::min(DistanceToSegment(a_cursor, a.plusInner, a.plusTip), DistanceToSegment(a_cursor, a.minusInner, a.minusTip));
			if (d < bestDist) {
				bestDist = d;
				best = k;
			}
		}
		return best;
	}

	// A drag on a shift arrow: cursor movement along the arrow's screen direction, converted to metres by
	// how many pixels one metre along that axis covers on screen, snapped to the step and limited.
	void ArrowDrag::Begin(int a_axis, Vec2 a_cursor, Vec2 a_pxPerMetre, float a_startValue) noexcept
	{
		_axis = a_axis;
		_start = a_cursor;
		_pxPerMetre = a_pxPerMetre;
		_startValue = a_startValue;
	}

	float ArrowDrag::Update(Vec2 a_cursor, float a_step, float a_limit) const noexcept
	{
		const float len2 = _pxPerMetre.Dot(_pxPerMetre);
		if (_axis < 0 || len2 < 1.0f || a_step <= 0.0f) {
			return _startValue;  // edge-on: under a pixel per metre, the arrow cannot be dragged
		}
		const float metres = (a_cursor - _start).Dot(_pxPerMetre) / len2;
		const float v = std::round((_startValue + metres) / a_step) * a_step;
		return std::clamp(std::round(v * 1000.0f) / 1000.0f, -a_limit, a_limit);
	}
}
