-- include subprojects
includes("lib/commonlibsf")

set_project("starfield-seat-gravjump")
set_version("0.1.0")
set_license("GPL-3.0")
set_languages("c++23")
set_warnings("allextra")

add_rules("mode.debug", "mode.releasedbg")

-- the seat jump: hold Y in the pilot seat, route logic, the prompt next to the game's own prompts
target("SLP_ShipLaunch")
    add_rules("commonlibsf.plugin", {
        name = "SLP_ShipLaunch",
        author = "Ahay",
        description = "Grav jump from the pilot seat: hold a key to execute the plotted course or the mission target",
    })
    add_files("SLP_ShipLaunch/src/**.cpp")
    add_files("shared/hudui/*.cpp")
    add_headerfiles("SLP_ShipLaunch/src/**.h")
    add_includedirs("SLP_ShipLaunch/src", "shared/hudui")
    set_pcxxheader("SLP_ShipLaunch/src/pch.h")

-- the cockpit quick-time minigame and the arrival
target("GravJumpQTE")
    add_rules("commonlibsf.plugin", {
        name = "GravJumpQTE",
        author = "Ahay",
        description = "Grav jump quick-time minigame: press 4 random WASD keys before the jump starts",
    })
    add_files("GravJumpQTE/src/**.cpp")
    add_files("shared/hudui/*.cpp")
    add_headerfiles("GravJumpQTE/src/**.h")
    add_includedirs("GravJumpQTE/src", "shared/hudui")
    set_pcxxheader("GravJumpQTE/src/pch.h")
    add_syslinks("user32", "gdi32", "winmm", "gdiplus", "ole32")
