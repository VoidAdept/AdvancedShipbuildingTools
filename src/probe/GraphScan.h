#pragma once
// =====================================================================================================
// GraphScan.h -- exploring the objects reachable from one object
// =====================================================================================================
//
// Walks memory reachable from a root object (the ship builder menu), breadth first: every 8-byte value
// that could be a pointer is followed, polymorphic objects are identified by RTTI, and every world
// reference, 3D object, cell and camera found is reported with the path that led to it. This is how the
// mod finds the builder's parts and camera without hard-coded offsets. A time and object budget keeps
// each scan short.

namespace sac::probe
{
	struct FoundObject
	{
		std::uintptr_t address{ 0 };
		std::string    className;
		std::string    path;   // e.g. "menu+0x2A8 -> +0x40 -> [raw]+0x18"
		int            depth{ 0 };
		bool           isReference{ false };  // derives from TESObjectREFR
		bool           isCamera{ false };     // derives from NiCamera
		bool           isAVObject{ false };   // derives from NiAVObject
	};

	struct ScanOptions
	{
		int         maxDepth{ 3 };
		std::size_t bytesPerObject{ 0x600 };
		std::size_t rawBytes{ 0x200 };       // bytes scanned in non-polymorphic blocks (arrays, structs)
		std::size_t maxObjects{ 6000 };
		double      budgetMs{ 25.0 };  // hard wall-clock limit; the scan stops (truncated) when exceeded
		// Optional: called for every block read (objects and raw blocks) with its readable bytes.
		std::function<void(std::uintptr_t a_address, const std::string& a_path, const std::string& a_class,
			const std::uint64_t* a_data, std::size_t a_count)>
			onBlock;
	};

	struct ScanResult
	{
		std::vector<FoundObject> objects;
		std::size_t              pointersVisited{ 0 };
		bool                     truncated{ false };
		double                   elapsedMs{ 0.0 };
	};

	[[nodiscard]] ScanResult ScanFrom(const void* a_root, std::string_view a_rootName, const ScanOptions& a_options);
}
