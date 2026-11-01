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

// Finds every 8-byte aligned occurrence of a value in the process's committed, readable, non-image memory (a survey tool: run it on a background thread).
std::size_t FindQwordInProcess(std::uint64_t a_value, std::uintptr_t* a_out, std::size_t a_max);

// Finds a byte string in the process's private committed memory (a survey tool: background thread only).
std::size_t FindBytesInProcess(const void* a_pattern, std::size_t a_length, std::uintptr_t* a_out, std::size_t a_max);
// Is the key down right now (a virtual key code)?
bool IsKeyDown(int a_virtualKey);
