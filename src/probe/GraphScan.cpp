#include "probe/GraphScan.h"

#include "probe/Rtti.h"

namespace sac::probe
{
	namespace
	{
		struct Work
		{
			std::uintptr_t address;
			std::string    path;
			int            depth;
			bool           raw;  // non-polymorphic block: scan it but do not record it
		};

		// A value worth following: aligned, in the user address range, and not into the game's executable.
		bool LooksLikeHeapPointer(std::uintptr_t v) noexcept
		{
			// User-mode canonical range, 8-byte aligned, outside the game image (statics are reached
			// through singletons, not through the menu graph).
			return v >= 0x10000 && v <= 0x00007FFFFFFFFFF0ull && (v & 7) == 0 && !rtti::GameImage().Contains(v);
		}
	}

	// The breadth-first walk described in GraphScan.h. Each object's first bytes (bytesPerObject) are read;
	// the optional onBlock callback sees every block read (used for memory searches); objects with no RTTI
	// (plain arrays and structs) are followed too, but only rawBytes of them.
	ScanResult ScanFrom(const void* a_root, std::string_view a_rootName, const ScanOptions& a_options)
	{
		ScanResult                         result;
		std::deque<Work>                   queue;
		std::unordered_set<std::uintptr_t> seen;

		const auto root = reinterpret_cast<std::uintptr_t>(a_root);
		if (!root) {
			return result;
		}
		queue.push_back({ root, std::string(a_rootName), 0, false });
		seen.insert(root);

		std::vector<std::uintptr_t> buffer;

		using Clock = std::chrono::steady_clock;
		const auto start = Clock::now();
		const auto elapsed = [&] { return std::chrono::duration<double, std::milli>(Clock::now() - start).count(); };

		while (!queue.empty()) {
			if (result.objects.size() >= a_options.maxObjects || elapsed() > a_options.budgetMs) {
				result.truncated = true;
				break;
			}
			const Work w = std::move(queue.front());
			queue.pop_front();

			if (!w.raw) {
				FoundObject obj;
				obj.address = w.address;
				obj.className = rtti::ClassName(reinterpret_cast<const void*>(w.address));
				obj.path = w.path;
				obj.depth = w.depth;
				if (!obj.className.empty()) {
					const auto* p = reinterpret_cast<const void*>(w.address);
					obj.isReference = rtti::IsA(p, "TESObjectREFR");
					obj.isCamera = rtti::IsA(p, "NiCamera");
					obj.isAVObject = obj.isCamera || rtti::IsA(p, "NiAVObject");
				}
				result.objects.push_back(std::move(obj));
			}

			if (w.depth >= a_options.maxDepth) {
				continue;
			}

			const std::size_t bytes = w.raw ? a_options.rawBytes : a_options.bytesPerObject;
			buffer.assign(bytes / sizeof(std::uintptr_t), 0);
			// Copy as much of the block as is readable (objects can sit near the end of a region).
			std::size_t got = bytes;
			while (got >= sizeof(std::uintptr_t) && !rtti::SafeCopy(w.address, buffer.data(), got)) {
				got /= 2;
			}
			if (got < sizeof(std::uintptr_t)) {
				continue;
			}

			const std::size_t slots = got / sizeof(std::uintptr_t);
			if (a_options.onBlock) {
				a_options.onBlock(w.address, w.path, w.raw ? std::string{} : rtti::ClassName(reinterpret_cast<const void*>(w.address)),
					reinterpret_cast<const std::uint64_t*>(buffer.data()), slots);
			}
			for (std::size_t i = 0; i < slots; ++i) {
				if ((i & 15) == 15 && elapsed() > a_options.budgetMs) {
					break;
				}
				const auto value = buffer[i];
				// Slot 0 of a polymorphic object is its vtable; skip it.
				if ((!w.raw && i == 0) || !LooksLikeHeapPointer(value) || seen.contains(value)) {
					continue;
				}
				++result.pointersVisited;
				const bool polymorphic = !rtti::ClassName(reinterpret_cast<const void*>(value)).empty();
				if (!polymorphic && w.raw) {
					continue;  // only one level of raw indirection
				}
				if (!polymorphic && !rtti::IsReadable(value, 0x40)) {
					continue;
				}
				seen.insert(value);
				queue.push_back({ value,
					std::format("{} -> {}+0x{:X}", w.path, w.raw ? "[raw]" : "", i * sizeof(std::uintptr_t)),
					w.depth + 1, !polymorphic });
			}
		}
		result.elapsedMs = elapsed();
		return result;
	}
}
