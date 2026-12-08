#pragma once

#include "core/Math.h"

namespace sac
{
	// =====================================================================================================
	// Settings.h -- every option, as read from and written to the INI file
	// =====================================================================================================
	//
	// All user-facing options. Stored in Data/SFSE/Plugins/AdvancedShipbuildingTools.ini and editable in
	// game from SFSE Menu Framework's Mod Control Panel (F1 by default).
	struct Settings
	{
		// [General]
		int   stepDegrees{ 5 };              // 1, 5, 15, 45, 90
		bool  lockRestrictedModules{ true };  // habs, cockpits, bays, dockers, landing gear: 90 deg only
		Space defaultSpace{ Space::kShip };
		// Parts limited to 90-degree turns when lockRestrictedModules is on: comma-separated, case-insensitive
		// fragments matched against the part's editor ID and model name.
		std::string restrictedHints{ "Hab,Cockpit,Bay,Dock,Gear" };

		// [UI]
		bool  showRings{ true };
		bool  showPanel{ true };
		float ringScale{ 1.15f };     // multiple of the part's bounding radius
		float ringThickness{ 3.0f };  // pixels at 1080p
		bool  dockPanels{ true };     // windows beside the deck scale, above the errors line (else panelX / panelY)
		float panelX{ 0.74f };        // panel top-left, fraction of screen
		float panelY{ 0.2f };
		float uiScale{ 1.0f };
		bool  showExperimental{ false };  // the experimental window (node control)
		bool  showShiftArrows{ true };  // X/Y/Z shift arrows on the selected part
		// Key that shows / hides the rotation and offset controls (rings, shift arrows, axis and position
		// windows) while building. A Windows virtual-key code; 0 = no key. Default H.
		int   keyToggleControls{ 0x48 };
		int   lockedAxes{ 0 };  // padlocks: turn X / Y / Z in bits 0-2, shift X / Y / Z in bits 3-5 (AxisLocks)
		float shiftStep{ 0.1f };        // metres per arrow click / drag step
		bool  showPivotMarker{ true };  // mark the point the selected part turns about
		bool  showNodeArrows{ true };   // arrows on the selected part's nodes while the experimental window is open
		int   nodeStep{ 90 };           // degrees per click when turning a node
		bool  pickList{ true };         // right-click in the builder lists the parts under the cursor
		bool  nodeRotation{ false };    // the Experimental window's Individual Node Rotation rows (and their 3D arrows)
		float floorStep{ 0.0f };        // metres the builder's R / F moves up or down; 0 = the game's own step
		static constexpr float kFloorStepIncrement = 0.25f;
		static constexpr float kFloorStepMin = 0.25f;
		static constexpr float kFloorStepMax = 20.0f;

		// [Colours] the axis colours (0xRRGGBB): X, Y, Z, and three saved slots for each
		static constexpr std::uint32_t                kNoColour = 0xFFFFFFFFu;  // an empty slot
		static constexpr std::array<std::uint32_t, 3> kDefaultAxisColours{ 0xD9534F, 0x8FBF4E, 0x4E9BD9 };
		static constexpr std::array<std::uint32_t, 3> kConstellationColours{ 0xC72138, 0xD7A64B, 0x4A668D };  // the logo's red, gold, blue
		std::array<std::uint32_t, 3>                  axisColour{ kDefaultAxisColours };
		std::array<std::array<std::uint32_t, 3>, 3>   axisSlots{ { { kNoColour, kNoColour, kNoColour }, { kNoColour, kNoColour, kNoColour },
            { kNoColour, kNoColour, kNoColour } } };

		// Debug tools (they only act with [Debug] bShowOverlay=1)
		bool showCursorCrosshair{ false };
		// Debug keys default to the numpad (NumLock on) so they never collide with Starfield's
		// F5 quicksave / F9 quickload. Values are Windows virtual-key codes.
		int  keyPrev{ 0x61 };            // Numpad 1
		int  keyNext{ 0x63 };            // Numpad 3
		int  keyPickNearest{ 0x60 };     // Numpad 0
		int  keyDump{ 0x6A };            // Numpad *
		int  keyCycleCamera{ 0x6F };     // Numpad /
		int  keyCycleApplyMode{ 0x6D };  // Numpad -
		int  keyToggleSticky{ 0x6B };    // Numpad +
		int  keyRotXNeg{ 0x62 };         // Numpad 2
		int  keyRotXPos{ 0x68 };         // Numpad 8
		int  keyRotYNeg{ 0x67 };         // Numpad 7
		int  keyRotYPos{ 0x69 };         // Numpad 9
		int  keyRotZNeg{ 0x64 };         // Numpad 4
		int  keyRotZPos{ 0x66 };         // Numpad 6
		int  keyReset{ 0x65 };           // Numpad 5
		int  scanDepth{ 3 };
		int  scanBytes{ 0x600 };
		// Read the home ship's saved blueprint cells (native lookup) to check what Save & Exit wrote.
		bool readBlueprintCells{ true };

		// [Debug]
		bool showDebugOverlay{ false };  // readout, numbered part markers, cursor crosshair, debug keys
		bool diagnostics{ false };       // detailed logging, memory search, saved-blueprint checks
		bool nativeSnap{ true };        // experimental: patch the builder so parts snap onto turned nodes directly
		bool anyNodeType{ false };      // experimental: any attachment node connects to any other; only distance is checked
		// [Dangerous] scaling parts that have an interior (habs, cockpits, bays, dockers): their interior
		// cells are not scaled with them, so doors and walkways inside stop lining up. Off by default.
		bool        scaleInteriors{ false };
		std::string interiorHints{ "Hab,Cockpit,Bay,Docker" };  // parts with an interior: names containing these
		// [Snap] how far apart two nodes may be to snap (1 = the builder's own distance), and how far (degrees)
		// a turned node's facing may be from the way one of the part's nodes faced before the turn to take its
		// type. Wider helps with parts turned by odd angles and modded parts with angled nodes.
		float snapDistanceScale{ 1.0f };
		float snapAngleTolerance{ 45.5f };


		// The one set of settings (loaded at plugin start).
		static Settings& Get() noexcept;

		// Reads the INI (missing keys keep their defaults); Save writes every value back; Sanitize clamps
		// values into their allowed ranges.
		void Load();
		void Save() const;
		void Sanitize() noexcept;
	};
}
