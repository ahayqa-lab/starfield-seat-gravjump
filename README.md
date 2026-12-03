# Grav Jump from the Pilot Seat (Starfield, SFSE)

Grav jump without opening the star map: sit in the pilot seat, **hold Y** (or the controller's Y), and the ship jumps.

- A prompt next to the game's own "Mission" prompt shows the destination, in the game's own style.
- If you are looking at a mission target, it takes you there. Otherwise it follows your plotted course.
- If the fuel doesn't cover the whole route, it jumps to the furthest system along the route you can reach (shown as `GRAV JUMP  SYSTEM  (2/5)`).
- Target something else and the prompt goes away (and Y does nothing).

## Nearby systems list
Hold Q (or the middle mouse button) in the pilot seat and look to the left: a list of the star systems exactly one jump away opens at the bottom left, with a short animation. Scroll the mouse wheel (or use the mouse side buttons) to pick one, and hold **Y** to jump there. Systems you can't reach with your fuel are shown in red. The list closes when you look back.

## Plotted course
The course you plotted in the star map is forgotten when you arrive at its end, and when you jump somewhere that is not on it (from the list, to a mission, or from the map). A jump to a stop on the course keeps the rest of it.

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
Copyright (C) 2026 AhayOziel

This program is free software: you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 3 (see `LICENSE`), with the modding exception in `EXCEPTIONS`, inherited from the CommonLibSF plugin template. It is distributed WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU General Public License for more details.

Not affiliated with Bethesda.
