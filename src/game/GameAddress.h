#pragma once
// =====================================================================================================
// GameAddress.h -- finding the game's code on any game version
// =====================================================================================================
//
// The mod's patch sites and calls are written as addresses in Starfield 1.16.244, the version it was
// made and tested on (e.g. game::At(0x4D4330) is the builder's floor change there). On the running game
// each is found through the Address Library for SFSE Plugins (a separate download that maps a stable ID
// to each function and data item for every game version): by the ID of the function (or data) the
// address lies in, plus its offset inside it. That follows the code when a game update moves it.
//
// An address that cannot be found (no Address Library for this game version, or the function is
// gone) comes back as a block of zeros: every byte check made on it fails, so the feature that
// needs it stays off instead of patching the wrong place. Every patch site is checked byte for
// byte before it is written.
namespace sac::game
{
	// The running game's address for an address given as it is in 1.16.244. Never null: an address that
	// cannot be found reads as zeros (see above).
	[[nodiscard]] std::uintptr_t At(std::uint32_t a_rva1_16_244);
	// Whether At would find the real address (rather than the block of zeros).
	[[nodiscard]] bool           Found(std::uint32_t a_rva1_16_244);

	// An address by its Address Library ID alone (for data the mod only reads), or 0 if this game
	// version's Address Library does not have it. Unlike CommonLibSF's REL::ID, a missing ID is not fatal.
	[[nodiscard]] std::uintptr_t ById(std::uint32_t a_id);

	// The running game is the version the mod was made on (struct offsets are known to match).
	[[nodiscard]] bool IsReferenceVersion();

	// Logs the game version and how many of the mod's addresses were found (once, at load).
	void Report();
}
