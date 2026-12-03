// GameFont.cpp -- turning the game's own UI font into a TrueType file the overlay can use (see
// GameFont.h for why). The steps, each in its own section below:
//   1. find Interface/fonts_en.swf: a loose file (a font mod) or inside the interface .ba2 archive;
//   2. unpack the SWF (Flash) file and list its tags;
//   3. decode the DefineFont3 tags for NB Architekt and NB Architekt Light: glyph outlines made of
//      straight and quadratic curve segments, plus advances and the character map;
//   4. write each as a minimal TrueType font (glyf, loca, cmap, hmtx, head, hhea, maxp, name, post, OS/2).
// The files are written once into SFSE Menu Framework's Fonts folder and reused after that.
#include "ui/GameFont.h"

#include <filesystem>
#include <fstream>
#include <lz4.h>
#include <span>
// windows.h defines FAR as `far`, which PCH.h undefines; let zconf.h define FAR itself.
#pragma push_macro("FAR")
#undef FAR
#include <zlib.h>
#pragma pop_macro("FAR")

namespace sac::font
{
	namespace
	{
		namespace fs = std::filesystem;

		GameFonts g_fonts;

		constexpr std::string_view kSwfPath = "interface/fonts_en.swf";

		struct Wanted
		{
			std::string_view swfName;  // DefineFont3 font name in fonts_en.swf
			std::string_view file;     // written to the framework's Fonts folder
			std::string_view family;
		};
		constexpr Wanted kRegular{ "NB Architekt Light", "AST_NBArchitektLight.ttf", "AST NB Architekt Light" };
		constexpr Wanted kBold{ "NB Architekt", "AST_NBArchitekt.ttf", "AST NB Architekt" };

		// Lower-case copy (archive file names are compared case-insensitively).
		std::string Lower(std::string a_s)
		{
			std::ranges::transform(a_s, a_s.begin(), [](unsigned char c) { return static_cast<char>(c == '\\' ? '/' : std::tolower(c)); });
			return a_s;
		}

		// The game's Data folder (next to the executable).
		fs::path GameDataDir()
		{
			std::wstring buf(MAX_PATH, L'\0');
			const DWORD  n = ::GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
			buf.resize(n);
			return fs::path(buf).parent_path() / "Data";
		}

		// A whole file's bytes, if it can be read.
		std::optional<std::vector<std::uint8_t>> ReadFile(const fs::path& a_path)
		{
			std::ifstream in(a_path, std::ios::binary);
			if (!in) {
				return std::nullopt;
			}
			return std::vector<std::uint8_t>(std::istreambuf_iterator<char>(in), {});
		}

		// zlib-decompresses into a buffer already sized to the expected length.
		bool Inflate(std::span<const std::uint8_t> a_src, std::vector<std::uint8_t>& a_dst)
		{
			uLongf size = static_cast<uLongf>(a_dst.size());
			return ::uncompress(a_dst.data(), &size, a_src.data(), static_cast<uLong>(a_src.size())) == Z_OK && size == a_dst.size();
		}

		// ---------------------------------------------------------------- BA2 (GNRL) reading

		template <class T>
		// Reads one value of type T at a file position.
		bool ReadAt(std::ifstream& a_in, std::uint64_t a_pos, T& a_out)
		{
			a_in.seekg(static_cast<std::streamoff>(a_pos));
			return static_cast<bool>(a_in.read(reinterpret_cast<char*>(&a_out), sizeof(T)));
		}

		// One file out of a Bethesda .ba2 archive of the general (GNRL) kind: the header gives the file count
		// and where the name table is; each file record gives its offset and its packed / unpacked sizes
		// (packed with zlib or, in newer archives, LZ4).
		std::optional<std::vector<std::uint8_t>> ReadFromArchive(const fs::path& a_ba2, std::string_view a_name)
		{
			std::ifstream in(a_ba2, std::ios::binary);
			if (!in) {
				return std::nullopt;
			}
#pragma pack(push, 1)
			struct Header
			{
				char          magic[4];
				std::uint32_t version;
				char          type[4];
				std::uint32_t count;
				std::uint64_t names;
			};
			struct Record
			{
				std::uint32_t nameHash;
				char          ext[4];
				std::uint32_t dirHash;
				std::uint32_t flags;
				std::uint64_t offset;
				std::uint32_t packed;
				std::uint32_t unpacked;
				std::uint32_t align;
			};
#pragma pack(pop)
			static_assert(sizeof(Header) == 24 && sizeof(Record) == 36);
			Header h{};
			if (!ReadAt(in, 0, h) || std::memcmp(h.magic, "BTDX", 4) != 0 || std::memcmp(h.type, "GNRL", 4) != 0) {
				return std::nullopt;
			}
			// v1: records follow the header; v2 adds 8 bytes; v3 adds 12 (the last is the compression method).
			std::uint64_t recordsAt = 24;
			std::uint32_t method = 0;  // 0 zlib, 3 LZ4 (block)
			if (h.version >= 2) {
				recordsAt = 32;
			}
			if (h.version >= 3) {
				ReadAt(in, 32, method);
				recordsAt = 36;
			}

			// The name table lists the files in record order: u16 length + characters.
			in.seekg(static_cast<std::streamoff>(h.names));
			std::int64_t index = -1;
			for (std::uint32_t i = 0; i < h.count; ++i) {
				std::uint16_t len = 0;
				if (!in.read(reinterpret_cast<char*>(&len), 2)) {
					return std::nullopt;
				}
				std::string name(len, '\0');
				if (!in.read(name.data(), len)) {
					return std::nullopt;
				}
				if (Lower(std::move(name)) == a_name) {
					index = i;
					break;
				}
			}
			if (index < 0) {
				return std::nullopt;
			}
			Record r{};
			if (!ReadAt(in, recordsAt + static_cast<std::uint64_t>(index) * sizeof(Record), r) || r.unpacked == 0 ||
				r.unpacked > 256u * 1024 * 1024) {
				return std::nullopt;
			}
			std::vector<std::uint8_t> raw(r.packed ? r.packed : r.unpacked);
			in.seekg(static_cast<std::streamoff>(r.offset));
			if (!in.read(reinterpret_cast<char*>(raw.data()), static_cast<std::streamsize>(raw.size()))) {
				return std::nullopt;
			}
			if (!r.packed) {
				return raw;
			}
			std::vector<std::uint8_t> out(r.unpacked);
			if (method == 3) {
				const int n = ::LZ4_decompress_safe(reinterpret_cast<const char*>(raw.data()), reinterpret_cast<char*>(out.data()),
					static_cast<int>(raw.size()), static_cast<int>(out.size()));
				if (n != static_cast<int>(out.size())) {
					return std::nullopt;
				}
			} else if (!Inflate(raw, out)) {
				return std::nullopt;
			}
			return out;
		}

		// fonts_en.swf as the game sees it: a loose file (font mods) wins over the archives.
		std::optional<std::vector<std::uint8_t>> LoadFontsSwf(const fs::path& a_data, std::string& a_from)
		{
			if (auto loose = ReadFile(a_data / "Interface" / "fonts_en.swf")) {
				a_from = "loose Data/Interface/fonts_en.swf";
				return loose;
			}
			std::error_code ec;
			std::vector<fs::path> archives;
			for (const auto& e : fs::directory_iterator(a_data, ec)) {
				const auto name = Lower(e.path().filename().string());
				if (e.is_regular_file(ec) && name.ends_with(".ba2") && name.find("interface") != std::string::npos) {
					archives.push_back(e.path());
				}
			}
			std::ranges::sort(archives);
			for (const auto& a : archives) {
				if (auto data = ReadFromArchive(a, kSwfPath)) {
					a_from = a.filename().string();
					return data;
				}
			}
			return std::nullopt;
		}

		// ---------------------------------------------------------------- SWF

		struct Tag
		{
			std::uint16_t                 code;
			std::span<const std::uint8_t> body;
		};

		// The body of a SWF file after its 8-byte header: as is ("FWS") or zlib-decompressed ("CWS").
		std::optional<std::vector<std::uint8_t>> SwfBody(const std::vector<std::uint8_t>& a_file)
		{
			if (a_file.size() < 8) {
				return std::nullopt;
			}
			const std::uint32_t total = a_file[4] | (a_file[5] << 8) | (a_file[6] << 16) | (static_cast<std::uint32_t>(a_file[7]) << 24);
			if (a_file[0] == 'F' && a_file[1] == 'W' && a_file[2] == 'S') {
				return std::vector<std::uint8_t>(a_file.begin() + 8, a_file.end());
			}
			if (a_file[0] == 'C' && a_file[1] == 'W' && a_file[2] == 'S' && total > 8 && total < 512u * 1024 * 1024) {
				std::vector<std::uint8_t> out(total - 8);
				uLongf                    size = static_cast<uLongf>(out.size());
				const int rc = ::uncompress(out.data(), &size, a_file.data() + 8, static_cast<uLong>(a_file.size() - 8));
				if (rc == Z_OK || rc == Z_BUF_ERROR) {
					out.resize(size);
					return out;
				}
			}
			return std::nullopt;
		}

		// Splits a SWF body into its tags (each: a 10-bit code and a 6-bit length, or a long length).
		std::vector<Tag> SwfTags(const std::vector<std::uint8_t>& a_body)
		{
			std::vector<Tag> tags;
			if (a_body.empty()) {
				return tags;
			}
			const std::size_t nbits = a_body[0] >> 3;
			std::size_t       off = (5 + 4 * nbits + 7) / 8 + 4;  // frame RECT, rate, count
			while (off + 2 <= a_body.size()) {
				const std::uint16_t h = static_cast<std::uint16_t>(a_body[off] | (a_body[off + 1] << 8));
				off += 2;
				std::size_t len = h & 0x3F;
				if (len == 0x3F) {
					if (off + 4 > a_body.size()) {
						break;
					}
					len = a_body[off] | (a_body[off + 1] << 8) | (a_body[off + 2] << 16) | (static_cast<std::size_t>(a_body[off + 3]) << 24);
					off += 4;
				}
				if (off + len > a_body.size()) {
					break;
				}
				tags.push_back({ static_cast<std::uint16_t>(h >> 6), { a_body.data() + off, len } });
				off += len;
				if ((h >> 6) == 0) {
					break;
				}
			}
			return tags;
		}

		class Bits
		{
		public:
			Bits(std::span<const std::uint8_t> a_data, std::size_t a_byte) : _d(a_data), _pos(a_byte * 8) {}

			// Reads an unsigned value of a_n bits (SWF packs shape data bit by bit, most significant bit first).
			std::uint32_t U(int a_n)
			{
				std::uint32_t v = 0;
				for (int i = 0; i < a_n; ++i) {
					const std::size_t b = _pos >> 3;
					const std::uint32_t bit = b < _d.size() ? (_d[b] >> (7 - (_pos & 7))) & 1u : 0u;
					v = (v << 1) | bit;
					++_pos;
				}
				return v;
			}
			// Reads a signed value of a_n bits (two's complement).
			std::int32_t S(int a_n)
			{
				if (a_n == 0) {
					return 0;
				}
				const std::uint32_t v = U(a_n);
				return (v & (1u << (a_n - 1))) ? static_cast<std::int32_t>(v) - static_cast<std::int32_t>(1u << a_n) : static_cast<std::int32_t>(v);
			}
			[[nodiscard]] bool Done() const { return (_pos >> 3) >= _d.size(); }

		private:
			std::span<const std::uint8_t> _d;
			std::size_t                   _pos;
		};

		struct Point
		{
			bool         on;
			std::int32_t x;
			std::int32_t y;
		};
		using Contour = std::vector<Point>;

		// SHAPE record of a glyph: SWF units (EM square = 1024 * 20), y down.
		std::vector<Contour> ReadShape(std::span<const std::uint8_t> a_tag, std::size_t a_at)
		{
			std::vector<Contour> contours;
			if (a_at >= a_tag.size()) {
				return contours;
			}
			Bits r(a_tag, a_at);
			const int fillBits = static_cast<int>(r.U(4));
			const int lineBits = static_cast<int>(r.U(4));
			std::int32_t x = 0, y = 0;
			for (int guard = 0; guard < 100000 && !r.Done(); ++guard) {
				if (r.U(1) == 0) {
					const std::uint32_t flags = r.U(5);
					if (flags == 0) {
						break;  // end of shape
					}
					if (flags & 1) {
						const int n = static_cast<int>(r.U(5));
						x = r.S(n);
						y = r.S(n);
						contours.push_back({ { true, x, y } });
					}
					if (flags & 2) {
						r.U(fillBits);
					}
					if (flags & 4) {
						r.U(fillBits);
					}
					if (flags & 8) {
						r.U(lineBits);
					}
					if (flags & 16) {
						break;  // new styles: never in font glyphs
					}
				} else if (r.U(1) == 1) {  // straight edge
					const int n = static_cast<int>(r.U(4)) + 2;
					if (r.U(1)) {
						x += r.S(n);
						y += r.S(n);
					} else if (r.U(1)) {
						y += r.S(n);
					} else {
						x += r.S(n);
					}
					if (contours.empty()) {
						contours.push_back({ { true, 0, 0 } });
					}
					contours.back().push_back({ true, x, y });
				} else {  // quadratic curve
					const int    n = static_cast<int>(r.U(4)) + 2;
					const std::int32_t cx = x + r.S(n);
					const std::int32_t cy = y + r.S(n);
					x = cx + r.S(n);
					y = cy + r.S(n);
					if (contours.empty()) {
						contours.push_back({ { true, 0, 0 } });
					}
					contours.back().push_back({ false, cx, cy });
					contours.back().push_back({ true, x, y });
				}
			}
			return contours;
		}

		// ---------------------------------------------------------------- TrueType writing

		constexpr int    kUnitsPerEm = 2048;
		constexpr double kScale = kUnitsPerEm / 20480.0;  // DefineFont3 EM square is 1024 * 20

		// Signed area of a closed outline: its sign tells clockwise from anticlockwise.
		double Area(const Contour& a_c)
		{
			double a = 0.0;
			for (std::size_t i = 0; i < a_c.size(); ++i) {
				const auto& p = a_c[i];
				const auto& q = a_c[(i + 1) % a_c.size()];
				a += static_cast<double>(p.x) * q.y - static_cast<double>(q.x) * p.y;
			}
			return a * 0.5;
		}

		// Whether a point lies inside an outline (even-odd rule), to tell outer outlines from holes.
		bool Inside(double a_x, double a_y, const Contour& a_c)
		{
			bool in = false;
			for (std::size_t i = 0, n = a_c.size(); i < n; ++i) {
				const auto& p = a_c[i];
				const auto& q = a_c[(i + 1) % n];
				if ((p.y > a_y) != (q.y > a_y) && a_x < p.x + (a_y - p.y) * static_cast<double>(q.x - p.x) / (q.y - p.y)) {
					in = !in;
				}
			}
			return in;
		}

		// To TrueType space (y up, 2048 units) and TrueType winding: outer contours clockwise, holes
		// counter-clockwise, decided by nesting depth (Flash fills glyphs even-odd).
		std::vector<Contour> ToTrueType(const std::vector<Contour>& a_in)
		{
			std::vector<Contour> out;
			for (const auto& c : a_in) {
				Contour t;
				for (const auto& p : c) {
					t.push_back({ p.on, static_cast<std::int32_t>(std::lround(p.x * kScale)), static_cast<std::int32_t>(std::lround(-p.y * kScale)) });
				}
				if (t.size() > 1 && t.front().x == t.back().x && t.front().y == t.back().y && t.back().on) {
					t.pop_back();
				}
				if (t.size() >= 2) {
					out.push_back(std::move(t));
				}
			}
			for (std::size_t i = 0; i < out.size(); ++i) {
				const auto& c = out[i];
				double      px = c.front().x + 0.37, py = c.front().y + 0.21;
				int depth = 0;
				for (std::size_t j = 0; j < out.size(); ++j) {
					depth += j != i && Inside(px, py, out[j]) ? 1 : 0;
				}
				const bool wantClockwise = depth % 2 == 0;
				if ((Area(c) < 0.0) != wantClockwise) {
					std::reverse(out[i].begin() + 1, out[i].end());
				}
			}
			return out;
		}

		class Writer
		{
		public:
			void U8(std::uint8_t v) { b.push_back(v); }
			void U16(std::uint32_t v)
			{
				b.push_back(static_cast<std::uint8_t>(v >> 8));
				b.push_back(static_cast<std::uint8_t>(v));
			}
			void S16(std::int32_t v) { U16(static_cast<std::uint16_t>(static_cast<std::int16_t>(std::clamp(v, -32768, 32767)))); }
			void U32(std::uint32_t v)
			{
				U16(v >> 16);
				U16(v & 0xFFFF);
			}
			void Bytes(std::span<const std::uint8_t> s) { b.insert(b.end(), s.begin(), s.end()); }
			void Pad4()
			{
				while (b.size() % 4) {
					b.push_back(0);
				}
			}
			std::vector<std::uint8_t> b;
		};

		// The TrueType table checksum (sum of big-endian 32-bit words).
		std::uint32_t Checksum(const std::vector<std::uint8_t>& a_t)
		{
			std::uint32_t sum = 0;
			for (std::size_t i = 0; i < a_t.size(); i += 4) {
				std::uint32_t v = 0;
				for (std::size_t k = 0; k < 4; ++k) {
					v = (v << 8) | (i + k < a_t.size() ? a_t[i + k] : 0u);
				}
				sum += v;
			}
			return sum;
		}
	}

	// Converts one DefineFont3 tag into a complete TrueType font file: coordinates go from the SWF em square
	// (1024 x 20 units, y down) to TrueType's (2048 units, y up); outlines get TrueType's winding (outer
	// clockwise, holes anticlockwise, decided by nesting, since Flash fills glyphs even-odd); only the tables
	// ImGui needs to render text are written. a_fontName receives the font's own name from the tag.
	std::vector<std::uint8_t> DefineFont3ToTrueType(std::span<const std::uint8_t> a_tag, std::string_view a_family, std::string* a_fontName)
	{
		std::vector<std::uint8_t> none;
		if (a_tag.size() < 8) {
			return none;
		}
		const std::uint8_t flags = a_tag[2];
		const std::uint8_t nameLen = a_tag[4];
		if (5u + nameLen + 2 > a_tag.size()) {
			return none;
		}
		std::string name(reinterpret_cast<const char*>(a_tag.data() + 5), nameLen);
		while (!name.empty() && name.back() == '\0') {
			name.pop_back();
		}
		if (a_fontName) {
			*a_fontName = name;
		}
		const auto rd16 = [&](std::size_t o) -> std::uint32_t { return o + 2 <= a_tag.size() ? a_tag[o] | (a_tag[o + 1] << 8) : 0; };
		const auto rd32 = [&](std::size_t o) -> std::uint32_t {
			return o + 4 <= a_tag.size() ? a_tag[o] | (a_tag[o + 1] << 8) | (a_tag[o + 2] << 16) | (static_cast<std::uint32_t>(a_tag[o + 3]) << 24) : 0;
		};
		std::size_t       o = 5 + nameLen;
		const std::size_t count = rd16(o);
		o += 2;
		const std::size_t table = o;
		const bool        wideOffsets = flags & 0x08;
		const bool        wideCodes = flags & 0x04;
		const bool        layout = flags & 0x80;
		std::vector<std::size_t> offsets(count);
		for (std::size_t i = 0; i < count; ++i) {
			offsets[i] = wideOffsets ? rd32(o + 4 * i) : rd16(o + 2 * i);
		}
		o += count * (wideOffsets ? 4 : 2);
		const std::size_t codeTable = wideOffsets ? rd32(o) : rd16(o);

		std::vector<std::vector<Contour>> glyphs(count);
		for (std::size_t i = 0; i < count; ++i) {
			glyphs[i] = ToTrueType(ReadShape(a_tag, table + offsets[i]));
		}
		o = table + codeTable;
		std::vector<std::uint32_t> codes(count);
		for (std::size_t i = 0; i < count; ++i) {
			codes[i] = wideCodes ? rd16(o + 2 * i) : (o + i < a_tag.size() ? a_tag[o + i] : 0u);
		}
		o += count * (wideCodes ? 2 : 1);
		std::int32_t              ascent = 16384, descent = 3072;
		std::vector<std::int32_t> advances(count, 20480 / 2);
		if (layout) {
			ascent = static_cast<std::int32_t>(rd16(o));
			descent = static_cast<std::int32_t>(rd16(o + 2));
			o += 6;
			for (std::size_t i = 0; i < count; ++i) {
				advances[i] = static_cast<std::int16_t>(rd16(o + 2 * i));
			}
		}
		const auto sc = [](std::int32_t v) { return static_cast<std::int32_t>(std::lround(v * kScale)); };

		// glyf / loca (glyph 0 is an empty .notdef), hmtx
		Writer                     glyf;
		std::vector<std::uint32_t> loca{ 0 };
		Writer                     hmtx;
		std::int32_t xMin = 0, yMin = 0, xMax = 0, yMax = 0, maxAdvance = 0;
		std::uint32_t maxPoints = 0, maxContours = 0;
		bool          anyBounds = false;
		hmtx.U16(kUnitsPerEm / 2);
		hmtx.S16(0);
		loca.push_back(0);
		for (std::size_t i = 0; i < count; ++i) {
			const auto& g = glyphs[i];
			const std::int32_t adv = std::max(0, sc(advances[i]));
			maxAdvance = std::max(maxAdvance, adv);
			std::int32_t gx0 = 0, gy0 = 0, gx1 = 0, gy1 = 0;
			if (!g.empty()) {
				gx0 = gy0 = INT32_MAX;
				gx1 = gy1 = INT32_MIN;
				std::uint32_t points = 0;
				for (const auto& c : g) {
					for (const auto& p : c) {
						gx0 = std::min(gx0, p.x);
						gy0 = std::min(gy0, p.y);
						gx1 = std::max(gx1, p.x);
						gy1 = std::max(gy1, p.y);
					}
					points += static_cast<std::uint32_t>(c.size());
				}
				maxPoints = std::max(maxPoints, points);
				maxContours = std::max(maxContours, static_cast<std::uint32_t>(g.size()));
				if (!anyBounds) {
					xMin = gx0, yMin = gy0, xMax = gx1, yMax = gy1;
					anyBounds = true;
				} else {
					xMin = std::min(xMin, gx0), yMin = std::min(yMin, gy0), xMax = std::max(xMax, gx1), yMax = std::max(yMax, gy1);
				}
				glyf.S16(static_cast<std::int32_t>(g.size()));
				glyf.S16(gx0), glyf.S16(gy0), glyf.S16(gx1), glyf.S16(gy1);
				std::uint32_t end = 0;
				for (const auto& c : g) {
					end += static_cast<std::uint32_t>(c.size());
					glyf.U16(end - 1);
				}
				glyf.U16(0);  // no instructions
				for (const auto& c : g) {
					for (const auto& p : c) {
						glyf.U8(p.on ? 1 : 0);
					}
				}
				std::int32_t last = 0;
				for (const auto& c : g) {
					for (const auto& p : c) {
						glyf.S16(p.x - last);
						last = p.x;
					}
				}
				last = 0;
				for (const auto& c : g) {
					for (const auto& p : c) {
						glyf.S16(p.y - last);
						last = p.y;
					}
				}
				if (glyf.b.size() % 2) {
					glyf.U8(0);
				}
			}
			loca.push_back(static_cast<std::uint32_t>(glyf.b.size()));
			hmtx.U16(static_cast<std::uint32_t>(adv));
			hmtx.S16(gx0);
		}
		const std::uint32_t numGlyphs = static_cast<std::uint32_t>(count + 1);
		const std::int32_t  asc = sc(ascent), desc = sc(descent);

		std::map<std::string, std::vector<std::uint8_t>> tables;
		{
			Writer w;  // head
			w.U32(0x00010000), w.U32(0x00010000), w.U32(0), w.U32(0x5F0F3CF5), w.U16(0x000B), w.U16(kUnitsPerEm);
			w.U32(0), w.U32(0), w.U32(0), w.U32(0);  // created, modified
			w.S16(xMin), w.S16(yMin), w.S16(xMax), w.S16(yMax);
			w.U16(0), w.U16(8), w.S16(2), w.S16(1), w.S16(0);  // macStyle, lowestRecPPEM, direction hint, long loca, glyph format
			tables["head"] = std::move(w.b);
		}
		{
			Writer w;  // hhea
			w.U32(0x00010000), w.S16(asc), w.S16(-desc), w.S16(0), w.U16(static_cast<std::uint32_t>(maxAdvance));
			w.S16(0), w.S16(0), w.S16(xMax), w.S16(1), w.S16(0), w.S16(0);
			for (int i = 0; i < 4; ++i) {
				w.S16(0);
			}
			w.S16(0), w.U16(numGlyphs);
			tables["hhea"] = std::move(w.b);
		}
		{
			Writer w;  // maxp 1.0
			w.U32(0x00010000), w.U16(numGlyphs), w.U16(maxPoints), w.U16(maxContours), w.U16(0), w.U16(0), w.U16(2);
			for (int i = 0; i < 8; ++i) {
				w.U16(0);
			}
			tables["maxp"] = std::move(w.b);
		}
		tables["hmtx"] = std::move(hmtx.b);
		{
			Writer w;
			for (const auto v : loca) {
				w.U32(v);
			}
			tables["loca"] = std::move(w.b);
		}
		tables["glyf"] = std::move(glyf.b);
		{
			// cmap: format 4 (BMP) from the font's code table
			std::map<std::uint32_t, std::uint32_t> map;
			for (std::size_t i = 0; i < count; ++i) {
				if (codes[i] > 0 && codes[i] < 0xFFFF) {
					map.try_emplace(codes[i], static_cast<std::uint32_t>(i + 1));
				}
			}
			struct Seg
			{
				std::uint32_t start, end;
				std::int32_t  delta;
			};
			std::vector<Seg> segs;
			for (const auto& [code, glyph] : map) {
				const std::int32_t delta = static_cast<std::int32_t>(glyph) - static_cast<std::int32_t>(code);
				if (!segs.empty() && segs.back().end + 1 == code && segs.back().delta == delta) {
					segs.back().end = code;
				} else {
					segs.push_back({ code, code, delta });
				}
			}
			segs.push_back({ 0xFFFF, 0xFFFF, 1 });
			const std::uint32_t n = static_cast<std::uint32_t>(segs.size());
			std::uint32_t       es = 0;
			while ((2u << es) <= n) {
				++es;
			}
			const std::uint32_t sr = 2u * (1u << es);
			Writer w;
			w.U16(0), w.U16(1), w.U16(3), w.U16(1), w.U32(12);
			w.U16(4), w.U16(16 + 8 * n), w.U16(0), w.U16(2 * n), w.U16(sr), w.U16(es), w.U16(2 * n - sr);
			for (const auto& s : segs) {
				w.U16(s.end);
			}
			w.U16(0);
			for (const auto& s : segs) {
				w.U16(s.start);
			}
			for (const auto& s : segs) {
				w.U16(static_cast<std::uint32_t>(s.delta) & 0xFFFF);
			}
			for (std::uint32_t i = 0; i < n; ++i) {
				w.U16(0);
			}
			tables["cmap"] = std::move(w.b);
		}
		{
			Writer                                             w;  // name (Windows, Unicode BMP, en-US)
			const std::string                                  family(a_family);
			const std::string                                  post = [&] {
                std::string p;
                for (const char c : family) {
                    if (c != ' ') {
                        p += c;
                    }
                }
                return p;
			}();
			const std::vector<std::pair<int, std::string>> names{ { 1, family }, { 2, "Regular" }, { 3, family }, { 4, family }, { 6, post } };
			Writer strings;
			w.U16(0), w.U16(static_cast<std::uint32_t>(names.size())), w.U16(static_cast<std::uint32_t>(6 + 12 * names.size()));
			for (const auto& [id, text] : names) {
				w.U16(3), w.U16(1), w.U16(0x409), w.U16(static_cast<std::uint32_t>(id)), w.U16(static_cast<std::uint32_t>(text.size() * 2)),
					w.U16(static_cast<std::uint32_t>(strings.b.size()));
				for (const char c : text) {
					strings.U16(static_cast<unsigned char>(c));
				}
			}
			w.Bytes(strings.b);
			tables["name"] = std::move(w.b);
		}
		{
			Writer w;  // post 3.0
			w.U32(0x00030000);
			for (int i = 0; i < 7; ++i) {
				w.U32(0);
			}
			tables["post"] = std::move(w.b);
		}
		{
			Writer w;  // OS/2 version 3
			std::uint32_t first = 0xFFFF, last = 0;
			for (const auto c : codes) {
				if (c > 0 && c < 0xFFFF) {
					first = std::min(first, c);
					last = std::max(last, c);
				}
			}
			w.U16(3), w.S16(kUnitsPerEm / 2), w.U16(400), w.U16(5), w.U16(0);
			for (int i = 0; i < 11; ++i) {
				w.S16(0);
			}
			for (int i = 0; i < 10; ++i) {
				w.U8(0);  // panose
			}
			w.U32(0), w.U32(0), w.U32(0), w.U32(0), w.U32(0x4E4F4E45);
			w.U16(0x40), w.U16(first), w.U16(last), w.S16(asc), w.S16(-desc), w.S16(0), w.U16(static_cast<std::uint32_t>(asc)),
				w.U16(static_cast<std::uint32_t>(desc)), w.U32(1), w.U32(0), w.S16(0), w.S16(0), w.U16(0), w.U16(32), w.U16(0);
			tables["OS/2"] = std::move(w.b);
		}

		// sfnt directory (tables sorted by tag)
		const std::uint32_t nt = static_cast<std::uint32_t>(tables.size());
		std::uint32_t       es = 0;
		while ((2u << es) <= nt) {
			++es;
		}
		const std::uint32_t sr = 16u * (1u << es);
		Writer              out;
		out.U32(0x00010000), out.U16(nt), out.U16(sr), out.U16(es), out.U16(nt * 16 - sr);
		std::uint32_t offset = 12 + 16 * nt;
		for (const auto& [tag, data] : tables) {
			std::array<std::uint8_t, 4> t{ ' ', ' ', ' ', ' ' };
			std::memcpy(t.data(), tag.data(), std::min<std::size_t>(4, tag.size()));
			out.Bytes(t);
			out.U32(Checksum(data)), out.U32(offset), out.U32(static_cast<std::uint32_t>(data.size()));
			offset += static_cast<std::uint32_t>((data.size() + 3) & ~std::size_t{ 3 });
		}
		for (const auto& [tag, data] : tables) {
			out.Bytes(data);
			out.Pad4();
		}
		return out.b;
	}

	// Called at plugin load, before SFSE Menu Framework builds its font atlas: makes sure both font files
	// exist (converting them if not) and remembers their names for the overlay. Any failure is logged and
	// the overlay falls back to ImGui's default font.
	void PrepareGameFonts()
	{
		try {
			const fs::path data = GameDataDir();
			const fs::path dir = data / "SFSE" / "Plugins" / "Fonts";
			const auto have = [&](const Wanted& w) {
				std::error_code ec;
				return fs::file_size(dir / w.file, ec) > 1024 && !ec;
			};
			const auto stem = [](const Wanted& w) { return fs::path(w.file).stem().string(); };
			if (have(kRegular) && have(kBold)) {
				g_fonts = { stem(kRegular), stem(kBold) };
				REX::INFO("Game UI fonts ready ({}, {})", kRegular.file, kBold.file);
				return;
			}

			std::string from;
			const auto  file = LoadFontsSwf(data, from);
			if (!file) {
				REX::WARN("Game UI font: Interface/fonts_en.swf not found (loose or in an Interface archive); using the framework font");
				return;
			}
			const auto body = SwfBody(*file);
			if (!body) {
				REX::WARN("Game UI font: {} is not a readable SWF", from);
				return;
			}
			std::error_code ec;
			fs::create_directories(dir, ec);
			int written = 0;
			for (const auto& tag : SwfTags(*body)) {
				if (tag.code != 75) {  // DefineFont3
					continue;
				}
				for (const Wanted* w : { &kRegular, &kBold }) {
					std::string name;
					auto        probe = tag.body.size() > 5 ? std::string(reinterpret_cast<const char*>(tag.body.data() + 5), tag.body[4]) : std::string{};
					while (!probe.empty() && probe.back() == '\0') {
						probe.pop_back();
					}
					if (probe != w->swfName) {
						continue;
					}
					const auto ttf = DefineFont3ToTrueType(tag.body, w->family, &name);
					if (ttf.size() < 1024) {
						REX::WARN("Game UI font: converting '{}' failed", name);
						continue;
					}
					std::ofstream outFile(dir / w->file, std::ios::binary | std::ios::trunc);
					outFile.write(reinterpret_cast<const char*>(ttf.data()), static_cast<std::streamsize>(ttf.size()));
					if (outFile) {
						++written;
						REX::INFO("Game UI font: '{}' from {} -> {} ({} bytes)", name, from, w->file, ttf.size());
					}
				}
			}
			g_fonts = { have(kRegular) ? stem(kRegular) : std::string{}, have(kBold) ? stem(kBold) : std::string{} };
			if (written == 0) {
				REX::WARN("Game UI font: NB Architekt not found in {}; using the framework font", from);
			}
		} catch (const std::exception& e) {
			REX::WARN("Game UI font: {}", e.what());
		}
	}

	const GameFonts& Get() noexcept { return g_fonts; }
}
