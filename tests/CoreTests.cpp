// Unit tests for the platform-independent core (math, projection, gizmo, panel, node geometry).
// They need no game: build and run them on any machine with a C++20 compiler:
//   clang++ -std=c++20 -I src tests/CoreTests.cpp src/core/Gizmo.cpp src/core/Panel.cpp -o core-tests && ./core-tests
// (also built on Windows by `xmake build ast-tests`). Each CHECK prints a line on failure; the last
// line gives the totals, and the exit code is non-zero if anything failed.

#include <array>
#include <cmath>
#include <cstdio>
#include <string>

#include "core/Camera.h"
#include "core/Gizmo.h"
#include "core/Math.h"
#include "core/Panel.h"
#include "core/ShipGeometry.h"
#include "game/ShipModel.h"

using namespace sac;

static int g_failures = 0;
static int g_checks = 0;

#define CHECK(cond)                                                              \
	do {                                                                         \
		++g_checks;                                                              \
		if (!(cond)) {                                                           \
			++g_failures;                                                        \
			std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);          \
		}                                                                        \
	} while (0)

#define CHECK_NEAR(a, b, eps) CHECK(std::fabs((a) - (b)) <= (eps))

static bool Near(Vec3 a, Vec3 b, float eps = 1e-4f) { return (a - b).Length() <= eps; }

static void TestDegrees()
{
	CHECK(WrapDegrees(0) == 0);
	CHECK(WrapDegrees(180) == 180);
	CHECK(WrapDegrees(-180) == 180);
	CHECK(WrapDegrees(185) == -175);
	CHECK(WrapDegrees(-185) == 175);
	CHECK(WrapDegrees(720) == 0);
	CHECK(WrapDegrees(-725) == -5);

	CHECK(SnapDegrees(2.4f, 5) == 0);
	CHECK(SnapDegrees(2.5f, 5) == 5);
	CHECK(SnapDegrees(-2.5f, 5) == -5);
	CHECK(SnapDegrees(7.4f, 5) == 5);
	CHECK(SnapDegrees(44.0f, 90) == 0);
	CHECK(SnapDegrees(46.0f, 90) == 90);
	CHECK(SnapDegrees(3.0f, 0) == 3);

	CHECK(NextStep(1) == 5);
	CHECK(NextStep(5) == 15);
	CHECK(NextStep(90) == 1);
	CHECK(NextStep(7) == 5);
	CHECK(IsValidStep(45));
	CHECK(!IsValidStep(10));
}

static void TestNudgeQuantize()
{
	AxisAngles a;
	a = Nudge(a, Axis::kX, +1, 5);
	CHECK(a.x == 5 && a.y == 0 && a.z == 0);
	for (int i = 0; i < 36; ++i) {
		a = Nudge(a, Axis::kX, +1, 5);
	}
	CHECK(a.x == -175);  // 5 + 180 = 185 -> -175
	a = Nudge(AxisAngles{ 0, 0, 175 }, Axis::kZ, +1, 5);
	CHECK(a.z == 180);
	a = Nudge(a, Axis::kZ, +1, 5);
	CHECK(a.z == -175);

	// A restricted part that had a 5-degree value gets pushed onto the 90-degree grid.
	CHECK((Quantize(AxisAngles{ 40, 50, -135 }, 90) == AxisAngles{ 0, 90, -90 }) ||
		  (Quantize(AxisAngles{ 40, 50, -135 }, 90) == AxisAngles{ 0, 90, 180 }));
	CHECK((Quantize(AxisAngles{ 12, -7, 3 }, 5) == AxisAngles{ 10, -5, 5 }));

	// Nudging an off-grid value snaps first, then steps.
	a = Nudge(AxisAngles{ 3, 0, 0 }, Axis::kX, +1, 5);
	CHECK(a.x == 10);
}

static void TestRotationMatrices()
{
	const Vec3 ex{ 1, 0, 0 }, ey{ 0, 1, 0 }, ez{ 0, 0, 1 };
	// Right-hand rule: +90 about Z takes X to Y.
	CHECK(Near(Mat3::RotZ(90 * kDegToRad) * ex, ey));
	CHECK(Near(Mat3::RotX(90 * kDegToRad) * ey, ez));
	CHECK(Near(Mat3::RotY(90 * kDegToRad) * ez, ex));

	// Offset matrix order Z * Y * X.
	const AxisAngles a{ 30, -45, 60 };
	const Mat3       expect = Mat3::RotZ(60 * kDegToRad) * Mat3::RotY(-45 * kDegToRad) * Mat3::RotX(30 * kDegToRad);
	CHECK(OffsetMatrix(a).MaxAbsDiff(expect) < 1e-6f);

	// Orthonormal: R * R^T = I
	const Mat3 r = OffsetMatrix(a);
	CHECK((r * r.Transposed()).MaxAbsDiff(Mat3::Identity()) < 1e-5f);

	// Zero offset leaves the original untouched in both spaces.
	const Mat3 orig = Mat3::RotZ(0.3f) * Mat3::RotX(1.1f);
	CHECK(ComposeLocal(orig, {}, Space::kShip).MaxAbsDiff(orig) < 1e-6f);
	CHECK(ComposeLocal(orig, {}, Space::kLocal).MaxAbsDiff(orig) < 1e-6f);
}

// Rotating the part by +d about ring k (in world space) must equal changing component k by +d.
static void TestGimbalConsistency()
{
	const Mat3 parent = Mat3::RotZ(0.7f) * Mat3::RotY(-0.2f);
	const Mat3 orig = Mat3::RotX(0.4f) * Mat3::RotZ(-1.3f);

	for (int spaceIdx = 0; spaceIdx < 2; ++spaceIdx) {
		const Space space = spaceIdx == 0 ? Space::kShip : Space::kLocal;
		const AxisAngles a{ 25, -40, 110 };
		const auto frames = GimbalFrames(parent, orig, a, space);

		for (int k = 0; k < 3; ++k) {
			const Axis axis = static_cast<Axis>(k);
			AxisAngles b = a;
			b[axis] += 15;

			const Mat3 worldBefore = parent * ComposeLocal(orig, a, space);
			const Mat3 worldAfter = parent * ComposeLocal(orig, b, space);

			// Rodrigues rotation about frames[k].axis by +15 degrees.
			const Vec3  n = frames[k].axis;
			const float th = 15.0f * kDegToRad, c = std::cos(th), s = std::sin(th);
			Mat3        rot;
			const float nx = n.x, ny = n.y, nz = n.z;
			rot.m[0][0] = c + nx * nx * (1 - c);
			rot.m[0][1] = nx * ny * (1 - c) - nz * s;
			rot.m[0][2] = nx * nz * (1 - c) + ny * s;
			rot.m[1][0] = ny * nx * (1 - c) + nz * s;
			rot.m[1][1] = c + ny * ny * (1 - c);
			rot.m[1][2] = ny * nz * (1 - c) - nx * s;
			rot.m[2][0] = nz * nx * (1 - c) - ny * s;
			rot.m[2][1] = nz * ny * (1 - c) + nx * s;
			rot.m[2][2] = c + nz * nz * (1 - c);

			CHECK((rot * worldBefore).MaxAbsDiff(worldAfter) < 1e-4f);

			// Ring basis is right-handed and orthonormal.
			CHECK(Near(frames[k].u.Cross(frames[k].v), frames[k].axis, 1e-4f));
			CHECK(std::fabs(frames[k].u.Dot(frames[k].v)) < 1e-4f);
		}
	}
}

static void TestEuler()
{
	const Vec3 cases[]{ { 0.3f, -0.7f, 1.9f }, { -2.5f, 0.2f, -0.4f }, { 0.0f, 0.0f, 0.0f }, { 1.0f, 1.2f, -3.0f } };
	for (const auto& e : cases) {
		const Mat3 m = MatrixFromEulerXYZ(e);
		const Vec3 back = EulerXYZFromMatrix(m);
		CHECK(MatrixFromEulerXYZ(back).MaxAbsDiff(m) < 1e-4f);
		CHECK(Near(back, e, 1e-4f));
	}
	// Gimbal lock: the matrix must still round-trip even though the angles are not unique.
	for (const float y : { kPi * 0.5f, -kPi * 0.5f }) {
		const Mat3 m = MatrixFromEulerXYZ({ 0.4f, y, -0.9f });
		CHECK(MatrixFromEulerXYZ(EulerXYZFromMatrix(m)).MaxAbsDiff(m) < 1e-3f);
	}
}

// Reference angles <-> the engine's 3D rotation (convention measured in the ship builder log).
static void TestEngineAngles()
{
	// Logged: angle (1.5708, 0, 4.7124) gave local.rotate rows (0,0,-1), (-1,0,0), (0,1,0).
	Mat3 logged;
	const float rows[3][3]{ { 0, 0, -1 }, { -1, 0, 0 }, { 0, 1, 0 } };
	for (int i = 0; i < 3; ++i) {
		for (int j = 0; j < 3; ++j) {
			logged.m[i][j] = rows[i][j];
		}
	}
	CHECK(EngineMatrixFromAngle({ 1.5708f, 0.0f, 4.7124f }).MaxAbsDiff(logged) < 1e-3f);

	const Vec3 cases[]{ { 0.3f, -0.7f, 1.9f }, { -2.5f, 0.2f, -0.4f }, { 0.0f, 0.785398f, 0.0f }, { 3.14159f, 0.0f, -3.14159f } };
	for (const auto& a : cases) {
		const Mat3 m = EngineMatrixFromAngle(a);
		CHECK(EngineMatrixFromAngle(AngleFromEngineMatrix(m)).MaxAbsDiff(m) < 1e-4f);
	}
	// Pieces pitched just short of 90 deg (Antares Supra places hundreds at 89.75 deg), turned by the
	// mod: the angle written to the reference must give back the same rotation to well within the
	// "still turned" tolerance (2e-3). The old asin-threshold decomposition lost up to 4.4e-3 here.
	{
		float worst = 0.0f;
		const Vec3 pieces[]{ { -0.27975f, -1.56636f, 0.0f }, { 1.2f, 1.5700f, -0.3f }, { 0.0f, -1.5703f, 2.0f },
			{ 3.14159f, 1.56636f, 4.71239f }, { 0.4f, kPi * 0.5f, -0.9f } };
		for (const auto& p : pieces) {
			for (int yaw = -180; yaw < 180; yaw += 5) {
				for (const AxisAngles t : { AxisAngles{ 0, 0, yaw }, AxisAngles{ yaw / 2, 0, 0 }, AxisAngles{ 0, yaw / 2, 0 } }) {
					const Mat3 m = ComposeLocal(EngineMatrixFromAngle(p), t, Space::kShip);
					worst = std::max(worst, EngineMatrixFromAngle(AngleFromEngineMatrix(m)).MaxAbsDiff(m));
				}
			}
		}
		CHECK(worst < 1e-4f);
	}
	// A 45 deg ship-space turn about Z on an unrotated part is angle (0, 0, 45 deg).
	const Mat3 turned = ComposeLocal(Mat3::Identity(), { 0, 0, 45 }, Space::kShip);
	const Vec3 a = AngleFromEngineMatrix(turned);
	CHECK(Near(a, { 0.0f, 0.0f, 45.0f * kDegToRad }, 1e-4f));
	// Composing on top of an existing angle keeps the engine convention consistent.
	const Vec3 start{ 0.0f, 0.785398f, 0.0f };
	const Mat3 m1 = ComposeLocal(EngineMatrixFromAngle(start), { 90, 0, 0 }, Space::kLocal);
	CHECK(EngineMatrixFromAngle(AngleFromEngineMatrix(m1)).MaxAbsDiff(m1) < 1e-4f);
	CHECK(m1.MaxAbsDiff(EngineMatrixFromAngle(start) * Mat3::RotX(kPi * 0.5f)) < 1e-4f);

	// A module rotated by panel angles (ship axes) leaves its origin marker at angle
	// AngleFromEngineMatrix(OffsetMatrix(angles)); reading that back must give the same angles.
	for (const AxisAngles in : { AxisAngles{ 30, 45, -60 }, AxisAngles{ 0, 0, 45 }, AxisAngles{ -10, 0, 0 }, AxisAngles{ 0, 135, 0 },
			 AxisAngles{ 90, 0, 90 } }) {
		const Vec3 marker = AngleFromEngineMatrix(ComposeLocal(Mat3::Identity(), in, Space::kShip));
		const Mat3 back = EngineMatrixFromAngle(marker);
		const Vec3 deg = AngleFromEngineMatrix(back) * kRadToDeg;
		const AxisAngles out{ static_cast<int>(std::lround(deg.x)), static_cast<int>(std::lround(deg.y)), static_cast<int>(std::lround(deg.z)) };
		CHECK(OffsetMatrix(out).MaxAbsDiff(OffsetMatrix(in)) < 1e-3f);
	}
}

// Simple pinhole camera looking down +Y from the origin, +Z up, +X right, with 16:9 aspect correction
// so circles facing the camera project as circles on a 1920x1080 display.
static CameraSnapshot TestCamera(float a_focal = 1.0f)
{
	CameraSnapshot c;
	c.valid = true;
	const float aspect = 1920.0f / 1080.0f;
	// clip.x = f * x, clip.y = f * aspect * z, w = y
	float m[4][4]{ { a_focal, 0, 0, 0 }, { 0, 0, a_focal * aspect, 0 }, { 0, 0, 0, 0 }, { 0, 1, 0, 0 } };
	for (int i = 0; i < 4; ++i) {
		for (int j = 0; j < 4; ++j) {
			c.worldToCam[i][j] = m[i][j];
		}
	}
	return c;
}

static void TestProjection()
{
	const auto cam = TestCamera();
	const Vec2 disp{ 1920, 1080 };

	auto p = Project(cam, { 0, 10, 0 }, disp);
	CHECK(p.visible);
	CHECK_NEAR(p.px.x, 960.0f, 1e-3f);
	CHECK_NEAR(p.px.y, 540.0f, 1e-3f);
	CHECK_NEAR(p.depth, 10.0f, 1e-5f);

	p = Project(cam, { 5, 10, 0 }, disp);  // x/w = 0.5 -> 3/4 across
	CHECK_NEAR(p.px.x, 1440.0f, 1e-2f);
	CHECK_NEAR(p.px.y, 540.0f, 1e-2f);
	p = Project(cam, { 0, 10, 1 }, disp);  // z up -> above centre by 0.1 * aspect * 540 = 96 px
	CHECK_NEAR(p.px.y, 540.0f - 96.0f, 1e-2f);

	p = Project(cam, { 0, -10, 0 }, disp);  // behind the camera
	CHECK(!p.visible);

	CameraSnapshot bad;
	CHECK(!Project(bad, { 0, 10, 0 }, disp).visible);
}

static void TestGizmo()
{
	const auto cam = TestCamera();
	GizmoInput in;
	in.center = { 0, 10, 0 };
	in.radius = 2.0f;
	in.camera = cam;
	in.display = { 1920, 1080 };
	in.frames = GimbalFrames(Mat3::Identity(), Mat3::Identity(), {}, Space::kShip);

	const auto geo = BuildGizmo(in, 96);
	CHECK(geo.valid);
	CHECK_NEAR(geo.centerPx.x, 960.0f, 1e-2f);

	// The Y ring (axis = world Y = view direction) faces the camera: a full circle of
	// radius 0.2 * 960 = 192 px around the centre.
	{
		const auto& ring = geo.rings[1];
		for (const auto& px : ring.px) {
			CHECK_NEAR((px - geo.centerPx).Length(), 192.0f, 0.5f);
		}
	}

	// A cursor on the Y ring, at the right-hand side of the screen circle, picks Y.
	const Vec2 onY{ 960.0f + 192.0f, 540.0f };
	const auto hit = HitTestRings(geo, onY, 8.0f);
	CHECK(hit.axis == 1 || hit.axis == 2);  // Z ring is edge-on and passes through this point too

	// Far from every ring: no hit.
	CHECK(HitTestRings(geo, { 100.0f, 100.0f }, 8.0f).axis == -1);

	// Near the top of the screen circle only the Y ring and the X ring pass; the X ring is edge-on
	// (vertical line), so a point up-and-right of centre on the circle belongs to Y alone.
	const float d = 192.0f / std::sqrt(2.0f);
	const auto  hitY = HitTestRings(geo, { 960.0f + d, 540.0f - d }, 6.0f);
	CHECK(hitY.axis == 1);
}

static void TestDrag()
{
	RingDrag drag;
	CHECK(!drag.Active());
	drag.Begin(2, { 100, 100 }, { 1, 0 }, 100.0f, 10);
	CHECK(drag.Active());
	CHECK(drag.ActiveAxis() == 2);

	// 100 px along the tangent at radius 100 = 1 rad = 57.3 deg -> 10 + 57.3 = 67.3 -> 65 (5-step)
	CHECK(drag.Update({ 200, 100 }, 5) == 65);
	// Movement across the tangent does nothing.
	CHECK(drag.Update({ 100, 300 }, 5) == 10);
	// Backwards.
	CHECK(drag.Update({ 0, 100 }, 5) == -45);
	// Small radius is clamped to 40 px of leverage.
	drag.Begin(0, { 0, 0 }, { 0, 1 }, 5.0f, 0);
	CHECK(drag.Update({ 0, 40 }, 1) == 57);
	drag.End();
	CHECK(!drag.Active());
}

static void TestPanel()
{
	const auto l = LayoutPanel({ 0.75f, 0.6f }, { 1920, 1080 }, 1.0f);
	CHECK(l.frame.x >= 0 && l.frame.x + l.frame.w <= 1920.0f);
	CHECK(l.frame.y >= 0 && l.frame.y + l.frame.h <= 1080.0f);

	CHECK(HitPanel(l, l.inc[0].Center()) == PanelAction::kIncX);
	CHECK(HitPanel(l, l.dec[2].Center()) == PanelAction::kDecZ);
	CHECK(HitPanel(l, l.reset.Center()) == PanelAction::kReset);
	CHECK(HitPanel(l, l.step.Center()) == PanelAction::kCycleStep);
	CHECK(HitPanel(l, l.space.Center()) == PanelAction::kToggleSpace);
	CHECK(HitPanel(l, l.value[1].Center()) == PanelAction::kEditY);
	CHECK(HitPanel(l, l.copy.Center()) == PanelAction::kCopy);
	CHECK(HitPanel(l, l.paste.Center()) == PanelAction::kPaste);
	// the bottom row sits inside the window, below the pivot node row
	CHECK(l.paste.x + l.paste.w <= l.frame.x + l.frame.w + 0.01f && l.copy.y + l.copy.h <= l.frame.y + l.frame.h + 0.01f);
	CHECK(l.copy.y >= l.nodeValue.y + l.nodeValue.h);
	CHECK(HitPanel(l, { 5, 5 }) == PanelAction::kNone);

	// all windows (with the experimental window and its node rows) shrink to fit one column, docked or not
	for (const Vec2 disp : { Vec2{ 1920.0f, 1080.0f }, Vec2{ 2560.0f, 1440.0f }, Vec2{ 1280.0f, 720.0f } }) {
		for (const float ui : { 1.0f, 1.5f, 2.0f }) {
			for (const bool dock : { false, true }) {
				const ControlsLayout cl = LayoutControls({ 0.8f, 0.2f }, disp, ui, false, dock, true, true);
				CHECK_NEAR(cl.node.frame.x, cl.axis.frame.x, 0.01f);
				CHECK_NEAR(cl.position.frame.x, cl.axis.frame.x, 0.01f);
				CHECK_NEAR(cl.size.frame.x, cl.axis.frame.x, 0.01f);
				CHECK(cl.size.frame.y >= cl.position.frame.y + cl.position.frame.h);
				CHECK(cl.node.frame.y >= cl.size.frame.y + cl.size.frame.h);
				CHECK(cl.node.frame.y + cl.node.frame.h <= disp.y + 0.01f);
				CHECK(cl.node.anyNode.w > 0.0f && cl.node.anyNode.y + cl.node.anyNode.h <= cl.node.frame.y + cl.node.frame.h + 0.01f);
			}
		}
	}

	// the scale window: steps on the grid, within the limits; the hits
	CHECK_NEAR(StepScale(1.0f, 0.05f, 1), 1.05f, 1e-4f);
	CHECK_NEAR(StepScale(1.03f, 0.05f, 1), 1.1f, 1e-4f);
	CHECK_NEAR(StepScale(0.26f, 0.05f, -1), kMinPartScale, 1e-4f);
	CHECK_NEAR(StepScale(3.9f, 0.25f, 1), kMaxPartScale, 1e-4f);
	CHECK_NEAR(NextScaleStep(0.01f), 0.05f, 1e-6f);
	CHECK_NEAR(NextScaleStep(0.05f), 0.25f, 1e-6f);
	CHECK_NEAR(NextScaleStep(0.25f), 0.01f, 1e-6f);
	{
		const ControlsLayout cl = LayoutControls({ 0.8f, 0.2f }, { 1920.0f, 1080.0f }, 1.0f, false);
		CHECK(HitScale(cl.size, cl.size.dec.Center()) == ScaleAction::kDec);
		CHECK(HitScale(cl.size, cl.size.inc.Center()) == ScaleAction::kInc);
		CHECK(HitScale(cl.size, cl.size.reset.Center()) == ScaleAction::kReset);
		CHECK(HitScale(cl.size, cl.size.step.Center()) == ScaleAction::kStep);
		CHECK(HitScale(cl.size, cl.size.value.Center()) == ScaleAction::kBackground);
		CHECK(HitScale(cl.size, { 1.0f, 1.0f }) == ScaleAction::kNone);
	}

	// axis locks: the padlock sits at the end of each row, inside the window, and is hit before the arrows
	{
		const ControlsLayout cl = LayoutControls({ 1500.0f, 300.0f }, { 1920.0f, 1080.0f }, 1.0f, false);
		for (int i = 0; i < 3; ++i) {
			const auto& lk = cl.axis.lock[static_cast<std::size_t>(i)];
			CHECK(lk.w > 0.0f && lk.x >= cl.axis.inc[static_cast<std::size_t>(i)].x + cl.axis.inc[static_cast<std::size_t>(i)].w);
			CHECK(lk.x + lk.w <= cl.axis.frame.x + cl.axis.frame.w + 0.01f);
			CHECK(cl.axis.value[static_cast<std::size_t>(i)].w > 40.0f);
			const auto& pl = cl.position.lock[static_cast<std::size_t>(i)];
			CHECK(pl.x + pl.w <= cl.position.frame.x + cl.position.frame.w + 0.01f);
		}
		CHECK(HitPanel(cl.axis, cl.axis.lock[1].Center()) == PanelAction::kLockY);
		CHECK(HitPosition(cl.position, cl.position.lock[2].Center()) == AdvancedAction::kLockShiftZ);
		CHECK(HitPosition(cl.position, cl.position.inc[2].Center()) == AdvancedAction::kShiftIncZ);

		PanelState before;
		before.angles = { 10, 20, 30 };
		PanelState after = before;
		after.angles = { 0, 0, 0 };
		after.space = Space::kLocal;
		const PanelState kept = KeepLocked(before, after, { false, true, false });
		CHECK(kept.angles.x == 0 && kept.angles.y == 20 && kept.angles.z == 0 && kept.space == Space::kLocal);
		const Vec3 shift = KeepLockedShift({ 1.0f, 2.0f, 3.0f }, { 0.0f, 0.0f, 0.0f }, { true, false, true });
		CHECK(Near(shift, { 1.0f, 0.0f, 3.0f }, 1e-6f));
		AxisLocks locks;
		locks.turn = { true, false, true };
		locks.shift = { false, true, false };
		CHECK(locks.Bits() == 0b010101);
		const AxisLocks back = AxisLocks::FromBits(locks.Bits());
		CHECK(back.turn == locks.turn && back.shift == locks.shift);
	}

	// typed angles
	CHECK(ParseTypedAngle("37") == 37);
	CHECK(ParseTypedAngle("-120") == -120);
	CHECK(ParseTypedAngle("270") == -90);
	CHECK(ParseTypedAngle("180") == 180);
	CHECK(!ParseTypedAngle(""));
	CHECK(!ParseTypedAngle("-"));
	CHECK(!ParseTypedAngle("4a"));
	{
		PanelState t;
		t.step = 5;
		ApplyTypedAngle(t, Axis::kY, 37);
		CHECK(t.angles.y == 37 && t.step == 1);
		PanelState u;
		u.step = 15;
		ApplyTypedAngle(u, Axis::kZ, 45);
		CHECK(u.angles.z == 45 && u.step == 15);
		PanelState r;
		r.restricted = true;
		ApplyTypedAngle(r, Axis::kX, 100);
		CHECK(r.angles.x == 90);
	}
	// Anchors off-screen are clamped.
	const auto clamped = LayoutPanel({ 1.5f, 1.5f }, { 1280, 720 }, 1.0f);
	CHECK(clamped.frame.x + clamped.frame.w <= 1280.0f + 0.01f);
	CHECK(clamped.frame.y + clamped.frame.h <= 720.0f + 0.01f);

	PanelState s;
	CHECK(ApplyPanelAction(s, PanelAction::kIncY));
	CHECK(s.angles.y == 5);
	CHECK(ApplyPanelAction(s, PanelAction::kDecZ));
	CHECK(s.angles.z == -5);
	CHECK(!ApplyPanelAction(s, PanelAction::kCycleStep));
	CHECK(s.step == 15);
	CHECK(ApplyPanelAction(s, PanelAction::kIncX));
	CHECK(s.angles.x == 15);
	CHECK(ApplyPanelAction(s, PanelAction::kToggleSpace));
	CHECK(s.space == Space::kLocal);
	CHECK(ApplyPanelAction(s, PanelAction::kReset));
	CHECK(s.angles.IsZero());
	CHECK(!ApplyPanelAction(s, PanelAction::kReset));

	s.restricted = true;
	CHECK(ApplyPanelAction(s, PanelAction::kIncZ));
	CHECK(s.angles.z == 90);
	CHECK(EffectiveStep(s) == 90);
}

// Node facings from their snap template records, as measured on the builder's own parts.
static void TestNodeFacing()
{
	CHECK(Near(geom::RecordFacing({ 0, 0, 0 }), { 0, 1, 0 }));
	CHECK(Near(geom::RecordFacing({ 0, 0, 90 }), { 1, 0, 0 }));
	CHECK(Near(geom::RecordFacing({ 0, 0, -90 }), { -1, 0, 0 }));
	CHECK(Near(geom::RecordFacing({ 0, 0, 180 }), { 0, -1, 0 }));
	CHECK(Near(geom::RecordFacing({ 270, 0, 0 }), { 0, 0, 1 }));
	CHECK(Near(geom::RecordFacing({ 90, 0, 180 }), { 0, 0, -1 }));  // the bottom node seen in the logs
	// a record that reads "up" on a node below the middle faces down
	CHECK(Near(geom::OrientFacing({ 0, 0, 1 }, { 0, 0, -2 }), { 0, 0, -1 }));
	CHECK(Near(geom::OrientFacing({ 0, 0, 1 }, { 0, 0, 2 }), { 0, 0, 1 }));
	CHECK(Near(geom::OrientFacing({ 1, 0, 0 }, { 0, 0, -2 }), { 1, 0, 0 }));  // off-axis position: kept
	CHECK(Near(geom::AxisFromMiddle({ 0.1f, -3, 0.2f }), { 0, -1, 0 }));
	CHECK(Near(geom::AxisFromMiddle({ 0.1f, 0.1f, 0.1f }), {}));
}

// A one-piece part with the six nodes of a 4 m block, placed with a given angle (degrees).
static model::Part Block(Vec3 a_angleDeg, Vec3 a_at = {})
{
	model::Part part;
	part.rootFormID = 1;
	part.pose = geom::RefPose(a_at, a_angleDeg * kDegToRad);
	model::Piece piece;
	piece.formID = 1;
	piece.primary = true;
	piece.angle = a_angleDeg * kDegToRad;
	piece.pose = part.pose;
	const struct
	{
		Vec3 at, rot;
	} recs[] = { { { 0, 2, 0 }, { 0, 0, 0 } }, { { 0, -2, 0 }, { 0, 0, 180 } }, { { 2, 0, 0 }, { 0, 0, 90 } },
		{ { -2, 0, 0 }, { 0, 0, -90 } }, { { 0, 0, 2 }, { 270, 0, 0 } }, { { 0, 0, -2 }, { 270, 0, 0 } } };  // bottom reads "up"
	std::uint32_t id = 10;
	for (const auto& r : recs) {
		model::Node n;
		n.id = id++;
		n.active = true;
		n.local = r.at;
		n.recordRot = r.rot;
		piece.nodes.push_back(n);
	}
	part.pieces.push_back(piece);
	model::Derive(part);
	return part;
}

static void TestModel()
{
	// straight: every node faces away from the middle along its own axis
	{
		const auto part = Block({ 0, 0, 0 }, { 10, 0, 0 });
		const auto& n = part.pieces[0].nodes;
		CHECK(Near(n[0].worldFacing, { 0, 1, 0 }));
		CHECK(Near(n[5].worldFacing, { 0, 0, -1 }));  // oriented: the record said up
		CHECK(Near(n[2].world, { 12, 0, 0 }));
		CHECK(Near(part.pieces[0].local, {}));
	}
	// an X angle of +90 (engine convention: clockwise, nose down): the fore node faces down, the top
	// node fore
	{
		const auto  part = Block({ 90, 0, 0 });
		const auto& n = part.pieces[0].nodes;
		CHECK(Near(n[0].world, { 0, 0, -2 }));
		CHECK(Near(n[0].worldFacing, { 0, 0, -1 }));
		CHECK(Near(n[4].worldFacing, { 0, 1, 0 }));
	}
	// +30 on X: the fore node goes down 2 m (the antenna case), not up
	{
		const auto  part = Block({ 30, 0, 0 });
		const auto& fore = part.pieces[0].nodes[0];
		CHECK(fore.world.z < -0.99f);
		CHECK(fore.worldFacing.z < -0.49f);
	}
	// turned -90 about Y (the hull case): side nodes stay sideways, top and bottom become sides
	{
		const auto  part = Block({ 0, -90, 0 });
		const auto& n = part.pieces[0].nodes;
		CHECK(Near(n[0].worldFacing, { 0, 1, 0 }));
		CHECK(std::fabs(n[2].worldFacing.z) > 0.99f);  // the stbd node now faces up or down
		CHECK(std::fabs(n[4].worldFacing.x) > 0.99f);  // the top node now faces a side
		CHECK(geom::AngleDeg(n[2].worldFacing, n[3].worldFacing) > 179.0f);
	}
	// turned 30 about Z (the cowl): the stbd node swings off the axis, and a straight partner meets it
	// only when it faces the same 30 degrees
	{
		const auto  part = Block({ 0, 0, 30 });
		const auto& stbd = part.pieces[0].nodes[2];
		const float c = std::cos(30 * kDegToRad), s = std::sin(30 * kDegToRad);
		CHECK(Near(stbd.world, { 2 * c, -2 * s, 0 }));
		CHECK(Near(stbd.worldFacing, { c, -s, 0 }));
		CHECK(geom::CanMeet(stbd.world, stbd.worldFacing, stbd.world + Vec3{ 0.1f, 0, 0 }, { -c, s, 0 }, 0.5f, 5.0f));
		CHECK(!geom::CanMeet(stbd.world, stbd.worldFacing, stbd.world, { -1, 0, 0 }, 0.5f, 5.0f));
		CHECK(!geom::CanMeet(stbd.world, stbd.worldFacing, stbd.world + Vec3{ 2, 0, 0 }, { -c, s, 0 }, 0.5f, 5.0f));
	}
	// a shifted model's nodes stay where they were
	{
		auto part = Block({ 0, 0, 30 });
		part.shift = { 1, 0, 0 };
		part.pieces[0].pose.t = part.pieces[0].pose.t + part.shift;
		model::Derive(part);
		CHECK(Near(part.pieces[0].nodes[0].world, Block({ 0, 0, 30 }).pieces[0].nodes[0].world));
	}
	// several pieces: places in the part's frame
	{
		auto part = Block({ 0, 0, 90 }, { 5, 5, 0 });
		auto extra = part.pieces[0];
		extra.formID = 2;
		extra.primary = false;
		extra.pose.t = part.pose({ 0, 3, 0 });
		part.pieces.push_back(extra);
		model::Derive(part);
		CHECK(Near(part.pieces[1].local, { 0, 3, 0 }));
	}
}

// The snap code places nodes as sum local[i] * row[i] of the engine matrix: the engine matrix's rows
// are the drawn rotation's columns, so it puts nodes where they are drawn.
static void TestSnapCodePlacement()
{
	const auto rows = [](const Mat3& a_m, bool a_columns) {
		std::array<float, 16> r{};
		for (int i = 0; i < 3; ++i) {
			const Vec3 v = a_columns ? a_m.Column(i) : Vec3{ a_m.m[i][0], a_m.m[i][1], a_m.m[i][2] };
			r[i * 4 + 0] = v.x, r[i * 4 + 1] = v.y, r[i * 4 + 2] = v.z;
		}
		return r;
	};
	const Vec3 local{ 2, 1, 0.5f };
	const Vec3 at{ 3, -4, 1 };
	for (const Vec3 deg : { Vec3{ 0, 0, 30 }, Vec3{ 90, 0, 0 }, Vec3{ 0, -90, 0 }, Vec3{ 15, 25, 35 } }) {
		const auto pose = geom::RefPose(at, deg * kDegToRad);
		CHECK(Near(geom::SnapCodePlace(rows(EngineMatrixFromAngle(deg * kDegToRad), false).data(), at, local), pose(local)));
		CHECK(Near(geom::SnapCodePlace(rows(pose.r, true).data(), at, local), pose(local)));
		CHECK(!Near(geom::SnapCodePlace(rows(pose.r, false).data(), at, local), pose(local), 0.01f));
	}
	const auto yaw = geom::RefPose(at, Vec3{ 0, 0, 180 } * kDegToRad);
	CHECK(Near(geom::SnapCodePlace(rows(yaw.r, false).data(), at, local), yaw(local)));
	// rotation differences and inverse poses
	CHECK_NEAR(geom::RotationDiffDeg(Mat3::RotZ(0.5f), Mat3::RotZ(0.5f + 30 * kDegToRad)), 30.0f, 0.01f);
	const auto p = geom::RefPose(at, Vec3{ 15, 25, 35 } * kDegToRad);
	CHECK(Near((p.Inverse() * p)(local), local));
}

// The builder writes its own placement over turned parts while something is dragged: the turn put back
// on what it wrote gives the turned placement, moved with the drag.
static void TestReapplyTurn()
{
	const geom::Pose held = geom::RefPose({ 2, 3, 1 }, {});
	const Mat3       turn = Mat3::RotX(30 * kDegToRad);
	const Vec3       hinge{ 2, 1, 1 };
	const geom::Pose turned{ turn * held.r, hinge + turn * (held.t - hinge) };
	// reset in place: exactly the turned placement
	auto live = geom::ReapplyTurn(turned, held, held);
	CHECK(live.r.MaxAbsDiff(turned.r) < 1e-5f);
	CHECK(Near(live.t, turned.t));
	// reset and dragged 5 m: the turned placement, 5 m on
	live = geom::ReapplyTurn(turned, held, { held.r, held.t + Vec3{ 5, 0, 0 } });
	CHECK(live.r.MaxAbsDiff(turned.r) < 1e-5f);
	CHECK(Near(live.t, turned.t + Vec3{ 5, 0, 0 }));
	// a node on it lands where it is drawn
	const Vec3 node{ 0, 2, 0 };
	CHECK(Near(live(node), turned(node) + Vec3{ 5, 0, 0 }));
	// a builder that holds the part yawed 180 degrees
	const geom::Pose held2 = geom::RefPose({ 0, 0, 0 }, Vec3{ 0, 0, 180 } * kDegToRad);
	const geom::Pose turned2{ turn * held2.r, held2.t };
	live = geom::ReapplyTurn(turned2, held2, held2);
	CHECK(live.r.MaxAbsDiff(turned2.r) < 1e-5f);
	// the builder turns the whole selection 90 degrees about its middle (a group being joined to
	// another): the turned part turns and moves with the group, keeping its own turn within it
	{
		const Mat3       yaw = Mat3::RotZ(90 * kDegToRad);
		const Vec3       middle{ 10, -4, 2 };
		const geom::Pose nowHeld{ yaw * held.r, middle + yaw * (held.t - middle) };
		const geom::Pose expect{ yaw * turned.r, middle + yaw * (turned.t - middle) };
		live = geom::ReapplyTurn(turned, held, nowHeld);
		CHECK(live.r.MaxAbsDiff(expect.r) < 1e-5f);
		CHECK(Near(live.t, expect.t));
		CHECK(Near(live(node), expect(node)));
		// and 5 degrees (an off-angle group)
		const Mat3       yaw5 = Mat3::RotZ(5 * kDegToRad);
		const geom::Pose nowHeld5{ yaw5 * held.r, middle + yaw5 * (held.t - middle) + Vec3{ 1, 2, 0 } };
		const geom::Pose expect5{ yaw5 * turned.r, middle + yaw5 * (turned.t - middle) + Vec3{ 1, 2, 0 } };
		live = geom::ReapplyTurn(turned, held, nowHeld5);
		CHECK(live.r.MaxAbsDiff(expect5.r) < 1e-5f);
		CHECK(Near(live(node), expect5(node)));
	}
}

int main()
{
	TestDegrees();
	TestNudgeQuantize();
	TestRotationMatrices();
	TestEuler();
	TestEngineAngles();
	TestGimbalConsistency();
	TestProjection();
	TestGizmo();
	TestDrag();
	TestPanel();
	TestNodeFacing();
	TestModel();
	TestSnapCodePlacement();
	TestReapplyTurn();
	std::printf("%d checks, %d failures\n", g_checks, g_failures);
	return g_failures == 0 ? 0 : 1;
}
