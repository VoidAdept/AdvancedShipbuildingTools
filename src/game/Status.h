#pragma once
// =====================================================================================================
// Status.h -- which of the mod's features are working on this game version
// =====================================================================================================
//
// Every patch site is checked byte for byte before it is written, and a feature whose code no longer
// matches (a game update moved or changed it) switches itself off. That used to be said only in the
// log, so after a game update players saw "snapping broke" without knowing why. Each feature now
// records here whether it is on, and why not; the axis panel shows the ones that are off, and the
// self-test at load writes the whole list as one log line.

#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace sac::status
{
	struct Feature
	{
		std::string name;    // what the player would call it ("Snapping onto turned parts")
		bool        on{ false };
		std::string detail;  // why it is off, or how much of it is on ("6 of 6 call sites")
	};

	namespace detail
	{
		inline std::mutex& Lock()
		{
			static std::mutex m;
			return m;
		}
		inline std::vector<Feature>& List()
		{
			static std::vector<Feature> v;
			return v;
		}
	}

	// Records (or updates) a feature's state.
	inline void Set(std::string_view a_name, bool a_on, std::string_view a_detail = {})
	{
		std::scoped_lock guard(detail::Lock());
		auto&            list = detail::List();
		for (auto& f : list) {
			if (f.name == a_name) {
				f.on = a_on;
				f.detail = a_detail;
				return;
			}
		}
		list.push_back({ std::string(a_name), a_on, std::string(a_detail) });
	}

	[[nodiscard]] inline std::vector<Feature> All()
	{
		std::scoped_lock guard(detail::Lock());
		return detail::List();
	}

	[[nodiscard]] inline std::size_t OffCount()
	{
		std::scoped_lock guard(detail::Lock());
		std::size_t      n = 0;
		for (const auto& f : detail::List()) {
			n += f.on ? 0 : 1;
		}
		return n;
	}

	// One line for the log: "Self-test: 9 of 10 features on; off: Snap distance (check not as expected)".
	[[nodiscard]] inline std::string Summary()
	{
		const auto  list = All();
		std::size_t on = 0;
		std::string off;
		for (const auto& f : list) {
			if (f.on) {
				++on;
			} else {
				off += (off.empty() ? "" : "; ") + f.name + (f.detail.empty() ? "" : " (" + f.detail + ")");
			}
		}
		return std::to_string(on) + " of " + std::to_string(list.size()) + " features on" + (off.empty() ? "" : "; off: " + off);
	}
}
