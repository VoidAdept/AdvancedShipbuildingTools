// =====================================================================================================
// plugin.cpp -- where SFSE starts the mod
// =====================================================================================================
//
// Advanced Shipbuilding Tools lets the player turn ship parts on any axis in Starfield's ship builder,
// shift them, point single attachment nodes another way, and pick overlapping parts from a list.
//
// HOW THE PIECES FIT TOGETHER
//   plugin.cpp           load order: settings, game addresses, fonts, code patches, then menu hooks
//   Settings             the INI file (Data/SFSE/Plugins/AdvancedShipbuildingTools.ini)
//   game/GameAddress     finds the game's code through the Address Library (works across versions)
//   game/SnapPatch       patches to the builder's snapping so it understands turned parts
//   game/Runtime         the game-thread logic: finds the parts, turns them, keeps them turned
//   game/CoSave          per-save file for what the game itself cannot store (shifts, turned nodes)
//   game/ShipModel       a plain model of the ship (parts, pieces, nodes) used for checks and drawing
//   ui/Overlay           the rings, panels, cursor and right-click list, drawn with Dear ImGui through
//                        SFSE Menu Framework; also catches mouse and keyboard input
//   ui/SettingsPage      the mod's page in SFSE Menu Framework's settings menu
//   ui/GameFont          converts the game's own UI font so the overlay matches the game's look
//   core/*               pure maths and layout (no game code; unit-tested on any machine)
//   probe/*              safe memory reading and RTTI (class names) used to explore game objects
//
// THREADS
//   Game thread    Runtime::Tick (every frame, via SFSE's task interface) and the snap patches
//   Render thread  the overlay (SFSE Menu Framework calls it while drawing)
//   Input thread   the overlay's input hook
// The render and input threads never touch game objects: they read Runtime's FrameSnapshot and send
// it Commands.
#include "Settings.h"
#include "game/Runtime.h"
#include "ui/GameFont.h"
#include "game/SnapPatch.h"
#include "game/GameAddress.h"
#include "ui/Overlay.h"
#include "game/Status.h"

namespace
{
	// SFSE's messages about the game's start-up stages.
	void OnMessage(SFSE::MessagingInterface::Message* a_message)
	{
		if (!a_message) {
			return;
		}
		switch (a_message->type) {
		case SFSE::MessagingInterface::kPostLoad:
			// SFSE Menu Framework registers its exports during its own load; kPostLoad is the earliest
			// point that is independent of plugin load order.
			if (!sac::ui::Register()) {
				REX::WARN("Running without SFSE Menu Framework: no rings or panel will be shown");
				sac::status::Set("Overlay (SFSE Menu Framework)", false, "SFSE Menu Framework not found");
			} else {
				sac::status::Set("Overlay (SFSE Menu Framework)", true);
			}
			break;
		case SFSE::MessagingInterface::kPostDataLoad:
			sac::Runtime::Get().Install();
			// self-test: every feature's state in one line, so a bug report shows the whole picture
			REX::INFO("Self-test: {}", sac::status::Summary());
			break;
		default:
			break;
		}
	}
}

// SFSE calls this when it loads the plugin, very early in the game's start-up. The trampoline (8 KB of
// memory near the game's code) holds the small machine-code stubs the patches jump through.
SFSE_PLUGIN_LOAD(const SFSE::LoadInterface* a_sfse)
{
	if (!a_sfse) {
		return false;
	}
	SFSE::InitInfo info{};
	info.trampoline = true;
	info.trampolineSize = 8192;
	info.hook = false;
	SFSE::Init(a_sfse, info);

	REX::INFO("{} {} loading", sac::kModName, SFSE::GetPluginVersion().string());
	sac::Settings::Get().Load();
	sac::game::Report();
	// Before SFSE Menu Framework builds its font atlas: convert the game's own UI typeface.
	sac::font::PrepareGameFonts();
	if (sac::Settings::Get().nativeSnap) {
		sac::snap::Install();
	} else {
		sac::status::Set("Snapping onto turned parts", false, "turned off in the INI (bNativeSnap=0)");
	}
	sac::snap::InstallFloorStep();

	const auto* messaging = SFSE::GetMessagingInterface();
	return messaging && messaging->RegisterListener(OnMessage);
}
