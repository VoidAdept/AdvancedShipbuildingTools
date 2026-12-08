// CoSave.cpp -- reading and writing the per-save files (see CoSave.h for what they hold and why).
//
// Knowing WHICH save is being written or loaded is the hard part: Starfield's save events do not name
// the file. So the game's own calls to the Windows file functions are watched (by redirecting its import
// table entries, which only affects the game's executable), and the last .sfs file it wrote or read is
// remembered. The co-save is written when the save completes and read when a load completes.
#include "game/CoSave.h"

#include <fstream>
#include <sstream>
#include <thread>

// (shlobj.h cannot follow PCH.h, which undefines near/far for the engine headers)
extern "C" __declspec(dllimport) HRESULT __stdcall SHGetKnownFolderPath(const GUID& rfid, DWORD dwFlags, HANDLE hToken, PWSTR* ppszPath);
extern "C" __declspec(dllimport) void __stdcall CoTaskMemFree(LPVOID pv);

namespace sac::cosave
{
	namespace
	{
		// Milliseconds since Windows started.
		std::uint64_t NowMs() noexcept
		{
			return static_cast<std::uint64_t>(::GetTickCount64());
		}

		// ---- the store ------------------------------------------------------------------------

		std::mutex                 g_lock;
		std::vector<ShipRec>       g_ships;
		std::mutex                 g_writeLock;  // co-save files are written one at a time
		std::atomic<std::uint32_t> g_generation{ 0 };
		std::atomic<std::uint64_t> g_uid{ 1 };

		// ---- which save file is being written or read -----------------------------------------

		std::mutex            g_fileLock;
		std::filesystem::path g_saveDir;    // where the saves are (learned from the files seen)
		std::filesystem::path g_lastRead;   // last save file opened for reading
		std::filesystem::path g_lastWrite;  // last save file written (or renamed into place)
		std::uint64_t         g_lastWriteMs{ 0 };
		bool                  g_writePending{ false };  // written, no co-save for it yet
		bool                  g_loading{ false };       // a load has begun
		bool                  g_loadDone{ false };      // ... and its co-save has been read
		std::filesystem::path g_loadPath;               // first save file read since the load began
		float                 g_saveStamp{ 0.0f };      // game time when the save began

		RE::TESGlobal* g_days{ nullptr };

		// In-game days passed: stamped into each co-save, to recognise the right one when the save file's name
		// was not seen being read.
		float GameDays()
		{
			return g_days ? g_days->GetValue() : 0.0f;
		}

		// True for Starfield save files (*.sfs).
		bool IsSaveFile(const std::wstring_view a_name)
		{
			if (a_name.size() < 4) {
				return false;
			}
			const auto ext = a_name.substr(a_name.size() - 4);
			return (ext[0] == L'.') && (ext[1] == L's' || ext[1] == L'S') && (ext[2] == L'f' || ext[2] == L'F') && (ext[3] == L's' || ext[3] == L'S');
		}

		// Called from the file hooks below for every file the game opens, moves or replaces: remembers the last
		// save file written and read (and where saves live).
		void Observe(const wchar_t* a_name, bool a_write)
		{
			if (!a_name) {
				return;
			}
			const std::wstring_view name(a_name);
			if (!IsSaveFile(name)) {
				return;
			}
			std::scoped_lock lock(g_fileLock);
			std::filesystem::path p(name);
			if (p.has_parent_path()) {
				g_saveDir = p.parent_path();
			}
			if (a_write) {
				g_lastWrite = std::move(p);
				g_lastWriteMs = NowMs();
				g_writePending = true;
			} else {
				g_lastRead = p;
				if (g_loading && g_loadPath.empty()) {
					g_loadPath = std::move(p);
				}
			}
		}

		// ---- file hooks (the game's own imports, so only its file activity is seen) -----------

		using CreateFileW_t = HANDLE(WINAPI*)(LPCWSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
		using CreateFile2_t = HANDLE(WINAPI*)(LPCWSTR, DWORD, DWORD, DWORD, void*);
		using MoveFileExW_t = BOOL(WINAPI*)(LPCWSTR, LPCWSTR, DWORD);
		using MoveFileW_t = BOOL(WINAPI*)(LPCWSTR, LPCWSTR);
		using ReplaceFileW_t = BOOL(WINAPI*)(LPCWSTR, LPCWSTR, LPCWSTR, DWORD, LPVOID, LPVOID);

		CreateFileW_t  g_createFileW{ nullptr };
		CreateFile2_t  g_createFile2{ nullptr };
		MoveFileExW_t  g_moveFileExW{ nullptr };
		MoveFileW_t    g_moveFileW{ nullptr };
		ReplaceFileW_t g_replaceFileW{ nullptr };

		constexpr DWORD kWriteAccess = GENERIC_WRITE | GENERIC_ALL | FILE_WRITE_DATA | FILE_APPEND_DATA;

		// The hooks: note the file, then call the real Windows function. Opening for writing (or moving or
		// replacing onto a name) counts as writing that save.
		HANDLE WINAPI HookCreateFileW(LPCWSTR a_name, DWORD a_access, DWORD a_share, LPSECURITY_ATTRIBUTES a_sa, DWORD a_disp, DWORD a_flags, HANDLE a_template)
		{
			const HANDLE h = g_createFileW(a_name, a_access, a_share, a_sa, a_disp, a_flags, a_template);
			if (h != INVALID_HANDLE_VALUE) {
				Observe(a_name, (a_access & kWriteAccess) != 0);
			}
			return h;
		}

		HANDLE WINAPI HookCreateFile2(LPCWSTR a_name, DWORD a_access, DWORD a_share, DWORD a_disp, void* a_ext)
		{
			const HANDLE h = g_createFile2(a_name, a_access, a_share, a_disp, a_ext);
			if (h != INVALID_HANDLE_VALUE) {
				Observe(a_name, (a_access & kWriteAccess) != 0);
			}
			return h;
		}

		BOOL WINAPI HookMoveFileExW(LPCWSTR a_from, LPCWSTR a_to, DWORD a_flags)
		{
			const BOOL ok = g_moveFileExW(a_from, a_to, a_flags);
			if (ok) {
				Observe(a_to, true);
			}
			return ok;
		}

		BOOL WINAPI HookMoveFileW(LPCWSTR a_from, LPCWSTR a_to)
		{
			const BOOL ok = g_moveFileW(a_from, a_to);
			if (ok) {
				Observe(a_to, true);
			}
			return ok;
		}

		BOOL WINAPI HookReplaceFileW(LPCWSTR a_replaced, LPCWSTR a_replacement, LPCWSTR a_backup, DWORD a_flags, LPVOID a_excl, LPVOID a_res)
		{
			const BOOL ok = g_replaceFileW(a_replaced, a_replacement, a_backup, a_flags, a_excl, a_res);
			if (ok) {
				Observe(a_replaced, true);
			}
			return ok;
		}

		// Every import slot of a_func in the game's executable (by name, from any DLL), redirected.
		template <class F>
		int HookImport(const char* a_func, F a_hook, F& a_original)
		{
			const auto base = reinterpret_cast<std::uint8_t*>(::GetModuleHandleW(nullptr));
			const auto dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
			const auto nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
			const auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
			if (!dir.VirtualAddress) {
				return 0;
			}
			int patched = 0;
			for (auto desc = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress); desc->Name; ++desc) {
				if (!desc->OriginalFirstThunk || !desc->FirstThunk) {
					continue;
				}
				auto names = reinterpret_cast<const IMAGE_THUNK_DATA64*>(base + desc->OriginalFirstThunk);
				auto slots = reinterpret_cast<IMAGE_THUNK_DATA64*>(base + desc->FirstThunk);
				for (; names->u1.AddressOfData; ++names, ++slots) {
					if (IMAGE_SNAP_BY_ORDINAL64(names->u1.Ordinal)) {
						continue;
					}
					const auto byName = reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(base + names->u1.AddressOfData);
					if (std::strcmp(reinterpret_cast<const char*>(byName->Name), a_func) != 0) {
						continue;
					}
					DWORD old = 0;
					if (!::VirtualProtect(&slots->u1.Function, sizeof(slots->u1.Function), PAGE_READWRITE, &old)) {
						continue;
					}
					if (!a_original) {
						a_original = reinterpret_cast<F>(slots->u1.Function);
					}
					slots->u1.Function = reinterpret_cast<ULONGLONG>(a_hook);
					::VirtualProtect(&slots->u1.Function, sizeof(slots->u1.Function), old, &old);
					++patched;
				}
			}
			return patched;
		}

		// ---- the file format ------------------------------------------------------------------

		constexpr std::string_view kHeader = "SAC 1";

		// "Saves/Save12_ABC.sfs" -> "Saves/Save12_ABC.sac".
		std::filesystem::path CoSavePath(const std::filesystem::path& a_save)
		{
			auto p = a_save;
			p.replace_extension(L".sac");
			return p;
		}

		// Parses a hexadecimal number.
		std::uint32_t Hex(const std::string& a_s)
		{
			return static_cast<std::uint32_t>(std::strtoul(a_s.c_str(), nullptr, 16));
		}

		// One part as one text line:
		//   m <hasPart> <part ID> <base hex> <pos x y z> <angle x y z (radians)> <shift x y z> <node count>
		//     then per node: <piece base hex> <piece position in the part x y z> <node ID> <angles x y z (deg)>
		//     then, for a scaled part: s <scale>  (older files have none: scale 1)
		void WriteModule(std::ostream& a_out, const ModuleRec& m)
		{
			std::string line = std::format("m {} {} {:08X} {} {} {} {} {} {} {} {} {} {}", m.hasPart ? 1 : 0, m.part, m.base, m.pos.x, m.pos.y, m.pos.z,
				m.angle.x, m.angle.y, m.angle.z, m.offset.x, m.offset.y, m.offset.z, m.nodes.size());
			for (const auto& n : m.nodes) {
				line += std::format(" {:08X} {} {} {} {} {} {} {}", n.pieceBase, n.pieceLocal.x, n.pieceLocal.y, n.pieceLocal.z, n.node, n.angles.x,
					n.angles.y, n.angles.z);
			}
			if (std::fabs(m.scale - 1.0f) > 1e-4f) {
				line += std::format(" s {}", m.scale);
			}
			a_out << line << '\n';
		}

		// Reads the rest of an "m" line (the tag already read); false if malformed.
		bool ReadModule(std::istringstream& a_in, ModuleRec& m)
		{
			int         hasPart = 0;
			std::string base;
			std::size_t count = 0;
			if (!(a_in >> hasPart >> m.part >> base >> m.pos.x >> m.pos.y >> m.pos.z >> m.angle.x >> m.angle.y >> m.angle.z >> m.offset.x >> m.offset.y >>
					m.offset.z >> count)) {
				return false;
			}
			m.hasPart = hasPart != 0;
			m.base = Hex(base);
			for (std::size_t i = 0; i < count && i < 4096; ++i) {
				NodeRec     n;
				std::string pieceBase;
				if (!(a_in >> pieceBase >> n.pieceLocal.x >> n.pieceLocal.y >> n.pieceLocal.z >> n.node >> n.angles.x >> n.angles.y >> n.angles.z)) {
					return false;
				}
				n.pieceBase = Hex(pieceBase);
				m.nodes.push_back(n);
			}
			std::string tag;
			if (a_in >> tag && tag == "s") {
				float scale = 1.0f;
				if (a_in >> scale && scale > 0.05f && scale < 20.0f) {
					m.scale = scale;
				}
			}
			return true;
		}

		// Reads a whole co-save file. The format, one record per line:
		//   SAC 1  ; comment                 header (the format's name and version: kept for compatibility)
		//   stamp <float bits as hex>        in-game days when the save was made
		//   ship <uid> <base hex> <ref hex>  starts a ship
		//   cur <n> / prev <n>               starts its "as left" / "as opened" state
		//   m ...                            one part of the current state (see WriteModule)
		bool Parse(const std::filesystem::path& a_file, std::vector<ShipRec>& a_ships, float& a_stamp)
		{
			std::ifstream in(a_file);
			std::string   line;
			if (!std::getline(in, line) || line.rfind(kHeader, 0) != 0) {
				return false;
			}
			ShipRec*   ship = nullptr;
			ShipState* state = nullptr;
			while (std::getline(in, line)) {
				std::istringstream ss(line);
				std::string        tag;
				if (!(ss >> tag)) {
					continue;
				}
				if (tag == "stamp") {
					std::string bits;
					if (ss >> bits) {
						const auto u = Hex(bits);
						std::memcpy(&a_stamp, &u, sizeof(u));
					}
				} else if (tag == "ship") {
					ShipRec     r;
					std::string b, f;
					if (ss >> r.uid >> b >> f) {
						r.shipBase = Hex(b);
						r.shipRef = Hex(f);
						a_ships.push_back(std::move(r));
						ship = &a_ships.back();
						state = nullptr;
					}
				} else if (tag == "cur" && ship) {
					state = &ship->cur;
				} else if (tag == "prev" && ship) {
					state = &ship->prev;
				} else if (tag == "m" && state) {
					ModuleRec m;
					if (ReadModule(ss, m)) {
						state->modules.push_back(std::move(m));
					}
				}
			}
			return true;
		}

		// Deletes co-saves whose save file is gone (deleted in the game's menu). One must have been without its
		// save for two minutes, since a save being overwritten disappears for a moment.
		void RemoveOrphans(const std::filesystem::path& a_dir)
		{
			std::error_code ec;
			const auto      now = std::filesystem::file_time_type::clock::now();
			for (const auto& e : std::filesystem::directory_iterator(a_dir, ec)) {
				if (!e.is_regular_file(ec) || e.path().extension() != L".sac") {
					continue;
				}
				auto save = e.path();
				save.replace_extension(L".sfs");
				if (std::filesystem::exists(save, ec)) {
					continue;
				}
				// a save being replaced can be missing for a moment: only long-orphaned ones go
				if (now - e.last_write_time(ec) < std::chrono::minutes(2)) {
					continue;
				}
				if (std::filesystem::remove(e.path(), ec)) {
					REX::INFO("Co-save of a deleted save removed: {}", e.path().filename().string());
				}
			}
		}

		// Writes the co-save for a save just made: only ships with something to restore are written; with
		// nothing to restore at all, no file is written (and an old one of that name is removed). Written to a
		// temporary file first and then moved into place, so a crash cannot leave half a file.
		// a_ships is the store as it was when the game saved (taken on the calling thread).
		void WriteFor(const std::filesystem::path& a_save, float a_stamp, const std::vector<ShipRec>& ships)
		{
			std::scoped_lock writing(g_writeLock);  // one write at a time, in order
			const auto      file = CoSavePath(a_save);
			std::error_code ec;
			const bool      any = std::ranges::any_of(ships, [](const ShipRec& s) {
                return std::ranges::any_of(s.cur.modules, &ModuleRec::HasState) || std::ranges::any_of(s.prev.modules, &ModuleRec::HasState);
            });
			if (!any) {
				// nothing to keep: no co-save (and none left over from an older save of that name)
				if (std::filesystem::remove(file, ec)) {
					REX::INFO("Saved {}: nothing to record; old co-save removed", a_save.filename().string());
				} else {
					REX::INFO("Saved {}: nothing to record", a_save.filename().string());
				}
				RemoveOrphans(a_save.parent_path());
				return;
			}
			auto tmp = file;
			tmp += L".tmp";
			{
				std::ofstream out(tmp, std::ios::trunc);
				if (!out) {
					REX::WARN("Could not write the co-save {}", tmp.string());
					return;
				}
				std::uint32_t bits = 0;
				std::memcpy(&bits, &a_stamp, sizeof(bits));
				out << kHeader << "  ; Advanced Shipbuilding Tools: shifted models and turned nodes for the save of the same name\n";
				out << std::format("stamp {:08X}\n", bits);
				for (const auto& s : ships) {
					if (std::ranges::none_of(s.cur.modules, &ModuleRec::HasState) && std::ranges::none_of(s.prev.modules, &ModuleRec::HasState)) {
						continue;  // nothing to put back on this ship
					}
					out << std::format("ship {} {:08X} {:08X}\n", s.uid, s.shipBase, s.shipRef);
					out << "cur " << s.cur.modules.size() << '\n';
					for (const auto& m : s.cur.modules) {
						WriteModule(out, m);
					}
					out << "prev " << s.prev.modules.size() << '\n';
					for (const auto& m : s.prev.modules) {
						WriteModule(out, m);
					}
				}
			}
			if (!::MoveFileExW(tmp.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
				REX::WARN("Could not put the co-save in place: {} (error {})", file.string(), ::GetLastError());
				return;
			}
			std::size_t modules = 0;
			for (const auto& s : ships) {
				modules += static_cast<std::size_t>(std::ranges::count_if(s.cur.modules, &ModuleRec::HasState));
			}
			REX::INFO("Saved {}: co-save {} ({} ships, {} parts with a shift or turned nodes)", a_save.filename().string(), file.filename().string(),
				ships.size(), modules);
			RemoveOrphans(a_save.parent_path());
		}

		// Documents/My Games/Starfield/Saves, for when no save file has been seen yet.
		std::filesystem::path DefaultSaveDir()
		{
			PWSTR docs = nullptr;
			std::filesystem::path p;
			static constexpr GUID kDocuments{ 0xFDD39AD0, 0x238F, 0x46AF, { 0xAD, 0xB4, 0x6C, 0x85, 0x48, 0x03, 0x69, 0xC7 } };  // FOLDERID_Documents
			if (SUCCEEDED(::SHGetKnownFolderPath(kDocuments, 0, nullptr, &docs)) && docs) {
				p = std::filesystem::path(docs) / L"My Games" / L"Starfield" / L"Saves";
			}
			::CoTaskMemFree(docs);
			return p;
		}

		// Replaces the whole store (a save was loaded or a new game began) and bumps the generation.
		void Replace(std::vector<ShipRec> a_ships, std::string_view a_why)
		{
			{
				std::scoped_lock lock(g_lock);
				g_ships = std::move(a_ships);
				for (const auto& s : g_ships) {
					if (s.uid >= g_uid.load()) {
						g_uid.store(s.uid + 1);
					}
				}
			}
			g_generation.fetch_add(1);
			REX::INFO("Co-save store: {}", a_why);
		}

		// A save has finished loading: reads its co-save into the store. If the save file itself was not seen
		// being read, the co-save stamped with exactly the loaded game's time is used instead.
		void FinishLoad(std::string_view a_how)
		{
			std::filesystem::path path, dir;
			{
				std::scoped_lock lock(g_fileLock);
				if (g_loadDone) {
					return;
				}
				g_loadDone = true;
				g_loading = false;
				path = !g_loadPath.empty() ? g_loadPath : g_lastRead;
				dir = !g_saveDir.empty() ? g_saveDir : DefaultSaveDir();
			}
			const float          now = GameDays();
			std::vector<ShipRec> ships;
			float                stamp = 0.0f;
			std::error_code      ec;
			if (!path.empty() && std::filesystem::exists(CoSavePath(path), ec)) {
				if (Parse(CoSavePath(path), ships, stamp)) {
					if (g_days && stamp != now) {
						REX::WARN("Co-save {}: written at game day {}, the loaded game is at {} (kept: same name as the save)",
							CoSavePath(path).filename().string(), stamp, now);
					}
					Replace(std::move(ships), std::format("{} ({}): {} read", path.filename().string(), a_how, CoSavePath(path).filename().string()));
					return;
				}
				REX::WARN("Co-save {} unreadable; starting without it", CoSavePath(path).filename().string());
			} else if (!path.empty()) {
				Replace({}, std::format("{} ({}): no co-save", path.filename().string(), a_how));
				return;
			}
			// the loaded file was not seen: the co-save written at exactly this game time
			std::filesystem::path best;
			std::filesystem::file_time_type bestTime{};
			if (g_days && !dir.empty()) {
				for (const auto& e : std::filesystem::directory_iterator(dir, ec)) {
					if (e.path().extension() != L".sac") {
						continue;
					}
					std::vector<ShipRec> s;
					float                st = 0.0f;
					if (Parse(e.path(), s, st) && st == now && (best.empty() || e.last_write_time(ec) > bestTime)) {
						best = e.path();
						bestTime = e.last_write_time(ec);
					}
				}
			}
			if (!best.empty() && Parse(best, ships, stamp)) {
				Replace(std::move(ships), std::format("loaded save not seen ({}); {} matched by game time", a_how, best.filename().string()));
			} else {
				Replace({}, std::format("loaded save not seen ({}); no co-save matched", a_how));
			}
		}

		// A load has begun: the store is emptied (nothing of the previous game may leak into the next).
		void BeginLoad(std::string_view a_how)
		{
			{
				std::scoped_lock lock(g_fileLock);
				g_loading = true;
				g_loadDone = false;
				g_loadPath.clear();
			}
			Replace({}, std::format("loading ({})", a_how));
		}

		// The game has saved: writes the co-save next to the file it wrote (or, if that was not seen, the
		// newest save file).
		// a_sync: write before returning (the game is about to quit to the desktop); otherwise the store is
		// copied now and the file written on a worker thread, so the save itself does not wait on the disk.
		void FinishSave(std::string_view a_how, bool a_sync = false)
		{
			std::filesystem::path path;
			float                 stamp = 0.0f;
			{
				std::scoped_lock lock(g_fileLock);
				path = g_lastWrite;
				stamp = g_saveStamp != 0.0f ? g_saveStamp : GameDays();
				g_writePending = false;
				g_saveStamp = 0.0f;
			}
			if (path.empty()) {
				// not seen being written: the newest save file
				const auto      dir = !g_saveDir.empty() ? g_saveDir : DefaultSaveDir();
				std::error_code ec;
				std::filesystem::file_time_type t{};
				for (const auto& e : std::filesystem::directory_iterator(dir, ec)) {
					if (e.path().extension() == L".sfs" && (path.empty() || e.last_write_time(ec) > t)) {
						path = e.path();
						t = e.last_write_time(ec);
					}
				}
				if (path.empty()) {
					REX::WARN("Game saved ({}), but the save file was not found: no co-save written", a_how);
					return;
				}
				REX::INFO("Game saved ({}); save file not seen being written, using the newest: {}", a_how, path.filename().string());
			}
			std::vector<ShipRec> ships;
			{
				std::scoped_lock lock(g_lock);
				ships = g_ships;
			}
			if (a_sync) {
				WriteFor(path, stamp, ships);
				return;
			}
			std::thread([path = std::move(path), stamp, ships = std::move(ships)] { WriteFor(path, stamp, ships); }).detach();
		}

		// ---- the game's save / load events ----
		bool IsSave(RE::SaveLoadEvent::OpType a_op)
		{
			using Op = RE::SaveLoadEvent::OpType;
			return a_op == Op::kAutosave || a_op == Op::kQuicksave || a_op == Op::kManualSave || a_op == Op::kExitSaveToMainMenu ||
			       a_op == Op::kExitSaveToDesktop;
		}

		bool IsLoad(RE::SaveLoadEvent::OpType a_op)
		{
			using Op = RE::SaveLoadEvent::OpType;
			return a_op == Op::kLoadMostRecent || a_op == Op::kQuickload || a_op == Op::kLoad || a_op == Op::kLoadNamedFile;
		}

		class SaveLoadSink final : public RE::BSTEventSink<RE::SaveLoadEvent>
		{
		public:
			RE::BSEventNotifyControl ProcessEvent(const RE::SaveLoadEvent& a_event, RE::BSTEventSource<RE::SaveLoadEvent>*) override
			{
				using St = RE::SaveLoadEvent::Status;
				const auto op = static_cast<int>(a_event.opType);
				REX::INFO("Save/load event: op {} status {}", op, static_cast<int>(a_event.status));
				if (IsSave(a_event.opType)) {
					if (a_event.status == St::kBegin) {
						std::scoped_lock lock(g_fileLock);
						g_lastWrite.clear();
						g_writePending = false;
						g_saveStamp = GameDays();
					} else if (a_event.status == St::kSaveCompleted || a_event.status == St::kLoadSucceeded) {
						// 1.16.244 reports a finished save as status 1 (the value CommonLibSF names for loads),
						// not 4: either means the file is written
						FinishSave(std::format("op {}", op), a_event.opType == RE::SaveLoadEvent::OpType::kExitSaveToDesktop);
					}
				} else if (IsLoad(a_event.opType)) {
					if (a_event.status == St::kBegin) {
						BeginLoad(std::format("op {}", op));
					} else if (a_event.status == St::kLoadSucceeded) {
						FinishLoad(std::format("op {}", op));
					}
				}
				return RE::BSEventNotifyControl::kContinue;
			}
		};

		class LoadGameSink final : public RE::BSTEventSink<RE::TESLoadGameEvent>
		{
		public:
			RE::BSEventNotifyControl ProcessEvent(const RE::TESLoadGameEvent&, RE::BSTEventSource<RE::TESLoadGameEvent>*) override
			{
				FinishLoad("load game event");
				return RE::BSEventNotifyControl::kContinue;
			}
		};
	}

	// Hooks the game's file functions (see HookImport) and listens for save and load events.
	void Install()
	{
		g_days = RE::TESForm::LookupByEditorID<RE::TESGlobal>("GameDaysPassed");
		if (!g_days) {
			REX::WARN("GameDaysPassed not found: co-saves are found by save file name only");
		}
		const int hooks = HookImport("CreateFileW", &HookCreateFileW, g_createFileW) + HookImport("CreateFile2", &HookCreateFile2, g_createFile2) +
		                  HookImport("MoveFileExW", &HookMoveFileExW, g_moveFileExW) + HookImport("MoveFileW", &HookMoveFileW, g_moveFileW) +
		                  HookImport("ReplaceFileW", &HookReplaceFileW, g_replaceFileW);
		REX::INFO("Co-saves: watching the game's save files through {} file imports", hooks);
		if (auto* src = RE::SaveLoadEvent::GetEventSource()) {
			static SaveLoadSink sink;
			src->RegisterSink(&sink);
		} else {
			REX::WARN("Save/load events unavailable: saves are detected from file activity");
		}
		if (auto* src = RE::TESLoadGameEvent::GetEventSource()) {
			static LoadGameSink sink;
			src->RegisterSink(&sink);
		}
	}

	// Game thread, every frame: finishes a save the events did not report (see below).
	void Tick()
	{
		// a save file written with no save-completed event for it: once it has been quiet a moment
		bool due = false;
		{
			std::scoped_lock lock(g_fileLock);
			due = g_writePending && NowMs() - g_lastWriteMs > 2000;
			if (due) {
				g_writePending = false;
			}
		}
		if (due) {
			FinishSave("file written");
		}
	}

	// ---- the store, for the Runtime ----
	std::vector<ShipRec> Ships()
	{
		std::scoped_lock lock(g_lock);
		return g_ships;
	}

	void PutShip(const ShipRec& a_ship)
	{
		std::scoped_lock lock(g_lock);
		const auto       it = std::ranges::find(g_ships, a_ship.uid, &ShipRec::uid);
		if (it != g_ships.end()) {
			*it = a_ship;
		} else {
			g_ships.push_back(a_ship);
		}
	}

	std::uint64_t NewUid()
	{
		return g_uid.fetch_add(1);
	}

	std::uint32_t Generation()
	{
		return g_generation.load();
	}

	void Clear(std::string_view a_why)
	{
		Replace({}, a_why);
	}
}
