// Hold-a-key watcher for the pilot-seat grav jump. Polls the keyboard (and an XInput pad) on its own thread;
// the game's state is checked by the caller, this file only decides "the player held the button long enough".
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <Windows.h>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <fstream>
#include <optional>
#include <string>
#include <thread>

#include "seatinput.h"

namespace SeatInput
{
	namespace
	{
		std::atomic<float> g_progress{ 0.0f };
		std::atomic_bool   g_listen{ false };
		std::atomic_int    g_selectionDelta{ 0 };
		std::atomic_bool   g_questOpen{ false };
		std::string        g_questKeyLabel;  // set once at start, then read only

		LRESULT CALLBACK MouseHook(int a_code, WPARAM a_wParam, LPARAM a_lParam)
		{
			if (a_code == HC_ACTION && g_listen.load(std::memory_order_relaxed)) {
				const auto info = reinterpret_cast<const MSLLHOOKSTRUCT*>(a_lParam);
				if (a_wParam == WM_MOUSEWHEEL) {
					g_selectionDelta += static_cast<short>(HIWORD(info->mouseData)) > 0 ? -1 : 1;
				} else if (a_wParam == WM_XBUTTONDOWN) {
					g_selectionDelta += HIWORD(info->mouseData) == XBUTTON1 ? -1 : 1;
				}
			}
			return CallNextHookEx(nullptr, a_code, a_wParam, a_lParam);
		}

		void StartMouseHook()
		{
			std::thread([] {
				const auto hook = SetWindowsHookExW(WH_MOUSE_LL, MouseHook, GetModuleHandleW(nullptr), 0);
				if (!hook) {
					REX::WARN("Mouse wheel listener could not start (error {})", GetLastError());
					return;
				}
				MSG msg;
				while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
					TranslateMessage(&msg);
					DispatchMessageW(&msg);
				}
			}).detach();
		}
		std::string        g_keyLabel{ "Y" };  // set once at start, then read only
		const char* const kIni = R"(Data\SFSE\Plugins\SLP_ShipLaunch.ini)";

		struct Config
		{
			bool  enabled{ true };
			int   key{ 'Y' };       // keyboard virtual key (letters and digits are their ASCII code); 0 = off
			WORD  pad{ 0x8000 };    // XInput button mask (A 1000, B 2000, X 4000, Y 8000); 0 = off
			float holdSeconds{ 1.0f };
			int   questKey{ 'B' };  // opens the quest window beside the systems list; 0 = off
		};

		struct Pad
		{
			DWORD packet;
			WORD  buttons;
			BYTE  leftTrigger, rightTrigger;
			SHORT lx, ly, rx, ry;
		};
		using GetStateFn = DWORD(WINAPI*)(DWORD, Pad*);

		std::string Trim(const std::string& a_text)
		{
			const auto begin = a_text.find_first_not_of(" \t\r");
			const auto end = a_text.find_last_not_of(" \t\r");
			return begin == std::string::npos ? std::string{} : a_text.substr(begin, end - begin + 1);
		}

		std::string Lower(std::string a_text)
		{
			std::transform(a_text.begin(), a_text.end(), a_text.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
			return a_text;
		}

		Config Load()
		{
			Config config;
			std::ifstream in(kIni);
			for (std::string line; std::getline(in, line);) {
				line = line.substr(0, line.find(';'));
				const auto eq = line.find('=');
				if (eq == std::string::npos) {
					continue;
				}
				const auto name = Lower(Trim(line.substr(0, eq)));
				const auto value = Trim(line.substr(eq + 1));
				try {
					if (name == "enabled") {
						config.enabled = value != "0";
					} else if (name == "key") {
						config.key = value.empty() || value == "0" ? 0 : std::toupper(static_cast<unsigned char>(value[0]));
					} else if (name == "gamepadbutton") {
						const auto button = Lower(value);
						config.pad = button == "a" ? 0x1000 : button == "b" ? 0x2000 : button == "x" ? 0x4000 : button == "y" ? 0x8000 : 0;
					} else if (name == "questkey") {
						config.questKey = value.empty() || value == "0" ? 0 : std::toupper(static_cast<unsigned char>(value[0]));
					} else if (name == "holdseconds") {
						config.holdSeconds = std::max(0.2f, std::stof(value));
					}
				} catch (const std::exception&) {}
			}
			return config;
		}

		bool GameHasFocus()
		{
			DWORD pid = 0;
			GetWindowThreadProcessId(GetForegroundWindow(), &pid);
			return pid == GetCurrentProcessId();
		}

		bool PadDown(GetStateFn a_getState, WORD a_mask)
		{
			for (DWORD i = 0; a_getState && a_mask && i < 4; ++i) {
				Pad pad{};
				if (a_getState(i, &pad) == ERROR_SUCCESS && (pad.buttons & a_mask)) {
					return true;
				}
			}
			return false;
		}
	}

	void Listen(bool a_on)
	{
		if (g_listen.exchange(a_on) != a_on && !a_on) {
			g_selectionDelta = 0;
		}
	}

	int TakeSelectionDelta()
	{
		return g_selectionDelta.exchange(0);
	}

	bool QuestWindowOpen()
	{
		return g_questOpen.load();
	}

	void CloseQuestWindow()
	{
		g_questOpen = false;
	}

	std::string QuestKeyLabel()
	{
		return g_questKeyLabel;
	}

	float HoldProgress()
	{
		return g_progress.load();
	}

	std::string KeyLabel()
	{
		return g_keyLabel;
	}

	void Start(void (*a_onHold)())
	{
		const auto config = Load();
		StartMouseHook();
		if (config.questKey) {
			g_questKeyLabel = std::string(1, static_cast<char>(config.questKey));
			std::thread([key = config.questKey] {
				bool wasDown = false;
				while (true) {
					std::this_thread::sleep_for(std::chrono::milliseconds(25));
					const bool down = GameHasFocus() && (GetAsyncKeyState(key) & 0x8000);
					if (down && !wasDown) {
						g_questOpen = !g_questOpen.load();
					}
					wasDown = down;
				}
			}).detach();
		}
		if (config.key) {
			g_keyLabel = std::string(1, static_cast<char>(config.key));
		} else if (config.pad) {
			g_keyLabel = config.pad == 0x1000 ? "A" : config.pad == 0x2000 ? "B" : config.pad == 0x4000 ? "X" : "Y";
		}
		if (!config.enabled || (!config.key && !config.pad)) {
			REX::INFO("Seat jump input is off");
			return;
		}
		GetStateFn getState = nullptr;
		if (config.pad) {
			if (const auto library = LoadLibraryA("xinput1_4.dll")) {
				getState = reinterpret_cast<GetStateFn>(GetProcAddress(library, "XInputGetState"));
			}
		}
		REX::INFO("Seat jump input: hold key {} / pad button mask {:X} for {} s", config.key, config.pad, config.holdSeconds);

		std::thread([config, getState, a_onHold] {
			using Clock = std::chrono::steady_clock;
			const auto hold = std::chrono::duration<float>(config.holdSeconds);
			std::optional<Clock::time_point> heldSince;
			bool fired = false;  // one call per press: the button has to be released before the next one counts
			while (true) {
				std::this_thread::sleep_for(std::chrono::milliseconds(25));
				const bool down = GameHasFocus() &&
				                  ((config.key && (GetAsyncKeyState(config.key) & 0x8000)) || PadDown(getState, config.pad));
				if (!down) {
					heldSince.reset();
					fired = false;
					g_progress = 0.0f;
				} else if (!fired) {
					if (!heldSince) {
						heldSince = Clock::now();
					} else if (Clock::now() - *heldSince >= hold) {
						fired = true;
						g_progress = 1.0f;
						a_onHold();
					} else {
						g_progress = std::clamp(std::chrono::duration<float>(Clock::now() - *heldSince) / hold, 0.0f, 1.0f);
					}
				}
			}
		}).detach();
	}
}
