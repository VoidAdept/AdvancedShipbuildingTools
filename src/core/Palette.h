#pragma once
#include <cstddef>
#include <cstdint>

namespace sac
{
	// Colours for the right-click list's rows and the parts they tint (0xRRGGBB): distinct, bright
	// enough to see on a hull.
	inline constexpr std::uint32_t kPickPalette[]{ 0xFFC400, 0x00C8FF, 0xFF40A0, 0x50E65A, 0xAA6EFF, 0xFF7828, 0x28F0C8, 0xFFFF6E, 0x78A0FF,
		0xE64646 };

	[[nodiscard]] constexpr std::uint32_t PickRGB(std::size_t a_i) noexcept { return kPickPalette[a_i % std::size(kPickPalette)]; }
}
