#pragma once
// Stage 3: target-tracking minigame during the grav jump spool-up (see track.cpp) and the shared config.
#include <filesystem>

struct QteConfig
{
	bool  keys = true;             // stage 1: 4 WASD keys before the jump
	bool  tracking = true;         // stage 3: track the target during the spool-up
	float trackSeconds = 8.0f;     // seconds of good tracking needed
	float hitRadius = 95.0f;       // px: how close the reticle must be to count as on target (bigger = easier)
	float targetSpeed = 0.45f;     // 1 = fast; lower = slower target
	float assist = 0.35f;          // 0..1: the reticle is gently pulled towards the target when it is near
	float drain = 0.20f;           // progress lost per second off target, as a fraction of the fill rate
	bool  invertJoystickY = true;  // the plugin inverts the stick's Y itself; the stick/game settings stay untouched
	bool  speedBoost = true;       // move the ship forward fast while tracking (position only, nothing saved)
	float speedUnits = 900.0f;     // game units per second for the boost (about 5x the fastest normal ship speed)
	bool  cruise = true;           // hold the game's Cruise key while tracking (needs a target tagged with E first; vanilla cruise mode, outside combat)
	int   cruiseKey = 'T';         // virtual-key code of the player's Cruise key (84 = T)
	float arenaScale = 1.0f;       // size of the tracking area (1 = about 80% of the game window)
	int   debugDemo = 0;           // testing only: 1 = run the panel once by itself as soon as the ship HUD is up (no jump behind it)
	int   debugAutoplay = 0;       // testing only: 1 = the minigame presses the right keys by itself, 2 = one wrong key first, then the right ones
};

QteConfig& GetConfig();
void       LoadConfig(const std::filesystem::path& a_path);

namespace Track
{
	int  Run();       // blocking tracking minigame on the calling thread: 0 = done/skipped, 2 = player died
		void Install();   // after data load: completion hook + GravJumpEvent listener
}
