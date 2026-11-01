#pragma once
// HudUi: draws into the ship HUD's Scaleform movie (no SWF needed) and plays the game's own UI sounds.
// Technique studied from the RouteMemory mod (Sprites + flash.display.Graphics calls, a 4x6 stroke font, sound events through
// BSUIDataManager). Everything here runs on the GAME thread only (use SFSE's task interface from other threads).
// Shared source: compiled into both SLP_ShipLaunch and GravJumpQTE (D:\Starfield_Mods\_shared\hudui).
#include <cstdint>
#include <string>
#include <vector>

#include "RE/Starfield.h"

namespace HudUi
{
	using Value = RE::Scaleform::GFx::Value;

	struct Point
	{
		double x, y;
	};
	using Poly = std::vector<Point>;

	// ---- the HUD movie ----
	// No interface object is ever kept between game frames: a layer is found again by its name every frame, so a HUD that the game
	// rebuilt (alt-tab, standing up from the pilot seat, loading) can never leave stale objects behind. Call EndFrame() at the end of
	// every update that drew or moved anything.
	bool Attach();     // finds the ship HUD (else the on-foot HUD); false if neither is open
	bool Attached();   // still the same open menu?
	void Detach();     // forget the HUD (loading screens, HUD closed). Layers become invalid and are recreated on demand.
	void EndFrame();   // releases the short-lived objects used by this update
	const char* AttachedName();

	// A Sprite on top of the HUD with its drawing surface (flash.display.Graphics), found by name.
	class Layer
	{
	public:
		Layer();
		Layer(const Layer&) = delete;
		Layer& operator=(const Layer&) = delete;
		~Layer() = default;

		bool Create(const char* a_name);           // needs Attach(); adds the sprite as the HUD's top child
		void Destroy();                            // removes the sprite from the HUD
		bool Valid();                              // the sprite still exists in the current HUD
		void Drop();                               // releases the cached objects (EndFrame does this for every layer)
		void Forget();                             // drops our records without calling into the HUD (it may be going away)
		void SetPosition(double a_x, double a_y);
		void SetAlpha(double a_alpha);
		void SetVisible(bool a_visible);
		void SetBlur(double a_blur, int a_quality);  // blurs what is drawn on this layer (glass backdrop)

		void Clear();
		void FillRect(std::uint32_t a_color, double a_alpha, double a_x, double a_y, double a_w, double a_h);
		void OutlineRect(double a_thickness, std::uint32_t a_color, double a_alpha, double a_x, double a_y, double a_w, double a_h);
		void GlowRect(double a_x, double a_y, double a_w, double a_h);  // the HUD's glowing frame: three outlines, faint to strong
		void FillPolygon(std::uint32_t a_color, double a_alpha, const Poly& a_points);
		void FillRing(std::uint32_t a_color, double a_alpha, const Poly& a_outer, const Poly& a_inner);
		void StrokePolygon(double a_thickness, std::uint32_t a_color, double a_alpha, const Poly& a_points, bool a_closed);
		// Hazard stripes ("////") inside a rectangle: one stripe every a_pitch pixels, each a_thickness wide, clipped to the rectangle.
		void Stripes(double a_x, double a_y, double a_w, double a_h, double a_pitch, double a_thickness, std::uint32_t a_color, double a_alpha);
		// 4x6 stroke font, capitals/digits only. a_align: 0 left, 1 centre, 2 right. a_y is the vertical centre, a_size the cap height.
		void Text(const std::string& a_text, double a_x, double a_y, double a_size, std::uint32_t a_color, int a_align, double a_alpha);
		// Seven-segment digits and ':' / '.' ("88:88" style); unlit segments show faintly at a_ghost alpha.
		void SegmentText(const std::string& a_text, double a_centerX, double a_y, double a_digitW, double a_digitH, std::uint32_t a_color, double a_ghost);

	private:
		bool Resolve();  // finds the sprite by name in the current HUD (cached until Drop)
		void Call(const char* a_method, const double* a_args, std::size_t a_count);

		std::string _name;
		bool        _created{ false };
		int         _generation{ -1 };   // the HUD instance this layer belongs to (Detach() starts a new one)
		Value*      _sprite{ nullptr };  // only between Resolve() and Drop(), i.e. within one game frame
		Value*      _graphics{ nullptr };
	};

	double TextWidth(const std::string& a_text, double a_size);
	Poly   RoundedRect(double a_x, double a_y, double a_w, double a_h, double a_radius);
	Poly   Circle(double a_cx, double a_cy, double a_radius);

	// The game's UI sounds, e.g. "UICockpitHUDAGravJumpSequenceXSecond" (silently ignored when the HUD isn't attached).
	// PlaySound can be called from any thread: the sound is queued and played on the UI thread, right after the plugin's UI callback.
	// PlaySoundNow is for the UI thread only (inside the callback).
	void PlaySound(const char* a_soundId);
	void PlaySoundNow(const char* a_soundId);

	// ---- the UI thread ----
	// The HUD's scripts only run safely on the game's UI thread: it advances the menus there while the game's own update runs on other
	// threads, and a script call from any other thread corrupts the movie (a crash dump showed the game dying inside its script engine,
	// in the middle of calls made from a plugin thread). So everything below that touches a HUD movie (Attach, Detach, Layer, ReadPromptBar,
	// the Prompt functions, PlaySoundNow ...) must only be called from the callback given here. It runs once per frame on the UI thread,
	// right after the game has advanced its menus (inside a fault guard), so nothing else is running in the movies at that moment.
	using UiThreadCallback = void (*)();
	bool InstallUiThreadHook(UiThreadCallback a_callback);  // once; false if the game code isn't what was expected (then the callback never runs)

	// Hides every HUD element except our layers (what the reference minigame does), and puts them back.
	void HideHudChildren();
	void RestoreHudChildren();

	// The ship HUD's interaction prompts: the button bar beside the reticle that shows "DOCK / HAIL / TRAVEL / Mission" with their keys.
	struct PromptBar
	{
		bool        found{ false };
		double      x{ 0 }, y{ 0 };       // top-left of the bar, HUD stage coordinates
		double      relX{ 0 }, relY{ 0 }; // the same place inside the reticle clip (where a button of ours is added)
		double      width{ 0 }, height{ 0 };
		int         visibleButtons{ 0 };
		bool        missionShown{ false };  // the "Mission" prompt (hold R: open the star map to the quest target)
		bool        targetKnown{ false };   // the HUD's focused-target index could be read
		bool        targetFocused{ false }; // some target (the mission marker, a ship, a station ...) is the one the HUD has focused (E): the bar sits next to it
		int         infoTargetIndex{ -2 };  // the HUD's own index of the focused target (-1: none; -2: unknown)
		std::string labels;                 // visible prompt labels, for logging
	};
	PromptBar ReadPromptBar();

	// A prompt button of the game's own class ("HoldButton", the one that shows "[R] Mission"), added next to the reticle's prompt bar, so
	// it looks and animates exactly like the game's prompts. Everything is looked up by name each call; nothing is kept.
	// a_follow: the button belongs to the focused target's prompt (the mission): it is a child of the game's prompt bar, which follows that target
	// on screen, and sits one row below the game's prompt. Otherwise nothing is focused: it stays where the game's prompts rest. False if the game
	// has no such class.
	bool PromptButtonEnsure(bool a_follow, bool* a_created = nullptr);  // a_created: set when a new button had to be made (the old one was removed by the game)
	void PromptButtonTexts(const std::string& a_key, const std::string& a_label, bool a_blocked);  // the key letter and the label (red when blocked)
	void PromptButtonShow(bool a_show);
	void PromptButtonPlay(const char* a_frameLabel);   // one of the button's own animations, e.g. "ClickFailed"
	void PromptButtonReset();                          // back to its normal, idle look (frame 1)
	void PromptButtonHold(bool a_holding);             // the key's hold-ring animation: starts it, or puts it back to idle
	void LogPromptLayout(const char* a_why);           // measurements of the game's visible prompt and ours (positions, key cap, label, plate), to the log

	// Removes a leftover of ours (a layer named a_name) from every HUD movie that is open, whether or not we are attached to it.
	// Returns how many were removed. Used after a HUD change, when a layer was forgotten without being taken out.
	int SweepNamed(const char* a_name);

	// Debugging: what the game's own prompt button class offers (frame labels, hold animation, whether we can create one).
	std::string ProbeButtonClass();

	// Debugging: the display tree of the attached menu (names, positions, visibility, labels, text).
	std::string DumpTree(int a_maxDepth, int a_maxLines);
}
