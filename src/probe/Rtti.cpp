// Rtti.cpp -- see Rtti.h. How a class name is found from an object (x64 MSVC):
//   object -> vtable pointer -> the 8 bytes just before the vtable point at the CompleteObjectLocator
//   -> its TypeDescriptor holds the decorated name (".?AVTESObjectREFR@@"), and its ClassHierarchy-
//   Descriptor lists every base class. All offsets in these records are relative to the game's image.
// Memory is checked with VirtualQuery (committed, readable, no guard page) before it is read, and the
// readable regions found are cached so the many reads of a memory walk stay cheap.
#include "probe/Rtti.h"

namespace sac::rtti
{
	namespace
	{
		// x64 MSVC RTTI structures (all offsets are image-relative).
		struct CompleteObjectLocator
		{
			std::uint32_t signature;  // 1 on x64
			std::uint32_t offset;
			std::uint32_t cdOffset;
			std::int32_t  typeDescriptor;
			std::int32_t  classDescriptor;
			std::int32_t  self;
		};

		struct ClassHierarchyDescriptor
		{
			std::uint32_t signature;
			std::uint32_t attributes;
			std::uint32_t numBaseClasses;
			std::int32_t  baseClassArray;
		};

		struct BaseClassDescriptor
		{
			std::int32_t  typeDescriptor;
			std::uint32_t numContainedBases;
			std::int32_t  pmd[3];
			std::uint32_t attributes;
			std::int32_t  hierarchyDescriptor;
		};

		constexpr std::size_t kTypeNameOffset = 0x10;  // TypeDescriptor: vfptr, spare, name[]
		constexpr std::size_t kMaxNameLen = 256;
		constexpr std::uint32_t kMaxBases = 64;

		// The decorated name stored in a TypeDescriptor (checked readable first).
		bool ReadName(std::uintptr_t a_typeDescriptor, std::string& a_out) noexcept
		{
			char buf[kMaxNameLen]{};
			if (!SafeCopy(a_typeDescriptor + kTypeNameOffset, buf, sizeof(buf) - 1)) {
				return false;
			}
			buf[sizeof(buf) - 1] = '\0';
			if (buf[0] != '.' || buf[1] != '?') {
				return false;
			}
			a_out.assign(buf);
			return true;
		}
	}

	// The address range of Starfield.exe in memory (vtables and RTTI records must lie inside it).
	const ImageRange& GameImage() noexcept
	{
		static const ImageRange range = [] {
			ImageRange r;
			const auto base = reinterpret_cast<std::uintptr_t>(::GetModuleHandleW(nullptr));
			if (!base) {
				return r;
			}
			const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
			const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
			r.base = base;
			r.end = base + nt->OptionalHeader.SizeOfImage;
			return r;
		}();
		return range;
	}

	namespace
	{
		// Small cache of committed, readable regions. VirtualQuery is a syscall; a scan touches the
		// same heap regions over and over.
		struct RegionCache
		{
			static constexpr std::size_t kSize = 64;
			std::array<std::pair<std::uintptr_t, std::uintptr_t>, kSize> entries{};
			std::size_t next{ 0 };
			std::mutex  lock;
		};

		RegionCache& Cache() noexcept
		{
			static RegionCache cache;
			return cache;
		}

		// Asks Windows whether the page at a_addr can be read; remembers the region in the cache if so.
		bool QueryReadable(std::uintptr_t a_addr, std::uintptr_t& a_regionEnd) noexcept
		{
			MEMORY_BASIC_INFORMATION mbi{};
			if (::VirtualQuery(reinterpret_cast<LPCVOID>(a_addr), &mbi, sizeof(mbi)) != sizeof(mbi)) {
				return false;
			}
			if (mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0) {
				return false;
			}
			constexpr DWORD readable = PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ |
			                           PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
			if ((mbi.Protect & readable) == 0) {
				return false;
			}
			a_regionEnd = reinterpret_cast<std::uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
			auto& cache = Cache();
			std::scoped_lock guard(cache.lock);
			cache.entries[cache.next] = { reinterpret_cast<std::uintptr_t>(mbi.BaseAddress), a_regionEnd };
			cache.next = (cache.next + 1) % RegionCache::kSize;
			return true;
		}

		// True if [a_addr, a_end) lies inside a region recently found readable.
		bool CachedReadable(std::uintptr_t a_addr, std::uintptr_t a_end) noexcept
		{
			auto& cache = Cache();
			std::scoped_lock guard(cache.lock);
			for (const auto& [lo, hi] : cache.entries) {
				if (a_addr >= lo && a_end <= hi) {
					return true;
				}
			}
			return false;
		}
	}

	bool IsReadable(std::uintptr_t a_addr, std::size_t a_size) noexcept
	{
		if (a_addr < 0x10000 || a_addr > 0x00007FFFFFFFFFFFull) {
			return false;
		}
		const std::uintptr_t end = a_addr + a_size;
		// The game image (vtables, RTTI, statics) is always mapped while the game runs.
		const auto& image = GameImage();
		if (image.Contains(a_addr) && end <= image.end) {
			return true;
		}
		if (CachedReadable(a_addr, end)) {
			return true;
		}
		std::uintptr_t cursor = a_addr;
		while (cursor < end) {
			std::uintptr_t regionEnd = 0;
			if (!QueryReadable(cursor, regionEnd) || regionEnd <= cursor) {
				return false;
			}
			cursor = regionEnd;
		}
		return true;
	}

	// SEH must live in functions without C++ objects that need unwinding.
	static bool RawCopy(const void* a_src, void* a_dst, std::size_t a_size) noexcept
	{
		__try {
			std::memcpy(a_dst, a_src, a_size);
			return true;
		} __except (EXCEPTION_EXECUTE_HANDLER) {
			return false;
		}
	}

	bool SafeCopy(std::uintptr_t a_addr, void* a_dst, std::size_t a_size) noexcept
	{
		return IsReadable(a_addr, a_size) && RawCopy(reinterpret_cast<const void*>(a_addr), a_dst, a_size);
	}

	bool SafeReadPtr(std::uintptr_t a_addr, std::uintptr_t& a_out) noexcept
	{
		return SafeCopy(a_addr, &a_out, sizeof(a_out));
	}

	std::string Demangle(std::string_view a_decorated)
	{
		// Strip ".?AV" / ".?AU" and the trailing "@@", then reverse the '@'-separated scopes.
		std::string_view s = a_decorated;
		if (s.starts_with(".?AV") || s.starts_with(".?AU")) {
			s.remove_prefix(4);
		}
		if (s.ends_with("@@")) {
			s.remove_suffix(2);
		}
		if (s.find('?') != std::string_view::npos || s.find('$') != std::string_view::npos) {
			return std::string(a_decorated);  // templates/lambdas: keep raw, still unique
		}
		std::vector<std::string_view> parts;
		std::size_t                   start = 0;
		while (start <= s.size()) {
			const auto at = s.find('@', start);
			parts.push_back(s.substr(start, at == std::string_view::npos ? std::string_view::npos : at - start));
			if (at == std::string_view::npos) {
				break;
			}
			start = at + 1;
		}
		std::string out;
		for (auto it = parts.rbegin(); it != parts.rend(); ++it) {
			if (it->empty()) {
				continue;
			}
			if (!out.empty()) {
				out += "::";
			}
			out += *it;
		}
		return out;
	}

	// ---- Per-vtable cache ------------------------------------------------------------------------------
	// A class's vtable sits in the game image and never moves, and its RTTI never changes, so everything
	// RTTI can say about an object depends only on its vtable pointer. The first question about a vtable
	// walks the records (a few guarded reads per base class, plus demangling); every later question about
	// any object of that class is one map lookup. The mod asks "is this a TESObjectREFR?" thousands of
	// times per scan, so this is most of what a scan used to cost.
	namespace
	{
		struct VTableInfo
		{
			bool                                     valid{ false };    // a well-formed locator was found
			bool                                     primary{ false };  // the object starts at the complete object
			std::string                              name;              // most-derived class
			std::vector<std::pair<std::string, bool>> bases;            // name, and "at offset 0, not virtual"
		};

		struct VTableCache
		{
			static constexpr std::size_t kMaxEntries = 1 << 16;  // garbage pointers from memory walks add up
			std::shared_mutex lock;
			std::unordered_map<std::uintptr_t, std::shared_ptr<const VTableInfo>> map;
		};

		VTableCache& VTables() noexcept
		{
			static VTableCache cache;
			return cache;
		}

		std::shared_ptr<const VTableInfo> BuildInfo(std::uintptr_t a_vtbl)
		{
			auto info = std::make_shared<VTableInfo>();
			const auto& image = GameImage();
			std::uintptr_t colAddr = 0;
			CompleteObjectLocator col{};
			if (!SafeReadPtr(a_vtbl - sizeof(void*), colAddr) || !image.Contains(colAddr) ||
				!SafeCopy(colAddr, &col, sizeof(col)) || col.signature != 1 ||
				image.base + static_cast<std::uint32_t>(col.self) != colAddr) {
				return info;
			}
			const auto base = image.base;
			std::string raw;
			if (!ReadName(base + static_cast<std::uint32_t>(col.typeDescriptor), raw)) {
				return info;
			}
			info->valid = true;
			info->primary = col.offset == 0;
			info->name = Demangle(raw);
			ClassHierarchyDescriptor chd{};
			if (!SafeCopy(base + static_cast<std::uint32_t>(col.classDescriptor), &chd, sizeof(chd))) {
				return info;
			}
			const std::uint32_t count = std::min(chd.numBaseClasses, kMaxBases);
			for (std::uint32_t i = 0; i < count; ++i) {
				std::int32_t bcdRva = 0;
				if (!SafeCopy(base + static_cast<std::uint32_t>(chd.baseClassArray) + i * sizeof(std::int32_t), &bcdRva,
						sizeof(bcdRva))) {
					break;
				}
				BaseClassDescriptor bcd{};
				if (!SafeCopy(base + static_cast<std::uint32_t>(bcdRva), &bcd, sizeof(bcd))) {
					break;
				}
				std::string bname;
				if (ReadName(base + static_cast<std::uint32_t>(bcd.typeDescriptor), bname)) {
					// pmd = { mdisp, pdisp, vdisp }; pdisp == -1 means not a virtual base.
					info->bases.emplace_back(Demangle(bname), bcd.pmd[0] == 0 && bcd.pmd[1] == -1);
				}
			}
			return info;
		}

		// What RTTI says about the object's class, or null if the object has no readable vtable in the image.
		std::shared_ptr<const VTableInfo> InfoOf(const void* a_object)
		{
			std::uintptr_t vtbl = 0;
			if (!a_object || !SafeReadPtr(reinterpret_cast<std::uintptr_t>(a_object), vtbl) || !GameImage().Contains(vtbl)) {
				return nullptr;
			}
			auto& cache = VTables();
			{
				std::shared_lock guard(cache.lock);
				if (const auto it = cache.map.find(vtbl); it != cache.map.end()) {
					return it->second;
				}
			}
			auto info = BuildInfo(vtbl);
			std::unique_lock guard(cache.lock);
			if (cache.map.size() >= VTableCache::kMaxEntries) {
				cache.map.clear();
			}
			cache.map.emplace(vtbl, info);
			return info;
		}
	}

	std::string ClassName(const void* a_object)
	{
		const auto info = InfoOf(a_object);
		return info && info->valid ? info->name : std::string();
	}

	std::vector<std::string> Hierarchy(const void* a_object)
	{
		std::vector<std::string> out;
		if (const auto info = InfoOf(a_object); info && info->valid) {
			for (const auto& [name, atZero] : info->bases) {
				out.push_back(name);
			}
		}
		return out;
	}

	bool IsA(const void* a_object, std::string_view a_base)
	{
		const auto info = InfoOf(a_object);
		if (!info || !info->valid || !info->primary) {
			return false;  // no class, or a pointer into a secondary base sub-object
		}
		for (const auto& [name, atZero] : info->bases) {
			if (name == a_base) {
				return atZero;
			}
		}
		return false;
	}

	bool DerivesFrom(const void* a_object, std::string_view a_base)
	{
		for (const auto& name : Hierarchy(a_object)) {
			if (name == a_base) {
				return true;
			}
		}
		return false;
	}
}
