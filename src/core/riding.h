// Whether Ezio is on horseback, for settings that differ between riding and going on foot (motion
// blur's near fade: on a horse the camera sits further back and the horse fills the near metres).
//
// The game drives Ezio with a state machine (AssassinTask), and riding is one of its states. A thunk
// on its update reads the state, and the mount / dismount events it broadcasts are watched too.
// Every address (UPlay exe) is checked before anything is patched, so another build (or the tests'
// mock process) is left alone and reads as on foot.
#pragma once

namespace core
{

// Installs the hooks (once; later calls do nothing). False if this build isn't the one known.
bool Riding_Init();
// The hooks are in.
bool Riding_Available();
// Call once a frame (at Present): true while Ezio rides. Logs each change.
bool Riding_OnHorse();

} // namespace core
