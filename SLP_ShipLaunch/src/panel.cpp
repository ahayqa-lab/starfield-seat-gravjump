#include "panel.h"

#include <algorithm>
#include <cmath>
#include <format>

#include "hudui.h"

namespace Panel
{
	namespace
	{
		constexpr std::uint32_t kOrange = 0xFF7A1A;
		constexpr std::uint32_t kAlert = 0xFF3A2A;
		constexpr double        kX = 90.0;       // stage coordinates
		constexpr double        kY = 620.0;
		constexpr double        kWidth = 330.0;
		constexpr double        kRow = 24.0;
		constexpr int           kShown = 9;       // rows visible at once

		HudUi::Layer& Layer()
		{
			static auto* layer = new HudUi::Layer;  // never destroyed at exit (see prompt.cpp)
			return *layer;
		}
		HudUi::Layer& Beam()
		{
			static auto* layer = new HudUi::Layer;
			return *layer;
		}
		State g_drawn;
		bool  g_visible = false;
		bool  g_beamVisible = false;

		double PanelHeight(const State& a_state)
		{
			const int count = static_cast<int>(a_state.rows.size());
			const int first = std::clamp(a_state.selected - kShown / 2, 0, std::max(0, count - kShown));
			const int last = std::min(count, first + kShown);
			return 56.0 + kRow * (last - first) + 44.0;
		}

		// convex hull (monotone chain) of a few points
		HudUi::Poly Hull(HudUi::Poly a_points)
		{
			std::sort(a_points.begin(), a_points.end(), [](const HudUi::Point& a, const HudUi::Point& b) { return a.x < b.x || (a.x == b.x && a.y < b.y); });
			const auto cross = [](const HudUi::Point& o, const HudUi::Point& a, const HudUi::Point& b) { return (a.x - o.x) * (b.y - o.y) - (a.y - o.y) * (b.x - o.x); };
			HudUi::Poly hull(a_points.size() * 2);
			std::size_t k = 0;
			for (std::size_t i = 0; i < a_points.size(); ++i) {
				while (k >= 2 && cross(hull[k - 2], hull[k - 1], a_points[i]) <= 0) {
					--k;
				}
				hull[k++] = a_points[i];
			}
			for (std::size_t i = a_points.size() - 1, t = k + 1; i > 0; --i) {
				while (k >= t && cross(hull[k - 2], hull[k - 1], a_points[i - 1]) <= 0) {
					--k;
				}
				hull[k++] = a_points[i - 1];
			}
			hull.resize(k - 1);
			return hull;
		}

		// The projection: a translucent wedge from the source point to the panel, edges drawn a little stronger.
		void DrawBeam(const State& a_state)
		{
			Beam().Clear();
			const double      h = PanelHeight(a_state);
			const HudUi::Point apex{ a_state.beamX, a_state.beamY };
			const auto hull = Hull({ { kX, kY }, { kX + kWidth, kY }, { kX + kWidth, kY + h }, { kX, kY + h }, apex });
			Beam().FillPolygon(kOrange, 0.14, hull);
			for (std::size_t i = 0; i < hull.size(); ++i) {
				if (hull[i].x == apex.x && hull[i].y == apex.y) {
					const auto& before = hull[(i + hull.size() - 1) % hull.size()];
					const auto& after = hull[(i + 1) % hull.size()];
					Beam().StrokePolygon(1.2, kOrange, 0.5, { apex, before }, false);
					Beam().StrokePolygon(1.2, kOrange, 0.5, { apex, after }, false);
				}
			}
			if (a_state.marker) {
				Beam().StrokePolygon(1.6, kOrange, 0.95, { { apex.x - 12, apex.y }, { apex.x + 12, apex.y } }, false);
				Beam().StrokePolygon(1.6, kOrange, 0.95, { { apex.x, apex.y - 12 }, { apex.x, apex.y + 12 } }, false);
				Beam().StrokePolygon(1.6, kOrange, 0.95, HudUi::Circle(apex.x, apex.y, 6), true);
			}
		}

		bool Same(const State& a, const State& b)
		{
			if (a.open != b.open || a.selected != b.selected || a.note != b.note || std::fabs(a.hold - b.hold) > 0.01f || a.rows.size() != b.rows.size()) {
				return false;
			}
			for (std::size_t i = 0; i < a.rows.size(); ++i) {
				if (a.rows[i].name != b.rows[i].name || a.rows[i].status != b.rows[i].status || std::fabs(a.rows[i].distance - b.rows[i].distance) > 0.05f) {
					return false;
				}
			}
			return true;
		}

		void Draw(const State& a_state)
		{
			Layer().Clear();
			const int count = static_cast<int>(a_state.rows.size());
			const int first = std::clamp(a_state.selected - kShown / 2, 0, std::max(0, count - kShown));
			const int last = std::min(count, first + kShown);
			const double height = 56.0 + kRow * (last - first) + 44.0;
			Layer().FillRect(0x000000, 0.45, 0, 0, kWidth, height);
			Layer().OutlineRect(1.5, kOrange, 0.9, 0, 0, kWidth, height);
			Layer().Text("NEARBY SYSTEMS", 16, 20, 11, kOrange, 0, 1.0);
			Layer().Text(std::format("{} IN RANGE", count), kWidth - 16, 20, 8, kOrange, 2, 0.7);
			for (int i = first; i < last; ++i) {
				const auto&  row = a_state.rows[i];
				const double y = 48.0 + kRow * (i - first);
				const auto   ink = row.status == 0 ? kOrange : kAlert;
				if (i == a_state.selected) {
					Layer().FillRect(kOrange, 0.22, 8, y - 2, kWidth - 16, kRow - 2);
					Layer().OutlineRect(1.2, kOrange, 0.95, 8, y - 2, kWidth - 16, kRow - 2);
				}
				Layer().Text(row.name, 18, y + 9, 9, ink, 0, i == a_state.selected ? 1.0 : 0.75);
				Layer().Text(std::format("{:.1f} LY", row.distance), kWidth - 18, y + 9, 8, ink, 2, 0.8);
			}
			if (first > 0) {
				Layer().Text("^", kWidth * 0.5, 40, 8, kOrange, 1, 0.6);
			}
			if (last < count) {
				Layer().Text("v", kWidth * 0.5, 50.0 + kRow * (last - first), 8, kOrange, 1, 0.6);
			}
			const bool blocked = a_state.note.starts_with("NOT");
			const auto ink = blocked ? kAlert : kOrange;
			Layer().Text(a_state.note, 16, height - 28, 9, ink, 0, 0.95);
			// the hold bar: fills while the key is held
			Layer().OutlineRect(1.2, ink, 0.8, 16, height - 16, kWidth - 32, 8);
			if (a_state.hold > 0.0f) {
				Layer().FillRect(ink, 0.8, 17, height - 15, (kWidth - 34) * std::min(1.0f, a_state.hold), 6);
			}
		}
	}

	void Forget()
	{
		Beam().Forget();
		g_beamVisible = false;
		Layer().Forget();
		g_visible = false;
		g_drawn = {};
	}

	void Update(const State& a_state)
	{
		struct FrameEnd
		{
			~FrameEnd() { HudUi::EndFrame(); }
		} frameEnd;

		if (!a_state.open || a_state.rows.empty() || !HudUi::Attach()) {
			if (HudUi::Attached()) {
				if (g_visible && Layer().Valid()) {
					Layer().SetVisible(false);
				}
				if (g_beamVisible && Beam().Valid()) {
					Beam().SetVisible(false);
				}
			}
			g_visible = false;
			g_beamVisible = false;
			return;
		}
		if (!Beam().Valid() && !Beam().Create("SLP_UI_Beam")) {  // created first, so it lies under the list
			return;
		}
		if (!Layer().Valid() && !Layer().Create("SLP_UI_Nearby")) {
			return;
		}
		if (a_state.beam) {
			DrawBeam(a_state);  // the source moves with the head: redrawn every frame (a few calls)
			if (!g_beamVisible) {
				Beam().SetVisible(true);
				g_beamVisible = true;
			}
		} else if (g_beamVisible) {
			Beam().SetVisible(false);
			g_beamVisible = false;
		}
		if (!g_visible || !Same(a_state, g_drawn)) {
			Layer().SetPosition(kX, kY);
			Draw(a_state);
			g_drawn = a_state;
		}
		if (!g_visible) {
			Layer().SetVisible(true);
			g_visible = true;
		}
	}
}
