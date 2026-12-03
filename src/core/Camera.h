#pragma once
// Copy of the camera data needed to project world points to the screen, taken on the game thread so
// the overlay (render thread) never touches live engine objects. Projection mirrors
// RE::NiCamera::WorldToScreen from CommonLibSF.

#include "core/Math.h"

namespace sac
{
	struct CameraSnapshot
	{
		bool  valid{ false };
		float worldToCam[4][4]{};
	};

	struct Projected
	{
		Vec2  px;              // pixels, origin top-left
		float depth{ 0.0f };   // homogeneous w; larger is further away
		bool  visible{ false };
	};

	[[nodiscard]] inline Projected Project(const CameraSnapshot& a_cam, Vec3 p, Vec2 a_display) noexcept
	{
		Projected out;
		if (!a_cam.valid) {
			return out;
		}
		const auto& w = a_cam.worldToCam;
		const float trace = p.x * w[3][0] + p.y * w[3][1] + p.z * w[3][2] + w[3][3];
		if (!(trace > 1e-5f)) {
			return out;
		}
		const float inv = 1.0f / trace;
		const float nx = (p.x * w[0][0] + p.y * w[0][1] + p.z * w[0][2] + w[0][3]) * inv;  // -1..1, +1 right
		const float ny = (p.x * w[1][0] + p.y * w[1][1] + p.z * w[1][2] + w[1][3]) * inv;  // -1..1, +1 top
		out.px = { (nx + 1.0f) * 0.5f * a_display.x, (1.0f - ny) * 0.5f * a_display.y };
		out.depth = trace;
		out.visible = std::isfinite(out.px.x) && std::isfinite(out.px.y);
		return out;
	}
}
