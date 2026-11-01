# Grav Jump from the Pilot Seat (Starfield, SFSE)

Grav jump without opening the star map: sit in the pilot seat, **hold Y** (or the controller's Y), pass a short key-sequence challenge in the cockpit, and jump.

- A prompt next to the game's own "Mission" prompt shows the destination, in the game's own style.
- If you are looking at a mission target, it takes you there. Otherwise it follows your plotted course.
- If the fuel doesn't cover the whole route, it jumps to the furthest system along the route you can reach (shown as `GRAV JUMP  SYSTEM  (2/5)`).
- Target something else and the prompt goes away (and Y does nothing).

Game version: Starfield 1.16.244. Needs [SFSE](https://sfse.silverlock.org/).

## Two plugins

| Plugin | Does |
|---|---|
| `SLP_ShipLaunch` | the hold-Y seat jump, route/fuel logic, the prompt |
| `GravJumpQTE` | the cockpit minigame and arrival effects |

Use both together. Settings are in `SLP_ShipLaunch.ini` and `GravJumpQTE.ini`.

## Install
Copy into `Data\SFSE\Plugins\`: `SLP_ShipLaunch.dll`, `SLP_ShipLaunch_Names.txt`, `SLP_ShipLaunch.ini`, `GravJumpQTE.dll`, `GravJumpQTE.ini`.

## Build
```
git clone --recurse-submodules <this repo>
xmake f -m releasedbg
xmake build
```
Needs [XMake](https://xmake.io) and MSVC (C++23). Output: `build\windows\x64\releasedbg\*.dll`.

## Layout
`SLP_ShipLaunch/`, `GravJumpQTE/`: the two plugins. `shared/hudui/`: HUD code used by both (runs on the game's UI thread). `lib/commonlibsf`: [CommonLibSF](https://github.com/libxse/commonlibsf) (submodule).

## Credits
The idea of drawing into the ship HUD with the game's own scripting objects was studied from the RouteMemory mod. Built on CommonLibSF.

## Licence
GPL-3.0 with the modding exception (see `LICENSE`, `EXCEPTIONS`), inherited from the CommonLibSF plugin template. Not affiliated with Bethesda.
