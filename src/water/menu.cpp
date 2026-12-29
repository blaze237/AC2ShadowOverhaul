// In-game water menu (opened from the main menu), with a status line. Changes apply at once.
// The keys, drawing and saving are the shared menu engine's (core/menu.h).
//
// The settings are the current location's (water.h): item 2 shows which, and Left / Right on it
// choose another location's to see and change (until the next start, or back past "auto"). Changes
// are saved in that location's section, [Water.<location>]; the on/off switch and the debug view in
// [Water].
#include "menu.h"
#include "water.h"
#include "core/menu.h"
#include "core/location.h"
#include <stdio.h>
#include <math.h>
#include <string.h>

namespace water
{

enum
{
	ITEM_ON,
	ITEM_LOCATION,
	ITEM_STRENGTH,
	ITEM_DEPTH,
	ITEM_RIPPLE_DEPTH,
	ITEM_SIZE,
	ITEM_SPEED,
	ITEM_DIRECTION,
	ITEM_CLARITY,
	ITEM_REFRACTION,
	ITEM_REFLECTION,
	ITEM_GLINTS,
	ITEM_FOAM,
	ITEM_CAUSTICS,
	ITEM_CAUSTICS_RES,
	ITEM_CAUSTICS_SHADE,
	ITEM_CAUSTICS_SIZE,
	ITEM_NIGHT,
	ITEM_NIGHT_REFL,
	ITEM_TINT_R,
	ITEM_TINT_G,
	ITEM_TINT_B,
	ITEM_SATURATION,
	ITEM_BRIGHTNESS,
	ITEM_SSR,
	ITEM_SSR_RES,
	ITEM_REFL_STRENGTH,
	ITEM_WAVE_FRESNEL,
	ITEM_FRESNEL_FAR,
	ITEM_FRESNEL_DIST,
	ITEM_FRESNEL_CURVE,
	ITEM_DEBUG,
	ITEM_COUNT
};

namespace
{

// The last field: listed in advanced mode only.
const core::MenuItem kItems[ITEM_COUNT] = {
	{ "Water", "Water", "StartEnabled", false },
	{ "Settings for", nullptr, nullptr, false, true },
	{ "Wave strength", "Water", "WaveStrength", true },
	{ "Wave depth (3D)", "Water", "WaveDepth", true },
	{ "Ripple depth (3D)", "Water", "RippleDepth", true, true },
	{ "Wave size", "Water", "WaveSize", true },
	{ "Wave speed", "Water", "WaveSpeed", true },
	{ "Wind direction", "Water", "WindDirection", true },
	{ "Clarity", "Water", "Clarity", true },
	{ "Refraction", "Water", "Refraction", true },
	{ "Reflection distortion", "Water", "ReflectionDistortion", true },
	{ "Sun glints", "Water", "SunGlints", true },
	{ "Shore foam", "Water", "ShoreFoam", true },
	{ "Caustics", "Water", "Caustics", true },
	{ "Caustics resolution", "Water", "CausticsResolution", false, true },
	{ "Caustics in shade", "Water", "CausticsInShade", true, true },
	{ "Caustics size", "Water", "CausticsSize", true, true },
	{ "Night brightness", "Water", "NightBrightness", true },
	{ "Night reflections", "Water", "NightReflections", true },
	{ "Tint red", "Water", "TintRed", true },
	{ "Tint green", "Water", "TintGreen", true },
	{ "Tint blue", "Water", "TintBlue", true },
	{ "Saturation", "Water", "Saturation", true },
	{ "Brightness", "Water", "Brightness", true },
	{ "Screen-space reflections", "Water", "ScreenSpaceReflections", true },
	{ "Reflection resolution", "Water", "ReflectionResolution", false },
	{ "Reflection strength", "Water", "ReflectionStrength", true },
	{ "Wave Fresnel (near)", "Water", "WaveFresnel", true },
	{ "Wave Fresnel far", "Water", "WaveFresnelFar", true, true },
	{ "Wave Fresnel far at", "Water", "WaveFresnelDistance", true, true },
	{ "Wave Fresnel curve", "Water", "WaveFresnelCurve", true, true },
	{ "Debug view", "Water", "DebugView", false, true },
};
const core::MenuDef kDef = { core::MENU_WATER, "AC2 Shadow Overhaul - Water", "Water menu", "Water settings", kItems, ITEM_COUNT, false,
	false };

float* FloatOf(WaterSettings& s, int item)
{
	switch (item)
	{
	case ITEM_STRENGTH: return &s.waveStrength;
	case ITEM_DEPTH: return &s.waveDepth;
	case ITEM_RIPPLE_DEPTH: return &s.rippleDepth;
	case ITEM_SIZE: return &s.waveSize;
	case ITEM_SPEED: return &s.waveSpeed;
	case ITEM_DIRECTION: return &s.windDirection;
	case ITEM_CLARITY: return &s.clarity;
	case ITEM_REFRACTION: return &s.refraction;
	case ITEM_REFLECTION: return &s.reflectionDistortion;
	case ITEM_GLINTS: return &s.sunGlints;
	case ITEM_FOAM: return &s.shoreFoam;
	case ITEM_CAUSTICS: return &s.caustics;
	case ITEM_CAUSTICS_SHADE: return &s.causticsShade;
	case ITEM_CAUSTICS_SIZE: return &s.causticsSize;
	case ITEM_NIGHT: return &s.nightBrightness;
	case ITEM_NIGHT_REFL: return &s.nightReflections;
	case ITEM_TINT_R: return &s.tint[0];
	case ITEM_TINT_G: return &s.tint[1];
	case ITEM_TINT_B: return &s.tint[2];
	case ITEM_SATURATION: return &s.saturation;
	case ITEM_BRIGHTNESS: return &s.brightness;
	case ITEM_SSR: return &s.ssr;
	case ITEM_REFL_STRENGTH: return &s.reflectionStrength;
	case ITEM_WAVE_FRESNEL: return &s.waveFresnel;
	case ITEM_FRESNEL_FAR: return &s.waveFresnelFar;
	case ITEM_FRESNEL_DIST: return &s.waveFresnelDistance;
	case ITEM_FRESNEL_CURVE: return &s.waveFresnelCurve;
	}
	return nullptr;
}

int* DivisorOf(WaterSettings& s, int item) { return item == ITEM_CAUSTICS_RES ? &s.causticsDivisor : &s.ssrDivisor; }

float StepOf(int item)
{
	switch (item)
	{
	case ITEM_DIRECTION: return 15.0f;
	case ITEM_FRESNEL_DIST: return 10.0f;
	case ITEM_FRESNEL_FAR: return 0.05f;
	case ITEM_FRESNEL_CURVE: return 0.25f;
	case ITEM_CLARITY: return 0.25f;
	case ITEM_CAUSTICS_SIZE:
	case ITEM_SIZE: return 0.05f;
	case ITEM_TINT_R:
	case ITEM_TINT_G:
	case ITEM_TINT_B: return 0.05f;
	}
	return 0.1f;
}

bool PerLocation(int item) { return item != ITEM_ON && item != ITEM_LOCATION && item != ITEM_DEBUG; }

class WaterMenu : public core::Menu
{
public:
	WaterMenu() : Menu(kDef) {}

	// Unsaved changes go to the location they were made for, before the settings in use change.
	void SyncLocation()
	{
		const int loc = Water_Location();
		if (loc == m_loc)
			return;
		Flush();
		m_loc = loc;
	}

protected:
	// A debug view that is on, a location that was chosen: so they can be switched back.
	bool ListedInSimple(int item) const override
	{
		return (item == ITEM_DEBUG && Water_GetSettings().debugView != 0) || (item == ITEM_LOCATION && Water_LocationOverride() >= 0);
	}

	const char* SectionOf(int item) override
	{
		return PerLocation(item) ? LocationSection(m_loc) : Menu::SectionOf(item);
	}

	void Format(int item, char* buf, size_t n) override
	{
		WaterSettings s = Water_GetSettings();
		if (item == ITEM_LOCATION)
		{
			const int over = Water_LocationOverride();
			if (over >= 0)
				snprintf(buf, n, "%s (chosen; you are in %s)", core::LocationName(over), core::LocationName(Water_DetectedLocation()));
			else if (core::Location_Available())
				snprintf(buf, n, "%s (where you are)", core::LocationName(Water_Location()));
			else
				snprintf(buf, n, "%s (location unknown)", core::LocationName(Water_Location()));
		}
		else if (item == ITEM_ON)
			snprintf(buf, n, "%s", s.on ? "ON" : "OFF");
		else if (item == ITEM_SSR_RES || item == ITEM_CAUSTICS_RES)
		{
			const int divisor = *DivisorOf(s, item);
			snprintf(buf, n, "%s", divisor == 1 ? "full" : divisor == 2 ? "half" : "quarter");
		}
		else if (item == ITEM_FRESNEL_CURVE)
		{
			if (s.waveFresnelCurve <= 0.0f)
				snprintf(buf, n, "OFF (near value everywhere)");
			else
				snprintf(buf, n, "%.2f%s", (double)s.waveFresnelCurve, s.waveFresnelCurve == 1.0f ? " (linear)" : s.waveFresnelCurve > 1.0f ? " (rises late)" : " (rises early)");
		}
		else if ((item == ITEM_SSR && s.ssr <= 0.0f) || (item == ITEM_DEPTH && s.waveDepth <= 0.0f) || (item == ITEM_RIPPLE_DEPTH && s.rippleDepth <= 0.0f) || (item == ITEM_CAUSTICS && s.caustics <= 0.0f) || (item == ITEM_CAUSTICS_SHADE && s.causticsShade <= 0.0f))
			snprintf(buf, n, "off");
		else if (item == ITEM_DEBUG)
			snprintf(buf, n, "%s", Water_DebugViewName(s.debugView));
		else if (item == ITEM_DIRECTION)
			snprintf(buf, n, "%.0f deg", (double)s.windDirection);
		else if (item == ITEM_FRESNEL_DIST)
			snprintf(buf, n, "%.0f m", (double)s.waveFresnelDistance);
		else if (item == ITEM_CLARITY)
			snprintf(buf, n, "%.2f m", (double)s.clarity);
		else
			snprintf(buf, n, "%.2f", (double)*FloatOf(s, item));
	}

	void IniValue(int item, char* buf, size_t n) override
	{
		WaterSettings s = Water_GetSettingsFor(m_loc);
		if (item == ITEM_ON)
			snprintf(buf, n, "%d", s.on ? 1 : 0);
		else if (item == ITEM_DEBUG)
			snprintf(buf, n, "%d", s.debugView);
		else if (item == ITEM_SSR_RES || item == ITEM_CAUSTICS_RES)
			snprintf(buf, n, "%d", *DivisorOf(s, item));
		else if (item == ITEM_DIRECTION)
			snprintf(buf, n, "%.0f", (double)s.windDirection);
		else
			snprintf(buf, n, "%.2f", (double)*FloatOf(s, item));
	}

	bool Change(int item, int dir) override
	{
		if (item == ITEM_LOCATION)
		{
			// auto, then each location, then back to auto.
			int over = Water_LocationOverride() + dir;
			if (over < -1)
				over = core::LOC_COUNT - 1;
			else if (over >= core::LOC_COUNT)
				over = -1;
			Water_SetLocationOverride(over);
			SyncLocation();
			return true;
		}
		SyncLocation();
		WaterSettings s = Water_GetSettings();
		const WaterSettings before = s;
		if (item == ITEM_ON)
			s.on = dir > 0;
		else if (item == ITEM_DEBUG)
			s.debugView = (s.debugView + dir + kDebugViews) % kDebugViews;
		else if (item == ITEM_SSR_RES || item == ITEM_CAUSTICS_RES)
		{
			int* divisor = DivisorOf(s, item);
			*divisor = dir > 0 ? *divisor / 2 : *divisor * 2; // Right: finer
		}
		else
		{
			float* v = FloatOf(s, item);
			float step = StepOf(item);
			// Brightness goes down to 0.01: in hundredths below 0.1.
			if (item == ITEM_BRIGHTNESS && (*v < 0.0999f || (*v < 0.1001f && dir < 0)))
				step = 0.01f;
			// The depths go up to 10: in halves above 3.
			if ((item == ITEM_DEPTH || item == ITEM_RIPPLE_DEPTH) && (*v > 3.001f || (*v > 2.999f && dir > 0)))
				step = 0.5f;
			*v = roundf((*v + dir * step) / step) * step; // stay on the step grid
		}
		Water_SetSettings(s); // clamps (the direction wraps round)
		s = Water_GetSettings();
		return memcmp(&s, &before, sizeof(s)) != 0;
	}

	bool Status(char* buf, size_t n) override
	{
		snprintf(buf, n, "%s", Water_Status());
		return true;
	}

private:
	int m_loc = core::LOC_OTHER; // the location whose settings the menu changes (and saves)
};

} // namespace

static WaterMenu g_menu;

void Menu_OnPresent(IDirect3DDevice9* dev)
{
	g_menu.SyncLocation();
	g_menu.OnPresent(dev);
}

void Menu_Flush() { g_menu.Flush(); }

void Menu_Init() { g_menu.Init(); }

} // namespace water
