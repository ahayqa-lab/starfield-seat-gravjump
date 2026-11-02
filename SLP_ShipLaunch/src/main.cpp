// Ship Launch panel helper.
// The star map keeps its plotted course only while it is open, so this plugin remembers the course
// (every leg of it) whenever the player uses the map. The launch panel then asks for travel through the
// SLP_AutoExecuteRoute global:
//   1 = grav jump: start the game's own grav jump along the remembered course, no map involved.
//       The game normally does this after the pilot's cockpit animation (GravJumpInitiateCompleteHandler);
//       the spool-up, jump and arrival then run as usual.
//   2 = map travel: the panel opened the star map; hide it, re-plot the course and press "Execute Route".
//   3 = set by this plugin: grav jump not possible right now, the panel should fall back to map travel.
//   6/7/8 = set by this plugin: the game refused the jump - not enough fuel / out of range / past a rejected
//       system (then map travel, like 3).
//   5 = refresh the panel's "Grav jump to" menu (button names, SLP_DestinationCount); reset to 0 when done.
// Recent destinations: every course plotted on the map and every arrival is kept (newest first, at most 8) in
// Data\SFSE\Plugins\SLP_ShipLaunch_Destinations.txt, so the panel can jump there later without the map.
// SLP_DestinationChoice (set by the panel, 0-based) picks one of them for the next request; -1 = last course.
//
// Seat jump (the main way to use this now, no panel and no plugin file needed): plot a course on the map, close the map,
// then hold a key (SLP_ShipLaunch.ini, default Y) in the pilot seat. That runs the map's own "Execute Route" function
// with the remembered course, so the cockpit animation and the normal jump (GravJumpQTE keys, spool-up, Seamless Grav
// Jumps, arrival) follow as if Execute had been pressed in the map.

#include <filesystem>
#include <fstream>
#include <future>
#include <map>
#include <set>
#include <unordered_set>
#include <sstream>

#include "guard.h"
#include "hudui.h"
#include "panel.h"
#include "prompt.h"
#include "safemem.h"
#include "seatinput.h"
std::string WatchWrites(std::uintptr_t a_address, int a_milliseconds);  // watch.cpp (hardware write watchpoint)
std::string WatchWritesMulti(const std::uintptr_t* a_addresses, int a_count, int a_milliseconds);  // watch.cpp (up to four 8-byte slots, with the writers' callers)
std::string TraceExecutes(const std::uintptr_t* a_addresses, int a_count, int a_milliseconds);  // watch.cpp (execute breakpoints on up to four function entries)
bool CallSurvivingFault(void (*a_function)(void*), void* a_argument, std::uintptr_t* a_rip, std::uint32_t* a_code, std::uintptr_t* a_address);  // watch.cpp (a call that survives a fault and says where)

namespace
{
	constexpr auto kStarMapMenu = "GalaxyStarMapMenu";
	constexpr auto kMissionMenu = "BSMissionMenu";  // the quest journal (key L); the menu name is the one at RVA 4D7DF20 ("MissionMenu" at 4C80A00 is not a menu name: opening it ended the game)
	constexpr auto kFlagEditorID = "SLP_AutoExecuteRoute";
	constexpr float kRequestGravJump = 1.0f;
	constexpr float kRequestMapTravel = 2.0f;
	constexpr float kGravJumpRefused = 3.0f;
	constexpr float kRefreshDestinations = 5.0f;
	constexpr std::size_t kMaxDestinations = 8;  // destination menu buttons before Cancel
	const std::filesystem::path kDestinationsFile{ R"(Data\SFSE\Plugins\SLP_ShipLaunch_Destinations.txt)" };
	constexpr auto kFlagPollInterval = std::chrono::milliseconds(100);  // how often the panel's request is checked
	constexpr auto kPollInterval = std::chrono::milliseconds(250);      // course tracking while the player uses the map
	constexpr auto kTravelTick = std::chrono::milliseconds(50);         // retry rate while starting map travel
	constexpr auto kMinMapAge = std::chrono::milliseconds(150);         // don't touch the map in its very first frames
	constexpr auto kExecuteRetry = std::chrono::milliseconds(1000);     // wait between Execute Route attempts
	constexpr auto kTravelTimeout = std::chrono::milliseconds(5000);    // give up and show the map normally

	// Found by reverse engineering Starfield 1.16.244; only used on that exact version.
	const REL::Version kSupportedGame{ 1, 16, 244, 0 };
	constexpr std::size_t kSetRouteDestination = 0x16BB3B0;  // void (StarMapMenu*, std::uint32_t destinationID)
	constexpr std::size_t kStartShipGravJump = 0x210EA50;    // bool (TESObjectREFR* ship, Route*): spool-up, jump, travel
	constexpr std::size_t kRouteCount = 0x1280;              // StarMapMenu: std::uint32_t, number of route legs
	constexpr std::size_t kRouteLegs = 0x1288;               // StarMapMenu: leg array, 0x28 bytes each
	constexpr std::size_t kRouteLegSize = 0x28;              //   leg: +0 system ID, +4 destination ID
	constexpr std::size_t kSingleTargetFlag = 0x12B8;        // StarMapMenu: bool, single destination stored separately
	constexpr std::size_t kSingleTarget = 0x1294;            // StarMapMenu: std::uint32_t destination ID when the flag is set
	constexpr std::size_t kMapData = 0x1230;                 // StarMapMenu: pointers the route code uses; null until set up
	constexpr std::size_t kMapView = 0x1240;
	constexpr std::size_t kJumpStateValue = 0x5EA0168;       // ActorValueInfo*: ship's "grav jump in progress" value (1 while jumping)
	constexpr std::size_t kJumpSpoolValue = 0x5EA0110;       // ActorValueInfo*: ship's spool value (counts up to 0, then the jump completes)
	constexpr std::size_t kActorValueOwner = 0x70;           // TESObjectREFR: ActorValueOwner sub-object; vfunc 1 = GetActorValue
	constexpr std::size_t kGetSpaceshipPilot = 0x21159B0;    // Actor* (TESObjectREFR* ship)
	constexpr std::size_t kJumpCompletionPilotCall = 0x210D7D9;  // the jump completion's GetSpaceshipPilot call
	constexpr auto        kPanelJumpTimeout = std::chrono::seconds(90);  // forget a panel jump that never completes

	// Spool-up diagnostics: LogSpoolState is logged once per panel jump; the per-ship update hook and the 20 s
	// polling (InstallShipUpdateDiagnostics / StartSpoolDiagnostics) are no longer installed - kept for debugging.
	constexpr std::size_t kShipUpdateCall = 0x17CAA98;     // per-ship update job: call to the ship update (TESObjectREFR*, float dt)
	constexpr std::size_t kShipUpdate = 0x2112320;
	constexpr std::size_t kGravDrivePowerValue = 0x5EA0F28;  // ActorValueInfo*: used to find the ship's grav drive system
	constexpr std::size_t kGetShipSystem = 0x215A6E0;      // void* (TESObjectREFR* ship, ActorValueInfo*)
	constexpr std::size_t kGetSpoolRate = 0x2153930;       // float (void* system)
	constexpr std::size_t kSystemPowerValue = 0x38;        // ship system: ActorValueInfo* holding its assigned power
	constexpr std::size_t kSystemMaxPower = 0x60;          // ship system: std::int32_t max power
	constexpr std::uint32_t kGravJumpArrived = 2;          // GravJumpEvent states seen: 0 initiated, 1 jump completed, 2 arrived
	constexpr auto        kDiagnosticsInterval = std::chrono::milliseconds(500);
	constexpr int         kDiagnosticsSamples = 40;

	struct RouteLeg
	{
		std::uint32_t system;
		std::uint32_t destination;
	};

	// The compact route the ship travel code takes (built by the map from its legs).
	struct Route
	{
		std::uint32_t size;      // 00
		std::uint32_t capacity;  // 04
		RouteLeg*     legs;      // 08
	};
	static_assert(sizeof(Route) == 0x10);

	using Clock = std::chrono::steady_clock;

	std::atomic_bool      g_starMapOpen = false;
	std::atomic_bool      g_courseCheckPending = false;  // a jump has arrived: the plotted course is checked against where the ship is
	bool                  g_rightOpen = false;  // the right-hand (landing) list is open: game thread only
std::atomic_int       g_devForceLook{ 0 };  // harness only: 1 = the left list is open with the quest window on the first system that has quests
	std::atomic_bool      g_seatJump = false;  // a jump started with the seat key is under way (it may go to a mission, or stop short of the course's end)
	std::mutex            g_courseLock;
	std::vector<RouteLeg> g_rememberedCourse;  // guarded by g_courseLock
	std::vector<std::vector<RouteLeg>> g_recentCourses;  // newest first; guarded by g_courseLock

	// During an autotest, panel requests resumed from the save are ignored until the scenario runs.
	std::atomic_bool g_autotestActive = false;
	std::atomic_bool g_autotestScenarioStarted = false;

	// The ship of a grav jump started from the panel, until its completion (game thread only).
	RE::TESObjectREFR* g_panelJumpShip = nullptr;
	Clock::time_point  g_panelJumpStart;
	std::uintptr_t     g_originalGetSpaceshipPilot = 0;

	// The jump only travels when the game sees the player as the ship's pilot, which it only does while the
	// player sits in the pilot seat. For a panel jump, the completion is told the player is the pilot.
	RE::Actor* GetPilotForJumpCompletion(RE::TESObjectREFR* a_ship)
	{
		const auto pilot = reinterpret_cast<RE::Actor* (*)(RE::TESObjectREFR*)>(g_originalGetSpaceshipPilot)(a_ship);
		if (!a_ship || a_ship != g_panelJumpShip) {
			return pilot;
		}
		g_panelJumpShip = nullptr;
		if (Clock::now() - g_panelJumpStart > kPanelJumpTimeout) {
			return pilot;
		}
		const auto player = RE::PlayerCharacter::GetSingleton();
		if (pilot != player) {
			REX::INFO("Panel grav jump completing: counting the player as the pilot");
		}
		return player;
	}

	bool InstallJumpCompletionHook()
	{
		const auto site = REL::Offset(kJumpCompletionPilotCall).address();
		const auto bytes = reinterpret_cast<const std::uint8_t*>(site);
		const auto target = site + 5 + *reinterpret_cast<const std::int32_t*>(site + 1);
		if (bytes[0] != 0xE8 || target != REL::Offset(kGetSpaceshipPilot).address()) {
			REX::WARN("Jump completion pilot call not found where expected; grav jump from the panel disabled");
			return false;
		}
		g_originalGetSpaceshipPilot = REL::GetTrampoline().write_call<5>(site, &GetPilotForJumpCompletion);
		return true;
	}

	bool g_gravJumpAvailable = false;

	// --- spool-up diagnostics ---
	std::uintptr_t        g_originalShipUpdate = 0;
	std::atomic<void*>    g_diagnosticsShip = nullptr;
	std::atomic<int>      g_diagnosticsUpdates = 0;

	void ShipUpdateWithDiagnostics(RE::TESObjectREFR* a_ship, float a_deltaTime)
	{
		if (a_ship && a_ship == g_diagnosticsShip.load()) {
			++g_diagnosticsUpdates;
		}
		reinterpret_cast<void (*)(RE::TESObjectREFR*, float)>(g_originalShipUpdate)(a_ship, a_deltaTime);
	}

	void InstallShipUpdateDiagnostics()
	{
		const auto site = REL::Offset(kShipUpdateCall).address();
		const auto bytes = reinterpret_cast<const std::uint8_t*>(site);
		const auto target = site + 5 + *reinterpret_cast<const std::int32_t*>(site + 1);
		if (bytes[0] != 0xE8 || target != REL::Offset(kShipUpdate).address()) {
			REX::WARN("Ship update call not found where expected; spool diagnostics off");
			return;
		}
		g_originalShipUpdate = REL::GetTrampoline().write_call<5>(site, &ShipUpdateWithDiagnostics);
	}

	RE::TESForm* GetGameForm(std::size_t a_slot)
	{
		static REL::Relocation<std::uintptr_t> base{ REL::Offset(0) };
		return *reinterpret_cast<RE::TESForm**>(base.address() + a_slot);
	}

	void LogSpoolState(RE::TESObjectREFR* a_ship, int a_sample)
	{
		const auto owner = reinterpret_cast<std::uintptr_t>(a_ship) + kActorValueOwner;
		const auto vtable = *reinterpret_cast<std::uintptr_t**>(owner);
		const auto getValue = reinterpret_cast<float (*)(std::uintptr_t, RE::TESForm*)>(vtable[1]);
		const auto getModifier = reinterpret_cast<float (*)(std::uintptr_t, std::uint32_t, RE::TESForm*)>(vtable[8]);

		const auto state = GetGameForm(kJumpStateValue);
		const auto spool = GetGameForm(kJumpSpoolValue);
		const auto power = GetGameForm(kGravDrivePowerValue);
		static REL::Relocation<void* (*)(RE::TESObjectREFR*, RE::TESForm*)> getShipSystem{ REL::Offset(kGetShipSystem) };
		static REL::Relocation<float (*)(void*)> getSpoolRate{ REL::Offset(kGetSpoolRate) };
		const auto gravDrive = power ? getShipSystem(a_ship, power) : nullptr;
		const auto formFlags = *reinterpret_cast<std::uint32_t*>(reinterpret_cast<std::uintptr_t>(a_ship) + 0x20);

		REX::INFO("Spool #{}: state {} | spool {} (modifier {}) | grav drive {} rate {} | flags {:08X} (skip bits 11:{} 23:{}) | updates {}",
			a_sample,
			state ? getValue(owner, state) : -1.0f,
			spool ? getValue(owner, spool) : -1.0f,
			spool ? getModifier(owner, 2, spool) : -1.0f,
			gravDrive ? "found" : "MISSING",
			gravDrive ? getSpoolRate(gravDrive) : -1.0f,
			formFlags, (formFlags >> 11) & 1, (formFlags >> 23) & 1,
			g_diagnosticsUpdates.load());
	}

	void StartSpoolDiagnostics(RE::TESObjectREFR* a_ship)
	{
		g_diagnosticsShip = a_ship;
		g_diagnosticsUpdates = 0;
		std::thread([a_ship] {
			for (int sample = 1; sample <= kDiagnosticsSamples; ++sample) {
				std::this_thread::sleep_for(kDiagnosticsInterval);
				if (g_diagnosticsShip.load() != a_ship) {
					return;
				}
				SFSE::GetTaskInterface()->AddTask([a_ship, sample] {
					const auto player = RE::PlayerCharacter::GetSingleton();
					if (player && player->GetSpaceship(true) == a_ship) {
						LogSpoolState(a_ship, sample);
					}
				});
			}
			g_diagnosticsShip = nullptr;
		}).detach();
	}

	RE::TESGlobal* GetFlag()
	{
		static auto* flag = RE::TESForm::LookupByEditorID<RE::TESGlobal>(kFlagEditorID);
		return flag;
	}

	std::vector<RouteLeg> GetRememberedCourse()
	{
		std::scoped_lock lock{ g_courseLock };
		return g_rememberedCourse;
	}

	std::uint32_t GetRememberedDestination()
	{
		std::scoped_lock lock{ g_courseLock };
		return g_rememberedCourse.empty() ? 0 : g_rememberedCourse.back().destination;
	}

	// --- recent destinations ---

	// Planet/moon/star names exported from Starfield.esm by the builder (the planet record has no name at runtime).
	const std::filesystem::path kNamesFile{ R"(Data\SFSE\Plugins\SLP_ShipLaunch_Names.txt)" };
	std::unordered_map<std::uint32_t, std::string> g_names;

	void LoadNames()
	{
		std::ifstream in(kNamesFile);
		for (std::string line; std::getline(in, line);) {
			const auto eq = line.find('=');
			if (eq == std::string::npos) {
				continue;
			}
			try {
				g_names[static_cast<std::uint32_t>(std::stoul(line.substr(0, eq), nullptr, 16))] = line.substr(eq + 1);
			} catch (const std::exception&) {}
		}
		REX::INFO("Loaded {} destination names", g_names.size());
	}

	// A form of this mod by its plugin-local ID: same file prefix as the flag global (light plugin: FE xxx ...).
	template <class T>
	T* GetOurForm(std::uint32_t a_localID)
	{
		const auto flag = RE::TESForm::LookupByEditorID<RE::TESGlobal>(kFlagEditorID);
		const auto form = flag ? RE::TESForm::LookupByID((flag->GetFormID() & 0xFFFFF000) | a_localID) : nullptr;
		return form ? form->As<T>() : nullptr;
	}
	constexpr std::uint32_t kDestinationMenuID = 0x809;
	constexpr std::uint32_t kDestinationCountID = 0x80A;
	constexpr std::uint32_t kDestinationChoiceID = 0x80B;

	// Editor IDs are all the game has for some places: "scTheEye" -> "The Eye", "SAlphaCentauri" -> "Alpha Centauri".
	std::string PrettyEditorId(std::string_view a_id)
	{
		std::string id(a_id);
		const auto  upper = [&](std::size_t i) { return i < id.size() && std::isupper(static_cast<unsigned char>(id[i])) != 0; };
		if (id.size() > 3 && id[0] == 's' && id[1] == 'c' && upper(2)) {  // "sc" marks a space location
			id.erase(0, 2);
		} else if (id.size() > 2 && (id[0] == 'S' || id[0] == 'P') && upper(1)) {  // "S" star, "P" planet
			id.erase(0, 1);
		}
		std::string out;
		for (std::size_t i = 0; i < id.size(); ++i) {
			if (id[i] == '_') {
				out += ' ';
				continue;
			}
			if (i > 0 && upper(i) && (std::islower(static_cast<unsigned char>(id[i - 1])) || std::isdigit(static_cast<unsigned char>(id[i - 1])))) {
				out += ' ';
			}
			out += id[i];
		}
		return out;
	}

	// The destination's in-game name (planet / moon), e.g. "Altair II".
	std::string DestinationName(std::uint32_t a_id)
	{
		if (const auto it = g_names.find(a_id); it != g_names.end()) {
			return it->second;
		}
		const auto form = RE::TESForm::LookupByID(a_id);
		if (!form) {
			return std::format("{:08X}", a_id);
		}
		static REL::Relocation<void*> formType{ RE::RTTI::TESForm };
		static REL::Relocation<void*> fullNameType{ RE::RTTI::TESFullName };
		const auto fullName = static_cast<RE::TESFullName*>(RE::RTDynamicCast(form, 0, formType.get(), fullNameType.get(), false));
		const auto name = fullName ? fullName->GetFullName() : nullptr;
		if (name && *name) {
			return name;
		}
		const auto editorID = form->GetFormEditorID();
		return editorID && *editorID ? PrettyEditorId(editorID) : std::format("{:08X}", a_id);
	}

	// Button text: "Altair II (Altair)" - destination and its star system.
	std::string CourseLabel(const std::vector<RouteLeg>& a_course)
	{
		const auto destination = DestinationName(a_course.back().destination);
		const auto system = DestinationName(a_course.back().system);
		return system.empty() || system == destination || g_names.find(a_course.back().system) == g_names.end() ? destination : destination + " (" + system + ")";
	}

	void SaveDestinations(const std::vector<std::vector<RouteLeg>>& a_courses)
	{
		std::ofstream out(kDestinationsFile, std::ios::trunc);
		out << "# Ship Launch: recent grav jump destinations, newest first (legs system:destination, hex form IDs)\n";
		for (const auto& course : a_courses) {
			for (std::size_t i = 0; i < course.size(); ++i) {
				out << (i ? "," : "") << std::format("{:08X}:{:08X}", course[i].system, course[i].destination);
			}
			out << " ; " << DestinationName(course.back().destination) << '\n';
		}
	}

	void LoadDestinations()
	{
		std::ifstream in(kDestinationsFile);
		std::vector<std::vector<RouteLeg>> courses;
		for (std::string line; std::getline(in, line);) {
			line = line.substr(0, line.find(';'));
			if (line.empty() || line.starts_with('#')) {
				continue;
			}
			std::vector<RouteLeg> course;
			std::stringstream legs(line);
			for (std::string leg; std::getline(legs, leg, ',');) {
				const auto colon = leg.find(':');
				if (colon == std::string::npos) {
					continue;
				}
				try {
					course.push_back({ static_cast<std::uint32_t>(std::stoul(leg.substr(0, colon), nullptr, 16)),
						static_cast<std::uint32_t>(std::stoul(leg.substr(colon + 1), nullptr, 16)) });
				} catch (const std::exception&) {}
			}
			if (!course.empty() && courses.size() < kMaxDestinations) {
				courses.push_back(std::move(course));
			}
		}
		std::scoped_lock lock{ g_courseLock };
		g_recentCourses = std::move(courses);
		REX::INFO("Loaded {} recent destination(s)", g_recentCourses.size());
	}

	// Writes the destination names onto the panel's "Grav jump to" buttons (game thread).
	void RefreshDestinationMenu()
	{
		std::vector<std::vector<RouteLeg>> courses;
		{
			std::scoped_lock lock{ g_courseLock };
			courses = g_recentCourses;
		}
		const auto menu = GetOurForm<RE::BGSMessage>(kDestinationMenuID);
		const auto count = GetOurForm<RE::TESGlobal>(kDestinationCountID);
		if (!menu || !count) {
			REX::WARN("Destination menu or count global not found");
			return;
		}
		const auto buttons = std::min<std::size_t>(kMaxDestinations, menu->menuButtons.size());
		for (std::size_t i = 0; i < buttons; ++i) {
			if (const auto button = menu->menuButtons[static_cast<std::uint32_t>(i)]) {
				button->text = i < courses.size() ? CourseLabel(courses[i]).c_str() : "";
			}
		}
		count->value = static_cast<float>(std::min(courses.size(), buttons));
		std::string labels;
		for (std::size_t i = 0; i < std::min(courses.size(), buttons); ++i) {
			labels += std::format(" [{}] {}", i + 1, CourseLabel(courses[i]));
		}
		REX::INFO("Destination menu:{}", labels.empty() ? " (empty)" : labels);
	}

	// Puts a course at the top of the recent list (game thread).
	void AddRecentCourse(const std::vector<RouteLeg>& a_course, const char* a_reason)
	{
		if (a_course.empty()) {
			return;
		}
		std::vector<std::vector<RouteLeg>> courses;
		{
			std::scoped_lock lock{ g_courseLock };
			const auto destination = a_course.back().destination;
			std::erase_if(g_recentCourses, [destination](const auto& c) { return c.back().destination == destination; });
			g_recentCourses.insert(g_recentCourses.begin(), a_course);
			if (g_recentCourses.size() > kMaxDestinations) {
				g_recentCourses.resize(kMaxDestinations);
			}
			courses = g_recentCourses;
		}
		SaveDestinations(courses);
		RefreshDestinationMenu();
		REX::INFO("Recent destination ({}): {}", a_reason, DestinationName(a_course.back().destination));
	}

	// The panel picked one of the recent destinations: make it the course for this request (game thread).
	void ApplyDestinationChoice()
	{
		const auto choice = GetOurForm<RE::TESGlobal>(kDestinationChoiceID);
		if (!choice || choice->value < 0.0f) {
			return;
		}
		const auto index = static_cast<std::size_t>(choice->value);
		choice->value = -1.0f;
		std::scoped_lock lock{ g_courseLock };
		if (index < g_recentCourses.size()) {
			g_rememberedCourse = g_recentCourses[index];
			REX::INFO("Panel picked recent destination {} ({:08X})", index, g_rememberedCourse.back().destination);
		} else {
			REX::WARN("Panel picked destination {} but only {} are known", index, g_recentCourses.size());
		}
	}

	RE::IMenu* GetStarMap()
	{
		const auto ui = RE::UI::GetSingleton();
		const auto menu = ui ? ui->GetMenu(kStarMapMenu) : nullptr;
		return menu.get();
	}

	template <class T>
	T& Field(const void* a_base, std::size_t a_offset)
	{
		return *reinterpret_cast<T*>(reinterpret_cast<std::uintptr_t>(a_base) + a_offset);
	}

	bool IsMapReady(RE::IMenu* a_menu)
	{
		return Field<void*>(a_menu, kMapData) && Field<void*>(a_menu, kMapView);
	}

	std::vector<RouteLeg> GetMapCourse(RE::IMenu* a_menu)
	{
		std::vector<RouteLeg> course;
		if (Field<bool>(a_menu, kSingleTargetFlag)) {
			return course;  // single-destination targets (outposts, landing sites) aren't leg routes
		}
		const auto count = Field<std::uint32_t>(a_menu, kRouteCount);
		const auto legs = Field<std::byte*>(a_menu, kRouteLegs);
		for (std::uint32_t i = 0; i < count && legs; ++i) {
			course.push_back({ Field<std::uint32_t>(legs, i * kRouteLegSize), Field<std::uint32_t>(legs, i * kRouteLegSize + 4) });
		}
		return course;
	}

	// Mirrors how the game reads the current route destination (start of SetRouteDestination).
	std::uint32_t GetRouteDestination(RE::IMenu* a_menu)
	{
		if (Field<bool>(a_menu, kSingleTargetFlag)) {
			return Field<std::uint32_t>(a_menu, kSingleTarget);
		}
		const auto course = GetMapCourse(a_menu);
		return course.empty() ? 0 : course.back().destination;
	}

	void SetRouteDestination(RE::IMenu* a_menu, std::uint32_t a_destination)
	{
		using func_t = void(RE::IMenu*, std::uint32_t);
		static REL::Relocation<func_t*> func{ REL::Offset(kSetRouteDestination) };
		func(a_menu, a_destination);
	}

	// Hides or shows the map's Flash interface (buttons, text, markers); the 3D star view stays.
	void SetInterfaceVisible(RE::IMenu* a_menu, bool a_visible)
	{
		if (!a_menu->uiMovie || !a_menu->uiMovie->asMovieRoot) {
			return;
		}
		RE::Scaleform::GFx::Value root;
		if (a_menu->uiMovie->asMovieRoot->GetVariable(&root, a_menu->GetRootPath()) && root.IsDisplayObject()) {
			root.SetMember("visible", RE::Scaleform::GFx::Value(a_visible));
		}
	}

	// The star map receives the "Execute Route" button press as an event; deliver one to it directly.
	bool ExecuteRoute(RE::IMenu* a_menu)
	{
		static REL::Relocation<void*> menuType{ RE::RTTI::IMenu };
		static REL::Relocation<void*> sinkType{ RE::RTTI::BSTEventSink_StarMapMenu_ExecuteRoute_ };
		const auto sink = static_cast<RE::BSTEventSink<RE::StarMapMenu_ExecuteRoute>*>(
			RE::RTDynamicCast(a_menu, 0, menuType.get(), sinkType.get(), false));
		if (!sink) {
			REX::WARN("Star map has no ExecuteRoute handler");
			return false;
		}
		alignas(16) std::byte event[0x40]{};  // the event carries no data we know of; keep it zeroed
		sink->ProcessEvent(*reinterpret_cast<const RE::StarMapMenu_ExecuteRoute*>(event), nullptr);
		return true;
	}

	void RememberCourse()
	{
		const auto menu = GetStarMap();
		if (!menu || !IsMapReady(menu)) {
			return;
		}
		auto course = GetMapCourse(menu);
		if (course.empty()) {
			return;
		}
		{
			std::scoped_lock lock{ g_courseLock };
			const bool changed = course.size() != g_rememberedCourse.size() ||
			                     !std::equal(course.begin(), course.end(), g_rememberedCourse.begin(),
									 [](const RouteLeg& a, const RouteLeg& b) { return a.system == b.system && a.destination == b.destination; });
			if (!changed) {
				return;
			}
			g_rememberedCourse = course;
			REX::INFO("Remembered course with {} leg(s):", g_rememberedCourse.size());
			for (const auto& leg : g_rememberedCourse) {
				REX::INFO("  system {:08X} -> {:08X}", leg.system, leg.destination);
			}
		}
		AddRecentCourse(course, "plotted on the map");
	}

	// One of the ship's grav jump actor values (-1 if the value isn't set up).
	float GetShipValue(RE::TESObjectREFR* a_ship, std::size_t a_valueSlot)
	{
		const auto value = GetGameForm(a_valueSlot);
		if (!value) {
			return -1.0f;
		}
		const auto owner = reinterpret_cast<std::uintptr_t>(a_ship) + kActorValueOwner;
		using GetActorValue_t = float (*)(std::uintptr_t, RE::TESForm*);
		const auto getActorValue = reinterpret_cast<GetActorValue_t>((*reinterpret_cast<std::uintptr_t**>(owner))[1]);
		return getActorValue(owner, value);
	}

	// Logs one of the ship's grav jump actor values (diagnostics: shows whether the jump really started).
	void LogShipValue(RE::TESObjectREFR* a_ship, std::size_t a_valueSlot, const char* a_label)
	{
		const auto value = GetGameForm(a_valueSlot);
		if (!value) {
			REX::INFO("  {}: actor value not set", a_label);
			return;
		}
		REX::INFO("  {} ({} {:08X}) = {}", a_label, value->GetFormEditorID(), value->GetFormID(), GetShipValue(a_ship, a_valueSlot));
	}

	// Grav drive power to put back once a panel jump has arrived (game thread only).
	struct PowerRestore
	{
		RE::TESObjectREFR*  ship{ nullptr };
		RE::ActorValueInfo* value{ nullptr };
		float               power{ 0.0f };
	};
	PowerRestore g_gravDrivePowerRestore;

	void RestoreGravDrivePower()
	{
		auto& restore = g_gravDrivePowerRestore;
		if (!restore.ship || !restore.value) {
			return;
		}
		const auto owner = reinterpret_cast<RE::ActorValueOwner*>(reinterpret_cast<std::uintptr_t>(restore.ship) + kActorValueOwner);
		owner->SetActorValue(*restore.value, restore.power);
		REX::INFO("Grav drive power restored to {}", restore.power);
		restore = {};
	}

	// A ship nobody has taken the helm of has its systems unpowered, and the grav drive's spool rate follows
	// its assigned power, so the jump would never spool up. Give the grav drive its full power, as the helm would.
	void PowerUpGravDrive(RE::TESObjectREFR* a_ship)
	{
		const auto owner = reinterpret_cast<RE::ActorValueOwner*>(reinterpret_cast<std::uintptr_t>(a_ship) + kActorValueOwner);
		static REL::Relocation<void* (*)(RE::TESObjectREFR*, RE::TESForm*)> getShipSystem{ REL::Offset(kGetShipSystem) };
		static REL::Relocation<float (*)(void*)> getSpoolRate{ REL::Offset(kGetSpoolRate) };
		const auto systemValue = GetGameForm(kGravDrivePowerValue);
		const auto gravDrive = systemValue ? reinterpret_cast<std::uintptr_t>(getShipSystem(a_ship, systemValue)) : 0;
		if (!gravDrive) {
			REX::WARN("Grav drive not found on the ship");
			return;
		}
		const auto powerValue = *reinterpret_cast<RE::ActorValueInfo**>(gravDrive + kSystemPowerValue);
		const auto maxPower = *reinterpret_cast<std::int32_t*>(gravDrive + kSystemMaxPower);
		if (!powerValue) {
			REX::WARN("Grav drive has no power actor value");
			return;
		}
		const auto assigned = owner->GetActorValue(*powerValue);
		REX::INFO("Grav drive ({}): power {} of {}, spool rate {}", powerValue->GetFormEditorID(), assigned, maxPower,
			getSpoolRate(reinterpret_cast<void*>(gravDrive)));
		if (assigned < static_cast<float>(maxPower)) {
			g_gravDrivePowerRestore = { a_ship, powerValue, assigned };
			owner->SetActorValue(*powerValue, static_cast<float>(maxPower));
			REX::INFO("  powered up: power {} , spool rate {}", owner->GetActorValue(*powerValue),
				getSpoolRate(reinterpret_cast<void*>(gravDrive)));
		}
	}

	// The game's grav jump check (the jump start runs it first and silently does nothing unless it returns 0):
	// int (TESObjectREFR* ship, Route*, JumpCheckInfo* out, int extraJumps, bool skipChecks, bool unknown).
	// Results: 0 ok, 1 not enough fuel, 2 a leg is beyond the jump range, 3 the course continues past a system
	// the check rejects (unexplored?). See re-gravjump.md.
	constexpr std::size_t kCheckGravJump = 0x2110180;
	constexpr std::size_t kGetJumpRange = 0x2110B80;  // float (TESObjectREFR* ship, int): the ship's grav jump range (light years)
	constexpr std::size_t kShipValueA = 0x5EA01C0;  // ship actor values the check reads (names logged at runtime)
	constexpr std::size_t kShipValueB = 0x5EA0218;
	constexpr std::size_t kShipValueC = 0x5EA0270;
	struct JumpCheckInfo
	{
		std::int32_t failedLeg;     // 00 first leg that failed (0x7FFFFFFF = none)
		std::int32_t jumps;         // 04
		float        fuelNeeded;    // 08
		float        fuelReserved;  // 0C
		float        distance;      // 10 light years
		std::int32_t unk14;         // 14
		double       time;          // 18
		std::byte    pad[0x40];     // room in case the game writes more
	};
	int g_refusalReason = 0;  // last CheckJump result (game thread)

	int CheckJump(RE::TESObjectREFR* a_ship, Route& a_route)
	{
		using func_t = int(RE::TESObjectREFR*, Route*, JumpCheckInfo*, std::int32_t, bool, bool);
		static REL::Relocation<func_t*> checkGravJump{ REL::Offset(kCheckGravJump) };
		JumpCheckInfo info{};
		const auto result = checkGravJump(a_ship, &a_route, &info, 0, false, false);
		static REL::Relocation<float (*)(RE::TESObjectREFR*, std::int32_t)> getJumpRange{ REL::Offset(kGetJumpRange) };
		REX::INFO("  ship jump range {} LY", getJumpRange(a_ship, 0));
		REX::INFO("Grav jump refused by the game: check result {} ({}) | failed leg {} jumps {} fuel needed {} reserved {} distance {}",
			result, result == 1 ? "not enough fuel" : result == 2 ? "out of range" : result == 3 ? "past a rejected system" : "?",
			info.failedLeg, info.jumps, info.fuelNeeded, info.fuelReserved, info.distance);
		for (const auto slot : { kShipValueA, kShipValueB, kShipValueC }) {
			const auto value = GetGameForm(slot);
			REX::INFO("  ship value {:X}: {} = {}", slot, value ? value->GetFormEditorID() : "none", GetShipValue(a_ship, slot));
		}
		return result;
	}

	// Starts the game's own grav jump along the remembered course, as if the pilot had just finished the
	// cockpit animation. Returns false (and logs why) when that isn't possible right now.
	bool StartGravJump()
	{
		g_refusalReason = 0;
		g_seatJump = false;
		if (!g_gravJumpAvailable) {
			REX::INFO("Grav jump refused: jump completion hook not installed");
			return false;
		}
		const auto player = RE::PlayerCharacter::GetSingleton();
		const auto ship = player ? player->GetSpaceship(true) : nullptr;
		if (!ship) {
			REX::INFO("Grav jump refused: player is not in a ship");
			return false;
		}
		if (!ship->IsInSpace(false)) {
			REX::INFO("Grav jump refused: ship is not in space");
			return false;
		}
		if (ship->IsSpaceshipDocked()) {
			REX::INFO("Grav jump refused: ship is docked");
			return false;
		}
		auto course = GetRememberedCourse();
		if (course.empty()) {
			REX::INFO("Grav jump refused: no course remembered");
			return false;
		}

		PowerUpGravDrive(ship);

		Route route{ static_cast<std::uint32_t>(course.size()), static_cast<std::uint32_t>(course.size()), course.data() };
		REX::INFO("Starting grav jump: {} leg(s), destination {:08X}", route.size, course.back().destination);
		LogShipValue(ship, kJumpStateValue, "jump state before");
		g_panelJumpShip = ship;
		g_panelJumpStart = Clock::now();
		using func_t = bool(RE::TESObjectREFR*, Route*);
		static REL::Relocation<func_t*> startShipGravJump{ REL::Offset(kStartShipGravJump) };
		startShipGravJump(ship, &route);
		// The game skips the jump without a word if the route fails its range/fuel check; the state value tells.
		LogShipValue(ship, kJumpStateValue, "jump state after");
		LogShipValue(ship, kJumpSpoolValue, "spool after");
		if (GetShipValue(ship, kJumpStateValue) < 1.0f) {
			g_refusalReason = CheckJump(ship, route);
			g_panelJumpShip = nullptr;
			RestoreGravDrivePower();
			return false;
		}
		LogSpoolState(ship, 0);
		return true;
	}

	// Drives the panel's map travel one step per tick, on the game thread.
	class MapTravel
	{
	public:
		explicit MapTravel(std::uint32_t a_destination) :
			_destination(a_destination) {}

		// Returns false when finished.
		bool Tick()
		{
			const auto now = Clock::now();
			const auto menu = GetStarMap();
			if (!menu) {
				if (_executedAt) {
					REX::INFO("Star map closed, travel started");
					return false;
				}
				return now - _start < kTravelTimeout;  // not open yet
			}

			if (!_hidden) {
				SetInterfaceVisible(menu, false);
				_hidden = true;
			}

			if (now - _start >= kTravelTimeout) {
				REX::WARN("Travel did not start in time; showing the star map");
				SetInterfaceVisible(menu, true);
				return false;
			}
			if (now - _start < kMinMapAge || !IsMapReady(menu)) {
				return true;
			}

			if (GetRouteDestination(menu) != _destination) {
				REX::INFO("Plotting remembered course {:08X}", _destination);
				SetRouteDestination(menu, _destination);
				return true;
			}
			if (!_executedAt || now - *_executedAt >= kExecuteRetry) {
				REX::INFO("Executing route to {:08X}", _destination);
				if (!ExecuteRoute(menu)) {
					SetInterfaceVisible(menu, true);
					return false;
				}
				_executedAt = now;
			}
			return true;
		}

	private:
		std::uint32_t                    _destination;
		Clock::time_point                _start = Clock::now();
		std::optional<Clock::time_point> _executedAt;
		bool                             _hidden = false;
	};

	void RunMapTravel()
	{
		const auto destination = GetRememberedDestination();
		if (destination == 0) {
			REX::INFO("Star map opened by the launch panel, but no course is remembered");
			return;
		}
		REX::INFO("Star map opened by the launch panel, traveling to {:08X}", destination);

		auto travel = std::make_shared<MapTravel>(destination);
		std::thread([travel] {
			for (auto running = std::make_shared<std::atomic_bool>(true); *running;) {
				SFSE::GetTaskInterface()->AddTask([travel, running] {
					if (*running && !travel->Tick()) {
						*running = false;
					}
				});
				std::this_thread::sleep_for(kTravelTick);
			}
		}).detach();
	}

	// Watches for the panel's grav jump request (the flag set to 1 without opening the map).
	void WatchForGravJumpRequests()
	{
		std::thread([] {
			while (true) {
				std::this_thread::sleep_for(kFlagPollInterval);
				const auto flag = GetFlag();
				if (flag && flag->value == kRefreshDestinations) {
					SFSE::GetTaskInterface()->AddTask([] {
						RefreshDestinationMenu();
						if (const auto flag = GetFlag()) {
							flag->value = 0.0f;
						}
					});
					std::this_thread::sleep_for(kFlagPollInterval);  // let the task run before looking again
					continue;
				}
				if (!flag || flag->value != kRequestGravJump) {
					continue;
				}
				flag->value = 0.0f;
				if (g_autotestActive && !g_autotestScenarioStarted) {
					REX::INFO("[autotest] ignoring a panel request from before the scenario");
					continue;
				}
				SFSE::GetTaskInterface()->AddTask([] {
					ApplyDestinationChoice();
					if (!StartGravJump()) {
						if (const auto flag = GetFlag()) {
							flag->value = g_refusalReason >= 1 && g_refusalReason <= 3 ? kGravJumpRefused + 2.0f + g_refusalReason : kGravJumpRefused;  // 6 fuel, 7 range, 8 past a rejected system
						}
					}
				});
			}
		}).detach();
	}

	// --- Seat jump: hold a key in the pilot seat to grav jump to the remembered course (no map) ---
	// 210E240 is what the star map's "Execute Route" calls. With the player in the pilot seat in space it plays the cockpit
	// animation, and the vanilla jump follows from the animation's end (GravJumpQTE hooks that step). Everywhere else it
	// fast travels, so every condition is checked here first.
	bool IsGameplayReady();  // defined with the autotest helpers below

	constexpr std::size_t kExecuteShipRoute = 0x210E240;   // void (TESObjectREFR* ship, Route*)
	constexpr std::size_t kPlayerAtHelm = 0x2116770;       // bool (TESObjectREFR* ship, 0, 0, 0): the player sits in the ship's pilot seat
	constexpr std::size_t kRouteStartingFlag = 0x5E6D6D4;  // ONE byte (the game writes it with mov byte ptr; the bytes after it are other flags): 1 from Execute Route until the cockpit animation starts the jump

	// Menus in which a held key must not start a jump.
	bool IsBlockingMenuOpen()
	{
		const auto ui = RE::UI::GetSingleton();
		if (!ui) {
			return true;
		}
		for (const auto name : { "Console", "PauseMenu", "GalaxyStarMapMenu", "LoadingMenu", "MainMenu", "DialogueMenu", "InventoryMenu", "MessageBoxMenu" }) {
			if (ui->IsMenuOpen(name)) {
				return true;
			}
		}
		return false;
	}

	// Power the ship's grav drive really gets (-1 if it has none). The map refuses to execute a route at 0 (while the game's
	// "grav drive needs power" switch is on), and a jump without power would never spool up.
	constexpr std::size_t kSystemEffectivePower = 0x21507A0;   // int (void* system)
	constexpr std::size_t kGravDrivePowerRequired = 0x5EAA5AE;  // bool, read by the map's execute check
	int GetGravDrivePower(RE::TESObjectREFR* a_ship)
	{
		static REL::Relocation<void* (*)(RE::TESObjectREFR*, RE::TESForm*)> getShipSystem{ REL::Offset(kGetShipSystem) };
		static REL::Relocation<int (*)(void*)> getEffectivePower{ REL::Offset(kSystemEffectivePower) };
		const auto systemValue = GetGameForm(kGravDrivePowerValue);
		const auto gravDrive = systemValue ? getShipSystem(a_ship, systemValue) : nullptr;
		return gravDrive ? getEffectivePower(gravDrive) : -1;
	}

	// --- The active quest's target as a route: what the HUD's "Mission" prompt does before it opens the star map ---
	// The game keeps every quest's star map targets in a table (std::map<quest id, std::set<destination id>>, an MSVC tree) and the
	// active quest's id in a global; the prompt plots a route to the first target with a temporary route builder and opens the map on
	// it (decompiled 155F930). The same builder gives the route here with no menu at all, so the fuel/range work happens in the
	// background (CheckGravJump runs on the result before anything is executed).
	// Tree node layout: left 00, parent 08, right 10, isnil 19, map key 20, map value (the set) 28, set element 1C.
	constexpr std::size_t kActiveQuestId = 0x5E6D6C8;       // std::uint32_t
	constexpr std::size_t kQuestTargetTable = 0x5F2FA48;    // pointer to the table's head node
	constexpr std::size_t kRouteBuilderCtor = 0x2104ED0;    // void (builder*)
	constexpr std::size_t kRouteBuilderPlot = 0x2104FF0;    // 0 = route plotted; 2 already there; 3, 4, 5, 6 not possible
	constexpr std::size_t kRouteBuilderFinish = 0x21058F0;  // void (builder*)
	constexpr std::size_t kRouteBuilderCompact = 0x2104C80; // Route* (builder*, Route* out): the legs in the compact form the jump takes
	constexpr std::size_t kRouteBuilderDtor = 0x1560110;    // void (builder*)

	// The first star map target of the active quest, 0 if there is none.
	std::uint32_t GetActiveQuestDestination()
	{
		const auto     base = REL::Offset(0).address();
		std::uint32_t  quest = 0;
		std::uintptr_t head = 0;
		if (!SafeRead(base + kActiveQuestId, quest) || quest == 0 || !SafeRead(base + kQuestTargetTable, head) || !head) {
			return 0;
		}
		std::uintptr_t node = 0;
		std::uintptr_t best = head;
		if (!SafeRead(head + 8, node)) {
			return 0;
		}
		for (int guard = 0; guard < 64 && node; ++guard) {  // lower bound of the quest id
			std::uint8_t  isNil = 1;
			std::uint32_t key = 0;
			if (!SafeRead(node + 0x19, isNil) || isNil || !SafeRead(node + 0x20, key)) {
				break;
			}
			if (key < quest) {
				if (!SafeRead(node + 0x10, node)) {
					break;
				}
			} else {
				best = node;
				if (!SafeRead(node, node)) {
					break;
				}
			}
		}
		std::uint32_t  key = 0;
		std::uintptr_t setHead = 0;
		std::uintptr_t first = 0;
		std::uint32_t  destination = 0;
		if (best == head || !SafeRead(best + 0x20, key) || quest < key || !SafeRead(best + 0x28, setHead) || !setHead ||
			!SafeRead(setHead, first) || !first || first == setHead || !SafeRead(first + 0x1C, destination)) {
			return 0;
		}
		return destination;
	}

	// The legs of a route from where the ship is to a destination (planet or star ID), from the game's own route builder.
	std::vector<RouteLeg> PlotRouteTo(std::uint32_t a_destination, int& a_result)
	{
		static REL::Relocation<void (*)(void*)>                    ctor{ REL::Offset(kRouteBuilderCtor) };
		static REL::Relocation<std::uintptr_t (*)(void*, std::uint32_t)> plot{ REL::Offset(kRouteBuilderPlot) };
		static REL::Relocation<void (*)(void*)>                    finish{ REL::Offset(kRouteBuilderFinish) };
		static REL::Relocation<Route* (*)(void*, Route*)>          compact{ REL::Offset(kRouteBuilderCompact) };
		static REL::Relocation<void (*)(void*)>                    dtor{ REL::Offset(kRouteBuilderDtor) };

		alignas(16) std::byte builder[0x200]{};
		std::vector<RouteLeg> legs;
		ctor(builder);
		a_result = static_cast<int>(plot(builder, a_destination));
		if (a_result == 0) {
			finish(builder);
			Route out{};
			compact(builder, &out);
			for (std::uint32_t i = 0; i < out.size && out.legs; ++i) {
				legs.push_back(out.legs[i]);
			}
		}
		dtor(builder);
		return legs;
	}

	struct PlottedRoute
	{
		std::vector<RouteLeg> legs;
		int                   result{ -1 };
		Clock::time_point     when{};
	};

	// The route the game's builder plots from where the ship is now to a destination, kept for a few seconds: the prompt asks every tick
	// and the route builder does real path finding. Both kinds of target (the mission and the plotted course) go through this, so both are
	// planned fresh from the ship's current position, whatever was plotted earlier.
	const PlottedRoute& GetPlottedRoute(std::uint32_t a_destination)
	{
		static std::map<std::uint32_t, PlottedRoute>               cache;
		static std::map<std::uint32_t, std::pair<int, std::size_t>> logged;  // what the log already says about each destination
		auto& entry = cache[a_destination];
		if (entry.when == Clock::time_point{} || Clock::now() - entry.when > std::chrono::seconds(4)) {
			entry = {};
			entry.when = Clock::now();
			const auto plotStart = Clock::now();
			entry.legs = PlotRouteTo(a_destination, entry.result);
			const auto        plotMicros = std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - plotStart).count();
			static std::int64_t s_worstPlot = 0;  // what the route builder costs: every 4 s per destination while the prompt is up
			s_worstPlot = std::max<std::int64_t>(s_worstPlot, plotMicros);
			const auto summary = std::make_pair(entry.result, entry.legs.size());
			if (const auto it = logged.find(a_destination); it == logged.end() || it->second != summary) {
				logged[a_destination] = summary;
				std::string stops;
				for (const auto& leg : entry.legs) {
					stops += std::format("{}{} {:08X}>{:08X}", stops.empty() ? "" : ", ", DestinationName(leg.system), leg.system, leg.destination);
				}
				REX::INFO("Route to {:08X} ({}): route builder result {}, {} leg(s) [{}]; plotting took {} us (worst so far {} us)", a_destination, DestinationName(a_destination),
					entry.result, entry.legs.size(), stops, plotMicros, s_worstPlot);
			}
		}
		return entry;
	}

	// --- Jumping to a neighbouring system from the list ---
	std::atomic<std::uint32_t> g_selectedSystem{ 0 };  // the star picked in the nearby list while it is open (0: none)

	// The route builder needs a planet to go to, so a system is reached through one of its planets (the first one). Which system a planet belongs to is
	// a table lookup in the game's galaxy data (the function the route builder itself starts with: 231F9B0(out, id) writes the system's ID to out[0]; 0 for an
	// ID that is not a planet), so the whole list of planets is matched to systems once, in well under a millisecond per hundred planets, with no route plotting.
	constexpr std::size_t kSystemOfPlanet = 0x231F9B0;

	std::uint32_t SystemOfPlanet(std::uint32_t a_planet)
	{
		static REL::Relocation<void* (*)(std::int32_t*, std::uint32_t, void*, void*)> systemOf{ REL::Offset(kSystemOfPlanet) };
		std::int32_t out[8]{};
		systemOf(out, a_planet, nullptr, nullptr);
		return static_cast<std::uint32_t>(out[0]);
	}

	std::map<std::uint32_t, std::vector<std::uint32_t>>& GetPlanetOfSystem()  // star -> its planets, the likeliest destinations first
	{
		static std::map<std::uint32_t, std::vector<std::uint32_t>> table;
		static bool                                                 built = false;
		if (!built) {
			built = true;
			const auto began = Clock::now();
			std::vector<std::uint32_t> planets;
			for (const auto& entry : g_names) {
				const auto form = RE::TESForm::LookupByID(entry.first);
				if (form && form->GetFormType() == RE::FormType::kPNDT) {
					planets.push_back(entry.first);
				}
			}
			std::sort(planets.begin(), planets.end(), [](std::uint32_t a, std::uint32_t b) {
				const auto internal = [](std::uint32_t id) {
					const auto it = g_names.find(id);
					return it == g_names.end() || it->second.empty() || it->second[0] == '_';  // editor records ("_UC06ShipBattle"), not places to go to
				};
				return std::make_pair(internal(a), a) < std::make_pair(internal(b), b);
			});
			const bool ok = RunGuarded(
				[](void* a_planets) {
					for (const auto id : *static_cast<std::vector<std::uint32_t>*>(a_planets)) {
						if (const auto star = SystemOfPlanet(id)) {
							table[star].push_back(id);
						}
					}
				},
				&planets, "planet to system lookup");
			REX::INFO("Nearby list: {} planets and moons, {} systems matched to a planet in {} us{}", planets.size(), table.size(),
				std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - began).count(), ok ? "" : " (FAULT, lookup abandoned)");
		}
		return table;
	}

	// The planets to try for a system, best first (the first with a route is used).
	std::vector<std::uint32_t> PlanetsOfSystem(std::uint32_t a_star)
	{
		const auto& table = GetPlanetOfSystem();
		const auto  it = table.find(a_star);
		if (it == table.end()) {
			return {};
		}
		return { it->second.begin(), it->second.begin() + std::min<std::size_t>(it->second.size(), 6) };
	}

	struct JumpTarget
	{
		std::uint32_t         destination{ 0 };  // where the jump is meant to end up (planet / star ID)
		std::vector<RouteLeg> legs;              // the whole route from here, from the game's route builder
		std::string           label;
		bool                  mission{ false };
	};

	// What the held key jumps to right now. The jump belongs to what the HUD has focused (E):
	//  - the mission marker (the HUD shows the "Mission" prompt): the active quest's target, whatever course is plotted;
	//  - anything else (a ship, a station ...): nothing. The prompt goes and the key does nothing;
	//  - nothing focused (for a moment, so a switch from one target to another doesn't flash it): the course plotted in the star map.
	// Nothing to jump to (already there, no route): nothing.
	// a_why (if given) gets the reason when there is nothing to jump to, for the log.
	std::optional<JumpTarget> ResolveJumpTarget(const HudUi::PromptBar& a_bar, std::string* a_why = nullptr, bool a_startingJump = false)
	{
		const auto why = [&](std::string a_text) {
			if (a_why) {
				*a_why = std::move(a_text);
			}
		};
		if (const auto system = g_selectedSystem.load()) {  // the list is open (looking left): the picked system
			if (!a_startingJump) {
				why("the list is open");  // the list is only a display: the route to the picked system is worked out when the jump starts
				return std::nullopt;
			}
			for (const auto planet : PlanetsOfSystem(system)) {
				const auto& route = GetPlottedRoute(planet);
				if (!route.legs.empty()) {
					static std::set<std::uint32_t> logged;
					if (logged.insert(system).second) {
						REX::INFO("Nearby list: {} is reached through {} ({:08X})", DestinationName(system), DestinationName(planet), planet);
					}
					return JumpTarget{ planet, route.legs, DestinationName(system), false };
				}
			}
			why(std::format("no jump route to {} (no planet of it can be plotted)", DestinationName(system)));
			return std::nullopt;
		}
		static Clock::time_point s_lastFocus = Clock::now();
		const auto               now = Clock::now();
		const bool               mission = a_bar.missionShown;
		if (mission || a_bar.targetFocused) {
			s_lastFocus = now;
		}
		if (!mission && a_bar.targetFocused) {
			why("another target is focused");
			return std::nullopt;
		}
		if (!mission && now - s_lastFocus < std::chrono::milliseconds(300)) {
			why("a target was just released");
			return std::nullopt;
		}
		const std::uint32_t destination = mission ? GetActiveQuestDestination() : GetRememberedDestination();
		if (!destination) {
			why(mission ? "the mission has no star map target" : "no course plotted");
			return std::nullopt;
		}
		const auto& route = GetPlottedRoute(destination);
		if (route.legs.empty()) {
			why(std::format("no jump route to {} (route builder result {}: {})", DestinationName(destination), route.result,
				route.result == 2 ? "already there" : "not possible"));
			return std::nullopt;
		}
		return JumpTarget{ destination, route.legs, DestinationName(destination), mission };
	}

	// --- The hand-off between the game thread and the UI thread ---
	// The HUD's scripts only run safely on the game's UI thread: it advances the menus there while the game's own update runs on other threads,
	// and script calls from any other thread corrupted the movie (a crash dump: the game died in its script engine while a plugin thread was
	// calling into it). So the UI thread (a callback run once per frame, see HudUi::InstallUiThreadHook) is the only one that touches the HUD:
	// it reads the prompt bar and draws the prompt. The game thread decides from the game's state and from that last reading.
	std::mutex        g_hudShare;       // protects the three values below; nothing else is done while it is held
	HudUi::PromptBar  g_hudBar;         // the prompt bar as the UI thread last read it
	Clock::time_point g_hudBarAt{};
	Prompt::State     g_promptWanted;   // what the prompt should show (the UI thread adds the key and the hold progress)

	// The UI thread's last reading of the HUD, if it is fresh enough to decide from.
	std::optional<HudUi::PromptBar> GetHudBar()
	{
		std::scoped_lock lock{ g_hudShare };
		if (!g_hudBar.found || Clock::now() - g_hudBarAt > std::chrono::milliseconds(400)) {
			return std::nullopt;
		}
		return g_hudBar;
	}

	// The ship the player flies, if the player sits in its pilot seat in space and no jump is under way (game thread).
	RE::TESObjectREFR* GetHelmShip(bool a_requireIdle, const char** a_why)
	{
		static REL::Relocation<bool (*)(RE::TESObjectREFR*, void*, void*, void*)> playerAtHelm{ REL::Offset(kPlayerAtHelm) };
		const auto player = RE::PlayerCharacter::GetSingleton();
		const auto ship = player ? player->GetSpaceship(true) : nullptr;
		if (!ship || !ship->IsInSpace(false) || ship->IsSpaceshipDocked() || !playerAtHelm(ship, nullptr, nullptr, nullptr)) {
			if (a_why) {
				*a_why = "the player is not in the pilot seat of a ship in flight";
			}
			return nullptr;
		}
		const auto routeFlag = *reinterpret_cast<const std::uint8_t*>(REL::Offset(kRouteStartingFlag).address());
		if (a_requireIdle && (routeFlag != 0 || GetShipValue(ship, kJumpStateValue) >= 1.0f)) {
			if (a_why) {
				*a_why = "a jump is already under way";
			}
			return nullptr;
		}
		return ship;
	}

	// The game's own jump check (fuel, range, unexplored systems) on some legs; its numbers come back in a_info.
	int CheckLegs(RE::TESObjectREFR* a_ship, std::vector<RouteLeg> a_legs, JumpCheckInfo& a_info)
	{
		static REL::Relocation<int(RE::TESObjectREFR*, Route*, JumpCheckInfo*, std::int32_t, bool, bool)> check{ REL::Offset(kCheckGravJump) };
		Route route{ static_cast<std::uint32_t>(a_legs.size()), static_cast<std::uint32_t>(a_legs.size()), a_legs.data() };
		return check(a_ship, &route, &a_info, 0, false, false);
	}

	std::string Upper(std::string a_text)
	{
		std::transform(a_text.begin(), a_text.end(), a_text.begin(), [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
		return a_text;
	}

	// What a hold of the key does: jump the whole way, or as far along the route as the fuel allows.
	struct JumpPlan
	{
		std::vector<RouteLeg> legs;        // what gets executed
		std::string           label;       // where that ends up (upper case)
		int                   reach{ 0 };  // jumps the ship can make now ...
		int                   total{ 0 };  // ... of the whole route
		std::string           problem;     // short text for the prompt when no jump is possible right now ("" when one is): a refusal is never silent
	};

	// The same tests the game's star map applies, except that a route the ship can only fly part of is not refused: the check names the first
	// leg it can't do (fuel runs out, a leg is longer than the range, or the route passes an unexplored system), and the legs before it are
	// the part of the route the ship can fly now.
	JumpPlan PlanJump(RE::TESObjectREFR* a_ship, const JumpTarget& a_target)
	{
		JumpPlan plan;
		plan.total = static_cast<int>(a_target.legs.size());
		plan.label = Upper(a_target.label);
		if (a_target.legs.empty()) {
			plan.problem = "NO ROUTE";
			return plan;
		}
		const bool powerRequired = *reinterpret_cast<const std::uint8_t*>(REL::Offset(kGravDrivePowerRequired).address()) != 0;
		if (powerRequired && GetGravDrivePower(a_ship) < 1) {
			plan.problem = "NO POWER TO GRAV DRIVE";
			return plan;
		}
		JumpCheckInfo info{};
		const int     result = CheckLegs(a_ship, a_target.legs, info);
		if (result == 0) {
			plan.legs = a_target.legs;
			plan.reach = plan.total;
			return plan;
		}
		const int reach = info.failedLeg > 0 && info.failedLeg < plan.total ? info.failedLeg : 0;
		if (reach > 0) {
			std::vector<RouteLeg> head(a_target.legs.begin(), a_target.legs.begin() + reach);
			JumpCheckInfo         headInfo{};
			if (CheckLegs(a_ship, head, headInfo) == 0) {
				plan.label = Upper(DestinationName(head.back().system));
				plan.legs = std::move(head);
				plan.reach = reach;
				return plan;
			}
		}
		switch (result) {
		case 1: {
			JumpCheckInfo firstInfo{};
			CheckLegs(a_ship, { a_target.legs.front() }, firstInfo);  // the first jump alone: what it costs
			plan.problem = std::format("NOT ENOUGH FUEL  NEED {:.0f}", std::ceil(firstInfo.fuelNeeded));
			break;
		}
		case 2:
			plan.problem = "OUT OF RANGE";
			break;
		case 3:
			plan.problem = "UNEXPLORED SYSTEM AHEAD";
			break;
		default:
			plan.problem = "JUMP NOT POSSIBLE";
			break;
		}
		return plan;
	}

	void LandOnSelectedSite();  // defined with the landing list below

	// Game thread.
	void TrySeatJump()
	{
		if (!IsGameplayReady() || IsBlockingMenuOpen()) {
			return;
		}
		if (g_rightOpen) {  // looking to the right is for landing: the jump key lands on the selected site, it never starts a grav jump
			LandOnSelectedSite();
			return;
		}
		const char* why = "";
		const auto  ship = GetHelmShip(true, &why);
		if (!ship) {
			REX::INFO("Seat jump: ignored, {}", why);
			return;
		}
		const auto routeFlag = reinterpret_cast<std::uint8_t*>(REL::Offset(kRouteStartingFlag).address());
		auto bar = GetHudBar();
		if (!bar && g_selectedSystem.load()) {
			bar = HudUi::PromptBar{};  // free look hides part of the HUD: a system picked in the list needs no reading of it
		}
		const auto target = bar ? ResolveJumpTarget(*bar, nullptr, true) : std::nullopt;
		if (!target) {
			REX::INFO("Seat jump: ignored, nothing to jump to now (HUD prompts: {})", !bar ? "no fresh reading of the HUD" : bar->labels.empty() ? "none" : bar->labels);
			return;
		}
		auto plan = PlanJump(ship, *target);
		if (!plan.problem.empty()) {
			REX::INFO("Seat jump: refused ({}) on the way to {}", plan.problem, target->label);
			auto  legs = target->legs;  // the route the game reads must stay writable memory of its own
			Route route{ static_cast<std::uint32_t>(legs.size()), static_cast<std::uint32_t>(legs.size()), legs.data() };
			CheckJump(ship, route);  // logs the numbers (fuel, range, unexplored system)
			HudUi::PlaySound("UICockpitHUDWeaponChargeDepleted");  // the same "can't" sound the game's HUD uses
			Prompt::NotifyRefused();                               // and the prompt's own "click failed" animation
			return;
		}
		auto legs = plan.legs;
		if (plan.reach < plan.total) {
			// The fuel runs out on the way: jump to the last system it reaches. The game's route builder plots the route to that system the
			// way the star map would; the first part of the long route is the fallback.
			REX::INFO("Seat jump: fuel {:.1f} covers {} of {} jump(s) to {}; going to {}", GetShipValue(ship, kShipValueC), plan.reach, plan.total, target->label, plan.label);
			int           result = -1;
			auto          direct = PlotRouteTo(plan.legs.back().system, result);
			JumpCheckInfo info{};
			if (result == 0 && !direct.empty() && CheckLegs(ship, direct, info) == 0) {
				legs = std::move(direct);
			} else {
				REX::INFO("Seat jump: no direct route to {} (builder result {}); using the first {} leg(s) of the long route as they are", plan.label, result, plan.reach);
			}
		}
		Route      route{ static_cast<std::uint32_t>(legs.size()), static_cast<std::uint32_t>(legs.size()), legs.data() };
		const auto power = GetGravDrivePower(ship);

		REX::INFO("Seat jump: executing the route to {} ({} leg(s), {}), grav drive power {}", plan.label, route.size,
			target->mission ? "mission target" : "plotted course", power);
		static REL::Relocation<void (*)(RE::TESObjectREFR*, Route*)> executeShipRoute{ REL::Offset(kExecuteShipRoute) };
		g_seatJump = true;  // the arrival is not a panel jump along the remembered course
		executeShipRoute(ship, &route);
		REX::INFO("Seat jump: route executed (route flag {}, jump state {})", static_cast<int>(*routeFlag), GetShipValue(ship, kJumpStateValue));
	}

	// Input thread: hand over to the game thread.
	void OnSeatJumpHold()
	{
		SFSE::GetTaskInterface()->AddTask([] {
			if (!RunGuarded([](void*) { TrySeatJump(); }, nullptr, "seat jump")) {
				REX::WARN("The seat jump faulted (logged above); it stays available for the next try");
			}
		});
	}

	// The tests above are cheap but the prompt asks 20 times a second: keep the answer for half a second.
	JumpPlan CachedJumpPlan(RE::TESObjectREFR* a_ship, const JumpTarget& a_target)
	{
		struct Entry
		{
			std::uint32_t     destination{ 0 };
			bool              mission{ false };
			std::size_t       legs{ 0 };
			Clock::time_point when{};
			JumpPlan          plan;
		};
		static Entry cache;
		if (cache.destination != a_target.destination || cache.mission != a_target.mission || cache.legs != a_target.legs.size() ||
			Clock::now() - cache.when > std::chrono::milliseconds(500)) {
			cache.destination = a_target.destination;
			cache.mission = a_target.mission;
			cache.legs = a_target.legs.size();
			cache.when = Clock::now();
			cache.plan = PlanJump(a_ship, a_target);
		}
		return cache.plan;
	}

	// --- Neighbouring star systems (one jump away) ---
	// The game's own check on a one-leg route to each star tells the distance from the ship's system (0 = the ship's own system) and whether the
	// ship's range reaches it (result 2 = too far). No star map is involved.
	struct Neighbour
	{
		std::uint32_t system;
		float         distance;  // parsecs
		int           result;    // 0 reachable now, 1 not enough fuel, 3 other
	};
	std::mutex             g_nearbyLock;
	std::uint32_t          g_nearbyHome{ 0 };  // the ship's own system
	std::vector<Neighbour> g_nearby;           // sorted by distance

	void ScanNeighbours(RE::TESObjectREFR* a_ship)
	{
		// the stars among the known names (the game keeps them in the galaxy, not in the data handler's form lists)
		static std::vector<std::uint32_t> s_stars;
		if (s_stars.empty()) {
			for (const auto& entry : g_names) {
				const auto form = RE::TESForm::LookupByID(entry.first);
				if (form && form->GetFormType() == RE::FormType::kSTDT) {
					s_stars.push_back(entry.first);
				}
			}
			REX::INFO("Neighbours: {} star systems found among {} names", s_stars.size(), g_names.size());
			if (s_stars.empty()) {
				s_stars.push_back(0);  // do not search again
			}
		}
		std::vector<Neighbour> found;
		std::uint32_t          home = 0;
		int                    checked = 0;
		for (const auto id : s_stars) {
			if (!id) {
				continue;
			}
			JumpCheckInfo info{};
			const int     result = CheckLegs(a_ship, { RouteLeg{ id, id } }, info);
			++checked;
			if (info.distance <= 0.0f) {
				home = id;
			} else if (result != 2) {
				found.push_back({ id, info.distance, result });
			}
		}
		std::sort(found.begin(), found.end(), [](const Neighbour& a, const Neighbour& b) { return a.distance < b.distance; });
		static std::uint32_t s_lastHome = 0xFFFFFFFF;
		static std::size_t   s_lastCount = ~std::size_t(0);
		if (home != s_lastHome || found.size() != s_lastCount) {
			s_lastHome = home;
			s_lastCount = found.size();
			std::string list;
			for (const auto& n : found) {
				list += std::format(" {}({:.1f}pc{})", DestinationName(n.system), n.distance, n.result == 0 ? "" : n.result == 1 ? ",fuel" : ",?");
			}
			REX::INFO("Neighbours: ship in system {:08X} ({}); {} stars checked; {} one jump away:{}", home, home ? DestinationName(home) : "unknown", checked, found.size(), list);
		}
		std::scoped_lock lock{ g_nearbyLock };
		g_nearby = std::move(found);
		g_nearbyHome = home;
	}

	// When a plotted course is no longer wanted: after each arrival, from the ship's system (found like the neighbours: the system at distance 0)
	//  - the ship is in the course's last system: the course is done;
	//  - the ship is in some other system that is on the course: it is on its way, the rest of the course stays;
	//  - anywhere else (a jump from the list, to a mission, to somewhere else on the map): the plan is dead.
	// A mission jump counts like any other. Game thread, at the helm.
	void CheckCourseAfterArrival(RE::TESObjectREFR* a_ship)
	{
		ScanNeighbours(a_ship);
		std::uint32_t home = 0;
		{
			std::scoped_lock lock{ g_nearbyLock };
			home = g_nearbyHome;
		}
		std::scoped_lock lock{ g_courseLock };
		if (g_rememberedCourse.empty()) {
			return;
		}
		if (!home) {
			REX::INFO("Course: arrived, but the ship's system is unknown; the course is kept");
			return;
		}
		const char* verdict = nullptr;
		if (g_rememberedCourse.back().system == home) {
			verdict = "the end of the course is reached";
		} else if (std::none_of(g_rememberedCourse.begin(), g_rememberedCourse.end(), [home](const RouteLeg& leg) { return leg.system == home; })) {
			verdict = "the ship went somewhere that is not on the course";
		}
		REX::INFO("Course: arrived in {} ({:08X}): {}", DestinationName(home), home, verdict ? std::format("course cleared, {}", verdict) : "on the course, kept");
		if (verdict) {
			g_rememberedCourse.clear();
		}
	}

	// Logs which camera state the player has, whenever it changes (to find out what the free look in the pilot seat is).
	void LogCameraState()
	{
		const auto camera = RE::PlayerCamera::GetSingleton();
		if (!camera) {
			return;
		}
		int index = -1;
		for (int i = 0; i < static_cast<int>(RE::CameraState::kTotal); ++i) {
			if (camera->cameraStates[i] == camera->currentState) {
				index = i;
				break;
			}
		}
		static int s_last = -2;
		static int s_lines = 0;
		if (index != s_last && s_lines < 120) {
			s_last = index;
			++s_lines;
			REX::INFO("Camera state: {} (index {}, pointer {:p})", index, index, camera->currentState);
		}
	}

	// How far the head is turned in the pilot seat (free look), in degrees from the ship's nose (negative: left). The camera never changes state in
	// free look; its rotation against the ship's is what changes. Measured in play: the camera's X axis points where it looks.
	bool GetHeadYaw(RE::TESObjectREFR*, float& a_yaw)
	{
		// The camera's own rotation (relative to its parent node, the cockpit) is what the free look changes: it follows the head one for one and does not
		// depend on the ship. The angle against the ship's root node was tried first, but that node is not rigidly tied to the cockpit camera: the angle
		// drifted whenever the ship turned, and the list popped up by itself.
		const auto camera = RE::PlayerCamera::GetSingleton();
		if (!camera || !camera->cameraRoot) {
			return false;
		}
		const auto look = camera->cameraRoot->local.rotate * RE::NiPoint3{ 1, 0, 0 };
		a_yaw = std::atan2(look.x, look.y) * 57.29578f;
		static float s_last = 1000.0f;
		static int   s_lines = 0;
		if (std::fabs(a_yaw - s_last) > 10.0f && s_lines < 60) {  // a bounded trace for checking the numbers
			++s_lines;
			s_last = a_yaw;
			REX::INFO("Head yaw {:.0f} degrees (the camera's rotation in the cockpit)", a_yaw);
		}
		return true;
	}

	// An angle difference brought into -180..180 degrees.
	float WrapAngle(float a_degrees)
	{
		while (a_degrees > 180.0f) {
			a_degrees -= 360.0f;
		}
		while (a_degrees < -180.0f) {
			a_degrees += 360.0f;
		}
		return a_degrees;
	}

	// The lists belong to the free look of the pilot seat, which is its own camera state (index 8 in the game's list of camera states; the normal cockpit view is
	// state 0). The head angle is measured against a different baseline in each state: about 91 degrees at rest in the normal view and about -5 in free look. The
	// old way took the first reading after sitting down as the reference, whatever the state was, and compared later readings of another state with it: that is how
	// a list got stuck open while the other one was out of reach (a 96 degree error). Now the lists exist only in the free look state, with its own reference.
	constexpr int kFreeLookState = 8;

	int CurrentCameraStateIndex()
	{
		const auto camera = RE::PlayerCamera::GetSingleton();
		if (!camera || !camera->currentState) {
			return -1;
		}
		for (int i = 0; i < 24; ++i) {
			if (camera->cameraStates[i] == camera->currentState) {
				return i;
			}
		}
		return -1;
	}

	// True in the free look camera; a_changed is set when the camera state is not the one of the previous call (the angle eases from the old pose to the new one for
	// a moment after such a change, e.g. from 90 degrees on its way to the free look pose).
	bool FreeLookViewActive(bool* a_changed)
	{
		const int  state = CurrentCameraStateIndex();
		const bool free = state == kFreeLookState;
		static int s_lastState = -2;
		static int s_lines = 0;
		*a_changed = state != s_lastState;
		if (state != s_lastState && s_lines < 60) {
			++s_lines;
			REX::INFO("Head: camera state {} -> {}: the lists {}", s_lastState, state, free ? "work (free look)" : "stay closed (not the free look camera)");
		}
		s_lastState = state;
		return free;
	}

	// --- The galaxy's own data: where each system is ---
	// 2334600(from, to, float[3]) is what the jump distance is made of (2334530): the offset between two systems' positions (the galaxy database's component
	// "CTSystemParsecLocation", read with 1409117A0), in parsecs. Returns true when both systems have a position.
	bool CallSystemOffset(std::uint32_t a_from, std::uint32_t a_to, float* a_out)
	{
		__try {
			return (reinterpret_cast<std::uint64_t (*)(std::uint32_t, std::uint32_t, float*)>(REL::Offset(0x2334600).address())(a_from, a_to, a_out) & 0xFF) != 0;
		} __except (1) {
			return false;
		}
	}

	// --- Quests with a place to go to (read-only survey, to the log) ---
	// The game keeps a table of the star map targets of the quests that have one (std::map<quest id, std::set<place id>>, the same table the "Mission" jump reads
	// for the active quest). This walks all of it once: which quests, their flags, their places and the system each place is in.
	struct TreeNode  // MSVC std::map / std::set node, as far as it is read here
	{
		static constexpr std::size_t kLeft = 0x00, kParent = 0x08, kRight = 0x10, kIsNil = 0x19;
	};

	bool NodeIsNil(std::uintptr_t a_node)
	{
		std::uint8_t nil = 1;
		return !a_node || !SafeRead(a_node + TreeNode::kIsNil, nil) || nil != 0;
	}

	// the next node in order (the head node's left is the first node, the head is "nil")
	std::uintptr_t NextNode(std::uintptr_t a_node)
	{
		std::uintptr_t right = 0;
		if (!SafeRead(a_node + TreeNode::kRight, right)) {
			return 0;
		}
		if (!NodeIsNil(right)) {
			std::uintptr_t n = right, left = 0;
			for (int guard = 0; guard < 64 && SafeRead(n + TreeNode::kLeft, left) && !NodeIsNil(left); ++guard) {
				n = left;
			}
			return n;
		}
		std::uintptr_t n = a_node, parent = 0;
		for (int guard = 0; guard < 64 && SafeRead(n + TreeNode::kParent, parent) && !NodeIsNil(parent); ++guard) {
			std::uintptr_t parentRight = 0;
			if (!SafeRead(parent + TreeNode::kRight, parentRight) || parentRight != n) {
				return parent;
			}
			n = parent;
		}
		return 0;
	}

	void SurveyQuestTargets()
	{
		const auto     base = REL::Offset(0).address();
		std::uintptr_t head = 0;
		std::uint32_t  active = 0;
		SafeRead(base + kActiveQuestId, active);
		if (!SafeRead(base + kQuestTargetTable, head) || !head) {
			REX::INFO("Quest survey: the quest target table was not found");
			return;
		}
		std::uintptr_t node = 0;
		SafeRead(head + TreeNode::kLeft, node);
		int quests = 0, places = 0;
		REX::INFO("Quest survey begins (the active quest is {:08X} {})", active, active ? DestinationName(active) : "none");
		for (int guard = 0; guard < 400 && !NodeIsNil(node); ++guard, node = NextNode(node)) {
			std::uint32_t quest = 0;
			std::uintptr_t setHead = 0;
			if (!SafeRead(node + 0x20, quest) || !SafeRead(node + 0x28, setHead) || !setHead) {
				continue;
			}
			++quests;
			std::uint16_t flags = 0;
			std::uint8_t  type = 0;
			std::int8_t   priority = 0;
			if (const auto form = RE::TESForm::LookupByID(quest); form && form->GetFormType() == RE::FormType::kQUST) {
				const auto q = static_cast<RE::TESQuest*>(form);
				flags = q->data.flags;
				type = q->data.questType;
				priority = q->data.priority;
			}
			std::string where;
			std::uintptr_t first = 0, p = 0;
			SafeRead(setHead + TreeNode::kLeft, first);
			p = first;
			for (int g2 = 0; g2 < 40 && !NodeIsNil(p); ++g2, p = NextNode(p)) {
				std::uint32_t place = 0;
				if (!SafeRead(p + 0x1C, place)) {
					continue;
				}
				++places;
				const auto    form = RE::TESForm::LookupByID(place);
				const auto    ftype = form ? form->GetFormType() : RE::FormType::kNONE;
				std::uint32_t system = 0;
				if (ftype == RE::FormType::kSTDT) {
					system = place;
				} else if (ftype == RE::FormType::kPNDT) {
					system = SystemOfPlanet(place);
				}
				where += std::format(" [{:08X} {} type {} system {}]", place, DestinationName(place), static_cast<int>(ftype), system ? DestinationName(system) : "?");
			}
			REX::INFO("Quest {:08X} \"{}\"{} flags {:04X} type {} priority {}:{}", quest, DestinationName(quest), quest == active ? " (ACTIVE)" : "", flags, type, priority, where);
		}
		REX::INFO("Quest survey ends: {} quest(s) with star map targets, {} place(s)", quests, places);
	}

	// --- Where a quest points: the star map targets of ANY started quest ---
	// The PLAYER (the global at RVA 5F43230 is the player singleton) holds a hash map at +0x910 / +0x918 (0x18-byte slots, a slot is free when the int at +0x10 is
	// -1): one entry per started quest objective that has targets: key = the objective (its quest at +0x58, its flags at +0x114: bit 11 = the TRACKED quest's
	// objective), value = a list of lists of targets. The game turns the tracked quest's targets into star map targets with 156D420, which calls 1546330(player,
	// target) for each target; that puts the target's STAR into three global containers (std::map / std::set trees: head pointers at RVA 5F2FA48, 5F2FA28 and
	// 5F2FA38, element counts at 5F2FA50, 5F2FA30 and 5F2FA40). The outer map is keyed by the star, its value is the set of places in that star (planet ids, set
	// element u32 at +0x1C).
	// To get any quest's targets: its objective entries are walked here, and 1546330 is run for each target with the three containers swapped for empty ones (put
	// back at once). Game thread only.
	struct QuestTarget
	{
		std::uint32_t system{ 0 };
		std::uint32_t place{ 0 };  // a planet / moon of that system, 0 when the target is the star itself
	};

	std::uintptr_t g_walkFaultRip = 0;      // where the last faulting call stopped (module offset), and what it touched
	std::uintptr_t g_walkFaultAddress = 0;
	std::uint32_t  g_walkFaultCode = 0;

	struct AddTargetArgs
	{
		std::uintptr_t player;
		std::uintptr_t target;
	};

	void AddQuestTarget(void* a_args)
	{
		const auto args = static_cast<AddTargetArgs*>(a_args);
		reinterpret_cast<void* (*)(std::uintptr_t, std::uintptr_t)>(REL::Offset(0x1546330).address())(args->player, args->target);
	}

	// The target pointers of a quest's entries in the player's map; a_tracked is set when one of its objectives is the tracked one.
	std::vector<std::uintptr_t> CollectQuestTargets(std::uintptr_t a_quest, bool* a_tracked)
	{
		std::vector<std::uintptr_t> targets;
		const auto                  player = reinterpret_cast<std::uintptr_t>(RE::PlayerCharacter::GetSingleton());
		std::uint64_t               entries = 0, count = 0;
		if (!player || !SafeRead(player + 0x910, entries) || !SafeRead(player + 0x918, count) || !entries || count > 4096) {
			return targets;
		}
		for (std::uint64_t i = 0; i < count; ++i) {
			const auto    entry = static_cast<std::uintptr_t>(entries + i * 0x18);
			std::int32_t  tag = 0;
			std::uint64_t key = 0, value = 0, owner = 0;
			if (!SafeRead(entry + 0x10, tag) || tag == -1 || !SafeRead(entry, key) || !key || !SafeRead(entry + 8, value) || !value ||
				!SafeRead(static_cast<std::uintptr_t>(key) + 0x58, owner) || owner != a_quest) {
				continue;
			}
			std::uint32_t flags = 0;
			if (a_tracked && SafeRead(static_cast<std::uintptr_t>(key) + 0x114, flags) && (flags >> 11 & 1)) {
				*a_tracked = true;
			}
			std::uint32_t outer = 0;
			std::uint64_t outerData = 0;
			if (!SafeRead(static_cast<std::uintptr_t>(value), outer) || !SafeRead(static_cast<std::uintptr_t>(value) + 8, outerData) || outer > 64) {
				continue;
			}
			for (std::uint32_t a = 0; a < outer; ++a) {
				std::uint64_t inner = 0, innerData = 0;
				std::uint32_t innerCount = 0;
				if (!SafeRead(static_cast<std::uintptr_t>(outerData) + 8ull * a, inner) || !SafeRead(static_cast<std::uintptr_t>(inner), innerCount) ||
					!SafeRead(static_cast<std::uintptr_t>(inner) + 8, innerData) || innerCount > 64) {
					continue;
				}
				for (std::uint32_t b = 0; b < innerCount; ++b) {
					std::uint64_t target = 0;
					if (SafeRead(static_cast<std::uintptr_t>(innerData) + 8ull * b, target) && target) {
						targets.push_back(static_cast<std::uintptr_t>(target));
					}
				}
			}
		}
		return targets;
	}

	std::vector<QuestTarget> GetQuestTargets(std::uint32_t a_questId, bool* a_tracked = nullptr)
	{
		std::vector<QuestTarget> out;
		const auto               form = RE::TESForm::LookupByID(a_questId);
		if (!form || form->GetFormType() != RE::FormType::kQUST) {
			return out;
		}
		const auto targets = CollectQuestTargets(reinterpret_cast<std::uintptr_t>(form), a_tracked);
		if (targets.empty()) {
			return out;
		}
		struct Slot
		{
			std::size_t head, size;
		};
		static const Slot         slots[3] = { { 0x5F2FA48, 0x5F2FA50 }, { 0x5F2FA28, 0x5F2FA30 }, { 0x5F2FA38, 0x5F2FA40 } };
		alignas(16) static std::uint8_t spare[3][0x40];  // the empty containers: a head node each (never freed, never handed to the game's allocator)
		const auto                  base = REL::Offset(0).address();
		std::uintptr_t              savedHead[3]{};
		std::uint64_t               savedSize[3]{};
		for (int i = 0; i < 3; ++i) {
			if (!SafeRead(base + slots[i].head, savedHead[i]) || !savedHead[i] || !SafeRead(base + slots[i].size, savedSize[i])) {
				return out;  // the containers are not where they should be: touch nothing
			}
		}
		for (int i = 0; i < 3; ++i) {
			std::memset(spare[i], 0, sizeof(spare[i]));
			const auto head = reinterpret_cast<std::uintptr_t>(spare[i]);
			*reinterpret_cast<std::uintptr_t*>(head) = head;
			*reinterpret_cast<std::uintptr_t*>(head + 8) = head;
			*reinterpret_cast<std::uintptr_t*>(head + 0x10) = head;
			*reinterpret_cast<std::uint16_t*>(head + 0x18) = 0x101;
			*reinterpret_cast<std::uintptr_t*>(base + slots[i].head) = head;
			*reinterpret_cast<std::uint64_t*>(base + slots[i].size) = 0;
		}
		bool       ok = true;
		const auto player = reinterpret_cast<std::uintptr_t>(RE::PlayerCharacter::GetSingleton());
		for (const auto target : targets) {
			AddTargetArgs args{ player, target };
			if (!CallSurvivingFault(&AddQuestTarget, &args, &g_walkFaultRip, &g_walkFaultCode, &g_walkFaultAddress)) {
				ok = false;
				break;
			}
		}
		const auto outer = reinterpret_cast<std::uintptr_t>(spare[0]);
		std::uintptr_t node = 0;
		SafeRead(outer + TreeNode::kLeft, node);
		for (int guard = 0; guard < 64 && !NodeIsNil(node); ++guard, node = NextNode(node)) {
			std::uint32_t  system = 0;
			std::uintptr_t setHead = 0;
			if (!SafeRead(node + 0x20, system) || !SafeRead(node + 0x28, setHead) || !setHead) {
				continue;
			}
			std::uintptr_t place = 0;
			SafeRead(setHead + TreeNode::kLeft, place);
			bool any = false;
			for (int g2 = 0; g2 < 64 && !NodeIsNil(place); ++g2, place = NextNode(place)) {
				std::uint32_t id = 0;
				if (SafeRead(place + 0x1C, id)) {
					out.push_back({ system, id });
					any = true;
				}
			}
			if (!any) {
				out.push_back({ system, 0 });
			}
		}
		for (int i = 0; i < 3; ++i) {  // put the tracked quest's containers back
			*reinterpret_cast<std::uintptr_t*>(base + slots[i].head) = savedHead[i];
			*reinterpret_cast<std::uint64_t*>(base + slots[i].size) = savedSize[i];
		}
		if (!ok) {
			REX::WARN("Quest targets: the game's target resolver faulted for quest {:08X}: code {:08X} at module +{:X}, address {:X}", a_questId, g_walkFaultCode, g_walkFaultRip, g_walkFaultAddress);
		}
		return out;
	}

	// --- Landing sites of the planet in orbit (read-only survey, to the log) ---
	// The planet manager has a module "BGSPlanet::LandingMarkers" (vtable RVA 4B3DCB0): an object with a list of form IDs (count u32 at +0x40,
	// capacity u32 at +0x44, pointer to the u32 array at +0x48). The object is found by its vtable pointer in memory; the list is written to the log
	// with what each ID is, to compare with the landing options the game offers.
	constexpr std::size_t kLandingMarkersVtable = 0x4B3DCB0;

	void SurveyLandingMarkers()
	{
		const auto     base = REL::Offset(0).address();
		std::uintptr_t hits[64]{};
		const auto     n = FindQwordInProcess(base + kLandingMarkersVtable, hits, 64);
		REX::INFO("Landing survey: {} landing-markers object(s) found in memory", n);
		for (std::size_t h = 0; h < n; ++h) {
			std::uint32_t  count = 0, capacity = 0;
			std::uintptr_t array = 0;
			SafeRead(hits[h] + 0x40, count);
			SafeRead(hits[h] + 0x44, capacity);
			SafeRead(hits[h] + 0x48, array);
			REX::INFO("Landing survey: object at {:X}: count {} capacity {} array {:X}", hits[h], count, capacity, array);
			if (!array || count > 4096) {
				continue;
			}
			for (std::uint32_t i = 0; i < count && i < 64; ++i) {
				std::uint32_t id = 0;
				if (!SafeRead(array + 4 * i, id)) {
					break;
				}
				const auto form = RE::TESForm::LookupByID(id);
				std::string detail = "(no form)";
				if (form) {
					detail = std::format("type {} \"{}\" editor id {}", static_cast<int>(form->GetFormType()), DestinationName(id), form->GetFormEditorID() ? form->GetFormEditorID() : "-");
					if (const auto ref = form->As<RE::TESObjectREFR>()) {
						const auto p = ref->GetPosition();
						detail += std::format(" ref at ({:.1f} {:.1f} {:.1f})", p.x, p.y, p.z);
					}
				}
				REX::INFO("Landing survey:   [{}] {:08X} {}", i, id, detail);
			}
		}
		REX::INFO("Landing survey ends");
	}

	// --- Dev survey: where does the game keep the surface map's markers? (Caps Lock, only with DevKeys=1 in the ini) ---
	// With the star map open on a planet, the names of its markers ("Science Outpost" ...) are searched for in memory. Around every place a name is found,
	// and around every pointer to it, the raw memory is written to the log, to work out the marker structure and its list.
	std::string Printable(std::uintptr_t a_address, std::size_t a_max)
	{
		char buffer[96]{};
		if (a_max > 90 || !SafeRead(a_address, buffer, a_max)) {
			return {};
		}
		std::string out;
		for (std::size_t i = 0; i < a_max && buffer[i]; ++i) {
			if (buffer[i] < 0x20 || buffer[i] > 0x7E) {
				return out.size() >= 3 ? out : std::string{};
			}
			out += buffer[i];
		}
		return out.size() >= 3 ? out : std::string{};
	}

	void DumpAround(std::uintptr_t a_address, std::size_t a_before, std::size_t a_after, const char* a_why)
	{
		const auto moduleBase = REL::Offset(0).address();
		REX::INFO("Marker survey: --- {} at {:X} (dump from -{:X} to +{:X}) ---", a_why, a_address, a_before, a_after);
		for (std::ptrdiff_t off = -static_cast<std::ptrdiff_t>(a_before); off < static_cast<std::ptrdiff_t>(a_after); off += 8) {
			std::uint64_t q = 0;
			if (!SafeRead(a_address + off, q)) {
				continue;
			}
			if (q == 0) {
				continue;
			}
			std::string note;
			if (q >= moduleBase && q < moduleBase + 0x8000000) {
				note = std::format("module +{:X}", q - moduleBase);
			} else if (q > 0x10000 && q < 0x7FFFFFFE0000ull) {
				for (std::size_t add : { std::size_t(0), std::size_t(8), std::size_t(0x10), std::size_t(0x18), std::size_t(0x20) }) {
					if (const auto text = Printable(q + add, 64); !text.empty()) {
						note = std::format("-> +{:X} \"{}\"", add, text);
						break;
					}
				}
				if (note.empty()) {
					std::uint64_t first = 0;
					if (SafeRead(q, first) && first >= moduleBase && first < moduleBase + 0x8000000) {
						note = std::format("-> object, vtable module +{:X}", first - moduleBase);
					}
				}
			}
			if (note.empty()) {  // text kept inside the object itself (a short string stored in place)
				char text[9]{};
				std::memcpy(text, &q, 8);
				std::size_t length = 0;
				while (length < 8 && text[length] >= 0x20 && text[length] < 0x7F) {
					++length;
				}
				if (length >= 4 && (length == 8 || text[length] == 0)) {
					note = std::format("text \"{}\"", std::string(text, length));
				}
			}
			const auto u32 = static_cast<std::uint32_t>(q);
			if (note.empty() && (q >> 32) == 0 && u32 > 0x1000 && RE::TESForm::LookupByID(u32)) {
				note = std::format("form {:08X} \"{}\"", u32, DestinationName(u32));
			}
			REX::INFO("Marker survey:   {:+05X}: {:016X} {}", off, q, note);
		}
	}

	// --- Dev survey: what do the landing events carry? ---
	// The game announces the choosing of a landing site (star map / surface map) and the landing itself. The event structures are not known, so the raw
	// bytes behind each event are written to the log (the first few of each kind), with pointers and form IDs explained. Only with DevKeys=1.
	std::atomic_bool g_devEvents{ false };

	template <class E>
	class RawEventLogger final : public RE::BSTEventSink<E>
	{
	public:
		explicit RawEventLogger(const char* a_name) :
			_name(a_name) {}

		RE::BSEventNotifyControl ProcessEvent(const E& a_event, RE::BSTEventSource<E>*) override
		{
			if (g_devEvents.load() && _lines < 24) {
				++_lines;
				const auto address = reinterpret_cast<std::uintptr_t>(&a_event);
				REX::INFO("Event {} (#{}) at {:X}", _name, _lines, address);
				DumpAround(address, 0, 0x80, _name);
			}
			return RE::BSEventNotifyControl::kContinue;
		}

	private:
		const char* _name;
		int         _lines{ 0 };
	};

	// Only Spaceship::LandingEvent has an address in this library for game version 1.16.244. The other landing events (StarMapMenu_SelectedLandingSite,
	// SurfaceMapMenu_MarkerClicked, ...) have GetEventSource IDs of 0 in the library, and the numbers written beside them are NOT their addresses: they lead
	// to unrelated code. Registering them ends in the "Failed to find offset for Address Library ID" error box. Do not register them.
	RawEventLogger<RE::Spaceship::LandingEvent> g_evLanding{ "Spaceship_LandingEvent" };

	void RegisterLandingEventLoggers()
	{
		if (const auto source = RE::Spaceship::LandingEvent::GetEventSource()) {
			source->RegisterSink(&g_evLanding);
		}
	}

	// Dev survey (autotest scenario "questmodel"): the quest journal's data objects (QuestDataModel namespace), found by their vtables, with the journal closed and
	// again while it is open. Tells whether the game keeps the quest list in memory when the journal is closed.
	std::string SurveyQuestModel(const char* a_phase)
	{
		struct Kind
		{
			const char* name;
			std::size_t vtable;
			int         dumpMax;
			std::size_t size;
		};
		static const Kind kinds[] = { { "NestedUIValue<Quest>", 0x4C688B8, 4, 0x2D8 }, { "NestedUIValue<Objective>", 0x4C687E8, 3, 0x1C0 }, { "QuestDataModel", 0x4C68D00, 1, 0x100 },
			{ "ArrayNestedUIValue<Quest>", 0x4C686D8, 1, 0x80 }, { "TUIDataToFlash<QuestsList>", 0x4C68B70, 1, 0x80 }, { "QuestGameEventShuttle", 0x4C68E18, 1, 0x80 } };
		const auto        base = REL::Offset(0).address();
		std::uint64_t     values[std::size(kinds)]{};
		for (std::size_t i = 0; i < std::size(kinds); ++i) {
			values[i] = base + kinds[i].vtable;
		}
		static std::uintptr_t hits[4096];
		static std::uint64_t  which[4096];
		const auto            began = Clock::now();
		const auto            n = FindAnyQwordInProcess(values, std::size(kinds), hits, which, 4096);
		std::size_t           counts[std::size(kinds)]{};
		int                   shown[std::size(kinds)]{};
		for (std::size_t i = 0; i < n; ++i) {
			for (std::size_t k = 0; k < std::size(kinds); ++k) {
				if (which[i] == values[k]) {
					++counts[k];
					if (shown[k] < kinds[k].dumpMax) {
						++shown[k];
						DumpAround(hits[i], 0, kinds[k].size, std::format("{} {} #{}", a_phase, kinds[k].name, shown[k]).c_str());
					}
				}
			}
		}
		std::string line;
		for (std::size_t k = 0; k < std::size(kinds); ++k) {
			line += std::format(" {} x{}", kinds[k].name, counts[k]);
		}
		REX::INFO("Quest survey ({}): {} object(s) in {} ms:{}", a_phase, n, std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - began).count(), line);
		return std::format("questmodel {}:{}", a_phase, line);
	}

	// Every readable text, form id and small number in the a_size bytes at a_base, as "+offset=value" pairs (for decoding UI data objects).
	std::string ElementTexts(std::uintptr_t a_base, std::size_t a_size)
	{
		std::string out;
		const auto  moduleBase = REL::Offset(0).address();
		for (std::size_t off = 0; off < a_size; off += 8) {
			std::uint64_t q = 0;
			if (!SafeRead(a_base + off, q) || !q || (q >= moduleBase && q < moduleBase + 0x8000000)) {
				continue;
			}
			if (q > 0x10000 && q < 0x7FFFFFFE0000ull) {
				for (std::size_t add : { std::size_t(0), std::size_t(8), std::size_t(0x10), std::size_t(0x18), std::size_t(0x20) }) {
					if (const auto text = Printable(q + add, 100); text.size() > 1) {
						out += std::format(" +{:X}=\"{}\"", off, text);
						break;
					}
				}
			} else if (q <= 0xFFFFFFFFull) {
				const auto u32 = static_cast<std::uint32_t>(q);
				if (u32 > 0x1000 && RE::TESForm::LookupByID(u32)) {
					out += std::format(" +{:X}=form {:08X}", off, u32);
				} else if (u32 < 0x10000) {
					out += std::format(" +{:X}=#{}", off, u32);
				}
			}
		}
		return out;
	}

	std::string ReadEntryText(std::uintptr_t a_entry);  // defined with the landing list below

	// One data element of the quest journal (NestedUIValue<Quest> / <Objective>): the UI values sit 0x20 bytes apart from +0x68 on (type and value at +0x18 of each);
	// text values are pointers to string pool entries. Texts are shown as text, everything else as hex (the low 32 bits, or the low byte for flags).
	std::string QuestFieldLine(std::uintptr_t a_element, int a_count, int a_boolFrom, int a_boolTo)
	{
		std::string out;
		for (int k = 0; k < a_count; ++k) {
			std::uint64_t v = 0;
			if (!SafeRead(a_element + 0x68 + 0x20 * k, v)) {
				break;
			}
			const auto text = v > 0x10000 && v < 0x7FFFFFFE0000ull ? ReadEntryText(static_cast<std::uintptr_t>(v)) : std::string{};
			if (!text.empty()) {
				out += std::format(" [{}]'{}'", k, text.substr(0, 60));
			} else if (k >= a_boolFrom && k <= a_boolTo) {
				out += std::format(" [{}]b{}", k, static_cast<unsigned>(v & 0xFF));
			} else {
				out += std::format(" [{}]{:X}", k, static_cast<std::uint32_t>(v));
			}
		}
		return out;
	}

	// Dev survey: the quest list of each QuestDataModel (the list starts at +0x10, its element vector at +0x90/+0x98, elements 0x2D8 bytes apart; found in the
	// constructors 14F4700 / 14FA300), each quest with its objectives (vector at element +0x288/+0x290, 0x200 bytes apart). The journal can stay closed.
	std::string SurveyQuestList(const char* a_phase)
	{
		const auto            base = REL::Offset(0).address();
		std::uint64_t         vtable = base + 0x4C68D00;
		static std::uintptr_t hits[64];
		static std::uint64_t  which[64];
		const auto            n = FindAnyQwordInProcess(&vtable, 1, hits, which, 64);
		std::uint32_t         activeQuest = 0;
		SafeRead(base + 0x5E6D6C8, activeQuest);
		std::string summary = std::format("questlist {}: active quest id {:08X}", a_phase, activeQuest);
		for (std::size_t i = 0; i < n; ++i) {
			std::uint64_t begin = 0, end = 0;
			SafeRead(hits[i] + 0x90, begin);
			SafeRead(hits[i] + 0x98, end);
			const auto count = begin > 0x10000 && end > begin && (end - begin) % 0x2D8 == 0 && (end - begin) / 0x2D8 <= 200 ? (end - begin) / 0x2D8 : 0;
			if (!count) {
				continue;  // not a model (the scan also finds its own copy of the vtable value on the stack)
			}
			REX::INFO("Quest list ({}): model {:X}: element vector {:X}..{:X} = {} quest(s); active quest id {:08X}", a_phase, hits[i], begin, end, count, activeQuest);
			summary += std::format(", model {:X} = {} quest(s)", hits[i], count);
			for (std::uint64_t k = 0; k < count && k < 40; ++k) {
				const auto    quest = static_cast<std::uintptr_t>(begin + k * 0x2D8);
				std::uint64_t objBegin = 0, objEnd = 0;
				SafeRead(quest + 0x288, objBegin);
				SafeRead(quest + 0x290, objEnd);
				const auto objectives = objBegin > 0x10000 && objEnd >= objBegin && (objEnd - objBegin) % 0x200 == 0 ? (objEnd - objBegin) / 0x200 : 0;
				REX::INFO("Quest list ({}): quest {} ({} objective(s)):{}", a_phase, k, objectives, QuestFieldLine(quest, 16, 9, 14));
				for (std::uint64_t j = 0; j < objectives && j < 12; ++j) {
					REX::INFO("Quest list ({}):   objective {}.{}:{}", a_phase, k, j, QuestFieldLine(static_cast<std::uintptr_t>(objBegin + j * 0x200), 15, 99, 99));
				}
			}
		}
		return summary;
	}

	// Dev survey: every NestedUIValue<Quest> (0x2D8 bytes) and NestedUIValue<Objective> (0x200 bytes) object in the process with its readable texts; only objects that
	// have any text are listed (the empty ones are unfilled slots or the scanner's own stack copies).
	std::string SurveyQuestElements(const char* a_phase)
	{
		const auto            base = REL::Offset(0).address();
		std::uint64_t         values[2] = { base + 0x4C688B8, base + 0x4C687E8 };
		static std::uintptr_t hits[4096];
		static std::uint64_t  which[4096];
		const auto            n = FindAnyQwordInProcess(values, 2, hits, which, 4096);
		int                   filled[2]{}, total[2]{};
		for (std::size_t i = 0; i < n; ++i) {
			const int kind = which[i] == values[0] ? 0 : 1;
			++total[kind];
			const auto text = ElementTexts(hits[i] + 0x28, kind == 0 ? 0x2D8 - 0x28 : 0x200 - 0x28);
			if (text.find('"') == std::string::npos || filled[kind] >= 60) {
				continue;
			}
			++filled[kind];
			REX::INFO("Quest elements ({}): {} at {:X}:{}", a_phase, kind == 0 ? "Quest" : "Objective", hits[i], text);
		}
		return std::format("questelements {}: {} quest object(s) ({} with text), {} objective object(s) ({} with text)", a_phase, total[0], filled[0], total[1], filled[1]);
	}

	void SurveyMarkerStrings()
	{
		const auto began = Clock::now();
		REX::INFO("Marker survey begins (two passes over the memory: the names, then the pointers to them)");
		static const char* const names[] = { "Science Outpost", "Industrial Outpost", "Mast District" };
		std::uintptr_t           hits[24]{};
		std::size_t              which[24]{};
		const auto               n = FindStringsInProcess(names, 3, hits, which, 24, 4);
		REX::INFO("Marker survey: pass 1 found {} text(s) in {} s", n, std::chrono::duration_cast<std::chrono::seconds>(Clock::now() - began).count());
		std::uint64_t values[24]{};
		for (std::size_t i = 0; i < n; ++i) {
			values[i] = hits[i];
			DumpAround(hits[i], 0x10, 0x30, std::format("the text \"{}\"", names[which[i]]).c_str());
		}
		std::uintptr_t refs[48]{};
		std::uint64_t  refValue[48]{};
		const auto     m = FindAnyQwordInProcess(values, n, refs, refValue, 48);
		REX::INFO("Marker survey: pass 2 found {} pointer(s) to those texts, total {} s", m, std::chrono::duration_cast<std::chrono::seconds>(Clock::now() - began).count());
		std::size_t shown[3]{};
		for (std::size_t r = 0; r < m; ++r) {
			std::size_t nameIndex = 0;
			for (std::size_t i = 0; i < n; ++i) {
				if (hits[i] == refValue[r]) {
					nameIndex = which[i];
				}
			}
			if (shown[nameIndex] >= 3) {
				continue;
			}
			++shown[nameIndex];
			DumpAround(refs[r], 0x40, 0x80, std::format("around a pointer to \"{}\"", names[nameIndex]).c_str());
		}
		REX::INFO("Marker survey ends");
	}

	// The star map keeps its data in UI data-model objects (NestedUIValue<StarMap::...>). With the map open on a planet, the objects of the marker-related types
	// are found by their vtable pointers (one pass over the memory) and the first few of each type are written to the log.
	void SurveyStarMapModels()
	{
		struct Kind
		{
			const char*   name;
			std::size_t   vtable;
		};
		static const Kind kinds[] = {
			{ "BodyPOIDef", 0x4C93788 }, { "BodyPOIMarkersDef", 0x4C93368 }, { "BodyPOIPos", 0x4C93578 }, { "MenuMarkerCoords", 0x4C97270 },
			{ "StarMapMenuMarkerData", 0x4C96780 }, { "SurfaceMarkerStaticData", 0x4C99750 }, { "BodyInfoToUI", 0x4C4BF40 }, { "PlanetInfoToUI", 0x4C4C110 },
			{ "StarMapOffscreenQuestMarkerData", 0x4C96990 }
		};
		const auto     began = Clock::now();
		const auto     base = REL::Offset(0).address();
		std::uint64_t  values[std::size(kinds)]{};
		for (std::size_t i = 0; i < std::size(kinds); ++i) {
			values[i] = base + kinds[i].vtable;
		}
		static std::uintptr_t hits[600];
		static std::uint64_t  which[600];
		const auto            n = FindAnyQwordInProcess(values, std::size(kinds), hits, which, 600);
		REX::INFO("Star map survey: {} object(s) of the marker types found in {} s", n, std::chrono::duration_cast<std::chrono::seconds>(Clock::now() - began).count());
		for (std::size_t k = 0; k < std::size(kinds); ++k) {
			int count = 0;
			for (std::size_t i = 0; i < n; ++i) {
				if (which[i] == values[k]) {
					++count;
				}
			}
			REX::INFO("Star map survey: {} x {}", count, kinds[k].name);
			int       shown = 0;
			const int limit = (k <= 2 || k == 5) ? 14 : 3;  // all the marker definitions / positions of the planet; a few of the rest
			for (std::size_t i = 0; i < n && shown < limit; ++i) {
				if (which[i] == values[k]) {
					DumpAround(hits[i], 0, 0x120, kinds[k].name);
					++shown;
				}
			}
		}
		// The UI copies of the marker definitions share their name strings with the SOURCE records (plain 0x80-byte records in a data object, copied by the
		// function at RVA 167E900). Searching for the name pointers finds those records: they are dumped (the record starts 8 bytes before the pointer).
		{
			std::uint64_t names[16]{};
			std::uintptr_t owners[16]{};
			int           m = 0;
			for (std::size_t i = 0; i < n && m < 16; ++i) {
				if (which[i] != values[0]) {
					continue;  // BodyPOIDef only
				}
				std::uint64_t entry = 0;
				if (SafeRead(hits[i] + 0x58, entry) && entry > 0x10000) {
					names[m] = entry;
					owners[m] = hits[i];
					++m;
				}
			}
			static std::uintptr_t refs[96];
			static std::uint64_t  refValue[96];
			const auto            r = m ? FindAnyQwordInProcess(names, m, refs, refValue, 96) : 0;
			REX::INFO("Star map survey: {} reference(s) to the {} name string(s) of the marker definitions", r, m);
			int shown = 0;
			for (std::size_t i = 0; i < r && shown < 14; ++i) {
				bool insideUi = false;
				for (int k = 0; k < m; ++k) {
					if (refs[i] >= owners[k] && refs[i] < owners[k] + 0x120) {
						insideUi = true;
					}
				}
				if (insideUi) {
					continue;
				}
				++shown;
				DumpAround(refs[i] - 8, 0, 0x88, "a reference to a marker name outside the UI copy (a source record starts here)");
			}
			// the vector those records sit in: a pointer to the first record (or one a few records before) is its "begin" field, which is at +0x168 of the data object
			std::uint64_t begins[48]{};
			int           nb = 0;
			for (std::size_t i = 0; i < r && nb < 40; ++i) {
				if (refs[i] < 0x1000000000ull) {
					continue;  // a thread stack, not the heap
				}
				bool insideUi = false;
				for (int k = 0; k < m; ++k) {
					if (refs[i] >= owners[k] && refs[i] < owners[k] + 0x120) {
						insideUi = true;
					}
				}
				if (insideUi) {
					continue;
				}
				for (int k = 0; k < 6 && nb < 40; ++k) {
					begins[nb++] = refs[i] - 8 - 0x80ull * k;
				}
			}
			static std::uintptr_t headers[48];
			static std::uint64_t  headerValue[48];
			const auto            h = nb ? FindAnyQwordInProcess(begins, nb, headers, headerValue, 48) : 0;
			REX::INFO("Star map survey: {} possible vector header(s) (a pointer to a marker record)", h);
			const auto moduleBase = REL::Offset(0).address();
			for (std::size_t i = 0; i < h && i < 12; ++i) {
				std::uint64_t endPtr = 0, cap = 0, owner = 0;
				SafeRead(headers[i] + 8, endPtr);
				SafeRead(headers[i] + 0x10, cap);
				SafeRead(headers[i] - 0x168, owner);
				std::string ownerNote;
				if (owner >= moduleBase && owner < moduleBase + 0x8000000) {
					ownerNote = std::format("module +{:X}", owner - moduleBase);
				}
				REX::INFO("Star map survey: header at {:X}: begin {:X} end {:X} cap {:X} ({} record(s) of 0x80); data object would start at {:X}, its first qword = {:X} {}",
					headers[i], headerValue[i], endPtr, cap, endPtr > headerValue[i] ? (endPtr - headerValue[i]) / 0x80 : 0, headers[i] - 0x168, owner, ownerNote);
			}
		}
		REX::INFO("Star map survey ends");
	}

	// Which code fills the map's marker definitions? The latitude slot (+0xB8) of up to four BodyPOIDef objects is watched for writes for a while; meanwhile the
	// map is switched to another planet and back, so the game refreshes the markers. The writers and their callers go to the log.
	// Which game functions run when the player picks a landing site / travels from the star map? Execute breakpoints on four candidates for 90 s; the first hits
	// (order, arguments, callers) go to the log. Set 0: the map's selection and fast-travel code; set 1: the landing natives and the hint button handler.
	void TraceLanding(int a_set)
	{
		static const std::uint64_t sets[2][4] = {
			{ 0x16BBDE0, 0x17DEC70, 0x78B030, 0x1A67830 },  // the map's travel action, far travel request, planet site resolver, player pending-travel store (2026-11-03: these ran for a landing from orbit)
			{ 0x17DEC00, 0x1A5F240, 0x1A28CD0, 0x16D3C20 }   // what 17DEC70 calls on the ship, player pending-travel release, player fast travel, travel executor
		};
		std::uintptr_t addresses[4];
		for (int i = 0; i < 4; ++i) {
			addresses[i] = REL::Offset(sets[a_set][i]).address();
		}
		REX::INFO("Trace set {} armed for 90 s: open the star map, pick a landing site and travel / land now", a_set);
		const auto report = TraceExecutes(addresses, 4, 90000);
		REX::INFO("Trace set {} result: {}", a_set, report);
	}

	// The star map's selected destination / landing target: StarMapMenu +0x1280..+0x12C0 and what its pointers point at (log, dev key).
	void DumpTravelFields()
	{
		const auto menu = GetStarMap();
		if (!menu) {
			REX::INFO("Travel fields: the star map is not open");
			return;
		}
		const auto base = reinterpret_cast<std::uintptr_t>(menu);
		DumpAround(base + 0x1280, 0, 0x50, "StarMapMenu +0x1280 (route count, legs, destination struct)");
		for (std::size_t off = 0x1280; off < 0x12D0; off += 8) {
			std::uint64_t q = 0;
			if (SafeRead(base + off, q) && q > 0x10000 && q < 0x00007FFFFFFFFFFF) {
				DumpAround(static_cast<std::uintptr_t>(q), 0, 0x40, std::format("object at StarMapMenu +{:X}", off).c_str());
			}
		}
	}

	void WatchMarkerFill()
	{
		const auto base = REL::Offset(0).address();
		std::uint64_t vtable = base + 0x4C93788;  // NestedUIValue<StarMap::BodyPOIDef>
		static std::uintptr_t found[64];
		static std::uint64_t  which[64];
		const auto            n = FindAnyQwordInProcess(&vtable, 1, found, which, 64);
		std::uintptr_t        targets[4]{};
		int                   count = 0;
		for (std::size_t i = 0; i < n && count < 4; ++i) {
			std::uintptr_t name = 0;
			if (SafeRead(found[i] + 0x58, name) && name) {  // a filled marker (it has a name)
				targets[count++] = found[i] + 0xB8;
				REX::INFO("Watch: marker object {:X} (latitude slot {:X})", found[i], found[i] + 0xB8);
			}
		}
		if (!count) {
			REX::INFO("Watch: no filled marker objects found: open the star map on a planet first");
			return;
		}
		REX::INFO("Watch armed on {} slot(s) for 90 s: switch the map to another planet and back now", count);
		const auto report = WatchWritesMulti(targets, count, 90000);
		REX::INFO("Watch result: {}", report);
	}

	// Unattended survey (autotest scenario "objsurvey", no menu needed): the planet system's permanent objects are found by their vtables and dumped; each one's
	// memory is also checked for a vector of 0x80-byte marker records at +0x168 (the layout the star map's refresh function reads).
	void SurveyPersistentObjects()
	{
		struct Kind
		{
			const char* name;
			std::size_t vtable;
		};
		static const Kind kinds[] = { { "BGSPlanet::SurfaceMapModule", 0x4B3E4D8 }, { "StarMap::SurfaceMapState", 0x4C99A00 }, { "BGSPlanet::IModule", 0x4B3CEA8 } };
		const auto     base = REL::Offset(0).address();
		std::uint64_t  values[std::size(kinds)]{};
		for (std::size_t i = 0; i < std::size(kinds); ++i) {
			values[i] = base + kinds[i].vtable;
		}
		static std::uintptr_t hits[64];
		static std::uint64_t  which[64];
		const auto            n = FindAnyQwordInProcess(values, std::size(kinds), hits, which, 64);
		REX::INFO("Object survey: {} object(s) found", n);
		for (std::size_t k = 0; k < std::size(kinds); ++k) {
			int count = 0;
			for (std::size_t i = 0; i < n; ++i) {
				if (which[i] == values[k]) {
					++count;
				}
			}
			REX::INFO("Object survey: {} x {}", count, kinds[k].name);
			int shown = 0;
			for (std::size_t i = 0; i < n && shown < 3; ++i) {
				if (which[i] != values[k]) {
					continue;
				}
				++shown;
				std::uint64_t begin = 0, end = 0;
				SafeRead(hits[i] + 0x168, begin);
				SafeRead(hits[i] + 0x170, end);
				const bool looks = begin > 0x10000 && end > begin && (end - begin) % 0x80 == 0 && (end - begin) / 0x80 < 200;
				REX::INFO("Object survey: {} at {:X}: vector at +0x168 begin {:X} end {:X}{}", kinds[k].name, hits[i], begin, end,
					looks ? std::format(" -> LOOKS LIKE {} marker record(s)", (end - begin) / 0x80) : "");
				if (k < 2 || looks) {
					DumpAround(hits[i], 0, 0x100, kinds[k].name);
				}
				if (looks) {
					for (std::uint64_t r = begin; r < end && r < begin + 0x80 * 12; r += 0x80) {
						DumpAround(r, 0, 0x80, "a marker record");
					}
				}
			}
		}
		REX::INFO("Object survey ends");
	}

	// --- The planet in orbit: its landing sites (the right-hand list) ---
	// The map builds the planet's markers only while it is open, so the star map is opened for a moment with the game's own menu message (kept invisible by the
	// UI thread), the marker objects (NestedUIValue<StarMap::BodyPOIDef>, found by their vtable) are read, and the map is closed again.
	struct PlanetMarker
	{
		std::string   name;
		std::string   suffix;  // " [Explored]" for places the player knows
		std::string   quest;   // the quest line shown with the marker, if any
		double        lat{ 0 };  // radians
		double        lon{ 0 };
		std::uint32_t type{ 0 };
		std::uint32_t formId{ 0 };
		std::uintptr_t element{ 0 };  // the UI element it was read from (only valid while the map is open)
	};
	std::mutex                g_markersLock;
	std::vector<PlanetMarker> g_markers;                 // guarded by g_markersLock
	int                       g_markersFetchedGen = -1;  // guarded by g_markersLock
	std::uint32_t             g_markersBody = 0;         // the planet the list was read for (0: the ship was not orbiting one); guarded by g_markersLock
	std::atomic_int           g_markersGeneration{ 0 };  // bumped when the ship arrives somewhere: the list is read again
	std::atomic_bool          g_fetching{ false };
	std::atomic_bool          g_fetchMapOpen{ false };   // the UI thread keeps the map invisible while this is set
	Clock::time_point         g_fetchFailedAt{};

	std::string ReadEntryText(std::uintptr_t a_entry)
	{
		char buffer[96]{};
		if (!a_entry || !SafeRead(a_entry + 0x18, buffer, 80)) {
			return {};
		}
		std::string out;
		for (std::size_t i = 0; i < 80 && buffer[i]; ++i) {
			if (buffer[i] < 0x20 || buffer[i] > 0x7E) {
				return {};
			}
			out += buffer[i];
		}
		return out;
	}

	// One marker element (NestedUIValue<StarMap::BodyPOIDef>) at a_element; false when it is not a real, filled element.
	bool ParseMarkerElement(std::uintptr_t a_element, PlanetMarker& a_out)
	{
		std::uint64_t vtable = 0, self = 0, name = 0, suffix = 0, quest = 0;
		if (!SafeRead(a_element, vtable) || vtable != REL::Offset(0).address() + 0x4C93788 || !SafeRead(a_element + 0x48, self) || self != a_element ||
			!SafeRead(a_element + 0x58, name) || !name) {
			return false;
		}
		a_out.name = ReadEntryText(static_cast<std::uintptr_t>(name));
		if (a_out.name.empty()) {
			return false;
		}
		a_out.element = a_element;
		if (SafeRead(a_element + 0x78, suffix)) {
			a_out.suffix = ReadEntryText(static_cast<std::uintptr_t>(suffix));
		}
		if (SafeRead(a_element + 0x98, quest)) {
			a_out.quest = ReadEntryText(static_cast<std::uintptr_t>(quest));
		}
		std::uint64_t latBits = 0, lonBits = 0;
		SafeRead(a_element + 0xB8, latBits);
		SafeRead(a_element + 0xD8, lonBits);
		std::memcpy(&a_out.lat, &latBits, 8);
		std::memcpy(&a_out.lon, &lonBits, 8);
		SafeRead(a_element + 0xF8, a_out.type);
		SafeRead(a_element + 0x118, a_out.formId);
		return true;
	}

	// --- The game's own marker builder (RVA 167B240): fills a vector of 0x80-byte records with a planet's map markers, no map needed ---
	// FUN_14167b240(context, planet form, position or null); the context is { u32* body id, vector* out, byte flag at +0x10 }.
	struct BuilderVector
	{
		std::uintptr_t begin{ 0 };
		std::uintptr_t end{ 0 };
		std::uintptr_t cap{ 0 };
	};
	struct BuilderContext
	{
		std::uint32_t* bodyId;
		BuilderVector* out;
		std::uint8_t   flag;
		std::uint8_t   pad[7];
	};

	// The game walks a body's worldspaces with FUN_1403A6500(body id, unique_function<ForEachResult(const TESWorldSpace&)>) and the marker builder runs for each one.
	// The function object is laid out like the game's own lambda (vtable 4C92EF0): +0 vtable, +8 the closure (= the builder context), +0x20 pointer to itself.
	struct ForEachFunctor
	{
		std::uintptr_t vtable;
		void*          closure;
		std::uint8_t   pad[0x10];
		void*          self;
		std::uint8_t   tail[0x20];
	};

	bool CallMarkerBuilder(BuilderContext* a_context, void* a_planet);

	// our own callback in the function object's place: logs each worldspace the walk finds and runs the game's marker builder on it
	BuilderContext* g_walkContext = nullptr;
	std::string     g_walkLog;

	std::int32_t WalkInvoke(void*, void* a_worldspace)
	{
		std::uint32_t id = 0;
		std::uint8_t  type = 0;
		SafeRead(reinterpret_cast<std::uintptr_t>(a_worldspace) + 0x28, id);
		SafeRead(reinterpret_cast<std::uintptr_t>(a_worldspace) + 0x2E, type);
		std::uint64_t f1f0 = 0, fd8 = 0;
		std::uint8_t  ff2 = 0;
		SafeRead(reinterpret_cast<std::uintptr_t>(a_worldspace) + 0x1F0, f1f0);
		SafeRead(reinterpret_cast<std::uintptr_t>(a_worldspace) + 0xD8, fd8);
		SafeRead(reinterpret_cast<std::uintptr_t>(a_worldspace) + 0xF2, ff2);
		g_walkLog += std::format("  fields: +0x1F0 {:X}, +0xD8 {:X}, +0xF2 {:02X}\n", f1f0, fd8, ff2);
		const auto before = g_walkContext->out->end - g_walkContext->out->begin;
		const bool ok = CallMarkerBuilder(g_walkContext, a_worldspace);
		g_walkLog += std::format("  worldspace {:X} id {:08X} type {:X}: builder {} added {} record(s)\n", reinterpret_cast<std::uintptr_t>(a_worldspace), id, type, ok ? "ok" : "FAULTED",
			((g_walkContext->out->end - g_walkContext->out->begin) - before) >> 7);
		return 1;  // continue
	}

	void* g_walkVtable[4] = { nullptr, nullptr, reinterpret_cast<void*>(&WalkInvoke), reinterpret_cast<void*>(&WalkInvoke) };

	bool CallWorldspaceWalk(std::uint32_t a_body, BuilderContext* a_context)
	{
		g_walkContext = a_context;
		g_walkLog.clear();
		ForEachFunctor functor{};
		functor.vtable = reinterpret_cast<std::uintptr_t>(g_walkVtable);
		functor.closure = a_context;
		functor.self = &functor;
		using Fn = void (*)(std::uint32_t, void*);
		__try {
			reinterpret_cast<Fn>(REL::Offset(0x3A6500).address())(a_body, &functor);
			return true;
		} __except (1) {
			return false;
		}
	}

	// Dev: listens to the game's own calls of the marker builder (both call sites) and logs what it is given and what it adds.
	std::uintptr_t g_originalBuilder = 0;

	std::uint64_t BuilderListener(std::uintptr_t a_context, std::uintptr_t a_planet, std::uintptr_t a_position)
	{
		std::uint64_t q0 = 0, q1 = 0, q2 = 0, b0 = 0, e0 = 0, c0 = 0;
		SafeRead(a_context, q0);
		SafeRead(a_context + 8, q1);
		SafeRead(a_context + 0x10, q2);
		SafeRead(q1, b0);
		SafeRead(q1 + 8, e0);
		SafeRead(q1 + 0x10, c0);
		std::uint32_t body = 0, ws = 0;
		std::uint8_t  wsType = 0, wsF2 = 0;
		std::uint64_t w1f0 = 0, wd8 = 0;
		SafeRead(static_cast<std::uintptr_t>(q0), body);
		SafeRead(a_planet + 0x28, ws);
		SafeRead(a_planet + 0x2E, wsType);
		SafeRead(a_planet + 0xF2, wsF2);
		SafeRead(a_planet + 0x1F0, w1f0);
		SafeRead(a_planet + 0xD8, wd8);
		const auto result = reinterpret_cast<std::uint64_t (*)(std::uintptr_t, std::uintptr_t, std::uintptr_t)>(g_originalBuilder)(a_context, a_planet, a_position);
		std::uint64_t e1 = 0;
		SafeRead(q1 + 8, e1);
		REX::INFO("BuilderListener: ctx {:X} [{:X} {:X} {:X}] body {:08X} vec {:X}..{:X} cap {:X}; worldspace {:X} id {:08X} type {:X} +F2 {:02X} +1F0 {:X} +D8 {:X}; position {:X}; added {} record(s)", a_context, q0, q1, q2,
			body, b0, e0, c0, a_planet, ws, wsType, wsF2, w1f0, wd8, a_position, (e1 - e0) >> 7);
		return result;
	}

	std::string InstallBuilderListener()
	{
		std::string out;
		for (const auto offset : { 0x169737Bull, 0x169599Dull }) {
			const auto site = REL::Offset(offset).address();
			const auto bytes = reinterpret_cast<const std::uint8_t*>(site);
			const auto target = site + 5 + *reinterpret_cast<const std::int32_t*>(site + 1);
			if (bytes[0] != 0xE8 || target != REL::Offset(0x167B240).address()) {
				out += std::format("call at {:X} not found where expected; ", offset);
				continue;
			}
			g_originalBuilder = REL::GetTrampoline().write_call<5>(site, &BuilderListener);
			out += std::format("listening at {:X}; ", offset);
		}
		return out;
	}

	// The second path the game runs for a body (RVA 16958A0): walks the planet's table of surface entries and runs the builder for each (the cities and outposts).
	// FUN_1416958a0(knowledge manager +0x8B0, unused, u32* body id, context).
	bool CallPlanetTable(std::uint32_t* a_body, BuilderContext* a_context)
	{
		__try {
			const auto manager = reinterpret_cast<std::uintptr_t (*)()>(REL::Offset(0x23FF640).address())();
			const auto table = *reinterpret_cast<std::uintptr_t*>(manager + 0x8B0);
			reinterpret_cast<void* (*)(std::uintptr_t, std::uintptr_t, std::uint32_t*, BuilderContext*)>(REL::Offset(0x16958A0).address())(table, 0, a_body, a_context);
			return true;
		} __except (1) {
			return false;
		}
	}

	bool CallMarkerBuilder(BuilderContext* a_context, void* a_planet)
	{
		using Fn = std::uint64_t (*)(BuilderContext*, void*, void*);
		__try {
			reinterpret_cast<Fn>(REL::Offset(0x167B240).address())(a_context, a_planet, nullptr);
			return true;
		} __except (1) {
			return false;
		}
	}

	// the body (planet / moon) the player's ship is at: the game's own lookup (RVA 16D30E0), 0 when the ship is landed or has none
	std::uint32_t LocationOfRef(void*)
	{
		using Fn = std::uint32_t* (*)(std::uint32_t*, void*, void*, void*);
		std::uint32_t out = 0;
		__try {
			reinterpret_cast<Fn>(REL::Offset(0x16D30E0).address())(&out, nullptr, nullptr, nullptr);
		} __except (1) {
			return 0;
		}
		return out;
	}

	bool CallTableLookup(std::uint64_t a_rva, std::uint32_t a_id, std::int32_t* a_out)
	{
		__try {
			reinterpret_cast<void* (*)(std::int32_t*, std::uint32_t, void*, void*)>(REL::Offset(a_rva).address())(a_out, a_id, nullptr, nullptr);
			return true;
		} __except (1) {
			return false;
		}
	}

	// 231F860(out, &galaxy table pointer, id): the body an id is at, as the star map's own "is the player at this body" check uses it (RefreshPanelData -> 16CF0F0)
	bool CallBodyOf(std::uint32_t a_id, std::int32_t* a_out)
	{
		__try {
			const auto manager = reinterpret_cast<std::uintptr_t (*)()>(REL::Offset(0x23FF640).address())();
			std::uintptr_t table = *reinterpret_cast<std::uintptr_t*>(manager + 0x8B0);
			reinterpret_cast<void* (*)(std::int32_t*, std::uintptr_t*, std::uint32_t)>(REL::Offset(0x231F860).address())(a_out, &table, a_id);
			return true;
		} __except (1) {
			return false;
		}
	}

	// The planet a ship is orbiting, the way the Papyrus function ObjectReference.GetCurrentPlanet does it (RVA 2083A20): the ref's id through 90D060, then the galaxy
	// table lookup 231FBC0 turns that into the planet's form id. 0 when the ship is not in orbit of one.
	std::uint32_t PlanetOfShip(void* a_ship)
	{
		__try {
			std::uint32_t id = 0;
			reinterpret_cast<std::uint32_t* (*)(std::uint32_t*, void*)>(REL::Offset(0x90D060).address())(&id, a_ship);
			if (!id) {
				return 0;
			}
			std::int32_t out[8]{};
			reinterpret_cast<void* (*)(std::int32_t*, std::uint32_t, void*, void*)>(REL::Offset(0x231FBC0).address())(out, id, nullptr, nullptr);
			return static_cast<std::uint32_t>(out[0]);
		} __except (1) {
			return 0;
		}
	}

	// The player's fast travel to a place (RVA 1A28CD0, what Game.FastTravel and the star map's travel run): the destination is a FORM ID (the marker reference),
	// loaded through the game's own form loader; flags are 0 for a plain travel. Game thread only. Moves the player!
	bool CallPlayerFastTravel(std::uint32_t a_destinationId, std::uint8_t a_flag3 = 0, std::uint8_t a_flag4 = 0, std::uint8_t a_flag5 = 0)
	{
		__try {
			const auto player = RE::PlayerCharacter::GetSingleton();
			reinterpret_cast<void (*)(void*, std::uint32_t, std::uint8_t, std::uint8_t, std::uint8_t)>(REL::Offset(0x1A28CD0).address())(player, a_destinationId, a_flag3, a_flag4, a_flag5);
			return true;
		} __except (1) {
			return false;
		}
	}

	// The star map's landing call (RVA 17DEC70): what a click on a site plus "travel" runs from orbit. Recorded from the real call on 2026-11-03:
	// (result buffer, planet form id, {longitude, latitude, ...}, the site's form id, 0, 2). It stores the destination in the player; the game takes it from there.
	struct SurfaceSpot
	{
		double       lon;
		double       lat;
		std::uint8_t flags[8];  // as the map keeps them next to the coordinates: 1, 1, 1, 0, then the marker type (5)
	};
	bool CallLandingRequest(std::uint32_t a_body, std::uint32_t a_site, double a_lon, double a_lat)
	{
		SurfaceSpot   spot{ a_lon, a_lat, { 1, 1, 1, 0, 5, 0, 0, 0 } };
		std::uint64_t result[16]{};
		__try {
			reinterpret_cast<void* (*)(void*, std::uint32_t, const void*, std::uint32_t, char, int)>(REL::Offset(0x17DEC70).address())(result, a_body, &spot, a_site, 0, 2);
			return true;
		} __except (1) {
			return false;
		}
	}

	// Dev test (game thread): what does the builder give for the planet the ship is orbiting?
	std::string DirectMarkerTest()
	{
		std::string log;
		const auto  player = RE::PlayerCharacter::GetSingleton();
		const auto  ship = player ? player->GetSpaceship(true) : nullptr;
		if (!ship) {
			return "no ship";
		}
		const auto id = LocationOfRef(ship);
		log += std::format("ship location id {:08X}\n", id);
		const auto form = RE::TESForm::LookupByID(id);
		if (!form) {
			return log + "no such form\n";
		}
		log += std::format("form type {} editor id '{}'\n", static_cast<int>(form->GetFormType()), form->GetFormEditorID() ? form->GetFormEditorID() : "");
		// where does the orbit zone point at its planet? scan the zone's record (and the ship's) for the planet's id / address
		{
			const auto jemison = RE::TESForm::LookupByID(0x0003F5A1);
			for (const auto& [what, base, size] : { std::tuple<const char*, std::uintptr_t, std::size_t>{ "orbit zone", reinterpret_cast<std::uintptr_t>(form), 0x400 },
					std::tuple<const char*, std::uintptr_t, std::size_t>{ "ship", reinterpret_cast<std::uintptr_t>(ship), 0x600 } }) {
				for (std::size_t off = 0; off < size; off += 4) {
					std::uint32_t v32 = 0;
					std::uint64_t v64 = 0;
					if (SafeRead(base + off, v32) && v32 == 0x0003F5A1) {
						log += std::format("  {} +{:X} holds the planet id\n", what, off);
					}
					if (jemison && off % 8 == 0 && SafeRead(base + off, v64) && v64 == reinterpret_cast<std::uint64_t>(jemison)) {
						log += std::format("  {} +{:X} holds the planet record pointer\n", what, off);
					}
				}
			}
		}
		// the game's table lookups on several ids: 231F860 (a sibling of the planet -> system lookup 231F9B0)
		for (const auto probe : { 0x0005BD70u, ship->formID, 0x0003F5A1u }) {
			for (const auto rva : { 0x231F860ull, 0x231F9B0ull }) {
				std::int32_t out[8]{};
				const bool   ok = CallTableLookup(rva, probe, out);
				log +=std::format("  lookup {:X}({:08X}) -> {} [{:08X} {:08X} {:08X}]\n", rva, probe, ok ? "ok" : "FAULT", out[0], out[1], out[2]);
			}
		}
		for (const auto probe : { 0x0005BD70u, ship->formID, 0x0003F5A1u, 0x00000014u }) {
			std::int32_t out[8]{};
			const bool   ok = CallBodyOf(probe, out);
			log += std::format("  body-of({:08X}) -> {} [{:08X} {:08X}]\n", probe, ok ? "ok" : "FAULT", out[0], out[1]);
		}
		// any pointer (one or two levels deep) from the orbit zone or the ship to a planet record (form type 186)?
		{
			const auto isPlanet = [](std::uint64_t p, std::uint32_t& id) {
				std::uint8_t type = 0;
				return p > 0x10000 && SafeRead(static_cast<std::uintptr_t>(p) + 0x2E, type) && type == 186 && SafeRead(static_cast<std::uintptr_t>(p) + 0x28, id);
			};
			for (const auto& [what, base, size] : { std::tuple<const char*, std::uintptr_t, std::size_t>{ "orbit zone", reinterpret_cast<std::uintptr_t>(form), 0x400 },
					std::tuple<const char*, std::uintptr_t, std::size_t>{ "ship", reinterpret_cast<std::uintptr_t>(ship), 0x600 } }) {
				for (std::size_t off = 0; off < size; off += 8) {
					std::uint64_t p = 0;
					std::uint32_t pid = 0;
					if (!SafeRead(base + off, p) || p < 0x10000) {
						continue;
					}
					if (isPlanet(p, pid)) {
						log += std::format("  {} +{:X} -> planet {:08X}\n", what, off, pid);
						continue;
					}
					for (std::size_t off2 = 0; off2 < 0x200; off2 += 8) {
						std::uint64_t q = 0;
						if (SafeRead(static_cast<std::uintptr_t>(p) + off2, q) && isPlanet(q, pid)) {
							log += std::format("  {} +{:X} -> +{:X} -> planet {:08X}\n", what, off, off2, pid);
						}
					}
				}
			}
		}
		// ... and the other way round: does the planet's record point at its orbit zone?
		{
			const auto jemison = RE::TESForm::LookupByID(0x0003F5A1);
			if (jemison) {
				for (std::size_t off = 0; off < 0x600; off += 4) {
					std::uint32_t v32 = 0;
					std::uint64_t v64 = 0;
					if (SafeRead(reinterpret_cast<std::uintptr_t>(jemison) + off, v32) && v32 == id) {
						log += std::format("  planet record +{:X} holds the orbit zone id\n", off);
					}
					if (off % 8 == 0 && SafeRead(reinterpret_cast<std::uintptr_t>(jemison) + off, v64) && v64 == reinterpret_cast<std::uint64_t>(form)) {
						log += std::format("  planet record +{:X} holds the orbit zone pointer\n", off);
					}
				}
			}
		}
		// test: the orbit zone is not the planet; Jemison's planet record is 0003F5A1
		const std::uint32_t planetId = PlanetOfShip(ship);
		log += std::format("PlanetOfShip -> {:08X}\n", planetId);
		const auto          planet = RE::TESForm::LookupByID(planetId);
		log += std::format("planet {:08X}: {}\n", planetId, planet ? std::format("type {} '{}'", static_cast<int>(planet->GetFormType()), planet->GetFormEditorID() ? planet->GetFormEditorID() : "") : "no such form");
		if (!planet) {
			return log;
		}
		BuilderVector  out{};
		std::uint32_t  body = planetId;
		BuilderContext context{ &body, &out, 0, {} };
		const auto     began = Clock::now();
		const bool     ok = CallWorldspaceWalk(planetId, &context);
		log += "worldspaces visited:\n" + g_walkLog;
		const auto tableBegan = Clock::now();
		const bool tableOk = CallPlanetTable(&body, &context);
		log += std::format("planet table {} in {} us\n", tableOk ? "returned" : "FAULTED", std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - tableBegan).count());
		log += std::format("builder {} in {} us, {} record(s)\n", ok ? "returned" : "FAULTED", std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - began).count(),
			out.end > out.begin ? (out.end - out.begin) >> 7 : 0);
		for (auto rec = out.begin; ok && rec < out.end && rec - out.begin < 0x80 * 40; rec += 0x80) {
			std::uint64_t name = 0, suffix = 0, quest = 0;
			SafeRead(rec + 8, name);
			SafeRead(rec + 0x10, suffix);
			SafeRead(rec + 0x18, quest);
			log += std::format("  record {:X}: '{}' '{}' quest '{}'\n    ", rec, ReadEntryText(static_cast<std::uintptr_t>(name)), ReadEntryText(static_cast<std::uintptr_t>(suffix)),
				ReadEntryText(static_cast<std::uintptr_t>(quest)));
			for (std::size_t off = 0; off < 0x80; off += 8) {
				std::uint64_t q = 0;
				SafeRead(rec + off, q);
				log += std::format("{:016X} ", q);
				if (off % 32 == 24) {
					log += "\n    ";
				}
			}
			double lat = 0, lon = 0;
			SafeRead(rec + 0x20, lat);
			SafeRead(rec + 0x28, lon);
			log += std::format("(doubles +0x20 {:.4f} +0x28 {:.4f})\n", lat, lon);
		}
		return log;
	}

	void AddMarker(std::vector<PlanetMarker>& a_list, PlanetMarker&& a_marker)
	{
		const bool known = std::any_of(a_list.begin(), a_list.end(), [&](const PlanetMarker& o) { return o.name == a_marker.name && std::fabs(o.lat - a_marker.lat) < 1e-6; });
		if (!known) {
			a_list.push_back(std::move(a_marker));
		}
	}

	// The planet the ship is orbiting: its landing sites straight from the game's own builder, no star map involved (game thread, about 2 ms).
	// The records are 0x80 bytes: +0 form id of the place, +8 / +0x10 / +0x18 name / suffix / quest line (string pool entries), +0x40 / +0x48 latitude / longitude
	// (radians), +0x68 type. The builder's result vector is left to the game's allocator and never freed (a few KB per planet, read once per arrival).
	std::vector<PlanetMarker> ReadMarkersDirect(std::uint32_t* a_bodyOut = nullptr)
	{
		std::vector<PlanetMarker> list;
		const auto                player = RE::PlayerCharacter::GetSingleton();
		const auto                ship = player ? player->GetSpaceship(true) : nullptr;
		if (a_bodyOut) {
			*a_bodyOut = 0;
		}
		if (!ship) {
			return list;
		}
		std::uint32_t body = PlanetOfShip(ship);
		if (a_bodyOut) {
			*a_bodyOut = body;
		}
		if (!body) {
			return list;
		}
		auto*          out = new BuilderVector{};  // lives on: the game's code owns the buffer it grows
		BuilderContext context{ &body, out, 0, {} };
		CallWorldspaceWalk(body, &context);  // the game runs both walks for a body: its worldspaces, then the planet's table of surface entries
		CallPlanetTable(&body, &context);
		for (auto rec = out->begin; out->begin && rec < out->end && rec - out->begin < 0x80 * 64; rec += 0x80) {
			PlanetMarker  m;
			std::uint64_t name = 0, suffix = 0, quest = 0, latBits = 0, lonBits = 0;
			SafeRead(rec + 8, name);
			SafeRead(rec + 0x10, suffix);
			SafeRead(rec + 0x18, quest);
			m.name = ReadEntryText(static_cast<std::uintptr_t>(name));
			if (m.name.empty()) {
				continue;
			}
			m.suffix = ReadEntryText(static_cast<std::uintptr_t>(suffix));
			m.quest = ReadEntryText(static_cast<std::uintptr_t>(quest));
			SafeRead(rec + 0x40, latBits);
			SafeRead(rec + 0x48, lonBits);
			std::memcpy(&m.lat, &latBits, 8);
			std::memcpy(&m.lon, &lonBits, 8);
			std::uint8_t type = 0;
			SafeRead(rec + 0x68, type);
			m.type = type;
			SafeRead(rec, m.formId);
			AddMarker(list, std::move(m));
		}
		return list;
	}

	// --- The quest journal's data, read straight from the game's own data model (no journal, no menu) ---
	// The game keeps the journal's data (QuestDataModel) alive and filled from the moment a save is loaded: 17 quests in the test save with names, texts, form ids
	// and objectives, also while the journal was never opened. The model is one entry of the UI data model manager's array (manager = global at RVA 61DF6C0,
	// array size u32 at +0x34, array pointer at +0x38; filled by 15ACA60). Its quest list: element vector at +0x90/+0x98, 0x2D8 bytes per quest; the UI values of
	// a quest sit 0x20 apart from element +0x68 (text values are string pool entries); the objectives are a vector at element +0x288/+0x290, 0x200 bytes each.
	struct QuestObjective
	{
		std::string   text;
		std::uint32_t order{ 0 };  // the journal's order number of the objective
	};
	struct QuestInfo
	{
		std::string                 name;
		std::string                 description;
		std::uint32_t               formId{ 0 };   // the quest's full form id (plugin index in the top byte)
		std::uint32_t               category{ 0 }; // 1 main story, 2 faction, 3 other (read from the test save, not yet certain)
		std::uint32_t               group{ 0 };    // a second sort value (0xFFFFFFFF for none)
		std::uint8_t                flags[6]{};    // six yes/no values of the journal entry; their meaning is not decoded yet
		std::vector<QuestObjective> objectives;
	};

	std::uintptr_t FindQuestModel()
	{
		std::uintptr_t manager = 0, data = 0;
		std::uint32_t  size = 0;
		const auto     base = REL::Offset(0).address();
		if (!SafeRead(base + 0x61DF6C0, manager) || !manager || !SafeRead(manager + 0x34, size) || !SafeRead(manager + 0x38, data) || !data || size > 256) {
			return 0;
		}
		for (std::uint32_t i = 0; i < size; ++i) {
			std::uintptr_t model = 0;
			std::uint64_t  vtable = 0;
			if (SafeRead(data + 8ull * i, model) && model && SafeRead(model, vtable) && vtable == base + 0x4C68D00) {
				return model;
			}
		}
		return 0;
	}

	std::string ReadLongEntryText(std::uintptr_t a_entry, std::size_t a_max)
	{
		char buffer[400]{};
		if (!a_entry || a_max > 390 || !SafeRead(a_entry + 0x18, buffer, a_max)) {
			return {};
		}
		std::string out;
		for (std::size_t i = 0; i < a_max && buffer[i]; ++i) {
			out += buffer[i] >= 0x20 && buffer[i] < 0x7F ? buffer[i] : '?';
		}
		return out;
	}

	std::vector<QuestInfo> ReadQuestsDirect()
	{
		std::vector<QuestInfo> list;
		const auto             model = FindQuestModel();
		std::uint64_t          begin = 0, end = 0;
		if (!model || !SafeRead(model + 0x90, begin) || !SafeRead(model + 0x98, end) || begin < 0x10000 || end < begin || (end - begin) % 0x2D8 != 0 || (end - begin) / 0x2D8 > 200) {
			return list;
		}
		const auto text = [](std::uintptr_t a_at, std::size_t a_max) {
			std::uint64_t entry = 0;
			return SafeRead(a_at, entry) && entry > 0x10000 ? ReadLongEntryText(static_cast<std::uintptr_t>(entry), a_max) : std::string{};
		};
		for (std::uint64_t q = begin; q < end; q += 0x2D8) {
			QuestInfo info;
			info.name = text(q + 0x68, 120);
			if (info.name.empty()) {
				continue;  // an unfilled slot
			}
			info.description = text(q + 0x88, 380);
			SafeRead(q + 0x108, info.category);
			SafeRead(q + 0x128, info.group);
			SafeRead(q + 0x148, info.formId);
			for (int f = 0; f < 6; ++f) {
				SafeRead(q + 0x188 + 0x20 * f, info.flags[f]);
			}
			std::uint64_t objBegin = 0, objEnd = 0;
			if (SafeRead(q + 0x288, objBegin) && SafeRead(q + 0x290, objEnd) && objBegin > 0x10000 && objEnd >= objBegin && (objEnd - objBegin) % 0x200 == 0 && (objEnd - objBegin) / 0x200 <= 64) {
				for (std::uint64_t o = objBegin; o < objEnd; o += 0x200) {
					QuestObjective objective;
					objective.text = text(o + 0x68, 200);
					SafeRead(o + 0xC8, objective.order);
					if (!objective.text.empty()) {
						info.objectives.push_back(std::move(objective));
					}
				}
			}
			list.push_back(std::move(info));
		}
		return list;
	}

	// The slow way: one pass over the process's memory for the element vtable (up to 8 s while the map is open).
	std::vector<PlanetMarker> ReadMarkersFromOpenMap()
	{
		std::vector<PlanetMarker> out;
		static std::uint64_t      vtable = 0;
		vtable = REL::Offset(0).address() + 0x4C93788;
		static std::uintptr_t hits[256];
		static std::uint64_t  which[256];
		const auto            n = FindAnyQwordInProcess(&vtable, 1, hits, which, 256);
		for (std::size_t i = 0; i < n; ++i) {
			PlanetMarker m;
			if (ParseMarkerElement(hits[i], m)) {
				AddMarker(out, std::move(m));
			}
		}
		return out;
	}

	// The fast way: a bounded breadth-first walk over the pointers from the star map object (each object's first 0x400 bytes) looking for marker elements. The
	// elements lie in arrays (0x2E0 bytes apart): there are two (a group's markers and the planet's own list), reached by routes that differ from run to run,
	// so no fixed path is used. The walk stops at a depth of 5, 150000 objects or a time budget.
	std::atomic<std::uintptr_t> g_fetchMenu{ 0 };  // the star map object while it is open for reading (set by the UI thread)

	std::vector<PlanetMarker> ReadMarkersFast()
	{
		std::vector<PlanetMarker> out;
		const auto                menu = g_fetchMenu.load();
		if (!menu) {
			return out;
		}
		const auto  began = Clock::now();
		const auto  target = REL::Offset(0).address() + 0x4C93788;
		const auto  moduleBase = REL::Offset(0).address();
		struct Node
		{
			std::uintptr_t address;
			int            depth;
		};
		std::vector<Node>                  queue;
		std::unordered_set<std::uintptr_t> seen;
		queue.reserve(160000);
		seen.reserve(400000);
		queue.push_back({ menu, 0 });
		seen.insert(menu);
		for (std::size_t n = 0; n < queue.size() && n < 150000; ++n) {
			if ((n & 1023) == 0 && Clock::now() - began > std::chrono::milliseconds(900)) {
				break;
			}
			std::uint64_t block[0x80]{};
			if (!SafeRead(queue[n].address, block, sizeof(block))) {
				continue;
			}
			if (block[0] == target) {
				PlanetMarker m;
				if (ParseMarkerElement(queue[n].address, m)) {
					AddMarker(out, std::move(m));
					for (int k = -12; k <= 12; ++k) {  // its neighbours in the same array
						PlanetMarker neighbour;
						if (k != 0 && ParseMarkerElement(queue[n].address + static_cast<std::ptrdiff_t>(k) * 0x2E0, neighbour)) {
							AddMarker(out, std::move(neighbour));
						}
					}
					continue;
				}
			}
			if (queue[n].depth >= 5) {
				continue;
			}
			for (std::size_t q = 0; q < 0x80; ++q) {
				const auto v = block[q];
				if (v > 0x10000 && v < 0x7FFFFFFE0000ull && (v & 7) == 0 && !(v >= moduleBase && v < moduleBase + 0x8000000) && seen.insert(static_cast<std::uintptr_t>(v)).second) {
					queue.push_back({ static_cast<std::uintptr_t>(v), queue[n].depth + 1 });
				}
			}
		}
		return out;
	}

	// The right-hand list's data: asked of the game's own marker builder on the game thread; nothing is opened or shown.
	void StartMarkerFetch()
	{
		if (g_fetching.exchange(true)) {
			return;
		}
		const auto generation = g_markersGeneration.load();
		SFSE::GetTaskInterface()->AddTask([generation] {
			const auto began = Clock::now();
			std::uint32_t body = 0;
			auto          best = ReadMarkersDirect(&body);
			static std::uint32_t s_loggedBody = 0xFFFFFFFF;  // an empty list is read again every few seconds: log only when the planet or the count changes
			static std::size_t   s_loggedCount = 0;
			if (body != s_loggedBody || best.size() != s_loggedCount) {
				s_loggedBody = body;
				s_loggedCount = best.size();
				REX::INFO("Landing sites: {} marker(s) read directly in {} us (planet {:08X})", best.size(), std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - began).count(), body);
				for (const auto& m : best) {
					REX::INFO("Landing sites:   \"{}\"{} lat {:.4f} lon {:.4f} type {} id {:08X}{}", m.name, m.suffix, m.lat, m.lon, m.type, m.formId, m.quest.empty() ? "" : " quest: " + m.quest);
				}
			}
			if (best.empty()) {
				g_fetchFailedAt = Clock::now();
			}
			{
				std::scoped_lock lock{ g_markersLock };
				g_markers = std::move(best);
				g_markersFetchedGen = generation;
				g_markersBody = body;
			}
			g_fetching = false;
		});
	}

	// The old way (kept for the dev survey): the star map is opened for a moment and its marker objects are read; the planet scene shows for about 0.8 s.
	void StartMarkerFetchViaMap()
	{
		if (g_fetching.exchange(true)) {
			return;
		}
		std::thread([] {
			const auto generation = g_markersGeneration.load();
			REX::INFO("Landing sites: opening the star map (invisibly) to read the planet's markers");
			g_fetchMapOpen = true;
			SFSE::GetTaskInterface()->AddTask([] { RE::UIMessageQueue::GetSingleton()->AddMessage(RE::BSFixedString(kStarMapMenu), RE::UI_MESSAGE_TYPE::kShow); });
			std::vector<PlanetMarker> best;
			int                       stable = 0;
			const auto                began = Clock::now();
			for (int i = 0; i < 30; ++i) {
				std::this_thread::sleep_for(std::chrono::milliseconds(150));
				auto read = ReadMarkersFast();
				REX::INFO("Landing sites: poll {} after {} ms: {} marker(s)", i + 1, std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - began).count(), read.size());
				if (!read.empty() && read.size() == best.size()) {
					++stable;
				} else {
					stable = 0;
				}
				if (!read.empty()) {
					best = std::move(read);
				}
				if (stable >= 1) {  // two reads in a row agree
					break;
				}
			}
			// DEV: which values inside each marker element are real game forms (the marker's reference? its location?)
			if (g_devEvents.load()) {
				for (const auto& m : best) {
					for (std::size_t off = 0; off < 0x2E0; off += 4) {
						std::uint32_t v = 0;
						if (!SafeRead(m.element + off, v) || v < 0x1000 || v == 0xFFFFFFFF) {
							continue;
						}
						if (const auto form = RE::TESForm::LookupByID(v)) {
							std::string extra;
							if (const auto ref = form->As<RE::TESObjectREFR>()) {
								const auto position = ref->GetPosition();
								extra = std::format(" a REFERENCE at ({:.0f} {:.0f} {:.0f})", position.x, position.y, position.z);
							}
							REX::INFO("Landing sites: {} element +{:X} = {:08X} is a form: type {} '{}'{}", m.name, off, v, static_cast<int>(form->GetFormType()),
								form->GetFormEditorID() ? form->GetFormEditorID() : "", extra);
						}
					}
				}
			}
			REX::INFO("Landing sites: {} marker(s) read in {} ms", best.size(), std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - began).count());
			for (const auto& m : best) {
				REX::INFO("Landing sites:   \"{}\"{} lat {:.4f} lon {:.4f} type {} id {:08X}{}", m.name, m.suffix, m.lat, m.lon, m.type, m.formId, m.quest.empty() ? "" : " quest: " + m.quest);
			}
			SFSE::GetTaskInterface()->AddTask([] { RE::UIMessageQueue::GetSingleton()->AddMessage(RE::BSFixedString(kStarMapMenu), RE::UI_MESSAGE_TYPE::kHide); });
			std::this_thread::sleep_for(std::chrono::milliseconds(1500));
			g_fetchMapOpen = false;
			if (best.empty()) {
				g_fetchFailedAt = Clock::now();
			}
			{
				std::scoped_lock lock{ g_markersLock };
				g_markers = std::move(best);
				g_markersFetchedGen = generation;
			}
			g_fetching = false;
		}).detach();
	}

	void StartDevKeys()
	{
		bool        enabled = false;
		std::ifstream in(R"(Data\SFSE\Plugins\SLP_ShipLaunch.ini)");
		for (std::string line; std::getline(in, line);) {
			line = line.substr(0, line.find(';'));
			if (line.starts_with("DevKeys=")) {
				enabled = line.size() > 8 && line[8] == '1';
			}
		}
		if (!enabled) {
			return;
		}
		REX::INFO("Dev keys are on: Caps Lock = star map snapshot, Scroll Lock / Num Lock = trace the landing code (90 s each) (open the star map on a planet first); the landing event is logged");
		g_devEvents = true;
		std::thread([] {
			bool was = false;
			while (true) {
				std::this_thread::sleep_for(std::chrono::milliseconds(60));
				const bool down = IsKeyDown(0x14);  // VK_CAPITAL
				if (down && !was) {
					static int s_snapshot = 0;
					REX::INFO("=== Snapshot #{} (Caps Lock) ===", ++s_snapshot);
					SurveyStarMapModels();
					DumpTravelFields();
					SurveyLandingMarkers();  // the "Landing Area" the game creates when a landing target is set
					REX::INFO("=== Snapshot #{} done ===", s_snapshot);
				}
				was = down;
				static bool wasScroll = false;
				const bool  scroll = IsKeyDown(0x91);  // VK_SCROLL
				if (scroll && !wasScroll) {
					TraceLanding(0);
				}
				wasScroll = scroll;
				static bool wasNum = false;
				const bool  num = IsKeyDown(0x90);  // VK_NUMLOCK
				if (num && !wasNum) {
					TraceLanding(1);
				}
				wasNum = num;
			}
		}).detach();
	}

	Panel::State      g_panelState;         // protected by g_hudShare; the UI thread draws it
	bool              g_panelOpen = false;  // game thread only
	constexpr float   kHeadRestDefault = -5.5f;  // the camera's yaw with the head straight ahead in free look: -5 and -6 in the sessions measured
	float             g_headRest = kHeadRestDefault;  // ... nudged slowly toward where the head really rests (never more than 12 degrees away)
	Clock::time_point g_headLastAtHelm{};
	std::uint32_t     g_panelSelected = 0;
	Panel::State      g_panelStateRight;    // protected by g_hudShare; the UI thread draws it
	Panel::QuestState g_questState;         // protected by g_hudShare; the UI thread draws it
	int               g_rightSelected = 0;
	constexpr float   kLightYearsPerParsec = 3.2616f;
	constexpr float   kOpenDegrees = 25.0f;   // the head is turned this far left: the list opens
	constexpr float   kCloseDegrees = 15.0f;  // ... and closes again below this

	// --- Quests on the systems list ---
	// Which started quests point to which system (from ReadQuestsDirect + GetQuestTargets), for the diamond after a system's name and the quest window.
	struct QuestHere
	{
		std::string name;       // upper case
		std::string objective;  // upper case
		bool        tracked{ false };
	};
	std::map<std::uint32_t, std::vector<QuestHere>> g_questsBySystem;  // star id -> its quests, the tracked one first; game thread only
	std::string                                     g_questSignature;
	Clock::time_point                               g_questsComputedAt{};

	// The objective of a quest that goes with one of its targets: the first whose text names the place or the system, else the first not used yet, else the first.
	std::string ObjectiveFor(const QuestInfo& a_quest, const QuestTarget& a_target, std::vector<bool>& a_used)
	{
		const auto place = a_target.place ? Upper(DestinationName(a_target.place)) : std::string{};
		const auto system = Upper(DestinationName(a_target.system));
		for (std::size_t i = 0; i < a_quest.objectives.size(); ++i) {
			const auto text = Upper(a_quest.objectives[i].text);
			if (!a_used[i] && ((place.size() > 1 && text.find(place) != std::string::npos) || (system.size() > 1 && text.find(system) != std::string::npos))) {
				a_used[i] = true;
				return a_quest.objectives[i].text;
			}
		}
		for (std::size_t i = 0; i < a_quest.objectives.size(); ++i) {
			if (!a_used[i]) {
				a_used[i] = true;
				return a_quest.objectives[i].text;
			}
		}
		return a_quest.objectives.empty() ? std::string{} : a_quest.objectives.front().text;
	}

	// Game thread, cheap (the journal is read in well under a millisecond): the targets are worked out again only when a quest or objective changed, and at most
	// once a minute otherwise.
	void RefreshQuests()
	{
		const auto  quests = ReadQuestsDirect();
		std::string signature;
		for (const auto& q : quests) {
			signature += std::format("{:08X}:{}:{};", q.formId, q.objectives.size(), q.objectives.empty() ? std::string{} : q.objectives.front().text);
		}
		const auto now = Clock::now();
		if (signature == g_questSignature && now - g_questsComputedAt < std::chrono::seconds(60)) {
			return;
		}
		g_questSignature = signature;
		g_questsComputedAt = now;
		std::map<std::uint32_t, std::vector<QuestHere>> result;
		for (const auto& q : quests) {
			if (!q.formId) {
				continue;  // the "Activities" entry
			}
			bool       tracked = false;
			const auto targets = GetQuestTargets(q.formId, &tracked);
			std::vector<bool> used(q.objectives.size(), false);
			for (const auto& t : targets) {
				auto& list = result[t.system];
				const auto name = Upper(q.name);
				if (std::any_of(list.begin(), list.end(), [&](const QuestHere& h) { return h.name == name; })) {
					continue;  // one entry per quest and system
				}
				list.push_back({ name, Upper(ObjectiveFor(q, t, used)), tracked });
			}
		}
		for (auto& [system, list] : result) {
			std::stable_sort(list.begin(), list.end(), [](const QuestHere& a, const QuestHere& b) { return a.tracked && !b.tracked; });
		}
		REX::INFO("Quests: {} started quest(s), {} system(s) with quest targets", quests.size(), result.size());
		g_questsBySystem = std::move(result);
	}

	// Game thread: the held key while the landing list is open. Asks the game to land the ship at the selected site, the way the star map's travel does.
	void LandOnSelectedSite()
	{
		static Clock::time_point s_lastRequest{};
		if (Clock::now() - s_lastRequest < std::chrono::seconds(15)) {
			return;  // a landing is under way: the held key repeats
		}
		const auto player = RE::PlayerCharacter::GetSingleton();
		const auto ship = player ? player->GetSpaceship(true) : nullptr;
		const auto body = ship ? PlanetOfShip(ship) : 0;
		PlanetMarker site;
		{
			std::scoped_lock lock{ g_markersLock };
			if (g_markers.empty() || g_markersFetchedGen != g_markersGeneration.load() || g_markersBody != body) {  // the list must be the one of the planet in orbit now
				REX::INFO("Landing: the list is not ready");
				HudUi::PlaySound("UICockpitHUDWeaponChargeDepleted");
				return;
			}
			site = g_markers[std::clamp(g_rightSelected, 0, static_cast<int>(g_markers.size()) - 1)];
		}
		if (!site.formId || !body) {
			REX::INFO("Landing: refused ({} has form id {:08X}, planet {:08X})", site.name, site.formId, body);
			HudUi::PlaySound("UICockpitHUDWeaponChargeDepleted");
			return;
		}
		REX::INFO("Landing: requesting {} (form {:08X}) on planet {:08X}, latitude {:.4f} longitude {:.4f}", site.name, site.formId, body, site.lat, site.lon);
		s_lastRequest = Clock::now();
		if (!CallLandingRequest(body, site.formId, site.lon, site.lat)) {
			REX::WARN("Landing: the game's landing request faulted");
			HudUi::PlaySound("UICockpitHUDWeaponChargeDepleted");
			return;
		}
		REX::INFO("Landing: request made");
	}

	void ClosePanel(std::mutex& a_lock);  // defined below

	// Game thread, at the helm: opens the list when the head is turned left, moves its selection with the wheel, publishes what to draw.
	void UpdatePanel(RE::TESObjectREFR* a_ship, std::mutex& a_lock)
	{
		const auto now = Clock::now();
		g_headLastAtHelm = now;
		// Strict: the lists exist only in the free look camera, never right after the camera was swapped, and the reference angle is a constant (the old way took
		// the first reading after sitting down as the reference, which went wrong whenever that reading was taken in another camera state or mid-turn).
		static float             s_previousYaw = 1000.0f;
		static Clock::time_point s_blockedUntil{};
		float                    yaw = 0.0f;
		bool                     stateChanged = false;
		const bool               freeLook = FreeLookViewActive(&stateChanged);
		if (stateChanged) {
			s_previousYaw = 1000.0f;
			s_blockedUntil = now + std::chrono::milliseconds(1200);
		}
		if ((!freeLook && g_devForceLook.load() != 1) || !GetHeadYaw(a_ship, yaw)) {
			s_previousYaw = 1000.0f;
			s_blockedUntil = now + std::chrono::milliseconds(700);  // and a short moment after free look is back
			ClosePanel(a_lock);
			return;
		}
		if (s_previousYaw < 999.0f && std::fabs(WrapAngle(yaw - s_previousYaw)) > 70.0f) {  // no head turns that fast in one step: the camera was swapped
			s_blockedUntil = now + std::chrono::milliseconds(700);
			REX::INFO("Head: the angle jumped from {:.0f} to {:.0f} degrees in one step: the lists stay closed for a moment", s_previousYaw, yaw);
		}
		s_previousYaw = yaw;
		if (now < s_blockedUntil) {
			ClosePanel(a_lock);
			return;
		}
		static float             s_settleYaw = 1000.0f;
		static Clock::time_point s_settleSince{};
		if (std::fabs(WrapAngle(yaw - s_settleYaw)) > 2.0f) {
			s_settleYaw = yaw;
			s_settleSince = now;
		} else if (now - s_settleSince > std::chrono::milliseconds(1500) && std::fabs(WrapAngle(yaw - g_headRest)) < 6.0f) {  // the head rests: the reference follows slowly
			g_headRest = std::clamp(g_headRest + WrapAngle(yaw - g_headRest) * 0.05f, kHeadRestDefault - 12.0f, kHeadRestDefault + 12.0f);
		}
		float left = WrapAngle(yaw - g_headRest);  // measured in play: the yaw grows as the head turns to the player's left
		if (g_devForceLook.load() == 1) {
			left = 90.0f;
		}
		if (!g_panelOpen && left > kOpenDegrees) {
			g_panelOpen = true;
			static bool s_surveyed = false;
			if (!s_surveyed) {
				s_surveyed = true;
				RunGuarded([](void*) { SurveyQuestTargets(); }, nullptr, "quest survey");
			}
		} else if (g_panelOpen && left < kCloseDegrees) {
			g_panelOpen = false;
		}
		// Looking to the right is for the planet in orbit: its landing sites.
		if (!g_rightOpen && left < -kOpenDegrees) {
			g_rightOpen = true;
		} else if (g_rightOpen && left > -kCloseDegrees) {
			g_rightOpen = false;
		}
		// The list belongs to the planet the ship orbits: it is read again when that changes (an arrival, or a flight to another planet of the system), and an
		// empty list (not in orbit yet, a planet without known sites) is tried again every few seconds. Reading costs about 2 ms.
		static std::uint32_t     s_bodyNow = 0;
		static Clock::time_point s_bodyChecked{};
		if (g_rightOpen && now - s_bodyChecked > std::chrono::milliseconds(1000)) {
			s_bodyChecked = now;
			s_bodyNow = PlanetOfShip(a_ship);
		}
		if (g_rightOpen && !g_fetching.load()) {
			bool stale = false;
			{
				std::scoped_lock lock{ g_markersLock };
				stale = g_markersFetchedGen != g_markersGeneration.load() || g_markersBody != s_bodyNow || (g_markers.empty() && now - g_fetchFailedAt > std::chrono::seconds(3));
			}
			if (stale && !IsBlockingMenuOpen()) {
				StartMarkerFetch();
			}
		}
		SeatInput::Listen(g_panelOpen || g_rightOpen);
		if (!g_panelOpen) {
			SeatInput::CloseQuestWindow();  // a press of the key while the list is closed must not open the window with the next list
		}
		Panel::State      state;
		Panel::QuestState quests;
		if (g_panelOpen) {
			RefreshQuests();
			std::vector<Neighbour> list;
			{
				std::scoped_lock lock{ g_nearbyLock };
				for (const auto& n : g_nearby) {
					if (n.distance * kLightYearsPerParsec >= 0.2f) {  // the companion star of the ship's own system is not a place to jump to
						list.push_back(n);
					}
				}
			}
			int index = 0;
			for (int i = 0; i < static_cast<int>(list.size()); ++i) {
				if (list[i].system == g_panelSelected) {
					index = i;
				}
			}
			index += SeatInput::TakeSelectionDelta();
			index = std::clamp(index, 0, std::max(0, static_cast<int>(list.size()) - 1));
			if (g_devForceLook.load() == 1) {
				for (int i = 0; i < static_cast<int>(list.size()); ++i) {
					if (g_questsBySystem.contains(list[i].system)) {
						index = i;
						break;
					}
				}
			}
			g_panelSelected = list.empty() ? 0 : list[index].system;
			// the plotted course: a jump to one of its stops keeps it, a jump anywhere else clears it (see CheckCourseAfterArrival)
			const auto course = GetRememberedCourse();
			state.hasCourse = !course.empty();
			for (const auto& n : list) {
				int mark = 0;
				for (const auto& leg : course) {
					if (leg.system == n.system) {
						mark = (&leg == &course.back()) ? 2 : 1;
					}
				}
				state.rows.push_back({ Upper(DestinationName(n.system)), n.distance * kLightYearsPerParsec, n.result == 0 ? 0 : 1, mark });
				if (const auto here = g_questsBySystem.find(n.system); here != g_questsBySystem.end() && !here->second.empty()) {
					state.rows.back().quest = here->second.front().tracked ? 2 : 1;
				}
			}
			state.open = !list.empty();
			state.selected = index;
			if (!list.empty()) {  // the quest window: the quests that point to the highlighted system
				const auto here = g_questsBySystem.find(list[index].system);
				if (here != g_questsBySystem.end() && !here->second.empty()) {
					state.questKey = SeatInput::QuestKeyLabel();
					if (SeatInput::QuestWindowOpen() || g_devForceLook.load() == 1) {
						quests.open = true;
						quests.title = Upper(DestinationName(list[index].system)) + " QUESTS";
						for (std::size_t q = 0; q < here->second.size() && q < 3; ++q) {
							quests.quests.push_back({ here->second[q].name, here->second[q].objective, here->second[q].tracked });
						}
						quests.more = static_cast<int>(here->second.size()) - static_cast<int>(quests.quests.size());
					}
				}
			}
			state.note = list.empty() ? "" : list[index].result == 0 ? "HOLD " + SeatInput::KeyLabel() + " TO JUMP" : "NOT ENOUGH FUEL";
			state.key = SeatInput::KeyLabel();
		}
		g_selectedSystem = state.open ? g_panelSelected : 0;

		Panel::State right;
		if (g_rightOpen) {
			right.open = true;
			right.title = "LANDING SITES";
			std::vector<PlanetMarker> markers;
			bool                      ready = false;
			{
				std::scoped_lock lock{ g_markersLock };
				markers = g_markers;
				ready = g_markersFetchedGen == g_markersGeneration.load() && g_markersBody == s_bodyNow;
			}
			if (!ready || markers.empty()) {
				right.rows.push_back({ !ready ? "READING THE MAP..." : s_bodyNow == 0 ? "NOT IN ORBIT OF A PLANET" : "NO SITES FOUND", 0.0f, 0, 0, "..." });
				right.header = "0 SITES";
				right.selected = 0;
			} else {
				if (!g_panelOpen) {
					g_rightSelected += SeatInput::TakeSelectionDelta();
				}
				g_rightSelected = std::clamp(g_rightSelected, 0, static_cast<int>(markers.size()) - 1);
				for (const auto& m : markers) {
					const bool explored = m.suffix.find("xplored") != std::string::npos;
					right.rows.push_back({ Upper(m.name), 0.0f, 0, 0, explored ? "EXPLORED" : "" });
					if (right.rows.back().detail.empty()) {
						right.rows.back().detail = " ";  // keep the distance column empty
					}
				}
				right.selected = g_rightSelected;
				right.header = std::format("{} SITES", markers.size());
				right.note = "HOLD " + SeatInput::KeyLabel() + " TO LAND";
			}
		}
		std::scoped_lock lock{ a_lock };
		g_panelState = std::move(state);
		g_panelStateRight = std::move(right);
		g_questState = std::move(quests);
	}

	// Not at the helm (or a jump runs): the list is closed.
	void ClosePanel(std::mutex& a_lock)
	{
		if (g_panelOpen || g_rightOpen || g_selectedSystem.load()) {
			g_panelOpen = false;
			g_rightOpen = false;
			g_selectedSystem = 0;
			SeatInput::Listen(false);
			SeatInput::CloseQuestWindow();
			std::scoped_lock lock{ a_lock };
			g_panelState = {};
			g_panelStateRight = {};
			g_questState = {};
		}
	}

	// --- The on-screen "HOLD [Y] GRAV JUMP" prompt ---
	std::atomic_int  g_promptDebug{ 0 };  // harness only: 1 = always show, 2 = show as the mission jump
	std::atomic_bool g_promptPending{ false };

	std::atomic<std::int64_t> g_hudReadyAt{ 0 };   // steady-clock ticks: nothing is drawn into a HUD before this
	std::atomic_bool          g_promptBroken{ false };
	std::atomic_bool          g_hudResetRequested{ false };  // a HUD change: the UI thread drops what it knows about the old HUD (touching nothing in it)
	std::atomic<std::int64_t> g_readHudUntil{ 0 };           // steady-clock ticks: the UI thread reads the HUD only while the player is at the helm
	std::atomic<std::int64_t> g_jumpBusyUntil{ 0 };          // steady-clock ticks: no prompt while a grav jump runs (set by the jump stage events)

	// Logs what the HUD has focused whenever that changes (a bounded number of lines), so a test can be read back from the log.
	void NoteFocus(const HudUi::PromptBar& a_bar)
	{
		static int s_state = -1;  // 0 nothing focused, 1 the mission, 2 something else
		static int s_lines = 0;
		const int  state = a_bar.missionShown ? 1 : a_bar.targetFocused ? 2 : 0;
		if (state != s_state && s_lines < 80) {
			s_state = state;
			++s_lines;
			REX::INFO("Prompt focus: {} (HUD focused target index {}{}; game prompts: {})", state == 1 ? "the mission" : state == 2 ? "something else" : "nothing",
				a_bar.infoTargetIndex, a_bar.targetKnown ? "" : ", not readable", a_bar.labels.empty() ? "none" : a_bar.labels);
		}
	}

	// Logs when the prompt becomes shown or hidden, and why (a bounded number of lines), so "it vanished" can be explained from the log.
	void NotePromptState(const Prompt::State& a_wanted, const std::string& a_why)
	{
		static std::string s_last = "?";
		static int         s_lines = 0;
		const std::string  now = a_wanted.show ? std::format("shown: {}{}", a_wanted.mission ? "mission target " : "plotted course ", a_wanted.problem.empty() ? a_wanted.target : a_wanted.problem)
		                                       : std::format("hidden: {}", a_why.empty() ? "nothing to show" : a_why);
		if (now != s_last && s_lines < 200) {
			s_last = now;
			++s_lines;
			REX::INFO("Prompt {}", now);
		}
	}

	// Game thread (a task every 50 ms): decides what the prompt should show from the game's state and the UI thread's last reading of the HUD.
	// It never touches a HUD movie.
	void PromptDecide()
	{
		Prompt::State wanted;
		std::string   why;  // why nothing is shown, for the log
		bool          panelHandled = false;
		if (!g_promptDebug.load()) {
			const char* helmWhy = "";
			if (!IsGameplayReady()) {
				why = "the game is not ready (loading, or the controls are locked)";
			} else if (IsBlockingMenuOpen()) {
				why = "a menu is open";
			} else if (Clock::now().time_since_epoch().count() < g_jumpBusyUntil.load()) {
				why = "a grav jump is in progress";  // the game's jump state values drop back to idle during the tunnel; its stage events are the reliable signal
			} else if (const auto ship = GetHelmShip(true, &helmWhy)) {
				LogCameraState();
				if (g_courseCheckPending.exchange(false)) {
					CheckCourseAfterArrival(ship);
				}
				UpdatePanel(ship, g_hudShare);
				panelHandled = true;
				static Clock::time_point s_scanned{};
				if (Clock::now() - s_scanned > std::chrono::seconds(2)) {
					s_scanned = Clock::now();
					ScanNeighbours(ship);
				}
				g_readHudUntil = (Clock::now() + std::chrono::milliseconds(600)).time_since_epoch().count();
				auto barReading = GetHudBar();
				if (!barReading && g_selectedSystem.load()) {
					barReading = HudUi::PromptBar{};
				}
				if (const auto bar = barReading) {
					NoteFocus(*bar);
					if (const auto target = ResolveJumpTarget(*bar, &why)) {
						const auto plan = CachedJumpPlan(ship, *target);
						wanted.show = !g_panelOpen;  // the list has its own hold-to-jump line while it is open
						wanted.mission = target->mission;
						wanted.problem = plan.problem;
						wanted.target = plan.label;
						wanted.reach = plan.reach;
						wanted.total = plan.total;
					}
				} else {
					why = "no fresh reading of the HUD";
				}
			} else {
				why = helmWhy;
			}
		}
		if (!panelHandled) {
			ClosePanel(g_hudShare);
		}
		NotePromptState(wanted, why);
		std::scoped_lock lock{ g_hudShare };
		g_promptWanted = std::move(wanted);
	}

	// The decision runs inside a safety net: if anything in it (or in the game code it calls) ever faults, the fault is logged with its
	// address and the prompt switches itself off for the rest of the session instead of taking the game down.
	void PromptDecideGuarded()
	{
		static auto         windowStart = Clock::now();
		static std::int64_t windowRuns = 0;
		static std::int64_t windowMicros = 0;
		static std::int64_t windowWorst = 0;
		static int          reports = 0;
		if (!g_promptBroken) {
			const auto began = Clock::now();
			if (!RunGuarded([](void*) { PromptDecide(); }, nullptr, "prompt decision")) {
				g_promptBroken = true;
				std::scoped_lock lock{ g_hudShare };
				g_promptWanted = {};
				REX::WARN("The grav jump prompt is switched off for this session after a fault");
			}
			// What the decision costs the game thread (it runs every 50 ms): reported every minute, so the mod's cost is a number in the log.
			const auto micros = std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - began).count();
			++windowRuns;
			windowMicros += micros;
			windowWorst = std::max<std::int64_t>(windowWorst, micros);
			if (Clock::now() - windowStart > std::chrono::seconds(60) && reports < 30) {
				REX::INFO("Prompt decision: {} runs in the last minute, {} us on average, {} us at worst", windowRuns, windowMicros / std::max<std::int64_t>(windowRuns, 1), windowWorst);
				++reports;
				windowStart = Clock::now();
				windowRuns = windowMicros = windowWorst = 0;
			}
		}
		g_promptPending = false;
	}

	// UI thread, once per frame (called from the hook in hudui, inside a fault guard): reads the HUD for the game thread and draws the prompt.
	void PromptUiFrame()
	{
		if (g_hudResetRequested.exchange(false)) {
			Panel::Forget();
			Prompt::Forget();  // the HUD it lived in is closing or new: nothing is touched in it, the leftover is swept later
			HudUi::Detach();
		}
		if (g_fetchMapOpen.load()) {  // the star map is open only to be read: never visible
			const auto menu = GetStarMap();
			g_fetchMenu = reinterpret_cast<std::uintptr_t>(menu);
			if (menu) {
				SetInterfaceVisible(menu, false);
			}
		}
		if (g_promptBroken.load() || Clock::now().time_since_epoch().count() < g_hudReadyAt.load()) {
			return;
		}
		static Clock::time_point s_last{};
		const auto               now = Clock::now();
		if (now - s_last < std::chrono::milliseconds(40)) {  // 25 readings a second are plenty
			Panel::Frame();  // ... but the list's opening animation is drawn on every frame
			return;
		}
		s_last = now;

		const bool       reading = g_promptDebug.load() != 0 || now.time_since_epoch().count() <= g_readHudUntil.load();  // not at the helm: leave the HUD alone
		HudUi::PromptBar bar;
		if (reading) {
			bar = HudUi::ReadPromptBar();
		}
		Prompt::State state;
		{
			std::scoped_lock lock{ g_hudShare };
			g_hudBar = bar;
			g_hudBarAt = now;
			state = g_promptWanted;
		}
		state.key = SeatInput::KeyLabel();
		state.hold = SeatInput::HoldProgress();
		if (const auto debug = g_promptDebug.load()) {  // harness only
			static const auto start = Clock::now();
			const auto        t = std::chrono::duration<float>(now - start).count();
			state.show = bar.found;
			state.mission = debug == 2;
			state.target = "AKILA";
			state.hold = std::min(1.0f, std::fmod(t, 4.0f) / 3.0f);  // cycles through the hold animation
		}
		state.barX = bar.x;
		state.barY = bar.y;
		Prompt::Update(state);
		Panel::State panel;
		{
			std::scoped_lock lock{ g_hudShare };
			panel = g_panelState;
		}
		panel.hold = state.hold;
		Panel::Update(Panel::Side::Left, panel);
		Panel::State panelRight;
		{
			std::scoped_lock lock{ g_hudShare };
			panelRight = g_panelStateRight;
		}
		panelRight.hold = state.hold;
		Panel::Update(Panel::Side::Right, panelRight);
		Panel::QuestState questWindow;
		{
			std::scoped_lock lock{ g_hudShare };
			questWindow = g_questState;
		}
		Panel::UpdateQuests(questWindow);
	}

	void StartPromptTicker()
	{
		StartDevKeys();
		std::thread([] {
			while (true) {
				std::this_thread::sleep_for(std::chrono::milliseconds(50));
				if (!g_promptPending.exchange(true)) {
					SFSE::GetTaskInterface()->AddTask(PromptDecideGuarded);
				}
			}
		}).detach();
	}

	class MenuWatcher final : public RE::BSTEventSink<RE::MenuOpenCloseEvent>
	{
	public:
		RE::BSEventNotifyControl ProcessEvent(const RE::MenuOpenCloseEvent& a_event, RE::BSTEventSource<RE::MenuOpenCloseEvent>*) override
		{
			// Never hold interface objects across a loading screen or a HUD change (standing up from the pilot seat swaps the HUD).
			if ((a_event.opening && a_event.menuName == "LoadingMenu") || a_event.menuName == "SpaceshipHudMenu" || a_event.menuName == "HUDMenu") {
				REX::INFO("HUD/loading change: {} {} -> prompt forgotten", a_event.menuName.c_str(), a_event.opening ? "opened" : "closed");  // breadcrumb for crash hunting
				g_hudResetRequested = true;  // the UI thread drops its records (no call into the interface here: it is closing or just being built)
				if (a_event.opening) {  // give a new HUD a moment to finish building before anything is drawn into it
					g_hudReadyAt = (Clock::now() + std::chrono::milliseconds(1500)).time_since_epoch().count();
				}
			}
			if (a_event.menuName != kStarMapMenu) {
				return RE::BSEventNotifyControl::kContinue;
			}
			if (!a_event.opening) {
				g_starMapOpen = false;
				return RE::BSEventNotifyControl::kContinue;
			}

			g_starMapOpen = true;
			const auto flag = GetFlag();
			if (flag && flag->value == kRequestMapTravel) {
				flag->value = 0.0f;
				RunMapTravel();
				return RE::BSEventNotifyControl::kContinue;
			}

			// A normal star map opening: keep track of the course the player sets.
			std::thread([] {
				while (g_starMapOpen) {
					SFSE::GetTaskInterface()->AddTask(RememberCourse);
					std::this_thread::sleep_for(kPollInterval);
				}
			}).detach();
			return RE::BSEventNotifyControl::kContinue;
		}
	};

	MenuWatcher g_menuWatcher;

	// Diagnostics: logs every grav jump stage the game reports for the player's ship.
	class GravJumpWatcher final : public RE::BSTEventSink<RE::Spaceship::GravJumpEvent>
	{
	public:
		RE::BSEventNotifyControl ProcessEvent(const RE::Spaceship::GravJumpEvent& a_event, RE::BSTEventSource<RE::Spaceship::GravJumpEvent>*) override
		{
			const auto player = RE::PlayerCharacter::GetSingleton();
			if (player && a_event.ship.get() == player->GetSpaceship(true)) {
				const auto destination = a_event.destination.get();
				REX::INFO("Grav jump event: state {} destination {}", a_event.state, destination ? destination->GetFormEditorID() : "none");
				// a stage before the arrival: busy (60 s at most, in case the arrival is never reported); the arrival: a short pause, which also covers
				// the gap between two chained jumps
				const auto busy = a_event.state == kGravJumpArrived ? std::chrono::milliseconds(2000) : std::chrono::milliseconds(60000);
				g_jumpBusyUntil = (Clock::now() + busy).time_since_epoch().count();
				if (a_event.state == kGravJumpArrived && a_event.ship.get() == g_gravDrivePowerRestore.ship) {
					RestoreGravDrivePower();
				}
				if (a_event.state == kGravJumpArrived) {
					g_courseCheckPending = true;  // checked on the game thread once the ship is back at the helm
					++g_markersGeneration;         // another planet: its landing sites are read again
				}
				if (a_event.state == kGravJumpArrived && !g_seatJump.exchange(false)) {
					AddRecentCourse(GetRememberedCourse(), "arrived");  // the panel's recent destinations: only for a jump along the remembered course
				}
			}
			return RE::BSEventNotifyControl::kContinue;
		}
	};

	GravJumpWatcher g_gravJumpWatcher;

	// --- Automated test harness --------------------------------------------------------------------------
	// Development only: active when autotest\request.ini exists. Waits for a loaded game (the launcher loads
	// the save), runs one scenario, reports to autotest\result.txt and closes the game, so experiments can run
	// unattended. The request file is renamed when picked up, so a normal launch never runs a test.
	const std::filesystem::path kAutotestDir{ R"(D:\Starfield_Mods\ShipLaunch\autotest)" };

	struct AutotestConfig
	{
		std::string                        scenario{ "idle" };
		std::vector<RouteLeg>              legs;
		int                                settleSeconds{ 6 };
		int                                durationSeconds{ 30 };
		std::map<std::string, std::string> options;
	};

	std::optional<AutotestConfig> g_autotest;
	std::mutex                    g_reportLock;

	void Report(const std::string& a_line)
	{
		REX::INFO("[autotest] {}", a_line);
		std::scoped_lock lock{ g_reportLock };
		std::ofstream out(kAutotestDir / "result.txt", std::ios::app);
		out << a_line << '\n';
	}

	std::optional<AutotestConfig> ReadAutotestRequest()
	{
		const auto request = kAutotestDir / "request.ini";
		std::error_code ec;
		if (!std::filesystem::exists(request, ec)) {
			return std::nullopt;
		}
		AutotestConfig config;
		std::ifstream in(request);
		for (std::string line; std::getline(in, line);) {
			const auto eq = line.find('=');
			if (eq == std::string::npos || line.starts_with('#')) {
				continue;
			}
			const auto key = line.substr(0, eq);
			const auto value = line.substr(eq + 1);
			if (key == "scenario") {
				config.scenario = value;
			} else if (key == "settle") {
				config.settleSeconds = std::stoi(value);
			} else if (key == "duration") {
				config.durationSeconds = std::stoi(value);
			} else if (key == "legs") {
				std::stringstream legs(value);
				for (std::string leg; std::getline(legs, leg, ',');) {
					const auto colon = leg.find(':');
					config.legs.push_back({ static_cast<std::uint32_t>(std::stoul(leg.substr(0, colon), nullptr, 16)),
						static_cast<std::uint32_t>(std::stoul(leg.substr(colon + 1), nullptr, 16)) });
				}
			} else {
				config.options[key] = value;
			}
		}
		in.close();
		std::filesystem::rename(request, kAutotestDir / "request.running", ec);
		std::filesystem::remove(kAutotestDir / "result.txt", ec);
		return config;
	}

	bool IsGameplayReady()
	{
		const auto player = RE::PlayerCharacter::GetSingleton();
		const auto ui = RE::UI::GetSingleton();
		return player && player->parentCell && ui && !ui->IsMenuOpen("LoadingMenu") && !ui->IsMenuOpen("MainMenu");
	}

	// Runs a task on the game thread and waits for its result (or gives up after a timeout).
	template <class T>
	std::optional<T> OnGameThread(std::function<T()> a_task, std::chrono::milliseconds a_timeout = std::chrono::seconds(10))
	{
		auto promise = std::make_shared<std::promise<T>>();
		auto future = promise->get_future();
		SFSE::GetTaskInterface()->AddTask([promise, a_task] { promise->set_value(a_task()); });
		if (future.wait_for(a_timeout) != std::future_status::ready) {
			return std::nullopt;
		}
		return future.get();
	}

	std::string DescribePlayerPosition()
	{
		const auto player = RE::PlayerCharacter::GetSingleton();
		if (!player) {
			return "no player";
		}
		const auto p = player->GetPosition();
		return std::format("player pos ({:.2f}, {:.2f}, {:.2f})", p.x, p.y, p.z);
	}

	std::string DescribePlayerShip()
	{
		const auto player = RE::PlayerCharacter::GetSingleton();
		const auto ship = player ? player->GetSpaceship(true) : nullptr;
		if (!ship) {
			return "player not in a ship";
		}
		const auto playerFlags = *reinterpret_cast<std::uint32_t*>(reinterpret_cast<std::uintptr_t>(player) + 0x37C);
		const auto shipCell = ship->parentCell;
		const auto playerCell = player->parentCell;
		return std::format("ship {:08X} {} in cell {} | player cell {} | in space {} | docked {} | pilot is player {} | player flags 37C={:08X}",
			ship->GetFormID(), ship->GetFormEditorID(), shipCell ? shipCell->GetFormEditorID() : "none",
			playerCell ? playerCell->GetFormEditorID() : "none", ship->IsInSpace(false), ship->IsSpaceshipDocked(),
			ship->GetSpaceshipPilot() == player, playerFlags);
	}

	std::string DescribeRecentDestinations()
	{
		std::scoped_lock lock{ g_courseLock };
		std::string text = std::format("{} recent:", g_recentCourses.size());
		for (const auto& course : g_recentCourses) {
			text += " " + DestinationName(course.back().destination) + ";";
		}
		return text;
	}

	// "equipname=<in-game name>": add that armor to the player and equip it (e.g. the PA test suit for animation tests).
	std::string EquipArmorByName(const std::string& a_name)
	{
		const auto player = RE::PlayerCharacter::GetSingleton();
		const auto data = RE::TESDataHandler::GetSingleton();
		if (!player || !data) {
			return "no player/data handler";
		}
		static REL::Relocation<void*> formType{ RE::RTTI::TESForm };
		static REL::Relocation<void*> fullNameType{ RE::RTTI::TESFullName };
		for (const auto& ptr : data->formArrays[std::to_underlying(RE::FormType::kARMO)].formArray) {
			const auto form = ptr.get();
			const auto fullName = form ? static_cast<RE::TESFullName*>(RE::RTDynamicCast(form, 0, formType.get(), fullNameType.get(), false)) : nullptr;
			const auto name = fullName ? fullName->GetFullName() : nullptr;
			if (!name || a_name != name) {
				continue;
			}
			const auto object = static_cast<RE::TESBoundObject*>(form);
			player->AddObjectToContainer(object, nullptr, 1, nullptr, RE::ITEM_TRANSFER_REASON::kNone);
			const bool ok = RE::ActorEquipManager::GetSingleton()->EquipObject(player, RE::BGSObjectInstance(form, nullptr), nullptr, false, true, false, true, false);
			return std::format("equipped {:08X} '{}': {}", form->GetFormID(), name, ok);
		}
		// fallback: editor ID (option value may also be an editor ID), plus a diagnostic of what the search saw
		if (const auto byEditorID = RE::TESForm::LookupByEditorID(a_name)) {
			const auto object = static_cast<RE::TESBoundObject*>(byEditorID);
			player->AddObjectToContainer(object, nullptr, 1, nullptr, RE::ITEM_TRANSFER_REASON::kNone);
			const bool ok = RE::ActorEquipManager::GetSingleton()->EquipObject(player, RE::BGSObjectInstance(byEditorID, nullptr), nullptr, false, true, false, true, false);
			return std::format("equipped {:08X} by editor ID '{}': {}", byEditorID->GetFormID(), a_name, ok);
		}
		const auto& forms = data->formArrays[std::to_underlying(RE::FormType::kARMO)].formArray;
		std::string sample;
		for (std::uint32_t i = 0; i < forms.size() && i < 4; ++i) {
			const auto form = forms[i].get();
			const auto fullName = form ? static_cast<RE::TESFullName*>(RE::RTDynamicCast(form, 0, formType.get(), fullNameType.get(), false)) : nullptr;
			sample += std::format(" [{:08X} type {} name '{}']", form ? form->GetFormID() : 0, form ? std::to_underlying(form->GetFormType()) : 0,
				fullName && fullName->GetFullName() ? fullName->GetFullName() : "?");
		}
		return std::format("armor '{}' not found ({} forms in the ARMO array:{})", a_name, forms.size(), sample);
	}

	// --- trackbones diagnostics: every animation graph event the player receives + every graph variable ---
	// (PA animation work 2026-10-27: compare vanilla vs our clips while moving with a weapon drawn.)
	// Events: hook slot 1 (ProcessEvent) of the player's BSTEventSink<BSAnimationGraphEvent> vtable. The event layout
	// isn't in CommonLibSF, so each 8-byte slot of the event is probed for a pool string (BSFixedString) and printed.
	std::mutex g_graphEventLock;
	std::vector<std::string> g_graphEvents;
	std::atomic_bool g_graphEventCapture = false;
	Clock::time_point g_graphEventStart;
	using GraphEventFn = std::uint32_t(void*, const void*, void*);
	GraphEventFn* g_originalGraphEvent = nullptr;

	bool ReadPointer(std::uintptr_t a_address, std::uintptr_t& a_out)
	{
		__try {
			a_out = *reinterpret_cast<const std::uintptr_t*>(a_address);
			return true;
		} __except (1) {
			return false;
		}
	}

	// BSStringPool::Entry: flags at +14 (2 = external, real entry at +8), text right after the 0x18-byte header
	bool ReadPoolString(std::uintptr_t a_entry, char* a_out, std::size_t a_size)
	{
		__try {
			auto entry = a_entry;
			for (int i = 0; i < 4 && entry && (*reinterpret_cast<const std::uint8_t*>(entry + 0x14) & 2); ++i) {
				entry = *reinterpret_cast<const std::uintptr_t*>(entry + 8);
			}
			if (!entry) {
				return false;
			}
			const auto text = reinterpret_cast<const char*>(entry + 0x18);
			std::size_t n = 0;
			for (; n + 1 < a_size && text[n]; ++n) {
				if (text[n] < 0x20 || text[n] > 0x7E) {
					return false;
				}
				a_out[n] = text[n];
			}
			a_out[n] = 0;
			return n > 0 && text[n] == 0;
		} __except (1) {
			return false;
		}
	}

	std::uint32_t GraphEventHook(void* a_sink, const void* a_event, void* a_source)
	{
		if (g_graphEventCapture && a_event) {
			std::string desc;
			for (std::uintptr_t offset = 0; offset <= 0x20; offset += 8) {
				std::uintptr_t value = 0;
				char text[96];
				if (ReadPointer(reinterpret_cast<std::uintptr_t>(a_event) + offset, value) && value > 0x10000 && ReadPoolString(value, text, sizeof(text))) {
					desc += std::format(" +{:X}='{}'", offset, text);
				}
			}
			const auto ms = std::chrono::duration<double, std::milli>(Clock::now() - g_graphEventStart).count();
			std::scoped_lock lock(g_graphEventLock);
			g_graphEvents.push_back(std::format("EVENT {:.1f} sink {:p}{}", ms, a_sink, desc));
		}
		return g_originalGraphEvent(a_sink, a_event, a_source);
	}

	// game thread, player loaded
	std::string InstallGraphEventHook()
	{
		if (g_originalGraphEvent) {
			return "graph event hook already installed";
		}
		const auto player = RE::PlayerCharacter::GetSingleton();
		if (!player) {
			return "graph event hook: no player";
		}
		const auto sink = static_cast<RE::BSTEventSink<RE::BSAnimationGraphEvent>*>(player);
		const auto vtable = *reinterpret_cast<std::uintptr_t**>(sink);
		g_originalGraphEvent = reinterpret_cast<GraphEventFn*>(vtable[1]);
		const auto hook = reinterpret_cast<std::uintptr_t>(&GraphEventHook);
		const bool ok = REL::WriteSafe(&vtable[1], &hook, sizeof(hook));
		return std::format("graph event hook on vtable {:p} slot 1: {}", static_cast<void*>(vtable), ok);
	}

	std::vector<std::string> DrainGraphEvents()
	{
		std::scoped_lock lock(g_graphEventLock);
		return std::exchange(g_graphEvents, {});
	}

	// Graph variable names from autotest\graphvars.txt (made by anim_native\agxvars.py from the game's .agx graphs).
	// Each is read as float, else int, else bool; only names the player's graph knows are kept after the first read.
	// Returns the changed ones as "name=value ..." (all of them on the first call).
	std::string SampleGraphVars(std::map<std::string, std::string>& a_last)
	{
		static std::vector<std::string> names;
		static bool loaded = false;
		if (!loaded) {
			loaded = true;
			std::ifstream in(kAutotestDir / "graphvars.txt");
			for (std::string line; std::getline(in, line);) {
				if (!line.empty()) {
					names.push_back(line);
				}
			}
		}
		const auto player = RE::PlayerCharacter::GetSingleton();
		if (!player) {
			return {};
		}
		std::string changed;
		for (const auto& name : names) {
			const RE::BSFixedString var(name.c_str());
			float f = 0.0f;
			std::int32_t i = 0;
			bool b = false;
			std::string value;
			if (player->GetGraphVariableImplFloat(var, f)) {
				value = std::format("{:.3f}", f);
			} else if (player->GetGraphVariableImplInt(var, i)) {
				value = std::format("i{}", i);
			} else if (player->GetGraphVariableImplBool(var, b)) {
				value = b ? "T" : "F";
			} else {
				continue;
			}
			auto& last = a_last[name];
			if (last != value) {
				last = value;
				changed += std::format(" {}={}", name, value);
			}
		}
		return changed;
	}

	// Animation clip loads through the animation resource DB BShkbHkxDB (RE 2026-10-27): 22B4150(entry, ?, args, ?)
	// creates the clip object for args+0x10 (pooled path) and stores it at entry+0x20 (null = failed). Called from
	// 22B433B and 22B40A1. Every load of a path containing "griprifle" is appended to autotest\hkx.txt.
	using HkxCreate_t = void(void*, void*, void*, void*);
	std::uintptr_t g_originalHkxCreate[2]{};
	std::mutex g_hkxLock;
	const auto g_hkxStart = Clock::now();

	void LogHkxCreate(void* a_entry, void* a_args)
	{
		std::uintptr_t pathEntry = 0, object = 0;
		char path[300]{};
		if (!a_args || !ReadPointer(reinterpret_cast<std::uintptr_t>(a_args) + 0x10, pathEntry) || !pathEntry ||
			!ReadPoolString(pathEntry, path, sizeof(path))) {
			return;
		}
		std::string_view view(path);
		if (view.find("griprifle") == std::string_view::npos && view.find("GripRifle") == std::string_view::npos) {
			return;
		}
		ReadPointer(reinterpret_cast<std::uintptr_t>(a_entry) + 0x20, object);
		const auto ms = std::chrono::duration<double, std::milli>(Clock::now() - g_hkxStart).count();
		std::scoped_lock lock(g_hkxLock);
		std::ofstream(kAutotestDir / "hkx.txt", std::ios::app) << std::format("HKX {:.0f} {} {}\n", ms, object ? "ok  " : "FAIL", path);
	}

	template <int I>
	void HkxCreateHook(void* a_entry, void* a_2, void* a_args, void* a_4)
	{
		reinterpret_cast<HkxCreate_t*>(g_originalHkxCreate[I])(a_entry, a_2, a_args, a_4);
		LogHkxCreate(a_entry, a_args);
	}

	void InstallHkxHooks()
	{
		g_originalHkxCreate[0] = REL::GetTrampoline().write_call<5>(REL::Offset(0x22B433B).address(), &HkxCreateHook<0>);
		g_originalHkxCreate[1] = REL::GetTrampoline().write_call<5>(REL::Offset(0x22B40A1).address(), &HkxCreateHook<1>);
		REX::INFO("HKX load logging installed");
	}

	// Movement mode of the player (RE 2026-10-27 from the ToggleMotionDriven console handler C6EDE0):
	// actor+0x240 = movement controller (refcounted), controller+0x48 = component, 688B60(component, 5F9D868) =
	// IMovementMotionDrivenControl, vfunc[1] = IsMotionDriven. MovementControllerNPC::SetMotionDriven 2738EF0 /
	// SetAnimationDriven 2738F80 take the controller. Returns 1 motion-driven, 0 animation-driven, -1 unknown.
	void* GetPlayerMovementController()
	{
		const auto player = RE::PlayerCharacter::GetSingleton();
		std::uintptr_t ctrl = 0;
		return player && ReadPointer(reinterpret_cast<std::uintptr_t>(player) + 0x240, ctrl) ? reinterpret_cast<void*>(ctrl) : nullptr;
	}

	int GetPlayerMotionDriven()
	{
		const auto ctrl = GetPlayerMovementController();
		std::uintptr_t component = 0;
		if (!ctrl || !ReadPointer(reinterpret_cast<std::uintptr_t>(ctrl) + 0x48, component) || !component) {
			return -1;
		}
		using query_t = void*(void*, void*);
		static REL::Relocation<query_t*> query{ REL::Offset(0x688B60) };
		static REL::Relocation<void*> interfaceId{ REL::Offset(0x5F9D868) };
		const auto control = query(reinterpret_cast<void*>(component), interfaceId.get());
		if (!control) {
			return -1;
		}
		using isMotion_t = bool(void*);
		const auto vtable = *reinterpret_cast<isMotion_t***>(control);
		return vtable[1](control) ? 1 : 0;
	}

	std::string SetPlayerMovementMode(const std::string& a_mode)
	{
		const auto ctrl = GetPlayerMovementController();
		if (!ctrl) {
			return "motion: no movement controller";
		}
		using set_t = void(void*);
		static REL::Relocation<set_t*> setMotion{ REL::Offset(0x2738EF0) };
		static REL::Relocation<set_t*> setAnimation{ REL::Offset(0x2738F80) };
		(a_mode == "motion" ? setMotion : setAnimation)(ctrl);
		return std::format("motion: set {} -> md={}", a_mode, GetPlayerMotionDriven());
	}

	// "trackbones=<seconds>": log the player's rendered foot/hip node positions every 33 ms (animation tests: real
	// in-game cadence and stride of the PA locomotion clips). One line per sample: t, player xyz, L_Foot, R_Foot, C_Hips.
	std::string SampleBones()
	{
		const auto player = RE::PlayerCharacter::GetSingleton();
		if (!player) {
			return "no player";
		}
		RE::NiAVObject* root = nullptr;
		{
			auto data = player->loadedData.LockRead();
			root = *data ? (*data)->data3D.get() : nullptr;
		}
		if (!root) {
			return "no 3D";
		}
		const auto p = player->GetPosition();
		// (TESObjectREFR::GetScale has no Address Library ID for 1.16.244 -> error box + plugin stop; don't use it)
		// the two nodes the game's SetScale (B38130) writes for the player: player[0x1BD] and B3C1C0(player)
		std::string scaleNodes;
		{
			std::uintptr_t node1 = 0;
			ReadPointer(reinterpret_cast<std::uintptr_t>(player) + 0x1BD * 8, node1);
			using get3rd_t = void**(void*, void**);
			static REL::Relocation<get3rd_t*> get3rd{ REL::Offset(0xB3C1C0) };
			void* holder = nullptr;
			const auto node2 = *get3rd(player, &holder);
			for (const auto [name, node] : { std::pair{ "n1BD", reinterpret_cast<RE::NiAVObject*>(node1) }, std::pair{ "n3rd", static_cast<RE::NiAVObject*>(node2) } }) {
				scaleNodes += node ? std::format(" {} {:p} {:.3f}/{:.3f}", name, static_cast<void*>(node), node->local.scale, node->world.scale) : std::format(" {} none", name);
			}
		}
		std::string line = std::format("pos {:.3f} {:.3f} {:.3f} | scale root {:p} {:.3f} local {:.3f}{} md={}", p.x, p.y, p.z, static_cast<void*>(root),
			root->world.scale, root->local.scale, scaleNodes, GetPlayerMotionDriven());
		for (const auto name : { "L_Foot", "R_Foot", "C_Hips", "L_Thigh", "L_Calf", "R_Thigh", "R_Calf", "C_Head" }) {
			const auto node = root->GetObjectByName(RE::BSFixedString(name));
			if (!node) {
				line += std::format(" | {} missing", name);
				continue;
			}
			const auto& t = node->world.translate;
			line += std::format(" | {} {:.3f} {:.3f} {:.3f}", name, t.x, t.y, t.z);
		}
		// graph variables the locomotion graphs read (biped_relaxedlocomotion / biped_idlelocomotion .agx)
		line += " | vars";
		for (const auto name : { "Speed", "Direction", "DirectionSmoothed", "CurrentSpeed", "LookHeading", "CameraYawSpeed", "PlaybackSpeedMult" }) {
			float value = 0.0f;
			const bool ok = player->GetGraphVariableImplFloat(RE::BSFixedString(name), value);
			line += ok ? std::format(" {}={:.3f}", name, value) : std::format(" {}=?", name);
		}
		return line;
	}

	// Dense sampling: a helper thread queues the next game-thread sample 2 ms after the previous one ran (a task that
	// re-queued itself ran again in the same pass and froze the game). Several samples can land in one frame;
	// the analysis keeps the first sample of each new pose. The game-thread time of each sample is logged.
	void StartBoneTracking(int a_seconds, std::filesystem::path a_file = {})
	{
		std::thread([a_seconds, a_file] {
			const auto start = Clock::now();
			std::vector<std::string> lines;
			std::ofstream out;
			if (!a_file.empty()) {
				out.open(a_file);    // written as it goes (a play session may end any time); same pose = same frame, skipped
			}
			std::string lastSample;
			std::size_t written = 0;
			std::map<std::string, std::string> lastVars;
			const auto hookResult = OnGameThread<std::string>(InstallGraphEventHook, std::chrono::seconds(5)).value_or("graph event hook: game thread unresponsive");
			if (out.is_open()) {
				REX::INFO("{}", hookResult);
			} else {
				Report(hookResult);
			}
			g_graphEventStart = start;
			g_graphEventCapture = true;
			const auto emit = [&](const std::string& a_line) {
				if (out.is_open()) {
					out << a_line << '\n';
				} else {
					lines.push_back(a_line);
				}
			};
			while (Clock::now() - start < std::chrono::seconds(a_seconds)) {
				auto sample = OnGameThread<std::tuple<double, std::string, std::string>>([start, &lastVars] {
					const auto us = std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start).count();
					return std::make_tuple(us / 1000.0, SampleBones(), SampleGraphVars(lastVars));
				}, std::chrono::seconds(1));
				if (sample) {
					const auto& [ms, bones, vars] = *sample;
					if (!out.is_open() || bones != lastSample) {
						emit(std::format("BONES {:.1f} {}", ms, bones));
						lastSample = bones;
					}
					if (!vars.empty()) {
						emit(std::format("VARS {:.1f}{}", ms, vars));
					}
				}
				for (const auto& event : DrainGraphEvents()) {
					emit(event);
				}
				if (out.is_open() && ++written % 200 == 0) {
					out.flush();
				}
				std::this_thread::sleep_for(std::chrono::milliseconds(2));
			}
			g_graphEventCapture = false;
			for (const auto& line : lines) {
				Report(line);
			}
			if (out.is_open()) {
				REX::INFO("Recording finished: {} ({} frames)", a_file.string(), written);
			}
		}).detach();
	}

	// Recording during normal play (not an autotest): while autotest\record.ini exists ("seconds=<n>", default 180),
	// the first loaded game of each launch records bones + graph variables for that long into autotest\record_<HHMMSS>.txt.
	void StartPlayRecording()
	{
		const auto request = kAutotestDir / "record.ini";
		std::error_code ec;
		if (!std::filesystem::exists(request, ec)) {
			return;
		}
		int seconds = 180;
		std::ifstream in(request);
		for (std::string line; std::getline(in, line);) {
			if (line.starts_with("seconds=")) {
				seconds = std::stoi(line.substr(8));
			}
		}
		std::thread([seconds] {
			while (!OnGameThread<bool>(IsGameplayReady, std::chrono::seconds(5)).value_or(false)) {
				std::this_thread::sleep_for(std::chrono::seconds(1));
			}
			const auto now = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
			std::tm local{};
			localtime_s(&local, &now);
			char name[32];
			std::strftime(name, sizeof(name), "record_%H%M%S.txt", &local);
			REX::INFO("Recording {} s of play into {}", seconds, name);
			StartBoneTracking(seconds, kAutotestDir / name);
		}).detach();
	}

	// Player render scale (RE 2026-10-27, hardware watchpoint): PlayerCharacter vfunc 407 (1A2BDB0) rebuilds the
	// player's 3D root local transform every frame and hard-codes the scale: at 1A2C965
	// "41 C7 47 7C 00 00 80 3F" = mov dword ptr [r15+7Ch], 1.0f. Patching that constant scales only how the player is
	// drawn (no speed/collision change). Bytes are verified before writing.
	std::string SetPlayerRenderScale(float a_scale)
	{
		const auto instruction = REL::Offset(0x1A2C965).address();
		constexpr std::uint8_t expected[4]{ 0x41, 0xC7, 0x47, 0x7C };
		if (std::memcmp(reinterpret_cast<const void*>(instruction), expected, 4) != 0) {
			return "renderscale: unexpected bytes at 1A2C965, not patched";
		}
		REL::WriteSafe(instruction + 4, &a_scale, sizeof(a_scale));
		return std::format("renderscale: player root scale constant = {:.3f}", a_scale);
	}

	// Normal play: follow the PA_PowerArmor global PA_RenderScale (set by PA_HeavyQuestScript: 1.15 while the X-01 is
	// worn, else 1.0) and patch the constant whenever it changes. Does nothing if the global doesn't exist.
	void StartRenderScaleSync()
	{
		std::thread([] {
			float applied = 1.0f;
			while (true) {
				std::this_thread::sleep_for(std::chrono::milliseconds(250));
				const auto wanted = OnGameThread<float>([] {
					static const auto global = RE::TESForm::LookupByEditorID<RE::TESGlobal>("PA_RenderScale");
					return global && global->value > 0.1f && global->value < 5.0f ? global->value : 1.0f;
				}, std::chrono::seconds(2)).value_or(applied);
				if (wanted != applied) {
					REX::INFO("{}", SetPlayerRenderScale(wanted));
					applied = wanted;
				}
			}
		}).detach();
	}

	// Autotest: while a run is active, autotest\reload.flag (content = a save file name, e.g. TRVTest_Frost) makes the
	// game load exactly that save (animation cache test: does a load pick up swapped clip files?). Only a save whose
	// file name starts with the given text is loaded; nothing happens if there is no match.
	std::string QueueReloadOfSave(const std::string& a_name)
	{
		const auto manager = RE::BGSSaveLoadManager::GetSingleton();
		if (!manager || !manager->IsSaveGameListBuilt()) {
			return "reload: save list not built";
		}
		for (const auto entry : manager->saveGameList) {
			const auto file = entry ? entry->GetFileName() : nullptr;
			if (file && !_strnicmp(file, a_name.c_str(), a_name.size())) {
				manager->QueueLoadGame(entry);
				return std::format("reload: queued load of '{}'", file);
			}
		}
		return std::format("reload: no save starting with '{}'", a_name);
	}

	void StartReloadWatcher()
	{
		std::thread([] {
			const auto flag = kAutotestDir / "reload.flag";
			while (true) {
				std::this_thread::sleep_for(std::chrono::milliseconds(500));
				std::error_code ec;
				if (!std::filesystem::exists(flag, ec)) {
					continue;
				}
				std::string name;
				std::getline(std::ifstream(flag), name);
				std::filesystem::remove(flag, ec);
				Report(OnGameThread<std::string>([name] { return QueueReloadOfSave(name); }, std::chrono::seconds(5)).value_or("reload: game thread unresponsive"));
			}
		}).detach();
		// autotest\watchscale.flag (milliseconds): hardware write watch on the player's 3D root scale (watch.cpp)
		std::thread([] {
			const auto flag = kAutotestDir / "watchscale.flag";
			while (true) {
				std::this_thread::sleep_for(std::chrono::milliseconds(200));
				std::error_code ec;
				if (!std::filesystem::exists(flag, ec)) {
					continue;
				}
				std::string value;
				std::getline(std::ifstream(flag), value);
				std::filesystem::remove(flag, ec);
				const auto address = OnGameThread<std::uintptr_t>([] {
					const auto player = RE::PlayerCharacter::GetSingleton();
					if (!player) {
						return std::uintptr_t{ 0 };
					}
					auto data = player->loadedData.LockRead();
					const auto root = *data ? (*data)->data3D.get() : nullptr;
					return root ? reinterpret_cast<std::uintptr_t>(&root->local.scale) : std::uintptr_t{ 0 };
				}, std::chrono::seconds(5)).value_or(0);
				Report(address ? WatchWrites(address, std::stoi(value)) : "watch: no player root");
			}
		}).detach();
		// autotest/renderscale.flag (a number): patch the player's per-frame root scale constant
		std::thread([] {
			const auto flag = kAutotestDir / "renderscale.flag";
			while (true) {
				std::this_thread::sleep_for(std::chrono::milliseconds(200));
				std::error_code ec;
				if (!std::filesystem::exists(flag, ec)) {
					continue;
				}
				std::string value;
				std::getline(std::ifstream(flag), value);
				std::filesystem::remove(flag, ec);
				Report(SetPlayerRenderScale(std::stof(value)));
			}
		}).detach();
		// autotest\setscale.flag (a number): call the game's SetScale (B38130) on the player now
		std::thread([] {
			const auto flag = kAutotestDir / "setscale.flag";
			while (true) {
				std::this_thread::sleep_for(std::chrono::milliseconds(200));
				std::error_code ec;
				if (!std::filesystem::exists(flag, ec)) {
					continue;
				}
				std::string value;
				std::getline(std::ifstream(flag), value);
				std::filesystem::remove(flag, ec);
				Report(OnGameThread<std::string>([value] {
					using setScale_t = void(void*, float);
					static REL::Relocation<setScale_t*> setScale{ REL::Offset(0xB38130) };
					setScale(RE::PlayerCharacter::GetSingleton(), std::stof(value));
					return std::format("setscale flag: {} applied", value);
				}, std::chrono::seconds(5)).value_or("setscale: game thread unresponsive"));
			}
		}).detach();
		// autotest\motion.flag ("motion" or "anim"): switch the player's movement mode
		std::thread([] {
			const auto flag = kAutotestDir / "motion.flag";
			while (true) {
				std::this_thread::sleep_for(std::chrono::milliseconds(200));
				std::error_code ec;
				if (!std::filesystem::exists(flag, ec)) {
					continue;
				}
				std::string mode;
				std::getline(std::ifstream(flag), mode);
				std::filesystem::remove(flag, ec);
				Report(OnGameThread<std::string>([mode] { return SetPlayerMovementMode(mode); }, std::chrono::seconds(5)).value_or("motion: game thread unresponsive"));
			}
		}).detach();
	}

	// Size experiment (2026-10-27): keep the player's 3D root node at a given local scale (the game's own SetScale on the
	// player only changes movement speed). Set from the game thread every few ms for <seconds>.
	void StartRootScale(float a_scale, int a_seconds)
	{
		std::thread([a_scale, a_seconds] {
			const auto start = Clock::now();
			while (Clock::now() - start < std::chrono::seconds(a_seconds)) {
				OnGameThread<bool>([a_scale] {
					const auto player = RE::PlayerCharacter::GetSingleton();
					if (!player) {
						return false;
					}
					auto data = player->loadedData.LockRead();
					if (const auto root = *data ? (*data)->data3D.get() : nullptr) {
						root->local.scale = a_scale;
					}
					return true;
				}, std::chrono::seconds(1));
				std::this_thread::sleep_for(std::chrono::milliseconds(3));
			}
		}).detach();
	}

	// Size experiment 2 (RE 2026-10-27, CD66E0 = base scale): actor base scale = race height * character height, the
	// character height coming from the appearance block 533EC0(ref+0xC8) floats +0x12C (min) / +0x130 (max) when it
	// exists (the player's chargen data), else NPC base +0x35C/+0x360. B380B0(ref) = ref scale (u16 ref+0xD0 * 0.01) * base.
	std::string ScalePlayerHeight(float a_factor)
	{
		const auto player = RE::PlayerCharacter::GetSingleton();
		if (!player) {
			return "height: no player";
		}
		using getAppearance_t = void(void*, void**);
		static REL::Relocation<getAppearance_t*> getAppearance{ REL::Offset(0x533EC0) };
		using getScale_t = float(void*);
		static REL::Relocation<getScale_t*> getScale{ REL::Offset(0xB380B0) };
		std::uintptr_t source = 0;
		ReadPointer(reinterpret_cast<std::uintptr_t>(player) + 0xC8, source);
		void* appearance = nullptr;
		if (source) {
			getAppearance(reinterpret_cast<void*>(source), &appearance);
		}
		const float before = getScale(player);
		std::uintptr_t base = 0;
		ReadPointer(reinterpret_cast<std::uintptr_t>(player) + 0x98, base);
		// no appearance block: the base NPC record's height min/max (+0x35C/+0x360) are used
		auto heights = appearance ? reinterpret_cast<float*>(reinterpret_cast<std::uintptr_t>(appearance) + 0x12C)
		                          : (base ? reinterpret_cast<float*>(base + 0x35C) : nullptr);
		if (!heights) {
			return std::format("height: no appearance block and no base form (scale {:.3f})", before);
		}
		const float h0 = heights[0], h1 = heights[1];
		heights[0] = h0 * a_factor;
		heights[1] = h1 * a_factor;
		return std::format("height: {} {:.3f}/{:.3f} -> {:.3f}/{:.3f}, GetScale {:.3f} -> {:.3f}", appearance ? "appearance" : "base NPC",
			h0, h1, heights[0], heights[1], before, getScale(player));
	}

	void RunAutotestScenario(const AutotestConfig& a_config)
	{
		StartReloadWatcher();
		if (const auto it = a_config.options.find("heightscale"); it != a_config.options.end()) {
			Report(ScalePlayerHeight(std::stof(it->second)));
		}
		if (const auto it = a_config.options.find("setscale"); it != a_config.options.end()) {
			// the game's own TESObjectREFR::SetScale (B38130): ref scale + scale of the player's 1st/3rd person roots
			using setScale_t = void(void*, float);
			static REL::Relocation<setScale_t*> setScale{ REL::Offset(0xB38130) };
			setScale(RE::PlayerCharacter::GetSingleton(), std::stof(it->second));
			Report(std::format("setscale {} called", it->second));
		}
		if (const auto it = a_config.options.find("rootscale"); it != a_config.options.end()) {
			StartRootScale(std::stof(it->second), a_config.durationSeconds);
			Report(std::format("rootscale {} for {} s", it->second, a_config.durationSeconds));
		}
		if (const auto it = a_config.options.find("trackbones"); it != a_config.options.end()) {
			// trackfile=1: write to autotest\track.txt as it goes (survives a save reload / early exit)
			const bool toFile = a_config.options.contains("trackfile");
			StartBoneTracking(std::stoi(it->second), toFile ? kAutotestDir / "track.txt" : std::filesystem::path{});
		}
		g_autotestScenarioStarted = true;
		if (const auto it = a_config.options.find("equipname"); it != a_config.options.end()) {
			Report(EquipArmorByName(it->second));
		}
		Report(std::format("scenario {} | {}", a_config.scenario, DescribePlayerShip()));
		Report(DescribeRecentDestinations());
		Report(DescribePlayerPosition());
		// "global.<EditorID>=<value>" options set game globals (e.g. another mod's debug switches).
		for (const auto& [key, value] : a_config.options) {
			if (key.starts_with("global.")) {
				const auto global = RE::TESForm::LookupByEditorID<RE::TESGlobal>(key.substr(7));
				if (global) {
					global->value = std::stof(value);
				}
				Report(std::format("set {} = {} ({})", key.substr(7), value, global ? "ok" : "NOT FOUND"));
			}
		}
		if (a_config.scenario == "jump") {
			// The test course is given before the save loads, so a panel request resumed from the save
			// already starts the jump through the real panel path; only start it here if that didn't happen.
			if (g_panelJumpShip) {
				Report("jump already started by the panel script");
			} else {
				Report(std::format("StartGravJump -> {}", StartGravJump()));
			}
		} else if (a_config.scenario == "known") {
			// RE check: the grav jump check's per-system test 2334A80(systemID) (galaxy knowledge manager).
			using func_t = bool(std::uint32_t);
			static REL::Relocation<func_t*> systemCheck{ REL::Offset(0x2334A80) };
			for (const auto& leg : a_config.legs) {
				Report(std::format("system {:08X} {}: 2334A80 -> {}", leg.system, DestinationName(leg.system), systemCheck(leg.system)));
			}
		} else if (a_config.scenario == "hud") {
			// RE: dump the ship HUD's display tree every 3 s (autotest\hud_dump_<n>.txt) to find the prompts and their positions.
			std::thread([seconds = a_config.durationSeconds] {
				for (int n = 0; n * 3 < seconds; ++n) {
					const auto text = OnGameThread<std::string>([] { return HudUi::DumpTree(9, 2500); }, std::chrono::seconds(5)).value_or("game thread unresponsive\n");
					std::ofstream(kAutotestDir / std::format("hud_dump_{}.txt", n), std::ios::trunc) << text;
					std::this_thread::sleep_for(std::chrono::seconds(3));
				}
			}).detach();
			Report("hud scenario: dumping the HUD tree every 3 s");
		} else if (a_config.scenario == "probe") {
			for (int i = 0; i < 2; ++i) {   // the second pass shows whether creating the objects changed anything
				std::istringstream lines(HudUi::ProbeButtonClass());
				for (std::string line; std::getline(lines, line);) {
					Report(std::format("probe: {}", line));
				}
			}
		} else if (a_config.scenario == "quest") {
			// RE check of the mission-target route: what the HUD prompts say, the quest's first target, the route the game's builder gives.
			const auto bar = HudUi::ReadPromptBar();
			Report(std::format("prompt bar: found {} at ({:.0f}, {:.0f}) {:.0f}x{:.0f}, {} visible button(s) [{}], mission prompt {}", bar.found, bar.x, bar.y,
				bar.width, bar.height, bar.visibleButtons, bar.labels, bar.missionShown));
			const auto destination = GetActiveQuestDestination();
			Report(std::format("active quest destination {:08X} ({})", destination, destination ? DestinationName(destination) : "none"));
			if (destination) {
				int  result = -1;
				auto legs = PlotRouteTo(destination, result);
				Report(std::format("route builder result {} with {} leg(s)", result, legs.size()));
				for (const auto& leg : legs) {
					Report(std::format("  leg system {:08X} ({}) -> {:08X} ({})", leg.system, DestinationName(leg.system), leg.destination, DestinationName(leg.destination)));
				}
				if (const auto ship = GetHelmShip(false, nullptr); ship && !legs.empty()) {
					Route route{ static_cast<std::uint32_t>(legs.size()), static_cast<std::uint32_t>(legs.size()), legs.data() };
					JumpCheckInfo info{};
					static REL::Relocation<int(RE::TESObjectREFR*, Route*, JumpCheckInfo*, std::int32_t, bool, bool)> check{ REL::Offset(kCheckGravJump) };
					Report(std::format("CheckGravJump -> {} (fuel needed {:.1f}, distance {:.2f})", check(ship, &route, &info, 0, false, false), info.fuelNeeded, info.distance));
				}
			}
		} else if (a_config.scenario == "openmap") {
			// Opens the galaxy star map with the game's own menu message (no mouse, no keys), waits, takes the star map snapshot and closes it again.
			Report("openmap: asking for the star map");
			RE::UIMessageQueue::GetSingleton()->AddMessage(RE::BSFixedString(kStarMapMenu), RE::UI_MESSAGE_TYPE::kShow);
			std::thread([] {
				for (int i = 1; i <= 12; ++i) {
					std::this_thread::sleep_for(std::chrono::seconds(1));
					const auto open = OnGameThread<bool>([] { return GetStarMap() != nullptr; }, std::chrono::seconds(5)).value_or(false);
					Report(std::format("openmap: after {} s the star map is {}", i, open ? "open" : "not open"));
					if (open && i >= 8) {
						break;
					}
				}
				SurveyStarMapModels();
				Report("openmap: snapshot taken");
				OnGameThread<bool>([] {
					RE::UIMessageQueue::GetSingleton()->AddMessage(RE::BSFixedString(kStarMapMenu), RE::UI_MESSAGE_TYPE::kHide);
					return true;
				});
				std::this_thread::sleep_for(std::chrono::seconds(4));
				const auto open = OnGameThread<bool>([] { return GetStarMap() != nullptr; }, std::chrono::seconds(5)).value_or(false);
				Report(std::format("openmap: after closing, the star map is {}", open ? "STILL OPEN" : "closed"));
			}).detach();
		} else if (a_config.scenario == "galaxymap") {
			// Can we draw our own map? Every star's position (from the game's own system-offset function, relative to SOL) and how many planets / moons it has.
			std::thread([] {
				std::this_thread::sleep_for(std::chrono::seconds(5));
				const auto lines = OnGameThread<std::vector<std::string>>([] {
					std::vector<std::string> out;
					std::vector<std::uint32_t> stars;
					std::uint32_t sol = 0;
					for (const auto& entry : g_names) {
						const auto form = RE::TESForm::LookupByID(entry.first);
						if (form && form->GetFormType() == RE::FormType::kSTDT) {
							stars.push_back(entry.first);
							if (entry.second == "Sol" || entry.second == "SOL") {
								sol = entry.first;
							}
						}
					}
					out.push_back(std::format("stars {} sol {:08X}", stars.size(), sol));
					const auto& planets = GetPlanetOfSystem();
					int         withPosition = 0;
					float       lo[3] = { 1e9f, 1e9f, 1e9f }, hi[3] = { -1e9f, -1e9f, -1e9f };
					std::string csv = "id,name,x,y,z,planets\n";
					for (const auto id : stars) {
						float offset[3]{};
						const bool ok = sol && CallSystemOffset(sol, id, offset);
						const auto it = planets.find(id);
						const auto count = it == planets.end() ? 0 : it->second.size();
						if (ok) {
							++withPosition;
							for (int i = 0; i < 3; ++i) {
								lo[i] = std::min(lo[i], offset[i]);
								hi[i] = std::max(hi[i], offset[i]);
							}
						}
						csv += std::format("{:08X},{},{:.3f},{:.3f},{:.3f},{}\n", id, DestinationName(id), offset[0], offset[1], offset[2], count);
						if (out.size() < 14) {
							out.push_back(std::format("{} ({:08X}): {} x {:.2f} y {:.2f} z {:.2f} pc, {} planets/moons", DestinationName(id), id, ok ? "at" : "NO POSITION", offset[0], offset[1], offset[2], count));
						}
					}
					std::ofstream(kAutotestDir / "galaxy_systems.csv", std::ios::trunc) << csv;
					out.push_back(std::format("{} of {} stars have a position; box x {:.1f}..{:.1f} y {:.1f}..{:.1f} z {:.1f}..{:.1f} pc; planet table: {} systems", withPosition, stars.size(), lo[0], hi[0], lo[1], hi[1], lo[2], hi[2], planets.size()));
					return out;
				}, std::chrono::seconds(20)).value_or(std::vector<std::string>{ "game thread unresponsive" });
				for (const auto& line : lines) {
					Report("galaxymap: " + line);
				}
			}).detach();
		} else if (a_config.scenario == "questui") {
			// Visual check of the quest icons and window: the left list is forced open on the first system with quests (the screenshot is taken by the caller).
			std::thread([] {
				g_devForceLook = 1;
				std::this_thread::sleep_for(std::chrono::seconds(6));
				Report("questui: ready");
				std::this_thread::sleep_for(std::chrono::seconds(8));
				g_devForceLook = 0;
			}).detach();
		} else if (a_config.scenario == "playermap") {
			// RE: 156D420 walks a hash map at +0x910/+0x918 of the object in the global at RVA 5F43230 (is that the player?): entries of 0x18 bytes, an objective each.
			std::thread([] {
				std::this_thread::sleep_for(std::chrono::seconds(5));
				OnGameThread<bool>([] {
					const auto     base = REL::Offset(0).address();
					std::uintptr_t global = 0;
					SafeRead(base + 0x5F43230, global);
					const auto player = reinterpret_cast<std::uintptr_t>(RE::PlayerCharacter::GetSingleton());
					REX::INFO("Player map: global 5F43230 = {:X}, the player singleton = {:X} ({})", global, player, global == player ? "same" : "DIFFERENT");
					std::uint64_t entries = 0, count = 0;
					SafeRead(global + 0x910, entries);
					SafeRead(global + 0x918, count);
					REX::INFO("Player map: entries {:X}, {} slot(s)", entries, count);
					const auto quests = ReadQuestsDirect();
					int        shown = 0;
					for (const auto& q : quests) {  // the journal's objectives of each quest with their order numbers, to match them with the objective objects below
						std::string list;
						for (const auto& o : q.objectives) {
							list += std::format(" {}={}({});", o.order, o.text.substr(0, 40), o.order);
						}
						REX::INFO("Player map: journal quest {:08X} '{}' objectives:{}", q.formId, q.name, list);
					}
					for (std::uint64_t i = 0; i < count && i < 4096; ++i) {
						const auto    entry = static_cast<std::uintptr_t>(entries + i * 0x18);
						std::int32_t  tag = 0;
						std::uint64_t key = 0, value = 0;
						if (!SafeRead(entry + 0x10, tag) || tag == -1 || !SafeRead(entry, key) || !SafeRead(entry + 8, value)) {
							continue;
						}
						std::uint32_t flags = 0, lists = 0;
						SafeRead(static_cast<std::uintptr_t>(key) + 0x114, flags);
						SafeRead(static_cast<std::uintptr_t>(value), lists);
						std::string owners;
						for (const auto& q : quests) {
							const auto form = reinterpret_cast<std::uintptr_t>(RE::TESForm::LookupByID(q.formId));
							for (std::size_t off = 0; form && off < 0x200; off += 8) {
								std::uint64_t v = 0;
								if (SafeRead(static_cast<std::uintptr_t>(key) + off, v) && v == form) {
									owners += std::format(" quest {:08X} '{}' at +{:X};", q.formId, q.name, off);
								}
							}
						}
						REX::INFO("Player map: slot {} objective {:X} flags {:08X} (bit 11 = {}), {} target list(s);{}", i, key, flags, (flags >> 11) & 1, lists, owners);
						if (!owners.empty() && shown++ < 20) {
							DumpAround(static_cast<std::uintptr_t>(key), 0, 0x130, std::format("objective of slot {}", i).c_str());
						}
					}
					return true;
				});
			}).detach();
		} else if (a_config.scenario == "questtargets") {
			// Where does each started quest point? Runs the game's target walk for every quest (the tracked quest's containers are swapped out for each call).
			std::thread([] {
				std::this_thread::sleep_for(std::chrono::seconds(5));
				const auto lines = OnGameThread<std::vector<std::string>>([] {
					std::vector<std::string> result;
					const auto               quests = ReadQuestsDirect();
					const auto               state = [] { return std::format("active quest id {:08X}, tracked target: {}", [] { std::uint32_t v = 0; SafeRead(REL::Offset(0).address() + kActiveQuestId, v); return v; }(),
						GetActiveQuestDestination() ? DestinationName(GetActiveQuestDestination()) : std::string{ "none" }); };
					result.push_back("before: " + state());
					const auto began = Clock::now();
					for (const auto& q : quests) {
						if (!q.formId) {
							continue;
						}
						bool        tracked = false;
						const auto  targets = GetQuestTargets(q.formId, &tracked);
						std::string text;
						for (const auto& t : targets) {
							text += std::format(" [{} / {}]", DestinationName(t.system), t.place ? DestinationName(t.place) : std::string{ "-" });
						}
						result.push_back(std::format("{:08X} '{}' flags {}{}{}{}{}{}{}: {} target(s){}", q.formId, q.name, q.flags[0], q.flags[1], q.flags[2], q.flags[3], q.flags[4], q.flags[5], tracked ? " TRACKED" : "", targets.size(), text));
					}
					result.push_back(std::format("all quests took {} us", std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - began).count()));
					result.push_back("after: " + state());
					return result;
				}, std::chrono::seconds(20)).value_or(std::vector<std::string>{ "game thread unresponsive" });
				for (const auto& line : lines) {
					Report("questtargets: " + line);
				}
			}).detach();
		} else if (a_config.scenario == "questread") {
			// The quest journal's data read directly (no scan, no menu): how fast, how many quests, a check of the quest form ids.
			std::thread([] {
				std::this_thread::sleep_for(std::chrono::seconds(5));
				const auto began = Clock::now();
				const auto quests = OnGameThread<std::vector<QuestInfo>>([] { return ReadQuestsDirect(); }, std::chrono::seconds(10)).value_or(std::vector<QuestInfo>{});
				Report(std::format("questread: {} quest(s) in {} us (including the hand-over to the game thread)", quests.size(),
					std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - began).count()));
				for (const auto& q : quests) {
					const auto form = OnGameThread<std::string>([id = q.formId] {
						const auto f = RE::TESForm::LookupByID(id);
						return f ? std::format("form type {} '{}'", static_cast<int>(f->GetFormType()), DestinationName(id)) : std::string{ "no form" };
					}, std::chrono::seconds(5)).value_or("?");
					Report(std::format("questread: {:08X} '{}' category {} group {:X} flags {}{}{}{}{}{} {} objective(s) | {}", q.formId, q.name, q.category, q.group, q.flags[0], q.flags[1], q.flags[2],
						q.flags[3], q.flags[4], q.flags[5], q.objectives.size(), form));
				}
			}).detach();
		} else if (a_config.scenario == "questlist") {
			// RE: the quest list straight from the game's data model, journal closed (no menu is opened).
			std::thread([] {
				std::this_thread::sleep_for(std::chrono::seconds(5));
				Report(SurveyQuestList("closed"));
			}).detach();
		} else if (a_config.scenario == "questmodel") {
			// RE: is the quest list in memory while the journal is closed? Survey, open the journal from code (UIMessageQueue, no keys), survey again, close it.
			std::thread([] {
				std::this_thread::sleep_for(std::chrono::seconds(5));
				Report(SurveyQuestList("journal closed"));
				OnGameThread<bool>([] {
					RE::UIMessageQueue::GetSingleton()->AddMessage(RE::BSFixedString(kMissionMenu), RE::UI_MESSAGE_TYPE::kShow);
					return true;
				});
				std::this_thread::sleep_for(std::chrono::seconds(8));
				const auto open = OnGameThread<bool>([] {
					const auto ui = RE::UI::GetSingleton();
					return ui && ui->GetMenu(kMissionMenu) != nullptr;
				}, std::chrono::seconds(5)).value_or(false);
				Report(std::format("questmodel: after 8 s the journal is {}", open ? "open" : "NOT open"));
				Report(SurveyQuestList("journal open"));
				OnGameThread<bool>([] {
					RE::UIMessageQueue::GetSingleton()->AddMessage(RE::BSFixedString(kMissionMenu), RE::UI_MESSAGE_TYPE::kHide);
					return true;
				});
				std::this_thread::sleep_for(std::chrono::seconds(6));
				Report(SurveyQuestList("journal closed again"));
			}).detach();
		} else if (a_config.scenario == "locations") {
			// The places named like the markers: their records' three handle fields (+0xD8, +0xDC, +0xE8), read without any travel.
			const auto handler = RE::TESDataHandler::GetSingleton();
			const auto& all = handler->formArrays[std::to_underlying(RE::FormType::kLCTN)].formArray;
			Report(std::format("locations: the data handler lists {} location record(s)", all.size()));
			int shown = 0;
			for (const auto& entry : all) {
				if (!entry) {
					continue;
				}
				const auto location = static_cast<RE::BGSLocation*>(entry.get());
				const char* name = location->GetFullName();
				if (!name || !*name) {
					continue;
				}
				const std::string text = name;
				if (text.find("Lodge") == std::string::npos && text.find("New Atlantis") == std::string::npos && text.find("MAST") == std::string::npos && text.find("Jemison") == std::string::npos) {
					continue;
				}
				std::uint32_t h[3]{};
				SafeRead(reinterpret_cast<std::uintptr_t>(location) + 0xD8, h[0]);
				SafeRead(reinterpret_cast<std::uintptr_t>(location) + 0xDC, h[1]);
				SafeRead(reinterpret_cast<std::uintptr_t>(location) + 0xE8, h[2]);
				Report(std::format("locations: {:08X} '{}' editor id '{}' handles {:08X} {:08X} {:08X}", location->GetFormID(), text, location->GetFormEditorID() ? location->GetFormEditorID() : "", h[0], h[1], h[2]));
				if (++shown >= 40) {
					break;
				}
			}
			Report(std::format("locations: {} matching record(s) shown", shown));
		} else if (a_config.scenario == "findpath") {
			// How do we get from the star map menu object to the marker elements without scanning the whole process? A breadth-first walk over the pointers
			// (each object's first 0x400 bytes), looking for an object that starts with the BodyPOIDef element vtable; the pointer path to it is logged.
			Report("findpath: asking for the star map");
			RE::UIMessageQueue::GetSingleton()->AddMessage(RE::BSFixedString(kStarMapMenu), RE::UI_MESSAGE_TYPE::kShow);
			std::thread([] {
				std::this_thread::sleep_for(std::chrono::seconds(12));
				const auto menuAddress = OnGameThread<std::uintptr_t>([] { return reinterpret_cast<std::uintptr_t>(GetStarMap()); }, std::chrono::seconds(5)).value_or(0);
				Report(std::format("findpath: the star map object is at {:X}", menuAddress));
				if (menuAddress) {
					const auto                                    base = REL::Offset(0).address();
					const std::uint64_t                           target = base + 0x4C93788;
					struct Node
					{
						std::uintptr_t address;
						int            parent;
						std::size_t    offset;  // in the parent
						int            depth;
					};
					std::vector<Node>                nodes{ { menuAddress, -1, 0, 0 } };
					std::unordered_set<std::uintptr_t> seen{ menuAddress };
					int                              found = 0;
					for (std::size_t n = 0; n < nodes.size() && n < 400000 && found < 40; ++n) {
						std::uint64_t block[0x80]{};  // 0x400 bytes
						if (!SafeRead(nodes[n].address, block, sizeof(block))) {
							continue;
						}
						if (block[0] == target && n > 0) {
							std::string path;
							for (int k = static_cast<int>(n); k > 0; k = nodes[k].parent) {
								path = std::format(" -> +{:X}", nodes[k].offset) + path;
							}
							PlanetMarker who;
							const bool   real = ParseMarkerElement(nodes[n].address, who);
							Report(std::format("findpath: FOUND an element at {:X} ({}), depth {}, path from the menu:{}", nodes[n].address, real ? who.name : "not a filled element", nodes[n].depth, path));
							++found;
							continue;
						}
						if (nodes[n].depth >= 6) {
							continue;
						}
						for (std::size_t q = 0; q < 0x80; ++q) {
							const auto v = block[q];
							if (v > 0x10000 && v < 0x7FFFFFFE0000ull && (v & 7) == 0 && !seen.count(static_cast<std::uintptr_t>(v)) && !(v >= base && v < base + 0x8000000)) {
								seen.insert(static_cast<std::uintptr_t>(v));
								nodes.push_back({ static_cast<std::uintptr_t>(v), static_cast<int>(n), q * 8, nodes[n].depth + 1 });
							}
						}
					}
					Report(std::format("findpath: walked {} object(s), found {}", nodes.size(), found));
				}
				OnGameThread<bool>([] {
					RE::UIMessageQueue::GetSingleton()->AddMessage(RE::BSFixedString(kStarMapMenu), RE::UI_MESSAGE_TYPE::kHide);
					return true;
				});
				std::this_thread::sleep_for(std::chrono::seconds(3));
				Report("findpath: done");
			}).detach();
		} else if (a_config.scenario == "direct") {
			Report("direct: calling the game's marker builder without the map");
			std::thread([] {
				const auto text = OnGameThread<std::string>([] { return DirectMarkerTest(); }, std::chrono::seconds(20)).value_or("game thread unresponsive");
				std::istringstream lines(text);
				for (std::string line; std::getline(lines, line);) {
					Report("direct: " + line);
				}
			}).detach();
		} else if (a_config.scenario == "maptravel") {
			// UNATTENDED ONLY (moves the ship / player; the saves are restored afterwards): the map's own travel to a landing site: open the map, set the site as
			// the route destination, execute the route (the code the grav jump from the panel already uses). Option site=<name part>.
			const auto        it = a_config.options.find("site");
			const std::string wanted = it == a_config.options.end() ? "Lodge" : it->second;
			Report("maptravel: reading the landing sites");
			std::thread([wanted] {
				const auto markers = OnGameThread<std::vector<PlanetMarker>>([] { return ReadMarkersDirect(); }, std::chrono::seconds(10)).value_or(std::vector<PlanetMarker>{});
				const PlanetMarker* target = nullptr;
				for (const auto& m : markers) {
					Report(std::format("maptravel: site '{}'{} id {:08X}", m.name, m.suffix, m.formId));
					if (!target && m.name.find(wanted) != std::string::npos) {
						target = &m;
					}
				}
				if (!target) {
					Report("maptravel: no such site");
					return;
				}
				Report(std::format("maptravel: start: travelling to '{}' (id {:08X})", target->name, target->formId));
				SFSE::GetTaskInterface()->AddTask([] { RE::UIMessageQueue::GetSingleton()->AddMessage(RE::BSFixedString(kStarMapMenu), RE::UI_MESSAGE_TYPE::kShow); });
				auto travel = std::make_shared<MapTravel>(target->formId);
				auto running = std::make_shared<std::atomic_bool>(true);
				std::thread([travel, running] {
					while (*running) {
						SFSE::GetTaskInterface()->AddTask([travel, running] {
							if (*running && !travel->Tick()) {
								*running = false;
							}
						});
						std::this_thread::sleep_for(kTravelTick);
					}
					Report("maptravel: the travel helper finished");
				}).detach();
				for (int i = 1; i <= 14; ++i) {
					std::this_thread::sleep_for(std::chrono::seconds(4));
					const auto where = OnGameThread<std::string>([] {
						const auto player = RE::PlayerCharacter::GetSingleton();
						const auto cell = player ? player->parentCell : nullptr;
						const auto ship = player ? player->GetSpaceship(true) : nullptr;
						return std::format("{} | cell '{}' | in space {} | ship {}", DescribePlayerPosition(), cell && cell->GetFormEditorID() ? cell->GetFormEditorID() : "?",
							player ? player->IsInSpace(true) : false, ship ? DescribePlayerShip() : std::string("none"));
					}, std::chrono::seconds(3)).value_or("game thread busy (loading?)");
					Report(std::format("maptravel: +{} s: {}", i * 4, where));
				}
			}).detach();
		} else if (a_config.scenario == "plotsite") {
			// can the game's route builder plot a course to a landing site (the marker ids)? Nothing is executed.
			Report("plotsite: plotting a route to each landing site");
			std::thread([] {
				const auto text = OnGameThread<std::string>([] {
					std::string log;
					const auto  markers = ReadMarkersDirect();
					for (const auto& m : markers) {
						int  result = -1;
						const auto legs = PlotRouteTo(m.formId, result);
						log += std::format("'{}' id {:08X}: builder result {}, {} leg(s):", m.name, m.formId, result, legs.size());
						for (const auto& leg : legs) {
							log += std::format(" [system {:08X} dest {:08X}]", leg.system, leg.destination);
						}
						log += '\n';
					}
					int  result = -1;
					const auto legs = PlotRouteTo(0x0003F5A1, result);
					log += std::format("planet 0003F5A1 itself: result {}, {} leg(s)\n", result, legs.size());
					return log;
				}, std::chrono::seconds(20)).value_or("game thread unresponsive");
				std::istringstream lines(text);
				for (std::string line; std::getline(lines, line);) {
					Report("plotsite: " + line);
				}
			}).detach();
		} else if (a_config.scenario == "fasttravel") {
			// UNATTENDED ONLY (it moves the player; the saves are restored afterwards): fast travel to the first explored landing site of the planet in orbit
			const auto option = [&](const char* a_key) { const auto it = a_config.options.find(a_key); return it == a_config.options.end() ? std::uint8_t{ 0 } : static_cast<std::uint8_t>(std::stoi(it->second)); };
			const std::uint8_t f3 = option("f3"), f4 = option("f4"), f5 = option("f5");
			Report(std::format("fasttravel: reading the landing sites; flags {} {} {}", f3, f4, f5));
			std::thread([f3, f4, f5] {
				const auto markers = OnGameThread<std::vector<PlanetMarker>>([] { return ReadMarkersDirect(); }, std::chrono::seconds(10)).value_or(std::vector<PlanetMarker>{});
				const PlanetMarker* target = nullptr;
				for (const auto& m : markers) {
					Report(std::format("fasttravel: site '{}'{} id {:08X}", m.name, m.suffix, m.formId));
					if (!target && !m.suffix.empty()) {
						target = &m;
					}
				}
				if (!target) {
					Report("fasttravel: no explored site");
					return;
				}
				Report(std::format("fasttravel: travelling to '{}' (id {:08X})", target->name, target->formId));
				const auto ok = OnGameThread<bool>([id = target->formId, f3, f4, f5] { return CallPlayerFastTravel(id, f3, f4, f5); }, std::chrono::seconds(10)).value_or(false);
				Report(std::format("fasttravel: call {}", ok ? "returned" : "FAULTED"));
				for (int i = 1; i <= 12; ++i) {
					std::this_thread::sleep_for(std::chrono::seconds(4));
					const auto where = OnGameThread<std::string>([] {
						const auto player = RE::PlayerCharacter::GetSingleton();
						const auto cell = player ? player->parentCell : nullptr;
						return std::format("{} | cell '{}' | in space {}", DescribePlayerPosition(), cell && cell->GetFormEditorID() ? cell->GetFormEditorID() : "?", player ? player->IsInSpace(true) : false);
					}, std::chrono::seconds(3)).value_or("game thread busy (loading?)");
					Report(std::format("fasttravel: +{} s: {}", i * 4, where));
				}
			}).detach();
		} else if (a_config.scenario == "tracetest") {
			// self-test of the execute tracer: the marker builder, the menu refresh, the planet table walk and the body lookup must all run while the map opens
			Report("tracetest: arming, then opening the map");
			std::thread([] {
				std::thread([] {
					std::this_thread::sleep_for(std::chrono::seconds(2));
					SFSE::GetTaskInterface()->AddTask([] { RE::UIMessageQueue::GetSingleton()->AddMessage(RE::BSFixedString(kStarMapMenu), RE::UI_MESSAGE_TYPE::kShow); });
					std::this_thread::sleep_for(std::chrono::seconds(8));
					SFSE::GetTaskInterface()->AddTask([] { RE::UIMessageQueue::GetSingleton()->AddMessage(RE::BSFixedString(kStarMapMenu), RE::UI_MESSAGE_TYPE::kHide); });
				}).detach();
				const std::uintptr_t addresses[4] = { REL::Offset(0x167B240).address(), REL::Offset(0x1688B60).address(), REL::Offset(0x16958A0).address(), REL::Offset(0x16B9B10).address() };
				const auto           report = TraceExecutes(addresses, 4, 14000);
				std::istringstream   lines(report);
				for (std::string line; std::getline(lines, line);) {
					Report("tracetest: " + line);
				}
			}).detach();
		} else if (a_config.scenario == "listen") {
			Report("listen: hooking the marker builder, then opening the map");
			std::thread([] {
				const auto installed = OnGameThread<std::string>([] { return InstallBuilderListener(); }, std::chrono::seconds(10)).value_or("game thread unresponsive");
				Report("listen: " + installed);
				SFSE::GetTaskInterface()->AddTask([] { RE::UIMessageQueue::GetSingleton()->AddMessage(RE::BSFixedString(kStarMapMenu), RE::UI_MESSAGE_TYPE::kShow); });
				std::this_thread::sleep_for(std::chrono::seconds(10));
				SFSE::GetTaskInterface()->AddTask([] { RE::UIMessageQueue::GetSingleton()->AddMessage(RE::BSFixedString(kStarMapMenu), RE::UI_MESSAGE_TYPE::kHide); });
			}).detach();
		} else if (a_config.scenario == "directopen") {
			// the same direct call while the star map is open (does opening the map prepare something the builder needs?)
			Report("directopen: opening the map, then calling the builder");
			std::thread([] {
				SFSE::GetTaskInterface()->AddTask([] { RE::UIMessageQueue::GetSingleton()->AddMessage(RE::BSFixedString(kStarMapMenu), RE::UI_MESSAGE_TYPE::kShow); });
				std::this_thread::sleep_for(std::chrono::seconds(8));
				const auto text = OnGameThread<std::string>([] { return DirectMarkerTest(); }, std::chrono::seconds(20)).value_or("game thread unresponsive");
				std::istringstream lines(text);
				for (std::string line; std::getline(lines, line);) {
					Report("directopen: " + line);
				}
				SFSE::GetTaskInterface()->AddTask([] { RE::UIMessageQueue::GetSingleton()->AddMessage(RE::BSFixedString(kStarMapMenu), RE::UI_MESSAGE_TYPE::kHide); });
			}).detach();
		} else if (a_config.scenario == "vecwatch") {
			// Who builds the planet's marker records (BodyInspectState +0x168)? The map is opened once to learn where that object lives, closed, and a write watch is
			// armed on its marker vector (and the first record) while the map is opened again: if the game reuses the memory, the writers and their callers are logged.
			Report("vecwatch: opening the map to find the planet state object");
			std::thread([] {
				const auto show = [] { SFSE::GetTaskInterface()->AddTask([] { RE::UIMessageQueue::GetSingleton()->AddMessage(RE::BSFixedString(kStarMapMenu), RE::UI_MESSAGE_TYPE::kShow); }); };
				const auto hide = [] { SFSE::GetTaskInterface()->AddTask([] { RE::UIMessageQueue::GetSingleton()->AddMessage(RE::BSFixedString(kStarMapMenu), RE::UI_MESSAGE_TYPE::kHide); }); };
				const auto findState = []() -> std::uintptr_t {
					// the SelectedLandingSite sink lives at +0x120 of the object (vtable 4C940C0)
					std::uint64_t  vtable = REL::Offset(0).address() + 0x4C940C0;
					static std::uintptr_t found[4096];
					static std::uint64_t  which[4096];
					const auto            n = FindAnyQwordInProcess(&vtable, 1, found, which, 4096);
					for (std::size_t i = 0; i < n; ++i) {
						const auto     base = found[i] - 0x120;
						std::uintptr_t b = 0, e = 0;
						if (SafeRead(base + 0x168, b) && SafeRead(base + 0x170, e) && b && e > b && ((e - b) & 0x7F) == 0 && ((e - b) >> 7) < 64) {
							return base;
						}
					}
					REX::INFO("vecwatch: {} object(s) with the sink vtable, none with a marker vector", n);
					return 0;
				};
				show();
				std::uintptr_t state = 0;
				for (int i = 0; i < 60 && !state; ++i) {
					std::this_thread::sleep_for(std::chrono::milliseconds(250));
					state = findState();
				}
				if (!state) {
					Report("vecwatch: no planet state object found");
					return;
				}
				std::uintptr_t begin = 0, end = 0;
				SafeRead(state + 0x168, begin);
				SafeRead(state + 0x170, end);
				Report(std::format("vecwatch: state object {:X}, records {:X}..{:X} ({} records)", state, begin, end, (end - begin) >> 7));
				{
					std::uint32_t body = 0, other = 0;
					SafeRead(state + 0xC90, body);
					SafeRead(state + 0xCD4, other);
					Report(std::format("vecwatch: map body id (+0xC90) {:08X}, +0xCD4 {:08X}", body, other));
					for (const auto id : { body, other }) {
						if (const auto form = RE::TESForm::LookupByID(id)) {
							Report(std::format("vecwatch:   {:08X} is form type {} '{}'", id, static_cast<int>(form->GetFormType()), form->GetFormEditorID() ? form->GetFormEditorID() : ""));
						}
					}
				}
				std::this_thread::sleep_for(std::chrono::seconds(2));
				hide();
				std::this_thread::sleep_for(std::chrono::seconds(4));
				std::uintptr_t again = findState();
				Report(std::format("vecwatch: after closing the map the state object is {:X}", again));
				const std::uintptr_t slots[4] = { state + 0x168, state + 0x170, begin + 8, begin + 0x20 };
				std::thread([show] {
					std::this_thread::sleep_for(std::chrono::milliseconds(2000));
					show();
				}).detach();
				const auto report = WatchWritesMulti(slots, 4, 14000);
				Report("vecwatch: result");
				std::istringstream lines(report);
				for (std::string line; std::getline(lines, line);) {
					Report("vecwatch:   " + line);
				}
				std::uintptr_t second = findState();
				Report(std::format("vecwatch: second open state object {:X}", second));
				hide();
			}).detach();
		} else if (a_config.scenario == "markers") {
			// The whole right-hand list pipeline: the star map is opened invisibly, the markers are read, the map is closed.
			Report("markers: starting the fetch");
			StartMarkerFetch();
			std::thread([] {
				for (int i = 1; i <= 40; ++i) {
					std::this_thread::sleep_for(std::chrono::seconds(1));
					if (!g_fetching.load()) {
						break;
					}
				}
				std::scoped_lock lock{ g_markersLock };
				Report(std::format("markers: fetch finished, {} marker(s):", g_markers.size()));
				for (const auto& m : g_markers) {
					Report(std::format("markers:   {}{} | quest: {} | lat {:.4f} lon {:.4f} | type {} | id {:08X}", m.name, m.suffix, m.quest, m.lat, m.lon, m.type, m.formId));
				}
				// what the marker ids are in the game's data (a reference? a location?)
				for (const auto& m : g_markers) {
					const auto what = OnGameThread<std::string>([id = m.formId] {
						const auto form = RE::TESForm::LookupByID(id);
						if (!form) {
							return std::string("no such form");
						}
						std::string text = std::format("type {} editor id '{}' full name '{}'", static_cast<int>(form->GetFormType()), form->GetFormEditorID() ? form->GetFormEditorID() : "", DestinationName(id));
						if (const auto ref = form->As<RE::TESObjectREFR>()) {
							const auto p = ref->GetPosition();
							text += std::format(" | a reference at ({:.1f} {:.1f} {:.1f}), base form {}", p.x, p.y, p.z, ref->GetBaseObject() ? ref->GetBaseObject()->GetFormEditorID() ? ref->GetBaseObject()->GetFormEditorID() : "(no id)" : "(none)");
						}
						return text;
					}, std::chrono::seconds(5)).value_or("(game thread busy)");
					Report(std::format("markers: id {:08X} ({}) -> {}", m.formId, m.name, what));
				}
				const auto open = OnGameThread<bool>([] { return GetStarMap() != nullptr; }, std::chrono::seconds(5)).value_or(false);
				Report(std::format("markers: afterwards the star map is {}", open ? "STILL OPEN" : "closed"));
			}).detach();
		} else if (a_config.scenario == "sources") {
			// The event source objects (global singletons in the game's static data) of the landing-related events, and who is listening to each while the map is open.
			Report("sources: asking for the star map");
			RE::UIMessageQueue::GetSingleton()->AddMessage(RE::BSFixedString(kStarMapMenu), RE::UI_MESSAGE_TYPE::kShow);
			std::thread([] {
				std::this_thread::sleep_for(std::chrono::seconds(9));
				struct Source
				{
					const char* name;
					std::size_t vtable;
				};
				static const Source sources[] = { { "SurfaceMapMenu_MarkerClicked", 0x4C99528 }, { "SurfaceMapMenu_TryPlaceCustomMarker", 0x4C99518 }, { "StarMapMenu_SelectedLandingSite", 0x4C931F0 },
					{ "StarMapMenu_SelectedLandingSiteFailed", 0x4C93230 }, { "StarMapMenu_LandingInputInProgress", 0x4C93210 }, { "ShipHud_LandingMarkerMap", 0x4C712D0 },
					{ "Spaceship_LandingEvent", 0x4D46910 } };
				const auto    base = REL::Offset(0).address();
				std::uint64_t values[std::size(sources)]{};
				for (std::size_t i = 0; i < std::size(sources); ++i) {
					values[i] = base + sources[i].vtable;
				}
				static std::uintptr_t hits[64];
				static std::uint64_t  which[64];
				const auto            n = FindAnyQwordInModule(values, std::size(sources), hits, which, 64);
				Report(std::format("sources: {} object(s) with an event source vtable found in the game's static data", n));
				for (std::size_t i = 0; i < n; ++i) {
					std::size_t k = 0;
					while (k < std::size(sources) && values[k] != which[i]) {
						++k;
					}
					std::uint64_t q[6]{};
					for (int j = 0; j < 6; ++j) {
						SafeRead(hits[i] + 8 * j, q[j]);
					}
					Report(std::format("sources: {} at module + {:X}: qwords {:X} {:X} {:X} {:X} {:X}", sources[k].name, hits[i] - base, q[1], q[2], q[3], q[4], q[5]));
					// the listeners: a BSTArray of sink pointers starting at +8 (data pointer, then two 32-bit counts)
					const auto data = static_cast<std::uintptr_t>(q[2]);
					const auto size = static_cast<std::uint32_t>(q[1] & 0xFFFFFFFF);
					for (std::uint32_t s = 0; data > 0x10000 && s < 16 && s < size; ++s) {
						std::uint64_t sink = 0, vtable = 0, process = 0;
						if (!SafeRead(data + 8ull * s, sink) || sink < 0x10000) {
							continue;
						}
						SafeRead(static_cast<std::uintptr_t>(sink), vtable);
						SafeRead(static_cast<std::uintptr_t>(vtable) + 8, process);
						Report(std::format("sources:    listener {} at {:X}: vtable rva {:X}, ProcessEvent rva {:X}", s, sink, vtable >= base ? vtable - base : vtable, process >= base ? process - base : process));
					}
				}
				OnGameThread<bool>([] {
					RE::UIMessageQueue::GetSingleton()->AddMessage(RE::BSFixedString(kStarMapMenu), RE::UI_MESSAGE_TYPE::kHide);
					return true;
				});
				std::this_thread::sleep_for(std::chrono::seconds(3));
				Report("sources: done");
			}).detach();
		} else if (a_config.scenario == "sinks") {
			// Which event listeners does the open star map implement? For each, the listener's address and its ProcessEvent function (vtable slot 1) are reported.
			Report("sinks: asking for the star map");
			RE::UIMessageQueue::GetSingleton()->AddMessage(RE::BSFixedString(kStarMapMenu), RE::UI_MESSAGE_TYPE::kShow);
			std::thread([] {
				std::this_thread::sleep_for(std::chrono::seconds(9));
				OnGameThread<bool>([] {
					const auto menu = GetStarMap();
					if (!menu) {
						Report("sinks: the star map is not open");
						return false;
					}
					static REL::Relocation<void*> menuType{ RE::RTTI::IMenu };
					const auto                    moduleBase = REL::Offset(0).address();
#define SLP_SINK(NAME)                                                                                                                                      	{                                                                                                                                                       		static REL::Relocation<void*> type{ RE::RTTI::NAME };                                                                                               		const auto                    sink = RE::RTDynamicCast(menu, 0, menuType.get(), type.get(), false);                                                 		std::uintptr_t                vtable = 0, process = 0;                                                                                              		if (sink) {                                                                                                                                         			SafeRead(reinterpret_cast<std::uintptr_t>(sink), vtable);                                                                                       			SafeRead(vtable + 8, process);                                                                                                                  		}                                                                                                                                                   		Report(std::format("sinks: {} -> {} (menu + {:X}; vtable rva {:X}; ProcessEvent rva {:X})", #NAME, sink ? "YES" : "no",                            			sink ? reinterpret_cast<std::uintptr_t>(sink) - reinterpret_cast<std::uintptr_t>(menu) : 0, vtable ? vtable - moduleBase : 0, process ? process - moduleBase : 0)); 	}
					SLP_SINK(BSTEventSink_StarMapMenu_ExecuteRoute_)
					SLP_SINK(BSTEventSink_StarMapMenu_SelectedLandingSite_)
					SLP_SINK(BSTEventSink_StarMapMenu_SelectedLandingSiteFailed_)
					SLP_SINK(BSTEventSink_StarMapMenu_LandingInputInProgress_)
					SLP_SINK(BSTEventSink_StarMapMenu_ScanPlanet_)
					SLP_SINK(BSTEventSink_StarMapMenu_Galaxy_FocusSystem_)
					SLP_SINK(BSTEventSink_StarMapMenu_MarkerGroupEntryClicked_)
					SLP_SINK(BSTEventSink_StarMapMenu_OnOutpostEntrySelected_)
					SLP_SINK(BSTEventSink_StarMapMenu_OnHintButtonClicked_)
					SLP_SINK(BSTEventSink_StarMapMenu_QuickSelectChange_)
					SLP_SINK(BSTEventSink_StarMapMenu_OnCancel_)
					SLP_SINK(BSTEventSink_StarMapMenu_OnExitStarMap_)
					SLP_SINK(BSTEventSink_StarMapMenu_ReadyToClose_)
					SLP_SINK(BSTEventSink_SurfaceMapMenu_MarkerClicked_)
					SLP_SINK(BSTEventSink_SurfaceMapMenu_TryPlaceCustomMarker_)
#undef SLP_SINK
					return true;
				});
				OnGameThread<bool>([] {
					RE::UIMessageQueue::GetSingleton()->AddMessage(RE::BSFixedString(kStarMapMenu), RE::UI_MESSAGE_TYPE::kHide);
					return true;
				});
				std::this_thread::sleep_for(std::chrono::seconds(3));
				Report("sinks: done");
			}).detach();
		} else if (a_config.scenario == "objsurvey") {
			std::thread([] { SurveyPersistentObjects(); }).detach();
		} else if (a_config.scenario == "prompt") {
			const auto it = a_config.options.find("mission");
			g_promptDebug = it != a_config.options.end() && it->second == "1" ? 2 : 1;
			Report(std::format("prompt scenario: forcing the prompt (mission {})", g_promptDebug == 2));
		} else if (a_config.scenario == "seat") {
			Report(std::format("seat scenario: TrySeatJump (course {} leg(s))", GetRememberedCourse().size()));
			TrySeatJump();
		} else if (a_config.scenario == "pick") {
			// Exactly what the panel does after "Grav jump to" -> destination button <choice>.
			const auto choice = GetOurForm<RE::TESGlobal>(kDestinationChoiceID);
			const auto it = a_config.options.find("choice");
			if (choice && it != a_config.options.end()) {
				choice->value = std::stof(it->second);
			}
			if (const auto flag = GetFlag()) {
				flag->value = kRequestGravJump;
			}
			Report(std::format("panel request: destination button {}", it != a_config.options.end() ? it->second : "none"));
		}
	}

	void RunAutotest()
	{
		std::thread([] {
			const auto& config = *g_autotest;
			const auto start = Clock::now();
			Report(std::format("autotest started: scenario {}", config.scenario));
			while (true) {
				std::this_thread::sleep_for(std::chrono::milliseconds(500));
				if (Clock::now() - start > std::chrono::minutes(4)) {
					Report("RESULT timeout waiting for a loaded game");
					std::_Exit(0);
				}
				if (OnGameThread<bool>(IsGameplayReady, std::chrono::seconds(5)).value_or(false)) {
					break;
				}
			}
			Report(std::format("game ready after {}s", std::chrono::duration_cast<std::chrono::seconds>(Clock::now() - start).count()));
			std::this_thread::sleep_for(std::chrono::seconds(config.settleSeconds));
			OnGameThread<bool>([] { RunAutotestScenario(*g_autotest); return true; });
			std::this_thread::sleep_for(std::chrono::seconds(config.durationSeconds));
			Report(std::format("final: {}", OnGameThread<std::string>(DescribePlayerShip).value_or("game thread unresponsive")));
			Report(std::format("final destinations: {}", OnGameThread<std::string>(DescribeRecentDestinations).value_or("?")));
			Report(std::format("final {}", OnGameThread<std::string>(DescribePlayerPosition).value_or("?")));
			Report("RESULT finished");
			std::this_thread::sleep_for(std::chrono::milliseconds(500));
			std::_Exit(0);
		}).detach();
	}

	void OnMessage(SFSE::MessagingInterface::Message* a_message)
	{
		if (a_message->type == SFSE::MessagingInterface::kPostDataLoad) {
			RE::UI::GetSingleton()->RegisterSink<RE::MenuOpenCloseEvent>(&g_menuWatcher);
			RE::Spaceship::GravJumpEvent::GetEventSource()->RegisterSink(&g_gravJumpWatcher);
			RegisterLandingEventLoggers();
			StartRenderScaleSync();
			LoadNames();
			LoadDestinations();
			RefreshDestinationMenu();
			WatchForGravJumpRequests();
			SeatInput::Start(OnSeatJumpHold);
			HudUi::InstallUiThreadHook(PromptUiFrame);  // everything that touches the HUD runs there (see the hand-off above)
			StartPromptTicker();
			REX::INFO("Watching for the star map and panel requests; flag global {}", GetFlag() ? "found" : "NOT FOUND");
			if (!g_autotest) {
				StartPlayRecording();
			}
			if (g_autotest) {
				if (!g_autotest->legs.empty()) {
					std::scoped_lock lock{ g_courseLock };
					g_rememberedCourse = g_autotest->legs;
				}
				RunAutotest();
			}
		}
	}
}

SFSE_PLUGIN_LOAD(const SFSE::LoadInterface* a_sfse)
{
	SFSE::Init(a_sfse, { .trampoline = true, .trampolineSize = 256 });

	const auto gameVersion = REX::FModule::GetExecutingModule().GetFileVersion();
	if (gameVersion != kSupportedGame) {
		REX::WARN("Game version {} is not supported (needs {}); the launch panel will only open the star map", gameVersion.string(), kSupportedGame.string());
		return true;
	}
	std::error_code hkxEc;
	if (std::filesystem::exists(kAutotestDir / "hkxlog.on", hkxEc)) {
		InstallHkxHooks();
	}

	g_autotest = ReadAutotestRequest();
	g_autotestActive = g_autotest.has_value();
	if (g_autotest) {
		REX::INFO("Autotest request found: scenario {}", g_autotest->scenario);
	}
	g_gravJumpAvailable = InstallJumpCompletionHook();
	SFSE::GetMessagingInterface()->RegisterListener(OnMessage);
	REX::INFO("Ship Launch panel helper loaded (grav jump {})", g_gravJumpAvailable ? "available" : "unavailable");
	return true;
}
