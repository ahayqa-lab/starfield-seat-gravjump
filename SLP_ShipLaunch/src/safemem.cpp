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

namespace
{
	struct StringScan
	{
		const char* const* patterns;
		std::size_t        count;
		std::size_t        lengths[8];
		std::uintptr_t*    out;
		std::size_t*       which;
		std::size_t        max;
		std::size_t        perPattern;
		std::size_t        found;
		std::size_t        perCount[8];
	};

	void ScanStrings(const std::uint8_t* a_begin, std::size_t a_size, StringScan* a_scan)
	{
		__try {
			for (std::size_t i = 0; i < a_size && a_scan->found < a_scan->max; ++i) {
				for (std::size_t p = 0; p < a_scan->count; ++p) {
					const auto n = a_scan->lengths[p];
					if (a_begin[i] == static_cast<std::uint8_t>(a_scan->patterns[p][0]) && i + n <= a_size && a_scan->perCount[p] < a_scan->perPattern &&
						std::memcmp(a_begin + i, a_scan->patterns[p], n) == 0) {
						a_scan->out[a_scan->found] = reinterpret_cast<std::uintptr_t>(a_begin + i);
						a_scan->which[a_scan->found] = p;
						++a_scan->found;
						++a_scan->perCount[p];
					}
				}
			}
		} __except (EXCEPTION_EXECUTE_HANDLER) {
		}
	}

	struct QwordScan
	{
		const std::uint64_t* values;
		std::size_t          count;
		std::uint64_t        lo, hi;
		std::uintptr_t*      out;
		std::uint64_t*       value;
		std::size_t          max;
		std::size_t          found;
	};

	void ScanAnyQword(const std::uint64_t* a_begin, std::size_t a_count, QwordScan* a_scan)
	{
		__try {
			for (std::size_t i = 0; i < a_count && a_scan->found < a_scan->max; ++i) {
				const auto q = a_begin[i];
				if (q < a_scan->lo || q > a_scan->hi) {
					continue;
				}
				for (std::size_t v = 0; v < a_scan->count; ++v) {
					if (q == a_scan->values[v]) {
						a_scan->out[a_scan->found] = reinterpret_cast<std::uintptr_t>(a_begin + i);
						a_scan->value[a_scan->found] = q;
						++a_scan->found;
						break;
					}
				}
			}
		} __except (EXCEPTION_EXECUTE_HANDLER) {
		}
	}

	template <class F>
	void ForEachPrivateRegion(F a_function)
	{
		std::uintptr_t           address = 0x10000;
		MEMORY_BASIC_INFORMATION info{};
		while (address < 0x7FFFFFFE0000ull && VirtualQuery(reinterpret_cast<const void*>(address), &info, sizeof(info)) == sizeof(info)) {
			const auto base = reinterpret_cast<std::uintptr_t>(info.BaseAddress);
			const auto end = base + info.RegionSize;
			const bool readable = info.State == MEM_COMMIT && info.Type == MEM_PRIVATE && !(info.Protect & (PAGE_NOACCESS | PAGE_GUARD | PAGE_WRITECOMBINE)) &&
			                      (info.Protect & (PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READWRITE | PAGE_READONLY));
			if (readable && !a_function(base, end)) {
				return;
			}
			address = end;
		}
	}
}

std::size_t FindStringsInProcess(const char* const* a_patterns, std::size_t a_count, std::uintptr_t* a_out, std::size_t* a_which, std::size_t a_max, std::size_t a_perPattern)
{
	StringScan scan{};
	scan.patterns = a_patterns;
	scan.count = a_count > 8 ? 8 : a_count;
	for (std::size_t p = 0; p < scan.count; ++p) {
		scan.lengths[p] = std::strlen(a_patterns[p]);
	}
	scan.out = a_out;
	scan.which = a_which;
	scan.max = a_max;
	scan.perPattern = a_perPattern;
	ForEachPrivateRegion([&](std::uintptr_t a_base, std::uintptr_t a_end) {
		ScanStrings(reinterpret_cast<const std::uint8_t*>(a_base), a_end - a_base, &scan);
		return scan.found < scan.max;
	});
	return scan.found;
}

std::size_t FindAnyQwordInProcess(const std::uint64_t* a_values, std::size_t a_count, std::uintptr_t* a_out, std::uint64_t* a_value, std::size_t a_max)
{
	QwordScan scan{};
	scan.values = a_values;
	scan.count = a_count;
	scan.lo = ~0ull;
	scan.hi = 0;
	for (std::size_t v = 0; v < a_count; ++v) {
		scan.lo = a_values[v] < scan.lo ? a_values[v] : scan.lo;
		scan.hi = a_values[v] > scan.hi ? a_values[v] : scan.hi;
	}
	scan.out = a_out;
	scan.value = a_value;
	scan.max = a_max;
	ForEachPrivateRegion([&](std::uintptr_t a_base, std::uintptr_t a_end) {
		const auto begin = (a_base + 7) & ~std::uintptr_t(7);
		ScanAnyQword(reinterpret_cast<const std::uint64_t*>(begin), (a_end - begin) / 8, &scan);
		return scan.found < scan.max;
	});
	return scan.found;
}

std::size_t FindAnyQwordInModule(const std::uint64_t* a_values, std::size_t a_count, std::uintptr_t* a_out, std::uint64_t* a_value, std::size_t a_max)
{
	QwordScan scan{};
	scan.values = a_values;
	scan.count = a_count;
	scan.lo = ~0ull;
	scan.hi = 0;
	for (std::size_t v = 0; v < a_count; ++v) {
		scan.lo = a_values[v] < scan.lo ? a_values[v] : scan.lo;
		scan.hi = a_values[v] > scan.hi ? a_values[v] : scan.hi;
	}
	scan.out = a_out;
	scan.value = a_value;
	scan.max = a_max;
	const auto base = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
	const auto nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
	const auto end = base + nt->OptionalHeader.SizeOfImage;
	std::uintptr_t           address = base;
	MEMORY_BASIC_INFORMATION info{};
	while (address < end && scan.found < scan.max && VirtualQuery(reinterpret_cast<const void*>(address), &info, sizeof(info)) == sizeof(info)) {
		const auto regionBase = reinterpret_cast<std::uintptr_t>(info.BaseAddress);
		const auto regionEnd = regionBase + info.RegionSize;
		const bool readable = info.State == MEM_COMMIT && !(info.Protect & (PAGE_NOACCESS | PAGE_GUARD)) && (info.Protect & (PAGE_READWRITE | PAGE_WRITECOPY | PAGE_READONLY));
		if (readable) {
			const auto begin = (regionBase + 7) & ~std::uintptr_t(7);
			ScanAnyQword(reinterpret_cast<const std::uint64_t*>(begin), (regionEnd - begin) / 8, &scan);
		}
		address = regionEnd;
	}
	return scan.found;
}
