# HUD (Scaleform) from an SFSE plugin: only on the UI thread (learned 2026-11-01, Starfield 1.16.244)

## What happened
- Crash 2026-10-31 23:45: the game wrote its own dump (D:\SteamLibrary\steamapps\common\Starfield\Starfield_<date>.dmp, ~190 MB). Exception C0000005 at Starfield.exe+331DAED = `mov rax,[rcx+10h]` in 331DAE0 (AS3 property lookup), rcx = ASCII garbage "00|250|f": a freed AS3 Traits/object still referenced. Called from 331FEB0 during object destruction (3328580). Thread 14204 = the game's UI thread (its stack holds UI::AdvanceActiveMenus 2542320 <- UI::UpdateMenus 1890C60).
- Two seconds earlier my prompt's guarded Scaleform call (SFSE AddTask, ~100 GetMember/Invoke per 50 ms tick) had faulted at the SAME address on another thread, and the plugin's logs never contain thread 14204. SFSE AddTask callbacks run on the game-update threads (their thread id changes from frame to frame); the UI thread is a different one and runs at the same time. Script calls from the wrong thread race on refcounts and the VM's state, which corrupts the AS3 heap; the crash comes minutes later, in the game's own code. The earlier "Alt-Tab / pilot seat" crashes were probably the same thing.
- A caught fault inside the HUD does NOT make it safe to go on: the first fault was already the symptom.

## The rule
Never touch a HUD movie (GFx Value, GetMember, Invoke, CreateObject, Layer, PlaySound's dispatchEvent ...) from AddTask, a plugin thread or a menu event handler. Run it from a callback on the UI thread.

## How (shared source _shared\hudui)
- HudUi::InstallUiThreadHook(cb): REL::GetTrampoline().write_call<5>() on the two calls of UI::AdvanceActiveMenus (2542320) inside UI::UpdateMenus (1890C60): sites 1890E88 and 1890F01 (E8 rel32). cb runs once per frame right after the menus advanced, inside RunGuarded (a fault switches the hook off and is logged), then queued sounds play and EndFrame drops leftover Values. Two plugins can both hook the same sites (write_call chains).
- UI::UpdateMenus holds a CRITICAL_SECTION (re-entrant) and has released its BSReadWriteLock read lock before the calls, so UI::GetMenu / IsMenuOpen inside the callback are fine.
- Pattern: the game thread decides from game state and from the UI thread's last reading (plain data under a tiny mutex, no game calls under it); the UI thread reads the HUD, publishes the reading and draws. Menu open/close events only set atomics (the UI thread then does Forget/Detach); no locks across them (lock-order risk with the game's own menu locks).
- Log: "UI thread hook: N frames in the first 10 s, running on thread X" 10 s after the first frame shows the hook runs and how often.
- Menu classes: SpaceshipHudMenu vtable 4C91DB0 (slot 8 ProcessMessage 16739D0 = message driven, NOT per frame), HUDMenu vtable 4D099D0 (slot 8 1EC7A40). ShipReticle internals (HUD SWF): isInfoTarget per target = the focused one; LowFreqTargetData is not readable from outside (private).

## Reading a crash dump without WinDbg
- _tools\mdmp.py <dump>: parses the minidump (exception, registers, stack scan for return addresses in Starfield.exe / plugins, plugin module list). Then _tools\funcstart.py <rva> for the function bounds, `rtti.exe dis Starfield_1_16_244.exe <rva> <n>`, `bash decomp.sh <name> <rva>...` (Ghidra) for the code. A non-canonical pointer (ASCII text in a register) shows up as "address FFFFFFFFFFFFFFFF".
- The SWF side: _tools\swf_abc.py (see shiplaunch-mod.md).
