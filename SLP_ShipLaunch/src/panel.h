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
		int         course{ 0 };  // 0 not on the plotted course, 1 a stop on it, 2 its last system
	};

	struct State
	{
		bool             open{ false };
		std::vector<Row> rows;
		int              selected{ 0 };
		bool             hasCourse{ false };  // a course is plotted
		std::string      note;  // what holding the key does / what is wrong
		std::string      key{ "Y" };
		float            hold{ 0.0f };  // 0..1 hold progress of the jump key
	};

	void Update(const State& a_state);  // creates / redraws / hides; cheap when nothing changed
	void Forget();                      // the HUD is closing or new: drop the records without touching it
	void Frame();                       // every UI frame: keeps the opening animation smooth between the plugin's own (25 Hz) updates
}
