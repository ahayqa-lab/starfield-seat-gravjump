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

// ---- several addresses at once (DR0..DR3, 8 bytes each), with the module addresses found on the stack at the first hit of each writer (its callers) ----
namespace
{
	struct MultiHit
	{
		std::atomic<std::uintptr_t> rip{ 0 };
		std::atomic<std::uint32_t>  count{ 0 };
		std::atomic<std::uint32_t>  mask{ 0 };
		std::uintptr_t              stack[8]{};
	};
	MultiHit       g_multi[kMaxHits];
	std::uintptr_t g_imageBase = 0;

	LONG CALLBACK OnMultiException(EXCEPTION_POINTERS* a_info)
	{
		const auto hit = static_cast<std::uint32_t>(a_info->ContextRecord->Dr6 & 0xF);
		if (a_info->ExceptionRecord->ExceptionCode != EXCEPTION_SINGLE_STEP || !hit) {
			return EXCEPTION_CONTINUE_SEARCH;
		}
		const auto rip = a_info->ContextRecord->Rip;
		for (int i = 0; i < kMaxHits; ++i) {
			auto expected = std::uintptr_t{ 0 };
			if (g_multi[i].rip.load() == rip) {
				++g_multi[i].count;
				g_multi[i].mask |= hit;
				break;
			}
			if (g_multi[i].rip.compare_exchange_strong(expected, rip)) {
				int  n = 0;
				auto sp = reinterpret_cast<const std::uintptr_t*>(a_info->ContextRecord->Rsp);
				for (int k = 0; k < 96 && n < 8; ++k) {
					std::uintptr_t value = 0;
					__try {
						value = sp[k];
					} __except (EXCEPTION_EXECUTE_HANDLER) {
						break;
					}
					if (value >= g_imageBase && value < g_imageBase + 0x10000000) {
						g_multi[i].stack[n++] = value;
					}
				}
				++g_multi[i].count;
				g_multi[i].mask |= hit;
				break;
			}
		}
		a_info->ContextRecord->Dr6 = 0;
		return EXCEPTION_CONTINUE_EXECUTION;
	}

	void SetDebugRegisters(const std::uintptr_t* a_addresses, int a_count, bool a_enable)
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
					std::uintptr_t* regs[4] = { reinterpret_cast<std::uintptr_t*>(&ctx.Dr0), reinterpret_cast<std::uintptr_t*>(&ctx.Dr1),
						reinterpret_cast<std::uintptr_t*>(&ctx.Dr2), reinterpret_cast<std::uintptr_t*>(&ctx.Dr3) };
					for (int i = 0; i < 4; ++i) {
						ctx.Dr7 &= ~((3ull << (2 * i)) | (0xFull << (16 + 4 * i)));  // clear this register's enable and R/W + LEN bits
						if (a_enable && i < a_count) {
							*regs[i] = a_addresses[i];
							ctx.Dr7 |= (1ull << (2 * i)) | (1ull << (16 + 4 * i)) | (2ull << (18 + 4 * i));  // enable, write, 8 bytes
						} else {
							*regs[i] = 0;
						}
					}
					SetThreadContext(thread, &ctx);
				}
				ResumeThread(thread);
			}
			CloseHandle(thread);
		}
		CloseHandle(snap);
	}
}

// Arms write watches on up to four 8-byte slots for a_milliseconds (call from a helper thread, not the game thread). Returns one line per distinct writer:
// the instruction after the write, how often, which of the slots, and the module addresses seen on the stack (its callers).
std::string WatchWritesMulti(const std::uintptr_t* a_addresses, int a_count, int a_milliseconds)
{
	g_imageBase = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
	for (int i = 0; i < kMaxHits; ++i) {
		g_multi[i].rip = 0;
		g_multi[i].count = 0;
		g_multi[i].mask = 0;
		for (auto& v : g_multi[i].stack) {
			v = 0;
		}
	}
	if (a_count > 4) {
		a_count = 4;
	}
	const auto handler = AddVectoredExceptionHandler(1, OnMultiException);
	SetDebugRegisters(a_addresses, a_count, true);
	std::this_thread::sleep_for(std::chrono::milliseconds(a_milliseconds));
	SetDebugRegisters(a_addresses, a_count, false);
	RemoveVectoredExceptionHandler(handler);
	std::string out = std::format("watched {} slot(s) for {} ms:\n", a_count, a_milliseconds);
	for (int i = 0; i < kMaxHits && g_multi[i].rip; ++i) {
		const auto rip = g_multi[i].rip.load();
		out += std::format("  writer rva {:X} x{} slots mask {:X} callers:", rip - g_imageBase, g_multi[i].count.load(), g_multi[i].mask.load());
		for (const auto v : g_multi[i].stack) {
			if (v) {
				out += std::format(" {:X}", v - g_imageBase);
			}
		}
		out += '\n';
	}
	return out;
}
