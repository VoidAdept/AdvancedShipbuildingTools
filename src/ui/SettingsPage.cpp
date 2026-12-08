// SettingsPage.cpp -- the mod's page in SFSE Menu Framework's Mod Control Panel (F1 by default): every
// option of the INI file, changed live. "Save" writes them to the INI; changes not saved last until the
// game is closed.

#include "Settings.h"
#include "ui/Overlay.h"
#include "game/Status.h"
#include "game/SnapPatch.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <algorithm>
#include <cmath>
#include <format>
#include <string>

namespace sac::ui
{
	namespace
	{
		// A key's name as Windows spells it for this keyboard layout ("H", "F7", "Num 5"...).
		std::string KeyName(int a_vk)
		{
			if (a_vk <= 0) {
				return "None";
			}
			auto scan = ::MapVirtualKeyW(static_cast<UINT>(a_vk), MAPVK_VK_TO_VSC);
			// keys whose scan code needs the "extended" bit to be named correctly
			switch (a_vk) {
			case VK_INSERT: case VK_DELETE: case VK_HOME: case VK_END: case VK_PRIOR: case VK_NEXT:
			case VK_LEFT: case VK_RIGHT: case VK_UP: case VK_DOWN: case VK_DIVIDE: case VK_RCONTROL: case VK_RMENU:
				scan |= 0x100;
				break;
			default:
				break;
			}
			wchar_t name[64]{};
			if (scan && ::GetKeyNameTextW(static_cast<LONG>(scan << 16), name, 64) > 0) {
				char out[128]{};
				::WideCharToMultiByte(CP_UTF8, 0, name, -1, out, sizeof(out), nullptr, nullptr);
				return out;
			}
			return std::format("Key {}", a_vk);
		}

		// Shows a key setting as a button. Clicked, it waits for the next key pressed (Esc cancels) and
		// stores that key. Mouse buttons are not offered.
		void KeyBinding(const char* a_label, int& a_vk, int a_default)
		{
			static const char* s_waitingFor = nullptr;  // the label of the setting waiting for a key
			static bool        s_wasDown[256]{};
			const bool         waiting = s_waitingFor == a_label;
			ImGuiMCP::PushID(a_label);
			const std::string text = waiting ? std::string("Press a key... (Esc cancels)") : KeyName(a_vk);
			if (ImGuiMCP::Button(text.c_str(), ImGuiMCP::ImVec2(220.0f, 0.0f)) && !waiting) {
				s_waitingFor = a_label;
				for (int vk = 0; vk < 256; ++vk) {
					s_wasDown[vk] = (::GetAsyncKeyState(vk) & 0x8000) != 0;  // keys already held do not count
				}
			}
			ImGuiMCP::SameLine();
			ImGuiMCP::Text("%s", a_label);
			ImGuiMCP::SameLine();
			if (ImGuiMCP::SmallButton("Default")) {
				a_vk = a_default;
				s_waitingFor = nullptr;
			}
			ImGuiMCP::SameLine();
			if (ImGuiMCP::SmallButton("None")) {
				a_vk = 0;
				s_waitingFor = nullptr;
			}
			if (waiting) {
				for (int vk = 0x08; vk < 256; ++vk) {
					const bool down = (::GetAsyncKeyState(vk) & 0x8000) != 0;
					const bool pressed = down && !s_wasDown[vk];
					s_wasDown[vk] = down;
					// generic Shift / Ctrl / Alt also report as left/right keys: take the specific ones
					if (!pressed || vk == VK_SHIFT || vk == VK_CONTROL || vk == VK_MENU) {
						continue;
					}
					if (vk != VK_ESCAPE) {
						a_vk = vk;
					}
					s_waitingFor = nullptr;
					break;
				}
			}
			ImGuiMCP::PopID();
		}
	}

	// Page shown under "Advanced Shipbuilding Tools" in SFSE Menu Framework's Mod Control Panel.
	void __stdcall DrawSettingsPage()
	{
		auto& s = Settings::Get();

		ImGuiMCP::SeparatorText("Rotation");

		static constexpr const char* kSteps[]{ "1\xC2\xB0", "5\xC2\xB0", "15\xC2\xB0", "45\xC2\xB0", "90\xC2\xB0" };
		int stepIndex = 1;
		for (int i = 0; i < static_cast<int>(kStepChoices.size()); ++i) {
			if (kStepChoices[i] == s.stepDegrees) {
				stepIndex = i;
			}
		}
		if (ImGuiMCP::Combo("Default step", &stepIndex, kSteps, static_cast<int>(kStepChoices.size()))) {
			s.stepDegrees = kStepChoices[static_cast<std::size_t>(stepIndex)];
		}

		bool unlock = !s.lockRestrictedModules;
		if (ImGuiMCP::Checkbox("Allow free rotation of habs, cockpits, bays, dockers and landing gear", &unlock)) {
			s.lockRestrictedModules = !unlock;
		}
		if (ImGuiMCP::IsItemHovered()) {
			ImGuiMCP::SetTooltip("Off (default): these parts only turn in 90\xC2\xB0 steps, because doors, interiors, "
								 "boarding and landing depend on their alignment.");
		}

		static constexpr const char* kSpaces[]{ "Ship axes", "Part axes" };
		int space = s.defaultSpace == Space::kLocal ? 1 : 0;
		if (ImGuiMCP::Combo("Default axes", &space, kSpaces, 2)) {
			s.defaultSpace = space == 1 ? Space::kLocal : Space::kShip;
		}

		ImGuiMCP::SeparatorText("Display");
		ImGuiMCP::Checkbox("Show rotation rings", &s.showRings);
		ImGuiMCP::Checkbox("Show value panel", &s.showPanel);
		KeyBinding("Key: show / hide the rotation and offset controls", s.keyToggleControls, 0x48);
		ImGuiMCP::Checkbox("Show the pivot point of the selected part", &s.showPivotMarker);
		ImGuiMCP::Checkbox("Show arrows on the selected part's attachment nodes", &s.showNodeArrows);
		ImGuiMCP::Checkbox("Right-click lists the parts under the cursor (pick one to control it)", &s.pickList);
		ImGuiMCP::Checkbox("Individual node rotation (Experimental window, with its node arrows)", &s.nodeRotation);
		{
			float step = s.floorStep > 0.0f ? s.floorStep : 0.0f;
			if (ImGuiMCP::SliderFloat("R / F height step", &step, 0.0f, Settings::kFloorStepMax, step > 0.0f ? "%.2f m" : "Game default")) {
				s.floorStep = step < Settings::kFloorStepMin * 0.5f ? 0.0f :
				              std::clamp(std::round(step / Settings::kFloorStepIncrement) * Settings::kFloorStepIncrement, Settings::kFloorStepMin,
								  Settings::kFloorStepMax);
			}
			ImGuiMCP::SameLine();
			if (ImGuiMCP::Button("Default##floorstep")) {
				s.floorStep = 0.0f;
			}
		}
		ImGuiMCP::SliderFloat("Ring size", &s.ringScale, 0.3f, 4.0f, "%.2fx");
		ImGuiMCP::SliderFloat("Ring thickness", &s.ringThickness, 1.0f, 10.0f, "%.1f px");
		ImGuiMCP::Checkbox("Dock the windows beside the deck scale", &s.dockPanels);
		ImGuiMCP::SliderFloat("Panel X (undocked)", &s.panelX, 0.0f, 1.0f, "%.2f");
		ImGuiMCP::SliderFloat("Panel Y (undocked)", &s.panelY, 0.0f, 1.0f, "%.2f");
		ImGuiMCP::SliderFloat("UI scale", &s.uiScale, 0.5f, 3.0f, "%.2f");

		ImGuiMCP::SeparatorText("Axis colours");
		{
			static constexpr const char* kAxis[3]{ "X", "Y", "Z" };
			static char          text[3][8]{};
			static std::uint32_t shown[3]{ Settings::kNoColour, Settings::kNoColour, Settings::kNoColour };
			const auto           vec = [](std::uint32_t c) {
                return ImGuiMCP::ImVec4{ ((c >> 16) & 0xFF) / 255.0f, ((c >> 8) & 0xFF) / 255.0f, (c & 0xFF) / 255.0f, 1.0f };
			};
			for (int k = 0; k < 3; ++k) {
				auto& colour = s.axisColour[static_cast<std::size_t>(k)];
				if (shown[k] != colour) {  // changed elsewhere (a slot, a preset, a reload): show it
					shown[k] = colour;
					std::snprintf(text[k], sizeof(text[k]), "%06X", colour & 0xFFFFFF);
				}
				ImGuiMCP::PushID(k);
				ImGuiMCP::Text("%s", kAxis[k]);
				ImGuiMCP::SameLine();
				ImGuiMCP::ColorButton("##colour", vec(colour), ImGuiMCP::ImGuiColorEditFlags_NoTooltip, ImGuiMCP::ImVec2(22, 22));
				ImGuiMCP::SameLine();
				ImGuiMCP::SetNextItemWidth(90.0f);
				if (ImGuiMCP::InputText("##hex", text[k], sizeof(text[k]),
						ImGuiMCP::ImGuiInputTextFlags_CharsHexadecimal | ImGuiMCP::ImGuiInputTextFlags_CharsUppercase) &&
					std::strlen(text[k]) == 6) {
					colour = static_cast<std::uint32_t>(std::strtoul(text[k], nullptr, 16));
					shown[k] = colour;
				}
				if (ImGuiMCP::IsItemHovered()) {
					ImGuiMCP::SetTooltip("RGB hex, e.g. D9534F");
				}
				for (int i = 0; i < 3; ++i) {
					auto& slot = s.axisSlots[static_cast<std::size_t>(k)][static_cast<std::size_t>(i)];
					ImGuiMCP::PushID(i);
					ImGuiMCP::SameLine();
					const bool empty = slot == Settings::kNoColour;
					if (ImGuiMCP::ColorButton("##slot", empty ? ImGuiMCP::ImVec4{ 0.2f, 0.2f, 0.2f, 1.0f } : vec(slot),
							ImGuiMCP::ImGuiColorEditFlags_NoTooltip, ImGuiMCP::ImVec2(22, 22)) &&
						!empty) {
						colour = slot;
					}
					if (ImGuiMCP::IsItemHovered()) {
						if (empty) {
							ImGuiMCP::SetTooltip("Slot %d: empty (Save stores the current colour)", i + 1);
						} else {
							ImGuiMCP::SetTooltip("Slot %d: #%06X (click to use)", i + 1, slot & 0xFFFFFF);
						}
					}
					ImGuiMCP::SameLine();
					if (ImGuiMCP::SmallButton("Save")) {
						slot = colour;
					}
					if (ImGuiMCP::IsItemHovered()) {
						ImGuiMCP::SetTooltip("Store the current %s colour in slot %d", kAxis[k], i + 1);
					}
					ImGuiMCP::PopID();
				}
				ImGuiMCP::PopID();
			}
			if (ImGuiMCP::Button("Default colours")) {
				s.axisColour = Settings::kDefaultAxisColours;
			}
			ImGuiMCP::SameLine();
			if (ImGuiMCP::Button("Constellation colours")) {
				s.axisColour = Settings::kConstellationColours;
			}
			if (ImGuiMCP::IsItemHovered()) {
				ImGuiMCP::SetTooltip("The Constellation logo's red (X), gold (Y) and blue (Z)");
			}
			ImGuiMCP::TextUnformatted("Changes show at once; Save keeps them.");
		}

		ImGuiMCP::SeparatorText("Position and experimental windows");
		ImGuiMCP::Checkbox("Show the experimental window: node control (also: EXP on the axis window)", &s.showExperimental);
		ImGuiMCP::Checkbox("Show shift arrows on the selected part", &s.showShiftArrows);
		ImGuiMCP::SliderFloat("Shift step", &s.shiftStep, 0.01f, 1.0f, "%.2f m");

		ImGuiMCP::SeparatorText("Experimental");
		ImGuiMCP::Checkbox("Any attachment type connects (distance only)", &s.anyNodeType);
		if (ImGuiMCP::IsItemHovered()) {
			ImGuiMCP::SetTooltip("Every attachment node connects to every other, whatever its type: equipment nodes, top, bottom and "
								 "side nodes alike. Only the snap distance is checked, so parts can be attached in ways the game "
								 "would not allow. The add-part menu also lists the parts that fit a node this way (reopen the menu "
								 "after switching). Also in the overlay's Experimental window. Takes effect at once.");
		}
		if (s.anyNodeType && !snap::AnyNodeTypeAvailable()) {
			ImGuiMCP::TextUnformatted("  Not available: the snap patch is off (see Feature status below).");
		}

		ImGuiMCP::SeparatorText("Dangerous");
		ImGuiMCP::Checkbox("Allow scaling parts with an interior (habs, cockpits, bays, dockers)", &s.scaleInteriors);
		if (ImGuiMCP::IsItemHovered()) {
			ImGuiMCP::SetTooltip("Off by default. A part's interior (the rooms you walk through) is not scaled with its outside: "
								 "doors, ladders and walkways stop lining up, and you may be able to walk out through the hull or "
								 "get stuck. Use at your own risk, on a test save first.");
		}

		ImGuiMCP::SeparatorText("Snapping onto turned parts");
		ImGuiMCP::SliderFloat("Snap distance (1 = the game's)", &s.snapDistanceScale, 0.25f, 4.0f, "%.2f x");
		ImGuiMCP::SliderFloat("Facing tolerance for turned nodes", &s.snapAngleTolerance, 5.0f, 60.0f, "%.1f\xC2\xB0");
		if (ImGuiMCP::IsItemHovered()) {
			ImGuiMCP::SetTooltip("How far a turned node may face from one of the part's original directions and still snap like it. "
								 "Wider helps with parts turned by odd angles.");
		}

		ImGuiMCP::SeparatorText("Feature status (this game version)");
		for (const auto& f : status::All()) {
			ImGuiMCP::TextUnformatted(std::format("{}  {}{}", f.on ? "ON " : "OFF", f.name, f.detail.empty() ? "" : "  (" + f.detail + ")").c_str());
		}

		ImGuiMCP::SeparatorText("Debug");
		ImGuiMCP::Checkbox("Show debug overlay (readout, part markers, cursor)", &s.showDebugOverlay);
		ImGuiMCP::Checkbox("Detailed diagnostics in the log (slower builder start)", &s.diagnostics);

		ImGuiMCP::Spacing();
		if (ImGuiMCP::Button("Save")) {
			s.Sanitize();
			s.Save();
		}
		ImGuiMCP::SameLine();
		if (ImGuiMCP::Button("Reload from INI")) {
			s.Load();
		}
	}
}
