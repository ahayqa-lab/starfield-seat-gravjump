#include "hudui.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <format>
#include <mutex>
#include <string>
#include <sstream>
#include <thread>
#include <unordered_map>
#include <vector>

#include "guard.h"

namespace HudUi
{
	namespace
	{
		using MovieRoot = RE::Scaleform::GFx::ASMovieRootBase;

		// Nothing here is an interface object that outlives a game frame: only plain pointers (checked every frame against the open
		// menu) and names. A HUD the game rebuilds or closes therefore can't leave anything stale behind.
		RE::IMenu*   g_menu = nullptr;
		MovieRoot*   g_movie = nullptr;
		const char*  g_menuName = nullptr;
		int          g_generation = 0;  // bumped by every Detach(): layers created before it refer to a HUD that is gone

		std::vector<std::string>& HiddenNames()
		{
			static auto* hidden = new std::vector<std::string>;
			return *hidden;
		}

		std::vector<Layer*>& Layers()
		{
			static auto* layers = new std::vector<Layer*>;
			return *layers;
		}

		MovieRoot* MovieOf(RE::IMenu* a_menu)
		{
			return a_menu && a_menu->uiMovie ? a_menu->uiMovie->asMovieRoot.get() : nullptr;
		}

		RE::IMenu* FindMenu(const char*& a_name)
		{
			const auto ui = RE::UI::GetSingleton();
			if (!ui) {
				return nullptr;
			}
			for (const auto name : { "SpaceshipHudMenu", "HUDMenu" }) {
				if (auto menu = ui->GetMenu(name)) {
					a_name = name;
					return menu.get();
				}
			}
			return nullptr;
		}

		// The text of a string value, never null.
		const char* Str(const Value& a_value)
		{
			const char* text = a_value.IsString() ? a_value.GetString() : nullptr;
			return text ? text : "";
		}

		bool Num(const Value& a_object, const char* a_member, double& a_out)
		{
			Value v;
			if (a_object.GetMember(a_member, &v) && (v.IsNumber() || v.IsInt() || v.IsUInt())) {
				a_out = v.IsNumber() ? v.GetNumber() : v.IsInt() ? v.GetInt() : v.GetUInt();
				return true;
			}
			return false;
		}

		// The HUD's root clip, fetched fresh (the caller's local value is released at the end of its scope, while the movie is alive).
		bool GetRoot(Value& a_root)
		{
			if (!g_menu || !g_movie) {
				return false;
			}
			const char* path = g_menu->GetRootPath();
			return g_movie->GetVariable(&a_root, path && *path ? path : "root") && a_root.IsObject();
		}

		// A direct child of the HUD root by name (an invalid value when there is none).
		bool FindChild(Value& a_root, const char* a_name, Value& a_child)
		{
			Value name(a_name);
			return a_root.Invoke("getChildByName", &a_child, &name, 1) && a_child.IsObject();
		}

		constexpr const char* kPromptButtonName = "SLP_UI_Prompt";  // our button in the game's prompt bar
	}

	// ---------------------------------------------------------------------------------------------- HUD movie

	bool Attached()
	{
		if (!g_menu || !g_movie) {
			return false;
		}
		const char* name = nullptr;
		const auto  menu = FindMenu(name);
		return menu == g_menu && MovieOf(menu) == g_movie;
	}

	void Detach()
	{
		++g_generation;
		for (auto* layer : Layers()) {
			layer->Forget();
		}
		HiddenNames().clear();
		g_menu = nullptr;
		g_movie = nullptr;
		g_menuName = nullptr;
	}

	void EndFrame()
	{
		for (auto* layer : Layers()) {
			layer->Drop();
		}
	}

	const char* AttachedName()
	{
		return g_menuName ? g_menuName : "";
	}

	bool Attach()
	{
		if (Attached()) {
			return true;
		}
		Detach();
		const char* name = nullptr;
		const auto  menu = FindMenu(name);
		const auto  movie = MovieOf(menu);
		if (!menu || !movie) {
			return false;
		}
		g_menu = menu;
		g_movie = movie;
		g_menuName = name;
		Value root;
		if (!GetRoot(root)) {
			Detach();
			return false;
		}
		return true;
	}

	// ---------------------------------------------------------------------------------------------- layer

	Layer::Layer()
	{
		Layers().push_back(this);
	}

	void Layer::Forget()
	{
		_graphics = nullptr;  // not deleted: the HUD may be going away, and its objects must not be touched
		_sprite = nullptr;
		_created = false;
	}

	void Layer::Drop()
	{
		delete _graphics;  // always called at the end of the frame that created them, while the movie is alive
		delete _sprite;
		_graphics = nullptr;
		_sprite = nullptr;
	}

	bool Layer::Resolve()
	{
		if (_sprite && _graphics) {
			return true;
		}
		Drop();
		if (!_created || _generation != g_generation || !Attached()) {
			return false;
		}
		Value root;
		Value sprite;
		Value graphics;
		if (!GetRoot(root) || !FindChild(root, _name.c_str(), sprite) || !sprite.GetMember("graphics", &graphics) || !graphics.IsObject()) {
			return false;
		}
		_sprite = new Value(sprite);
		_graphics = new Value(graphics);
		return true;
	}

	bool Layer::Create(const char* a_name)
	{
		Destroy();
		if (!Attach()) {
			return false;
		}
		Value root;
		if (!GetRoot(root)) {
			return false;
		}
		Value leftover;
		if (FindChild(root, a_name, leftover)) {  // one from before a HUD reload
			Value arg = leftover;
			root.Invoke("removeChild", nullptr, &arg, 1);
		}
		Value sprite;
		g_movie->CreateObject(&sprite, "flash.display.Sprite", nullptr, 0);
		if (!sprite.IsObject()) {
			return false;
		}
		sprite.SetMember("name", Value(a_name));
		sprite.SetMember("mouseEnabled", Value(false));
		sprite.SetMember("mouseChildren", Value(false));
		Value arg = sprite;
		root.Invoke("addChild", nullptr, &arg, 1);
		_name = a_name;
		_created = true;
		_generation = g_generation;
		return Resolve();
	}

	void Layer::Destroy()
	{
		if (_created && _generation == g_generation && Attached()) {
			Value root;
			Value sprite;
			if (GetRoot(root) && FindChild(root, _name.c_str(), sprite)) {
				Value arg = sprite;
				root.Invoke("removeChild", nullptr, &arg, 1);
			}
		}
		Drop();
		_created = false;
	}

	bool Layer::Valid()
	{
		return _created && Resolve();
	}

	void Layer::SetPosition(double a_x, double a_y)
	{
		if (Resolve()) {
			_sprite->SetMember("x", Value(a_x));
			_sprite->SetMember("y", Value(a_y));
		}
	}

	void Layer::SetAlpha(double a_alpha)
	{
		if (Resolve()) {
			_sprite->SetMember("alpha", Value(a_alpha));
		}
	}

	void Layer::SetVisible(bool a_visible)
	{
		if (Resolve()) {
			_sprite->SetMember("visible", Value(a_visible));
		}
	}

	void Layer::SetBlur(double a_blur, int a_quality)
	{
		if (!Resolve()) {
			return;
		}
		Value args[3]{ Value(a_blur), Value(a_blur), Value(static_cast<double>(a_quality)) };
		Value filter;
		g_movie->CreateObject(&filter, "flash.filters.BlurFilter", args, 3);
		Value list;
		g_movie->CreateArray(&list);
		if (filter.IsObject() && list.IsArray()) {
			list.PushBack(filter);
			_sprite->SetMember("filters", list);
		}
	}

	void Layer::Call(const char* a_method, const double* a_args, std::size_t a_count)
	{
		Value args[8];
		for (std::size_t i = 0; i < a_count && i < 8; ++i) {
			args[i] = Value(a_args[i]);
		}
		_graphics->Invoke(a_method, nullptr, args, a_count);
	}

	void Layer::Clear()
	{
		if (!Resolve()) {
			return;
		}
		_graphics->Invoke("clear", nullptr, nullptr, 0);
	}

	void Layer::FillRect(std::uint32_t a_color, double a_alpha, double a_x, double a_y, double a_w, double a_h)
	{
		if (!Resolve()) {
			return;
		}
		const double fill[2]{ static_cast<double>(a_color), a_alpha };
		Call("beginFill", fill, 2);
		const double rect[4]{ a_x, a_y, a_w, a_h };
		Call("drawRect", rect, 4);
		_graphics->Invoke("endFill", nullptr, nullptr, 0);
	}

	void Layer::OutlineRect(double a_thickness, std::uint32_t a_color, double a_alpha, double a_x, double a_y, double a_w, double a_h)
	{
		if (!Resolve()) {
			return;
		}
		const double style[3]{ a_thickness, static_cast<double>(a_color), a_alpha };
		Call("lineStyle", style, 3);
		const double rect[4]{ a_x, a_y, a_w, a_h };
		Call("drawRect", rect, 4);
		_graphics->Invoke("lineStyle", nullptr, nullptr, 0);
	}

	void Layer::GlowRect(double a_x, double a_y, double a_w, double a_h)
	{
		OutlineRect(7.0, 0xC83A22, 0.10, a_x, a_y, a_w, a_h);
		OutlineRect(4.5, 0xD8482A, 0.22, a_x, a_y, a_w, a_h);
		OutlineRect(2.0, 0xE0602C, 0.85, a_x, a_y, a_w, a_h);
	}

	namespace
	{
		void Path(Value& a_graphics, const Poly& a_points, bool a_close)
		{
			bool first = true;
			for (const auto& p : a_points) {
				Value args[2]{ Value(p.x), Value(p.y) };
				a_graphics.Invoke(first ? "moveTo" : "lineTo", nullptr, args, 2);
				first = false;
			}
			if (a_close && !a_points.empty()) {
				Value args[2]{ Value(a_points.front().x), Value(a_points.front().y) };
				a_graphics.Invoke("lineTo", nullptr, args, 2);
			}
		}
	}

	void Layer::FillPolygon(std::uint32_t a_color, double a_alpha, const Poly& a_points)
	{
		if (!Resolve()) {
			return;
		}
		if (a_points.size() < 3) {
			return;
		}
		const double fill[2]{ static_cast<double>(a_color), a_alpha };
		Call("beginFill", fill, 2);
		Path(*_graphics, a_points, false);
		_graphics->Invoke("endFill", nullptr, nullptr, 0);
	}

	void Layer::FillRing(std::uint32_t a_color, double a_alpha, const Poly& a_outer, const Poly& a_inner)
	{
		if (!Resolve()) {
			return;
		}
		const double fill[2]{ static_cast<double>(a_color), a_alpha };
		Call("beginFill", fill, 2);
		Path(*_graphics, a_outer, false);
		Poly inner = a_inner;
		std::reverse(inner.begin(), inner.end());  // opposite winding: a hole under both the even-odd and the non-zero fill rule
		Path(*_graphics, inner, false);
		_graphics->Invoke("endFill", nullptr, nullptr, 0);
	}

	void Layer::StrokePolygon(double a_thickness, std::uint32_t a_color, double a_alpha, const Poly& a_points, bool a_closed)
	{
		if (!Resolve()) {
			return;
		}
		const double style[3]{ a_thickness, static_cast<double>(a_color), a_alpha };
		Call("lineStyle", style, 3);
		Path(*_graphics, a_points, a_closed);
		_graphics->Invoke("lineStyle", nullptr, nullptr, 0);
	}

	namespace
	{
		// Sutherland-Hodgman against one edge of an axis-aligned rectangle.
		template <class Inside, class Cross>
		Poly ClipEdge(const Poly& a_in, Inside a_inside, Cross a_cross)
		{
			Poly out;
			for (std::size_t i = 0; i < a_in.size(); ++i) {
				const Point& cur = a_in[i];
				const Point& prev = a_in[(i + a_in.size() - 1) % a_in.size()];
				const bool   curIn = a_inside(cur);
				const bool   prevIn = a_inside(prev);
				if (curIn != prevIn) {
					out.push_back(a_cross(prev, cur));
				}
				if (curIn) {
					out.push_back(cur);
				}
			}
			return out;
		}

		Poly ClipToRect(Poly a_poly, double a_x0, double a_y0, double a_x1, double a_y1)
		{
			auto atX = [](const Point& a, const Point& b, double x) { return Point{ x, a.y + (b.y - a.y) * (x - a.x) / (b.x - a.x) }; };
			auto atY = [](const Point& a, const Point& b, double y) { return Point{ a.x + (b.x - a.x) * (y - a.y) / (b.y - a.y), y }; };
			a_poly = ClipEdge(a_poly, [=](const Point& p) { return p.x >= a_x0; }, [&](const Point& a, const Point& b) { return atX(a, b, a_x0); });
			if (a_poly.empty()) return a_poly;
			a_poly = ClipEdge(a_poly, [=](const Point& p) { return p.x <= a_x1; }, [&](const Point& a, const Point& b) { return atX(a, b, a_x1); });
			if (a_poly.empty()) return a_poly;
			a_poly = ClipEdge(a_poly, [=](const Point& p) { return p.y >= a_y0; }, [&](const Point& a, const Point& b) { return atY(a, b, a_y0); });
			if (a_poly.empty()) return a_poly;
			return ClipEdge(a_poly, [=](const Point& p) { return p.y <= a_y1; }, [&](const Point& a, const Point& b) { return atY(a, b, a_y1); });
		}
	}

	void Layer::Stripes(double a_x, double a_y, double a_w, double a_h, double a_pitch, double a_thickness, std::uint32_t a_color, double a_alpha)
	{
		const double top = a_y - 10.0;
		const double bottom = a_y + a_h + 10.0;
		for (double u = a_x + a_y - a_pitch * 0.4; u < a_x + a_y + a_w + a_h; u += a_pitch) {
			const Poly quad{ { u - top, top }, { u + a_thickness - top, top }, { u + a_thickness - bottom, bottom }, { u - bottom, bottom } };
			FillPolygon(a_color, a_alpha, ClipToRect(quad, a_x, a_y, a_x + a_w, a_y + a_h));
		}
	}

	// ---------------------------------------------------------------------------------------------- text

	namespace
	{
		struct Glyph
		{
			char        ch;
			const char* strokes;  // "x,y x,y ...;next stroke" on a 4x6 grid
		};

		// The reference mod's stroke font (4 wide, 6 high; y grows downward).
		const Glyph kGlyphs[] = {
			{ 'A', "0,6 0,2 1,0 3,0 4,2 4,6;0,3 4,3" },
			{ 'B', "0,0 0,6 3,6 4,5 4,4 3,3 0,3;3,3 4,2 4,1 3,0 0,0" },
			{ 'C', "4,0 1,0 0,1 0,5 1,6 4,6" },
			{ 'D', "0,0 0,6 3,6 4,5 4,1 3,0 0,0" },
			{ 'E', "4,0 0,0 0,6 4,6;0,3 3,3" },
			{ 'F', "4,0 0,0 0,6;0,3 3,3" },
			{ 'G', "4,1 3,0 1,0 0,1 0,5 1,6 4,6 4,3 2,3" },
			{ 'H', "0,0 0,6;4,0 4,6;0,3 4,3" },
			{ 'I', "1,0 3,0;2,0 2,6;1,6 3,6" },
			{ 'J', "4,0 4,5 3,6 1,6 0,5" },
			{ 'K', "0,0 0,6;4,0 0,3 4,6" },
			{ 'L', "0,0 0,6 4,6" },
			{ 'M', "0,6 0,0 2,3 4,0 4,6" },
			{ 'N', "0,6 0,0 4,6 4,0" },
			{ 'O', "1,0 3,0 4,1 4,5 3,6 1,6 0,5 0,1 1,0" },
			{ 'P', "0,6 0,0 3,0 4,1 4,2 3,3 0,3" },
			{ 'Q', "1,0 3,0 4,1 4,5 3,6 1,6 0,5 0,1 1,0;2,4 4,6" },
			{ 'R', "0,6 0,0 3,0 4,1 4,2 3,3 0,3;2,3 4,6" },
			{ 'S', "4,1 3,0 1,0 0,1 0,2 1,3 3,3 4,4 4,5 3,6 1,6 0,5" },
			{ 'T', "0,0 4,0;2,0 2,6" },
			{ 'U', "0,0 0,5 1,6 3,6 4,5 4,0" },
			{ 'V', "0,0 2,6 4,0" },
			{ 'W', "0,0 1,6 2,3 3,6 4,0" },
			{ 'X', "0,0 4,6;4,0 0,6" },
			{ 'Y', "0,0 2,3 4,0;2,3 2,6" },
			{ 'Z', "0,0 4,0 0,6 4,6" },
			{ '0', "1,0 3,0 4,1 4,5 3,6 1,6 0,5 0,1 1,0;1,5 3,1" },
			{ '1', "1,1 2,0 2,6;1,6 3,6" },
			{ '2', "0,1 1,0 3,0 4,1 4,2 0,6 4,6" },
			{ '3', "0,0 4,0 2,3 3,3 4,4 4,5 3,6 1,6 0,5" },
			{ '4', "3,6 3,0 0,4 4,4" },
			{ '5', "4,0 0,0 0,3 3,3 4,4 4,5 3,6 1,6 0,5" },
			{ '6', "4,1 3,0 1,0 0,1 0,5 1,6 3,6 4,5 4,4 3,3 0,3" },
			{ '7', "0,0 4,0 1,6" },
			{ '8', "1,0 3,0 4,1 4,2 3,3 1,3 0,2 0,1 1,0;1,3 0,4 0,5 1,6 3,6 4,5 4,4 3,3" },
			{ '9', "0,5 1,6 3,6 4,5 4,1 3,0 1,0 0,1 0,2 1,3 4,3" },
			{ '/', "0,6 4,0" },
			{ '!', "2,0 2,4;2,5.4 2,6" },
			{ '>', "0.5,0 3.5,3 0.5,6" },
			{ 'x', "0.3,2.2 3.7,5.8;3.7,2.2 0.3,5.8" },
			{ '%', "0,0 1.6,0 1.6,1.6 0,1.6 0,0;2.4,4.4 4,4.4 4,6 2.4,6 2.4,4.4;4,0 0,6" },
			{ '-', "0,3 4,3" },
			{ '.', "1.5,5.3 2.5,5.3 2.5,6 1.5,6 1.5,5.3" },
			{ 's', "4,2 1,2 0,3 1,4 3,4 4,5 3,6 0,6" },
			{ ':', "1.5,1.6 2.5,1.6 2.5,2.6 1.5,2.6 1.5,1.6;1.5,4 2.5,4 2.5,5 1.5,5 1.5,4" },  // added: not in the reference font
			{ '(', "3,0 1.5,1.5 1.5,4.5 3,6" },
			{ ')', "1,0 2.5,1.5 2.5,4.5 1,6" },
		};

		using Strokes = std::vector<Poly>;

		const Strokes* GlyphFor(char a_ch)
		{
			static const auto table = [] {
				std::unordered_map<char, Strokes> map;
				for (const auto& glyph : kGlyphs) {
					Strokes strokes;
					std::stringstream all(glyph.strokes);
					for (std::string stroke; std::getline(all, stroke, ';');) {
						Poly poly;
						std::stringstream points(stroke);
						for (std::string point; std::getline(points, point, ' ');) {
							const auto comma = point.find(',');
							if (comma != std::string::npos) {
								poly.push_back({ std::stod(point.substr(0, comma)), std::stod(point.substr(comma + 1)) });
							}
						}
						strokes.push_back(std::move(poly));
					}
					map[glyph.ch] = std::move(strokes);
				}
				return map;
			}();
			const auto it = table.find(a_ch);
			return it == table.end() ? nullptr : &it->second;
		}

		constexpr double kSpaceAdvance = 0.42;
	}

	double TextWidth(const std::string& a_text, double a_size)
	{
		double advance = 0.0;
		for (const auto ch : a_text) {
			advance += ch == ' ' ? a_size * kSpaceAdvance : a_size;
		}
		return std::max(0.0, advance - a_size / 3.0);
	}

	void Layer::Text(const std::string& a_text, double a_x, double a_y, double a_size, std::uint32_t a_color, int a_align, double a_alpha)
	{
		if (!Resolve()) {
			return;
		}
		const double unit = a_size / 6.0;
		double       x = a_x;
		const double width = TextWidth(a_text, a_size);
		if (a_align == 1) {
			x -= width * 0.5;
		} else if (a_align == 2) {
			x -= width;
		}
		const double top = a_y - a_size * 0.5;
		const double style[3]{ std::max(unit * 0.8, 1.4), static_cast<double>(a_color), a_alpha };
		Call("lineStyle", style, 3);
		double offset = 0.0;
		for (const auto ch : a_text) {
			if (const auto glyph = GlyphFor(ch)) {
				for (const auto& stroke : *glyph) {
					bool first = true;
					for (const auto& p : stroke) {
						Value args[2]{ Value(x + offset + unit * p.x), Value(top + unit * p.y) };
						_graphics->Invoke(first ? "moveTo" : "lineTo", nullptr, args, 2);
						first = false;
					}
				}
			}
			offset += ch == ' ' ? a_size * kSpaceAdvance : a_size;
		}
		_graphics->Invoke("lineStyle", nullptr, nullptr, 0);
	}

	void Layer::SegmentText(const std::string& a_text, double a_centerX, double a_y, double a_digitW, double a_digitH, std::uint32_t a_color, double a_ghost)
	{
		static const std::uint32_t kSegments[10]{ 0x3F, 0x06, 0x5B, 0x4F, 0x66, 0x6D, 0x7D, 0x07, 0x7F, 0x6F };  // bit0 top, then clockwise, bit6 middle
		const double               dot = std::max(a_digitW * 0.22, 2.0);
		const double               gap = a_digitW * 0.35;
		double                     total = 0.0;
		for (const auto ch : a_text) {
			total += gap + (ch == ':' || ch == '.' ? dot : a_digitW);
		}
		double x = a_centerX - (total - gap) * 0.5;
		const double t = std::max(a_digitW * 0.16, 2.0);
		for (const auto ch : a_text) {
			if (ch >= '0' && ch <= '9') {
				const auto bits = kSegments[ch - '0'];
				const double half = a_digitH * 0.5 - t * 1.5;
				const double midY = a_y + a_digitH * 0.5;
				auto seg = [&](std::uint32_t a_bit, double a_sx, double a_sy, double a_sw, double a_sh) {
					const bool lit = (bits & a_bit) != 0;
					if (lit || a_ghost > 0.0) {
						FillRect(a_color, lit ? 0.95 : a_ghost, a_sx, a_sy, a_sw, a_sh);
					}
				};
				seg(0x01, x + t, a_y, a_digitW - 2 * t, t);
				seg(0x02, x + a_digitW - t, a_y + t, t, half);
				seg(0x04, x + a_digitW - t, midY + t * 0.5, t, half);
				seg(0x08, x + t, a_y + a_digitH - t, a_digitW - 2 * t, t);
				seg(0x10, x, midY + t * 0.5, t, half);
				seg(0x20, x, a_y + t, t, half);
				seg(0x40, x + t, midY - t * 0.5, a_digitW - 2 * t, t);
				x += gap + a_digitW;
			} else if (ch == ':') {
				FillRect(a_color, 0.95, x, a_y + a_digitH * 0.28, dot, dot);
				FillRect(a_color, 0.95, x, a_y + a_digitH * 0.66, dot, dot);
				x += gap + dot;
			} else if (ch == '.') {
				FillRect(a_color, 0.95, x, a_y + a_digitH - dot, dot, dot);
				x += gap + dot;
			}
		}
	}

	// ---------------------------------------------------------------------------------------------- shapes

	namespace
	{
		void Arc(Poly& a_poly, double a_cx, double a_cy, double a_radius, double a_start)
		{
			constexpr double kQuarter = 1.5707963267948966;
			for (int i = 0; i <= 10; ++i) {
				const double angle = a_start + kQuarter * i / 10.0;
				a_poly.push_back({ a_cx + a_radius * std::cos(angle), a_cy + a_radius * std::sin(angle) });
			}
		}
	}

	Poly RoundedRect(double a_x, double a_y, double a_w, double a_h, double a_radius)
	{
		constexpr double kQuarter = 1.5707963267948966;
		Poly             poly;
		Arc(poly, a_x + a_w - a_radius, a_y + a_radius, a_radius, -kQuarter);
		Arc(poly, a_x + a_w - a_radius, a_y + a_h - a_radius, a_radius, 0.0);
		Arc(poly, a_x + a_radius, a_y + a_h - a_radius, a_radius, kQuarter);
		Arc(poly, a_x + a_radius, a_y + a_radius, a_radius, 2 * kQuarter);
		return poly;
	}

	Poly Circle(double a_cx, double a_cy, double a_radius)
	{
		Poly poly;
		for (int i = 0; i < 72; ++i) {
			const double angle = i * 6.283185307179586 / 72.0;
			poly.push_back({ a_cx + a_radius * std::cos(angle), a_cy + a_radius * std::sin(angle) });
		}
		return poly;
	}

	// ---------------------------------------------------------------------------------------------- sounds

	void PlaySoundNow(const char* a_soundId)
	{
		if (!a_soundId || !Attach()) {
			return;
		}
		Value manager;
		if (!g_movie->GetVariable(&manager, "Shared.AS3.Data.BSUIDataManager") || !manager.IsObject()) {
			return;
		}
		Value data;
		g_movie->CreateObject(&data, nullptr, nullptr, 0);
		if (!data.IsObject()) {
			return;
		}
		data.SetMember("sSoundID", Value(a_soundId));
		data.SetMember("sRTPCName", Value(""));
		data.SetMember("fRTPCValue", Value(0.0));
		Value type;
		g_movie->CreateString(&type, "GlobalFunc_PlayMenuSound");
		Value args[2]{ type, data };
		Value event;
		g_movie->CreateObject(&event, "Shared.AS3.Events.CustomEvent", args, 2);
		if (!event.IsObject()) {
			return;
		}
		Value arg = event;
		manager.Invoke("dispatchEvent", nullptr, &arg, 1);
	}

	// ---------------------------------------------------------------------------------------------- the UI thread

	namespace
	{
		std::mutex& SoundLock()
		{
			static auto* lock = new std::mutex;  // never destroyed: the game may still be running UI frames while the process exits
			return *lock;
		}

		std::vector<std::string>& SoundQueue()
		{
			static auto* queue = new std::vector<std::string>;
			return *queue;
		}

		// The game calls UI::AdvanceActiveMenus twice per frame's UI update (1.16.244); both calls get our callback.
		constexpr std::size_t kAdvanceMenusSites[2] = { 0x1890E88, 0x1890F01 };

		using AdvanceMenusFn = void (*)(void*, void*, void*);
		AdvanceMenusFn   g_advanceMenus[2]{};
		UiThreadCallback g_uiCallback = nullptr;
		std::atomic_bool g_uiFaulted{ false };

		void RunUiCallbacks()
		{
			using Clock = std::chrono::steady_clock;
			static const auto    start = Clock::now();
			static auto          windowStart = start;
			static std::uint64_t windowCalls = 0;
			static std::int64_t  windowMicros = 0;
			static std::int64_t  windowWorst = 0;
			static int           reports = 0;
			if (!g_uiCallback || g_uiFaulted.load()) {
				return;
			}
			const auto began = Clock::now();
			// The cost of our UI work is measured and logged (first after 10 s, then every minute), so "is the mod slowing the game?" has a number.
			if (began - windowStart > std::chrono::seconds(reports == 0 ? 10 : 60) && windowCalls > 0 && reports < 30) {
				std::ostringstream thread;
				thread << std::this_thread::get_id();
				REX::INFO("UI thread hook: {} calls in {} s on thread {}; our work took {} us on average, {} us at worst", windowCalls,
					std::chrono::duration_cast<std::chrono::seconds>(began - windowStart).count(), thread.str(), windowMicros / static_cast<std::int64_t>(windowCalls), windowWorst);
				++reports;
				windowStart = began;
				windowCalls = 0;
				windowMicros = 0;
				windowWorst = 0;
			}
			const bool ok = Guarded("ui thread", [] {
				g_uiCallback();
				std::vector<std::string> sounds;
				{
					std::scoped_lock lock{ SoundLock() };
					sounds.swap(SoundQueue());
				}
				for (const auto& sound : sounds) {
					PlaySoundNow(sound.c_str());
				}
				EndFrame();
			});
			const auto micros = std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - began).count();
			++windowCalls;
			windowMicros += micros;
			windowWorst = std::max<std::int64_t>(windowWorst, micros);
			if (!ok) {
				g_uiFaulted = true;
				REX::WARN("The UI thread hook is switched off for this session after a fault");
			}
		}

		template <int N>
		void AdvanceMenusHook(void* a_ui, void* a_arg2, void* a_arg3)
		{
			g_advanceMenus[N](a_ui, a_arg2, a_arg3);
			RunUiCallbacks();
		}
	}

	void PlaySound(const char* a_soundId)
	{
		if (!a_soundId || !*a_soundId) {
			return;
		}
		std::scoped_lock lock{ SoundLock() };
		if (SoundQueue().size() < 32) {
			SoundQueue().emplace_back(a_soundId);
		}
	}

	bool InstallUiThreadHook(UiThreadCallback a_callback)
	{
		if (g_uiCallback) {
			return true;
		}
		for (const auto site : kAdvanceMenusSites) {
			if (*reinterpret_cast<const std::uint8_t*>(REL::Offset(site).address()) != 0xE8) {  // not the call instruction we expect
				REX::WARN("UI thread hook: no call at {:X}; the HUD code stays off", site);
				return false;
			}
		}
		g_uiCallback = a_callback;
		g_advanceMenus[0] = reinterpret_cast<AdvanceMenusFn>(REL::GetTrampoline().write_call<5>(REL::Offset(kAdvanceMenusSites[0]).address(), &AdvanceMenusHook<0>));
		g_advanceMenus[1] = reinterpret_cast<AdvanceMenusFn>(REL::GetTrampoline().write_call<5>(REL::Offset(kAdvanceMenusSites[1]).address(), &AdvanceMenusHook<1>));
		REX::INFO("UI thread hook installed");
		return true;
	}

	// ---------------------------------------------------------------------------------------------- hiding the HUD

	// The hidden elements are remembered by NAME and found again when they are put back, so nothing stale is kept.
	void HideHudChildren()
	{
		Value root;
		if (!Attached() || !HiddenNames().empty() || !GetRoot(root)) {
			return;
		}
		double count = 0;
		if (!Num(root, "numChildren", count)) {
			return;
		}
		for (int i = 0; i < static_cast<int>(count); ++i) {
			Value index(static_cast<double>(i));
			Value child;
			if (!root.Invoke("getChildAt", &child, &index, 1) || !child.IsObject()) {
				continue;
			}
			Value name;
			if (!child.GetMember("name", &name) || !*Str(name)) {
				continue;
			}
			if (std::string_view(Str(name)).starts_with("SLP_UI")) {
				continue;  // our own layers stay
			}
			Value visible;
			if (child.GetMember("visible", &visible) && visible.IsBoolean() && visible.GetBoolean()) {
				child.SetMember("visible", Value(false));
				HiddenNames().emplace_back(Str(name));
			}
		}
	}

	void RestoreHudChildren()
	{
		Value root;
		if (Attached() && GetRoot(root)) {
			for (const auto& name : HiddenNames()) {
				Value child;
				if (FindChild(root, name.c_str(), child)) {
					child.SetMember("visible", Value(true));
				}
			}
		}
		HiddenNames().clear();
	}

	// ---------------------------------------------------------------------------------------------- prompts

	PromptBar ReadPromptBar()
	{
		PromptBar bar;
		if (!Attach()) {
			return bar;
		}
		Value root;
		if (!GetRoot(root)) {
			return bar;
		}
		Value reticle;
		Value clip;
		if (!root.GetMember("Reticle_mc", &reticle) || !reticle.IsObject() || !reticle.GetMember("IndicatorButtonBar_mc", &clip) || !clip.IsObject()) {
			return bar;
		}
		double rx = 0, ry = 0, sx = 1, sy = 1, bx = 0, by = 0, bw = 0, bh = 0;
		Num(reticle, "x", rx);
		Num(reticle, "y", ry);
		Num(reticle, "scaleX", sx);
		Num(reticle, "scaleY", sy);
		Num(clip, "x", bx);
		Num(clip, "y", by);
		Num(clip, "width", bw);
		Num(clip, "height", bh);
		bar.found = true;
		bar.x = rx + bx * sx;
		bar.y = ry + by * sy;
		bar.relX = bx;
		bar.relY = by;
		bar.width = bw * sx;
		bar.height = bh * sy;

		// (The reticle keeps the HUD's focused target as LowFreqTargetData.iInfoTargetIndex, but that member is private: looking it up from
		// outside failed every time, so it is not tried. targetKnown stays false and "a game prompt is visible" stands in for "focused".)

		double count = 0;
		if (!Num(clip, "numChildren", count)) {
			return bar;
		}
		for (int i = 0; i < static_cast<int>(count); ++i) {
			Value index(static_cast<double>(i));
			Value button;
			if (!clip.Invoke("getChildAt", &button, &index, 1) || !button.IsObject()) {
				continue;
			}
			Value visible;
			if (!button.GetMember("visible", &visible) || !visible.IsBoolean() || !visible.GetBoolean()) {
				continue;
			}
			Value ownName;
			if (button.GetMember("name", &ownName) && std::string_view(Str(ownName)) == kPromptButtonName) {
				continue;  // our own button sits in this bar too, but it is not one of the game's prompts
			}
			Value labelClip, labelInstance, labelField, text;
			if (!button.GetMember("Label_mc", &labelClip) || !labelClip.GetMember("LabelInstance_mc", &labelInstance) ||
				!labelInstance.GetMember("Label_tf", &labelField) || !labelField.GetMember("text", &text) || !text.IsString()) {
				continue;
			}
			++bar.visibleButtons;
			std::string label = Str(text);
			bar.labels += (bar.labels.empty() ? "" : ",") + label;
			std::transform(label.begin(), label.end(), label.begin(), [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
			if (label == "MISSION") {
				bar.missionShown = true;
			}
		}
		if (!bar.targetKnown) {
			bar.targetFocused = bar.visibleButtons > 0;  // the focus can't be read: a prompt on screen means something is focused
		}
		return bar;
	}

	// ---------------------------------------------------------------------------------------------- the game's own prompt button

	namespace
	{
		constexpr double kPromptRow = 46.0;  // one prompt row below the game's: the bar is 46 high around a 36 high key cap
		// Where the game's prompts rest while nothing is focused (the bar's authored place in the reticle clip: seen in the HUD dump and the
		// plugin log), and where its single prompt sits inside the bar (the prompts are laid out right-aligned from the bar's origin).
		constexpr double kHomeBarX = 394.0;
		constexpr double kHomeBarY = 324.0;
		constexpr double kHomePromptX = -38.0;
		// Where the plotted-course prompt sits when nothing is focused: the left side of the screen, halfway down (the key cap's top-left corner).
		constexpr double kCoursePromptX = -508.0;
		constexpr double kCoursePromptY = -18.0;

		bool Member(Value& a_parent, const char* a_name, Value& a_out)
		{
			return a_parent.GetMember(a_name, &a_out) && a_out.IsObject();
		}

		// Reticle_mc.IndicatorButtonBar_mc: the game's prompt bar. It follows the targeted marker and holds the game's prompt buttons.
		bool FindPromptBar(Value& a_bar)
		{
			Value root;
			Value reticle;
			return Attached() && GetRoot(root) && Member(root, "Reticle_mc", reticle) && Member(reticle, "IndicatorButtonBar_mc", a_bar);
		}

		// Ours lives in the game's prompt bar while it follows the focused target, else in the reticle clip next to the bar.
		bool FindPromptButton(Value& a_button)
		{
			Value root;
			Value reticle;
			Value bar;
			if (!Attached() || !GetRoot(root) || !Member(root, "Reticle_mc", reticle)) {
				return false;
			}
			return (Member(reticle, "IndicatorButtonBar_mc", bar) && FindChild(bar, kPromptButtonName, a_button)) || FindChild(reticle, kPromptButtonName, a_button);
		}

		// Where the bar keeps the prompt the game shows right now: its last visible button other than ours (the prompts are right-aligned, so
		// the last one is in the column ours joins).
		bool VisibleGamePrompt(Value& a_bar, double& a_x, double& a_y)
		{
			double count = 0;
			bool   found = false;
			if (!Num(a_bar, "numChildren", count)) {
				return false;
			}
			for (int i = 0; i < static_cast<int>(count); ++i) {
				Value index(static_cast<double>(i));
				Value child, visible, name;
				if (!a_bar.Invoke("getChildAt", &child, &index, 1) || !child.IsObject()) {
					continue;
				}
				if (!child.GetMember("visible", &visible) || !visible.IsBoolean() || !visible.GetBoolean()) {
					continue;
				}
				if (child.GetMember("name", &name) && std::string_view(Str(name)) == kPromptButtonName) {
					continue;
				}
				double x = 0, y = 0;
				if (Num(child, "x", x) && Num(child, "y", y)) {
					a_x = x;
					a_y = y;
					found = true;
				}
			}
			return found;
		}

		// One button's measurements for the log (the key cap, the label and the plate behind them).
		std::string DescribePrompt(Value& a_button)
		{
			double x = 0, y = 0, alpha = 1, keyW = 0, keyX = 0, labelInstX = 0, labelX = 0, labelW = 0, plateBase = 0, plateX = 0, plateW = 0;
			Value  frame, text, pc, pcInstance, outline, label, labelInstance, labelField, plate, plateShape;
			Num(a_button, "x", x);
			Num(a_button, "y", y);
			Num(a_button, "alpha", alpha);
			std::string frameName;
			if (a_button.GetMember("currentLabel", &frame)) {
				frameName = Str(frame);
			}
			std::string labelText;
			if (Member(a_button, "PCButton_mc", pc) && Member(pc, "ButtonInstance_mc", pcInstance) && Member(pcInstance, "Outline_mc", outline)) {
				Num(outline, "width", keyW);
				Num(outline, "x", keyX);
			}
			if (Member(a_button, "Label_mc", label) && Member(label, "LabelInstance_mc", labelInstance) && Member(labelInstance, "Label_tf", labelField)) {
				Num(labelInstance, "x", labelInstX);
				Num(labelField, "x", labelX);
				Num(labelField, "width", labelW);
				if (labelField.GetMember("text", &text)) {
					labelText = Str(text);
				}
			}
			if (Member(a_button, "ButtonBackground_mc", plate) && Member(plate, "ButtonBackgroundResizable_mc", plateShape)) {
				Num(plate, "x", plateBase);
				Num(plateShape, "x", plateX);
				Num(plateShape, "width", plateW);
			}
			return std::format("'{}' at ({:.1f},{:.1f}) alpha {:.2f} frame '{}' | key outline x {:.1f} w {:.1f} | label instance x {:.1f}, field x {:.1f} w {:.1f} | plate base {:.1f}, x {:.1f} w {:.1f}",
				labelText, x, y, alpha, frameName, keyX, keyW, labelInstX, labelX, labelW, plateBase, plateX, plateW);
		}
	}

	bool PromptButtonEnsure(bool a_follow, bool* a_created)
	{
		if (a_created) {
			*a_created = false;
		}
		Value root, reticle, bar;
		if (!Attach() || !GetRoot(root) || !Member(root, "Reticle_mc", reticle) || !Member(reticle, "IndicatorButtonBar_mc", bar)) {
			return false;
		}
		Value button;
		const bool inBar = FindChild(bar, kPromptButtonName, button);
		const bool inReticle = !inBar && FindChild(reticle, kPromptButtonName, button);
		Value      parent = a_follow ? bar : reticle;
		if (!inBar && !inReticle) {
			Value made;
			g_movie->CreateObject(&made, "HoldButton", nullptr, 0);
			if (!made.IsObject()) {
				return false;  // this game version has no such class
			}
			made.SetMember("name", Value(kPromptButtonName));
			made.SetMember("mouseEnabled", Value(false));
			made.SetMember("mouseChildren", Value(false));
			Value arg = made;
			parent.Invoke("addChild", nullptr, &arg, 1);
			button = made;
			if (a_created) {
				*a_created = true;
			}
		} else if (inBar != a_follow) {
			Value arg = button;
			parent.Invoke("addChild", nullptr, &arg, 1);  // a display object has one parent: this moves it
		}
		double px = 0.0;
		double py = 0.0;
		const bool seen = VisibleGamePrompt(bar, px, py);
		if (a_follow) {
			// A child of the game's bar: it moves with the bar, which follows the focused target. The bar lays its own prompt out away from
			// its origin, so ours takes the same column and sits one row lower. With no game prompt shown it keeps the last place.
			static double s_x = 0.0;
			static double s_y = 0.0;
			if (seen) {
				s_x = px;
				s_y = py;
			}
			button.SetMember("x", Value(s_x));
			button.SetMember("y", Value(s_y + kPromptRow));
		} else if (seen) {
			// Nothing is focused but the game shows a prompt (the bar rests where it last was): join it, one row lower.
			double bx = kHomeBarX;
			double by = kHomeBarY;
			Num(bar, "x", bx);
			Num(bar, "y", by);
			button.SetMember("x", Value(bx + px));
			button.SetMember("y", Value(by + py + kPromptRow));
		} else {
			// Nothing is focused and the game shows nothing: the place its prompts rest at, first row.
			button.SetMember("x", Value(kCoursePromptX));
			button.SetMember("y", Value(kCoursePromptY));
		}
		return true;
	}

	void PromptButtonTexts(const std::string& a_key, const std::string& a_label, bool a_blocked)
	{
		Value button;
		if (!FindPromptButton(button)) {
			return;
		}
		// The game's own methods size and align the button's parts (the key cap, its hold ring and underline follow the key text; the label
		// is right-aligned against the key), exactly as for its own prompts. Setting the text fields alone leaves the key cap at full width.
		double keyWidth = 36.0;
		Value  pc, pcInstance;
		if (Member(button, "PCButton_mc", pc) && Member(pc, "ButtonInstance_mc", pcInstance)) {
			pcInstance.SetMember("visible", Value(true));
			Value key(a_key.c_str());
			pcInstance.Invoke("SetText", nullptr, &key, 1);
			Value outline;
			if (Member(pcInstance, "Outline_mc", outline)) {
				Num(outline, "width", keyWidth);
			}
		}
		Value console, consoleInstance;
		if (Member(button, "ConsoleButton_mc", console) && Member(console, "ButtonInstance_mc", consoleInstance)) {
			consoleInstance.SetMember("visible", Value(false));  // the keyboard key cap, not the controller glyph
		}
		Value label, labelInstance, labelField;
		if (Member(button, "Label_mc", label) && Member(label, "LabelInstance_mc", labelInstance) && Member(labelInstance, "Label_tf", labelField)) {
			static double defaultColor = -1.0;  // the game's own label colour, read once before we ever change it
			if (defaultColor < 0.0) {
				Num(labelField, "textColor", defaultColor);
			}
			labelField.SetMember("text", Value(a_label.c_str()));
			labelField.SetMember("textColor", Value(a_blocked ? static_cast<double>(0xFF3A2A) : defaultColor));
			labelInstance.Invoke("AlignClips", nullptr, nullptr, 0);
			// The plate behind the label and key (it only shows while the button animates) is sized by the game's rule: it spans the label
			// and the key cap with 2 to spare on each side.
			double plateBase = 0, instanceX = 0, fieldX = 0;
			Num(labelInstance, "x", instanceX);
			Num(labelField, "x", fieldX);
			Value plate, plateShape;
			if (Member(button, "ButtonBackground_mc", plate) && Member(plate, "ButtonBackgroundResizable_mc", plateShape)) {
				Num(plate, "x", plateBase);
				const double left = instanceX + fieldX;
				plateShape.SetMember("x", Value(left - plateBase - 2.0));
				plateShape.SetMember("width", Value(keyWidth - left + 4.0));
			}
		}
	}

	void LogPromptLayout(const char* a_why)
	{
		Value root, reticle, bar;
		if (!Attach() || !GetRoot(root) || !Member(root, "Reticle_mc", reticle) || !Member(reticle, "IndicatorButtonBar_mc", bar)) {
			return;
		}
		double x = 0, y = 0, w = 0, h = 0, count = 0;
		Num(bar, "x", x);
		Num(bar, "y", y);
		Num(bar, "width", w);
		Num(bar, "height", h);
		Num(bar, "numChildren", count);
		const auto focus = ReadPromptBar();
		REX::INFO("Prompt layout ({}): bar at ({:.1f},{:.1f}) size {:.0f}x{:.0f}, {} children, focused target index {}", a_why, x, y, w, h,
			static_cast<int>(count), focus.infoTargetIndex);
		if (Value inReticle; FindChild(reticle, kPromptButtonName, inReticle)) {
			REX::INFO("  ours (in the reticle clip): {}", DescribePrompt(inReticle));
		}
		for (int i = 0; i < static_cast<int>(count); ++i) {
			Value index(static_cast<double>(i));
			Value child, visible, name;
			if (!bar.Invoke("getChildAt", &child, &index, 1) || !child.IsObject()) {
				continue;
			}
			const bool shown = child.GetMember("visible", &visible) && visible.IsBoolean() && visible.GetBoolean();
			const bool ours = child.GetMember("name", &name) && std::string_view(Str(name)) == kPromptButtonName;
			if (shown || ours) {
				REX::INFO("  {} {}: {}", ours ? "ours" : "game", shown ? "visible" : "hidden", DescribePrompt(child));
			}
		}
	}

	void PromptButtonShow(bool a_show)
	{
		Value button;
		if (FindPromptButton(button)) {
			button.SetMember("visible", Value(a_show));
		}
	}

	void PromptButtonPlay(const char* a_frameLabel)
	{
		Value button;
		if (FindPromptButton(button)) {
			Value frame(a_frameLabel);
			button.Invoke("gotoAndPlay", nullptr, &frame, 1);
		}
	}

	void PromptButtonReset()
	{
		Value button;
		if (FindPromptButton(button)) {
			Value frame(1.0);
			button.Invoke("gotoAndStop", nullptr, &frame, 1);
		}
	}

	void PromptButtonHold(bool a_holding)
	{
		Value button, pc, pcInstance, anim;
		if (FindPromptButton(button) && Member(button, "PCButton_mc", pc) && Member(pc, "ButtonInstance_mc", pcInstance) && Member(pcInstance, "HoldAnim_mc", anim)) {
			Value frame(a_holding ? "StartHold" : "Idle");
			anim.Invoke(a_holding ? "gotoAndPlay" : "gotoAndStop", nullptr, &frame, 1);
		}
	}

	int SweepNamed(const char* a_name)
	{
		const auto ui = RE::UI::GetSingleton();
		if (!ui) {
			return 0;
		}
		int removed = 0;
		for (const auto menuName : { "SpaceshipHudMenu", "HUDMenu" }) {
			const auto menu = ui->GetMenu(menuName);
			const auto movie = MovieOf(menu.get());
			if (!menu || !movie) {
				continue;
			}
			Value       root;
			const char* path = menu->GetRootPath();
			Value       leftover;
			if (movie->GetVariable(&root, path && *path ? path : "root") && root.IsObject()) {
				if (FindChild(root, a_name, leftover)) {
					Value arg = leftover;
					root.Invoke("removeChild", nullptr, &arg, 1);
					++removed;
				}
				Value reticle;  // the game-class prompt button lives inside the game's prompt bar in the reticle clip
				Value inReticle;
				Value bar;
				Value inBar;
				if (root.GetMember("Reticle_mc", &reticle) && reticle.IsObject()) {
					if (FindChild(reticle, a_name, inReticle)) {
						Value arg = inReticle;
						reticle.Invoke("removeChild", nullptr, &arg, 1);
						++removed;
					}
					if (reticle.GetMember("IndicatorButtonBar_mc", &bar) && bar.IsObject() && FindChild(bar, a_name, inBar)) {
						Value arg = inBar;
						bar.Invoke("removeChild", nullptr, &arg, 1);
						++removed;
					}
				}
			}
		}
		return removed;
	}

	// ---------------------------------------------------------------------------------------------- debugging

	namespace
	{
		void DumpNode(Value& a_node, int a_depth, int a_maxDepth, int a_maxLines, int& a_lines, std::string& a_out)
		{
			if (a_lines >= a_maxLines) {
				return;
			}
			Value  name, cls, label, text;
			double x = 0, y = 0, w = 0, h = 0, alpha = 1;
			Value  visible;
			a_node.GetMember("name", &name);
			Num(a_node, "x", x);
			Num(a_node, "y", y);
			Num(a_node, "width", w);
			Num(a_node, "height", h);
			Num(a_node, "alpha", alpha);
			a_node.GetMember("visible", &visible);
			std::string extra;
			if (a_node.GetMember("currentLabel", &label) && *Str(label)) {
				extra += std::format(" label={}", Str(label));
			}
			if (a_node.GetMember("text", &text) && *Str(text)) {
				std::string clean = Str(text);
				std::replace_if(clean.begin(), clean.end(), [](char c) { return static_cast<unsigned char>(c) < 0x20; }, ' ');
				extra += std::format(" text=\"{}\"", clean.substr(0, 60));
			}
			{
				Value type;
				if (a_node.Invoke("toString", &type) && *Str(type)) {
					extra += std::format(" type={}", Str(type));
				}
			}
			a_out += std::format("{:{}}{} [{} x={:.0f} y={:.0f} w={:.0f} h={:.0f} a={:.2f}{}]{}\n", "", a_depth * 2,
				*Str(name) ? Str(name) : "?", visible.IsBoolean() && visible.GetBoolean() ? "vis" : "hid", x, y, w, h, alpha, "", extra);
			++a_lines;
			if (a_depth >= a_maxDepth) {
				return;
			}
			double count = 0;
			if (!Num(a_node, "numChildren", count)) {
				return;
			}
			for (int i = 0; i < static_cast<int>(count) && a_lines < a_maxLines; ++i) {
				Value index(static_cast<double>(i));
				Value child;
				if (a_node.Invoke("getChildAt", &child, &index, 1) && child.IsObject()) {
					DumpNode(child, a_depth + 1, a_maxDepth, a_maxLines, a_lines, a_out);
				}
			}
		}
	}

	namespace
	{
		struct LabelsVisitor final : public Value::ArrayVisitor
		{
			std::string out;
			void Visit(std::uint32_t, const Value& a_value) override
			{
				Value name;
				double frame = 0;
				a_value.GetMember("name", &name);
				Num(a_value, "frame", frame);
				out += std::format(" {}@{:.0f}", Str(name), frame);
			}
		};

		std::string FrameLabels(const char* a_what, Value& a_clip)
		{
			Value labels;
			double frames = 0, current = 0;
			Num(a_clip, "totalFrames", frames);
			Num(a_clip, "currentFrame", current);
			LabelsVisitor visitor;
			if (a_clip.GetMember("currentLabels", &labels) && labels.IsArray()) {
				labels.VisitElements(&visitor);
			}
			return std::format("{}: {:.0f} frame(s), at {:.0f}, labels:{}\n", a_what, frames, current, visitor.out.empty() ? " none" : visitor.out);
		}
	}

	std::string ProbeButtonClass()
	{
		std::string out;
		Value       root;
		Value       reticle;
		Value       bar;
		if (!Attach() || !GetRoot(root) || !root.GetMember("Reticle_mc", &reticle) || !reticle.GetMember("IndicatorButtonBar_mc", &bar)) {
			return "no prompt bar\n";
		}
		Value index(4.0);
		Value mission;
		if (bar.Invoke("getChildAt", &mission, &index, 1) && mission.IsObject()) {
			out += FrameLabels("vanilla Mission button (HoldButton)", mission);
			Value pc, pcInstance, anim;
			if (mission.GetMember("PCButton_mc", &pc) && pc.GetMember("ButtonInstance_mc", &pcInstance) && pcInstance.GetMember("HoldAnim_mc", &anim)) {
				out += FrameLabels("  key hold animation", anim);
			}
			Value label;
			Value labelInstance;
			Value labelField;
			if (mission.GetMember("Label_mc", &label) && label.GetMember("LabelInstance_mc", &labelInstance) && labelInstance.GetMember("Label_tf", &labelField)) {
				out += std::format("  label text field found, text '{}'\n", [&] { Value t; labelField.GetMember("text", &t); return std::string(Str(t)); }());
			}
		}
		// can we make one of our own?
		for (const char* className : { "HoldButton", "BasicButton", "ButtonBarComponent" }) {
			Value made;
			g_movie->CreateObject(&made, className, nullptr, 0);
			Value type;
			double children = -1;
			if (made.IsObject()) {
				made.Invoke("toString", &type);
				Num(made, "numChildren", children);
			}
			out += std::format("CreateObject({}): {} {} numChildren={:.0f}\n", className, made.IsObject() ? "object" : "FAILED", Str(type), children);
			if (made.IsObject()) {
				out += FrameLabels(std::format("  new {}", className).c_str(), made);
			}
		}
		return out;
	}

	std::string DumpTree(int a_maxDepth, int a_maxLines)
	{
		if (!Attach()) {
			return "no HUD attached\n";
		}
		std::string out = std::format("menu {}\n", g_menuName);
		int         lines = 0;
		Value root;
		if (GetRoot(root)) {
			DumpNode(root, 0, a_maxDepth, a_maxLines, lines, out);
		}
		return out;
	}
}
