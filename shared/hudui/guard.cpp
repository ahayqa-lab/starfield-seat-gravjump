#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <Windows.h>
#include <cstdint>
#include <cstring>

#include "guard.h"

namespace
{
	int Report(unsigned a_code, EXCEPTION_POINTERS* a_info, const char* a_what)
	{
		const auto address = reinterpret_cast<std::uintptr_t>(a_info->ExceptionRecord->ExceptionAddress);
		HMODULE    module = nullptr;
		char       path[MAX_PATH]{};
		GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCSTR>(address), &module);
		if (module) {
			GetModuleFileNameA(module, path, MAX_PATH);
		}
		const char* name = std::strrchr(path, '\\');
		name = name ? name + 1 : path;
		std::uintptr_t touched = 0;
		if (a_code == EXCEPTION_ACCESS_VIOLATION && a_info->ExceptionRecord->NumberParameters >= 2) {
			touched = static_cast<std::uintptr_t>(a_info->ExceptionRecord->ExceptionInformation[1]);
		}
		REX::WARN("GUARD: {} faulted: exception {:08X} at {}+{:X} (address {:X}), memory touched {:X}", a_what, a_code, name,
			address - reinterpret_cast<std::uintptr_t>(module), address, touched);
		return EXCEPTION_EXECUTE_HANDLER;
	}
}

bool RunGuarded(void (*a_fn)(void*), void* a_arg, const char* a_what)
{
	__try {
		a_fn(a_arg);
		return true;
	} __except (Report(GetExceptionCode(), GetExceptionInformation(), a_what)) {
		return false;
	}
}
