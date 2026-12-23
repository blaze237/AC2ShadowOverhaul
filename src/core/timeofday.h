// Debug control of the game's time of day ([Debug] TimeOfDay=1): a key that switches between a forced
// day and a forced night, keys that move the forced hour back and forward, and the hour on screen.
// Off (the default), the keys do nothing and nothing is drawn.
#pragma once

#include <d3d9.h>

namespace core
{

void TimeOfDay_Init();                            // reads the ini
void TimeOfDay_OnPresent(IDirect3DDevice9* dev); // keys, keeps the forced hour, draws the clock
void TimeOfDay_OnLostDevice();
void TimeOfDay_OnResetDevice();
void TimeOfDay_OnDeviceDestroyed(); // the game is making a new device: releases the font
// The game's hour (0-24), or -1 where this build's clock isn't the one known (works with the control off).
float TimeOfDay_Hour();

} // namespace core
