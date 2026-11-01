// Preview tool: draws both minigame overlays with the REAL plugin renderer over a mock cockpit/space background and saves PNGs (no game needed).
// Usage: qte_preview.exe <out folder>
#include <windows.h>
#include <objidl.h>
#include <gdiplus.h>

#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

#include "../src/render.h"

using namespace Gdiplus;

static CLSID PngClsid()
{
	UINT num = 0, size = 0;
	GetImageEncodersSize(&num, &size);
	std::vector<BYTE> buf(size);
	auto* enc = reinterpret_cast<ImageCodecInfo*>(buf.data());
	GetImageEncoders(num, size, enc);
	CLSID c{};
	for (UINT i = 0; i < num; ++i) {
		if (wcscmp(enc[i].MimeType, L"image/png") == 0) { c = enc[i].Clsid; }
	}
	return c;
}

// dark blue space with stars, a planet limb and a faint cockpit frame, only to judge colours and glow
static void Background(Graphics& g, int W, int H)
{
	LinearGradientBrush sky(Point(0, 0), Point(0, H), Color(255, 4, 8, 20), Color(255, 12, 22, 44));
	g.FillRectangle(&sky, 0, 0, W, H);
	unsigned s = 12345;
	auto rnd = [&]() { s = s * 1664525u + 1013904223u; return (s >> 8) / 16777216.0f; };
	for (int i = 0; i < 420; ++i) {
		const int a = 60 + static_cast<int>(rnd() * 190);
		SolidBrush b(Color(static_cast<BYTE>(a), 220, 230, 255));
		const float sz = 1.0f + rnd() * 1.8f;
		g.FillEllipse(&b, rnd() * W, rnd() * H * 0.9f, sz, sz);
	}
	GraphicsPath planet;
	planet.AddEllipse(static_cast<float>(W) * 0.55f, static_cast<float>(H) * 0.95f, static_cast<float>(W) * 0.9f, static_cast<float>(W) * 0.9f);
	PathGradientBrush pg(&planet);
	pg.SetCenterColor(Color(255, 40, 70, 120));
	Color edge[1] = { Color(255, 8, 14, 30) };
	int   n = 1;
	pg.SetSurroundColors(edge, &n);
	g.FillPath(&pg, &planet);
	// ship hud-like bits so the orange can be judged against something
	Pen hud(Color(150, 255, 122, 26), 2.0f);
	g.DrawLine(&hud, 80, H - 120, 380, H - 120);
	g.DrawLine(&hud, W - 380, H - 120, W - 80, H - 120);
	Pen cockpit(Color(255, 9, 12, 20), 90.0f);
	g.DrawRectangle(&cockpit, -30, -30, W + 60, H + 60);
}

int wmain(int argc, wchar_t** argv)
{
	const std::wstring outDir = argc > 1 ? argv[1] : L".";
	Render::Init();
	const int W = 1920, H = 1080;
	const CLSID png = PngClsid();

	// 1) the four keys
	{
		Bitmap out(W, H, PixelFormat32bppARGB);
		Graphics g(&out);
		g.SetSmoothingMode(SmoothingModeAntiAlias);
		Background(g, W, H);
		Render::Surface s;
		Render::CreateSurface(s, 640, 200);
		const char seq[4] = { 'U', 'R', 'D', 'L' };
		Render::DrawKeys(s, seq, 2, 0.4f);   // two keys done, third is the current one
		Bitmap layer(s.w, s.h, s.w * 4, PixelFormat32bppPARGB, static_cast<BYTE*>(s.bits));
		g.DrawImage(&layer, (W - s.w) / 2, static_cast<int>(H * 0.58f));
		out.Save((outDir + L"\\preview_keys.png").c_str(), &png, nullptr);
		Render::DestroySurface(s);
	}
	// 2) tracking, reticle on the target
	for (int variant = 0; variant < 2; ++variant) {
		Bitmap out(W, H, PixelFormat32bppARGB);
		Graphics g(&out);
		g.SetSmoothingMode(SmoothingModeAntiAlias);
		Background(g, W, H);
		const int ww = static_cast<int>(W * 0.80f), wh = static_cast<int>(H * 0.72f);
		Render::Surface s;
		Render::CreateSurface(s, ww, wh);
		Render::TrackView v;
		v.tx = ww * 0.58f;
		v.ty = wh * 0.40f;
		v.hitRadius = 95;
		if (variant == 0) { v.rx = v.tx + 22; v.ry = v.ty - 18; v.onTarget = true; v.progress = 0.55f; }
		else { v.rx = v.tx - 250; v.ry = v.ty + 120; v.onTarget = false; v.progress = 0.30f; }
		v.device = "joystick (Y inverted)";
		Render::DrawTrack(s, v, 0.7f);
		Bitmap layer(s.w, s.h, s.w * 4, PixelFormat32bppPARGB, static_cast<BYTE*>(s.bits));
		g.DrawImage(&layer, (W - s.w) / 2, (H - s.h) / 2);
		out.Save((outDir + (variant == 0 ? L"\\preview_track_on.png" : L"\\preview_track_off.png")).c_str(), &png, nullptr);
		Render::DestroySurface(s);
	}
	std::printf("saved previews\n");
	return 0;
}
