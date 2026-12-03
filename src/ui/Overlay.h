#pragma once
// =====================================================================================================
// Overlay.h -- the mod's on-screen controls (see Overlay.cpp)
// =====================================================================================================

namespace sac::ui
{
	// Registers the HUD element (rings, windows, right-click list, debug readout), the input listener and the
	// Mod Control Panel settings page with SFSE Menu Framework. Call at SFSE kPostLoad.
	// Returns false if the framework is not installed.
	bool Register();

	// Settings page drawn inside the framework's Mod Control Panel (ui/SettingsPage.cpp).
	void __stdcall DrawSettingsPage();
}
