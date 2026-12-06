#include "probe/GraphScan.h"

#include "probe/Rtti.h"

namespace sac::probe
{
	namespace
	{
		// A value worth following: aligned, in the user address range, and not into the game's executable.
		bool LooksLikeHeapPointer(std::uintptr_t v) noexcept
		{
			// User-mode canonical range, 8-byte aligned, outside the game image (statics are reached
			// through singletons, not through the menu graph).
			return v >= 0x10000 && v <= 0x00007FFFFFFFFFF0ull && (v & 7) == 0 && !rtti::GameImage().Contains(v);
		}
	}

	ScanJob::ScanJob(const void* a_root, std::string_view a_rootName, ScanOptions a_options) :
		_options(std::move(a_options)), _rootName(a_rootName)
	{
		const auto root = reinterpret_cast<std::uintptr_t>(a_root);
		if (!root) {
			_done = true;
			return;
		}
		_nodes.push_back({ root, -1, 0, 0, false });
		_queue.push_back(0);
		_seen.insert(root);
	}

	// "menu+0x2A8 -> +0x40 -> [raw]+0x18": built only for what is recorded or reported (building it for
	// every pointer followed used to cost more than the walk itself).
	std::string ScanJob::PathOf(int a_node) const
	{
		std::vector<int> chain;
		for (int i = a_node; i >= 0; i = _nodes[static_cast<std::size_t>(i)].parent) {
			chain.push_back(i);
		}
		std::string out(_rootName);
		for (auto it = chain.rbegin() + 1; it < chain.rend(); ++it) {
			const auto& n = _nodes[static_cast<std::size_t>(*it)];
			const auto& parent = _nodes[static_cast<std::size_t>(n.parent)];
			out += std::format(" -> {}+0x{:X}", parent.raw ? "[raw]" : "", n.offset);
		}
		return out;
	}

	// The breadth-first walk described in GraphScan.h. Each object's first bytes (bytesPerObject) are read;
	// the optional onBlock callback sees every block read (used for memory searches); objects with no RTTI
	// (plain arrays and structs) are followed too, but only rawBytes of them. Runs until done, the total
	// budget is spent, or this slice's time is up; then it can carry on from where it stopped next frame.
	bool ScanJob::Step(double a_sliceMs)
	{
		if (_done) {
			return true;
		}
		using Clock = std::chrono::steady_clock;
		const auto start = Clock::now();
		const auto slice = [&] { return std::chrono::duration<double, std::milli>(Clock::now() - start).count(); };
		const auto outOfTime = [&] { return _result.elapsedMs + slice() > _options.budgetMs || slice() > a_sliceMs; };

		std::vector<std::uintptr_t> buffer;
		while (!_queue.empty()) {
			if (_result.objects.size() >= _options.maxObjects || _result.elapsedMs + slice() > _options.budgetMs) {
				_result.truncated = true;
				break;
			}
			if (slice() > a_sliceMs) {
				_result.elapsedMs += slice();
				return false;  // more next time
			}
			const int  index = _queue.front();
			_queue.pop_front();
			const auto w = _nodes[static_cast<std::size_t>(index)];  // copy: _nodes grows below

			std::string className;
			if (!w.raw) {
				FoundObject obj;
				obj.address = w.address;
				obj.className = rtti::ClassName(reinterpret_cast<const void*>(w.address));
				obj.path = PathOf(index);
				obj.depth = w.depth;
				if (!obj.className.empty()) {
					const auto* p = reinterpret_cast<const void*>(w.address);
					obj.isReference = rtti::IsA(p, "TESObjectREFR");
					obj.isCamera = rtti::IsA(p, "NiCamera");
					obj.isAVObject = obj.isCamera || rtti::IsA(p, "NiAVObject");
				}
				className = obj.className;
				_result.objects.push_back(std::move(obj));
			}

			if (w.depth >= _options.maxDepth) {
				continue;
			}

			const std::size_t bytes = w.raw ? _options.rawBytes : _options.bytesPerObject;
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
			if (_options.onBlock) {
				_options.onBlock(w.address, PathOf(index), className, reinterpret_cast<const std::uint64_t*>(buffer.data()), slots);
			}
			for (std::size_t i = 0; i < slots; ++i) {
				if ((i & 15) == 15 && outOfTime()) {
					break;
				}
				const auto value = buffer[i];
				// Slot 0 of a polymorphic object is its vtable; skip it.
				if ((!w.raw && i == 0) || !LooksLikeHeapPointer(value) || _seen.contains(value)) {
					continue;
				}
				++_result.pointersVisited;
				const bool polymorphic = !rtti::ClassName(reinterpret_cast<const void*>(value)).empty();
				if (!polymorphic && w.raw) {
					continue;  // only one level of raw indirection
				}
				if (!polymorphic && !rtti::IsReadable(value, 0x40)) {
					continue;
				}
				_seen.insert(value);
				_nodes.push_back({ value, index, static_cast<std::uint32_t>(i * sizeof(std::uintptr_t)), w.depth + 1, !polymorphic });
				_queue.push_back(static_cast<int>(_nodes.size() - 1));
			}
		}
		_result.elapsedMs += slice();
		_done = true;
		return true;
	}

	ScanResult ScanFrom(const void* a_root, std::string_view a_rootName, const ScanOptions& a_options)
	{
		ScanJob job(a_root, a_rootName, a_options);
		job.Step(a_options.budgetMs + 1.0);
		return job.TakeResult();
	}
}
