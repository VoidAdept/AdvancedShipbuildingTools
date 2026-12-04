#pragma once

// Profiler.h -- a tiny frame-time profiler for the diagnostics log.
//
// Stages are timed with a scoped Timer; a Profiler collects how often each ran, the total time and the
// worst single run, and Report() turns that into one log line (then starts over). Only used with
// [Debug] bDiagnostics=1; the cost when timing is one clock read at each end of a stage.
// Not thread-safe: use one Profiler per thread.

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <format>
#include <string>
#include <string_view>
#include <vector>

namespace sac::core
{
	class Profiler
	{
	public:
		using Clock = std::chrono::steady_clock;

		// Times one stage for as long as it lives. A null profiler times nothing.
		class Timer
		{
		public:
			Timer(Profiler* a_profiler, std::string_view a_stage) noexcept :
				_profiler(a_profiler), _stage(a_stage)
			{
				if (_profiler) {
					_start = Clock::now();
				}
			}
			~Timer()
			{
				if (_profiler) {
					_profiler->Add(_stage, std::chrono::duration<double, std::milli>(Clock::now() - _start).count());
				}
			}
			Timer(const Timer&) = delete;
			Timer& operator=(const Timer&) = delete;

		private:
			Profiler*         _profiler;
			std::string_view  _stage;  // must be a string literal (kept by reference)
			Clock::time_point _start{};
		};

		// Records one run of a stage taking a_ms milliseconds.
		void Add(std::string_view a_stage, double a_ms)
		{
			auto it = std::ranges::find_if(_stages, [&](const Stage& s) { return s.name == a_stage; });
			if (it == _stages.end()) {
				_stages.push_back({ a_stage });
				it = _stages.end() - 1;
			}
			++it->runs;
			it->totalMs += a_ms;
			it->worstMs = (std::max)(it->worstMs, a_ms);
		}

		// Counts one frame (for the per-frame averages).
		void Frame() noexcept { ++_frames; }

		[[nodiscard]] std::uint64_t Frames() const noexcept { return _frames; }

		// One line: per stage, the average per frame, the worst single run and how many runs; stages sorted
		// by total time. Starts a new period afterwards.
		std::string Report(std::string_view a_title)
		{
			std::ranges::sort(_stages, [](const Stage& a, const Stage& b) { return a.totalMs > b.totalMs; });
			const double frames = _frames ? static_cast<double>(_frames) : 1.0;
			std::string  out = std::format("{} ({} frames):", a_title, _frames);
			for (const auto& s : _stages) {
				out += std::format(" {} {:.3f}/frame worst {:.2f} ms ({}x);", s.name, s.totalMs / frames, s.worstMs, s.runs);
			}
			_stages.clear();
			_frames = 0;
			return out;
		}

	private:
		struct Stage
		{
			std::string_view name;
			std::uint64_t    runs{ 0 };
			double           totalMs{ 0.0 };
			double           worstMs{ 0.0 };
		};
		std::vector<Stage> _stages;
		std::uint64_t      _frames{ 0 };
	};
}
