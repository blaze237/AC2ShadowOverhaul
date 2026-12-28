// In-game settings menu (opened from the main menu), with a status line. Changes apply at once.
// The keys, drawing and saving are the shared menu engine's (core/menu.h).
#include "menu.h"
#include "common.h"
#include "taa.h"
#include "core/menu.h"
#include <d3d9.h>
#include <stdio.h>
#include <math.h>

namespace taa
{

enum
{
	ITEM_ON,
	ITEM_SHARPNESS,
	ITEM_OVERSHOOT,
	ITEM_FEEDBACK,
	ITEM_MOTION_FEEDBACK,
	ITEM_MOTION_SHARPNESS,
	ITEM_MOTION_PIXELS,
	ITEM_SHARP_EDGES,
	ITEM_MIP_BIAS,
	ITEM_JITTER,
	ITEM_CLIP,
	ITEM_DEPTH_TOL,
	ITEM_ASSIST,
	ITEM_WATER,
	ITEM_DEBUG,
	ITEM_COUNT
};

namespace
{

// The last field: listed in advanced mode only.
const core::MenuItem kItems[ITEM_COUNT] = {
	{ "TAA", "TAA", "StartEnabled", true },
	{ "Sharpness", "TAA", "Sharpness", true },
	{ "Sharpen overshoot (halos)", "TAA", "SharpenOvershoot", true, true },
	{ "Feedback (smoothness)", "TAA", "Feedback", true, true },
	{ "Feedback in motion", "TAA", "MotionFeedback", true, true },
	{ "Sharpness in motion", "TAA", "MotionSharpness", true },
	{ "Fast motion (px/frame)", "TAA", "MotionPixels", true, true },
	{ "Sharp history at edges", "TAA", "SharpEdgeHistory", true, true },
	{ "Texture mip bias", "TAA", "MipBias", true, true },
	{ "Jitter size", "TAA", "JitterScale", true, true },
	{ "Clip box", "TAA", "ClipBox", true, true },
	{ "Depth tolerance", "TAA", "DepthTolerance", true, true },
	{ "Average the fog's noise", "TAA", "AssistEffects", true, true },
	{ "Water response", "TAA", "WaterResponse", true, true },
	{ "Debug view", "TAA", "DebugView", true, true },
};
// Saves aren't logged (each change is).
const core::MenuDef kDef = { core::MENU_TAA, "AC2 Shadow Overhaul - TAA", "TAA menu", "TAA settings", kItems, ITEM_COUNT, false, false };
const float kStep[ITEM_COUNT] = { 0, 0.05f, 0.05f, 0.01f, 0.01f, 0.05f, 1.0f, 0, 0.1f, 0.1f, 0.05f, 0.005f, 0, 0.05f, 0 };
const char* const kDebugViews[] = { "off", "history source", "motion", "water mask" };

float* FloatOf(TaaSettings& t, int item)
{
	switch (item)
	{
	case ITEM_SHARPNESS: return &t.sharpness;
	case ITEM_OVERSHOOT: return &t.sharpenOvershoot;
	case ITEM_FEEDBACK: return &t.feedback;
	case ITEM_MOTION_FEEDBACK: return &t.motionFeedback;
	case ITEM_MOTION_SHARPNESS: return &t.motionSharpness;
	case ITEM_MOTION_PIXELS: return &t.motionPixels;
	case ITEM_MIP_BIAS: return &t.mipBias;
	case ITEM_JITTER: return &t.jitterScale;
	case ITEM_CLIP: return &t.clipBox;
	case ITEM_DEPTH_TOL: return &t.depthTolerance;
	case ITEM_WATER: return &t.waterResponse;
	}
	return nullptr;
}

bool IsSwitch(int item) { return item == ITEM_ON || item == ITEM_ASSIST || item == ITEM_SHARP_EDGES; }

bool& SwitchOf(TaaSettings& t, int item) { return item == ITEM_ON ? t.on : item == ITEM_ASSIST ? t.assist : t.sharpEdgeHistory; }

class TaaMenu : public core::Menu
{
public:
	TaaMenu() : Menu(kDef) {}

protected:
	bool ListedInSimple(int item) const override { return item == ITEM_DEBUG && Taa_GetSettings().debugView != 0; } // on: so it can be switched off

	void Format(int item, char* buf, size_t n) override
	{
		TaaSettings t = Taa_GetSettings();
		if (IsSwitch(item))
			snprintf(buf, n, "%s", SwitchOf(t, item) ? "ON" : "OFF");
		else if (item == ITEM_DEBUG)
			snprintf(buf, n, "%s", kDebugViews[t.debugView]);
		else
			snprintf(buf, n, item == ITEM_DEPTH_TOL ? "%.3f" : item == ITEM_MOTION_PIXELS ? "%.0f" : "%.2f", *FloatOf(t, item));
	}

	// Ini text for an item (what Format shows, but plain numbers).
	void IniValue(int item, char* buf, size_t n) override
	{
		TaaSettings t = Taa_GetSettings();
		if (IsSwitch(item))
			snprintf(buf, n, "%d", SwitchOf(t, item) ? 1 : 0);
		else if (item == ITEM_DEBUG)
			snprintf(buf, n, "%d", t.debugView);
		else
			snprintf(buf, n, item == ITEM_DEPTH_TOL ? "%.3f" : item == ITEM_MOTION_PIXELS ? "%.0f" : "%.2f", *FloatOf(t, item));
	}

	bool Change(int item, int dir) override
	{
		TaaSettings t = Taa_GetSettings();
		if (IsSwitch(item))
			SwitchOf(t, item) = dir > 0;
		else if (item == ITEM_DEBUG)
			t.debugView = (t.debugView + dir + 4) % 4;
		else
		{
			float* v = FloatOf(t, item);
			*v = roundf((*v + dir * kStep[item]) / kStep[item]) * kStep[item]; // stay on the step grid
		}
		Taa_SetSettings(t); // clamps; Format then shows the clamped value
		return true;
	}

	bool Status(char* buf, size_t n) override
	{
		snprintf(buf, n, "%s", Taa_Status());
		return true;
	}
};

} // namespace

static TaaMenu g_menu;

void Menu_OnPresent(IDirect3DDevice9* dev) { g_menu.OnPresent(dev); }

void Menu_Flush() { g_menu.Flush(); }

void Menu_Init() { g_menu.Init(); }

} // namespace taa
