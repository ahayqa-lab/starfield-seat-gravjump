#include "qteui.h"

#include <algorithm>
#include <cmath>
#include <format>
#include <mutex>
#include <string>
#include <vector>

#include "hudui.h"

// Layout and colours are those of the RouteMemory reference panel (516 px wide, stage coordinates of the 1920x1080 HUD).
namespace QteUi
{
	namespace
	{
		constexpr double kPanelX = 705.0;
		constexpr double kPanelY = 374.0;

		constexpr std::uint32_t kFrame = 0x903E27;
		constexpr std::uint32_t kHeaderBack = 0x0A1218;
		constexpr std::uint32_t kClockBack = 0x43110B;
		constexpr std::uint32_t kTitle = 0xB5552F;
		constexpr std::uint32_t kClock = 0xCB6039;
		constexpr std::uint32_t kRowActive = 0x342424;
		constexpr std::uint32_t kRowDone = 0xA03B26;
		constexpr std::uint32_t kRowError = 0xB82A25;
		constexpr std::uint32_t kBarBack = 0x4C2920;
		constexpr std::uint32_t kBarFill = 0xB03E26;
		constexpr std::uint32_t kKey = 0xB03E26;
		constexpr std::uint32_t kStageText = 0xE7B382;
		constexpr std::uint32_t kOkText = 0xD65B2C;
		constexpr std::uint32_t kErrText = 0xE0402A;

		constexpr double kRowY = 99.0;
		constexpr double kRowH = 95.0;

		// The layers are heap objects that are never destroyed: releasing interface objects while the game shuts down deadlocks it.
		HudUi::Layer& Back()
		{
			static auto* layer = new HudUi::Layer;
			return *layer;
		}
		HudUi::Layer& Static()
		{
			static auto* layer = new HudUi::Layer;
			return *layer;
		}
		HudUi::Layer& Dynamic()
		{
			static auto* layer = new HudUi::Layer;
			return *layer;
		}

		bool   g_open = false;
		bool   g_needSweep = false;   // a HUD change forgot the panel without removing it
		int    g_drawnRevision = -1;
		int    g_drawnSub = -1;
		double g_shownProgress = 0.0;
		double g_lastElapsed = 0.0;
		double g_appliedAlpha = 1.0;

		std::mutex               g_soundLock;
		std::vector<const char*> g_sounds;

		HudUi::Poly Rect(double x, double y, double w, double h)
		{
			return { { x, y }, { x + w, y }, { x + w, y + h }, { x, y + h } };
		}

		// ---- arrow shapes (unit coordinates, y down, pointing up) ----
		std::vector<HudUi::Poly> ArrowShape(int a_style)
		{
			using P = HudUi::Poly;
			switch (a_style) {
			case 0:
				return { P{ { 0, -1.1 }, { 0.95, 0.7 }, { -0.95, 0.7 } } };
			case 1:
				return { P{ { 0, -1 }, { 1, -0.05 }, { 0.42, -0.05 }, { 0.42, 1 }, { -0.42, 1 }, { -0.42, -0.05 }, { -1, -0.05 } } };
			case 2:
				return { P{ { 0, -0.95 }, { 1, 0 }, { 1, 0.6 }, { 0, -0.35 }, { -1, 0.6 }, { -1, 0 } } };
			case 3:
				return { P{ { 0, -1 }, { 1, 0.85 }, { 0, 0.35 }, { -1, 0.85 } } };
			case 4:
				return { P{ { 0, -1 }, { 1, 0 }, { 0.5, 0 }, { 0.5, 0.9 }, { 0, 0.5 }, { -0.5, 0.9 }, { -0.5, 0 }, { -1, 0 } } };
			default:
				return { P{ { 0, -1 }, { 0.95, 0.05 }, { 0.5, 0.05 }, { 0.5, 0.42 }, { -0.5, 0.42 }, { -0.5, 0.05 }, { -0.95, 0.05 } },
					P{ { -0.5, 0.6 }, { 0.5, 0.6 }, { 0.5, 1 }, { -0.5, 1 } } };
			}
		}

		// One key box: a rounded square with a circle and the arrow; hollow while waiting, solid once pressed.
		void DrawKey(HudUi::Layer& a_layer, int a_style, int a_dir, double a_x, double a_y, double a_size, bool a_done)
		{
			const double cx = a_x + a_size * 0.5;
			const double cy = a_y + a_size * 0.5;
			const double corner = a_size * 0.17;
			const double radius = a_size * 0.41;
			const double t = std::max(a_size * 0.035, 1.8);
			const double scale = a_size * 0.27;

			auto shape = ArrowShape(a_style);
			double minX = 1e9, maxX = -1e9, minY = 1e9, maxY = -1e9;
			for (auto& poly : shape) {
				for (auto& p : poly) {
					double nx = p.x;
					double ny = p.y;
					switch (a_dir) {
					case 1:  // down
						ny = -p.y;
						break;
					case 2:  // left
						nx = p.y;
						ny = -p.x;
						break;
					case 3:  // right
						nx = -p.y;
						ny = p.x;
						break;
					default:
						break;
					}
					p = { nx, ny };
					minX = std::min(minX, nx);
					maxX = std::max(maxX, nx);
					minY = std::min(minY, ny);
					maxY = std::max(maxY, ny);
				}
			}
			const double ox = (minX + maxX) * 0.5;
			const double oy = (minY + maxY) * 0.5;
			for (auto& poly : shape) {
				for (auto& p : poly) {
					p = { cx + (p.x - ox) * scale, cy + (p.y - oy) * scale };
				}
			}

			if (a_done) {
				a_layer.FillRing(kKey, 1.0, HudUi::RoundedRect(a_x, a_y, a_size, a_size, corner), HudUi::Circle(cx, cy, radius));
				for (const auto& poly : shape) {
					a_layer.FillPolygon(kKey, 1.0, poly);
				}
			} else {
				a_layer.FillRing(kKey, 1.0, HudUi::RoundedRect(a_x, a_y, a_size, a_size, corner),
					HudUi::RoundedRect(a_x + t, a_y + t, a_size - 2 * t, a_size - 2 * t, corner - t));
				a_layer.FillRing(kKey, 1.0, HudUi::Circle(cx, cy, radius), HudUi::Circle(cx, cy, radius - t));
				for (const auto& poly : shape) {
					a_layer.StrokePolygon(t, kKey, 1.0, poly, true);
				}
			}
		}

		// The little number plate left of a row. State 0 waiting, 1 active, 2 done.
		void DrawBadge(HudUi::Layer& a_layer, const std::string& a_text, double a_centerY, int a_state)
		{
			const double w = 24.0, h = 18.0, x = -(w + 10.0);
			std::uint32_t fill = 0x3A1618, ink = 0x7A3A30;
			if (a_state == 1) {
				fill = 0xD2CDBF;
				ink = 0xB82A25;
			} else if (a_state == 2) {
				fill = 0x791215;
				ink = 0x1A0808;
			}
			a_layer.FillRect(fill, 1.0, x, a_centerY - h * 0.5, w, h);
			if (a_state == 1) {
				a_layer.OutlineRect(1.5, 0xB82A25, 1.0, x, a_centerY - h * 0.5, w, h);
			}
			a_layer.Text(a_text, x + w * 0.5, a_centerY, 9.0, ink, 1, 1.0);
		}

		int SubState(const Model& a_model)
		{
			return a_model.phase == Phase::Success && a_model.phaseTime >= 0.35 ? 1 : 0;
		}

		void DrawStatic(const Model& a_model, int a_sub)
		{
			auto& L = Static();
			L.Clear();

			// header: frame, glass, hazard stripes, clock plate, title
			L.FillRing(kFrame, 1.0, Rect(0, 0, 516, 86), Rect(11, 11, 494, 64));
			L.FillRect(kHeaderBack, 0.30, 11, 11, 494, 64);
			L.Stripes(9, 9, 66, 68, 31.0, 19.5, kFrame, 1.0);
			L.Stripes(441, 9, 66, 68, 31.0, 19.5, kFrame, 1.0);
			L.FillRect(kClockBack, 1.0, 277, 19, 153, 49);
			L.Text("GRAV JUMP", 97, 32, 19.5, kTitle, 0, 1.0);
			L.Text(a_model.phase == Phase::Success ? "DRIVE ENGAGED" : "SPOOLING DRIVE", 111, 59.4, 11.4, kTitle, 0, 1.0);

			if (a_model.phase == Phase::Error) {
				L.FillRect(kRowError, 1.0, 3, kRowY, 510, kRowH);
				DrawBadge(L, "01", kRowY + kRowH * 0.5, 1);
				L.Text("CALCULATION ERROR", 19, kRowY + kRowH * 0.5, 19, kStageText, 0, 1.0);
				L.Text("ERR", 524, kRowY + kRowH * 0.5, 11, kErrText, 0, 1.0);
			} else if (a_sub >= 1) {
				L.FillRect(kRowDone, 1.0, 3, kRowY, 510, 49);
				DrawBadge(L, "01", kRowY + 24.5, 2);
				L.Text("VECTOR LOCKED", 19, kRowY + 24.5, 19, kStageText, 0, 1.0);
				L.Text("OK", 524, kRowY + 24.5, 11, kOkText, 0, 1.0);
			} else {
				L.FillRect(kRowActive, 1.0, 3, kRowY, 510, kRowH);
				L.GlowRect(3, kRowY, 510, kRowH);
				DrawBadge(L, "01", kRowY + kRowH * 0.5, 1);
				const double pitch = 74.0;
				const double size = 61.0;
				const double startX = 3.0 + (510.0 - (3 * pitch + size)) * 0.5;
				for (int i = 0; i < 4; ++i) {
					DrawKey(L, a_model.styles[i], a_model.dirs[i], std::floor(startX + i * pitch), kRowY + 8, size, i < a_model.step || a_model.phase == Phase::Success);
				}
			}
		}

		void DrawDynamic(const Model& a_model, int a_sub)
		{
			auto&      L = Dynamic();
			L.Clear();
			const double t = std::max(0.0, a_model.elapsed);
			const int    seconds = std::min(99, static_cast<int>(t));
			const int    hundredths = std::min(99, static_cast<int>((t - std::floor(t)) * 100.0));
			L.SegmentText(std::format("{:02}:{:02}", seconds, hundredths), 353, 26, 24, 34, kClock, 0.14);
			if (a_model.phase != Phase::Error && a_sub < 1) {
				L.FillRect(kBarBack, 1.0, 13, kRowY + 80, 490, 9);
				L.FillRect(kBarFill, 1.0, 13, kRowY + 80, 490.0 * std::clamp(g_shownProgress, 0.0, 1.0), 9);
			}
		}

		void FlushSounds()
		{
			std::vector<const char*> sounds;
			{
				std::scoped_lock lock{ g_soundLock };
				sounds.swap(g_sounds);
			}
			for (const auto sound : sounds) {
				HudUi::PlaySoundNow(sound);
			}
		}
	}

	void PostSound(const char* a_soundId)
	{
		std::scoped_lock lock{ g_soundLock };
		g_sounds.push_back(a_soundId);
	}

	bool IsOpen()
	{
		return g_open;
	}

	bool Open(const Model& a_model)
	{
		struct FrameEnd  // nothing from the HUD is kept between frames
		{
			~FrameEnd() { HudUi::EndFrame(); }
		} frameEnd;
		if (g_open) {
			Close();
		}
		if (!HudUi::Attach()) {
			return false;
		}
		if (!Back().Create("SLP_UI_QteBack") || !Static().Create("SLP_UI_QteStatic") || !Dynamic().Create("SLP_UI_QteDynamic")) {
			Back().Destroy();
			Static().Destroy();
			Dynamic().Destroy();
			return false;
		}
		HudUi::HideHudChildren();
		for (auto* layer : { &Back(), &Static(), &Dynamic() }) {
			layer->SetPosition(kPanelX, kPanelY);
		}
		Back().FillRect(kHeaderBack, 0.55, -16, -16, 548, 226);
		Back().SetBlur(10.0, 2);
		g_open = true;
		g_drawnRevision = -1;
		g_drawnSub = -1;
		g_shownProgress = 0.0;
		g_lastElapsed = a_model.elapsed;
		g_appliedAlpha = 1.0;
		PostSound("UICockpitHUDABootSequenceBShort");
		Update(a_model);
		return true;
	}

	void Update(const Model& a_model)
	{
		struct FrameEnd  // nothing from the HUD is kept between frames
		{
			~FrameEnd() { HudUi::EndFrame(); }
		} frameEnd;
		if (!g_open) {
			return;
		}
		if (!HudUi::Attached() || !Static().Valid()) {  // the HUD went away (loading screen, menu change)
			Close();
			return;
		}
		FlushSounds();

		const int sub = SubState(a_model);
		const double dt = std::max(0.0, a_model.elapsed - g_lastElapsed);
		g_lastElapsed = a_model.elapsed;
		const double target = a_model.phase == Phase::Success ? 1.0 : a_model.step / 4.0;
		g_shownProgress += (target - g_shownProgress) * std::min(1.0, dt * 12.0);

		if (a_model.revision != g_drawnRevision || sub != g_drawnSub) {
			DrawStatic(a_model, sub);
			g_drawnRevision = a_model.revision;
			g_drawnSub = sub;
		}
		DrawDynamic(a_model, sub);

		double alpha = 1.0;
		if (a_model.phase == Phase::Success && a_model.phaseTime > 0.8) {
			alpha = std::max(0.0, 1.0 - (a_model.phaseTime - 0.8) / 0.3);
		}
		if (std::fabs(alpha - g_appliedAlpha) > 0.01) {
			for (auto* layer : { &Back(), &Static(), &Dynamic() }) {
				layer->SetAlpha(alpha);
			}
			g_appliedAlpha = alpha;
		}
	}

	void Forget()
	{
		Back().Forget();
		Static().Forget();
		Dynamic().Forget();
		if (g_open) {
			g_needSweep = true;
		}
		g_open = false;
	}

	void Sweep()
	{
		struct FrameEnd
		{
			~FrameEnd() { HudUi::EndFrame(); }
		} frameEnd;
		if (!g_needSweep) {
			return;
		}
		g_needSweep = false;
		int removed = 0;
		for (const char* name : { "SLP_UI_QteBack", "SLP_UI_QteStatic", "SLP_UI_QteDynamic" }) {
			removed += HudUi::SweepNamed(name);
		}
		if (removed) {
			REX::INFO("QTE: removed {} leftover panel element(s) after a HUD change", removed);
		}
	}

	void Close()
	{
		struct FrameEnd  // nothing from the HUD is kept between frames
		{
			~FrameEnd() { HudUi::EndFrame(); }
		} frameEnd;
		Back().Destroy();
		Static().Destroy();
		Dynamic().Destroy();
		HudUi::RestoreHudChildren();
		g_open = false;
	}
}
