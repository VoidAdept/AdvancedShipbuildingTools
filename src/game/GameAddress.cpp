#include "game/GameAddress.h"
#include "game/Status.h"

#include <fstream>

namespace sac::game
{
	namespace
	{
		// Every function and data item the mod uses, as it is in 1.16.244: its start, and its
		// Address Library ID (the same IDs are present in 1.15.222 to 1.16.244).
		struct Entry
		{
			std::uint32_t rva;
			std::uint32_t id;
		};
		// To use another game function: add its 1.16.244 start and Address Library ID here. IDs can be looked
		// up in the Address Library's own tools, or by matching the 1.16.244 offsets file.
		constexpr Entry kTable[]{
			{ 0x488C10, 42969 },    // snap step
			{ 0x489AB0, 42974 },    // move held parts
			{ 0x489B70, 42975 },    // pair search
			{ 0x48A730, 42976 },    // second search
			{ 0x48B9B0, 42981 },    // second search: free-node check
			{ 0x4956B0, 43099 },    // node-frame solver
			{ 0x495B60, 43100 },    // alignment
			{ 0x495D90, 43101 },    // needed move
			{ 0x49C220, 43162 },    // placement
			{ 0x4B1FF0, 43401 },    // R / F input (start of the scanned range)
			{ 0x4B3F10, 43439 },    // R / F input (end of the scanned range)
			{ 0x4D4330, 43837 },    // floor change
			{ 0x843C30, 54174 },    // markers
			{ 0x843D10, 54176 },    // marker positions
			{ 0x845170, 54182 },    // set module angles
			{ 0x905170, 56885 },    // node taken?
			{ 0xA36410, 60065 },    // node form
			{ 0xA36480, 60066 },    // node position
			{ 0xA37C80, 60089 },    // node type check
			{ 0xB380B0, 63258 },    // reference scale
			{ 0xB3D160, 63286 },    // reference rotation
			{ 0x18C5E40, 100069 },  // object highlight
			{ 0x1EA5E60, 113588 },  // console selection (its call of the highlight is checked)
			{ 0x4F044E8, 500263 },  // the normal R / F step (data)
			{ 0x5E71728, 883606 },  // the highlighter (data)
		};
		// Addresses not in the table resolve through the nearest table entry at or below them, if within this.
		constexpr std::uint32_t kMaxInside = 0x2000;  // no function the mod patches is longer

		// Where addresses that cannot be found point: zeros, so every byte check on them fails harmlessly.
		alignas(64) std::uint8_t g_zeros[0x8000]{};

		struct Resolved
		{
			bool                                         loaded{ false };
			bool                                         reference{ false };
			std::string                                  version;
			std::filesystem::path                        file;   // the Address Library file read
			std::int32_t                                 count{ 0 };  // IDs it holds
			std::array<std::uint32_t, std::size(kTable)> offsets{};
		};

		// Reads this game version's Address Library file (Data/SFSE/Plugins/versionlib-<version>.bin) and
		// looks up every ID in the table. CommonLibSF has a reader of its own, but it stops the game with a
		// fatal error on any missing ID; this one simply leaves the address unfound.
		Resolved Load()
		{
			Resolved   r;
			const auto ver = REX::FModule::GetExecutingModule().GetFileVersion();
			r.version = ver.string(".");
			r.reference = ver == REL::Version{ 1, 16, 244, 0 };

			wchar_t exe[MAX_PATH]{};
			if (!::GetModuleFileNameW(nullptr, exe, MAX_PATH)) {
				return r;
			}
			const auto file = std::filesystem::path(exe).parent_path() / L"Data" / L"SFSE" / L"Plugins" /
			                  std::format(L"versionlib-{}.bin", ver.wstring(L"-"));
			std::ifstream in(file, std::ios::binary);
			if (!in) {
				REX::WARN("Game addresses: {} not found; the ship builder patches are off", file.filename().string());
				return r;
			}
			// format 5: file version, game version (4 x u32), name (64), pointer size, data format,
			// count; then one u32 offset per ID
			std::int32_t  format = 0;
			std::uint32_t game[4]{};
			char          name[64]{};
			std::int32_t  pointerSize = 0, dataFormat = 0, count = 0;
			in.read(reinterpret_cast<char*>(&format), 4);
			in.read(reinterpret_cast<char*>(game), sizeof(game));
			in.read(name, sizeof(name));
			in.read(reinterpret_cast<char*>(&pointerSize), 4);
			in.read(reinterpret_cast<char*>(&dataFormat), 4);
			in.read(reinterpret_cast<char*>(&count), 4);
			if (!in || format != 5 || REL::Version{ static_cast<std::uint16_t>(game[0]), static_cast<std::uint16_t>(game[1]),
											  static_cast<std::uint16_t>(game[2]), static_cast<std::uint16_t>(game[3]) } != ver) {
				REX::WARN("Game addresses: {} is not for this game version; the ship builder patches are off", file.filename().string());
				return r;
			}
			constexpr std::streamoff kHeader = 96;
			for (std::size_t i = 0; i < std::size(kTable); ++i) {
				if (kTable[i].id >= static_cast<std::uint32_t>(count)) {
					continue;
				}
				in.seekg(kHeader + static_cast<std::streamoff>(kTable[i].id) * 4);
				std::uint32_t off = 0;
				if (in.read(reinterpret_cast<char*>(&off), 4)) {
					r.offsets[i] = off;
				}
			}
			r.file = file;
			r.count = count;
			r.loaded = true;
			return r;
		}

		const Resolved& Get()
		{
			static const Resolved r = Load();
			return r;
		}

		// the table entry an address lies in (-1: none)
		int EntryOf(std::uint32_t a_rva)
		{
			int best = -1;
			for (int i = 0; i < static_cast<int>(std::size(kTable)); ++i) {
				if (kTable[i].rva <= a_rva && a_rva - kTable[i].rva < kMaxInside && (best < 0 || kTable[i].rva > kTable[best].rva)) {
					best = i;
				}
			}
			return best;
		}
	}

	bool Found(std::uint32_t a_rva)
	{
		const auto& r = Get();
		const int   i = EntryOf(a_rva);
		return r.loaded && i >= 0 && r.offsets[static_cast<std::size_t>(i)] != 0;
	}

	std::uintptr_t At(std::uint32_t a_rva)
	{
		const auto& r = Get();
		const int   i = EntryOf(a_rva);
		if (!r.loaded || i < 0 || !r.offsets[static_cast<std::size_t>(i)]) {
			return reinterpret_cast<std::uintptr_t>(g_zeros) + (a_rva & 0x3FFF);  // reads as zeros: no check passes
		}
		static const auto base = reinterpret_cast<std::uintptr_t>(::GetModuleHandleW(nullptr));
		return base + r.offsets[static_cast<std::size_t>(i)] + (a_rva - kTable[i].rva);
	}

	std::uintptr_t ById(std::uint32_t a_id)
	{
		const auto& r = Get();
		if (!r.loaded || a_id >= static_cast<std::uint32_t>(r.count)) {
			return 0;
		}
		std::ifstream in(r.file, std::ios::binary);
		std::uint32_t off = 0;
		if (!in || !in.seekg(96 + static_cast<std::streamoff>(a_id) * 4) || !in.read(reinterpret_cast<char*>(&off), 4) || !off) {
			return 0;
		}
		static const auto base = reinterpret_cast<std::uintptr_t>(::GetModuleHandleW(nullptr));
		return base + off;
	}

	bool IsReferenceVersion() { return Get().reference; }

	void Report()
	{
		const auto& r = Get();
		std::size_t found = 0;
		for (const auto off : r.offsets) {
			found += off ? 1 : 0;
		}
		REX::INFO("Game {}{}: {} of {} addresses found through the Address Library", r.version,
			r.reference ? " (the version the mod was made on)" : " (not the version the mod was made on: every patch is checked before use)",
			found, std::size(kTable));
		status::Set("Game addresses", found == std::size(kTable),
			std::format("{} of {} found for game {}{}", found, std::size(kTable), r.version, r.reference ? "" : ", not the version the mod was made on"));
	}
}
