// Hardware write watchpoint (RE tool, 2026-10-27): trap every write to one address in all threads of the game
// for a while and report which instructions wrote it (rva + count). Used to find the code that resets the player's
// 3D root scale to 1.0 every frame. Debug register DR0, write-only, 4 bytes.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <Windows.h>
#include <TlHelp32.h>
#include <atomic>
#include <format>
#include <string>
#include <thread>

namespace
{
	constexpr int kMaxHits = 64;
	std::atomic<std::uintptr_t> g_hitRip[kMaxHits];
	std::atomic<std::uint32_t>  g_hitCount[kMaxHits];
	std::atomic<std::uintptr_t> g_watchAddress{ 0 };

	LONG CALLBACK OnException(EXCEPTION_POINTERS* a_info)
	{
		if (a_info->ExceptionRecord->ExceptionCode != EXCEPTION_SINGLE_STEP || !(a_info->ContextRecord->Dr6 & 1)) {
			return EXCEPTION_CONTINUE_SEARCH;
		}
		const auto rip = a_info->ContextRecord->Rip;   // instruction AFTER the write
		for (int i = 0; i < kMaxHits; ++i) {
			auto expected = std::uintptr_t{ 0 };
			if (g_hitRip[i].load() == rip || g_hitRip[i].compare_exchange_strong(expected, rip)) {
				++g_hitCount[i];
				break;
			}
		}
		a_info->ContextRecord->Dr6 = 0;
		return EXCEPTION_CONTINUE_EXECUTION;
	}

	void SetDr0(std::uintptr_t a_address, bool a_enable)
	{
		const auto self = GetCurrentThreadId();
		const auto snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
		THREADENTRY32 entry{ sizeof(entry) };
		for (BOOL ok = Thread32First(snap, &entry); ok; ok = Thread32Next(snap, &entry)) {
			if (entry.th32OwnerProcessID != GetCurrentProcessId() || entry.th32ThreadID == self) {
				continue;
			}
			const auto thread = OpenThread(THREAD_GET_CONTEXT | THREAD_SET_CONTEXT | THREAD_SUSPEND_RESUME, FALSE, entry.th32ThreadID);
			if (!thread) {
				continue;
			}
			if (SuspendThread(thread) != static_cast<DWORD>(-1)) {
				CONTEXT ctx{};
				ctx.ContextFlags = CONTEXT_DEBUG_REGISTERS;
				if (GetThreadContext(thread, &ctx)) {
					ctx.Dr0 = a_enable ? a_address : 0;
					// L0 enable, R/W0 = 01 (write), LEN0 = 11 (4 bytes)
					ctx.Dr7 = a_enable ? (ctx.Dr7 & ~0xF0003ull) | 1ull | (1ull << 16) | (3ull << 18) : (ctx.Dr7 & ~0xF0003ull);
					SetThreadContext(thread, &ctx);
				}
				ResumeThread(thread);
			}
			CloseHandle(thread);
		}
		CloseHandle(snap);
	}
}

// Arms a write watch on a_address for a_milliseconds (call from a helper thread, not the game thread),
// returns "rva xN" for every distinct writer.
std::string WatchWrites(std::uintptr_t a_address, int a_milliseconds)
{
	for (int i = 0; i < kMaxHits; ++i) {
		g_hitRip[i] = 0;
		g_hitCount[i] = 0;
	}
	const auto handler = AddVectoredExceptionHandler(1, OnException);
	SetDr0(a_address, true);
	std::this_thread::sleep_for(std::chrono::milliseconds(a_milliseconds));
	SetDr0(a_address, false);
	RemoveVectoredExceptionHandler(handler);
	const auto base = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
	std::string out = std::format("watch {:#x} for {} ms:", a_address, a_milliseconds);
	for (int i = 0; i < kMaxHits && g_hitRip[i]; ++i) {
		const auto rip = g_hitRip[i].load();
		out += rip >= base && rip < base + 0x10000000 ? std::format(" rva {:X} x{}", rip - base, g_hitCount[i].load())
		                                              : std::format(" {:#x} x{}", rip, g_hitCount[i].load());
	}
	return out;
}
