// =====================================================================================================
// Overlay.cpp -- everything the player sees and clicks: rings, windows, arrows, the right-click list
// =====================================================================================================
//
// Drawn with Dear ImGui's draw lists through SFSE Menu Framework, which renders above the game's own UI
// (and handles frame generation). Nothing here touches the game's objects: each frame starts from
// Runtime's FrameSnapshot, and every change is sent back as a Command (see game/Runtime.h).
//
// THREE ENTRY POINTS
//   DrawHud   (render thread, every frame)  reads input edges recorded by OnInput, works out what the
//             cursor is over, handles clicks and drags on the rings, arrows and windows, and draws.
//   OnInput   (game input thread)  sees every mouse event before the game. A left press over one of
//             the mod's controls is kept from the builder ("captured") together with its release and
//             any mouse movement in between, so the builder never sees half a click. Right presses are
//             only noted (the builder uses them to orbit the camera).
//   Register  (plugin start)  adds the HUD element, the input listener and the settings page.
//
// LAYOUT
//   Positions and hit-testing live in core/Panel.cpp and core/Gizmo.cpp (pure code, unit-tested); this
//   file only draws what they lay out. Sizes are designed at 1080p and scale with the screen.
#include "ui/Overlay.h"
#include "core/Profiler.h"

#include <cfloat>

#include "Settings.h"
#include "core/Palette.h"
#include "core/Gizmo.h"
#include "core/Panel.h"
#include "game/Runtime.h"
#include "game/SnapPatch.h"
#include "ui/GameFont.h"
#include "game/Status.h"

namespace sac::ui
{
	namespace
	{
		using ImGuiMCP::ImDrawList;
		using ImGuiMCP::ImU32;
		using ImGuiMCP::ImVec2;
		namespace DL = ImGuiMCP::ImDrawListManager;

		// ---- input shared between the input listener (game input thread) and the HUD (render thread)
		std::atomic<bool> g_wantMouse{ false };    // cursor is over a ring or the panel (last frame)
		std::atomic<bool> g_leftDown{ false };
		std::atomic<bool> g_captured{ false };     // we own the current left-button press
		std::atomic<int>  g_pressCount{ 0 };
		std::atomic<int>  g_rightPresses{ 0 };     // right-button edges (the builder gets them too)
		std::atomic<int>  g_rightReleases{ 0 };
		std::atomic<bool> g_rightDown{ false };
		std::atomic<int>  g_releaseCount{ 0 };
		std::atomic<int>  g_gameClicks{ 0 };       // left clicks that went to the builder (part selection)
		int               g_gameClicksSeen{ 0 };   // render thread
		std::atomic<int>  g_loggedMouseEvents{ 0 };

		// Intentionally never deleted: deleting unregisters from SFSE Menu Framework, which may already
		// be unloaded during process exit.
		SFSEMenuFramework::Model::HudElement* g_hud{ nullptr };
		SFSEMenuFramework::Model::InputEvent* g_input{ nullptr };

		// ---- render-thread state
		struct RenderState
		{
			RingDrag   drag;
			int        pressesSeen{ 0 };
			int        releasesSeen{ 0 };
			PanelState sent;          // last panel state we sent, to avoid flooding
			bool       sentValid{ false };
			std::uint32_t sentForm{ 0 };
			ArrowDrag  arrowDrag;
			int        hiddenByKey{ 0 };     // a builder sub-screen opened with this key (add part, colour, flight check)
			bool       controlsHidden{ false };  // the player hid the rotation and offset controls (toggle key)
			int        nodeIndex{ 0 };       // the node picked in the node window
			std::uint32_t nodeForm{ 0 };     // ... of this part
			bool       sentNodeValid{ false };  // last node turn sent, shown until the game has it
			int        sentNodeIndex{ -1 };
			AxisAngles sentNodeAngles;
			std::uint32_t hiddenForm{ 0 };   // the selection when it opened
			Vec3       sentOffset;    // last shift we sent
			bool       sentOffsetValid{ false };
			std::uint32_t sentOffsetForm{ 0 };
			float      sentScale{ 1.0f };  // last scale we sent
			bool       sentScaleValid{ false };
			std::uint32_t sentScaleForm{ 0 };
			float      scaleStep{ 0.05f };
			std::array<bool, 256> keyWasDown{};
			HWND       window{ nullptr };
			// right-click list of the modules under the cursor
			int                   rightPressesSeen{ 0 };
			int                   rightReleasesSeen{ 0 };
			Vec2                  rightPressAt;
			std::uint64_t         rightPressMs{ 0 };
			int                   pickSerialSeen{ 0 };
			bool                  pickOpen{ false };
			bool                  pickWasOpen{ false };
			std::uint32_t         pickHoverSent{ 0 };
			Vec2                  pickAt;
			std::vector<PickItem> pickItems;
			// typing an exact angle into a value box (axis -1: not typing)
			int           typingAxis{ -1 };
			std::uint32_t typingForm{ 0 };
			std::string   typed;
			// copy / paste: a part's turn, pivot and shift
			bool       clipValid{ false };
			PanelState clipPanel;
			Vec3       clipOffset;
			float      clipScale{ 1.0f };
			std::string clipLabel;
			std::string flash;  // a short word on the panel after copy / paste
			std::uint64_t flashUntil{ 0 };
		};
		RenderState g_state;

		// Keys typed while a value box is being edited, from the input thread (OnInput swallows them so
		// the builder never sees them: Esc would leave the builder, digits and Enter have uses there too).
		std::atomic<bool> g_typing{ false };
		std::mutex        g_typedLock;
		std::string       g_typedKeys;  // digits, '-', '\b' backspace, '\n' Enter, '\x1b' Esc

		// The character a keyboard scan code types in a value box, or 0 for none.
		char TypedChar(std::uint32_t a_scan)
		{
			switch (a_scan) {
			case 0x02: return '1';
			case 0x03: return '2';
			case 0x04: return '3';
			case 0x05: return '4';
			case 0x06: return '5';
			case 0x07: return '6';
			case 0x08: return '7';
			case 0x09: return '8';
			case 0x0A: return '9';
			case 0x0B: return '0';
			case 0x4F: return '1';  // numpad
			case 0x50: return '2';
			case 0x51: return '3';
			case 0x4B: return '4';
			case 0x4C: return '5';
			case 0x4D: return '6';
			case 0x47: return '7';
			case 0x48: return '8';
			case 0x49: return '9';
			case 0x52: return '0';
			case 0x0C:
			case 0x4A: return '-';
			case 0x0E: return '\b';
			case 0x1C:
			case 0x9C: return '\n';
			case 0x01: return '\x1b';
			default: return 0;
			}
		}

		std::uint64_t TickMs() { return static_cast<std::uint64_t>(::GetTickCount64()); }

		// The padlocks (kept in the INI, so they last between sessions).
		AxisLocks Locks() { return AxisLocks::FromBits(Settings::Get().lockedAxes); }

		void ToggleLock(bool a_shift, int a_axis)
		{
			auto  l = Locks();
			auto& b = (a_shift ? l.shift : l.turn)[static_cast<std::size_t>(a_axis)];
			b = !b;
			auto& w = Settings::Get();
			w.lockedAxes = l.Bits();
			w.Save();
		}

		void Flash(std::string a_word)
		{
			g_state.flash = std::move(a_word);
			g_state.flashUntil = TickMs() + 1500;
		}

		void StopTyping()
		{
			g_state.typingAxis = -1;
			g_state.typed.clear();
			g_typing.store(false, std::memory_order_release);
			std::scoped_lock lock(g_typedLock);
			g_typedKeys.clear();
		}

		// Axis colours (X, Y, Z), from the settings each frame: muted red, green, blue by default.
		ImU32 kAxisColour[3]{ IM_COL32(217, 83, 79, 255), IM_COL32(143, 191, 78, 255), IM_COL32(78, 155, 217, 255) };

		// Picks up the axis colours from the settings (they can change in the settings page at any time).
		void RefreshAxisColours()
		{
			const auto& s = Settings::Get();
			for (int k = 0; k < 3; ++k) {
				const auto c = s.axisColour[static_cast<std::size_t>(k)];
				kAxisColour[k] = IM_COL32((c >> 16) & 0xFF, (c >> 8) & 0xFF, c & 0xFF, 255);
			}
		}
		constexpr const char* kAxisName[3]{ "X", "Y", "Z" };

		// The same colour with a different opacity (0..1).
		ImU32 WithAlpha(ImU32 c, float a)
		{
			const auto alpha = static_cast<ImU32>(std::clamp(a, 0.0f, 1.0f) * 255.0f);
			return (c & ~IM_COL32_A_MASK) | (alpha << IM_COL32_A_SHIFT);
		}

		ImVec2 V(Vec2 v) { return ImVec2{ v.x, v.y }; }

		// ---------------------------------------------------------------------------------- window

		BOOL CALLBACK FindWindowProc(HWND a_hwnd, LPARAM a_param)
		{
			auto* best = reinterpret_cast<std::pair<HWND, LONG>*>(a_param);
			DWORD pid = 0;
			::GetWindowThreadProcessId(a_hwnd, &pid);
			if (pid != ::GetCurrentProcessId() || !::IsWindowVisible(a_hwnd) || ::GetWindow(a_hwnd, GW_OWNER)) {
				return TRUE;
			}
			char cls[64]{};
			::GetClassNameA(a_hwnd, cls, sizeof(cls));
			if (std::string_view(cls) == "ConsoleWindowClass") {
				return TRUE;
			}
			RECT rc{};
			::GetClientRect(a_hwnd, &rc);
			const LONG area = (rc.right - rc.left) * (rc.bottom - rc.top);
			if (area > best->second) {
				*best = { a_hwnd, area };
			}
			return TRUE;
		}

		// The game's main window (found once).
		HWND GameWindow()
		{
			if (!g_state.window || !::IsWindow(g_state.window)) {
				std::pair<HWND, LONG> best{ nullptr, 0 };
				::EnumWindows(FindWindowProc, reinterpret_cast<LPARAM>(&best));
				g_state.window = best.first;
			}
			return g_state.window;
		}

		// Cursor in ImGui display coordinates.
		std::optional<Vec2> Cursor(Vec2 a_display)
		{
			const HWND hwnd = GameWindow();
			POINT      p{};
			RECT       rc{};
			if (!hwnd || !::GetCursorPos(&p) || !::ScreenToClient(hwnd, &p) || !::GetClientRect(hwnd, &rc)) {
				return std::nullopt;
			}
			const float w = static_cast<float>(rc.right - rc.left);
			const float h = static_cast<float>(rc.bottom - rc.top);
			if (w < 1.0f || h < 1.0f) {
				return std::nullopt;
			}
			return Vec2{ static_cast<float>(p.x) * a_display.x / w, static_cast<float>(p.y) * a_display.y / h };
		}

		bool GameHasFocus() { return GameWindow() && ::GetForegroundWindow() == GameWindow(); }

		void RunSyntheticClick(const FrameSnapshot& a_snap, Vec2 a_display);

		// True once per press of a key (debug keys), only while the game window has focus.
		bool KeyPressed(int a_vk)
		{
			if (a_vk <= 0 || a_vk > 255) {
				return false;
			}
			const bool down = (::GetAsyncKeyState(a_vk) & 0x8000) != 0;
			const bool pressed = down && !g_state.keyWasDown[a_vk];
			g_state.keyWasDown[a_vk] = down;
			return pressed;
		}

		// ---------------------------------------------------------------------------------- style
		// Starfield's menu look: square translucent panels, thin grey rules, white text, wide-tracked
		// uppercase headings, outlined controls that invert (white fill, dark text) when hovered.
		// Palette from the game's own UI (and SFSE Menu Framework's "Starfield" theme).
		constexpr ImU32 kText = IM_COL32(244, 245, 245, 255);
		constexpr ImU32 kTextDim = IM_COL32(144, 153, 163, 255);
		constexpr ImU32 kTextOnLight = IM_COL32(13, 17, 26, 255);
		constexpr ImU32 kPanelBg = IM_COL32(13, 17, 26, 226);
		constexpr ImU32 kControlBg = IM_COL32(21, 30, 41, 210);
		constexpr ImU32 kRule = IM_COL32(89, 101, 115, 210);
		constexpr ImU32 kBracket = IM_COL32(214, 219, 224, 235);
		constexpr ImU32 kAmber = IM_COL32(215, 182, 92, 255);

		// ---------------------------------------------------------------------------------- text
		// The game's own typeface (NB Architekt / Light, converted from the player's game files at
		// startup) when SFSE Menu Framework has it; otherwise the framework's current font.
		struct UiFonts
		{
			ImGuiMCP::ImFont* regular{ nullptr };
			ImGuiMCP::ImFont* bold{ nullptr };
		};
		UiFonts g_fonts;

		ImGuiMCP::ImFont* GrabFont(const std::string& a_stem)
		{
			if (a_stem.empty()) {
				return nullptr;
			}
			SFSEMenuFramework::PushFont(a_stem);  // the framework's push/pop contract: Pop also covers a miss
			ImGuiMCP::ImFont* f = ImGuiMCP::GetFont();
			FontAwesome::Pop();
			return f;
		}

		// Uses the game's own UI font when it is available (ui/GameFont.cpp), else ImGui's default.
		void RefreshFonts()
		{
			const auto& f = font::Get();
			g_fonts.regular = GrabFont(f.regular);
			g_fonts.bold = GrabFont(f.bold);
		}

		ImGuiMCP::ImFont* FontOr(ImGuiMCP::ImFont* a_f) { return a_f ? a_f : ImGuiMCP::GetFont(); }

		// Length in UTF-8 code points.
		std::size_t Glyphs(const char* a_text)
		{
			std::size_t n = 0;
			for (const char* p = a_text; *p; ++p) {
				n += (static_cast<unsigned char>(*p) & 0xC0) != 0x80 ? 1 : 0;
			}
			return n;
		}

		// The size of a line of text at a pixel size, with extra spacing between letters (a_tracking), as the
		// game's menus space their capitals.
		Vec2 TextSize(ImGuiMCP::ImFont* a_font, const char* a_text, float a_px, float a_tracking = 0.0f)
		{
			auto* f = FontOr(a_font);
			if (!f) {
				return { 0.0f, a_px };
			}
			const ImVec2 s = ImGuiMCP::ImFontManger::CalcTextSizeA(f, a_px, FLT_MAX, 0.0f, a_text, nullptr, nullptr);
			const auto   n = Glyphs(a_text);
			return { s.x + (n > 1 ? a_tracking * static_cast<float>(n - 1) : 0.0f), s.y };
		}

		void Text(ImDrawList* a_dl, ImGuiMCP::ImFont* a_font, Vec2 a_pos, ImU32 a_col, const char* a_text, float a_px,
			float a_tracking = 0.0f)
		{
			auto* f = FontOr(a_font);
			if (a_tracking <= 0.0f || !f) {
				DL::AddText(a_dl, f, a_px, V(a_pos), a_col, a_text);
				return;
			}
			// Letter-spaced: one code point at a time.
			const char* p = a_text;
			while (*p) {
				const char* q = p + 1;
				while (*q && (static_cast<unsigned char>(*q) & 0xC0) == 0x80) {
					++q;
				}
				DL::AddText(a_dl, f, a_px, V(a_pos), a_col, p, q);
				a_pos.x += ImGuiMCP::ImFontManger::CalcTextSizeA(f, a_px, FLT_MAX, 0.0f, p, q, nullptr).x + a_tracking;
				p = q;
			}
		}

		void TextCentered(ImDrawList* a_dl, ImGuiMCP::ImFont* a_font, const Rect& a_rect, ImU32 a_col, const char* a_text,
			float a_px, float a_tracking = 0.0f)
		{
			const Vec2 s = TextSize(a_font, a_text, a_px, a_tracking);
			Text(a_dl, a_font, { a_rect.x + (a_rect.w - s.x) * 0.5f, a_rect.y + (a_rect.h - s.y) * 0.5f }, a_col, a_text, a_px, a_tracking);
		}

		// Text with a one-pixel dark shadow, readable over a bright hull.
		void TextShadowed(ImDrawList* a_dl, ImGuiMCP::ImFont* a_font, Vec2 a_pos, ImU32 a_col, const char* a_text, float a_px)
		{
			Text(a_dl, a_font, a_pos + Vec2{ 1.5f, 1.5f }, IM_COL32(0, 0, 0, 200), a_text, a_px);
			Text(a_dl, a_font, a_pos, a_col, a_text, a_px);
		}

		// Upper-case copy (headings are in capitals, as in the game's menus).
		std::string Upper(std::string_view a_s)
		{
			std::string out(a_s);
			std::ranges::transform(out, out.begin(), [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
			return out;
		}

		// "SFBGS050_SMOD_Struct_Nova_CowlShort_ForeStbd_B part 0 [FF0D3528]" -> "Struct Nova CowlShort ForeStbd B"
		std::string ModuleTitle(std::string_view a_label)
		{
			std::string_view name = a_label.substr(0, a_label.find(" part "));
			for (const std::string_view key : { "SMOD_", "EMOD_", "smod_" }) {
				if (const auto at = name.find(key); at != std::string_view::npos) {
					name.remove_prefix(at + key.size());
					break;
				}
			}
			std::string out(name);
			std::ranges::replace(out, '_', ' ');
			return out.empty() ? std::string(a_label) : out;
		}

		// ---------------------------------------------------------------------------------- drawing

		void Outline(ImDrawList* a_dl, const Rect& a_r, ImU32 a_col, float a_thickness = 1.0f)
		{
			DL::AddRect(a_dl, V(a_r.Min()), V(a_r.Max()), a_col, 0.0f, 0, a_thickness);
		}

		// Short white L-brackets on the corners: the frame motif of Starfield's menus.
		void Brackets(ImDrawList* a_dl, const Rect& a_r, float a_len, float a_thick, ImU32 a_col)
		{
			const Vec2 tl = a_r.Min(), br = a_r.Max();
			const Vec2 tr{ br.x, tl.y }, bl{ tl.x, br.y };
			const auto l = [&](Vec2 a, Vec2 b) { DL::AddLine(a_dl, V(a), V(b), a_col, a_thick); };
			l(tl, tl + Vec2{ a_len, 0 }), l(tl, tl + Vec2{ 0, a_len });
			l(tr, tr - Vec2{ a_len, 0 }), l(tr, tr + Vec2{ 0, a_len });
			l(bl, bl + Vec2{ a_len, 0 }), l(bl, bl - Vec2{ 0, a_len });
			l(br, br - Vec2{ a_len, 0 }), l(br, br - Vec2{ 0, a_len });
		}

		// The three rotation rings in the axis colours: far halves faint, the ring under the cursor or being
		// dragged brighter and thicker.
		void DrawRings(ImDrawList* a_dl, const GizmoGeometry& a_geo, int a_hover, int a_active, float a_thickness, const std::array<bool, 3>& a_locked)
		{
			// Back halves first (faint), then front halves, then the hovered/active ring on top in white.
			// A locked axis has no ring: it cannot be turned.
			const auto drawRing = [&](int k, bool front) {
				if (a_locked[static_cast<std::size_t>(k)]) {
					return;
				}
				const auto& r = a_geo.rings[k];
				const bool  hot = k == a_active || (a_active < 0 && k == a_hover);
				const float thick = a_thickness * (hot ? 1.6f : 1.0f);
				const ImU32 col = hot ? kText : kAxisColour[k];
				const std::size_t n = r.px.size();
				for (std::size_t i = 0; i < n; ++i) {
					const std::size_t j = (i + 1) % n;
					if (!r.visible[i] || !r.visible[j]) {
						continue;
					}
					const bool back = 0.5f * (r.depth[i] + r.depth[j]) > a_geo.centerDepth;
					if (back == front) {
						continue;
					}
					DL::AddLine(a_dl, V(r.px[i]), V(r.px[j]), back ? WithAlpha(col, 0.22f) : WithAlpha(col, 0.92f), thick);
				}
			};
			for (int k = 0; k < 3; ++k) {
				drawRing(k, false);
			}
			for (int k = 0; k < 3; ++k) {
				drawRing(k, true);
			}
			const float c = 3.0f;
			DL::AddRectFilled(a_dl, V(a_geo.centerPx - Vec2{ c, c }), V(a_geo.centerPx + Vec2{ c, c }), kText, 0.0f, 0);
		}

		// A small < or > button of the value rows.
		void DrawArrow(ImDrawList* a_dl, const Rect& a_r, bool a_left, bool a_hot, float a_scale)
		{
			DL::AddRectFilled(a_dl, V(a_r.Min()), V(a_r.Max()), a_hot ? kText : kControlBg, 0.0f, 0);
			Outline(a_dl, a_r, a_hot ? kText : kRule);
			// thin chevron
			const Vec2  c = a_r.Center();
			const float s = std::min(a_r.w, a_r.h) * 0.16f;
			const float dir = a_left ? -1.0f : 1.0f;
			const ImU32 col = a_hot ? kTextOnLight : kText;
			const float t = 2.0f * a_scale;
			DL::AddLine(a_dl, V({ c.x - dir * s * 0.6f, c.y - s }), V({ c.x + dir * s * 0.6f, c.y }), col, t);
			DL::AddLine(a_dl, V({ c.x + dir * s * 0.6f, c.y }), V({ c.x - dir * s * 0.6f, c.y + s }), col, t);
		}

		// Text centred in a box, made to fit: letter spacing goes first, then the size (to 55%).
		void TextFit(ImDrawList* a_dl, ImGuiMCP::ImFont* a_font, const Rect& a_rect, ImU32 a_col, const char* a_text, float a_px, float a_tracking,
			float a_padX)
		{
			const float room = std::max(1.0f, a_rect.w - a_padX * 2.0f);
			float       px = a_px, tracking = a_tracking;
			if (TextSize(a_font, a_text, px, tracking).x > room) {
				tracking = 0.0f;
				const float w = TextSize(a_font, a_text, px, 0.0f).x;
				if (w > room) {
					px = std::max(a_px * 0.55f, px * room / w);
				}
			}
			TextCentered(a_dl, a_font, a_rect, a_col, a_text, px, tracking);
		}

		// The longest start of a_text that fits a_width at that size, with "..." if cut.
		std::string Ellipsize(ImGuiMCP::ImFont* a_font, const std::string& a_text, float a_px, float a_tracking, float a_width)
		{
			if (TextSize(a_font, a_text.c_str(), a_px, a_tracking).x <= a_width) {
				return a_text;
			}
			std::string cut = a_text;
			while (!cut.empty()) {
				cut.pop_back();
				const auto candidate = cut + "...";
				if (TextSize(a_font, candidate.c_str(), a_px, a_tracking).x <= a_width) {
					return candidate;
				}
			}
			return "...";
		}

		// A text button in the game's style (light fill when hovered).
		void DrawButton(ImDrawList* a_dl, const Rect& a_r, const char* a_text, bool a_hot, float a_scale)
		{
			DL::AddRectFilled(a_dl, V(a_r.Min()), V(a_r.Max()), a_hot ? kText : kControlBg, 0.0f, 0);
			Outline(a_dl, a_r, a_hot ? kText : kRule);
			const auto label = Upper(a_text);
			TextFit(a_dl, g_fonts.bold, a_r, a_hot ? kTextOnLight : kText, label.c_str(), 13.0f * a_scale, 1.0f * a_scale, 5.0f * a_scale);
		}

		// A two-state button: outlined in amber while on.
		void DrawToggle(ImDrawList* a_dl, const Rect& a_r, const char* a_text, bool a_on, bool a_hot, float a_scale)
		{
			DL::AddRectFilled(a_dl, V(a_r.Min()), V(a_r.Max()), a_hot ? kText : kControlBg, 0.0f, 0);
			Outline(a_dl, a_r, a_hot ? kText : (a_on ? kAmber : kRule), a_on && !a_hot ? 1.5f * a_scale : 1.0f);
			const auto label = Upper(a_text);
			TextFit(a_dl, g_fonts.bold, a_r, a_hot ? kTextOnLight : (a_on ? kAmber : kText), label.c_str(), 13.0f * a_scale, 1.0f * a_scale,
				5.0f * a_scale);
		}

		// Window frame, heading and (optionally) a second line; a rule under them.
		void DrawWindow(ImDrawList* a_dl, const Rect& a_frame, const Rect& a_title, const char* a_heading, const std::string& a_sub, float s,
			float a_headingRoom)
		{
			DL::AddRectFilled(a_dl, V(a_frame.Min()), V(a_frame.Max()), kPanelBg, 0.0f, 0);
			Outline(a_dl, a_frame, kRule);
			Brackets(a_dl, a_frame, 10.0f * s, 2.0f * s, kBracket);
			const float headPx = 15.0f * s;
			float       tracking = 2.4f * s;
			if (TextSize(g_fonts.bold, a_heading, headPx, tracking).x > a_headingRoom) {
				tracking = 0.6f * s;
			}
			Text(a_dl, g_fonts.bold, a_title.Min(), kText, a_heading, headPx, tracking);
			if (!a_sub.empty()) {
				const auto sub = Ellipsize(g_fonts.regular, a_sub, 12.5f * s, 0.4f * s, a_title.w);
				Text(a_dl, g_fonts.regular, { a_title.x, a_title.y + 19.0f * s }, kTextDim, sub.c_str(), 12.5f * s, 0.4f * s);
			}
			const float ruleY = a_title.y + a_title.h + 2.0f * s;
			DL::AddLine(a_dl, V({ a_frame.x + 1.0f, ruleY }), V({ a_frame.x + a_frame.w - 1.0f, ruleY }), kRule, 1.0f);
		}

		// The padlock button at the end of a row: a body and a shackle, drawn closed and amber while the
		// axis is locked, open and plain while it is free.
		void DrawLock(ImDrawList* a_dl, const Rect& a_r, bool a_locked, bool a_hot, float s)
		{
			DL::AddRectFilled(a_dl, V(a_r.Min()), V(a_r.Max()), a_hot ? kText : kControlBg, 0.0f, 0);
			Outline(a_dl, a_r, a_hot ? kText : (a_locked ? kAmber : kRule), a_locked && !a_hot ? 1.5f * s : 1.0f);
			const ImU32 col = a_hot ? kTextOnLight : (a_locked ? kAmber : kTextDim);
			const Vec2  c = a_r.Center();
			const float bw = 7.0f * s, bh = 6.0f * s;  // half width and height of the body
			const float bodyTop = c.y - bh * 0.35f;
			DL::AddRectFilled(a_dl, V({ c.x - bw, bodyTop }), V({ c.x + bw, bodyTop + bh * 2.0f }), col, 1.5f * s, 0);
			// keyhole
			DL::AddRectFilled(a_dl, V({ c.x - 1.0f * s, bodyTop + bh * 0.6f }), V({ c.x + 1.0f * s, bodyTop + bh * 1.3f }),
				a_hot ? kText : kControlBg, 0.0f, 0);
			// shackle: a half circle over the body; open, its right leg is lifted clear of the body
			const float r = bw * 0.68f;
			const float lift = a_locked ? 0.0f : 3.5f * s;
			const float legY = bodyTop - lift;
			const float topY = legY - 3.0f * s;
			std::array<ImVec2, 14> pts{};
			std::size_t            n = 0;
			pts[n++] = V({ c.x - r, a_locked ? bodyTop : legY + lift });
			for (int i = 0; i <= 10; ++i) {
				const float a = 3.14159265f * (1.0f - static_cast<float>(i) / 10.0f);
				pts[n++] = V({ c.x + r * std::cos(a), topY - r * std::sin(a) });
			}
			pts[n++] = V({ c.x + r, legY });
			DL::AddPolyline(a_dl, pts.data(), static_cast<int>(n), col, 0, 2.2f * s);
		}

		// An axis row: colour tag and letter (or a word), arrows, the value. Locked: arrows and value dimmed.
		void DrawRow(ImDrawList* a_dl, const Rect& a_label, const Rect& a_dec, const Rect& a_value, const Rect& a_inc, ImU32 a_tag, const char* a_name,
			const std::string& a_text, bool a_hotDec, bool a_hotInc, bool a_active, float s, bool a_locked = false)
		{
			DL::AddRectFilled(a_dl, V(a_label.Min()), V({ a_label.x + 3.0f * s, a_label.y + a_label.h }), a_tag, 0.0f, 0);
			const Rect inner{ a_label.x + 3.0f * s, a_label.y, a_label.w - 3.0f * s, a_label.h };
			if (std::strlen(a_name) == 1) {
				TextCentered(a_dl, g_fonts.bold, inner, kText, a_name, 17.0f * s);
			} else {
				TextFit(a_dl, g_fonts.bold, inner, kText, a_name, 13.0f * s, 1.0f * s, 2.0f * s);
			}
			if (a_locked) {
				for (const Rect* r : { &a_dec, &a_inc }) {
					DL::AddRectFilled(a_dl, V(r->Min()), V(r->Max()), WithAlpha(kControlBg, 0.4f), 0.0f, 0);
					Outline(a_dl, *r, WithAlpha(kRule, 0.4f));
				}
			} else {
				DrawArrow(a_dl, a_dec, true, a_hotDec, s);
				DrawArrow(a_dl, a_inc, false, a_hotInc, s);
			}
			DL::AddRectFilled(a_dl, V(a_value.Min()), V(a_value.Max()), a_active ? WithAlpha(a_tag, 0.28f) : kControlBg, 0.0f, 0);
			DL::AddLine(a_dl, V({ a_value.x, a_value.y + a_value.h - 1.0f }), V({ a_value.x + a_value.w, a_value.y + a_value.h - 1.0f }),
				a_locked ? kAmber : (a_active ? a_tag : kRule), 1.0f);
			TextFit(a_dl, g_fonts.regular, a_value, a_locked ? kTextDim : kText, a_text.c_str(), 20.0f * s, 0.4f * s, 4.0f * s);
		}

		void DrawPanel(ImDrawList* a_dl, const PanelLayout& a_l, const PanelState& a_s, std::string_view a_module, PanelAction a_hover, int a_dragAxis,
			const std::string& a_nodeName, int a_nodeCount, std::uint32_t a_form)
		{
			const float s = a_l.scale;
			// a feature switched off on this game version is said under the heading (details: the settings page);
			// just after Copy / Paste, what happened is said there instead
			std::string sub = ModuleTitle(a_module);
			if (!g_state.flash.empty() && TickMs() < g_state.flashUntil) {
				sub = g_state.flash;
			} else if (const auto off = status::OffCount()) {
				sub = std::format("{} feature{} off (see settings) \xC2\xB7 {}", off, off == 1 ? "" : "s", sub);
			}
			DrawWindow(a_dl, a_l.frame, a_l.title, "AXIS CONTROL", sub, s, a_l.experimental.x - a_l.title.x - 6.0f * s);
			DrawToggle(a_dl, a_l.experimental, "Exp", Settings::Get().showExperimental, a_hover == PanelAction::kToggleExperimental, s);

			constexpr PanelAction dec[3]{ PanelAction::kDecX, PanelAction::kDecY, PanelAction::kDecZ };
			constexpr PanelAction inc[3]{ PanelAction::kIncX, PanelAction::kIncY, PanelAction::kIncZ };
			const int             values[3]{ a_s.angles.x, a_s.angles.y, a_s.angles.z };
			for (int i = 0; i < 3; ++i) {
				const bool typing = g_state.typingAxis == i;
				const auto text = typing ? (g_state.typed.empty() ? std::string("_") : g_state.typed + "_") : std::format("{:+d}\xC2\xB0", values[i]);
				const bool locked = Locks().turn[static_cast<std::size_t>(i)];
				DrawRow(a_dl, a_l.label[i], a_l.dec[i], a_l.value[i], a_l.inc[i], kAxisColour[i], kAxisName[i], text, a_hover == dec[i],
					a_hover == inc[i], a_dragAxis == i || typing, s, locked);
				constexpr PanelAction lockAction[3]{ PanelAction::kLockX, PanelAction::kLockY, PanelAction::kLockZ };
				DrawLock(a_dl, a_l.lock[i], locked, a_hover == lockAction[i], s);
			}
			// Copy / Paste (what happened shows under the heading for a moment)
			(void)a_form;
			DrawButton(a_dl, a_l.copy, "Copy", a_hover == PanelAction::kCopy, s);
			DrawButton(a_dl, a_l.paste, g_state.clipValid ? "Paste" : "-", a_hover == PanelAction::kPaste && g_state.clipValid, s);

			DrawButton(a_dl, a_l.reset, "Reset", a_hover == PanelAction::kReset, s);
			if (a_s.restricted) {
				DrawToggle(a_dl, a_l.step, "90\xC2\xB0 lock", true, a_hover == PanelAction::kCycleStep, s);
			} else {
				DrawButton(a_dl, a_l.step, std::format("Step {}\xC2\xB0", a_s.step).c_str(), a_hover == PanelAction::kCycleStep, s);
			}
			DrawButton(a_dl, a_l.space, a_s.space == Space::kShip ? "Ship axes" : "Part axes", a_hover == PanelAction::kToggleSpace, s);
			DrawToggle(a_dl, a_l.pivot, a_s.pivotCentre ? "Pivot: centre" : "Pivot: joint", a_s.pivotCentre, a_hover == PanelAction::kTogglePivot, s);
			DrawToggle(a_dl, a_l.pivotMarker, "Show pivot", Settings::Get().showPivotMarker, a_hover == PanelAction::kTogglePivotMarker, s);

			// which attachment node is the pivot (joint pivot only)
			const bool enabled = !a_s.pivotCentre && a_nodeCount > 0;
			if (enabled) {
				DrawArrow(a_dl, a_l.nodePrev, true, a_hover == PanelAction::kPrevPivotNode, s);
				DrawArrow(a_dl, a_l.nodeNext, false, a_hover == PanelAction::kNextPivotNode, s);
			} else {
				for (const Rect* r : { &a_l.nodePrev, &a_l.nodeNext }) {
					DL::AddRectFilled(a_dl, V(r->Min()), V(r->Max()), WithAlpha(kControlBg, 0.4f), 0.0f, 0);
					Outline(a_dl, *r, WithAlpha(kRule, 0.4f));
				}
			}
			const Rect& val = a_l.nodeValue;
			const bool  chosen = enabled && a_s.pivotNode >= 0;
			DL::AddRectFilled(a_dl, V(val.Min()), V(val.Max()), kControlBg, 0.0f, 0);
			DL::AddLine(a_dl, V({ val.x, val.y + val.h - 1.0f }), V({ val.x + val.w, val.y + val.h - 1.0f }), chosen ? kAmber : kRule, 1.0f);
			const auto text = Upper(!enabled ? std::string("Node: -") : a_s.pivotNode < 0 ? std::string("Node: joint") : "Node " + a_nodeName);
			TextFit(a_dl, g_fonts.bold, val, enabled ? (chosen ? kAmber : kText) : kTextDim, text.c_str(), 13.0f * s, 1.0f * s, 5.0f * s);
		}

		float& Component(Vec3& a_v, int a_axis) { return a_axis == 0 ? a_v.x : (a_axis == 1 ? a_v.y : a_v.z); }
		float  Component(const Vec3& a_v, int a_axis) { return a_axis == 0 ? a_v.x : (a_axis == 1 ? a_v.y : a_v.z); }

		// The position window: shift X / Y / Z rows and the shift step.
		void DrawPosition(ImDrawList* a_dl, const PositionLayout& a_l, const AdvancedState& a_s, AdvancedAction a_hover, int a_dragAxis)
		{
			const float s = a_l.scale;
			DrawWindow(a_dl, a_l.frame, a_l.title, "POS CONTROL", {}, s, a_l.title.w);
			constexpr AdvancedAction dec[3]{ AdvancedAction::kShiftDecX, AdvancedAction::kShiftDecY, AdvancedAction::kShiftDecZ };
			constexpr AdvancedAction inc[3]{ AdvancedAction::kShiftIncX, AdvancedAction::kShiftIncY, AdvancedAction::kShiftIncZ };
			for (int i = 0; i < 3; ++i) {
				const bool locked = Locks().shift[static_cast<std::size_t>(i)];
				DrawRow(a_dl, a_l.label[i], a_l.dec[i], a_l.value[i], a_l.inc[i], kAxisColour[i], kAxisName[i], std::format("{:+.2f} m", Component(a_s.offset, i)),
					a_hover == dec[i], a_hover == inc[i], a_dragAxis == i, s, locked);
				constexpr AdvancedAction lockAction[3]{ AdvancedAction::kLockShiftX, AdvancedAction::kLockShiftY, AdvancedAction::kLockShiftZ };
				DrawLock(a_dl, a_l.lock[i], locked, a_hover == lockAction[i], s);
			}
			DrawButton(a_dl, a_l.reset, "Reset", a_hover == AdvancedAction::kShiftReset, s);
			DrawButton(a_dl, a_l.step, std::format("Step {:.2f}", a_s.step).c_str(), a_hover == AdvancedAction::kShiftStep, s);
			DrawToggle(a_dl, a_l.arrows, "Arrows", a_s.arrows, a_hover == AdvancedAction::kToggleArrows, s);
		}

		// The scale window: the selected part's size, and the step the arrows take.
		void DrawScale(ImDrawList* a_dl, const ScaleLayout& a_l, float a_value, float a_step, ScaleAction a_hover, bool a_locked)
		{
			const float s = a_l.scale;
			// a part with an interior while scaling those is off: the whole window greyed, and it does nothing
			DrawWindow(a_dl, a_l.frame, a_l.title, a_locked ? "" : "SCALE", {}, s, a_l.title.w);
			if (a_locked) {
				const Rect head{ a_l.title.x, a_l.title.y, a_l.title.w, 17.0f * s };
				TextFit(a_dl, g_fonts.bold, head, kTextDim, "MODULE INCOMPATIBLE FOR SCALING", 15.0f * s, 0.6f * s, 0.0f);
			}
			DrawRow(a_dl, a_l.label, a_l.dec, a_l.value, a_l.inc, a_locked ? kRule : kAmber, "S", std::format("{:.2f}x", a_value),
				!a_locked && a_hover == ScaleAction::kDec, !a_locked && a_hover == ScaleAction::kInc, false, s, a_locked);
			if (a_locked) {
				for (const Rect* r : { &a_l.reset, &a_l.step }) {
					DL::AddRectFilled(a_dl, V(r->Min()), V(r->Max()), kControlBg, 0.0f, 0);
					Outline(a_dl, *r, kRule);
					const auto label = Upper(r == &a_l.reset ? "Reset" : std::format("Step {:.2f}", a_step));
					TextFit(a_dl, g_fonts.bold, *r, kRule, label.c_str(), 13.0f * s, 1.0f * s, 5.0f * s);
				}
				// and a veil over the whole window
				DL::AddRectFilled(a_dl, V(a_l.frame.Min()), V(a_l.frame.Max()), IM_COL32(18, 22, 27, 140), 0.0f, 0);
				return;
			}
			DrawButton(a_dl, a_l.reset, "Reset", a_hover == ScaleAction::kReset, s);
			DrawButton(a_dl, a_l.step, std::format("Step {:.2f}", a_step).c_str(), a_hover == ScaleAction::kStep, s);
		}

		// Sends a new scale for the selected part to the game thread.
		void SendScale(const TargetView& a_target, float a_scale)
		{
			if (g_state.sentScaleValid && g_state.sentScaleForm == a_target.formID && std::fabs(g_state.sentScale - a_scale) < 1e-4f) {
				return;
			}
			g_state.sentScale = a_scale;
			g_state.sentScaleValid = true;
			g_state.sentScaleForm = a_target.formID;
			Command cmd;
			cmd.type = CommandType::kSetScale;
			cmd.value = a_scale;
			Runtime::Get().Enqueue(cmd);
		}

		// Colours for the right-click list's rows and the parts they tint: distinct, bright enough to see
		// on the hull.
		ImU32 PickColour(std::size_t a_i)
		{
			const auto rgb = PickRGB(a_i);
			return IM_COL32((rgb >> 16) & 0xFF, (rgb >> 8) & 0xFF, rgb & 0xFF, 255);
		}

		// The game's pointer: a solid white triangle, tip at the cursor (measured at 1440p).
		void DrawCursor(ImDrawList* a_dl, Vec2 a_at, float a_k)
		{
			const float k = a_k * 1080.0f / 1440.0f;
			const auto  P = [&](float x, float y) { return V({ a_at.x + x * k, a_at.y + y * k }); };
			DL::AddTriangleFilled(a_dl, P(0, 0), P(23, 11), P(12, 22), IM_COL32(255, 255, 255, 255));
		}

		void DrawNodeWindow(ImDrawList* a_dl, const NodeLayout& a_l, const TargetView& a_t, int a_index, const AxisAngles& a_angles, NodeAction a_hover,
			float a_floorGame)
		{
			const float s = a_l.scale;
			DrawWindow(a_dl, a_l.frame, a_l.title, "EXPERIMENTAL", a_l.rotation ? std::string("Individual Node Rotation") : std::string(), s, a_l.title.w);
			const bool any = !a_t.nodes.empty();
			if (a_l.rotation) {
			DrawArrow(a_dl, a_l.prev, true, any && a_hover == NodeAction::kPrev, s);
			DrawArrow(a_dl, a_l.next, false, any && a_hover == NodeAction::kNext, s);
			const bool turned = any && !(a_angles == AxisAngles{});
			DL::AddRectFilled(a_dl, V(a_l.value.Min()), V(a_l.value.Max()), kControlBg, 0.0f, 0);
			DL::AddLine(a_dl, V({ a_l.value.x, a_l.value.y + a_l.value.h - 1.0f }), V({ a_l.value.x + a_l.value.w, a_l.value.y + a_l.value.h - 1.0f }),
				turned ? kAmber : kRule, 1.0f);
			const auto name = any ? Upper("Node " + a_t.nodes[static_cast<std::size_t>(a_index)].name) : std::string("NO NODES");
			TextFit(a_dl, g_fonts.bold, a_l.value, turned ? kAmber : (any ? kText : kTextDim), name.c_str(), 13.0f * s, 1.0f * s, 5.0f * s);

			constexpr NodeAction dec[3]{ NodeAction::kDecX, NodeAction::kDecY, NodeAction::kDecZ };
			constexpr NodeAction inc[3]{ NodeAction::kIncX, NodeAction::kIncY, NodeAction::kIncZ };
			const int            values[3]{ a_angles.x, a_angles.y, a_angles.z };
			for (int i = 0; i < 3; ++i) {
				DrawRow(a_dl, a_l.label[i], a_l.dec[i], a_l.angle[i], a_l.inc[i], kAxisColour[i], kAxisName[i], std::format("{:+d}\xC2\xB0", values[i]),
					any && a_hover == dec[i], any && a_hover == inc[i], false, s);
			}
			DrawButton(a_dl, a_l.reset, "Reset", a_hover == NodeAction::kReset, s);
			DrawButton(a_dl, a_l.step, std::format("Step {}\xC2\xB0", Settings::Get().nodeStep).c_str(), a_hover == NodeAction::kStep, s);
			DrawToggle(a_dl, a_l.arrows, "Arrows", Settings::Get().showNodeArrows, a_hover == NodeAction::kToggleArrows, s);
			}  // node rotation rows
			// sections, each under a divider
			const auto section = [&](const Rect& a_heading, const char* a_text) {
				const float ruleY = a_heading.y - a_l.scale * 3.0f;
				DL::AddLine(a_dl, V({ a_l.frame.x + 1.0f, ruleY }), V({ a_l.frame.x + a_l.frame.w - 1.0f, ruleY }), kRule, 1.0f);
				Text(a_dl, g_fonts.bold, { a_heading.x, a_heading.y + 3.0f * s }, kTextDim, a_text, 12.5f * s, 1.2f * s);
			};
			section(a_l.pickHeading, "Right-Click Select Menu");
			DrawToggle(a_dl, a_l.pickList, "Right-click parts list", Settings::Get().pickList, a_hover == NodeAction::kTogglePickList, s);
			section(a_l.floorHeading, "Deck Control Increments");

			// R / F height step: the game's own until changed (amber once changed)
			const float floorStep = Settings::Get().floorStep;
			const bool  custom = floorStep > 0.0f;
			DrawArrow(a_dl, a_l.floorDec, true, a_hover == NodeAction::kFloorDec, s);
			DrawArrow(a_dl, a_l.floorInc, false, a_hover == NodeAction::kFloorInc, s);
			DL::AddRectFilled(a_dl, V(a_l.floorValue.Min()), V(a_l.floorValue.Max()), kControlBg, 0.0f, 0);
			DL::AddLine(a_dl, V({ a_l.floorValue.x, a_l.floorValue.y + a_l.floorValue.h - 1.0f }),
				V({ a_l.floorValue.x + a_l.floorValue.w, a_l.floorValue.y + a_l.floorValue.h - 1.0f }), custom ? kAmber : kRule, 1.0f);
			const std::string floorText = custom ? std::format("R/F {:.2f} M", floorStep) :
			                              a_floorGame > 0.0f ? std::format("R/F {:.2f} M (GAME)", a_floorGame) : std::string("R/F GAME STEP");
			TextFit(a_dl, g_fonts.bold, a_l.floorValue, custom ? kAmber : kText, floorText.c_str(), 13.0f * s, 1.0f * s, 5.0f * s);
			DrawButton(a_dl, a_l.floorReset, "Default", custom && a_hover == NodeAction::kFloorReset, s);

			// any attachment node type connects to any other: distance alone decides (needs the snap patch)
			section(a_l.rulesHeading, "Attachment Rules");
			const bool available = snap::AnyNodeTypeAvailable();
			DrawToggle(a_dl, a_l.anyNode, available ? "Any node type connects" : "Any node type (unavailable)", available && Settings::Get().anyNodeType,
				available && a_hover == NodeAction::kToggleAnyNode, s);
		}

		// An arrow on each attachment node of the selected part, the way it faces (it mates with nodes
		// facing back at it): the picked one white, ones pointed another way amber, the rest cyan.
		void DrawNodeArrows(ImDrawList* a_dl, const CameraSnapshot& a_camera, Vec2 a_display, const TargetView& a_t, int a_selected,
			const AxisAngles& a_selectedAngles)
		{
			const float k = a_display.y / 1080.0f;
			const float len = std::clamp(a_t.radius * 0.22f, 0.8f, 3.0f);
			constexpr ImU32 kNodeCyan = IM_COL32(110, 205, 235, 235);
			for (int i = 0; i < static_cast<int>(a_t.nodes.size()); ++i) {
				const auto& n = a_t.nodes[static_cast<std::size_t>(i)];
				const bool  selected = i == a_selected;
				const bool  turned = selected ? !(a_selectedAngles == AxisAngles{}) : n.turned;
				// the picked node shows its turn as set in the window (the game may not have it yet)
				const Vec3 dir = selected ? (n.frame * (OffsetMatrix(a_selectedAngles) * n.axis)).Normalized() : n.dir;
				const auto p0 = Project(a_camera, n.pos, a_display);
				const auto p1 = Project(a_camera, n.pos + dir * len, a_display);
				if (!p0.visible || !p1.visible || dir.Length() < 0.5f) {
					if (p0.visible) {
						DL::AddCircleFilled(a_dl, V(p0.px), 3.0f * k, WithAlpha(kNodeCyan, 0.6f), 10);
					}
					continue;
				}
				const ImU32 col = selected ? kText : (turned ? kAmber : kNodeCyan);
				const float t = (selected ? 3.0f : 2.0f) * k;
				const Vec2  d = p1.px - p0.px;
				const float l = std::sqrt(d.Dot(d));
				DL::AddCircleFilled(a_dl, V(p0.px), (selected ? 5.0f : 3.5f) * k, col, 12);
				if (l < 3.0f) {
					continue;  // pointing at the camera
				}
				const Vec2  u = d * (1.0f / l);
				const Vec2  nn{ -u.y, u.x };
				const float head = std::min(12.0f * k, l * 0.4f);
				DL::AddLine(a_dl, V(p0.px), V(p1.px - u * head * 0.6f), col, t);
				DL::AddTriangleFilled(a_dl, V(p1.px), V(p1.px - u * head + nn * head * 0.5f), V(p1.px - u * head - nn * head * 0.5f), col);
				if (selected) {
					DL::AddCircle(a_dl, V(p0.px), 9.0f * k, kText, 16, 1.5f * k);
				}
			}
		}

		// The six shift arrows on the selected part, in the axis colours.
		// The shift arrows on the part; a locked axis has none.
		void DrawArrows(ImDrawList* a_dl, const ArrowGeometry& a_geo, int a_hover, int a_active, float a_thickness, const std::array<bool, 3>& a_locked)
		{
			// far arrows first
			std::array<int, 3> order{ 0, 1, 2 };
			std::ranges::sort(order, [&](int a, int b) { return a_geo.axes[a].depth > a_geo.axes[b].depth; });
			for (const int k : order) {
				const auto& a = a_geo.axes[k];
				if (!a.visible || a_locked[static_cast<std::size_t>(k)]) {
					continue;
				}
				const bool  hot = k == a_active || (a_active < 0 && k == a_hover);
				const ImU32 col = hot ? kText : WithAlpha(kAxisColour[k], 0.95f);
				const float t = a_thickness * (hot ? 1.5f : 1.0f);
				const auto  half = [&](Vec2 a_from, Vec2 a_tip) {
					const Vec2  d = a_tip - a_from;
					const float len = std::sqrt(d.Dot(d));
					if (len < 2.0f) {
						return;
					}
					const Vec2  u = d * (1.0f / len);
					const Vec2  n{ -u.y, u.x };
					const float head = std::max(9.0f, t * 4.0f);
					DL::AddLine(a_dl, V(a_from), V(a_tip), col, t);
					DL::AddTriangleFilled(a_dl, V(a_tip + u * head), V(a_tip + n * (head * 0.55f)), V(a_tip - n * (head * 0.55f)), col);
				};
				half(a.plusInner, a.plusTip);
				half(a.minusInner, a.minusTip);
			}
		}

		// The point the selected part turns about: an amber target with a tag, tied to the part's middle.
		void DrawPivot(ImDrawList* a_dl, const CameraSnapshot& a_camera, Vec2 a_display, Vec3 a_center, Vec3 a_pivot,
			const std::string& a_how, float a_uiScale)
		{
			const auto p = Project(a_camera, a_pivot, a_display);
			if (!p.visible) {
				return;
			}
			const float k = a_display.y / 1080.0f;
			const auto  c = Project(a_camera, a_center, a_display);
			if (c.visible && (c.px - p.px).Dot(c.px - p.px) > 36.0f * k * k) {
				DL::AddLine(a_dl, V(c.px), V(p.px), WithAlpha(kAmber, 0.45f), 1.5f * k);
			}
			const float r = 9.0f * k;
			DL::AddCircle(a_dl, V(p.px), r + 1.5f * k, IM_COL32(0, 0, 0, 170), 24, 4.0f * k);
			DL::AddCircle(a_dl, V(p.px), r, kAmber, 24, 2.0f * k);
			DL::AddCircleFilled(a_dl, V(p.px), 2.5f * k, kAmber, 12);
			const float t = r * 1.9f;
			DL::AddLine(a_dl, V(p.px + Vec2{ -t, 0 }), V(p.px + Vec2{ -r * 0.55f, 0 }), kAmber, 2.0f * k);
			DL::AddLine(a_dl, V(p.px + Vec2{ r * 0.55f, 0 }), V(p.px + Vec2{ t, 0 }), kAmber, 2.0f * k);
			DL::AddLine(a_dl, V(p.px + Vec2{ 0, -t }), V(p.px + Vec2{ 0, -r * 0.55f }), kAmber, 2.0f * k);
			DL::AddLine(a_dl, V(p.px + Vec2{ 0, r * 0.55f }), V(p.px + Vec2{ 0, t }), kAmber, 2.0f * k);
			const float s = k * a_uiScale;
			const auto  label = a_how == "centre" ? std::string("PIVOT: CENTRE") :
			                    a_how == "node"   ? std::string("PIVOT: NODE") :
			                    a_how == "joint"  ? std::string("PIVOT: JOINT") :
			                                        std::string("PIVOT: ORIGIN");
			const Vec2 ts = TextSize(g_fonts.bold, label.c_str(), 12.0f * s, 1.2f * s);
			const Rect plate{ p.px.x + t + 4.0f * k, p.px.y - ts.y * 0.5f - 3.0f * s, ts.x + 12.0f * s, ts.y + 6.0f * s };
			DL::AddRectFilled(a_dl, V(plate.Min()), V(plate.Max()), kPanelBg, 0.0f, 0);
			DL::AddRectFilled(a_dl, V(plate.Min()), V({ plate.x + 2.0f * s, plate.y + plate.h }), kAmber, 0.0f, 0);
			Text(a_dl, g_fonts.bold, { plate.x + 7.0f * s, plate.y + 3.0f * s }, kAmber, label.c_str(), 12.0f * s, 1.2f * s);
		}

		// The debug readout and numbered part markers ([Debug] bShowOverlay=1).
		void DrawProbe(ImDrawList* a_dl, const FrameSnapshot& a_snap, Vec2 a_display, std::optional<Vec2> a_cursor)
		{
			const auto& settings = Settings::Get();
			const float s = std::max(a_display.y, 480.0f) / 1080.0f * settings.uiScale;

			// Candidate markers.
			for (const auto& c : a_snap.candidates) {
				const auto p = Project(a_snap.camera, c.position, a_display);
				if (!p.visible) {
					continue;
				}
				const bool  current = c.index == a_snap.candidateIndex;
				const ImU32 col = current ? IM_COL32(255, 235, 120, 255) : IM_COL32(120, 220, 255, 200);
				DL::AddCircle(a_dl, V(p.px), current ? 9.0f * s : 5.0f * s, col, 16, 2.0f);
				const auto label = std::to_string(c.index);
				TextShadowed(a_dl, nullptr, p.px + Vec2{ 8.0f * s, -8.0f * s }, col, label.c_str(), 13.0f * s);
			}

			// Nodes where the snap code and the drawn model disagree by more than 5 cm (diagnostics' model
			// check): a red ring each, so a misplaced node can be seen and reported.
			for (const auto& at : a_snap.nodeMismatches) {
				const auto p = Project(a_snap.camera, at, a_display);
				if (p.visible) {
					DL::AddCircle(a_dl, V(p.px), 7.0f * s, IM_COL32(235, 60, 60, 240), 16, 2.5f);
				}
			}

			// Cursor crosshair: shows where the mod thinks the cursor is.
			if (settings.showCursorCrosshair && a_cursor) {
				const Vec2  c = *a_cursor;
				const float r = 10.0f * s;
				DL::AddLine(a_dl, V(c - Vec2{ r, 0 }), V(c + Vec2{ r, 0 }), IM_COL32(255, 80, 255, 220), 1.5f);
				DL::AddLine(a_dl, V(c - Vec2{ 0, r }), V(c + Vec2{ 0, r }), IM_COL32(255, 80, 255, 220), 1.5f);
			}

			// Status block.
			std::vector<std::string> lines;
			lines.push_back(std::format("AST debug  |  menu: {}", a_snap.builderMenu));
			lines.push_back(std::format("candidates: {}  selected: {}  camera: {}/{}  apply: {}  sticky: {}",
				a_snap.candidateCount, a_snap.candidateIndex, a_snap.cameraSource, a_snap.cameraCount,
				ToString(a_snap.applyMode), a_snap.sticky ? "on" : "off"));
			if (a_snap.target.valid) {
				lines.push_back(std::format("target: {}", a_snap.target.label));
				lines.push_back(std::format("engine overwrites since last apply: {}", a_snap.overwriteCount));
			}
			if (!a_snap.lastEvent.empty()) {
				lines.push_back(a_snap.lastEvent);
			}
			lines.push_back("Numpad: 0 nearest  1/3 prev/next  * dump  / camera  - apply mode  + sticky  2/8 X  7/9 Y  4/6 Z  5 reset");

			const float px = 14.0f * s;
			Vec2        pos{ 12.0f * s, 12.0f * s };
			float       width = 0.0f;
			for (const auto& l : lines) {
				width = std::max(width, TextSize(nullptr, l.c_str(), px).x);
			}
			DL::AddRectFilled(a_dl, V(pos - Vec2{ 6, 6 }), V(pos + Vec2{ width + 6, (px + 4) * lines.size() + 4 }),
				IM_COL32(0, 0, 0, 150), 4.0f, 0);
			for (const auto& l : lines) {
				Text(a_dl, nullptr, pos, IM_COL32(220, 230, 240, 255), l.c_str(), px);
				pos.y += px + 4;
			}
		}

		// Sends the axis window's new values to the game thread.
		void SendPanel(const TargetView& a_target, const PanelState& a_requested)
		{
			// every change goes through here: a locked axis keeps the angle the part has now
			const PanelState& now = g_state.sentValid && g_state.sentForm == a_target.formID ? g_state.sent : a_target.panel;
			const PanelState  a_state = KeepLocked(now, a_requested, Locks().turn);
			if (g_state.sentValid && g_state.sentForm == a_target.formID && g_state.sent.angles == a_state.angles &&
				g_state.sent.step == a_state.step && g_state.sent.space == a_state.space && g_state.sent.pivotCentre == a_state.pivotCentre &&
				g_state.sent.pivotNode == a_state.pivotNode) {
				return;
			}
			g_state.sent = a_state;
			g_state.sentValid = true;
			g_state.sentForm = a_target.formID;
			Command cmd;
			cmd.type = CommandType::kSetPanel;
			cmd.panel = a_state;
			Runtime::Get().Enqueue(cmd);
		}

		// Sends a new shift for the selected part to the game thread.
		void SendOffset(const TargetView& a_target, Vec3 a_requested)
		{
			// a locked axis keeps the shift the part has now
			const Vec3 now = g_state.sentOffsetValid && g_state.sentOffsetForm == a_target.formID ? g_state.sentOffset : a_target.offset;
			const Vec3 a_offset = KeepLockedShift(now, a_requested, Locks().shift);
			if (g_state.sentOffsetValid && g_state.sentOffsetForm == a_target.formID && (g_state.sentOffset - a_offset).Length() < 1e-5f) {
				return;
			}
			g_state.sentOffset = a_offset;
			g_state.sentOffsetValid = true;
			g_state.sentOffsetForm = a_target.formID;
			Command cmd;
			cmd.type = CommandType::kSetOffset;
			cmd.offset = a_offset;
			Runtime::Get().Enqueue(cmd);
		}

		// Keyboard: the builder's own shortcuts that open its sub-screens (G add part, J paint, C flight
		// check) hide the controls until pressed again or Esc; Tab drops the selection. With the debug
		// overlay on, the debug keys (numpad by default) also work: step through parts, dump to the log...
		// (The builder mode read by the game thread hides the controls too; the keys react a frame sooner.)
		void PollHotkeys(const FrameSnapshot& a_snap, std::optional<Vec2> a_cursor, Vec2 a_display)
		{
			const auto& k = Settings::Get();
			if (!GameHasFocus()) {
				return;
			}
			const auto simple = [&](int vk, CommandType type) {
				if (KeyPressed(vk)) {
					Command c;
					c.type = type;
					c.cursor = a_cursor.value_or(Vec2{});
					c.display = a_display;
					Runtime::Get().Enqueue(c);
				}
			};
			if (k.showDebugOverlay) {
				simple(k.keyPrev, CommandType::kPrevCandidate);
				simple(k.keyNext, CommandType::kNextCandidate);
				simple(k.keyDump, CommandType::kDump);
				simple(k.keyCycleCamera, CommandType::kCycleCamera);
				simple(k.keyCycleApplyMode, CommandType::kCycleApplyMode);
				simple(k.keyToggleSticky, CommandType::kToggleSticky);
				if (a_cursor) {
					simple(k.keyPickNearest, CommandType::kPickNearest);
				}
			}

			// The builder's own sub-screens hide the controls until they close: G add part, J colour,
			// C flight check (each key toggles its screen); Esc closes any; Tab drops the selection.
			for (const int vk : { 'G', 'J', 'C' }) {
				if (KeyPressed(vk) && !a_snap.otherMenuOpen) {  // typing in a menu over the builder is not a shortcut
					g_state.hiddenByKey = g_state.hiddenByKey == vk ? 0 : vk;
					g_state.hiddenForm = a_snap.target.formID;
				}
			}
			if (KeyPressed(VK_ESCAPE)) {
				g_state.hiddenByKey = 0;
			}
			// The player's own key: show / hide the rotation and offset controls (until pressed again).
			// (Not in the middle of a drag: the drag's mouse release must still reach the mod.)
			if (KeyPressed(k.keyToggleControls) && !a_snap.otherMenuOpen && !g_state.hiddenByKey && !g_state.drag.Active() &&
				!g_state.arrowDrag.Active()) {
				g_state.controlsHidden = !g_state.controlsHidden;
			}
			if (KeyPressed(VK_TAB)) {
				g_state.hiddenByKey = 0;
				if (a_snap.target.valid) {
					Command c;
					c.type = CommandType::kDeselect;
					Runtime::Get().Enqueue(c);
				}
			}
			// a part picked from the add screen comes in selected: the screen has closed
			if (g_state.hiddenByKey == 'G' && a_snap.target.valid && a_snap.target.formID != g_state.hiddenForm) {
				g_state.hiddenByKey = 0;
			}

			if (!a_snap.target.valid || a_snap.otherMenuOpen || g_state.hiddenByKey || g_state.typingAxis >= 0) {
				return;
			}
			PanelState state = g_state.sentValid && g_state.sentForm == a_snap.target.formID ? g_state.sent : a_snap.target.panel;
			state.restricted = a_snap.target.panel.restricted;
			bool changed = false;
			const auto nudge = [&](int vk, PanelAction action) {
				if (KeyPressed(vk)) {
					changed |= ApplyPanelAction(state, action);
				}
			};
			nudge(k.keyRotXNeg, PanelAction::kDecX);
			nudge(k.keyRotXPos, PanelAction::kIncX);
			nudge(k.keyRotYNeg, PanelAction::kDecY);
			nudge(k.keyRotYPos, PanelAction::kIncY);
			nudge(k.keyRotZNeg, PanelAction::kDecZ);
			nudge(k.keyRotZPos, PanelAction::kIncZ);
			nudge(k.keyReset, PanelAction::kReset);
			if (changed) {
				SendPanel(a_snap.target, state);
			}
		}

		// ---------------------------------------------------------------------------------- HUD

		// Every frame while the game renders. In order:
		//   1. Nothing to do unless the builder is open and a frame of the snapshot is available.
		//   2. Left clicks the builder received are passed on (they may have selected a part).
		//   3. Mouse edges recorded by OnInput are consumed: presses start drags or press buttons, releases end
		//      them. A short right click opens the list of parts under the cursor.
		//   4. With a part selected and nothing over the builder (another menu, the add-part list, the paint
		//      screen, ship selection), the rings, arrows, node markers and windows are laid out and drawn.
		//   5. The right-click list, if open, is drawn on top; then the cursor (see DrawCursor).
		//   6. g_wantMouse tells OnInput whether the next press belongs to the mod.
		void DrawHudFrame()
		{
			const auto& settings = Settings::Get();

			// Fallback when SFSE has no task interface: drive the game-side tick from here.
			if (!SFSE::GetTaskInterface()) {
				Runtime::Get().Tick();
			}

			const FrameSnapshot snap = Runtime::Get().Snapshot();
			if (!snap.builderOpen) {
				g_state.hiddenByKey = 0;  // a sub-screen open when the builder closed is gone with it
				g_state.drag.End();
				g_state.arrowDrag.End();
				g_state.pickOpen = false;
				g_wantMouse.store(false, std::memory_order_release);
				return;
			}

			auto* io = ImGuiMCP::GetIO();
			if (!io) {
				return;
			}
			const Vec2  display{ io->DisplaySize.x, io->DisplaySize.y };
			const auto  cursor = Cursor(display);
			ImDrawList* dl = ImGuiMCP::GetForegroundDrawList();
			if (!dl || display.x < 1.0f || display.y < 1.0f) {
				return;
			}

			RefreshFonts();
			RefreshAxisColours();
			PollHotkeys(snap, cursor, display);

			// A click the builder received: follow the part the player selected.
			if (const int clicks = g_gameClicks.load(std::memory_order_acquire); clicks != g_gameClicksSeen) {
				g_gameClicksSeen = clicks;
				if (cursor) {
					Command c;
					c.type = CommandType::kClick;
					c.cursor = *cursor;
					c.display = display;
					Runtime::Get().Enqueue(c);
				}
			}

			// Consume mouse edges recorded by the input listener.
			const int presses = g_pressCount.load(std::memory_order_acquire);
			const int releases = g_releaseCount.load(std::memory_order_acquire);
			bool       pressed = presses != g_state.pressesSeen;
			const bool released = releases != g_state.releasesSeen;
			g_state.pressesSeen = presses;
			g_state.releasesSeen = releases;

			bool wantMouse = false;

			// Right-click (a short press that did not orbit the camera): list every module under the
			// cursor. The list is answered by the game thread a frame later.
			{
				const int rp = g_rightPresses.load(std::memory_order_acquire);
				const int rr = g_rightReleases.load(std::memory_order_acquire);
				if (rp != g_state.rightPressesSeen) {
					g_state.rightPressesSeen = rp;
					g_state.rightPressAt = cursor ? *cursor : Vec2{};
					g_state.rightPressMs = ::GetTickCount64();
				}
				if (rr != g_state.rightReleasesSeen) {
					g_state.rightReleasesSeen = rr;
					if (cursor && (*cursor - g_state.rightPressAt).Length() < 6.0f * display.y / 1080.0f &&
						::GetTickCount64() - g_state.rightPressMs < 450 && !snap.otherMenuOpen && settings.pickList) {
						Command c;
						c.type = CommandType::kListUnderCursor;
						c.cursor = *cursor;
						c.display = display;
						Runtime::Get().Enqueue(c);
					}
				}
				if (snap.pickListSerial != g_state.pickSerialSeen) {
					g_state.pickSerialSeen = snap.pickListSerial;
					g_state.pickOpen = true;
					g_state.pickAt = snap.pickListAt;
					g_state.pickItems = snap.pickList;
				}
			}
			// the open list takes the next left press: a row picks that module, anywhere else closes it
			const float pickPx = 15.0f * settings.uiScale * display.y / 1080.0f;
			const float pickRow = pickPx + 10.0f * settings.uiScale * display.y / 1080.0f;
			Rect        pickRect;
			int         pickHover = -1;
			if (snap.otherMenuOpen) {
				g_state.pickOpen = false;  // the add-part list or another menu took over
			}
			if (g_state.pickOpen) {
				float width = TextSize(g_fonts.bold, "PART SELECTION", pickPx * 0.8f, 1.0f).x;
				for (const auto& item : g_state.pickItems) {
					width = std::max(width, TextSize(g_fonts.regular, item.label.c_str(), pickPx).x + pickPx * 2.2f);
				}
				const float rows = static_cast<float>(std::max<std::size_t>(g_state.pickItems.size(), 1));
				pickRect = { g_state.pickAt.x + 8.0f, g_state.pickAt.y + 8.0f, width + 24.0f, pickRow * (rows + 1.0f) + 8.0f };
				pickRect.x = std::min(pickRect.x, display.x - pickRect.w - 4.0f);
				pickRect.y = std::min(pickRect.y, display.y - pickRect.h - 4.0f);
				if (cursor) {
					for (std::size_t i = 0; i < g_state.pickItems.size(); ++i) {
						const Rect row{ pickRect.x + 4.0f, pickRect.y + 4.0f + pickRow * static_cast<float>(i + 1), pickRect.w - 8.0f, pickRow };
						if (row.Contains(*cursor)) {
							pickHover = static_cast<int>(i);
						}
					}
				}
				if (pressed) {
					if (pickHover >= 0) {
						Command c;
						c.type = CommandType::kSelectFormID;
						c.formID = g_state.pickItems[static_cast<std::size_t>(pickHover)].formID;
						c.display = display;
						c.avoidMin = pickRect.Min();
						c.avoidMax = pickRect.Max();
						Runtime::Get().Enqueue(c);
					}
					g_state.pickOpen = false;
					pressed = false;  // this press was the list's
				}
			}
			// the game thread highlights the listed parts: tell it which row is hovered, and when the list goes
			{
				const std::uint32_t hoverForm = g_state.pickOpen && pickHover >= 0 ? g_state.pickItems[static_cast<std::size_t>(pickHover)].formID : 0;
				if (g_state.pickOpen && hoverForm != g_state.pickHoverSent) {
					g_state.pickHoverSent = hoverForm;
					Command c;
					c.type = CommandType::kPickHover;
					c.formID = hoverForm;
					Runtime::Get().Enqueue(c);
				}
				if (g_state.pickWasOpen && !g_state.pickOpen) {
					Command c;
					c.type = CommandType::kPickClose;  // (a pick clears them itself; this covers closing without one)
					Runtime::Get().Enqueue(c);
					g_state.pickHoverSent = 0;
				}
				g_state.pickWasOpen = g_state.pickOpen;
			}

			// Nothing over the builder's own menus and sub-screens, nor without a selection.
			const bool hidden = snap.otherMenuOpen || g_state.hiddenByKey != 0;
			if (snap.target.valid && !hidden) {
				const TargetView& t = snap.target;
				PanelState        state = g_state.sentValid && g_state.sentForm == t.formID ? g_state.sent : t.panel;
				state.restricted = t.panel.restricted;

				// Rings
				GizmoGeometry   geo;
				RingHit         hit;
				const AxisLocks locks = Locks();
				// the toggle key hides the rotation and offset controls: rings, shift arrows and both windows
				const bool showControls = !g_state.controlsHidden;
				if (settings.showRings && showControls) {
					GizmoInput in;
					in.center = t.center;
					in.radius = t.radius * settings.ringScale;
					in.frames = GimbalFrames(t.parentWorld, t.originalLocal, state.angles, state.space);
					in.camera = snap.camera;
					in.display = display;
					geo = BuildGizmo(in, 96);
					if (cursor && !g_state.drag.Active()) {
						hit = HitTestRings(geo, *cursor, 10.0f * display.y / 1080.0f);
						if (hit.axis >= 0 && locks.turn[static_cast<std::size_t>(hit.axis)]) {
							hit = {};  // a locked ring cannot be grabbed
						}
					}
				}

				// The windows: axis and position always (with the value panel on), experimental on request
				const bool     windows = settings.showPanel && showControls;
				ControlsLayout controls{};
				PanelAction    hover = PanelAction::kNone;
				AdvancedAction posHover = AdvancedAction::kNone;
				ScaleAction    scaleHover = ScaleAction::kNone;
				NodeAction     nodeHover = NodeAction::kNone;
				if (windows) {
					// the experimental window holds the node controls (the snap sensitivity window is retired)
					controls = LayoutControls({ settings.panelX, settings.panelY }, display, settings.uiScale, false, settings.dockPanels,
						settings.showExperimental, settings.nodeRotation);
					if (cursor) {
						hover = HitPanel(controls.axis, *cursor);
						posHover = HitPosition(controls.position, *cursor);
						scaleHover = HitScale(controls.size, *cursor);
						// a locked row's arrows and value box do nothing
						const auto turnLocked = [&](PanelAction a, PanelAction d, PanelAction i, PanelAction e, int k) {
							return (a == d || a == i || a == e) && locks.turn[static_cast<std::size_t>(k)];
						};
						if (turnLocked(hover, PanelAction::kDecX, PanelAction::kIncX, PanelAction::kEditX, 0) ||
							turnLocked(hover, PanelAction::kDecY, PanelAction::kIncY, PanelAction::kEditY, 1) ||
							turnLocked(hover, PanelAction::kDecZ, PanelAction::kIncZ, PanelAction::kEditZ, 2)) {
							hover = PanelAction::kBackground;
						}
						const auto shiftLocked = [&](AdvancedAction a, AdvancedAction d, AdvancedAction i, int k) {
							return (a == d || a == i) && locks.shift[static_cast<std::size_t>(k)];
						};
						if (shiftLocked(posHover, AdvancedAction::kShiftDecX, AdvancedAction::kShiftIncX, 0) ||
							shiftLocked(posHover, AdvancedAction::kShiftDecY, AdvancedAction::kShiftIncY, 1) ||
							shiftLocked(posHover, AdvancedAction::kShiftDecZ, AdvancedAction::kShiftIncZ, 2)) {
							posHover = AdvancedAction::kBackground;
						}
						if (controls.showNodes) {
							nodeHover = HitNode(controls.node, *cursor);
						}
					}
				}
				// the node picked in the node window, and its turn (as sent, until the game has it)
				if (g_state.nodeForm != t.formID) {
					g_state.nodeForm = t.formID;
					g_state.nodeIndex = 0;
					g_state.sentNodeValid = false;
				}
				const int nodeCount = static_cast<int>(t.nodes.size());
				g_state.nodeIndex = nodeCount ? std::clamp(g_state.nodeIndex, 0, nodeCount - 1) : 0;
				AxisAngles nodeAngles = nodeCount ? t.nodes[static_cast<std::size_t>(g_state.nodeIndex)].angles : AxisAngles{};
				if (g_state.sentNodeValid && g_state.sentNodeIndex == g_state.nodeIndex) {
					if (nodeAngles == g_state.sentNodeAngles) {
						g_state.sentNodeValid = false;  // the game has it
					} else {
						nodeAngles = g_state.sentNodeAngles;
					}
				}
				const AdvancedAction advHover = posHover;
				AdvancedState        adv;
				adv.offset = g_state.sentOffsetValid && g_state.sentOffsetForm == t.formID ? g_state.sentOffset : t.offset;
				adv.step = settings.shiftStep;
				adv.arrows = settings.showShiftArrows && showControls;
				// the part's scale (as sent, until the game has it)
				float scale = t.scale;
				if (g_state.sentScaleValid && g_state.sentScaleForm == t.formID) {
					if (std::fabs(t.scale - g_state.sentScale) < 1e-4f) {
						g_state.sentScaleValid = false;
					} else {
						scale = g_state.sentScale;
					}
				}

				// Shift arrows on the part
				ArrowGeometry arrows;
				int           arrowHit = -1;
				if (adv.arrows) {
					const float r = t.radius * settings.ringScale;
					arrows = BuildArrows(t.center, r * 1.08f, r * 1.6f, snap.camera, display);
					if (cursor && !g_state.arrowDrag.Active() && !g_state.drag.Active() && hover == PanelAction::kNone && advHover == AdvancedAction::kNone) {
						arrowHit = HitTestArrows(arrows, *cursor, 10.0f * display.y / 1080.0f);
						if (arrowHit >= 0 && locks.shift[static_cast<std::size_t>(arrowHit)]) {
							arrowHit = -1;  // a locked shift arrow cannot be grabbed
						}
					}
				}
				if (arrowHit >= 0) {
					hit = {};  // the arrow wins where it crosses a ring
				}

				wantMouse = g_state.drag.Active() || g_state.arrowDrag.Active() || hit.axis >= 0 || arrowHit >= 0 || hover != PanelAction::kNone ||
				            advHover != AdvancedAction::kNone || nodeHover != NodeAction::kNone || scaleHover != ScaleAction::kNone;

				// Typing in a value box: what was typed since last frame; Enter puts it on the part, Esc (or
				// another part) drops it.
				if (g_state.typingAxis >= 0 && g_state.typingForm != t.formID) {
					StopTyping();
				}
				if (g_state.typingAxis >= 0) {
					std::string keys;
					{
						std::scoped_lock lock(g_typedLock);
						keys.swap(g_typedKeys);
					}
					for (const char c : keys) {
						if (c == '\x1b') {
							StopTyping();
							break;
						}
						if (c == '\b') {
							if (!g_state.typed.empty()) {
								g_state.typed.pop_back();
							}
						} else if (c == '\n') {
							if (const auto deg = ParseTypedAngle(g_state.typed)) {
								ApplyTypedAngle(state, static_cast<Axis>(g_state.typingAxis), *deg);
								SendPanel(t, state);
							}
							StopTyping();
							break;
						} else if (c == '-') {
							g_state.typed = g_state.typed.starts_with('-') ? g_state.typed.substr(1) : "-" + g_state.typed;
						} else if (g_state.typed.size() < 4) {
							g_state.typed.push_back(c);
						}
					}
				}

				// Press handling
				if (pressed && cursor) {
					// a click anywhere else ends typing (what was typed is dropped)
					const bool onTypedBox = (hover == PanelAction::kEditX && g_state.typingAxis == 0) ||
					                        (hover == PanelAction::kEditY && g_state.typingAxis == 1) ||
					                        (hover == PanelAction::kEditZ && g_state.typingAxis == 2);
					if (g_state.typingAxis >= 0 && !onTypedBox) {
						StopTyping();
					}
					if (hover == PanelAction::kEditX || hover == PanelAction::kEditY || hover == PanelAction::kEditZ) {
						if (!onTypedBox) {
							g_state.typingAxis = hover == PanelAction::kEditX ? 0 : hover == PanelAction::kEditY ? 1 : 2;
							g_state.typingForm = t.formID;
							g_state.typed.clear();
							{
								std::scoped_lock lock(g_typedLock);
								g_typedKeys.clear();
							}
							g_typing.store(true, std::memory_order_release);
						}
					} else if (hover == PanelAction::kLockX || hover == PanelAction::kLockY || hover == PanelAction::kLockZ) {
						ToggleLock(false, hover == PanelAction::kLockX ? 0 : hover == PanelAction::kLockY ? 1 : 2);
					} else if (advHover == AdvancedAction::kLockShiftX || advHover == AdvancedAction::kLockShiftY || advHover == AdvancedAction::kLockShiftZ) {
						ToggleLock(true, advHover == AdvancedAction::kLockShiftX ? 0 : advHover == AdvancedAction::kLockShiftY ? 1 : 2);
					} else if (hover == PanelAction::kCopy) {
						g_state.clipValid = true;
						g_state.clipPanel = state;
						g_state.clipOffset = adv.offset;
						g_state.clipScale = scale;
						g_state.clipLabel = t.label;
						Flash("Copied");
					} else if (hover == PanelAction::kPaste) {
						if (g_state.clipValid) {
							PanelState next = state;
							next.angles = g_state.clipPanel.angles;
							next.space = g_state.clipPanel.space;
							next.pivotCentre = g_state.clipPanel.pivotCentre;
							next.step = g_state.clipPanel.step;
							next.pivotNode = -1;  // node indices are each part's own
							SendPanel(t, next);
							state = next;
							adv.offset = g_state.clipOffset;
							SendOffset(t, adv.offset);
							scale = g_state.clipScale;
							SendScale(t, scale);
							Flash("Pasted");
						}
					} else if (hover == PanelAction::kToggleExperimental) {
						auto& w = Settings::Get();
						w.showExperimental = !w.showExperimental;
						w.Save();
					} else if (hover == PanelAction::kPrevPivotNode || hover == PanelAction::kNextPivotNode) {
						if (!state.pivotCentre && t.pivotNodeCount > 0) {
							int v = state.pivotNode + (hover == PanelAction::kNextPivotNode ? 1 : -1);
							if (v >= t.pivotNodeCount) {
								v = -1;  // after the last node: back to the joint it hangs on
							} else if (v < -1) {
								v = t.pivotNodeCount - 1;
							}
							state.pivotNode = v;
							SendPanel(t, state);
						}
					} else if (nodeHover != NodeAction::kNone && nodeHover != NodeAction::kBackground) {
						auto&        w = Settings::Get();
						const Axis   axes[3]{ Axis::kX, Axis::kY, Axis::kZ };
						AxisAngles   next = nodeAngles;
						bool         send = false;
						switch (nodeHover) {
						case NodeAction::kPrev:
						case NodeAction::kNext:
							if (nodeCount) {
								g_state.nodeIndex = (g_state.nodeIndex + (nodeHover == NodeAction::kNext ? 1 : nodeCount - 1)) % nodeCount;
							}
							break;
						case NodeAction::kDecX:
						case NodeAction::kIncX:
						case NodeAction::kDecY:
						case NodeAction::kIncY:
						case NodeAction::kDecZ:
						case NodeAction::kIncZ:
							{
								const int k = (static_cast<int>(nodeHover) - static_cast<int>(NodeAction::kDecX)) / 2;
								const int dir = (static_cast<int>(nodeHover) - static_cast<int>(NodeAction::kDecX)) % 2 ? 1 : -1;
								next = Nudge(next, axes[k], dir, w.nodeStep);
								send = nodeCount > 0;
							}
							break;
						case NodeAction::kReset:
							next = {};
							send = nodeCount > 0;
							break;
						case NodeAction::kStep:
							w.nodeStep = w.nodeStep == 90 ? 45 : w.nodeStep == 45 ? 15 : w.nodeStep == 15 ? 5 : 90;
							w.Save();
							break;
						case NodeAction::kToggleArrows:
							w.showNodeArrows = !w.showNodeArrows;
							w.Save();
							break;
						case NodeAction::kTogglePickList:
							w.pickList = !w.pickList;
							w.Save();
							break;
						case NodeAction::kToggleAnyNode:
							if (snap::AnyNodeTypeAvailable()) {
								w.anyNodeType = !w.anyNodeType;
								w.Save();
								Flash(w.anyNodeType ? "Any node type: on" : "Any node type: off");
							}
							break;
						case NodeAction::kFloorDec:
						case NodeAction::kFloorInc:
							{
								// from the game's own step (measured, else 1 m) on the first click
								const float from = w.floorStep > 0.0f ? w.floorStep : snap.floorStepGame > 0.0f ? snap.floorStepGame : 1.0f;
								const float by = nodeHover == NodeAction::kFloorInc ? Settings::kFloorStepIncrement : -Settings::kFloorStepIncrement;
								const float to = std::round((from + by) / Settings::kFloorStepIncrement) * Settings::kFloorStepIncrement;
								w.floorStep = std::clamp(to, Settings::kFloorStepMin, Settings::kFloorStepMax);
								w.Save();
							}
							break;
						case NodeAction::kFloorReset:
							w.floorStep = 0.0f;
							w.Save();
							break;
						default:
							break;
						}
						if (send && !(next == nodeAngles)) {
							g_state.sentNodeValid = true;
							g_state.sentNodeIndex = g_state.nodeIndex;
							g_state.sentNodeAngles = next;
							nodeAngles = next;
							Command c;
							c.type = CommandType::kSetNodeTurn;
							c.node = g_state.nodeIndex;
							c.nodeAngles = next;
							Runtime::Get().Enqueue(c);
						}
						if (nodeCount && (nodeHover == NodeAction::kPrev || nodeHover == NodeAction::kNext)) {
							nodeAngles = t.nodes[static_cast<std::size_t>(g_state.nodeIndex)].angles;
							g_state.sentNodeValid = false;
						}
					} else if (scaleHover != ScaleAction::kNone && scaleHover != ScaleAction::kBackground && !t.scaleLocked) {
						switch (scaleHover) {
						case ScaleAction::kDec:
						case ScaleAction::kInc:
							scale = StepScale(scale, g_state.scaleStep, scaleHover == ScaleAction::kInc ? 1 : -1);
							SendScale(t, scale);
							break;
						case ScaleAction::kReset:
							scale = 1.0f;
							SendScale(t, scale);
							break;
						case ScaleAction::kStep:
							g_state.scaleStep = NextScaleStep(g_state.scaleStep);
							break;
						default:
							break;
						}
					} else if (hover == PanelAction::kTogglePivotMarker) {
						auto& w = Settings::Get();
						w.showPivotMarker = !w.showPivotMarker;
						w.Save();
					} else if (hover != PanelAction::kNone && hover != PanelAction::kBackground) {
						if (ApplyPanelAction(state, hover) || hover == PanelAction::kCycleStep ||
							hover == PanelAction::kToggleSpace || hover == PanelAction::kTogglePivot) {
							SendPanel(t, state);
						}
					} else if (advHover != AdvancedAction::kNone && advHover != AdvancedAction::kBackground) {
						const AdvancedState before = adv;
						if (ApplyAdvancedAction(adv, advHover)) {
							SendOffset(t, adv.offset);
						}
						if (adv.step != before.step || adv.arrows != before.arrows) {
							auto& w = Settings::Get();
							w.shiftStep = adv.step;
							w.showShiftArrows = adv.arrows;
							w.Save();
						}
					} else if (arrowHit >= 0) {
						g_state.arrowDrag.Begin(arrowHit, *cursor, arrows.axes[arrowHit].pxPerMetre, Component(adv.offset, arrowHit));
					} else if (hit.axis >= 0) {
						g_state.drag.Begin(hit.axis, *cursor, hit.tangent, geo.screenRadius,
							state.angles[static_cast<Axis>(hit.axis)]);
					}
				}
				if (g_state.drag.Active() && cursor) {
					const int value = g_state.drag.Update(*cursor, EffectiveStep(state));
					auto&     slot = state.angles[static_cast<Axis>(g_state.drag.ActiveAxis())];
					if (value != slot) {
						slot = value;
						SendPanel(t, state);
					}
				}
				if (g_state.arrowDrag.Active() && cursor) {
					const float value = g_state.arrowDrag.Update(*cursor, adv.step, kMaxShift);
					float&      slot = Component(adv.offset, g_state.arrowDrag.ActiveAxis());
					if (std::fabs(value - slot) > 1e-5f) {
						slot = value;
						SendOffset(t, adv.offset);
					}
				}
				const int   dragAxis = g_state.drag.Active() ? g_state.drag.ActiveAxis() : -1;
				const int   shiftAxis = g_state.arrowDrag.Active() ? g_state.arrowDrag.ActiveAxis() : -1;
				if (released || !g_leftDown.load(std::memory_order_acquire)) {
					g_state.drag.End();
					g_state.arrowDrag.End();
				}

				if (geo.valid) {
					DrawRings(dl, geo, hit.axis, dragAxis, settings.ringThickness * display.y / 1080.0f, locks.turn);
				}
				if (arrows.valid) {
					DrawArrows(dl, arrows, arrowHit, shiftAxis, settings.ringThickness * display.y / 1080.0f, locks.shift);
				}
				if (settings.showExperimental && settings.nodeRotation && settings.showNodeArrows && windows) {
					DrawNodeArrows(dl, snap.camera, display, t, g_state.nodeIndex, nodeAngles);
				}
				if (settings.showPivotMarker && t.hasPivot) {
					DrawPivot(dl, snap.camera, display, t.center, t.pivot, t.pivotHow, settings.uiScale);
				}
				if ((dragAxis >= 0 || shiftAxis >= 0) && cursor) {
					// value plate beside the cursor
					const int   axis = dragAxis >= 0 ? dragAxis : shiftAxis;
					const float k = display.y / 1080.0f * settings.uiScale;
					const auto  txt = dragAxis >= 0 ? std::format("{}  {:+d}\xC2\xB0", kAxisName[axis], state.angles[static_cast<Axis>(axis)]) :
					                                  std::format("{}  {:+.2f} m", kAxisName[axis], Component(adv.offset, axis));
					const Vec2 ts = TextSize(g_fonts.regular, txt.c_str(), 18.0f * k, 0.6f * k);
					const Rect plate{ cursor->x + 18.0f * k, cursor->y + 12.0f * k, ts.x + 20.0f * k, ts.y + 10.0f * k };
					DL::AddRectFilled(dl, V(plate.Min()), V(plate.Max()), kPanelBg, 0.0f, 0);
					DL::AddRectFilled(dl, V(plate.Min()), V({ plate.x + 3.0f * k, plate.y + plate.h }), kAxisColour[axis], 0.0f, 0);
					Text(dl, g_fonts.regular, { plate.x + 12.0f * k, plate.y + 5.0f * k }, kText, txt.c_str(), 18.0f * k, 0.6f * k);
				}
				if (windows) {
					DrawPanel(dl, controls.axis, state, t.label, hover, dragAxis, t.pivotNodeName, t.pivotNodeCount, t.formID);
					DrawPosition(dl, controls.position, adv, posHover, shiftAxis);
					DrawScale(dl, controls.size, scale, g_state.scaleStep, scaleHover, t.scaleLocked);
					if (controls.showNodes) {
						DrawNodeWindow(dl, controls.node, t, g_state.nodeIndex, nodeAngles, nodeHover, snap.floorStepGame);
					}
				}
			} else {
				g_state.drag.End();
				g_state.arrowDrag.End();
				if (g_state.typingAxis >= 0) {
					StopTyping();  // no part, or the builder's own screens: keys go back to the builder
				}
			}

			if (g_state.pickOpen) {
				wantMouse = true;  // the list takes the next press
				DL::AddRectFilled(dl, V(pickRect.Min()), V(pickRect.Max()), kPanelBg, 0.0f, 0);
				Outline(dl, pickRect, kRule);
				Text(dl, g_fonts.bold, { pickRect.x + 12.0f, pickRect.y + 4.0f + (pickRow - pickPx * 0.8f) * 0.5f }, kTextDim, "PART SELECTION", pickPx * 0.8f, 1.0f);
				if (g_state.pickItems.empty()) {
					Text(dl, g_fonts.regular, { pickRect.x + 12.0f, pickRect.y + 4.0f + pickRow + (pickRow - pickPx) * 0.5f }, kTextDim, "Nothing here", pickPx);
				}
				for (std::size_t i = 0; i < g_state.pickItems.size(); ++i) {
					const auto& item = g_state.pickItems[i];
					const Rect  row{ pickRect.x + 4.0f, pickRect.y + 4.0f + pickRow * static_cast<float>(i + 1), pickRect.w - 8.0f, pickRow };
					const bool  hot = static_cast<int>(i) == pickHover;
					if (hot) {
						DL::AddRectFilled(dl, V(row.Min()), V(row.Max()), kText, 0.0f, 0);
					}
					// the row's colour: a swatch, matching the part's tint
					const float sw = pickPx * 0.55f;
					const Vec2  swAt{ row.x + 6.0f, row.y + (row.h - sw) * 0.5f };
					DL::AddRectFilled(dl, V(swAt), V(swAt + Vec2{ sw, sw }), PickColour(i), 0.0f, 0);
					if (item.selected) {
						Outline(dl, Rect{ swAt.x - 2.0f, swAt.y - 2.0f, sw + 4.0f, sw + 4.0f }, kAmber);
					}
					Text(dl, g_fonts.regular, { swAt.x + sw + pickPx * 0.5f, row.y + (row.h - pickPx) * 0.5f }, hot ? kTextOnLight : kText, item.label.c_str(), pickPx);
				}
			}
			g_wantMouse.store(wantMouse, std::memory_order_release);
			RunSyntheticClick(snap, display);

			// The game draws its cursor before the mod's controls: over them, draw one on top.
			if (cursor && (wantMouse || g_state.drag.Active() || g_state.arrowDrag.Active())) {
				DrawCursor(dl, *cursor, display.y / 1080.0f);
			}

			if (settings.showDebugOverlay) {
				DrawProbe(dl, snap, display, cursor);
			}
		}

		// ---------------------------------------------------------------------------------- input

		// A part picked from the list is clicked for the builder (it selects what is clicked): the pointer
		// jumps to a spot where that part is in front, presses and releases over two frames, and comes back.
		std::atomic<bool> g_synthClicking{ false };

		// The HUD element SFSE Menu Framework calls every frame: DrawHudFrame, timed with diagnostics on
		// (the render thread's own summary goes to the log every 10 s).
		void __stdcall DrawHud()
		{
			static core::Profiler s_prof;
			static std::uint64_t  s_reportMs = 0;
			if (!Settings::Get().diagnostics) {
				DrawHudFrame();
				return;
			}
			{
				core::Profiler::Timer t(&s_prof, "overlay");
				DrawHudFrame();
			}
			s_prof.Frame();
			const auto now = ::GetTickCount64();
			if (now - s_reportMs > 10000) {
				s_reportMs = now;
				REX::INFO("{}", s_prof.Report("Perf, render thread, ms"));
			}
		}

		// Makes the builder select a part picked from the right-click list: the game thread has found a spot
		// where that part is in front; the real mouse is moved there, clicked (press and release on separate
		// frames, as the game reads input once a frame) and moved back. While this runs, OnInput lets the clicks
		// through to the builder.
		void RunSyntheticClick(const FrameSnapshot& a_snap, Vec2 a_display)
		{
			static int   seen = 0;
			static int   step = -1;
			static POINT home{};
			if (step < 0) {
				if (a_snap.synthClickSerial == seen) {
					return;
				}
				seen = a_snap.synthClickSerial;
				const HWND hwnd = GameWindow();
				RECT       rc{};
				if (!hwnd || !GameHasFocus() || !::GetClientRect(hwnd, &rc) || !::GetCursorPos(&home)) {
					return;
				}
				POINT to{ static_cast<LONG>(a_snap.synthClickAt.x * static_cast<float>(rc.right - rc.left) / a_display.x),
					static_cast<LONG>(a_snap.synthClickAt.y * static_cast<float>(rc.bottom - rc.top) / a_display.y) };
				::ClientToScreen(hwnd, &to);
				g_synthClicking.store(true, std::memory_order_release);
				::SetCursorPos(to.x, to.y);
				step = 0;
				return;
			}
			INPUT in{};
			in.type = INPUT_MOUSE;
			switch (step) {
			case 0:
				in.mi.dwFlags = MOUSEEVENTF_LEFTDOWN;
				::SendInput(1, &in, sizeof(in));
				break;
			case 1:
				in.mi.dwFlags = MOUSEEVENTF_LEFTUP;
				::SendInput(1, &in, sizeof(in));
				break;
			case 3:
				::SetCursorPos(home.x, home.y);
				g_synthClicking.store(false, std::memory_order_release);
				step = -1;
				return;
			default:
				break;
			}
			++step;
		}

		// Game input thread: every input event, before the game sees it. Returning true keeps it from the game.
		bool __stdcall OnInput(RE::InputEvent* a_event)
		{
			if (!a_event || !Runtime::Get().BuilderOpen()) {
				return false;
			}

			// Typing an angle: every key goes to the value box, none to the builder.
			if (g_typing.load(std::memory_order_acquire) && a_event->eventType == RE::InputEvent::EventType::kButton &&
				a_event->deviceType == RE::InputEvent::DeviceType::kKeyboard) {
				const auto* key = static_cast<const RE::ButtonEvent*>(a_event);
				if (key->value > 0.0f && key->heldDownSecs == 0.0f) {
					if (const char c = TypedChar(key->idCode)) {
						std::scoped_lock lock(g_typedLock);
						if (g_typedKeys.size() < 32) {
							g_typedKeys.push_back(c);
						}
					}
				}
				return true;
			}

			if (a_event->eventType == RE::InputEvent::EventType::kButton &&
				a_event->deviceType == RE::InputEvent::DeviceType::kMouse) {
				const auto* button = static_cast<const RE::ButtonEvent*>(a_event);

				const bool edge = button->heldDownSecs == 0.0f || button->value == 0.0f;
				if (edge && Settings::Get().diagnostics && g_loggedMouseEvents.fetch_add(1) < 40) {
					REX::INFO("Mouse button {}: idCode {}", button->value > 0.0f ? "down" : "up", button->idCode);
				}
				if (button->idCode == 1) {  // right button: noted for the parts list, passed on (it orbits the camera)
					const bool down = button->value > 0.0f;
					const bool was = g_rightDown.exchange(down, std::memory_order_acq_rel);
					if (down && !was) {
						g_rightPresses.fetch_add(1, std::memory_order_acq_rel);
					} else if (!down && was) {
						g_rightReleases.fetch_add(1, std::memory_order_acq_rel);
					}
					return false;
				}
				if (button->idCode != 0) {  // otherwise left button only
					return false;
				}

				const bool down = button->value > 0.0f;
				const bool wasDown = g_leftDown.exchange(down, std::memory_order_acq_rel);
				if (down && !wasDown) {
					if (g_wantMouse.load(std::memory_order_acquire) && !g_synthClicking.load(std::memory_order_acquire)) {
						g_captured.store(true, std::memory_order_release);
						g_pressCount.fetch_add(1, std::memory_order_acq_rel);
						return true;
					}
					Runtime::Get().NoteMouseEdge();  // the builder got this press
					return false;
				}
				if (g_captured.load(std::memory_order_acquire)) {
					if (!down && wasDown) {
						g_captured.store(false, std::memory_order_release);
						g_releaseCount.fetch_add(1, std::memory_order_acq_rel);
					}
					return true;  // the builder never sees a press it did not get the start of
				}
				if (down != wasDown) {
					Runtime::Get().NoteMouseEdge();  // the builder got this press/release
				}
				if (!down && wasDown) {
					g_gameClicks.fetch_add(1, std::memory_order_acq_rel);  // the builder got this click
				}
				return false;
			}

			// While dragging a ring, stop the builder from orbiting the camera.
			if (a_event->eventType == RE::InputEvent::EventType::kMouseMove && g_captured.load(std::memory_order_acquire)) {
				return true;
			}
			return false;
		}
	}

	// Adds the mod to SFSE Menu Framework: its section and settings page, the HUD element (DrawHud) and
	// the input listener (OnInput). Without the framework the mod still loads, but shows nothing.
	bool Register()
	{
		if (!SFSEMenuFramework::IsInstalled()) {
			REX::WARN("SFSE Menu Framework not found: rings, panel and settings page are unavailable");
			return false;
		}
		SFSEMenuFramework::SetSection(std::string(kModName));
		SFSEMenuFramework::AddSectionItem("Settings", &DrawSettingsPage);

		if (!g_hud) {
			g_hud = SFSEMenuFramework::AddHudElement(&DrawHud);
		}
		if (!g_input) {
			g_input = SFSEMenuFramework::AddInputEvent(&OnInput);
		}
		REX::INFO("SFSE Menu Framework: hud {}, input {}", g_hud ? "ok" : "FAILED", g_input ? "ok" : "FAILED");
		return g_hud != nullptr;
	}
}
