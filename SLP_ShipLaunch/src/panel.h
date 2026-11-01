#pragma once
#include <string>
#include <vector>

// The nearby systems list in the ship HUD: shown while the player looks left in the pilot seat (free look). UI thread only.
namespace Panel
{
	struct Row
	{
		std::string name;      // upper case
		float       distance;  // light years
		int         status;    // 0 reachable, 1 not enough fuel
	};

	struct State
	{
		bool             open{ false };
		std::vector<Row> rows;
		int              selected{ 0 };
		std::string      note;  // what holding the key does / what is wrong
		std::string      key{ "Y" };
		float            hold{ 0.0f };  // 0..1 hold progress of the jump key
		bool             beam{ false };    // the projection beam is drawn, from (beamX, beamY) in HUD stage coordinates
		double           beamX{ 0 };
		double           beamY{ 0 };
		bool             marker{ true };   // a small mark on the beam's source (for placing it)
	};

	void Update(const State& a_state);  // creates / redraws / hides; cheap when nothing changed
	void Forget();                      // the HUD is closing or new: drop the records without touching it
}
