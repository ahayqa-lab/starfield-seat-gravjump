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
		int         quest{ 0 };   // the left list: 0 no started quest points here, 1 one or more do, 2 the tracked quest does (an icon after the name)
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
		std::string      questKey;      // the left list: the key that opens the quest window, shown beside the quest icon of the highlighted row (empty: none)
	};

	// The quest window beside the left list: the started quests that point to the highlighted system.
	struct QuestEntry
	{
		std::string name;       // upper case
		std::string objective;  // upper case, wrapped by the window
		bool        tracked{ false };
	};

	struct QuestState
	{
		bool                    open{ false };
		std::string             title;  // upper case
		std::vector<QuestEntry> quests;
		int                     more{ 0 };  // quests that do not fit
	};

	void Update(Side a_side, const State& a_state);  // creates / redraws / hides; cheap when nothing changed
	void UpdateQuests(const QuestState& a_state);   // the quest window (same rules)
	void Forget();                                  // the HUD is closing or new: drop the records without touching it (both sides)
	void Frame();                                   // every UI frame: keeps the opening animation smooth between the plugin's own (25 Hz) updates (both sides)
}
