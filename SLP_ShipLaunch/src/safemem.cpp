#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <Windows.h>
#include <cstring>

#include "safemem.h"

bool SafeRead(std::uintptr_t a_address, void* a_out, std::size_t a_size)
{
	if (a_address < 0x10000) {
		return false;
	}
	__try {
		std::memcpy(a_out, reinterpret_cast<const void*>(a_address), a_size);
		return true;
	} __except (EXCEPTION_EXECUTE_HANDLER) {
		return false;
	}
}

namespace
{
	// no C++ objects with destructors here: this function uses structured exception handling
	void ScanBlock(const std::uint64_t* a_begin, std::size_t a_count, std::uint64_t a_value, std::uintptr_t* a_out, std::size_t a_max, std::size_t* a_found)
	{
		__try {
			for (std::size_t i = 0; i < a_count && *a_found < a_max; ++i) {
				if (a_begin[i] == a_value) {
					a_out[(*a_found)++] = reinterpret_cast<std::uintptr_t>(a_begin + i);
				}
			}
		} __except (EXCEPTION_EXECUTE_HANDLER) {
		}
	}
}

std::size_t FindQwordInProcess(std::uint64_t a_value, std::uintptr_t* a_out, std::size_t a_max)
{
	std::size_t                found = 0;
	std::uintptr_t             address = 0x10000;
	MEMORY_BASIC_INFORMATION   info{};
	while (found < a_max && address < 0x7FFFFFFE0000ull && VirtualQuery(reinterpret_cast<const void*>(address), &info, sizeof(info)) == sizeof(info)) {
		const auto base = reinterpret_cast<std::uintptr_t>(info.BaseAddress);
		const auto end = base + info.RegionSize;
		const bool readable = info.State == MEM_COMMIT && info.Type == MEM_PRIVATE && !(info.Protect & (PAGE_NOACCESS | PAGE_GUARD | PAGE_WRITECOMBINE)) &&
		                      (info.Protect & (PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READWRITE | PAGE_READONLY));
		if (readable) {
			ScanBlock(reinterpret_cast<const std::uint64_t*>((base + 7) & ~std::uintptr_t(7)), (end - ((base + 7) & ~std::uintptr_t(7))) / 8, a_value, a_out, a_max, &found);
		}
		address = end;
	}
	return found;
}

namespace
{
	void ScanBytes(const std::uint8_t* a_begin, std::size_t a_size, const std::uint8_t* a_pattern, std::size_t a_length, std::uintptr_t* a_out, std::size_t a_max, std::size_t* a_found)
	{
		__try {
			for (std::size_t i = 0; i + a_length <= a_size && *a_found < a_max; ++i) {
				if (a_begin[i] == a_pattern[0] && std::memcmp(a_begin + i, a_pattern, a_length) == 0) {
					a_out[(*a_found)++] = reinterpret_cast<std::uintptr_t>(a_begin + i);
				}
			}
		} __except (EXCEPTION_EXECUTE_HANDLER) {
		}
	}
}

std::size_t FindBytesInProcess(const void* a_pattern, std::size_t a_length, std::uintptr_t* a_out, std::size_t a_max)
{
	std::size_t              found = 0;
	std::uintptr_t           address = 0x10000;
	MEMORY_BASIC_INFORMATION info{};
	while (a_length && found < a_max && address < 0x7FFFFFFE0000ull && VirtualQuery(reinterpret_cast<const void*>(address), &info, sizeof(info)) == sizeof(info)) {
		const auto base = reinterpret_cast<std::uintptr_t>(info.BaseAddress);
		const auto end = base + info.RegionSize;
		const bool readable = info.State == MEM_COMMIT && info.Type == MEM_PRIVATE && !(info.Protect & (PAGE_NOACCESS | PAGE_GUARD | PAGE_WRITECOMBINE)) &&
		                      (info.Protect & (PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READWRITE | PAGE_READONLY));
		if (readable) {
			ScanBytes(reinterpret_cast<const std::uint8_t*>(base), end - base, static_cast<const std::uint8_t*>(a_pattern), a_length, a_out, a_max, &found);
		}
		address = end;
	}
	return found;
}

bool IsKeyDown(int a_virtualKey)
{
	return (GetAsyncKeyState(a_virtualKey) & 0x8000) != 0;
}
