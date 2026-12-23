// See timeofday.h.
//
// The game keeps the hour in one global float (UPlay exe, found by static analysis):
//   0x20EF7F8  hour, 0-24 (12 at start). Its getter is 0xB90CB0 (fld [0x20EF7F8]; ret). The time
//              of day manager's update (0xB92490) adds frame time * 24 / day length to it unless
//              paused, wraps it at 24, and then (0xB91810) evaluates the lighting from it, so a
//              value written here is lit on the game's next update.
//   0x2216764  byte, 1 = the clock is paused (the "pausetimeofday" command line flag, and the end of
//              a scripted transition). Getter 0xB90CF0 (mov al, [0x2216764]; ret).
// Missions move the hour themselves (transitions), so a forced hour is written again every frame.
// Both getters are checked before anything is read or written, so another build (or the tests'
// mock process) is left alone. Reads and writes go through Read/WriteProcessMemory all the same.
#include "timeofday.h"
#include "menu.h"
#include "common.h"
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <math.h>

namespace core
{

namespace
{

const DWORD kHour = 0x20EF7F8, kPaused = 0x2216764;
const DWORD kHourGetterAt = 0xB90CB0, kPausedGetterAt = 0xB90CF0;
const BYTE kHourGetter[] = { 0xD9, 0x05, 0xF8, 0xF7, 0x0E, 0x02, 0xC3 };  // fld dword ptr [0x20EF7F8]; ret
const BYTE kPausedGetter[] = { 0xA0, 0x64, 0x67, 0x21, 0x02, 0xC3 };      // mov al, byte ptr [0x2216764]; ret

bool g_on = false;
int g_available = -1; // -1: not checked yet
int g_toggleKey = VK_F8, g_backKey = VK_OEM_4, g_forwardKey = VK_OEM_6;
float g_dayHour = 12.0f, g_nightHour = 0.0f, g_scrubRate = 2.0f;

bool g_forced = false;
float g_forcedHour = 12.0f;
bool g_toggleWas = false;
DWORD g_lastTick = 0;
TextFont g_font;

bool Matches(DWORD at, const BYTE* code, size_t n)
{
	BYTE buf[16] = {};
	SIZE_T got = 0;
	const bool read = n <= sizeof(buf) && ReadProcessMemory(GetCurrentProcess(), (const void*)(uintptr_t)at, buf, n, &got) && got == n;
	if (read && memcmp(buf, code, n) == 0)
		return true;
	char hex[3 * 16 + 1] = "";
	for (size_t i = 0; read && i < n; i++)
		snprintf(hex + 3 * i, sizeof(hex) - 3 * i, "%02X ", buf[i]);
	LogWarn("Time of day: the game's code at %08lX isn't what the control expects (%s).", at, read ? hex : "can't be read");
	return false;
}

bool Available()
{
	if (g_available < 0)
	{
		g_available = Matches(kHourGetterAt, kHourGetter, sizeof(kHourGetter)) && Matches(kPausedGetterAt, kPausedGetter, sizeof(kPausedGetter));
		if (!g_available)
			LogWarn("Time of day: this game build isn't the one the time of day control knows; it is off.");
		else
			LogInfo("Time of day: game code recognised; the control is working.");
	}
	return g_available != 0;
}

bool ReadHour(float& h)
{
	SIZE_T got = 0;
	return ReadProcessMemory(GetCurrentProcess(), (const void*)(uintptr_t)kHour, &h, sizeof(h), &got) && got == sizeof(h) && h == h;
}

void WriteHour(float h)
{
	SIZE_T done = 0;
	WriteProcessMemory(GetCurrentProcess(), (void*)(uintptr_t)kHour, &h, sizeof(h), &done);
}

bool ReadPaused(bool& p)
{
	BYTE b = 0;
	SIZE_T got = 0;
	if (!ReadProcessMemory(GetCurrentProcess(), (const void*)(uintptr_t)kPaused, &b, 1, &got) || got != 1)
		return false;
	p = b != 0;
	return true;
}

float Wrap24(float h)
{
	h = fmodf(h, 24.0f);
	return h < 0 ? h + 24.0f : h;
}

bool ValidKey(int vk) { return vk > 0 && vk < 256; }

} // namespace

float TimeOfDay_Hour()
{
	float h = 0.0f;
	return Available() && ReadHour(h) && h >= 0.0f && h <= 24.0f ? h : -1.0f;
}

namespace
{

void PollKeys()
{
	const DWORD now = GetTickCount();
	const float dt = g_lastTick ? (float)(now - g_lastTick) / 1000.0f : 0.0f;
	g_lastTick = now;

	const bool toggle = ValidKey(g_toggleKey) && MenuKeyHeld(g_toggleKey);
	if (toggle && !g_toggleWas)
	{
		// Day unless the forced hour is already the day one: the first press always gives day.
		const bool toNight = g_forced && fabsf(g_forcedHour - g_dayHour) < 0.01f;
		g_forced = true;
		g_forcedHour = toNight ? g_nightHour : g_dayHour;
		LogInfo("Time of day: forced to %s (%.2f).", toNight ? "night" : "day", (double)g_forcedHour);
	}
	g_toggleWas = toggle;

	// Held: the hour moves g_scrubRate hours a second, from the game's own hour on the first press.
	const int dir = (ValidKey(g_forwardKey) && MenuKeyHeld(g_forwardKey) ? 1 : 0) - (ValidKey(g_backKey) && MenuKeyHeld(g_backKey) ? 1 : 0);
	if (dir != 0)
	{
		if (!g_forced)
		{
			float h = 12.0f;
			ReadHour(h);
			g_forcedHour = h;
			g_forced = true;
		}
		g_forcedHour = Wrap24(g_forcedHour + dir * g_scrubRate * (dt < 0.1f ? dt : 0.1f));
	}
}

void DrawLine(IDirect3DDevice9* dev, const char* text, D3DCOLOR colour);

void Draw(IDirect3DDevice9* dev, float hour, bool paused, bool pausedKnown)
{
	const int minutes = (int)(Wrap24(hour) * 60.0f + 0.5f) % (24 * 60);
	// The key names in the help text follow the ini.
	char text[160], keys[96];
	auto name = [](int vk, char* buf, size_t n) {
		if (vk >= VK_F1 && vk <= VK_F24)
			snprintf(buf, n, "F%d", vk - VK_F1 + 1);
		else if (vk == VK_OEM_4)
			snprintf(buf, n, "[");
		else if (vk == VK_OEM_6)
			snprintf(buf, n, "]");
		else if ((vk >= '0' && vk <= '9') || (vk >= 'A' && vk <= 'Z'))
			snprintf(buf, n, "%c", vk);
		else
			snprintf(buf, n, "0x%02X", vk);
	};
	char t[16] = "-", b[16] = "-", f[16] = "-";
	if (ValidKey(g_toggleKey))
		name(g_toggleKey, t, sizeof(t));
	if (ValidKey(g_backKey))
		name(g_backKey, b, sizeof(b));
	if (ValidKey(g_forwardKey))
		name(g_forwardKey, f, sizeof(f));
	snprintf(keys, sizeof(keys), "%s day/night, hold %s %s to move", t, b, f);
	snprintf(text, sizeof(text), "Time of day %02d:%02d  %s  (%s)", minutes / 60, minutes % 60,
			 g_forced ? "forced" : (!pausedKnown ? "game" : paused ? "game, paused" : "game, running"), keys);

	DrawLine(dev, text, D3DCOLOR_XRGB(120, 220, 255));
}

void DrawLine(IDirect3DDevice9* dev, const char* text, D3DCOLOR colour)
{
	BackBufferOverlay o(dev);
	if (!o.Ok())
		return;
	UINT height = o.Height() / 45;
	if (!g_font.Ensure(dev, height < 14 ? 14 : height) || !o.Begin())
		return;
	const int h = (int)g_font.Height(), y = (int)o.Height() - 2 * h;
	const DWORD fmt = DT_LEFT | DT_TOP | DT_NOCLIP | DT_SINGLELINE;
	g_font.Draw(text, { h / 2 + 1, y + 1, (int)o.Width(), y + 2 * h }, fmt, D3DCOLOR_ARGB(220, 0, 0, 0));
	g_font.Draw(text, { h / 2, y, (int)o.Width(), y + 2 * h }, fmt, colour);
}

} // namespace

void TimeOfDay_Init()
{
	g_on = IniInt("Debug", "TimeOfDay", 0) != 0;
	if (!g_on)
	{
		LogInfo("Time of day control off ([Debug] TimeOfDay=0 or missing in %s).", IniPath());
		return;
	}
	g_toggleKey = IniInt("Debug", "TimeOfDayToggleKey", VK_F8);
	g_backKey = IniInt("Debug", "TimeOfDayBackKey", VK_OEM_4);
	g_forwardKey = IniInt("Debug", "TimeOfDayForwardKey", VK_OEM_6);
	g_dayHour = Wrap24(IniFloat("Debug", "TimeOfDayDayHour", 12.0f));
	g_nightHour = Wrap24(IniFloat("Debug", "TimeOfDayNightHour", 0.0f));
	g_scrubRate = IniFloat("Debug", "TimeOfDayHoursPerSecond", 2.0f);
	if (!(g_scrubRate > 0.0f))
		g_scrubRate = 2.0f;
	LogInfo("Time of day control on: key 0x%02X day (%.2f) / night (%.2f), keys 0x%02X / 0x%02X move %.2f hours a second.", g_toggleKey,
			(double)g_dayHour, (double)g_nightHour, g_backKey, g_forwardKey, (double)g_scrubRate);
}

void TimeOfDay_OnPresent(IDirect3DDevice9* dev)
{
	if (!g_on)
		return;
	if (!Available())
	{
		// Said on screen, so "nothing happens" can't be mistaken for the ini not being read.
		if (dev)
			DrawLine(dev, "Time of day control: not available for this game build (see AC2ShadowOverhaul.log)", D3DCOLOR_XRGB(255, 80, 80));
		return;
	}
	PollKeys();
	if (g_forced)
		WriteHour(g_forcedHour);
	float hour = g_forcedHour;
	if (!g_forced && !ReadHour(hour))
	{
		if (dev)
			DrawLine(dev, "Time of day control: the game's hour can't be read", D3DCOLOR_XRGB(255, 80, 80));
		return;
	}
	bool paused = false;
	const bool pausedKnown = ReadPaused(paused);
	if (dev)
		Draw(dev, hour, paused, pausedKnown);
}

void TimeOfDay_OnLostDevice() { g_font.OnLostDevice(); }
void TimeOfDay_OnResetDevice() { g_font.OnResetDevice(); }
void TimeOfDay_OnDeviceDestroyed() { g_font.Release(); }

} // namespace core
