#include "Settings.h"

#include <algorithm>
#include <cctype>
#include <string>

namespace sac
{
	namespace
	{
		// Data/SFSE/Plugins/AdvancedShipbuildingTools.ini, found from the game executable's folder.
		std::filesystem::path IniPath()
		{
			wchar_t buf[MAX_PATH]{};
			const DWORD len = ::GetModuleFileNameW(nullptr, buf, MAX_PATH);
			std::filesystem::path exe(std::wstring(buf, len));
			return exe.parent_path() / L"Data" / L"SFSE" / L"Plugins" / L"AdvancedShipbuildingTools.ini";
		}

		// INI helpers over the Windows profile API (GetPrivateProfileString / WritePrivateProfileString).
		int ReadInt(const std::filesystem::path& a_ini, const char* a_section, const char* a_key, int a_default)
		{
			char buf[64]{};
			const auto def = std::to_string(a_default);
			::GetPrivateProfileStringA(a_section, a_key, def.c_str(), buf, sizeof(buf), a_ini.string().c_str());
			// Accept decimal or 0x-prefixed hexadecimal (handy for virtual-key codes).
			char*      end = nullptr;
			const long v = std::strtol(buf, &end, 0);
			return end && end != buf ? static_cast<int>(v) : a_default;
		}

		float ReadFloat(const std::filesystem::path& a_ini, const char* a_section, const char* a_key, float a_default)
		{
			char buf[64]{};
			const auto def = std::format("{}", a_default);
			::GetPrivateProfileStringA(a_section, a_key, def.c_str(), buf, sizeof(buf), a_ini.string().c_str());
			char*       end = nullptr;
			const float v = std::strtof(buf, &end);
			return end && end != buf && std::isfinite(v) ? v : a_default;
		}

		bool ReadBool(const std::filesystem::path& a_ini, const char* a_section, const char* a_key, bool a_default)
		{
			return ReadInt(a_ini, a_section, a_key, a_default ? 1 : 0) != 0;
		}

		void Write(const std::filesystem::path& a_ini, const char* a_section, const char* a_key, const std::string& a_value)
		{
			::WritePrivateProfileStringA(a_section, a_key, a_value.c_str(), a_ini.string().c_str());
		}

		std::string ReadString(const std::filesystem::path& a_ini, const char* a_section, const char* a_key,
			const std::string& a_default)
		{
			char buf[512]{};
			::GetPrivateProfileStringA(a_section, a_key, a_default.c_str(), buf, sizeof(buf), a_ini.string().c_str());
			return buf;
		}

		std::string Hex(int a_v) { return std::format("0x{:02X}", a_v); }

		// "#RRGGBB" or "RRGGBB" (empty: none)
		// A colour written as RRGGBB or #RRGGBB (hex); anything else gives a_default.
		std::uint32_t ParseColour(std::string a_s, std::uint32_t a_default)
		{
			std::erase_if(a_s, [](char c) { return c == '#' || c == ' '; });
			if (a_s.size() != 6 || !std::ranges::all_of(a_s, [](char c) { return std::isxdigit(static_cast<unsigned char>(c)) != 0; })) {
				return a_default;
			}
			return static_cast<std::uint32_t>(std::stoul(a_s, nullptr, 16));
		}

		std::string ColourText(std::uint32_t a_c) { return a_c == Settings::kNoColour ? std::string() : std::format("#{:06X}", a_c & 0xFFFFFF); }
	}

	Settings& Settings::Get() noexcept
	{
		static Settings instance;
		return instance;
	}

	// Reads every key; the INI shipped with the mod documents each one.
	void Settings::Load()
	{
		const auto ini = IniPath();
		const Settings d{};

		stepDegrees = ReadInt(ini, "General", "iStepDegrees", d.stepDegrees);
		lockRestrictedModules = ReadBool(ini, "General", "bLockRestrictedModules", d.lockRestrictedModules);
		defaultSpace = ReadInt(ini, "General", "iDefaultSpace", 0) == 1 ? Space::kLocal : Space::kShip;
		restrictedHints = ReadString(ini, "General", "sRestrictedHints", d.restrictedHints);

		showRings = ReadBool(ini, "UI", "bShowRings", d.showRings);
		showPanel = ReadBool(ini, "UI", "bShowPanel", d.showPanel);
		ringScale = ReadFloat(ini, "UI", "fRingScale", d.ringScale);
		ringThickness = ReadFloat(ini, "UI", "fRingThickness", d.ringThickness);
		dockPanels = ReadBool(ini, "UI", "bDockPanels", d.dockPanels);
		panelX = ReadFloat(ini, "UI", "fPanelX", d.panelX);
		panelY = ReadFloat(ini, "UI", "fPanelY", d.panelY);
		uiScale = ReadFloat(ini, "UI", "fUIScale", d.uiScale);
		showExperimental = ReadBool(ini, "UI", "bShowExperimental", d.showExperimental);
		showShiftArrows = ReadBool(ini, "UI", "bShowShiftArrows", d.showShiftArrows);
		keyToggleControls = ReadInt(ini, "UI", "iToggleControlsKey", d.keyToggleControls);
		lockedAxes = ReadInt(ini, "UI", "iLockedAxes", d.lockedAxes);
		shiftStep = ReadFloat(ini, "UI", "fShiftStep", d.shiftStep);
		showPivotMarker = ReadBool(ini, "UI", "bShowPivotMarker", d.showPivotMarker);
		showNodeArrows = ReadBool(ini, "UI", "bShowNodeArrows", d.showNodeArrows);
		nodeStep = ReadInt(ini, "UI", "iNodeStep", d.nodeStep);
		pickList = ReadBool(ini, "UI", "bPickList", d.pickList);
		nodeRotation = ReadBool(ini, "UI", "bNodeRotation", d.nodeRotation);
		floorStep = ReadFloat(ini, "UI", "fFloorStep", d.floorStep);

		showCursorCrosshair = ReadBool(ini, "Probe", "bShowCursorCrosshair", d.showCursorCrosshair);
		keyPrev = ReadInt(ini, "Probe", "iKeyPrevCandidate", d.keyPrev);
		keyNext = ReadInt(ini, "Probe", "iKeyNextCandidate", d.keyNext);
		keyDump = ReadInt(ini, "Probe", "iKeyDump", d.keyDump);
		keyCycleCamera = ReadInt(ini, "Probe", "iKeyCycleCamera", d.keyCycleCamera);
		keyCycleApplyMode = ReadInt(ini, "Probe", "iKeyCycleApplyMode", d.keyCycleApplyMode);
		keyToggleSticky = ReadInt(ini, "Probe", "iKeyToggleSticky", d.keyToggleSticky);
		keyPickNearest = ReadInt(ini, "Probe", "iKeyPickNearest", d.keyPickNearest);
		keyRotXNeg = ReadInt(ini, "Probe", "iKeyRotXNeg", d.keyRotXNeg);
		keyRotXPos = ReadInt(ini, "Probe", "iKeyRotXPos", d.keyRotXPos);
		keyRotYNeg = ReadInt(ini, "Probe", "iKeyRotYNeg", d.keyRotYNeg);
		keyRotYPos = ReadInt(ini, "Probe", "iKeyRotYPos", d.keyRotYPos);
		keyRotZNeg = ReadInt(ini, "Probe", "iKeyRotZNeg", d.keyRotZNeg);
		keyRotZPos = ReadInt(ini, "Probe", "iKeyRotZPos", d.keyRotZPos);
		keyReset = ReadInt(ini, "Probe", "iKeyReset", d.keyReset);
		scanDepth = ReadInt(ini, "Probe", "iScanDepth", d.scanDepth);
		scanBytes = ReadInt(ini, "Probe", "iScanBytes", d.scanBytes);
		readBlueprintCells = ReadBool(ini, "Probe", "bReadBlueprintCells", d.readBlueprintCells);
		showDebugOverlay = ReadBool(ini, "Debug", "bShowOverlay", d.showDebugOverlay);
		diagnostics = ReadBool(ini, "Debug", "bDiagnostics", d.diagnostics);
		nativeSnap = ReadBool(ini, "Experimental", "bNativeSnap", d.nativeSnap);
		anyNodeType = ReadBool(ini, "Experimental", "bAnyNodeType", d.anyNodeType);
		scaleInteriors = ReadBool(ini, "Dangerous", "bScaleInteriorParts", d.scaleInteriors);
		interiorHints = ReadString(ini, "Dangerous", "sInteriorHints", d.interiorHints);
		snapDistanceScale = ReadFloat(ini, "Snap", "fDistanceScale", d.snapDistanceScale);
		snapAngleTolerance = ReadFloat(ini, "Snap", "fAngleTolerance", d.snapAngleTolerance);

		static constexpr const char* kAxisKey[3]{ "X", "Y", "Z" };
		for (int k = 0; k < 3; ++k) {
			axisColour[k] = ParseColour(ReadString(ini, "Colours", std::format("sAxis{}", kAxisKey[k]).c_str(), ColourText(d.axisColour[k])), d.axisColour[k]);
			for (int i = 0; i < 3; ++i) {
				axisSlots[k][i] = ParseColour(ReadString(ini, "Colours", std::format("sAxis{}Slot{}", kAxisKey[k], i + 1).c_str(), ""), kNoColour);
			}
		}

		Sanitize();
		REX::INFO("Settings loaded from {}", ini.string());
	}

	void Settings::Save() const
	{
		const auto ini = IniPath();
		Write(ini, "General", "iStepDegrees", std::to_string(stepDegrees));
		Write(ini, "General", "bLockRestrictedModules", lockRestrictedModules ? "1" : "0");
		Write(ini, "General", "iDefaultSpace", defaultSpace == Space::kLocal ? "1" : "0");
		Write(ini, "General", "sRestrictedHints", restrictedHints);

		Write(ini, "UI", "bShowRings", showRings ? "1" : "0");
		Write(ini, "UI", "bShowPanel", showPanel ? "1" : "0");
		Write(ini, "UI", "fRingScale", std::format("{:.2f}", ringScale));
		Write(ini, "UI", "fRingThickness", std::format("{:.1f}", ringThickness));
		Write(ini, "UI", "bDockPanels", dockPanels ? "1" : "0");
		Write(ini, "UI", "fPanelX", std::format("{:.3f}", panelX));
		Write(ini, "UI", "fPanelY", std::format("{:.3f}", panelY));
		Write(ini, "UI", "fUIScale", std::format("{:.2f}", uiScale));
		Write(ini, "UI", "bShowExperimental", showExperimental ? "1" : "0");
		Write(ini, "UI", "bShowShiftArrows", showShiftArrows ? "1" : "0");
		Write(ini, "UI", "iToggleControlsKey", std::to_string(keyToggleControls));
		Write(ini, "UI", "iLockedAxes", std::to_string(lockedAxes));
		Write(ini, "UI", "fShiftStep", std::format("{:.2f}", shiftStep));
		Write(ini, "UI", "bShowPivotMarker", showPivotMarker ? "1" : "0");
		Write(ini, "UI", "bShowNodeArrows", showNodeArrows ? "1" : "0");
		Write(ini, "UI", "iNodeStep", std::to_string(nodeStep));
		Write(ini, "UI", "bPickList", pickList ? "1" : "0");
		Write(ini, "UI", "bNodeRotation", nodeRotation ? "1" : "0");
		Write(ini, "UI", "fFloorStep", std::format("{:.2f}", floorStep));

		Write(ini, "Probe", "bShowCursorCrosshair", showCursorCrosshair ? "1" : "0");
		Write(ini, "Probe", "iKeyPrevCandidate", Hex(keyPrev));
		Write(ini, "Probe", "iKeyNextCandidate", Hex(keyNext));
		Write(ini, "Probe", "iKeyDump", Hex(keyDump));
		Write(ini, "Probe", "iKeyCycleCamera", Hex(keyCycleCamera));
		Write(ini, "Probe", "iKeyCycleApplyMode", Hex(keyCycleApplyMode));
		Write(ini, "Probe", "iKeyToggleSticky", Hex(keyToggleSticky));
		Write(ini, "Probe", "iKeyPickNearest", Hex(keyPickNearest));
		Write(ini, "Probe", "iKeyRotXNeg", Hex(keyRotXNeg));
		Write(ini, "Probe", "iKeyRotXPos", Hex(keyRotXPos));
		Write(ini, "Probe", "iKeyRotYNeg", Hex(keyRotYNeg));
		Write(ini, "Probe", "iKeyRotYPos", Hex(keyRotYPos));
		Write(ini, "Probe", "iKeyRotZNeg", Hex(keyRotZNeg));
		Write(ini, "Probe", "iKeyRotZPos", Hex(keyRotZPos));
		Write(ini, "Probe", "iKeyReset", Hex(keyReset));
		Write(ini, "Probe", "iScanDepth", std::to_string(scanDepth));
		Write(ini, "Probe", "iScanBytes", Hex(scanBytes));
		Write(ini, "Probe", "bReadBlueprintCells", readBlueprintCells ? "1" : "0");
		Write(ini, "Debug", "bShowOverlay", showDebugOverlay ? "1" : "0");
		Write(ini, "Debug", "bDiagnostics", diagnostics ? "1" : "0");
		Write(ini, "Experimental", "bNativeSnap", nativeSnap ? "1" : "0");
		Write(ini, "Experimental", "bAnyNodeType", anyNodeType ? "1" : "0");
		Write(ini, "Dangerous", "bScaleInteriorParts", scaleInteriors ? "1" : "0");
		Write(ini, "Dangerous", "sInteriorHints", interiorHints);
		Write(ini, "Snap", "fDistanceScale", std::format("{:.2f}", snapDistanceScale));
		Write(ini, "Snap", "fAngleTolerance", std::format("{:.1f}", snapAngleTolerance));
		static constexpr const char* kAxisKey[3]{ "X", "Y", "Z" };
		for (int k = 0; k < 3; ++k) {
			Write(ini, "Colours", std::format("sAxis{}", kAxisKey[k]).c_str(), ColourText(axisColour[k]));
			for (int i = 0; i < 3; ++i) {
				Write(ini, "Colours", std::format("sAxis{}Slot{}", kAxisKey[k], i + 1).c_str(), ColourText(axisSlots[k][i]));
			}
		}
		REX::INFO("Settings saved to {}", ini.string());
	}

	void Settings::Sanitize() noexcept
	{
		if (!IsValidStep(stepDegrees)) {
			stepDegrees = 5;
		}
		ringScale = std::clamp(ringScale, 0.3f, 4.0f);
		lockedAxes &= 0x3F;
		if (keyToggleControls < 0 || keyToggleControls > 254) {
			keyToggleControls = 0x48;
		}
		ringThickness = std::clamp(ringThickness, 1.0f, 10.0f);
		panelX = std::clamp(panelX, 0.0f, 1.0f);
		panelY = std::clamp(panelY, 0.0f, 1.0f);
		uiScale = std::clamp(uiScale, 0.5f, 3.0f);
		shiftStep = std::clamp(shiftStep, 0.01f, 1.0f);
		snapDistanceScale = std::clamp(snapDistanceScale, 0.25f, 4.0f);
		snapAngleTolerance = std::clamp(snapAngleTolerance, 5.0f, 60.0f);
		floorStep = floorStep <= 0.0f ? 0.0f : std::clamp(floorStep, kFloorStepMin, kFloorStepMax);
		if (nodeStep != 90 && nodeStep != 45 && nodeStep != 15 && nodeStep != 5) {
			nodeStep = 90;
		}
		scanDepth = std::clamp(scanDepth, 1, 5);
		scanBytes = std::clamp(scanBytes, 0x80, 0x2000) & ~7;
	}
}
