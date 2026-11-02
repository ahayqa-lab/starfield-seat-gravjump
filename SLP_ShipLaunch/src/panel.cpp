#include "panel.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <format>
#include <random>

#include "hudui.h"

namespace Panel
{
	namespace
	{
		using Clock = std::chrono::steady_clock;

		constexpr std::uint32_t kOrange = 0xFF7A1A;
		constexpr std::uint32_t kAlert = 0xFF3A2A;
		constexpr double        kWidth = 330.0;
		constexpr double        kRow = 24.0;
		constexpr int           kShown = 9;       // rows visible at once

		// The opening animation (designed in Blender first; times below are the preview's seconds, played kSpeed times faster): a disc of outlined
		// triangles grows from the middle of the list's box and flips into place, some tumble again, then they shrink away from the middle out while
		// the list fades in from the middle out and its frame flashes a halo that settles.
		constexpr double kSpeed = 1.3;
		constexpr double kEnd = 3.2;       // the animation is over
		constexpr double kUiIn = 0.95;     // the list starts to appear
		constexpr double kUiFull = 1.95;
		constexpr double kTriSide = 48.0;  // 0.40 of the preview's units (1 unit = 120 stage units)
		constexpr double kTriBase = 0.84;  // resting scale: a gap between neighbours
		constexpr double kPi = 3.14159265358979;

		struct Tri
		{
			double        cx, cy;      // resting centre (layer coordinates)
			bool          up;
			double        t0, dur;     // arrival
			double        ox, oy;      // where it starts (nearer the middle)
			bool          second;      // a second tumble
			double        t2, d2;
			double        tl0;         // departure
			std::uint32_t color;
		};

		// one list on the screen: the left one (systems) or the right one (landing sites)
		struct View
		{
			double            x{ 90.0 };   // stage coordinates
			double            y{ 620.0 };
			HudUi::Layer*     listLayer{ new HudUi::Layer };   // never destroyed at exit (see prompt.cpp)
			HudUi::Layer*     triLayer{ new HudUi::Layer };
			State             drawn;
			State             last;
			bool              visible{ false };
			bool              animating{ false };
			Clock::time_point animStart{};
			std::vector<Tri>  tris;
		};
		View g_views[2];
		int  g_side = 0;

		View& V()
		{
			return g_views[g_side];
		}
		HudUi::Layer& ListLayer()
		{
			return *V().listLayer;
		}
		HudUi::Layer& TriLayer()
		{
			return *V().triLayer;
		}

		void InitViews()
		{
			static bool done = false;
			if (!done) {
				done = true;
				g_views[0].x = 90.0;
				g_views[1].x = 1920.0 - 90.0 - 330.0;  // the right edge mirrors the left
			}
		}

		double PanelHeight(const State& a_state)
		{
			const int count = static_cast<int>(a_state.rows.size());
			const int first = std::clamp(a_state.selected - kShown / 2, 0, std::max(0, count - kShown));
			const int last = std::min(count, first + kShown);
			return 56.0 + kRow * (last - first) + 44.0;
		}

		double Smooth(double u)
		{
			u = std::clamp(u, 0.0, 1.0);
			return u * u * (3.0 - 2.0 * u);
		}

		// The triangles tile the list's own rectangle; only whole triangles that fit inside it are used.
		void BuildTris(double a_w, double a_h)
		{
			V().tris.clear();
			std::mt19937                           rng(7);
			std::uniform_real_distribution<double> rnd(0.0, 1.0);
			constexpr std::uint32_t                palette[] = { 0xFF7A1A, 0xFF9B30, 0xFFB250, 0xF36418, 0xFFCB7C };
			const double                           S = kTriSide;
			const double                           H = S * 0.8660254;
			const double                           pad = 8.4;
			const double                           mx = a_w / 2, my = a_h / 2;
			const double                           rmax = 0.5 * std::hypot(a_w, a_h);
			const int                              cols = static_cast<int>((a_w - 2 * pad) / (S / 2)) - 1;
			const int                              rows = static_cast<int>((a_h - 2 * pad) / H);
			const double                           usedW = (cols + 1) * (S / 2);
			const double                           usedH = rows * H;
			const double                           ox = mx - usedW / 2 + S / 2;
			const double                           oy = my - usedH / 2;
			for (int j = 0; j < rows; ++j) {
				for (int k = 0; k < cols; ++k) {
					const bool   up = (k + j) % 2 == 0;
					const double cx = ox + k * (S / 2);
					const double cy = oy + j * H + (up ? 2 * H / 3 : H / 3);
					const double top = up ? cy - 2 * H / 3 : cy - H / 3;
					const double bottom = up ? cy + H / 3 : cy + 2 * H / 3;
					if (cx - S / 2 < pad || cx + S / 2 > a_w - pad || top < pad || bottom > a_h - pad) {
						continue;
					}
					Tri t{};
					t.cx = cx;
					t.cy = cy;
					t.up = up;
					const double dist = std::hypot(cx - mx, cy - my) / rmax;
					t.t0 = 0.05 + 0.80 * dist + rnd(rng) * 0.10;
					t.dur = 0.30 + rnd(rng) * 0.12;
					t.ox = (mx - cx) * 0.65;
					t.oy = (my - cy) * 0.65;
					const double tEnd = t.t0 + t.dur;
					t.second = rnd(rng) < 0.7;
					double after = tEnd;
					if (t.second) {
						t.t2 = std::max(tEnd + 0.02, 0.9 + 0.5 * dist + rnd(rng) * 0.25);
						t.d2 = 0.22 + rnd(rng) * 0.15;
						after = t.t2 + t.d2;
					}
					t.tl0 = std::max(1.55 + 0.75 * dist + rnd(rng) * 0.08, after + 0.03);
					t.color = palette[static_cast<int>(rnd(rng) * 5.0) % 5];
					V().tris.push_back(t);
				}
			}
		}

		void DrawTris(double a_tp)
		{
			TriLayer().Clear();
			const double S = kTriSide;
			const double H = S * 0.8660254;
			for (const auto& t : V().tris) {
				double sc = 0.0, flip = 1.0, px = 0.0, py = 0.0;
				if (a_tp < t.t0) {
					continue;
				}
				const double tEnd = t.t0 + t.dur;
				if (a_tp < tEnd) {  // arrival: grows from the middle, flipping once
					const double e = Smooth((a_tp - t.t0) / t.dur);
					sc = kTriBase * e;
					flip = std::cos(kPi + kPi * e);
					px = t.ox * (1.0 - e);
					py = t.oy * (1.0 - e);
				} else {
					sc = kTriBase;
					flip = 1.0;
					if (t.second && a_tp >= t.t2 && a_tp < t.t2 + t.d2) {  // a second tumble
						const double u = (a_tp - t.t2) / t.d2;
						sc = kTriBase * (1.0 - 0.7 * std::sin(kPi * u));
						flip = std::cos(2 * kPi * Smooth(u));
					}
					if (a_tp >= t.tl0) {  // departure: shrinks away
						const double e = Smooth((a_tp - t.tl0) / 0.25);
						sc = kTriBase * (1.0 - e);
						flip = std::cos(kPi * e);
						if (e >= 1.0) {
							continue;
						}
					}
				}
				if (sc < 0.01) {
					continue;
				}
				const double dy1 = t.up ? -2 * H / 3 : 2 * H / 3;
				const double dy2 = t.up ? H / 3 : -H / 3;
				const double cx = t.cx + px;
				const double cy = t.cy + py;
				const HudUi::Poly pts = { { cx, cy + dy1 * sc * flip }, { cx - S / 2 * sc, cy + dy2 * sc * flip }, { cx + S / 2 * sc, cy + dy2 * sc * flip } };
				TriLayer().StrokePolygon(5.0, t.color, 0.16, pts, true);  // the soft glow
				TriLayer().StrokePolygon(2.0, t.color, 1.0, pts, true);   // the line
			}
		}

		bool Same(const State& a, const State& b)
		{
			if (a.open != b.open || a.title != b.title || a.header != b.header || a.selected != b.selected || a.note != b.note || a.questKey != b.questKey || std::fabs(a.hold - b.hold) > 0.01f || a.rows.size() != b.rows.size()) {
				return false;
			}
			for (std::size_t i = 0; i < a.rows.size(); ++i) {
				if (a.rows[i].name != b.rows[i].name || a.rows[i].detail != b.rows[i].detail || a.rows[i].status != b.rows[i].status || a.rows[i].course != b.rows[i].course || a.rows[i].quest != b.rows[i].quest || std::fabs(a.rows[i].distance - b.rows[i].distance) > 0.05f) {
					return false;
				}
			}
			return true;
		}

		// a_tp: the animation's time in preview seconds, or a negative number for the finished list
		void Draw(const State& a_state, double a_tp)
		{
			ListLayer().Clear();
			const bool   animated = a_tp >= 0.0;
			const int    count = static_cast<int>(a_state.rows.size());
			const int    first = std::clamp(a_state.selected - kShown / 2, 0, std::max(0, count - kShown));
			const int    last = std::min(count, first + kShown);
			const double height = PanelHeight(a_state);
			const double mx = kWidth / 2, my = height / 2;
			const double diag = 0.5 * std::hypot(kWidth, height);

			// how far each part of the list has faded in: from the middle out
			const auto textFade = [&](double x, double y) {
				if (!animated) {
					return 1.0;
				}
				const double delay = 0.65 * std::min(1.0, std::hypot(x - mx, y - my) / diag);
				return std::clamp((a_tp - (kUiIn + 0.1 + delay)) / 0.45, 0.0, 1.0);
			};
			const double glassFade = animated ? std::clamp((a_tp - kUiIn) / (kUiFull - kUiIn), 0.0, 1.0) : 1.0;
			double       halo = 0.16;
			if (animated) {
				if (a_tp < kUiIn) {
					halo = 0.0;
				} else if (a_tp < kUiIn + 0.3) {
					halo = 0.55 * (a_tp - kUiIn) / 0.3;
				} else {
					halo = 0.55 - (0.55 - 0.16) * std::clamp((a_tp - (kUiIn + 0.3)) / (kUiFull + 0.35 - (kUiIn + 0.3)), 0.0, 1.0);
				}
			}

			ListLayer().FillRect(0x000000, 0.45 * glassFade, 0, 0, kWidth, height);
			if (halo > 0.001) {  // the glow around the frame: two soft outlines outside it
				ListLayer().OutlineRect(7.0, kOrange, 0.55 * halo, -5, -5, kWidth + 10, height + 10);
				ListLayer().OutlineRect(3.5, kOrange, 0.9 * halo, -2.5, -2.5, kWidth + 5, height + 5);
			}
			ListLayer().OutlineRect(1.5, kOrange, 0.9 * glassFade, 0, 0, kWidth, height);
			ListLayer().Text(a_state.title, 16, 20, 11, kOrange, 0, textFade(16, 20));
			ListLayer().Text(a_state.header.empty() ? std::format("{} IN RANGE", count) : a_state.header, kWidth - 16, 20, 8, kOrange, 2, 0.7 * textFade(kWidth - 16, 20));
			for (int i = first; i < last; ++i) {
				const auto&  row = a_state.rows[i];
				const double y = 48.0 + kRow * (i - first);
				const auto   ink = row.status == 0 ? kOrange : kAlert;
				const double f = textFade(mx, y + 9);
				if (i == a_state.selected) {
					ListLayer().FillRect(kOrange, 0.22 * f, 8, y - 2, kWidth - 16, kRow - 2);
					ListLayer().OutlineRect(1.2, kOrange, 0.95 * f, 8, y - 2, kWidth - 16, kRow - 2);
				}
				if (row.course > 0) {  // on the plotted course: a small arrow in the left margin (a ring around it for the last system)
					ListLayer().FillPolygon(kOrange, 0.95 * f, { { 9.5, y + 4.5 }, { 9.5, y + 13.5 }, { 15.5, y + 9.0 } });
					if (row.course == 2) {
						ListLayer().StrokePolygon(1.2, kOrange, 0.9 * f, HudUi::Circle(12.5, y + 9.0, 7.0), true);
					}
				}
				ListLayer().Text(row.name, 22, y + 9, 9, ink, 0, (i == a_state.selected ? 1.0 : 0.75) * f);
				if (row.quest > 0) {  // a started quest points here: a small diamond after the name (filled for the tracked quest), with the key that opens the quest window
					const double      ix = 22 + HudUi::TextWidth(row.name, 9) + 14.0;
					const double      iy = y + 9.0;
					const HudUi::Poly diamond = { { ix, iy - 5.5 }, { ix + 4.5, iy }, { ix, iy + 5.5 }, { ix - 4.5, iy } };
					if (row.quest == 2) {
						ListLayer().FillPolygon(kOrange, 0.95 * f, diamond);
					} else {
						ListLayer().StrokePolygon(1.4, kOrange, 0.9 * f, diamond, true);
					}
					if (i == a_state.selected && !a_state.questKey.empty()) {
						ListLayer().Text(a_state.questKey, ix + 12, iy, 7, kOrange, 0, 0.8 * f);
					}
				}
				ListLayer().Text(row.detail.empty() ? std::format("{:.1f} LY", row.distance) : row.detail, kWidth - 18, y + 9, 8, ink, 2, 0.8 * f);
			}
			if (first > 0) {
				ListLayer().Text("^", kWidth * 0.5, 40, 8, kOrange, 1, 0.6 * textFade(mx, 40));
			}
			if (last < count) {
				ListLayer().Text("v", kWidth * 0.5, 50.0 + kRow * (last - first), 8, kOrange, 1, 0.6 * textFade(mx, 50.0 + kRow * (last - first)));
			}
			const bool   blocked = a_state.note.starts_with("NOT");
			const auto   ink = blocked ? kAlert : kOrange;
			const double fNote = textFade(16, height - 28);
			ListLayer().Text(a_state.note, 16, height - 28, 9, ink, 0, 0.95 * fNote);
			if (a_state.selected >= 0 && a_state.selected < count && a_state.hasCourse && !blocked) {  // what this jump does to the plotted course
				const int         c = a_state.rows[a_state.selected].course;
				const char* const tag = c == 2 ? "ENDS YOUR COURSE" : c == 1 ? "ON YOUR COURSE" : "LEAVES YOUR COURSE";
				ListLayer().Text(tag, kWidth - 16, height - 28, 8, kOrange, 2, (c == 0 ? 0.6 : 0.95) * fNote);
			}
			// the hold bar: fills while the key is held
			const double fBar = animated ? std::clamp((a_tp - (kUiIn + 0.5)) / 0.45, 0.0, 1.0) : 1.0;
			ListLayer().OutlineRect(1.2, ink, 0.8 * fBar, 16, height - 16, kWidth - 32, 8);
			if (a_state.hold > 0.0f) {
				ListLayer().FillRect(ink, 0.8, 17, height - 15, (kWidth - 34) * std::min(1.0f, a_state.hold), 6);
			}
		}
	}

	namespace
	{
		constexpr double kQuestWidth = 470.0;
		HudUi::Layer*    g_questLayer = new HudUi::Layer;  // never destroyed at exit (see prompt.cpp)
		QuestState       g_questDrawn;
		bool             g_questVisible = false;

		// word wrap to a width in stage units (at most a_maxLines lines; the last one ends with "..." when the text goes on)
		std::vector<std::string> Wrap(const std::string& a_text, double a_size, double a_width, int a_maxLines)
		{
			std::vector<std::string> lines;
			std::string              line;
			std::size_t              pos = 0;
			while (pos < a_text.size()) {
				const auto  end = a_text.find(' ', pos);
				std::string word = a_text.substr(pos, end == std::string::npos ? std::string::npos : end - pos);
				pos = end == std::string::npos ? a_text.size() : end + 1;
				if (word.empty()) {
					continue;
				}
				const std::string candidate = line.empty() ? word : line + " " + word;
				if (!line.empty() && HudUi::TextWidth(candidate, a_size) > a_width) {
					lines.push_back(line);
					line = word;
				} else {
					line = candidate;
				}
			}
			if (!line.empty()) {
				lines.push_back(line);
			}
			if (static_cast<int>(lines.size()) > a_maxLines) {
				lines.resize(a_maxLines);
				while (lines.back().size() > 3 && HudUi::TextWidth(lines.back() + "...", a_size) > a_width) {
					lines.back().pop_back();
				}
				lines.back() += "...";
			}
			return lines;
		}

		double QuestHeight(const QuestState& a_state)
		{
			double h = 44.0;
			for (const auto& q : a_state.quests) {
				h += 28.0 + 16.0 * static_cast<double>(std::max<std::size_t>(1, Wrap(q.objective, 7.5, kQuestWidth - 52.0, 2).size())) + 8.0;
			}
			return h + (a_state.more > 0 ? 22.0 : 0.0) + 4.0;
		}

		void DrawQuests(const QuestState& a_state)
		{
			auto&        layer = *g_questLayer;
			const double height = QuestHeight(a_state);
			layer.Clear();
			layer.FillRect(0x000000, 0.45, 0, 0, kQuestWidth, height);
			layer.OutlineRect(7.0, kOrange, 0.09, -5, -5, kQuestWidth + 10, height + 10);
			layer.OutlineRect(3.5, kOrange, 0.14, -2.5, -2.5, kQuestWidth + 5, height + 5);
			layer.OutlineRect(1.5, kOrange, 0.9, 0, 0, kQuestWidth, height);
			layer.Text(a_state.title, 16, 20, 11, kOrange, 0, 1.0);
			double y = 44.0;
			for (const auto& q : a_state.quests) {
				const HudUi::Poly diamond = { { 22.0, y + 3.5 }, { 26.5, y + 9.0 }, { 22.0, y + 14.5 }, { 17.5, y + 9.0 } };
				if (q.tracked) {
					layer.FillPolygon(kOrange, 0.95, diamond);
				} else {
					layer.StrokePolygon(1.4, kOrange, 0.9, diamond, true);
				}
				layer.Text(q.name, 36, y + 9.0, 9, kOrange, 0, 1.0);
				if (q.tracked) {
					layer.Text("TRACKED", kQuestWidth - 16, y + 9.0, 7, kOrange, 2, 0.7);
				}
				double ly = y + 28.0;
				const auto lines = Wrap(q.objective, 7.5, kQuestWidth - 52.0, 2);
				for (const auto& text : lines) {
					layer.Text(text, 36, ly, 7.5, kOrange, 0, 0.8);
					ly += 16.0;
				}
				y += 28.0 + 16.0 * static_cast<double>(std::max<std::size_t>(1, lines.size())) + 8.0;
			}
			if (a_state.more > 0) {
				layer.Text(std::format("+{} MORE", a_state.more), 36, y + 8.0, 8, kOrange, 0, 0.8);
			}
		}

		bool SameQuests(const QuestState& a, const QuestState& b)
		{
			if (a.open != b.open || a.title != b.title || a.more != b.more || a.quests.size() != b.quests.size()) {
				return false;
			}
			for (std::size_t i = 0; i < a.quests.size(); ++i) {
				if (a.quests[i].name != b.quests[i].name || a.quests[i].objective != b.quests[i].objective || a.quests[i].tracked != b.quests[i].tracked) {
					return false;
				}
			}
			return true;
		}
	}

	void UpdateQuests(const QuestState& a_state)
	{
		struct FrameEnd
		{
			~FrameEnd() { HudUi::EndFrame(); }
		} frameEnd;

		auto& layer = *g_questLayer;
		if (!a_state.open || a_state.quests.empty() || !HudUi::Attach()) {
			if (g_questVisible && HudUi::Attached() && layer.Valid()) {
				layer.SetVisible(false);
			}
			g_questVisible = false;
			return;
		}
		if (!layer.Valid() && !layer.Create("SLP_UI_Quests")) {
			return;
		}
		if (!g_questVisible || !SameQuests(a_state, g_questDrawn)) {
			InitViews();
			layer.SetPosition(g_views[0].x + kWidth + 12.0, g_views[0].y);
			DrawQuests(a_state);
			g_questDrawn = a_state;
		}
		if (!g_questVisible) {
			layer.SetVisible(true);
			g_questVisible = true;
		}
	}

	void Forget()
	{
		g_questLayer->Forget();
		g_questVisible = false;
		g_questDrawn = {};
		for (auto& v : g_views) {
			v.listLayer->Forget();
			v.triLayer->Forget();
			v.visible = false;
			v.animating = false;
			v.drawn = {};
		}
	}

	static void UpdateView(const State& a_state)
	{
		struct FrameEnd
		{
			~FrameEnd() { HudUi::EndFrame(); }
		} frameEnd;

		if (!a_state.open || a_state.rows.empty() || !HudUi::Attach()) {
			if (V().visible && HudUi::Attached()) {
				if (ListLayer().Valid()) {
					ListLayer().SetVisible(false);
				}
				if (TriLayer().Valid()) {
					TriLayer().SetVisible(false);
				}
			}
			V().visible = false;
			V().animating = false;
			return;
		}
		if (!TriLayer().Valid() && !TriLayer().Create("SLP_UI_NearbyTris")) {  // created first, so it lies under the list
			return;
		}
		if (!ListLayer().Valid() && !ListLayer().Create("SLP_UI_Nearby")) {
			return;
		}
		V().last = a_state;
		if (!V().visible) {  // it has just opened: the animation starts
			V().animating = true;
			V().animStart = Clock::now();
			BuildTris(kWidth, PanelHeight(a_state));
			ListLayer().SetPosition(V().x, V().y);
			TriLayer().SetPosition(V().x, V().y);
		}
		if (V().animating) {
			const double tp = std::chrono::duration<double>(Clock::now() - V().animStart).count() * kSpeed;
			if (tp < kEnd) {
				DrawTris(tp);
				Draw(a_state, tp);
				V().drawn = a_state;
				if (!V().visible) {
					ListLayer().SetVisible(true);
					TriLayer().SetVisible(true);
					V().visible = true;
				}
				return;
			}
			V().animating = false;  // over: the triangles go, the finished list stays
			TriLayer().Clear();
			TriLayer().SetVisible(false);
			Draw(a_state, -1.0);
			V().drawn = a_state;
			return;
		}
		if (!V().visible || !Same(a_state, V().drawn)) {
			ListLayer().SetPosition(V().x, V().y);
			Draw(a_state, -1.0);
			V().drawn = a_state;
		}
		if (!V().visible) {
			ListLayer().SetVisible(true);
			V().visible = true;
		}
	}

	void Update(Side a_side, const State& a_state)
	{
		InitViews();
		g_side = a_side == Side::Left ? 0 : 1;
		UpdateView(a_state);
	}

	// Called every UI frame (the plugin's own update runs at 25 Hz): keeps the opening animation smooth.
	void Frame()
	{
		InitViews();
		for (int i = 0; i < 2; ++i) {
			g_side = i;
			if (V().animating && V().visible) {
				UpdateView(V().last);
			}
		}
	}
}
