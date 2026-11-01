// Stage 3 of GravJumpQTE: a target-tracking minigame that runs while the grav drive spools up.
//
// The game's per-ship update (RVA 2112320) calls the jump COMPLETION (210D7B0) from exactly one place (RVA 21125F5) once the spool is full. This file wraps that call:
// while the tracking minigame for the player's ship is running, the wrapper simply does not call it (the update tries again every frame), so the ship waits at full
// spool; when the minigame is won the call goes through and the jump completes as in vanilla. The minigame starts when the game reports GravJumpEvent state 0
// ("initiated") for the player's ship, so it runs during the spool animation.
// Input: joystick (winmm joystick API = any HOTAS/stick; Y inverted by the plugin) + XInput right stick + mouse (raw deltas) move a reticle onto a moving target.
// Speed boost (position only, nothing saved): while the minigame runs the ship is moved forward every frame with the console's setpos command along the view direction.
#include "render.h"
#include "track.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <fstream>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>
#include <windows.h>
#include <mmsystem.h>

namespace
{
	constexpr std::size_t kCompletionCallSite = 0x21125F5;   // call 210D7B0 inside the per-ship update 2112320
	constexpr std::size_t kCompletionFunc = 0x210D7B0;       // void (ship)
	constexpr std::uint32_t kStateInitiated = 0;
	constexpr std::uint32_t kStateCompleted = 1;
	constexpr std::uint32_t kStateArrived = 2;

	using CompletionFn = void (*)(void*);
	CompletionFn g_origCompletion = nullptr;

	std::atomic<bool>  g_hold{ false };
	std::atomic<void*> g_holdShip{ nullptr };
	std::atomic<bool>  g_running{ false };

	void CompletionHook(void* a_ship)
	{
		if (g_hold.load() && a_ship == g_holdShip.load()) {
			return;   // waiting for the tracking minigame
		}
		g_origCompletion(a_ship);
	}

	// ---------------------------------------------------------------- console (used for the position-only speed boost)
	void RunConsole(const std::string& a_cmd)
	{
		static REL::Relocation<void (*)(std::uint64_t, const char*)> exec{ REL::ID(166307) };   // same call Console Command Runner uses
		exec(0, a_cmd.c_str());
	}

	// ---------------------------------------------------------------- state shown by the overlay
	struct View
	{
		float tx = 0, ty = 0;   // target
		float rx = 0, ry = 0;   // reticle
		float progress = 0;     // 0..1
		bool  onTarget = false;
		bool  locked = false;
		std::string device = "mouse";
	};
	std::mutex g_viewLock;
	View       g_view;

	int         g_w = 1000, g_h = 600;          // overlay window (set at start from the game window)
	RECT        g_arena{ 60, 60, 940, 480 };    // tracking area inside the window
	Render::Surface g_surf;
	int             g_wx = 0, g_wy = 0;

	std::atomic<long> g_mouseDx{ 0 }, g_mouseDy{ 0 };
	HWND              g_wnd = nullptr;

	LRESULT CALLBACK TrackProc(HWND h, UINT m, WPARAM w, LPARAM l)
	{
		if (m == WM_INPUT) {
			UINT size = 0;
			GetRawInputData(reinterpret_cast<HRAWINPUT>(l), RID_INPUT, nullptr, &size, sizeof(RAWINPUTHEADER));
			if (size > 0 && size < 256) {
				alignas(8) BYTE buf[256];
				if (GetRawInputData(reinterpret_cast<HRAWINPUT>(l), RID_INPUT, buf, &size, sizeof(RAWINPUTHEADER)) == size) {
					const auto* ri = reinterpret_cast<RAWINPUT*>(buf);
					if (ri->header.dwType == RIM_TYPEMOUSE && !(ri->data.mouse.usFlags & MOUSE_MOVE_ABSOLUTE)) {
						g_mouseDx += ri->data.mouse.lLastX;
						g_mouseDy += ri->data.mouse.lLastY;
					}
				}
			}
			return 0;
		}
		if (m == WM_ERASEBKGND) { return 1; }
		return DefWindowProcA(h, m, w, l);
	}

	bool GameForeground()
	{
		DWORD pid = 0;
		GetWindowThreadProcessId(GetForegroundWindow(), &pid);
		return pid == GetCurrentProcessId();
	}

	BOOL CALLBACK FindProc(HWND h, LPARAM p)
	{
		DWORD pid = 0;
		GetWindowThreadProcessId(h, &pid);
		if (pid == GetCurrentProcessId() && IsWindowVisible(h) && GetWindow(h, GW_OWNER) == nullptr && h != g_wnd) {
			RECT r;
			GetWindowRect(h, &r);
			if (r.right - r.left > 400) {
				*reinterpret_cast<HWND*>(p) = h;
				return FALSE;
			}
		}
		return TRUE;
	}

	void SizeAndPlaceWindow(bool a_resize)
	{
		RECT gr{ 0, 0, 1920, 1080 };
		HWND gw = nullptr;
		EnumWindows(FindProc, reinterpret_cast<LPARAM>(&gw));
		if (gw) { GetWindowRect(gw, &gr); }
		const int gw_ = gr.right - gr.left, gh_ = gr.bottom - gr.top;
		if (a_resize) {
			const float s = (std::max)(0.4f, (std::min)(1.2f, GetConfig().arenaScale));
			g_w = static_cast<int>(gw_ * 0.80f * s);
			g_h = static_cast<int>(gh_ * 0.72f * s);
			g_arena = RECT{ 70, 50, g_w - 70, g_h - 110 };
		}
		g_wx = gr.left + (gw_ - g_w) / 2;
		g_wy = gr.top + (gh_ - g_h) / 2;
		if (a_resize || !g_surf.bits) { Render::CreateSurface(g_surf, g_w, g_h); }
		SetWindowPos(g_wnd, HWND_TOPMOST, g_wx, g_wy, g_w, g_h, SWP_NOACTIVATE | SWP_SHOWWINDOW);
	}

	// ---------------------------------------------------------------- input
	struct XInputState { DWORD packet; WORD buttons; BYTE lt, rt; SHORT lx, ly, rx, ry; };
	using XInputGetStateFn = DWORD(WINAPI*)(DWORD, XInputState*);
	XInputGetStateFn g_xinput = nullptr;

	float Norm(long v, long lo, long hi)
	{
		const float mid = (lo + hi) * 0.5f, half = (hi - lo) * 0.5f;
		float       x = (v - mid) / half;
		if (std::fabs(x) < 0.13f) { return 0.0f; }   // dead zone
		x = (x > 0 ? x - 0.13f : x + 0.13f) / 0.87f;
		return (std::max)(-1.0f, (std::min)(1.0f, x));
	}

	// strongest deflection among all connected sticks (HOTAS, joystick, pad); the device name comes back through a_name.
	// The joystick's Y is inverted HERE (config InvertJoystickY): the device and the game's own settings stay untouched.
	void ReadSticks(float& a_x, float& a_y, std::string& a_name)
	{
		static std::vector<UINT> ids;
		static auto              lastScan = std::chrono::steady_clock::time_point{};
		const auto               now = std::chrono::steady_clock::now();
		if (now - lastScan > std::chrono::seconds(2)) {
			lastScan = now;
			ids.clear();
			const UINT n = joyGetNumDevs();
			for (UINT i = 0; i < n && i < 16; ++i) {
				JOYINFOEX ji{};
				ji.dwSize = sizeof(ji);
				ji.dwFlags = JOY_RETURNX | JOY_RETURNY;
				if (joyGetPosEx(i, &ji) == JOYERR_NOERROR) { ids.push_back(i); }
			}
		}
		float bx = 0, by = 0, best = 0;
		for (const UINT id : ids) {
			JOYINFOEX ji{};
			ji.dwSize = sizeof(ji);
			ji.dwFlags = JOY_RETURNX | JOY_RETURNY;
			if (joyGetPosEx(id, &ji) != JOYERR_NOERROR) { continue; }
			const float x = Norm(static_cast<long>(ji.dwXpos), 0, 65535);
			float       y = Norm(static_cast<long>(ji.dwYpos), 0, 65535);
			if (GetConfig().invertJoystickY) { y = -y; }
			const float mag = std::fabs(x) + std::fabs(y);
			if (mag > best) { best = mag; bx = x; by = y; a_name = GetConfig().invertJoystickY ? "joystick (Y inverted)" : "joystick"; }
		}
		if (g_xinput) {
			for (DWORD i = 0; i < 4; ++i) {
				XInputState st{};
				if (g_xinput(i, &st) == ERROR_SUCCESS) {
					const float x = Norm(st.rx, -32768, 32767), y = -Norm(st.ry, -32768, 32767);
					const float mag = std::fabs(x) + std::fabs(y);
					if (mag > best) { best = mag; bx = x; by = y; a_name = "gamepad"; }
				}
			}
		}
		a_x = bx;
		a_y = by;
	}

	// ---------------------------------------------------------------- the camera's view direction (= the ship's nose in the flight camera)
	RE::NiCamera* FindCamera()
	{
		static const std::uintptr_t cameraVtable = REL::Relocation<std::uintptr_t>{ RE::VTABLE::NiCamera[0] }.address();
		const auto                  readable = [](std::uintptr_t p, std::size_t n) { return p > 0x10000 && (p & 7) == 0 && !IsBadReadPtr(reinterpret_cast<const void*>(p), n); };
		const auto                  isCamera = [&](std::uintptr_t p) { return readable(p, 8) && *reinterpret_cast<const std::uintptr_t*>(p) == cameraVtable; };
		const auto                  playerCamera = RE::PlayerCamera::GetSingleton();
		const auto                  root = playerCamera ? reinterpret_cast<std::uintptr_t>(playerCamera->cameraRoot.get()) : 0;
		if (!readable(root, 0x200)) { return nullptr; }
		for (std::size_t off = 0; off < 0x200; off += 8) {
			const auto q = *reinterpret_cast<const std::uintptr_t*>(root + off);
			if (isCamera(q)) { return reinterpret_cast<RE::NiCamera*>(q); }
			if (readable(q, 64)) {
				for (std::size_t i = 0; i < 8; ++i) {
					const auto e = *reinterpret_cast<const std::uintptr_t*>(q + 8 * i);
					if (isCamera(e)) { return reinterpret_cast<RE::NiCamera*>(e); }
				}
			}
		}
		return nullptr;
	}

	// ---------------------------------------------------------------- the minigame thread
	void ReleaseHold(const char* a_why)
	{
		g_hold = false;
		g_running = false;
		REX::INFO("Track: released the jump ({})", a_why);
	}

	std::string Hex(std::uint32_t a_v)
	{
		char b[16];
		std::snprintf(b, sizeof b, "%08x", a_v);
		return b;
	}

	void SendKey(int a_vk, bool a_down)
	{
		INPUT in{};
		in.type = INPUT_KEYBOARD;
		in.ki.wScan = static_cast<WORD>(MapVirtualKeyA(a_vk, MAPVK_VK_TO_VSC));
		in.ki.dwFlags = KEYEVENTF_SCANCODE | (a_down ? 0 : KEYEVENTF_KEYUP);
		SendInput(1, &in, sizeof(in));
	}

	int RunMinigame(RE::TESObjectREFR* a_ship)   // blocking, on the caller's thread; 0 = finished or skipped, 2 = player died
	{
		int result = 0;
		WNDCLASSA wc{};
		wc.lpfnWndProc = TrackProc;
		wc.hInstance = GetModuleHandleA(nullptr);
		wc.lpszClassName = "GravJumpQTETrack";
		RegisterClassA(&wc);
		g_wnd = CreateWindowExA(WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, "GravJumpQTETrack", "", WS_POPUP, 0, 0, 800, 500, nullptr, nullptr, wc.hInstance, nullptr);
		if (!g_wnd) {
			ReleaseHold("overlay window failed");
			return 0;
		}
		Render::Init();
		RAWINPUTDEVICE rid{ 0x01, 0x02, RIDEV_INPUTSINK, g_wnd };   // mouse, receives input even while the game has the focus
		RegisterRawInputDevices(&rid, 1, sizeof(rid));
		SizeAndPlaceWindow(true);

		const auto& cfg = GetConfig();
		static std::mt19937 rng{ std::random_device{}() };
		std::uniform_real_distribution<float> ph(0.0f, 6.28f);
		const float p1 = ph(rng), p2 = ph(rng), p3 = ph(rng);
		const float cx = (g_arena.left + g_arena.right) * 0.5f, cy = (g_arena.top + g_arena.bottom) * 0.5f;
		const float ax = (g_arena.right - g_arena.left) * 0.30f, ay = (g_arena.bottom - g_arena.top) * 0.30f;
		float       rx = cx, ry = cy, progress = 0.0f, lockedFor = 0.0f;
		bool        locked = false;
		const float need = (std::max)(2.0f, cfg.trackSeconds);
		const auto  started = std::chrono::steady_clock::now();
		auto        last = started;
		bool        prevSkip = true;
		g_mouseDx = 0;
		g_mouseDy = 0;

		// speed boost: a position-only push along the camera's view direction (setpos through the console); nothing is written to the save
		bool         boost = cfg.speedBoost && a_ship;
		RE::NiPoint3 pos{}, dir{ 0, 1, 0 };
		float        travelled = 0.0f, lastLog = 0.0f;
		std::string  shipHex;
		if (boost) {
			pos = a_ship->GetPosition();
			shipHex = Hex(a_ship->GetFormID());
			if (const auto cam = FindCamera()) {
				const auto& r = cam->world.rotate;
				dir = RE::NiPoint3{ r[0][0], r[0][1], r[0][2] };   // view direction = row 0 (measured earlier in the CameraTune plugin)
				const float len = std::sqrt(dir.x * dir.x + dir.y * dir.y + dir.z * dir.z);
				if (len > 0.5f) { dir = RE::NiPoint3{ dir.x / len, dir.y / len, dir.z / len }; } else { boost = false; }
			} else {
				boost = false;
			}
		}
		REX::INFO("Track: tracking minigame started ({} s of lock, hit radius {}, boost {} at {} u/s, ship {} at {:.0f},{:.0f},{:.0f} dir {:.2f},{:.2f},{:.2f})", need, cfg.hitRadius, boost, cfg.speedUnits, shipHex, pos.x, pos.y, pos.z, dir.x, dir.y, dir.z);

		const bool cruiseKey = cfg.cruise && GameForeground();
		if (cruiseKey) { SendKey(cfg.cruiseKey, true); REX::INFO("Track: holding the cruise key ({})", cfg.cruiseKey); }
		while (g_running.load()) {
			MSG msg;
			while (PeekMessageA(&msg, nullptr, 0, 0, PM_REMOVE)) {
				TranslateMessage(&msg);
				DispatchMessageA(&msg);
			}
			const auto  now = std::chrono::steady_clock::now();
			const float dt = (std::min)(0.05f, std::chrono::duration<float>(now - last).count());
			last = now;
			const float t = std::chrono::duration<float>(now - started).count();

			if (const auto pl = RE::PlayerCharacter::GetSingleton(); !pl || pl->IsDead()) {
				ReleaseHold("player dead");
				break;
			}
			if (t > 600.0f) {
				ReleaseHold("timed out");
				break;
			}
			const bool fg = GameForeground();
			if (fg) {
				if (!IsWindowVisible(g_wnd)) { SizeAndPlaceWindow(false); }
				const bool skip = (GetAsyncKeyState(VK_BACK) & 0x8000) != 0;
				if (skip && !prevSkip) {
					ReleaseHold("skipped with Backspace");
					break;
				}
				prevSkip = skip;
			} else if (IsWindowVisible(g_wnd)) {
				ShowWindow(g_wnd, SW_HIDE);
			}

			// the target: two blended sine paths over the arena, slightly faster as the lock fills (cfg.targetSpeed scales everything)
			const float spd = cfg.targetSpeed * (1.0f + 0.4f * progress);
			const float tx = cx + ax * std::sin(0.55f * spd * t + p1) + ax * 0.25f * std::sin(1.7f * spd * t + p2);
			const float ty = cy + ay * std::sin(0.95f * spd * t + p3) + ay * 0.25f * std::sin(2.3f * spd * t + p1);

			// the reticle: stick speed + mouse deltas, with a gentle pull towards the target when it is nearDist
			float sx = 0, sy = 0;
			std::string dev = "mouse / joystick";
			ReadSticks(sx, sy, dev);
			const long mdx = g_mouseDx.exchange(0), mdy = g_mouseDy.exchange(0);
			const float reach = (std::max)(g_w, g_h) * 0.62f;   // px per second at full deflection
			rx += sx * reach * dt + static_cast<float>(mdx) * 1.2f;
			ry += sy * reach * dt + static_cast<float>(mdy) * 1.2f;
			{
				const float dd = std::hypot(tx - rx, ty - ry);
				const float nearDist = cfg.hitRadius * 2.6f;
				if (dd < nearDist && dd > 1.0f) {
					const float pull = cfg.assist * (1.0f - dd / nearDist) * 4.0f * dt;
					rx += (tx - rx) * pull;
					ry += (ty - ry) * pull;
				}
			}
			rx = (std::max)(static_cast<float>(g_arena.left), (std::min)(static_cast<float>(g_arena.right), rx));
			ry = (std::max)(static_cast<float>(g_arena.top), (std::min)(static_cast<float>(g_arena.bottom), ry));

			const bool on = std::hypot(rx - tx, ry - ty) <= cfg.hitRadius;
			if (!locked) {
				progress += (on ? dt : -cfg.drain * dt) / need;   // off target the bar drains, slower than it fills
				progress = (std::max)(0.0f, (std::min)(1.0f, progress));
				if (progress >= 1.0f) { locked = true; }
			} else {
				lockedFor += dt;
			}
			{
				std::lock_guard lk(g_viewLock);
				g_view = View{ tx, ty, rx, ry, progress, on, locked, dev };
			}
			if (IsWindowVisible(g_wnd) && g_surf.bits) {
				Render::TrackView tv;
				tv.tx = tx; tv.ty = ty; tv.rx = rx; tv.ry = ry; tv.progress = progress; tv.hitRadius = cfg.hitRadius;
				tv.onTarget = on; tv.locked = locked; tv.device = dev;
				Render::DrawTrack(g_surf, tv, t);
				Render::Present(g_wnd, g_surf, g_wx, g_wy);
			}

			if (boost) {
				const float step = cfg.speedUnits * dt;
				pos = RE::NiPoint3{ pos.x + dir.x * step, pos.y + dir.y * step, pos.z + dir.z * step };
				travelled += step;
				const RE::NiPoint3 p = pos;
				SFSE::GetTaskInterface()->AddTask([shipHex, p] {   // console commands on the game thread
					RunConsole(shipHex + ".setpos x " + std::to_string(p.x));
					RunConsole(shipHex + ".setpos y " + std::to_string(p.y));
					RunConsole(shipHex + ".setpos z " + std::to_string(p.z));
				});
				if (t - lastLog >= 1.0f) {
					lastLog = t;
					const auto now3 = a_ship->GetPosition();
					REX::INFO("Track: boost t={:.0f}s asked {:.0f} u, ship reports {:.0f},{:.0f},{:.0f}", t, travelled, now3.x, now3.y, now3.z);
				}
			}
			if (locked && lockedFor > 0.6f) {
				ReleaseHold("target locked");
				break;
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(8));
		}
		if (cruiseKey) { SendKey(cfg.cruiseKey, false); REX::INFO("Track: released the cruise key"); }
		g_hold = false;   // always let the jump through when the minigame ends, for whatever reason
		g_running = false;
		DestroyWindow(g_wnd);
		g_wnd = nullptr;
		Render::DestroySurface(g_surf);
		return result;
	}

}

QteConfig& GetConfig()
{
	static QteConfig c;
	return c;
}

void LoadConfig(const std::filesystem::path& a_path)
{
	std::ifstream f(a_path);
	std::string   line;
	auto&         c = GetConfig();
	while (std::getline(f, line)) {
		const auto eq = line.find('=');
		if (eq == std::string::npos || line[0] == ';' || line[0] == '#') { continue; }
		const auto key = line.substr(0, eq);
		float      v = 0;
		try { v = std::stof(line.substr(eq + 1)); } catch (...) { continue; }
		if (key == "Keys") { c.keys = v != 0; }
		else if (key == "Tracking") { c.tracking = v != 0; }
		else if (key == "TrackSeconds") { c.trackSeconds = v; }
		else if (key == "HitRadius") { c.hitRadius = v; }
		else if (key == "TargetSpeed") { c.targetSpeed = v; }
		else if (key == "Assist") { c.assist = v; }
		else if (key == "Drain") { c.drain = v; }
		else if (key == "InvertJoystickY") { c.invertJoystickY = v != 0; }
		else if (key == "SpeedBoost") { c.speedBoost = v != 0; }
		else if (key == "SpeedUnits") { c.speedUnits = v; }
		else if (key == "Cruise") { c.cruise = v != 0; }
		else if (key == "CruiseKey") { c.cruiseKey = static_cast<int>(v); }
		else if (key == "ArenaScale") { c.arenaScale = v; }
			else if (key == "DebugAutoplay") { c.debugAutoplay = static_cast<int>(v); }
			else if (key == "DebugDemo") { c.debugDemo = static_cast<int>(v); }
	}
	REX::INFO("Config: keys {} tracking {} trackSeconds {} hit {} targetSpeed {} assist {} invertY {} boost {} {} u/s", c.keys, c.tracking, c.trackSeconds, c.hitRadius, c.targetSpeed, c.assist, c.invertJoystickY, c.speedBoost, c.speedUnits);
}

int Track::Run()
{
	g_running = true;
	return RunMinigame(nullptr);
}

void Track::Install()
{
	// the tracking minigame now runs right after the arrow keys, BEFORE the jump starts (so the game's own jump animation never overlaps it);
	// no hook into the jump itself is needed any more
	if (const auto xi = LoadLibraryA("xinput1_4.dll")) {
		g_xinput = reinterpret_cast<XInputGetStateFn>(GetProcAddress(xi, "XInputGetState"));
	}
	REX::INFO("Track: tracking minigame runs between the keys and the jump");
}
