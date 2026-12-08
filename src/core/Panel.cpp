// Panel.cpp -- where every control of the overlay's windows goes, and what a click on it does (see
// Panel.h). Sizes are designed at 1080p and scale with the display height and the user's UI scale.
// No game code here: the unit tests run it on any machine.
#include "core/Panel.h"

#include <utility>
#include <vector>

#include <algorithm>

namespace sac
{
	namespace
	{
		// Metrics at 1080p; everything scales with display height and the user scale.
		struct Metrics
		{
			float s, pad, rowH, gap, labelW, arrowW, valueW, innerW, width, title1, title2, spacing;
		};

		// The window metrics for a display size and UI scale.
		Metrics MetricsFor(Vec2 a_display, float a_uiScale)
		{
			Metrics m{};
			m.s = std::clamp(a_uiScale, 0.5f, 3.0f) * std::max(a_display.y, 480.0f) / 1080.0f;
			m.pad = 12.0f * m.s;
			m.rowH = 32.0f * m.s;
			m.gap = 5.0f * m.s;
			m.labelW = 26.0f * m.s;
			m.arrowW = 34.0f * m.s;
			m.valueW = 112.0f * m.s;
			m.innerW = m.labelW + m.gap + m.arrowW + m.gap + m.valueW + m.gap + m.arrowW;
			m.width = m.innerW + m.pad * 2.0f;
			m.title1 = 20.0f * m.s;  // heading only
			m.title2 = 36.0f * m.s;  // heading and a second line
			m.spacing = 8.0f * m.s;
			return m;
		}

		float AxisHeight(const Metrics& m) { return m.pad + m.title2 + m.gap * 2.0f + (m.rowH + m.gap) * 7.0f - m.gap + m.pad; }
		float PositionHeight(const Metrics& m) { return m.pad + m.title1 + m.gap * 2.0f + (m.rowH + m.gap) * 4.0f - m.gap + m.pad; }
		float ScaleHeight(const Metrics& m) { return m.pad + m.title1 + m.gap * 2.0f + (m.rowH + m.gap) * 2.0f - m.gap + m.pad; }
		float ExperimentalHeight(const Metrics& m) { return m.pad + m.title2 + m.gap * 2.0f + (m.rowH + m.gap) * 3.0f - m.gap + m.pad; }
		// node rows, then three sections (a divider and heading each): the parts list, the R / F step,
		// the attachment rules
		float NodeSection(const Metrics& m) { return m.gap * 2.0f + m.title1; }
		// with the node rotation rows (node, X / Y / Z, reset), or without them (a heading only)
		float NodeHeight(const Metrics& m, bool a_rotation = true)
		{
			return m.pad + (a_rotation ? m.title2 : m.title1) + m.gap * 2.0f + (m.rowH + m.gap) * (a_rotation ? 8.0f : 3.0f) - m.gap + m.pad +
			       NodeSection(m) * 3.0f;
		}

		// The X / Y / Z rows: label, <, value, > (and, with a_lock, a padlock at the end; the value box
		// gives up the room for it).
		template <std::size_t N>
		float AxisRows(const Metrics& m, float a_x, float a_y, std::array<Rect, N>& a_label, std::array<Rect, N>& a_dec, std::array<Rect, N>& a_value,
			std::array<Rect, N>& a_inc, float a_labelW, std::array<Rect, N>* a_lock = nullptr)
		{
			const float lockW = a_lock ? m.arrowW : 0.0f;
			const float valueW = m.innerW - a_labelW - m.arrowW * 2.0f - m.gap * 3.0f - (a_lock ? lockW + m.gap : 0.0f);
			for (std::size_t i = 0; i < N; ++i) {
				float cx = a_x + m.pad;
				a_label[i] = { cx, a_y, a_labelW, m.rowH };
				cx += a_labelW + m.gap;
				a_dec[i] = { cx, a_y, m.arrowW, m.rowH };
				cx += m.arrowW + m.gap;
				a_value[i] = { cx, a_y, valueW, m.rowH };
				cx += valueW + m.gap;
				a_inc[i] = { cx, a_y, m.arrowW, m.rowH };
				cx += m.arrowW + m.gap;
				if (a_lock) {
					(*a_lock)[i] = { cx, a_y, lockW, m.rowH };
				}
				a_y += m.rowH + m.gap;
			}
			return a_y;
		}

		// The axis window (X / Y / Z rows, Reset, Step, Space, pivot) with its top-left corner at (x, y).
		PanelLayout AxisAt(const Metrics& m, float x, float y)
		{
			PanelLayout l;
			l.scale = m.s;
			l.frame = { x, y, m.width, AxisHeight(m) };
			l.title = { x + m.pad, y + m.pad, m.innerW, m.title2 };
			const float expW = 40.0f * m.s, expH = 17.0f * m.s, nodesW = 52.0f * m.s;
			l.experimental = { x + m.width - m.pad - expW, y + m.pad, expW, expH };
			(void)nodesW;
			l.nodes = {};  // retired: the node controls are the experimental window now
			float rowY = AxisRows(m, x, l.title.y + m.title2 + m.gap * 2.0f, l.label, l.dec, l.value, l.inc, m.labelW, &l.lock);
			const float third = (m.innerW - m.gap * 2.0f) / 3.0f;
			l.reset = { x + m.pad, rowY, third, m.rowH };
			l.step = { x + m.pad + third + m.gap, rowY, third, m.rowH };
			l.space = { x + m.pad + (third + m.gap) * 2.0f, rowY, third, m.rowH };
			rowY += m.rowH + m.gap;
			l.pivot = { x + m.pad, rowY, m.innerW - third - m.gap, m.rowH };
			l.pivotMarker = { x + m.pad + m.innerW - third, rowY, third, m.rowH };
			rowY += m.rowH + m.gap;
			l.nodePrev = { x + m.pad, rowY, m.arrowW, m.rowH };
			l.nodeValue = { x + m.pad + m.arrowW + m.gap, rowY, m.innerW - (m.arrowW + m.gap) * 2.0f, m.rowH };
			l.nodeNext = { x + m.pad + m.innerW - m.arrowW, rowY, m.arrowW, m.rowH };
			rowY += m.rowH + m.gap;
			const float half = (m.innerW - m.gap) / 2.0f;
			l.copy = { x + m.pad, rowY, half, m.rowH };
			l.paste = { x + m.pad + half + m.gap, rowY, half, m.rowH };
			return l;
		}

		// The position window (shift X / Y / Z, shift step) at (x, y).
		PositionLayout PositionAt(const Metrics& m, float x, float y)
		{
			PositionLayout l;
			l.scale = m.s;
			l.frame = { x, y, m.width, PositionHeight(m) };
			l.title = { x + m.pad, y + m.pad, m.innerW, m.title1 };
			const float rowY = AxisRows(m, x, l.title.y + m.title1 + m.gap * 2.0f, l.label, l.dec, l.value, l.inc, m.labelW, &l.lock);
			const float third = (m.innerW - m.gap * 2.0f) / 3.0f;
			l.reset = { x + m.pad, rowY, third, m.rowH };
			l.step = { x + m.pad + third + m.gap, rowY, third, m.rowH };
			l.arrows = { x + m.pad + (third + m.gap) * 2.0f, rowY, third, m.rowH };
			return l;
		}

		// The scale window (one value row, then Reset and Step) at (x, y).
		ScaleLayout ScaleAt(const Metrics& m, float x, float y)
		{
			ScaleLayout l;
			l.scale = m.s;
			l.frame = { x, y, m.width, ScaleHeight(m) };
			l.title = { x + m.pad, y + m.pad, m.innerW, m.title1 };
			std::array<Rect, 1> label, dec, value, inc;
			const float rowY = AxisRows(m, x, l.title.y + m.title1 + m.gap * 2.0f, label, dec, value, inc, m.labelW);
			l.label = label[0], l.dec = dec[0], l.value = value[0], l.inc = inc[0];
			const float half = (m.innerW - m.gap) / 2.0f;
			l.reset = { x + m.pad, rowY, half, m.rowH };
			l.step = { x + m.pad + half + m.gap, rowY, half, m.rowH };
			return l;
		}

		// The experimental window: right-click list toggle, deck step control, and (a_rotation) the node rows.
		NodeLayout NodeAt(const Metrics& m, float x, float y, bool a_rotation)
		{
			NodeLayout l;
			l.scale = m.s;
			l.rotation = a_rotation;
			l.frame = { x, y, m.width, NodeHeight(m, a_rotation) };
			const float titleH = a_rotation ? m.title2 : m.title1;
			l.title = { x + m.pad, y + m.pad, m.innerW, titleH };
			float       rowY = l.title.y + titleH + m.gap * 2.0f;
			const float third = (m.innerW - m.gap * 2.0f) / 3.0f;
			if (a_rotation) {
				l.prev = { x + m.pad, rowY, m.arrowW, m.rowH };
				l.value = { x + m.pad + m.arrowW + m.gap, rowY, m.innerW - (m.arrowW + m.gap) * 2.0f, m.rowH };
				l.next = { x + m.pad + m.innerW - m.arrowW, rowY, m.arrowW, m.rowH };
				rowY = AxisRows(m, x, rowY + m.rowH + m.gap, l.label, l.dec, l.angle, l.inc, m.labelW);
				l.reset = { x + m.pad, rowY, third, m.rowH };
				l.step = { x + m.pad + third + m.gap, rowY, third, m.rowH };
				l.arrows = { x + m.pad + (third + m.gap) * 2.0f, rowY, third, m.rowH };
				rowY += m.rowH + m.gap;
			}  // else the node rows stay empty (zero-size: never hit)
			l.pickHeading = { x + m.pad, rowY + m.gap, m.innerW, m.title1 };
			rowY += NodeSection(m);
			l.pickList = { x + m.pad, rowY, m.innerW, m.rowH };
			rowY += m.rowH + m.gap;
			l.floorHeading = { x + m.pad, rowY + m.gap, m.innerW, m.title1 };
			rowY += NodeSection(m);
			{
				const float fy = rowY;
				const float resetW = third;
				const float valueW = m.innerW - resetW - m.arrowW * 2.0f - m.gap * 3.0f;
				float       fx = x + m.pad;
				l.floorDec = { fx, fy, m.arrowW, m.rowH };
				fx += m.arrowW + m.gap;
				l.floorValue = { fx, fy, valueW, m.rowH };
				fx += valueW + m.gap;
				l.floorInc = { fx, fy, m.arrowW, m.rowH };
				fx += m.arrowW + m.gap;
				l.floorReset = { fx, fy, resetW, m.rowH };
				rowY += m.rowH + m.gap;
			}
			l.rulesHeading = { x + m.pad, rowY + m.gap, m.innerW, m.title1 };
			rowY += NodeSection(m);
			l.anyNode = { x + m.pad, rowY, m.innerW, m.rowH };
			return l;
		}

		// The small EXP button that opens the experimental window.
		ExperimentalLayout ExperimentalAt(const Metrics& m, float x, float y)
		{
			ExperimentalLayout l;
			l.scale = m.s;
			l.frame = { x, y, m.width, ExperimentalHeight(m) };
			l.title = { x + m.pad, y + m.pad, m.innerW, m.title2 };
			const float rowY = AxisRows(m, x, l.title.y + m.title2 + m.gap * 2.0f, l.label, l.dec, l.value, l.inc, 58.0f * m.s);
			const float third = (m.innerW - m.gap * 2.0f) / 3.0f;
			l.reset = { x + m.pad, rowY, third, m.rowH };
			return l;
		}

		// Screen areas the builder's own UI uses (fractions of the display): the column stays
		// between these.
		constexpr float kSafeTop = 0.11f;     // credits, top right
		constexpr float kSafeBottom = 0.84f;  // button hints and the part stats bar
		constexpr float kSafeRight = 0.94f;   // the zoom scale on the right edge
		// Docked: the builder anchors its UI to the right edge and scales it with the display height.
		constexpr float kDockRightMargin = 0.124f;  // display heights from the right edge to just left of the deck readout
		constexpr float kDockBottom = 0.782f;       // just above the errors / warnings / nominal line
	}

	// The axis window alone, anchored at a point (used where only it is shown).
	PanelLayout LayoutPanel(Vec2 a_anchor, Vec2 a_display, float a_uiScale)
	{
		return LayoutControls(a_anchor, a_display, a_uiScale, false).axis;
	}

	ControlsLayout LayoutControls(Vec2 a_anchor, Vec2 a_display, float a_uiScale, bool a_showExperimental, bool a_dock, bool a_showNodes,
		bool a_nodeRotation)
	{
		const float top = kSafeTop * a_display.y;
		const float bottom = (a_dock ? kDockBottom : kSafeBottom) * a_display.y;
		// Everything shrinks together so all the windows fit in one column; heights grow in step with the
		// scale, so one ratio does it. Only below the smallest scale does a second column open.
		const Metrics m = [&] {
			const Metrics full = MetricsFor(a_display, a_uiScale);
			float         total = AxisHeight(full) + full.spacing + PositionHeight(full) + full.spacing + ScaleHeight(full);
			if (a_showNodes) {
				total += full.spacing + NodeHeight(full, a_nodeRotation);
			}
			if (a_showExperimental) {
				total += full.spacing + ExperimentalHeight(full);
			}
			const float room = bottom - top;
			return total > room && room > 0.0f ? MetricsFor(a_display, a_uiScale * room / total * 0.999f) : full;
		}();

		// the windows in order; as many as fit go in the column, the rest in a second column to its left
		enum class Kind
		{
			kAxis,
			kPosition,
			kScale,
			kNode,
			kExperimental
		};
		std::vector<std::pair<Kind, float>> windows{ { Kind::kAxis, AxisHeight(m) }, { Kind::kPosition, PositionHeight(m) },
			{ Kind::kScale, ScaleHeight(m) } };
		if (a_showNodes) {
			windows.emplace_back(Kind::kNode, NodeHeight(m, a_nodeRotation));
		}
		if (a_showExperimental) {
			windows.emplace_back(Kind::kExperimental, ExperimentalHeight(m));
		}
		std::size_t first = 0;
		float       columnH = 0.0f;
		for (; first < windows.size(); ++first) {
			const float h = columnH + (first ? m.spacing : 0.0f) + windows[first].second;
			if (first >= 2 && top + h > bottom) {
				break;  // axis and position always stay together
			}
			columnH = h;
		}
		const bool second = first < windows.size();

		const float xLo = second ? m.width + m.spacing : 0.0f;
		const float right = a_dock ? a_display.x - kDockRightMargin * a_display.y : kSafeRight * a_display.x;
		const float xHi = std::max(xLo, right - m.width);
		const float x = a_dock ? xHi : std::clamp(a_anchor.x * a_display.x, xLo, xHi);
		float       y = a_dock ? bottom - columnH : a_anchor.y * a_display.y;
		y = std::min(y, bottom - columnH);  // up out of the bottom bars
		y = std::max(y, std::min(top, std::max(0.0f, a_display.y - columnH)));
		y = std::clamp(y, 0.0f, std::max(0.0f, a_display.y - columnH));

		ControlsLayout c;
		c.showNodes = a_showNodes;
		c.showExperimental = a_showExperimental;
		const auto place = [&](Kind a_kind, float a_x, float a_y) {
			switch (a_kind) {
			case Kind::kAxis:
				c.axis = AxisAt(m, a_x, a_y);
				break;
			case Kind::kPosition:
				c.position = PositionAt(m, a_x, a_y);
				break;
			case Kind::kScale:
				c.size = ScaleAt(m, a_x, a_y);
				break;
			case Kind::kNode:
				c.node = NodeAt(m, a_x, a_y, a_nodeRotation);
				break;
			case Kind::kExperimental:
				c.experimental = ExperimentalAt(m, a_x, a_y);
				break;
			}
		};
		float cy = y;
		for (std::size_t i = 0; i < windows.size(); ++i) {
			if (i == first) {
				cy = y;  // second column: from the top of the first, to its left
			}
			place(windows[i].first, i < first ? x : x - m.spacing - m.width, cy);
			cy += windows[i].second + m.spacing;
		}
		return c;
	}

	// What a click at a_cursor in the scale window does.
	ScaleAction HitScale(const ScaleLayout& a_layout, Vec2 a_cursor) noexcept
	{
		if (!a_layout.frame.Contains(a_cursor)) {
			return ScaleAction::kNone;
		}
		if (a_layout.dec.Contains(a_cursor)) {
			return ScaleAction::kDec;
		}
		if (a_layout.inc.Contains(a_cursor)) {
			return ScaleAction::kInc;
		}
		if (a_layout.reset.Contains(a_cursor)) {
			return ScaleAction::kReset;
		}
		if (a_layout.step.Contains(a_cursor)) {
			return ScaleAction::kStep;
		}
		return ScaleAction::kBackground;
	}

	float NextScaleStep(float a_step) noexcept
	{
		return a_step < 0.03f ? 0.05f : a_step < 0.1f ? 0.25f : 0.01f;
	}

	float StepScale(float a_value, float a_step, int a_steps) noexcept
	{
		const float step = a_step > 0.0f ? a_step : 0.05f;
		const float v = std::round((a_value + step * static_cast<float>(a_steps)) / step) * step;
		return std::clamp(std::round(v * 100.0f) / 100.0f, kMinPartScale, kMaxPartScale);
	}

	// What a click at a_cursor in the experimental window does.
	NodeAction HitNode(const NodeLayout& a_layout, Vec2 a_cursor) noexcept
	{
		if (!a_layout.frame.Contains(a_cursor)) {
			return NodeAction::kNone;
		}
		if (a_layout.prev.Contains(a_cursor)) {
			return NodeAction::kPrev;
		}
		if (a_layout.next.Contains(a_cursor)) {
			return NodeAction::kNext;
		}
		constexpr NodeAction dec[3]{ NodeAction::kDecX, NodeAction::kDecY, NodeAction::kDecZ };
		constexpr NodeAction inc[3]{ NodeAction::kIncX, NodeAction::kIncY, NodeAction::kIncZ };
		for (int i = 0; i < 3; ++i) {
			if (a_layout.dec[i].Contains(a_cursor)) {
				return dec[i];
			}
			if (a_layout.inc[i].Contains(a_cursor)) {
				return inc[i];
			}
		}
		if (a_layout.reset.Contains(a_cursor)) {
			return NodeAction::kReset;
		}
		if (a_layout.step.Contains(a_cursor)) {
			return NodeAction::kStep;
		}
		if (a_layout.arrows.Contains(a_cursor)) {
			return NodeAction::kToggleArrows;
		}
		if (a_layout.pickList.Contains(a_cursor)) {
			return NodeAction::kTogglePickList;
		}
		if (a_layout.anyNode.Contains(a_cursor)) {
			return NodeAction::kToggleAnyNode;
		}
		if (a_layout.floorDec.Contains(a_cursor)) {
			return NodeAction::kFloorDec;
		}
		if (a_layout.floorInc.Contains(a_cursor)) {
			return NodeAction::kFloorInc;
		}
		if (a_layout.floorReset.Contains(a_cursor)) {
			return NodeAction::kFloorReset;
		}
		return NodeAction::kBackground;
	}

	// What a click at a_cursor in the axis window does.
	PanelAction HitPanel(const PanelLayout& a_layout, Vec2 a_cursor) noexcept
	{
		if (!a_layout.frame.Contains(a_cursor)) {
			return PanelAction::kNone;
		}
		if (a_layout.experimental.Contains(a_cursor)) {
			return PanelAction::kToggleExperimental;
		}
		if (a_layout.nodes.Contains(a_cursor)) {
			return PanelAction::kToggleNodes;
		}
		constexpr PanelAction dec[3]{ PanelAction::kDecX, PanelAction::kDecY, PanelAction::kDecZ };
		constexpr PanelAction inc[3]{ PanelAction::kIncX, PanelAction::kIncY, PanelAction::kIncZ };
		constexpr PanelAction edit[3]{ PanelAction::kEditX, PanelAction::kEditY, PanelAction::kEditZ };
		constexpr PanelAction lock[3]{ PanelAction::kLockX, PanelAction::kLockY, PanelAction::kLockZ };
		for (int i = 0; i < 3; ++i) {
			if (a_layout.lock[i].Contains(a_cursor)) {
				return lock[i];
			}
			if (a_layout.dec[i].Contains(a_cursor)) {
				return dec[i];
			}
			if (a_layout.inc[i].Contains(a_cursor)) {
				return inc[i];
			}
			if (a_layout.value[i].Contains(a_cursor)) {
				return edit[i];
			}
		}
		if (a_layout.copy.Contains(a_cursor)) {
			return PanelAction::kCopy;
		}
		if (a_layout.paste.Contains(a_cursor)) {
			return PanelAction::kPaste;
		}
		if (a_layout.reset.Contains(a_cursor)) {
			return PanelAction::kReset;
		}
		if (a_layout.step.Contains(a_cursor)) {
			return PanelAction::kCycleStep;
		}
		if (a_layout.space.Contains(a_cursor)) {
			return PanelAction::kToggleSpace;
		}
		if (a_layout.pivot.Contains(a_cursor)) {
			return PanelAction::kTogglePivot;
		}
		if (a_layout.pivotMarker.Contains(a_cursor)) {
			return PanelAction::kTogglePivotMarker;
		}
		if (a_layout.nodePrev.Contains(a_cursor)) {
			return PanelAction::kPrevPivotNode;
		}
		if (a_layout.nodeNext.Contains(a_cursor)) {
			return PanelAction::kNextPivotNode;
		}
		return PanelAction::kBackground;
	}

	// Carries out an axis-window action on the panel state (angles step and wrap, the step cycles through
	// its list, Reset zeroes...). False if nothing changed.
	bool ApplyPanelAction(PanelState& a_state, PanelAction a_action) noexcept
	{
		const int        step = EffectiveStep(a_state);
		const AxisAngles before = a_state.angles;

		switch (a_action) {
		case PanelAction::kDecX:
			a_state.angles = Nudge(a_state.angles, Axis::kX, -1, step);
			break;
		case PanelAction::kIncX:
			a_state.angles = Nudge(a_state.angles, Axis::kX, +1, step);
			break;
		case PanelAction::kDecY:
			a_state.angles = Nudge(a_state.angles, Axis::kY, -1, step);
			break;
		case PanelAction::kIncY:
			a_state.angles = Nudge(a_state.angles, Axis::kY, +1, step);
			break;
		case PanelAction::kDecZ:
			a_state.angles = Nudge(a_state.angles, Axis::kZ, -1, step);
			break;
		case PanelAction::kIncZ:
			a_state.angles = Nudge(a_state.angles, Axis::kZ, +1, step);
			break;
		case PanelAction::kReset:
			a_state.angles = {};
			break;
		case PanelAction::kCycleStep:
			a_state.step = NextStep(a_state.step);
			break;
		case PanelAction::kToggleSpace:
			// Switching space keeps the numbers; the part's orientation changes accordingly, which is
			// what the user asked for when they flip the frame the values are expressed in.
			a_state.space = a_state.space == Space::kShip ? Space::kLocal : Space::kShip;
			return !a_state.angles.IsZero();
		case PanelAction::kTogglePivot:
			a_state.pivotCentre = !a_state.pivotCentre;
			return !a_state.angles.IsZero();
		case PanelAction::kNone:
		case PanelAction::kToggleExperimental:
		case PanelAction::kToggleNodes:
		case PanelAction::kTogglePivotMarker:
		case PanelAction::kPrevPivotNode:  // needs the part's node count: the overlay handles these
		case PanelAction::kNextPivotNode:
		case PanelAction::kEditX:          // typing, copy / paste: the overlay
		case PanelAction::kEditY:
		case PanelAction::kEditZ:
		case PanelAction::kCopy:
		case PanelAction::kPaste:
		case PanelAction::kLockX:  // the locks are kept by the overlay (AxisLocks)
		case PanelAction::kLockY:
		case PanelAction::kLockZ:
		case PanelAction::kBackground:
			break;
		}
		return !(a_state.angles == before);
	}

	std::optional<int> ParseTypedAngle(std::string_view a_text) noexcept
	{
		if (a_text.empty() || a_text.size() > 5) {
			return std::nullopt;
		}
		bool        negative = false;
		std::size_t i = 0;
		if (a_text[0] == '-' || a_text[0] == '+') {
			negative = a_text[0] == '-';
			i = 1;
		}
		if (i == a_text.size()) {
			return std::nullopt;
		}
		int v = 0;
		for (; i < a_text.size(); ++i) {
			if (a_text[i] < '0' || a_text[i] > '9') {
				return std::nullopt;
			}
			v = v * 10 + (a_text[i] - '0');
		}
		return WrapDegrees(negative ? -v : v);
	}

	void ApplyTypedAngle(PanelState& a_state, Axis a_axis, int a_degrees) noexcept
	{
		int deg = WrapDegrees(a_degrees);
		if (a_state.restricted) {
			deg = WrapDegrees(SnapDegrees(static_cast<float>(deg), 90));
		} else if (deg % a_state.step != 0) {
			a_state.step = 1;
		}
		a_state.angles[a_axis] = deg;
	}

	int AxisLocks::Bits() const noexcept
	{
		int b = 0;
		for (int i = 0; i < 3; ++i) {
			b |= (turn[static_cast<std::size_t>(i)] ? 1 : 0) << i;
			b |= (shift[static_cast<std::size_t>(i)] ? 1 : 0) << (i + 3);
		}
		return b;
	}

	AxisLocks AxisLocks::FromBits(int a_bits) noexcept
	{
		AxisLocks l;
		for (int i = 0; i < 3; ++i) {
			l.turn[static_cast<std::size_t>(i)] = (a_bits >> i) & 1;
			l.shift[static_cast<std::size_t>(i)] = (a_bits >> (i + 3)) & 1;
		}
		return l;
	}

	PanelState KeepLocked(const PanelState& a_before, PanelState a_after, const std::array<bool, 3>& a_locked) noexcept
	{
		for (int i = 0; i < 3; ++i) {
			if (a_locked[static_cast<std::size_t>(i)]) {
				a_after.angles[static_cast<Axis>(i)] = a_before.angles[static_cast<Axis>(i)];
			}
		}
		return a_after;
	}

	Vec3 KeepLockedShift(Vec3 a_before, Vec3 a_after, const std::array<bool, 3>& a_locked) noexcept
	{
		return { a_locked[0] ? a_before.x : a_after.x, a_locked[1] ? a_before.y : a_after.y, a_locked[2] ? a_before.z : a_after.z };
	}

	// What a click at a_cursor in the position window does.
	AdvancedAction HitPosition(const PositionLayout& a_layout, Vec2 a_cursor) noexcept
	{
		if (!a_layout.frame.Contains(a_cursor)) {
			return AdvancedAction::kNone;
		}
		constexpr AdvancedAction dec[3]{ AdvancedAction::kShiftDecX, AdvancedAction::kShiftDecY, AdvancedAction::kShiftDecZ };
		constexpr AdvancedAction inc[3]{ AdvancedAction::kShiftIncX, AdvancedAction::kShiftIncY, AdvancedAction::kShiftIncZ };
		constexpr AdvancedAction lock[3]{ AdvancedAction::kLockShiftX, AdvancedAction::kLockShiftY, AdvancedAction::kLockShiftZ };
		for (int i = 0; i < 3; ++i) {
			if (a_layout.dec[i].Contains(a_cursor)) {
				return dec[i];
			}
			if (a_layout.inc[i].Contains(a_cursor)) {
				return inc[i];
			}
			if (a_layout.lock[i].Contains(a_cursor)) {
				return lock[i];
			}
		}
		if (a_layout.reset.Contains(a_cursor)) {
			return AdvancedAction::kShiftReset;
		}
		if (a_layout.step.Contains(a_cursor)) {
			return AdvancedAction::kShiftStep;
		}
		if (a_layout.arrows.Contains(a_cursor)) {
			return AdvancedAction::kToggleArrows;
		}
		return AdvancedAction::kBackground;
	}

	// Whether a click hit the EXP button.
	AdvancedAction HitExperimental(const ExperimentalLayout& a_layout, Vec2 a_cursor) noexcept
	{
		if (!a_layout.frame.Contains(a_cursor)) {
			return AdvancedAction::kNone;
		}
		constexpr AdvancedAction dec[2]{ AdvancedAction::kDistanceDec, AdvancedAction::kAngleDec };
		constexpr AdvancedAction inc[2]{ AdvancedAction::kDistanceInc, AdvancedAction::kAngleInc };
		for (int i = 0; i < 2; ++i) {
			if (a_layout.dec[i].Contains(a_cursor)) {
				return dec[i];
			}
			if (a_layout.inc[i].Contains(a_cursor)) {
				return inc[i];
			}
		}
		if (a_layout.reset.Contains(a_cursor)) {
			return AdvancedAction::kSnapReset;
		}
		return AdvancedAction::kBackground;
	}

	namespace
	{
		constexpr float kShiftSteps[]{ 0.01f, 0.05f, 0.1f, 0.25f, 0.5f, 1.0f };
		constexpr float kDistances[]{ 0.25f, 0.5f, 0.75f, 1.0f, 1.25f, 1.5f, 2.0f, 2.5f, 3.0f, 4.0f };
		constexpr float kAngles[]{ 1.0f, 2.0f, 3.0f, 5.0f, 8.0f, 10.0f, 12.0f, 15.0f, 18.0f, 20.0f, 25.0f, 30.0f, 35.0f, 40.0f, 45.0f };

		// The next value of a list from a_value in direction a_dir (values between entries snap to one).
		template <std::size_t N>
		float StepThrough(const float (&a_list)[N], float a_value, int a_dir) noexcept
		{
			if (a_dir > 0) {
				for (const float v : a_list) {
					if (v > a_value + 1e-4f) {
						return v;
					}
				}
				return a_list[N - 1];
			}
			for (std::size_t i = N; i-- > 0;) {
				if (a_list[i] < a_value - 1e-4f) {
					return a_list[i];
				}
			}
			return a_list[0];
		}

		// A shift value moved one step up or down, snapped to the step, 1 mm resolution, within the limit.
		float Shifted(float a_value, int a_dir, float a_step) noexcept
		{
			const float v = std::round((a_value + static_cast<float>(a_dir) * a_step) / a_step) * a_step;
			return std::clamp(std::round(v * 1000.0f) / 1000.0f, -kMaxShift, kMaxShift);
		}
	}

	// The next shift step in the list (wrapping round).
	float NextShiftStep(float a_step) noexcept
	{
		for (const float v : kShiftSteps) {
			if (v > a_step + 1e-4f) {
				return v;
			}
		}
		return kShiftSteps[0];
	}

	// Carries out a position-window action on its state. False if nothing changed.
	bool ApplyAdvancedAction(AdvancedState& a_state, AdvancedAction a_action) noexcept
	{
		const Vec3 before = a_state.offset;
		switch (a_action) {
		case AdvancedAction::kShiftDecX:
			a_state.offset.x = Shifted(a_state.offset.x, -1, a_state.step);
			break;
		case AdvancedAction::kShiftIncX:
			a_state.offset.x = Shifted(a_state.offset.x, +1, a_state.step);
			break;
		case AdvancedAction::kShiftDecY:
			a_state.offset.y = Shifted(a_state.offset.y, -1, a_state.step);
			break;
		case AdvancedAction::kShiftIncY:
			a_state.offset.y = Shifted(a_state.offset.y, +1, a_state.step);
			break;
		case AdvancedAction::kShiftDecZ:
			a_state.offset.z = Shifted(a_state.offset.z, -1, a_state.step);
			break;
		case AdvancedAction::kShiftIncZ:
			a_state.offset.z = Shifted(a_state.offset.z, +1, a_state.step);
			break;
		case AdvancedAction::kShiftReset:
			a_state.offset = {};
			break;
		case AdvancedAction::kShiftStep:
			a_state.step = NextShiftStep(a_state.step);
			break;
		case AdvancedAction::kToggleArrows:
			a_state.arrows = !a_state.arrows;
			break;
		case AdvancedAction::kDistanceDec:
			a_state.distanceScale = StepThrough(kDistances, a_state.distanceScale, -1);
			break;
		case AdvancedAction::kDistanceInc:
			a_state.distanceScale = StepThrough(kDistances, a_state.distanceScale, +1);
			break;
		case AdvancedAction::kAngleDec:
			a_state.angleTolerance = StepThrough(kAngles, a_state.angleTolerance, -1);
			break;
		case AdvancedAction::kAngleInc:
			a_state.angleTolerance = StepThrough(kAngles, a_state.angleTolerance, +1);
			break;
		case AdvancedAction::kSnapReset:
			a_state.distanceScale = kDefaultDistanceScale;
			a_state.angleTolerance = kDefaultAngleTolerance;
			break;
		case AdvancedAction::kNone:
		case AdvancedAction::kLockShiftX:  // kept by the overlay (AxisLocks)
		case AdvancedAction::kLockShiftY:
		case AdvancedAction::kLockShiftZ:
		case AdvancedAction::kBackground:
			break;
		}
		return (a_state.offset - before).Length() > 1e-6f;
	}
}
