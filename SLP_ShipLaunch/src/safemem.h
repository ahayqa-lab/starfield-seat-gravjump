#pragma once
#include <cstddef>
#include <cstdint>

// Reads raw game memory without ever crashing: false if the address isn't readable.
bool SafeRead(std::uintptr_t a_address, void* a_out, std::size_t a_size);

template <class T>
bool SafeRead(std::uintptr_t a_address, T& a_out)
{
	return SafeRead(a_address, &a_out, sizeof(T));
}
