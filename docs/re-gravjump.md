# RE notes: star map + grav jump (1.16.244)


Game 1.16.244 (rva = offset from image base 0x140000000). Used by [[starfield-shiplaunch-mod-plan]].

Tools (D:\Starfield_Mods\_tools): Ghidra 12.1.4 headless (JDK Temurin 21), project ghidra_proj (exe copy Starfield_1_16_244.exe, imported -noanalysis); script ghidra_scripts\DecompileRvas.java `<out.c> <names|-> <rva...>` (creates functions + callees on demand). Run: set JAVA_HOME, GHIDRA_HEADLESS_MAXMEM=6G, `support\analyzeHeadless.bat <proj> Starfield -process Starfield_1_16_244.exe -noanalysis -scriptPath ... -postScript DecompileRvas.java ...`. Names: sf_names_1_16_244.txt (62k "rva name" from CommonLibSF IDs*.h + versionlib-1-16-244-0.bin, format v5 = header 96 bytes then u32 offset per ID) — already applied in project. Scratchpad rtti tool (C#/Iced): vt/dis/xref/dref/func/names. Ghidra mis-tracks pass-through register args (showed 0 for ship) — verify in disasm.

Key facts:
- PlayerCharacter singleton 5F43230; UI 5FD9B80; TESObjectREFR::GetSpaceship 2116840, GetSpaceshipPilot 21159B0 (returns player if player flag +0x37C bit4 && player->GetSpaceship(1)==ship, i.e. aboard — NOT seat based), IsInSpace B58D50, IsSpaceshipDocked 2139810.
- StarMapMenu ("GalaxyStarMapMenu"): ExecuteRoute sink +0x178 -> 16B91B0 -> worker 16B9280: if 16D5D60 (=player ship grav jump IN PROGRESS: 211A830 = ship AV 5EA0168>0 or player-ship global flag 5E6D6D4) then cancel path, else 16BB6C0 (execute: legs -> 2104C80 compact Route{u32 size,u32 cap,Leg* data@8}, Leg{u32 system,u32 dest}) -> 210E240(playerShip, route).
- 210E240 ship execute route: inFlight = 2116770(ship) [player is pilot via seat occupant 2115820/21154D0] && IsInSpace. Cross-system & inFlight: perform BGSAction [5EA2738] on pilot actor (cockpit anim), set 5E6D6D4=1, store route in ship component (2148EA0). Not inFlight: fast travel (route copied to global pending 5F3A050, 210DFF0).
- GravJumpInitiateCompleteHandler (vtbl 4CC51B8, slot1 = 1AE89F0, anim event): 210EA50(ship, route from component 214DE90), clears 5E6D6D4.
- 210EA50(ship, Route*) = ship grav jump start: 2110180 feasibility (range/fuel, 0=ok), sets AV 5EA0168=1 and spool AV 5EA0110 negative, BGSAction on ship, GravJumpEvent(0), copies route to pending 5F3A050.
- Per-frame 2112530: spool AV rises (paused while 5E6D6D4) -> 210D7B0 completion: if GetSpaceshipPilot==player -> travel via pending route (210EE80), arrival camera, GravJumpEvent, clear route; else NPC jump-out.
- 'Set Course' input (static name 61EF9E8 'SetRouteDestination') -> 16BB0C0 -> 16BB3B0 SetRouteDestination(menu,id) -> 16BA600 plot. Menu route lives only in open menu.
- Form types: 0x6D AVIF, 0x07 AACT.

## Grav jump check 2110180 (decoded 2026-10-25, verified in game)
- int CheckGravJump(TESObjectREFR* ship, Route* route, Info* out, int extraJumps, bool skipChecks, bool unk). 210EA50 calls it with (ship, route, &info, 0, 0, 0) and silently does nothing unless it returns 0; the map's checks call (ship, pending route 5F3A050, &info, gravDriveSystem+0x68, 0, 1).
- Returns: 0 ok | 1 not enough fuel (fuel AV < accumulated fuel cost) | 2 a leg longer than range (range - (jumps+extraJumps)*AV_B < leg distance) | 3 course continues past a system for which 2334A80(system) is false (probably unexplored) .
- Info (floats!): +00 int first failing leg (0x7FFFFFFF none), +04 int jumps, +08 float fuel needed, +0C float, +10 float distance, +18 double time.
- Ship AVs it reads: 5EA01C0 SpaceshipGravJumpDistancePerDamage, 5EA0218 SpaceshipGravJumpDamageDistanceReductionMultiplier (range loss per jump/damage), 5EA0270 SpaceshipGravJumpFuel (Frontier 50).
- 2110B80(ship, 0) = jump range (float; Frontier with grav drive powered by helper: 4.94 in the same units as leg distance). Leg distance = 2334530(fromSystem, toSystem). Distances Barnard's->Masada 25.7, fuel cost 133.7 -> result 2.
- Other helpers seen: 2110CB0(ship) fuel per distance, 21230A0(ship) (perk/modifier owner, then 140C94060(0xAB, ...) applies an entry point to the fuel cost), BSGalaxy::GetKnowledgeManager()+0x8B0 (galaxy time/knowledge for the time estimate).
- 2334A80(systemID) = system EXPLORED in this save (galaxy KnowledgeManager +0x8B0 -> 2334B40). Verified in SLPTest_Orbit: Barnard's/Alpha Centauri/Narion true; Altair/Masada/Porrima/Kryx/Ixyll false. The jump check only returns 3 when a route continues PAST an unexplored system (single jump into one is fine - Altair jump worked while false) = vanilla "can't plot beyond unexplored systems". Autotest scenario "known" (legs = systems) probes it.
- 2334530(fromSystem, toSystem) = distance between systems (0 if same).
