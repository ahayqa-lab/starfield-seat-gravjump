#pragma once
#include <string>

// The "HOLD [Y] GRAV JUMP" prompt in the ship HUD. It is a button of the game's own prompt class ("HoldButton", the one that shows
// "[R] Mission"), added to the game's prompt bar one row below the game's prompt, so it looks, moves and animates like the game's prompts.
// If the game has no such class (a different game version) a drawn copy is used instead. UI thread only (the HUD's scripts must not be touched
// from any other thread), except NotifyRefused, which any thread may call.
namespace Prompt
{
	struct State
	{
		bool        show{ false };
		std::string key{ "Y" };
		std::string target;       // where the jump goes ("AKILA", or the last stop the fuel allows)
		bool        mission{ false };  // the jump goes to the mission target (shown next to the vanilla "Mission" prompt)
		int         reach{ 0 };   // jumps of the route the fuel allows ...
		int         total{ 0 };   // ... of the whole route: reach < total means the jump stops short of the target
		std::string problem;      // why the jump can't start right now ("NOT ENOUGH FUEL ..."); empty when it can
		double      barX{ 0 };    // top-left of the vanilla prompt bar, HUD stage coordinates (for the drawn fallback)
		double      barY{ 0 };
		float       hold{ 0.0f }; // 0..1 hold progress
	};

	void Update(const State& a_state);  // creates / moves / redraws / hides the prompt; cheap when nothing changed
	void NotifyRefused();               // the player held the key but the jump could not start: plays the game's "click failed" animation
	void Reset();                        // remove the prompt from the HUD (the HUD must be alive)
	void Forget();                       // drop our records without touching the HUD (it is closing, or the game is loading); the leftover is swept later
}
