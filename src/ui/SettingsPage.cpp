// SettingsPage.cpp -- the mod's page in SFSE Menu Framework's Mod Control Panel (F1 by default): every
// option of the INI file, changed live. "Save" writes them to the INI; changes not saved last until the
// game is closed.

#include "Settings.h"
#include "ui/Overlay.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <algorithm>
#include <cmath>

namespace sac::ui
{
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
