#include "render.h"

#include <algorithm>
#include <cmath>
#include <objidl.h>
#include <string>
#include <vector>
#include <gdiplus.h>

using namespace Gdiplus;

namespace
{
	ULONG_PTR g_gdiplusToken = 0;

	constexpr int kMainR = 255, kMainG = 112, kMainB = 8;      // AstroNAV theme orange FF7A1A
	constexpr int kGoldR = 255, kGoldG = 200, kGoldB = 60;     // AstroNAV warn colour FFC83C

	Color Main(int a = 255) { return Color(static_cast<BYTE>(a), kMainR, kMainG, kMainB); }
	Color Gold(int a = 255) { return Color(static_cast<BYTE>(a), kGoldR, kGoldG, kGoldB); }
	Color Hot(int a = 255) { return Color(static_cast<BYTE>(a), 255, 238, 205); }          // near-white warm core

	void RoundRect(GraphicsPath& p, float x, float y, float w, float h, float r)
	{
		const float d = r * 2;
		p.AddArc(x, y, d, d, 180, 90);
		p.AddArc(x + w - d, y, d, d, 270, 90);
		p.AddArc(x + w - d, y + h - d, d, d, 0, 90);
		p.AddArc(x, y + h - d, d, d, 90, 90);
		p.CloseFigure();
	}

	Color Lift(Color c, float k)   // blend towards a bright warm white
	{
		auto m = [&](int v, int t) { return static_cast<BYTE>(v + (t - v) * k); };
		return Color(c.GetA(), m(c.GetR(), 255), m(c.GetG(), 235), m(c.GetB(), 190));
	}

	// bloom: many widening low-alpha strokes that pile up (bright near the line, fading out), then a saturated line with a hot thin core
	void GlowPath(Graphics& g, const GraphicsPath& p, Color core, float width, float spread, int layers, int peakAlpha)
	{
		spread *= 1.25f;
		width = (std::max)(1.0f, width * 0.4f);
		layers = layers * 2;
		for (int i = layers; i >= 1; --i) {
			const float t = static_cast<float>(i) / layers;
			const float a = peakAlpha * 0.34f * std::pow(1.0f - t, 1.7f) + 3;
			Pen pen(Color(static_cast<BYTE>((std::min)(200.0f, a)), core.GetR(), core.GetG(), core.GetB()), width + spread * t);
			pen.SetLineJoin(LineJoinRound);
			pen.SetStartCap(LineCapRound);
			pen.SetEndCap(LineCapRound);
			g.DrawPath(&pen, &p);
		}
		Pen crisp(core, width);
		crisp.SetLineJoin(LineJoinRound);
		crisp.SetStartCap(LineCapRound);
		crisp.SetEndCap(LineCapRound);
		g.DrawPath(&crisp, &p);
		Pen hot(Lift(core, 0.55f), (std::max)(1.0f, width * 0.45f));
		hot.SetLineJoin(LineJoinRound);
		hot.SetStartCap(LineCapRound);
		hot.SetEndCap(LineCapRound);
		g.DrawPath(&hot, &p);
	}

	void GlowText(Graphics& g, const wchar_t* text, float size, bool bold, RectF box, Color core, StringAlignment align, float spacingGlow = 1.0f)
	{
		FontFamily fam(L"Segoe UI");
		GraphicsPath path;
		StringFormat fmt;
		fmt.SetAlignment(align);
		fmt.SetLineAlignment(StringAlignmentCenter);
		path.AddString(text, -1, &fam, FontStyleRegular, size, box, &fmt);
		for (int i = 12; i >= 1; --i) {
			const float t = static_cast<float>(i) / 12;
			Pen pen(Color(static_cast<BYTE>(34 * std::pow(1.0f - t, 1.5f) + 2), core.GetR(), core.GetG(), core.GetB()), (0.8f + 8.0f * t) * spacingGlow);
			pen.SetLineJoin(LineJoinRound);
			g.DrawPath(&pen, &path);
		}
		SolidBrush fill(Lift(core, 0.35f));
		g.FillPath(&fill, &path);
	}

	void PrepareGraphics(Graphics& g)
	{
		g.SetSmoothingMode(SmoothingModeAntiAlias);
		g.SetTextRenderingHint(TextRenderingHintAntiAlias);
		g.SetCompositingMode(CompositingModeSourceOver);
		g.SetCompositingQuality(CompositingQualityHighQuality);
	}

	std::wstring Wide(const std::string& s)
	{
		return std::wstring(s.begin(), s.end());
	}
}

void Render::Init()
{
	if (g_gdiplusToken == 0) {
		GdiplusStartupInput in;
		GdiplusStartup(&g_gdiplusToken, &in, nullptr);
	}
}

bool Render::CreateSurface(Surface& a_s, int a_w, int a_h)
{
	DestroySurface(a_s);
	BITMAPINFO bi{};
	bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
	bi.bmiHeader.biWidth = a_w;
	bi.bmiHeader.biHeight = -a_h;   // top-down
	bi.bmiHeader.biPlanes = 1;
	bi.bmiHeader.biBitCount = 32;
	bi.bmiHeader.biCompression = BI_RGB;
	const HDC screen = GetDC(nullptr);
	a_s.dc = CreateCompatibleDC(screen);
	a_s.bmp = CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &a_s.bits, nullptr, 0);
	ReleaseDC(nullptr, screen);
	if (!a_s.bmp || !a_s.dc) {
		DestroySurface(a_s);
		return false;
	}
	SelectObject(a_s.dc, a_s.bmp);
	a_s.w = a_w;
	a_s.h = a_h;
	return true;
}

void Render::DestroySurface(Surface& a_s)
{
	if (a_s.dc) { DeleteDC(a_s.dc); }
	if (a_s.bmp) { DeleteObject(a_s.bmp); }
	a_s = Surface{};
}

void Render::Present(HWND a_wnd, Surface& a_s, int a_x, int a_y)
{
	if (!a_wnd || !a_s.dc) { return; }
	POINT pos{ a_x, a_y }, src{ 0, 0 };
	SIZE  size{ a_s.w, a_s.h };
	BLENDFUNCTION bf{ AC_SRC_OVER, 0, 255, AC_SRC_ALPHA };
	const HDC screen = GetDC(nullptr);
	UpdateLayeredWindow(a_wnd, screen, &pos, &size, a_s.dc, &src, 0, &bf, ULW_ALPHA);
	ReleaseDC(nullptr, screen);
}

void Render::DrawKeys(Surface& a_s, const char a_seq[4], int a_step, float a_time)
{
	if (!a_s.bits) { return; }
	Bitmap bmp(a_s.w, a_s.h, a_s.w * 4, PixelFormat32bppPARGB, static_cast<BYTE*>(a_s.bits));
	Graphics g(&bmp);
	PrepareGraphics(g);
	g.Clear(Color(0, 0, 0, 0));

	const float W = static_cast<float>(a_s.w), H = static_cast<float>(a_s.h);
	const float pulse = 0.5f + 0.5f * std::sin(a_time * 5.0f);

	GlowText(g, L"GRAV DRIVE SPOOL-UP", 22.0f, true, RectF(0, 6, W, 34), Main(), StringAlignmentCenter);

	const float box = 84.0f, gap = 22.0f, total = 4 * box + 3 * gap, x0 = (W - total) / 2, y0 = 58.0f;
	for (int i = 0; i < 4; ++i) {
		const float x = x0 + i * (box + gap);
		const bool done = i < a_step, now = i == a_step;
		GraphicsPath p;
		RoundRect(p, x, y0, box, box, 8.0f);
		SolidBrush back(done ? Main(38) : Color(22, 0, 0, 0));
		g.FillPath(&back, &p);
		if (done) {
			SolidBrush wash(Main(14));
			g.FillPath(&wash, &p);
		}
		const Color edge = now ? Gold(255) : (done ? Main(255) : Main(150));
		GlowPath(g, p, edge, now ? 3.4f : 2.2f, now ? (16.0f + 10.0f * pulse) : 12.0f, 7, now ? 150 : (done ? 110 : 60));
		const char c = a_seq[i];
			wchar_t s[2] = { c == 'U' ? static_cast<wchar_t>(0x2191) : c == 'D' ? static_cast<wchar_t>(0x2193) : c == 'L' ? static_cast<wchar_t>(0x2190) : static_cast<wchar_t>(0x2192), 0 };
		GlowText(g, s, 46.0f, true, RectF(x, y0 - 2, box, box), now ? Hot() : (done ? Gold() : Main(235)), StringAlignmentCenter, now ? 1.4f : 1.0f);
	}
	GlowText(g, L"wrong key = new sequence   |   Backspace = skip", 15.0f, false, RectF(0, y0 + box + 14, W, 24), Main(190), StringAlignmentCenter, 0.6f);
}

void Render::DrawTrack(Surface& a_s, const TrackView& v, float a_time)
{
	if (!a_s.bits) { return; }
	Bitmap bmp(a_s.w, a_s.h, a_s.w * 4, PixelFormat32bppPARGB, static_cast<BYTE*>(a_s.bits));
	Graphics g(&bmp);
	PrepareGraphics(g);
	g.Clear(Color(0, 0, 0, 0));
	const float W = static_cast<float>(a_s.w), H = static_cast<float>(a_s.h);
	const float pulse = 0.5f + 0.5f * std::sin(a_time * 6.0f);

	// capture ring around the target
	{
		GraphicsPath p;
		p.AddEllipse(v.tx - v.hitRadius, v.ty - v.hitRadius, v.hitRadius * 2.0f, v.hitRadius * 2.0f);
		GlowPath(g, p, v.onTarget ? Gold() : Main(150), v.onTarget ? 2.6f : 1.6f, v.onTarget ? 18.0f : 10.0f, 7, v.onTarget ? 130 : 55);
	}
	// the target: glowing ring + bright core
	{
		GraphicsPath ring;
		ring.AddEllipse(v.tx - 22.0f, v.ty - 22.0f, 44.0f, 44.0f);
		GlowPath(g, ring, Main(), 3.0f, 22.0f + 8.0f * pulse, 8, 170);
		SolidBrush core(Hot(200));
		g.FillEllipse(&core, v.tx - 7, v.ty - 7, 14.0f, 14.0f);
		GraphicsPath dot;
		dot.AddEllipse(v.tx - 7.0f, v.ty - 7.0f, 14.0f, 14.0f);
		GlowPath(g, dot, Gold(), 1.0f, 14.0f, 5, 120);
	}
	// reticle: gold crosshair with a ring
	{
		const Color c = v.onTarget ? Hot() : Gold();
		GraphicsPath cross;
		cross.StartFigure(); cross.AddLine(v.rx - 30, v.ry, v.rx - 11, v.ry);
		cross.StartFigure(); cross.AddLine(v.rx + 11, v.ry, v.rx + 30, v.ry);
		cross.StartFigure(); cross.AddLine(v.rx, v.ry - 30, v.rx, v.ry - 11);
		cross.StartFigure(); cross.AddLine(v.rx, v.ry + 11, v.rx, v.ry + 30);
		GlowPath(g, cross, c, 3.0f, 14.0f, 6, 140);
		GraphicsPath ring;
		ring.AddEllipse(v.rx - 14.0f, v.ry - 14.0f, 28.0f, 28.0f);
		GlowPath(g, ring, c, 2.4f, 12.0f, 6, 130);
	}
	// title, thin progress bar, hint
	GlowText(g, v.locked ? L"SIGNAL LOCKED" : L"TRACK THE SIGNAL", 24.0f, true, RectF(0, H - 92, W, 32), v.locked ? Gold() : Main(), StringAlignmentCenter);
	{
		const float bw = 380.0f, bx = (W - bw) / 2, by = H - 52.0f, bh = 8.0f;
		GraphicsPath track;
		RoundRect(track, bx, by, bw, bh, 4.0f);
		SolidBrush back(Color(40, 0, 0, 0));
		g.FillPath(&back, &track);
		Pen outline(Main(140), 1.2f);
		g.DrawPath(&outline, &track);
		if (v.progress > 0.002f) {
			GraphicsPath fillp;
			RoundRect(fillp, bx, by, (std::max)(8.0f, bw * v.progress), bh, 4.0f);
			SolidBrush fb(v.onTarget ? Gold(70) : Main(60));
			GlowPath(g, fillp, v.onTarget ? Gold() : Main(), 1.0f, 12.0f, 5, 130);
			g.FillPath(&fb, &fillp);
		}
	}
	const std::wstring hint = L"input: " + Wide(v.device) + L"   |   Backspace = skip";
	GlowText(g, hint.c_str(), 15.0f, false, RectF(0, H - 34, W, 22), Main(190), StringAlignmentCenter, 0.6f);
}

bool Render::SavePng(Surface& a_s, const wchar_t* a_path, const wchar_t* a_backgroundPng)
{
	Bitmap layer(a_s.w, a_s.h, a_s.w * 4, PixelFormat32bppPARGB, static_cast<BYTE*>(a_s.bits));
	Bitmap out(a_s.w, a_s.h, PixelFormat32bppARGB);
	Graphics g(&out);
	g.SetSmoothingMode(SmoothingModeAntiAlias);
	if (a_backgroundPng) {
		Bitmap bg(a_backgroundPng);
		if (bg.GetLastStatus() == Ok) { g.DrawImage(&bg, 0, 0, a_s.w, a_s.h); }
	}
	g.DrawImage(&layer, 0, 0, a_s.w, a_s.h);
	UINT num = 0, size = 0;
	GetImageEncodersSize(&num, &size);
	std::vector<BYTE> buf(size);
	auto* enc = reinterpret_cast<ImageCodecInfo*>(buf.data());
	GetImageEncoders(num, size, enc);
	CLSID png{};
	for (UINT i = 0; i < num; ++i) {
		if (wcscmp(enc[i].MimeType, L"image/png") == 0) { png = enc[i].Clsid; }
	}
	return out.Save(a_path, &png, nullptr) == Ok;
}
