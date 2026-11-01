#pragma once
// Runs a function so that a crash inside it (an access violation in our code or in the game code it calls) is caught and logged
// instead of taking the game down. Shared source, built into both plugins.

// Returns true if the function ran to the end, false if it faulted (the fault is written to the plugin log with the module,
// offset and the memory address that was touched).
bool RunGuarded(void (*a_fn)(void*), void* a_arg, const char* a_what);

// The same for any callable, e.g. Guarded("panel", [&] { ... });
#include <type_traits>
template <class F>
bool Guarded(const char* a_what, F&& a_fn)
{
	using Fn = std::remove_reference_t<F>;
	return RunGuarded([](void* a_p) { (*static_cast<Fn*>(a_p))(); }, static_cast<void*>(&a_fn), a_what);
}
