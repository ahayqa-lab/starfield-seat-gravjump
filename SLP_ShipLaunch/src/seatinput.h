#pragma once
#include <string>

// Hold-a-key watcher for the pilot-seat grav jump (input only, no game state).
namespace SeatInput
{
	// Reads Data\SFSE\Plugins\SLP_ShipLaunch.ini and starts a background thread that calls a_onHold (on that thread)
	// once per press, after the configured key / pad button has been held long enough with the game window focused.
	void Start(void (*a_onHold)());

	// 0..1 while the key / button is held (1 once it fired), 0 otherwise. For the on-screen prompt.
	float HoldProgress();

	// The key (or pad button) letter to show on the prompt, e.g. "Y".
	std::string KeyLabel();
}
