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
