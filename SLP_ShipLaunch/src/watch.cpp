// Hardware write watchpoint (RE tool, 2026-10-27): trap every write to one address in all threads of the game
// for a while and report which instructions wrote it (rva + count). Used to find the code that resets the player's
// 3D root scale to 1.0 every frame. Debug register DR0, write-only, 4 bytes.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <Windows.h>
#include <TlHelp32.h>
#include <atomic>
#include <chrono>
#include <cstring>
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

// ---- execute breakpoints (RE tool, 2026-11-03): which game functions run, in what order, with which arguments (up to four entry addresses) ----
namespace
{
	struct ExecHit
	{
		std::atomic<std::uint32_t> count{ 0 };
		std::uintptr_t             arg[3][4]{};   // rcx rdx r8 r9 of the first three hits
		std::uintptr_t             stack[3][6]{};  // module addresses found on the stack (callers) of the first three hits
		std::uint32_t              order[3]{};     // global sequence number of the first three hits
		std::uintptr_t             stackArg[3][3]{};  // the 5th, 6th and 7th argument (rsp+0x28, +0x30, +0x38 at the entry)
		std::uintptr_t             mem[3][5][8]{};    // 64 bytes behind rcx, rdx, r8, r9 and behind rcx+0x1290 (the star map's destination fields)
		bool                       memOk[3][5]{};
	};
	ExecHit                    g_exec[4];
	std::atomic<std::uint32_t> g_execSequence{ 0 };
	std::uintptr_t             g_execBase = 0;

	bool SafeCopy(void* a_dst, const void* a_src, std::size_t a_size)
	{
		if (reinterpret_cast<std::uintptr_t>(a_src) < 0x10000) {
			return false;
		}
		__try {
			std::memcpy(a_dst, a_src, a_size);
			return true;
		} __except (EXCEPTION_EXECUTE_HANDLER) {
			return false;
		}
	}

	LONG CALLBACK OnExecException(EXCEPTION_POINTERS* a_info)
	{
		const auto hit = static_cast<std::uint32_t>(a_info->ContextRecord->Dr6 & 0xF);
		if (a_info->ExceptionRecord->ExceptionCode != EXCEPTION_SINGLE_STEP || !hit) {
			return EXCEPTION_CONTINUE_SEARCH;
		}
		for (int i = 0; i < 4; ++i) {
			if (!(hit & (1u << i))) {
				continue;
			}
			auto&      h = g_exec[i];
			const auto n = h.count++;
			if (n < 3) {
				h.order[n] = ++g_execSequence;
				h.arg[n][0] = a_info->ContextRecord->Rcx;
				h.arg[n][1] = a_info->ContextRecord->Rdx;
				h.arg[n][2] = a_info->ContextRecord->R8;
				h.arg[n][3] = a_info->ContextRecord->R9;
				{
					const auto stack = reinterpret_cast<const std::uintptr_t*>(a_info->ContextRecord->Rsp);
					for (int s = 0; s < 3; ++s) {
						SafeCopy(&h.stackArg[n][s], stack + 5 + s, sizeof(std::uintptr_t));
					}
					for (int s = 0; s < 4; ++s) {
						h.memOk[n][s] = SafeCopy(h.mem[n][s], reinterpret_cast<const void*>(h.arg[n][s]), sizeof(h.mem[n][s]));
					}
					h.memOk[n][4] = SafeCopy(h.mem[n][4], reinterpret_cast<const void*>(h.arg[n][0] + 0x1290), sizeof(h.mem[n][4]));
				}
				int  k = 0;
				auto sp = reinterpret_cast<const std::uintptr_t*>(a_info->ContextRecord->Rsp);
				for (int s = 0; s < 96 && k < 6; ++s) {
					std::uintptr_t value = 0;
					__try {
						value = sp[s];
					} __except (EXCEPTION_EXECUTE_HANDLER) {
						break;
					}
					if (value >= g_execBase && value < g_execBase + 0x10000000) {
						h.stack[n][k++] = value;
					}
				}
			}
		}
		a_info->ContextRecord->EFlags |= 0x10000;  // resume flag: run the instruction instead of trapping on it again
		a_info->ContextRecord->Dr6 = 0;
		return EXCEPTION_CONTINUE_EXECUTION;
	}

	void SetExecRegisters(const std::uintptr_t* a_addresses, int a_count, bool a_enable)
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
						ctx.Dr7 &= ~((3ull << (2 * i)) | (0xFull << (16 + 4 * i)));  // enable bits off, R/W = 00 (execute) and LEN = 00
						if (a_enable && i < a_count) {
							*regs[i] = a_addresses[i];
							ctx.Dr7 |= (1ull << (2 * i));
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

// Arms execute breakpoints on up to four function entries for a_milliseconds (call from a helper thread). One report line per address: hit count, and for the first
// three hits the order across all addresses, the first four argument registers and the module addresses on the stack (callers).
std::string TraceExecutes(const std::uintptr_t* a_addresses, int a_count, int a_milliseconds)
{
	g_execBase = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
	for (auto& h : g_exec) {
		h.count = 0;
		std::memset(h.arg, 0, sizeof(h.arg));
		std::memset(h.stack, 0, sizeof(h.stack));
		std::memset(h.order, 0, sizeof(h.order));
	}
	g_execSequence = 0;
	if (a_count > 4) {
		a_count = 4;
	}
	const auto handler = AddVectoredExceptionHandler(1, OnExecException);
	SetExecRegisters(a_addresses, a_count, true);
	std::this_thread::sleep_for(std::chrono::milliseconds(a_milliseconds));
	SetExecRegisters(a_addresses, a_count, false);
	RemoveVectoredExceptionHandler(handler);
	std::string out = std::format("traced {} function(s) for {} ms:\n", a_count, a_milliseconds);
	for (int i = 0; i < a_count; ++i) {
		out += std::format("  rva {:X}: {} hit(s)\n", a_addresses[i] - g_execBase, g_exec[i].count.load());
		for (int n = 0; n < 3 && n < static_cast<int>(g_exec[i].count.load()); ++n) {
			out += std::format("    hit #{} (seq {}): rcx {:X} rdx {:X} r8 {:X} r9 {:X}; callers:", n + 1, g_exec[i].order[n], g_exec[i].arg[n][0], g_exec[i].arg[n][1], g_exec[i].arg[n][2], g_exec[i].arg[n][3]);
			for (const auto v : g_exec[i].stack[n]) {
				if (v) {
					out += std::format(" {:X}", v - g_execBase);
				}
			}
			out += std::format("\n      stack args 5-7: {:X} {:X} {:X}\n", g_exec[i].stackArg[n][0], g_exec[i].stackArg[n][1], g_exec[i].stackArg[n][2]);
			static const char* const kNames[5] = { "rcx", "rdx", "r8", "r9", "rcx+1290" };
			for (int s = 0; s < 5; ++s) {
				if (!g_exec[i].memOk[n][s]) {
					continue;
				}
				out += std::format("      mem {}:", kNames[s]);
				for (const auto w : g_exec[i].mem[n][s]) {
					out += std::format(" {:X}", w);
				}
				out += '\n';
			}
		}
	}
	return out;
}

// ---- a call that survives a fault (RE tool): the faulting instruction and the address it touched are reported ----
namespace
{
	struct FaultNote
	{
		std::uintptr_t rip{ 0 };
		std::uintptr_t address{ 0 };
		std::uint32_t  code{ 0 };
	};

	int NoteFault(EXCEPTION_POINTERS* a_info, FaultNote* a_note)
	{
		a_note->rip = a_info->ContextRecord->Rip;
		a_note->code = a_info->ExceptionRecord->ExceptionCode;
		a_note->address = a_info->ExceptionRecord->NumberParameters > 1 ? a_info->ExceptionRecord->ExceptionInformation[1] : 0;
		return EXCEPTION_EXECUTE_HANDLER;
	}

	bool GuardedCall(void (*a_function)(void*), void* a_argument, FaultNote* a_note)
	{
		__try {
			a_function(a_argument);
			return true;
		} __except (NoteFault(GetExceptionInformation(), a_note)) {
			return false;
		}
	}
}

// Calls a_function(a_argument); false if it faulted (then a_rip is the module offset of the faulting instruction, a_code the exception code, a_address the address touched).
bool CallSurvivingFault(void (*a_function)(void*), void* a_argument, std::uintptr_t* a_rip, std::uint32_t* a_code, std::uintptr_t* a_address)
{
	FaultNote  note;
	const bool ok = GuardedCall(a_function, a_argument, &note);
	if (!ok) {
		*a_rip = note.rip - reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
		*a_code = note.code;
		*a_address = note.address;
	}
	return ok;
}
