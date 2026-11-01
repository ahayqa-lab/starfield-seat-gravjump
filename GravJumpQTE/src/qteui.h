#pragma once
// The grav jump minigame panel, drawn into the ship HUD in the look of the RouteMemory reference mod: hazard-striped header with a
// segment clock, a glowing row of arrow key boxes, a progress bar, "CALCULATION ERROR" / "DRIVE ENGAGED" states and the game's
// own cockpit sounds. UI thread only, except PostSound (the game thread and the minigame thread leave Model snapshots and requests for the
// UI thread to act on; see main.cpp).
#include <array>

namespace QteUi
{
	enum class Phase
	{
		Playing,
		Error,
		Success
	};

	struct Model
	{
		std::array<int, 4> dirs{};    // 0 up, 1 down, 2 left, 3 right
		std::array<int, 4> styles{};  // arrow shape 0..5
		int                step{ 0 };       // keys already pressed
		Phase              phase{ Phase::Playing };
		double             elapsed{ 0 };    // seconds since the minigame opened (the clock)
		double             phaseTime{ 0 };  // seconds since the phase began
		int                revision{ 0 };   // bumped by the caller whenever the keys / phase change
	};

	void PostSound(const char* a_soundId);  // any thread; played on the next Update
	bool Open(const Model& a_model);        // attaches to the HUD, hides it, plays the opening sound; false if there is no HUD
	void Update(const Model& a_model);      // redraws what changed (the clock and bar every call)
	void Close();                           // removes the panel and shows the HUD again
	void Forget();                          // drops the panel without touching the HUD (it is closing, or the game is loading)
	void Sweep();                           // later: removes the panel's leftovers by name if the HUD it was in stayed on screen
	bool IsOpen();
}
