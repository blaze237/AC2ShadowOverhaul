// While one of the in-game menus is open, the menus' keys (arrows, Enter, Del, + and -, numbers) drive the menu only: the
// game doesn't see their presses (releases still go through, so a key held when a menu opens doesn't
// stay stuck). A key still held when the menus close stays hidden until it is let go. AC2 reads the
// keyboard through DirectInput 8 (GetDeviceState / GetDeviceData of its keyboard device) and
// GetAsyncKeyState; both are filtered here. The menus read the keys through the plugin's own
// GetAsyncKeyState import, which isn't touched.
#pragma once

namespace core
{
void InputBlock_Init(); // patches the game exe's DirectInput8Create and GetAsyncKeyState imports
}
