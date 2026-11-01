#pragma once
#include <string>
#include <vector>

// The nearby systems list in the ship HUD: shown while the player looks left in the pilot seat (free look). UI thread only.
namespace Panel
{
	enum class Side
	{
		Left,   // grav jumping: the nearby systems
		Right   // the planet in orbit: its landing sites
	};

	struct Row
	{
		std::string name;      // upper case
		float       distance;  // light years (the left list)
		int         status;    // 0 reachable, 1 not enough fuel
		int         course{ 0 };  // 0 not on the plotted course, 1 a stop on it, 2 its last system
		std::string detail;    // when not empty: shown at the right end of the row instead of the distance (the right list: "LAND" / "TRAVEL")
	};

	struct State
	{
		bool             open{ false };
		std::string      title{ "NEARBY SYSTEMS" };
		std::string      header;  // at the right of the title; empty: "<n> IN RANGE"
		std::vector<Row> rows;
		int              selected{ 0 };
		bool             hasCourse{ false };  // a course is plotted
		std::string      note;  // what holding the key does / what is wrong
		std::string      key{ "Y" };
		float            hold{ 0.0f };  // 0..1 hold progress of the jump key
	};

	void Update(Side a_side, const State& a_state);  // creates / redraws / hides; cheap when nothing changed
	void Forget();                                  // the HUD is closing or new: drop the records without touching it (both sides)
	void Frame();                                   // every UI frame: keeps the opening animation smooth between the plugin's own (25 Hz) updates (both sides)
}
