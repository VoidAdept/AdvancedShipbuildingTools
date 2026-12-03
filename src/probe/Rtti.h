#pragma once
// =====================================================================================================
// Rtti.h -- reading game memory safely, and telling what kind of object sits at an address
// =====================================================================================================
//
// The game is compiled with Microsoft's C++ compiler, which stores run-time type information (RTTI)
// beside every class with virtual functions: from an object's first 8 bytes (its vtable pointer) one can
// find its class name and every base class. The mod uses this to recognise engine objects reached by
// walking raw memory ("is this a TESObjectREFR?") without relying on hard-coded layouts.
// Every read is guarded; a bad pointer yields "no class" or false instead of a crash.

namespace sac::rtti
{
	struct ImageRange
	{
		std::uintptr_t base{ 0 };
		std::uintptr_t end{ 0 };

		[[nodiscard]] bool Contains(std::uintptr_t a) const noexcept { return a >= base && a < end; }
	};

	[[nodiscard]] const ImageRange& GameImage() noexcept;

	// True if [a_addr, a_addr + a_size) is committed, readable memory.
	[[nodiscard]] bool IsReadable(std::uintptr_t a_addr, std::size_t a_size) noexcept;

	// Reads a pointer-sized value; returns false on fault.
	[[nodiscard]] bool SafeReadPtr(std::uintptr_t a_addr, std::uintptr_t& a_out) noexcept;

	// Copies a_size bytes; returns false on fault.
	[[nodiscard]] bool SafeCopy(std::uintptr_t a_addr, void* a_dst, std::size_t a_size) noexcept;

	// Demangled most-derived class name ("SpaceshipEditor::ModuleModeState_Edit"), or empty.
	[[nodiscard]] std::string ClassName(const void* a_object);

	// True if the object's RTTI hierarchy contains a class whose demangled name equals a_base.
	[[nodiscard]] bool DerivesFrom(const void* a_object, std::string_view a_base);

	// Like DerivesFrom, but also requires a_object to be the start of the complete object and a_base
	// to sit at offset 0 inside it, so a_object can be used directly as an a_base pointer.
	[[nodiscard]] bool IsA(const void* a_object, std::string_view a_base);

	// All demangled base-class names (most-derived first), for logging.
	[[nodiscard]] std::vector<std::string> Hierarchy(const void* a_object);

	// "?.AVFoo@Bar@@" / ".?AVFoo@Bar@@" -> "Bar::Foo"
	[[nodiscard]] std::string Demangle(std::string_view a_decorated);
}
