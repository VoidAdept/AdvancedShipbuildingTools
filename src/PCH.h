// =====================================================================================================
// PCH.h -- the precompiled header: library and system headers every source file needs
// =====================================================================================================
#pragma once

// CommonLibSF first: its headers must be parsed before <windows.h> defines macros such as ERROR,
// near and far, which collide with identifiers in RE/REX headers.
#include <RE/Starfield.h>
#include <SFSE/SFSE.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <deque>
#include <filesystem>
#include <format>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <windows.h>

// SFSE Menu Framework SDK (includes <windows.h> and wincrypt itself; must come after it).
#include <SFSEMCP/SFSEMenuFramework.hpp>

// Neutralise Windows macros that clash with engine field names used in our sources.
#undef ERROR
#undef near
#undef far
#undef GetObject

// Everything in the mod lives in namespace sac (from the mod's old name, Shipbuilding Axis Control).
namespace sac
{
	inline constexpr std::string_view kModName = "Advanced Shipbuilding Tools";
}
