// In-game water menu (opened from the main menu): see menu.cpp.
#pragma once

#include <d3d9.h>

namespace water
{
void Menu_Init();                           // [Menu] from the ini
void Menu_OnPresent(IDirect3DDevice9* dev); // polls keys, draws the menu if shown
void Menu_Flush();                          // writes pending changes to the ini (exit)

} // namespace water
