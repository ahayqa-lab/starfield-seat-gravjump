# Grav Jump from the Pilot Seat (Starfield, SFSE)

Grav jump without opening the star map: sit in the pilot seat, **hold Y** (or the controller's Y), and the ship jumps.

- A prompt next to the game's own "Mission" prompt shows the destination, in the game's own style.
- If you are looking at a mission target, it takes you there. Otherwise it follows your plotted course.
- If the fuel doesn't cover the whole route, it jumps to the furthest system along the route you can reach (shown as `GRAV JUMP  SYSTEM  (2/5)`).
- Target something else and the prompt goes away (and Y does nothing).

Game version: Starfield 1.16.244. Needs [SFSE](https://sfse.silverlock.org/).

## Works with the minigame mod (optional)
This mod jumps straight away. If you also install [Grav Jump QTE](https://github.com/ahayqa-lab/starfield-gravjump-qte), every jump (including this one) starts with its cockpit key-sequence minigame. Neither needs the other.

## Install
Copy into `Data\SFSE\Plugins\`: `SLP_ShipLaunch.dll`, `SLP_ShipLaunch_Names.txt`, `SLP_ShipLaunch.ini`.

## Build
```
git clone --recurse-submodules <this repo>
xmake f -m releasedbg
xmake build
```
Needs [XMake](https://xmake.io) and MSVC (C++23). Output: `build\windows\x64\releasedbg\*.dll`.

## Layout
`SLP_ShipLaunch/`: the plugin. `shared/hudui/`: HUD code also used by the minigame mod (runs on the game's UI thread). `lib/commonlibsf`: [CommonLibSF](https://github.com/libxse/commonlibsf) (submodule).

## Credits
The idea of drawing into the ship HUD with the game's own scripting objects was studied from the RouteMemory mod. Built on CommonLibSF.

## Licence
GPL-3.0 with the modding exception (see `LICENSE`, `EXCEPTIONS`), inherited from the CommonLibSF plugin template. Not affiliated with Bethesda.
