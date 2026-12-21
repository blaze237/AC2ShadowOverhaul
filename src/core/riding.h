// Whether Ezio is on horseback, for settings that differ between riding and going on foot (motion
// blur's near fade: on a horse the camera sits further back and the horse fills the near metres).
//
// The game's HorseCamera (the camera that follows a ridden horse) has its own per-frame update. Its
// vtable slot is pointed at a thunk that counts the calls and goes on to the game's function, and
// "on horseback" is that update having run within the last quarter second. Found by static analysis
// of the UPlay exe; every address is checked before the slot is patched, so another build (or the
// tests' mock process) is left alone and reads as on foot.
#pragma once

namespace core
{

// Installs the hook (once; later calls do nothing). False if this build isn't the one known.
bool Riding_Init();
// The hook is in.
bool Riding_Available();
// Call once a frame (at Present): true while the horse camera is updating. Logs each change.
bool Riding_OnHorse();

} // namespace core
