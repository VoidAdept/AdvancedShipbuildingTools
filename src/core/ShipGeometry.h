#pragma once
// Platform-independent geometry of ship parts and their attachment nodes: where a node is and which
// way it faces, in a piece's frame and in the ship. Shared by the game code and the unit tests.

#include <algorithm>
#include <cmath>

#include "core/Math.h"

namespace sac::geom
{
	// The way a node faces on its piece, from the rotation in its snap template record (degrees): the
	// +Y axis of the node's frame, Rx * Ry * Rz transposed. Measured against the builder's own nodes:
	// (0,0,0) at (0,4,0) faces +Y, (0,0,90) at (4,0,0) faces +X, (270,0,0) on top faces +Z,
	// (90,0,180) on the bottom faces -Z.
	[[nodiscard]] inline Vec3 RecordFacing(Vec3 a_rotDeg) noexcept
	{
		const Mat3 m = MatrixFromEulerXYZ(a_rotDeg * kDegToRad);
		return (m.Transposed() * Vec3{ 0.0f, 1.0f, 0.0f }).Normalized();
	}

	// The record gives the axis reliably but not always the sense (a part's top and bottom nodes can
	// both read "up"): a node that sits off the middle along that axis faces away from it.
	[[nodiscard]] inline Vec3 OrientFacing(Vec3 a_facing, Vec3 a_fromMiddle) noexcept
	{
		return a_facing.Dot(a_fromMiddle) < -0.25f ? a_facing * -1.0f : a_facing;
	}

	// The part axis (+-X, +-Y, +-Z) along which a node sits furthest from the middle; zero for a node
	// in the middle or between axes.
	[[nodiscard]] inline Vec3 AxisFromMiddle(Vec3 a_v) noexcept
	{
		const float ax = std::fabs(a_v.x), ay = std::fabs(a_v.y), az = std::fabs(a_v.z);
		const float big = std::max({ ax, ay, az });
		if (big < 0.25f || big < 0.6f * a_v.Length()) {
			return {};
		}
		if (big == ax) {
			return { a_v.x > 0 ? 1.0f : -1.0f, 0.0f, 0.0f };
		}
		if (big == ay) {
			return { 0.0f, a_v.y > 0 ? 1.0f : -1.0f, 0.0f };
		}
		return { 0.0f, 0.0f, a_v.z > 0 ? 1.0f : -1.0f };
	}

	// A rigid placement: x -> r x + t.
	struct Pose
	{
		Mat3 r = Mat3::Identity();
		Vec3 t;

		[[nodiscard]] Vec3 operator()(Vec3 a_x) const noexcept { return r * a_x + t; }
		[[nodiscard]] Vec3 Dir(Vec3 a_d) const noexcept { return r * a_d; }
		[[nodiscard]] Pose operator*(const Pose& a_o) const noexcept { return { r * a_o.r, r * a_o.t + t }; }
		[[nodiscard]] Pose Inverse() const noexcept
		{
			const Mat3 rt = r.Transposed();
			return { rt, (rt * t) * -1.0f };
		}
	};

	// A reference's pose as drawn: its position and its drawn rotation (see DrawnMatrix).
	[[nodiscard]] inline Pose RefPose(Vec3 a_position, Vec3 a_angleRad) noexcept
	{
		return { DrawnMatrix(a_angleRad), a_position };
	}

	// How the game's snap code places a node: position + sum local[i] * row[i] of the matrix it reads
	// for the reference (rows at +0/+0x10/+0x20 of the 16-float buffer).
	[[nodiscard]] inline Vec3 SnapCodePlace(const float* a_rows, Vec3 a_position, Vec3 a_local) noexcept
	{
		return { a_position.x + a_local.x * a_rows[0] + a_local.y * a_rows[4] + a_local.z * a_rows[8],
			a_position.y + a_local.x * a_rows[1] + a_local.y * a_rows[5] + a_local.z * a_rows[9],
			a_position.z + a_local.x * a_rows[2] + a_local.y * a_rows[6] + a_local.z * a_rows[10] };
	}

	// Angle between two directions, degrees (0 if either is zero).
	[[nodiscard]] inline float AngleDeg(Vec3 a_a, Vec3 a_b) noexcept
	{
		const Vec3 a = a_a.Normalized(), b = a_b.Normalized();
		if (a.Length() < 0.5f || b.Length() < 0.5f) {
			return 0.0f;
		}
		return std::acos(std::clamp(a.Dot(b), -1.0f, 1.0f)) * kRadToDeg;
	}

	// The largest angle (degrees) by which two rotations differ.
	[[nodiscard]] inline float RotationDiffDeg(const Mat3& a_a, const Mat3& a_b) noexcept
	{
		const Mat3  d = a_a.Transposed() * a_b;
		const float c = std::clamp((d.m[0][0] + d.m[1][1] + d.m[2][2] - 1.0f) * 0.5f, -1.0f, 1.0f);
		return std::acos(c) * kRadToDeg;
	}

	// Whether two nodes can join: close enough, and facing each other (opposite directions) within a
	// tolerance. Types are checked by the caller.
	[[nodiscard]] inline bool CanMeet(Vec3 a_at, Vec3 a_dir, Vec3 b_at, Vec3 b_dir, float a_reach, float a_toleranceDeg) noexcept
	{
		if ((a_at - b_at).Length() > a_reach) {
			return false;
		}
		if (a_dir.Length() < 0.5f || b_dir.Length() < 0.5f) {
			return true;  // a node with no known facing: position decides
		}
		return AngleDeg(a_dir, b_dir * -1.0f) <= a_toleranceDeg;
	}

	// A turned piece the builder has written its own placement back over: the mod's turn put back on
	// it. turned / held: the placement the mod wrote and the one the builder held it in when it did;
	// now: what the builder has written since (the held rotation, moved by a drag). Rotations are engine
	// matrices: the mod's turn acts on them from the right.
	// The builder's move since a_held (a drag, and a turn of the whole selection about its middle when
	// it rotates a group): applied to the turned placement as a whole, so a turned part keeps its turn
	// and its place relative to the rest of the moved group. (Poses in the drawn convention.)
	[[nodiscard]] inline Pose ReapplyTurn(const Pose& a_turned, const Pose& a_held, const Pose& a_now) noexcept
	{
		const Mat3 w = a_now.r * a_held.r.Transposed();
		return { w * a_turned.r, a_now.t + w * (a_turned.t - a_held.t) };
	}
}
