#pragma once
// Advanced Shipbuilding Tools - pure math (no game / Windows dependencies, unit-tested on any platform).
//
// Conventions
//   * Column vectors, v' = M * v, matrices stored row-major (same as RE::NiMatrix3 entry[row][col]).
//   * Rotation offsets are integer degrees applied as a Z-Y-X gimbal:  Roff = Rz(z) * Ry(y) * Rx(x).
//     Each ring of the gizmo is drawn in its gimbal frame, so dragging a ring changes exactly one of
//     the three values shown in the panel.
//   * "Ship" space:  local' = Roff * original   (axes follow the ship)
//     "Local" space: local' = original * Roff   (axes follow the part)

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

namespace sac
{
	inline constexpr float kPi = 3.14159265358979323846f;
	inline constexpr float kDegToRad = kPi / 180.0f;
	inline constexpr float kRadToDeg = 180.0f / kPi;

	struct Vec2
	{
		float x{ 0.0f };
		float y{ 0.0f };

		constexpr Vec2 operator+(Vec2 o) const noexcept { return { x + o.x, y + o.y }; }
		constexpr Vec2 operator-(Vec2 o) const noexcept { return { x - o.x, y - o.y }; }
		constexpr Vec2 operator*(float s) const noexcept { return { x * s, y * s }; }
		[[nodiscard]] constexpr float Dot(Vec2 o) const noexcept { return x * o.x + y * o.y; }
		[[nodiscard]] float           Length() const noexcept { return std::sqrt(Dot(*this)); }
		[[nodiscard]] Vec2            Normalized() const noexcept
		{
			const float l = Length();
			return l > 1e-6f ? Vec2{ x / l, y / l } : Vec2{};
		}
	};

	struct Vec3
	{
		float x{ 0.0f };
		float y{ 0.0f };
		float z{ 0.0f };

		constexpr Vec3 operator+(Vec3 o) const noexcept { return { x + o.x, y + o.y, z + o.z }; }
		constexpr Vec3 operator-(Vec3 o) const noexcept { return { x - o.x, y - o.y, z - o.z }; }
		constexpr Vec3 operator*(float s) const noexcept { return { x * s, y * s, z * s }; }
		[[nodiscard]] constexpr float Dot(Vec3 o) const noexcept { return x * o.x + y * o.y + z * o.z; }
		[[nodiscard]] constexpr Vec3  Cross(Vec3 o) const noexcept
		{
			return { y * o.z - z * o.y, z * o.x - x * o.z, x * o.y - y * o.x };
		}
		[[nodiscard]] float Length() const noexcept { return std::sqrt(Dot(*this)); }
		[[nodiscard]] Vec3  Normalized() const noexcept
		{
			const float l = Length();
			return l > 1e-6f ? Vec3{ x / l, y / l, z / l } : Vec3{};
		}
	};

	struct Mat3
	{
		float m[3][3]{ { 1, 0, 0 }, { 0, 1, 0 }, { 0, 0, 1 } };

		[[nodiscard]] static constexpr Mat3 Identity() noexcept { return {}; }

		[[nodiscard]] static Mat3 RotX(float a_rad) noexcept
		{
			const float c = std::cos(a_rad), s = std::sin(a_rad);
			return { { { 1, 0, 0 }, { 0, c, -s }, { 0, s, c } } };
		}
		[[nodiscard]] static Mat3 RotY(float a_rad) noexcept
		{
			const float c = std::cos(a_rad), s = std::sin(a_rad);
			return { { { c, 0, s }, { 0, 1, 0 }, { -s, 0, c } } };
		}
		[[nodiscard]] static Mat3 RotZ(float a_rad) noexcept
		{
			const float c = std::cos(a_rad), s = std::sin(a_rad);
			return { { { c, -s, 0 }, { s, c, 0 }, { 0, 0, 1 } } };
		}

		[[nodiscard]] Mat3 operator*(const Mat3& o) const noexcept
		{
			Mat3 r;
			for (int i = 0; i < 3; ++i) {
				for (int j = 0; j < 3; ++j) {
					r.m[i][j] = m[i][0] * o.m[0][j] + m[i][1] * o.m[1][j] + m[i][2] * o.m[2][j];
				}
			}
			return r;
		}

		[[nodiscard]] Vec3 operator*(Vec3 v) const noexcept
		{
			return { m[0][0] * v.x + m[0][1] * v.y + m[0][2] * v.z,
				m[1][0] * v.x + m[1][1] * v.y + m[1][2] * v.z,
				m[2][0] * v.x + m[2][1] * v.y + m[2][2] * v.z };
		}

		[[nodiscard]] Mat3 Transposed() const noexcept
		{
			Mat3 r;
			for (int i = 0; i < 3; ++i) {
				for (int j = 0; j < 3; ++j) {
					r.m[i][j] = m[j][i];
				}
			}
			return r;
		}

		[[nodiscard]] Vec3 Column(int a_c) const noexcept { return { m[0][a_c], m[1][a_c], m[2][a_c] }; }

		[[nodiscard]] float MaxAbsDiff(const Mat3& o) const noexcept
		{
			float d = 0.0f;
			for (int i = 0; i < 3; ++i) {
				for (int j = 0; j < 3; ++j) {
					d = std::fmax(d, std::fabs(m[i][j] - o.m[i][j]));
				}
			}
			return d;
		}
	};

	// ------------------------------------------------------------------------------------------
	// Degree handling

	// Wraps to the half-open range (-180, 180].
	[[nodiscard]] inline int WrapDegrees(int a_deg) noexcept
	{
		int d = a_deg % 360;
		if (d <= -180) {
			d += 360;
		} else if (d > 180) {
			d -= 360;
		}
		return d;
	}

	// Rounds to the nearest multiple of a_step (ties away from zero). a_step <= 0 is treated as 1.
	[[nodiscard]] inline int SnapDegrees(float a_deg, int a_step) noexcept
	{
		const int   step = a_step > 0 ? a_step : 1;
		const float q = a_deg / static_cast<float>(step);
		return static_cast<int>(std::lround(q)) * step;
	}

	// The steps offered by the panel's step button, in order.
	inline constexpr std::array<int, 5> kStepChoices{ 1, 5, 15, 45, 90 };

	[[nodiscard]] inline int NextStep(int a_current) noexcept
	{
		for (std::size_t i = 0; i < kStepChoices.size(); ++i) {
			if (kStepChoices[i] == a_current) {
				return kStepChoices[(i + 1) % kStepChoices.size()];
			}
		}
		return 5;
	}

	[[nodiscard]] inline bool IsValidStep(int a_step) noexcept
	{
		for (const int s : kStepChoices) {
			if (s == a_step) {
				return true;
			}
		}
		return false;
	}

	// ------------------------------------------------------------------------------------------
	// Axis angles

	enum class Axis : std::uint8_t
	{
		kX = 0,
		kY = 1,
		kZ = 2
	};

	enum class Space : std::uint8_t
	{
		kShip = 0,
		kLocal = 1
	};

	struct AxisAngles
	{
		int x{ 0 };
		int y{ 0 };
		int z{ 0 };

		[[nodiscard]] int& operator[](Axis a) noexcept { return a == Axis::kX ? x : (a == Axis::kY ? y : z); }
		[[nodiscard]] int  operator[](Axis a) const noexcept { return a == Axis::kX ? x : (a == Axis::kY ? y : z); }
		[[nodiscard]] bool IsZero() const noexcept { return x == 0 && y == 0 && z == 0; }
		bool               operator==(const AxisAngles&) const = default;
	};

	// Re-quantises every component to a_step and wraps it. Used when the step changes or when a part
	// is restricted to 90 degree increments.
	[[nodiscard]] inline AxisAngles Quantize(AxisAngles a, int a_step) noexcept
	{
		return { WrapDegrees(SnapDegrees(static_cast<float>(a.x), a_step)),
			WrapDegrees(SnapDegrees(static_cast<float>(a.y), a_step)),
			WrapDegrees(SnapDegrees(static_cast<float>(a.z), a_step)) };
	}

	// Adds a_delta steps to one component (arrow buttons / keyboard).
	[[nodiscard]] inline AxisAngles Nudge(AxisAngles a, Axis a_axis, int a_steps, int a_step) noexcept
	{
		a[a_axis] = WrapDegrees(SnapDegrees(static_cast<float>(a[a_axis]), a_step) + a_steps * a_step);
		return a;
	}

	[[nodiscard]] inline Mat3 OffsetMatrix(const AxisAngles& a) noexcept
	{
		return Mat3::RotZ(a.z * kDegToRad) * Mat3::RotY(a.y * kDegToRad) * Mat3::RotX(a.x * kDegToRad);
	}

	// New local rotation of the part given its original local rotation.
	[[nodiscard]] inline Mat3 ComposeLocal(const Mat3& a_original, const AxisAngles& a, Space a_space) noexcept
	{
		const Mat3 off = OffsetMatrix(a);
		return a_space == Space::kShip ? off * a_original : a_original * off;
	}

	// Decomposes M = Rx(x) * Ry(y) * Rz(z) into radians (x, y, z). Same convention as
	// NiMatrix3::ToEulerAnglesXYZ in CommonLibSSE; written here because the Starfield address for the
	// engine version of this function is not mapped for 1.16.244.
	// Exact near y = +-90 deg too: some mods place pieces pitched just short of 90 deg (Antares Supra has
	// hundreds at 89.75 deg). Snapping those to the gimbal-lock branch (as a plain asin test does) lost up
	// to 0.25 deg, so the angle written to a reference no longer matched its 3D; when the builder later
	// rebuilt the 3D from the reference, the piece looked reset and was turned a second time. So: y from
	// atan2 (accurate at any pitch), and x and z from atan2 of the scaled terms, which stay accurate until
	// the pitch is truly 90 deg; only then is x + z (or x - z) all that is defined.
	[[nodiscard]] inline Vec3 EulerXYZFromMatrix(const Mat3& a_m) noexcept
	{
		const double s = std::clamp(static_cast<double>(a_m.m[0][2]), -1.0, 1.0);
		const double c = std::hypot(static_cast<double>(a_m.m[0][0]), static_cast<double>(a_m.m[0][1]));
		const double y = std::atan2(s, c);
		if (c > 1e-6) {
			return { static_cast<float>(std::atan2(-static_cast<double>(a_m.m[1][2]), static_cast<double>(a_m.m[2][2]))),
				static_cast<float>(y),
				static_cast<float>(std::atan2(-static_cast<double>(a_m.m[0][1]), static_cast<double>(a_m.m[0][0]))) };
		}
		// truly at y = +-90 deg: put it all in x
		if (s > 0.0) {
			return { std::atan2(a_m.m[1][0], a_m.m[1][1]), kPi * 0.5f, 0.0f };
		}
		return { -std::atan2(a_m.m[1][0], a_m.m[1][1]), -kPi * 0.5f, 0.0f };
	}

	[[nodiscard]] inline Mat3 MatrixFromEulerXYZ(Vec3 a_rad) noexcept
	{
		return Mat3::RotX(a_rad.x) * Mat3::RotY(a_rad.y) * Mat3::RotZ(a_rad.z);
	}

	// A reference's stored angle (radians) -> the rotation the engine gives its 3D: Rz * Ry * Rx.
	// Verified against the builder log: angle (90, 0, 270) deg produced local.rotate
	// [(0,0,-1), (-1,0,0), (0,1,0)].
	[[nodiscard]] inline Mat3 EngineMatrixFromAngle(Vec3 a_rad) noexcept
	{
		return Mat3::RotZ(a_rad.z) * Mat3::RotY(a_rad.y) * Mat3::RotX(a_rad.x);
	}

	// How a part with that angle is drawn: x_world = DrawnMatrix(angle) * x_part. The engine matrix
	// (also the rows of the 3D's world rotate) is the transpose: in the engine's convention a positive
	// angle turns clockwise (an X angle of +30 degrees tips the nose down). Node positions, node facings
	// and anything else on a part are placed with this.
	[[nodiscard]] inline Mat3 DrawnMatrix(Vec3 a_rad) noexcept
	{
		return EngineMatrixFromAngle(a_rad).Transposed();
	}

	// Inverse of EngineMatrixFromAngle: Rz*Ry*Rx = (Rx(-x)*Ry(-y)*Rz(-z))^T.
	[[nodiscard]] inline Vec3 AngleFromEngineMatrix(const Mat3& a_m) noexcept
	{
		const Vec3 e = EulerXYZFromMatrix(a_m.Transposed());
		return { -e.x, -e.y, -e.z };
	}

	// One ring of the gizmo, in world space. axis = u x v; a point on the ring is
	// center + radius * (u cos t + v sin t), and rotating the part by +d about this ring moves that
	// point to parameter t + d.
	struct RingFrame
	{
		Vec3 axis;
		Vec3 u;
		Vec3 v;
	};

	// a_parentWorld: world rotation of the part's parent node (the ship).
	// Returns frames for X, Y, Z (index 0, 1, 2).
	[[nodiscard]] inline std::array<RingFrame, 3> GimbalFrames(const Mat3& a_parentWorld,
		const Mat3& a_originalLocal, const AxisAngles& a, Space a_space) noexcept
	{
		const Mat3 base = a_space == Space::kShip ? a_parentWorld : a_parentWorld * a_originalLocal;
		const Mat3 fz = base;
		const Mat3 fy = base * Mat3::RotZ(a.z * kDegToRad);
		const Mat3 fx = fy * Mat3::RotY(a.y * kDegToRad);

		const auto make = [](const Mat3& f, int k) {
			return RingFrame{ f.Column(k).Normalized(), f.Column((k + 1) % 3).Normalized(),
				f.Column((k + 2) % 3).Normalized() };
		};
		return { make(fx, 0), make(fy, 1), make(fz, 2) };
	}
}
