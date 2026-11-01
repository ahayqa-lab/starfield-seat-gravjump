#include "prompt.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <format>

#include "hudui.h"

namespace Prompt
{
	namespace
	{
		constexpr std::uint32_t kOrange = 0xFF7A1A;  // the ship HUD's orange (matches the game's own prompts)
		constexpr std::uint32_t kAlert = 0xFF3A2A;   // warning red
		constexpr double        kCap = 34.0;         // key cap size
		constexpr double        kRowPitch = 50.0;    // one prompt slot below the vanilla bar

		// Never destroyed at process exit (releasing interface objects while the game shuts down deadlocks it): heap, leaked.
		HudUi::Layer& Layer()
		{
			static auto* layer = new HudUi::Layer;
			return *layer;
		}
		State        g_drawn;
		bool         g_visible = false;
		double       g_drawnHold = -1.0;

		// the game's own button
		bool         g_native = false;       // the button exists and is the one in use
		std::string  g_nativeKey;
		std::string  g_nativeLabel;
		bool         g_nativeBlocked = false;
		bool         g_holding = false;
		std::atomic_bool g_refused{ false };  // set from the game thread, taken on the UI thread
		bool         g_needSweep = false;    // a HUD change forgot our element without removing it
		std::chrono::steady_clock::time_point g_failedAt{};

		// Measurements of the game's prompt and ours go to the log (a few times per session, once things have settled), so the layout can be
		// compared with the game's own without anyone having to look at a screenshot.
		std::chrono::steady_clock::time_point g_layoutSince{};  // when the current look appeared
		std::string                           g_layoutKey;
		bool                                  g_layoutLogged = false;
		int                                   g_layoutLogs = 0;

		void LogLayoutWhenSettled(const std::string& a_key)
		{
			const auto now = std::chrono::steady_clock::now();
			if (a_key != g_layoutKey) {
				g_layoutKey = a_key;
				g_layoutSince = now;
				g_layoutLogged = false;
			}
			if (!g_layoutLogged && g_layoutLogs < 8 && now - g_layoutSince > std::chrono::milliseconds(1500)) {
				g_layoutLogged = true;
				++g_layoutLogs;
				HudUi::LogPromptLayout(a_key.c_str());
			}
		}

		bool SameLook(const State& a, const State& b)
		{
			return a.key == b.key && a.target == b.target && a.mission == b.mission && a.reach == b.reach && a.total == b.total && a.problem == b.problem &&
			       std::fabs(a.hold - b.hold) < 0.01f;
		}

		void Draw(const State& a_state)
		{
			Layer().Clear();
			const double        cy = kCap * 0.5;
			const bool          blocked = !a_state.problem.empty();
			const std::uint32_t ink = blocked ? kAlert : kOrange;  // red while the jump can't start, so a refusal is never silent
			// key cap: rounded square, filled from the bottom while the key is held
			const auto cap = HudUi::RoundedRect(0, 0, kCap, kCap, 6);
			if (a_state.hold > 0.0f) {
				const double fill = (kCap - 4) * a_state.hold;
				Layer().FillRect(ink, 0.55, 2, kCap - 2 - fill, kCap - 4, fill);
			} else {
				Layer().FillRect(ink, 0.10, 2, 2, kCap - 4, kCap - 4);
			}
			Layer().StrokePolygon(1.8, ink, blocked ? 0.8 : 0.95, cap, true);
			Layer().Text(a_state.key, kCap * 0.5, cy + 0.5, 16, ink, 1, 1.0);
			// label on the left of the key, like the game's prompts
			Layer().Text("GRAV JUMP", -12, cy - 5.0, 13, ink, 2, a_state.hold > 0.0f ? 1.0 : 0.9);
			if (blocked) {
				Layer().Text(a_state.problem, -12, cy + 12, 8, kAlert, 2, 1.0);
			} else if (!a_state.target.empty()) {
				Layer().Text((a_state.mission ? "MISSION  " : "") + a_state.target, -12, cy + 12, 8, kOrange, 2, 0.65);
			}
		}
	}

	void Forget()
	{
		Layer().Forget();
		g_visible = false;
		g_drawn = {};
		g_drawnHold = -1.0;
		g_native = false;
		g_holding = false;
		g_layoutKey.clear();
		g_needSweep = true;  // our element may still be in a HUD that stays on screen: it is removed by name once the HUD is ready
	}

	void NotifyRefused()
	{
		g_refused = true;
	}

	void Reset()
	{
		Layer().Destroy();
		HudUi::EndFrame();
		g_visible = false;
		g_drawn = {};
		g_drawnHold = -1.0;
	}

	void Update(const State& a_state)
	{
		struct FrameEnd  // nothing from the HUD is kept between frames
		{
			~FrameEnd() { HudUi::EndFrame(); }
		} frameEnd;

		if (g_needSweep) {
			g_needSweep = false;
			if (const int removed = HudUi::SweepNamed("SLP_UI_Prompt")) {
				REX::INFO("Prompt: removed {} leftover element(s) after a HUD change", removed);
			}
		}
		if (!a_state.show || !HudUi::Attach()) {
			if (g_visible && HudUi::Attached()) {
				if (g_native) {
					HudUi::PromptButtonShow(false);
				} else if (Layer().Valid()) {
					Layer().SetVisible(false);
				}
			}
			g_visible = false;
			g_holding = false;
			return;
		}

		const bool  blocked = !a_state.problem.empty();
		std::string label = "GRAV JUMP";
		if (blocked) {
			label = a_state.problem;
		} else {
			if (!a_state.target.empty()) {
				label += "  " + a_state.target;
			}
			if (a_state.total > 1 && a_state.reach > 0 && a_state.reach < a_state.total) {
				label += std::format("  ({}/{})", a_state.reach, a_state.total);  // the fuel stops the jump short of the target
			}
		}

		// the game's own button class
		bool created = false;
		if (HudUi::PromptButtonEnsure(a_state.mission, &created)) {  // the mission's prompt follows the focused marker; the course's stays where the game's prompts rest
			if (created) {
				g_native = false;  // a new button (the game removed ours): its texts, frame and visibility are set again below
				g_holding = false;
				static int s_made = 0;
				if (++s_made <= 30) {
					REX::INFO("Prompt: button created (#{})", s_made);  // more than one per HUD means the game removes it at times
				}
			}
			if (Layer().Valid()) {
				Layer().Destroy();  // the drawn fallback is not needed
			}
			if (!g_native || g_nativeKey != a_state.key || g_nativeLabel != label || g_nativeBlocked != blocked) {
				HudUi::PromptButtonTexts(a_state.key, label, blocked);
				g_nativeKey = a_state.key;
				g_nativeLabel = label;
				g_nativeBlocked = blocked;
			}
			if (!g_visible || !g_native) {
				HudUi::PromptButtonReset();
				HudUi::PromptButtonShow(true);
			}
			const bool holding = a_state.hold > 0.02f;
			if (holding != g_holding) {
				HudUi::PromptButtonHold(holding);  // the key's own hold ring
				g_holding = holding;
			}
			if (g_refused.exchange(false)) {
				HudUi::PromptButtonPlay("ClickFailed");
				g_failedAt = std::chrono::steady_clock::now();
			} else if (g_failedAt.time_since_epoch().count() != 0 && std::chrono::steady_clock::now() - g_failedAt > std::chrono::milliseconds(700)) {
				g_failedAt = {};
				HudUi::PromptButtonReset();
			}
			g_native = true;
			g_visible = true;
			LogLayoutWhenSettled(std::format("{}{}", a_state.mission ? "mission target" : "plotted course", blocked ? ", blocked" : ""));
			return;
		}

		// fallback: a drawn copy
		g_native = false;
		if (!Layer().Valid() && !Layer().Create("SLP_UI_Prompt")) {
			return;
		}
		Layer().SetPosition(a_state.barX, a_state.barY + kRowPitch);
		if (!g_visible || !SameLook(a_state, g_drawn)) {
			Draw(a_state);
			g_drawn = a_state;
		}
		if (!g_visible) {
			Layer().SetVisible(true);
			g_visible = true;
		}
	}
}
