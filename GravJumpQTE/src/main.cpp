// GravJumpQTE: every grav jump needs a 4-key quick-time sequence before it starts.
//
// How: after the pilot's cockpit action the game calls an action handler (vtable 4CC51B8, slot 1, RVA 1AE89F0 in 1.16.244) which starts the jump
// (ship grav jump start 210EA50) and clears the "route in progress" flag. This plugin hooks that slot: instead of running it right away it opens
// the minigame; when the 4 keys were pressed in order the ORIGINAL handler is called (on the game thread) and the jump goes on as normal.
// A wrong key flashes "CALCULATION ERROR" and restarts with a new random sequence. Backspace skips the minigame (the jump starts at once).
// Death aborts it. (Esc is NOT used: it is the game's pause key.)
// Keys: W up, S down, A left, D right.
// Display: a panel drawn into the ship HUD in the look of the RouteMemory reference mod, with the game's own cockpit sounds (qteui.cpp).
#include <array>
#include <atomic>
#include <chrono>
#include <mutex>
#include <random>
#include <thread>
#include <windows.h>

#include "guard.h"
#include "hudui.h"
#include "qteui.h"
#include "track.h"

namespace
{
	constexpr std::size_t kHandlerVtable = 0x4CC51B8;   // RVA of the handler object's vtable
	constexpr std::size_t kHandlerRva = 0x1AE89F0;      // slot 1: std::uint64_t (void* self, void* actor)
	constexpr std::size_t kRouteFlagRva = 0x5E6D6D4;    // ONE byte: 1 while a route jump is being initiated (the handler clears it at its end)

	using HandlerFn = std::uint64_t (*)(void*, void*);
	using Clock = std::chrono::steady_clock;
	HandlerFn g_original = nullptr;

	std::atomic<bool> g_active{ false };    // minigame running
	std::atomic<bool> g_release{ false };   // the next handler call goes straight to the original
	void*             g_self = nullptr;
	void*             g_actor = nullptr;

	std::mutex        g_lock;
	QteUi::Model      g_model;              // guarded by g_lock; snapshots go to the UI thread

	// The HUD's scripts only run safely on the game's UI thread (the game advances its menus there while its own update runs on other threads;
	// a script call from any other thread corrupts the movie). So the minigame thread and the game thread never touch the panel: they leave
	// requests and a model snapshot here, and the UI thread (HudUi::InstallUiThreadHook, once per frame) opens, draws and closes the panel.
	std::mutex                g_uiShare;                  // guards the three values below; nothing else is done while it is held
	QteUi::Model              g_uiModel;
	bool                      g_uiOpenRequested = false;
	bool                      g_uiCloseRequested = false;
	std::atomic<bool>         g_closeDone{ false };       // the UI thread has closed the panel
	std::atomic<bool>         g_forgetRequested{ false }; // a HUD change: drop the panel without touching the HUD
	std::atomic<std::int64_t> g_sweepAt{ 0 };             // steady-clock ticks: after this, take out leftovers of ours by name
	std::atomic<bool>         g_hudUp{ false };           // (testing only) the ship HUD is attached
	std::atomic<bool>         g_uiHookOk{ false };

	void NewSequence()   // g_lock held by the caller
	{
		static std::mt19937 rng{ std::random_device{}() };
		for (auto& dir : g_model.dirs) {
			dir = static_cast<int>(rng() % 4);
		}
		for (auto& style : g_model.styles) {
			style = static_cast<int>(rng() % 6);
		}
		g_model.step = 0;
		g_model.phase = QteUi::Phase::Playing;
		++g_model.revision;
	}

	bool GameForeground()
	{
		DWORD pid = 0;
		GetWindowThreadProcessId(GetForegroundWindow(), &pid);
		return pid == GetCurrentProcessId();
	}

	std::atomic<bool> g_demo{ false };   // testing only (DebugDemo): the panel runs without any jump behind it

	// ---- the UI thread ----
	void RequestClose()
	{
		g_closeDone = false;
		std::scoped_lock lock{ g_uiShare };
		g_uiCloseRequested = true;
	}

	// Once per frame, on the UI thread (called by the hook in hudui, inside a fault guard of its own).
	void QteUiFrame()
	{
		if (g_forgetRequested.exchange(false)) {
			QteUi::Forget();   // no call into the interface: the HUD is closing or just being built
			HudUi::Detach();
		}
		if (const auto at = g_sweepAt.load(); at != 0 && Clock::now().time_since_epoch().count() >= at) {   // once the new HUD has settled
			g_sweepAt = 0;
			Guarded("panel sweep", [] { QteUi::Sweep(); });
		}
		if (GetConfig().debugDemo) {
			static Clock::time_point lastCheck{};
			if (Clock::now() - lastCheck > std::chrono::milliseconds(500)) {
				lastCheck = Clock::now();
				g_hudUp = HudUi::Attach() && std::string_view(HudUi::AttachedName()) == "SpaceshipHudMenu";
			}
		}

		QteUi::Model model;
		bool         open = false;
		bool         close = false;
		{
			std::scoped_lock lock{ g_uiShare };
			model = g_uiModel;
			open = std::exchange(g_uiOpenRequested, false);
			close = std::exchange(g_uiCloseRequested, false);
		}
		if (open) {
			bool shown = false;
			if (!Guarded("panel open", [&] { shown = QteUi::Open(model); })) {
				QteUi::Forget();
			}
			REX::INFO("QTE: panel {}", shown ? "shown" : "NOT shown: no HUD");
		}
		if (close) {
			if (!Guarded("panel close", [] { QteUi::Close(); })) {   // the HUD is back before the jump starts
				QteUi::Forget();
			}
			g_closeDone = true;
			return;
		}
		static Clock::time_point lastDraw{};
		if (QteUi::IsOpen() && Clock::now() - lastDraw > std::chrono::milliseconds(25)) {
			lastDraw = Clock::now();
			if (!Guarded("panel update", [&] { QteUi::Update(model); })) {
				QteUi::Forget();   // a fault in the panel: drop it, the minigame itself goes on
			}
		}
	}

	// ---- the game side ----
	void CallOriginalOnGameThread()
	{
		RequestClose();
		std::thread([] {
			for (int i = 0; i < 100 && !g_closeDone.load(); ++i) {   // wait (at most a second) for the UI thread to take the panel out
				std::this_thread::sleep_for(std::chrono::milliseconds(10));
			}
			SFSE::GetTaskInterface()->AddTask([] {
				if (g_demo.exchange(false)) {
					g_active = false;
					REX::INFO("QTE: demo finished");
					return;
				}
				g_release = true;
				if (g_original) { g_original(g_self, g_actor); }
				g_release = false;
				g_active = false;
				REX::INFO("QTE: sequence finished, jump handler released");
			});
		}).detach();
	}

	void AbortOnGameThread(const char* a_why)
	{
		RequestClose();
		SFSE::GetTaskInterface()->AddTask([a_why] {
			*reinterpret_cast<std::uint8_t*>(REL::Offset(kRouteFlagRva).address()) = 0;    // same thing the handler does at its end (ONE byte: the bytes after it are other flags)
			g_active = false;
			REX::INFO("QTE: aborted ({}), route flag cleared, jump not started", a_why);
		});
	}

	// Hands a snapshot of the model to the UI thread, which draws it.
	void PostModel()
	{
		QteUi::Model snapshot;
		{
			std::lock_guard lk(g_lock);
			snapshot = g_model;
		}
		std::scoped_lock lock{ g_uiShare };
		g_uiModel = snapshot;
	}

	void MinigameThread()
	{
		const int  vks[4] = { 'W', 'S', 'A', 'D' };   // up, down, left, right: the same ids as the arrows in the model
		bool       prev[4] = { true, true, true, true };   // ignore keys that are already held when the minigame opens
		bool       prevSkip = true;
		const auto started = Clock::now();
		auto       phaseStart = Clock::now();
		bool       readySoundPlayed = false;
		auto       lastPhase = QteUi::Phase::Playing;

		while (g_active) {
			if (const auto pl = RE::PlayerCharacter::GetSingleton(); !pl || pl->IsDead()) {   // died (or no player): drop the minigame, never touch the jump
				AbortOnGameThread("player dead");
				return;
			}
			const auto now = Clock::now();
			if (now - started > std::chrono::minutes(10)) {      // forgotten minigame: let the jump through
				REX::INFO("QTE: timed out after 10 minutes, releasing the jump");
				CallOriginalOnGameThread();
				return;
			}

			bool finished = false;
			{
				std::lock_guard lk(g_lock);
				g_model.elapsed = std::chrono::duration<double>(now - started).count();
				if (g_model.phase != lastPhase) {
					lastPhase = g_model.phase;
					phaseStart = now;
					readySoundPlayed = false;
				}
				g_model.phaseTime = std::chrono::duration<double>(now - phaseStart).count();

				if (g_model.phase == QteUi::Phase::Error && g_model.phaseTime > 1.0) {
					NewSequence();      // the failed row is replaced by a new random one
					lastPhase = g_model.phase;
					phaseStart = now;
				} else if (g_model.phase == QteUi::Phase::Success) {
					if (g_model.phaseTime > 0.8 && !readySoundPlayed) {
						readySoundPlayed = true;
						QteUi::PostSound("UICockpitHUDAGravJumpSequenceYReady");
					}
					finished = g_model.phaseTime > 1.15;
				}
			}
			if (finished) {
				CallOriginalOnGameThread();
				return;
			}

			if (const auto autoplay = GetConfig().debugAutoplay) {   // testing only: plays the minigame by itself, one key per second
				static auto lastAuto = Clock::now();
				if (now - lastAuto > std::chrono::milliseconds(1100) && now - started > std::chrono::milliseconds(1500)) {
					lastAuto = now;
					static bool wrongDone = false;
					std::lock_guard lk(g_lock);
					if (g_model.phase == QteUi::Phase::Playing) {
						const bool wrong = autoplay == 2 && !wrongDone && g_model.step == 2;
						if (wrong) {
							wrongDone = true;
							g_model.phase = QteUi::Phase::Error;
							++g_model.revision;
							QteUi::PostSound("UICockpitHUDWeaponChargeDepleted");
						} else {
							++g_model.step;
							++g_model.revision;
							if (g_model.step >= 4) {
								g_model.phase = QteUi::Phase::Success;
								QteUi::PostSound("UICockpitHUDAGravJumpSequenceBLoad");
							} else {
								QteUi::PostSound("UICockpitHUDAGravJumpSequenceXSecond");
							}
						}
					}
				}
			}
			if (GameForeground()) {
				const bool skip = (GetAsyncKeyState(VK_BACK) & 0x8000) != 0;
				if (skip && !prevSkip) {
					REX::INFO("QTE: skipped by the player (Backspace)");
					CallOriginalOnGameThread();
					return;
				}
				prevSkip = skip;
				for (int i = 0; i < 4; ++i) {
					const bool down = (GetAsyncKeyState(vks[i]) & 0x8000) != 0;
					if (down && !prev[i]) {
						std::lock_guard lk(g_lock);
						if (g_model.phase == QteUi::Phase::Playing) {
							if (g_model.dirs[g_model.step] == i) {
								++g_model.step;
								++g_model.revision;
								if (g_model.step >= 4) {
									g_model.phase = QteUi::Phase::Success;
									QteUi::PostSound("UICockpitHUDAGravJumpSequenceBLoad");
								} else {
									QteUi::PostSound("UICockpitHUDAGravJumpSequenceXSecond");
								}
							} else {
								g_model.phase = QteUi::Phase::Error;   // a wrong key restarts with a new random sequence
								++g_model.revision;
								QteUi::PostSound("UICockpitHUDWeaponChargeDepleted");
							}
						}
					}
					prev[i] = down;
				}
			}
			PostModel();
			std::this_thread::sleep_for(std::chrono::milliseconds(30));
		}
	}

	// Asks the UI thread to open the panel, and starts the input thread (game thread).
	void StartMinigame()
	{
		QteUi::Model first;
		{
			std::lock_guard lk(g_lock);
			g_model = {};
			NewSequence();
			first = g_model;
		}
		{
			std::scoped_lock lock{ g_uiShare };
			g_uiModel = first;
			g_uiOpenRequested = true;
			g_uiCloseRequested = false;
		}
		g_closeDone = false;
		REX::INFO("QTE: minigame started");
		std::thread(MinigameThread).detach();
	}

	// Testing only (GravJumpQTE.ini DebugDemo=1): once the ship HUD has been up for a few seconds, runs the panel once with no jump behind it.
	void StartDemoWhenReady()
	{
		std::thread([] {
			int stable = 0;
			for (int i = 0; i < 1200 && stable < 8; ++i) {
				std::this_thread::sleep_for(std::chrono::milliseconds(500));
				stable = g_hudUp.load() ? stable + 1 : 0;   // (set by the UI thread each half second)
			}
			if (stable >= 8) {
				SFSE::GetTaskInterface()->AddTask([] {
					if (!g_active.exchange(true)) {
						g_demo = true;
						StartMinigame();
					}
				});
			}
		}).detach();
	}

	std::uint64_t HandlerHook(void* a_self, void* a_actor)
	{
		REX::INFO("QTE: handler called (release {}, active {}, original {})", g_release.load(), g_active.load(), g_original != nullptr);
		if (g_release.load() || !g_original || !GetConfig().keys || !g_uiHookOk.load()) {   // (no UI thread hook: no panel, so no minigame: vanilla)
			return g_original ? g_original(a_self, a_actor) : 1;
		}
		const auto player = RE::PlayerCharacter::GetSingleton();
		if (!player || a_actor != static_cast<void*>(player) || g_active.exchange(true)) {
			return g_original(a_self, a_actor);   // not the player's jump (or one is already waiting): vanilla
		}
		g_self = a_self;
		g_actor = a_actor;
		StartMinigame();   // this hook runs on the game thread
		return 1;
	}

	void InstallHook()
	{
		const auto vtable = reinterpret_cast<std::uintptr_t*>(REL::Offset(kHandlerVtable).address());
		if (vtable[1] != REL::Offset(kHandlerRva).address()) {
			REX::WARN("GravJumpQTE: handler vtable slot 1 is not where expected ({:X}); minigame disabled", vtable[1]);
			return;
		}
		g_original = reinterpret_cast<HandlerFn>(vtable[1]);
		const auto hook = reinterpret_cast<std::uintptr_t>(&HandlerHook);
		if (!REL::WriteSafe(&vtable[1], &hook, sizeof(hook))) {
			REX::WARN("GravJumpQTE: could not write the vtable slot");
			g_original = nullptr;
			return;
		}
		REX::INFO("GravJumpQTE: hooked the grav jump initiate handler");
	}

	// Never hold interface objects across a loading screen.
	class LoadingWatcher final : public RE::BSTEventSink<RE::MenuOpenCloseEvent>
	{
	public:
		RE::BSEventNotifyControl ProcessEvent(const RE::MenuOpenCloseEvent& a_event, RE::BSTEventSource<RE::MenuOpenCloseEvent>*) override
		{
			// Never hold interface objects across a loading screen or a HUD change (standing up from the pilot seat swaps the HUD).
			if ((a_event.opening && a_event.menuName == "LoadingMenu") || a_event.menuName == "SpaceshipHudMenu" || a_event.menuName == "HUDMenu") {
				REX::INFO("HUD/loading change: {} {} -> panel forgotten", a_event.menuName.c_str(), a_event.opening ? "opened" : "closed");
				g_forgetRequested = true;   // the UI thread drops the panel (no call into the interface here: it is closing or just being built) ...
				g_sweepAt = (Clock::now() + std::chrono::milliseconds(2500)).time_since_epoch().count();   // ... and, once the new HUD has settled, takes out anything of ours that stayed on screen
			}
			return RE::BSEventNotifyControl::kContinue;
		}
	};
	LoadingWatcher g_loadingWatcher;

	void OnMessage(SFSE::MessagingInterface::Message* a_message)
	{
		if (a_message->type == SFSE::MessagingInterface::kPostDataLoad) {
			LoadConfig(std::filesystem::path("Data") / "SFSE" / "Plugins" / "GravJumpQTE.ini");
			g_uiHookOk = HudUi::InstallUiThreadHook(QteUiFrame);   // the panel is only ever touched on the UI thread
			InstallHook();
			Track::Install();
			RE::UI::GetSingleton()->RegisterSink<RE::MenuOpenCloseEvent>(&g_loadingWatcher);
			if (GetConfig().debugDemo) {
				StartDemoWhenReady();
			}
		}
	}
}

SFSE_PLUGIN_LOAD(const SFSE::LoadInterface* a_sfse)
{
	SFSE::Init(a_sfse, { .trampoline = true, .trampolineSize = 256 });
	const auto gameVersion = REX::FModule::GetExecutingModule().GetFileVersion();
	if (gameVersion != REL::Version{ 1, 16, 244, 0 }) {
		REX::WARN("GravJumpQTE: game version {} is not supported (needs 1.16.244.0); staying off", gameVersion.string());
		return true;
	}
	SFSE::GetMessagingInterface()->RegisterListener(OnMessage);
	REX::INFO("GravJumpQTE loaded");
	return true;
}
