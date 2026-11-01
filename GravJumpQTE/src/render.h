#pragma once
// Shared drawing for both minigames: GDI+ onto a 32-bit per-pixel-alpha surface (real soft glow), shown with UpdateLayeredWindow.
// Colours follow the AstroNAV ship HUD theme: main orange FF7A1A, gold FFC83C for the highlighted / locked state.
// No game headers in here, so the preview tool can use the very same code.
#include <string>
#include <windows.h>

namespace Render
{
	struct Surface
	{
		HBITMAP bmp = nullptr;
		HDC     dc = nullptr;
		void*   bits = nullptr;
		int     w = 0, h = 0;
	};

	struct TrackView
	{
		float       tx = 0, ty = 0;   // target
		float       rx = 0, ry = 0;   // reticle
		float       progress = 0;     // 0..1
		float       hitRadius = 95;
		bool        onTarget = false;
		bool        locked = false;
		std::string device = "mouse / joystick";
	};

	void Init();                                              // GdiplusStartup, once per process
	bool CreateSurface(Surface& a_s, int a_w, int a_h);
	void DestroySurface(Surface& a_s);
	void Present(HWND a_wnd, Surface& a_s, int a_x, int a_y);  // push the surface to a WS_EX_LAYERED window
	void DrawKeys(Surface& a_s, const char a_seq[4], int a_step, float a_time);
	void DrawTrack(Surface& a_s, const TrackView& a_v, float a_time);
	bool SavePng(Surface& a_s, const wchar_t* a_path, const wchar_t* a_backgroundPng);  // preview tool: composite over a background and save
}
