#pragma once
// Starfield's own UI typeface for the overlay.
//
// The game's menus use NB Architekt (regular and light), stored as Flash DefineFont3 outlines in
// Interface/fonts_en.swf inside "Starfield - Interface.ba2". The typeface is commercial, so the mod
// does not ship it: at startup it reads the player's own copy (a loose file if a font mod provides
// one, else the archive), converts the outlines to TrueType and writes them into SFSE Menu
// Framework's font folder, where the overlay picks them up by name.

namespace sac::font
{
	// Font file stems for SFSEMenuFramework::PushFont, empty when a font is unavailable.
	struct GameFonts
	{
		std::string regular;  // NB Architekt Light (body text, values)
		std::string bold;     // NB Architekt (headings, buttons)
	};

	// Runs once at plugin load; cheap when the converted files already exist.
	void PrepareGameFonts();

	[[nodiscard]] const GameFonts& Get() noexcept;

	// Converts one DefineFont3 tag body (everything after the tag header) to a TrueType file.
	// Exposed for the unit tests.
	[[nodiscard]] std::vector<std::uint8_t> DefineFont3ToTrueType(std::span<const std::uint8_t> a_tag, std::string_view a_family,
		std::string* a_fontName = nullptr);
}
