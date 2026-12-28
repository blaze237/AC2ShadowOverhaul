// In-game menu: live tuning of the shadow settings, ambient occlusion and contact shadows.
//
// Opened from the main menu ([Menu] MainMenuKey, default F1). Left / Right change the
// selected setting: scales by 0.5, whole-number settings by 1, on/off settings switch. The keys, drawing and saving are the shared menu engine's (core/menu.h).

#include "common.h"
#include "softshadows.h"
#include "ao.h"
#include "core/menu.h"
#include "core/gputimer.h"
#include "core/reversez.h"
#include <d3d9.h>
#include <stdio.h>

namespace
{

enum
{
	ITEM_DISTANCE,
	ITEM_SPLIT,
	ITEM_CASTER,
	ITEM_DRAW,
	ITEM_SOFT_WIDTH,
	ITEM_AO_MODE,
	ITEM_AO_RADIUS,
	ITEM_AO_STRENGTH,
	ITEM_CS_ON,
	ITEM_CS_LENGTH,
	ITEM_CS_STRENGTH,
	ITEM_NORMALS,
	ITEM_CH_ON,
	ITEM_CH_SCALE,
	ITEM_CH_MIN,
	ITEM_CH_MAX,
	ITEM_REVERSE_Z,
	ITEM_ALL_ON,     // master switch for every effect; not saved
	ITEM_FRAME_DUMP, // writes a frame dump ([Debug] FrameDump=1 only); not a setting
	ITEM_COUNT
};
// The last field: listed in advanced mode only.
const core::MenuItem kItems[ITEM_COUNT] = {
	{ "Shadow distance", "Shadows", "ShadowDistanceScale", true },
	{ "Cascade splits", "Shadows", "ShadowCascadeSplitScale", true, true },
	{ "Caster distance", "Shadows", "ShadowCasterDistanceScale", true, true },
	{ "Detail draw distance", "Shadows", "DetailDrawDistanceScale", true },
	{ "Soft shadow width", "SoftShadows", "FilterWidth", true },
	{ "Ambient occlusion", "AmbientOcclusion", "DebugView", true }, // StartEnabled too (AfterSave)
	{ "AO radius", "AmbientOcclusion", "Radius", true, true },
	{ "AO strength", "AmbientOcclusion", "Strength", true },
	{ "Contact shadows", "ContactShadows", "StartEnabled", true },
	{ "Contact shadow length", "ContactShadows", "Length", true, true },
	{ "Contact shadow strength", "ContactShadows", "Strength", true, true },
	{ "Shading normals", "AmbientOcclusion", "ShadingNormals", true, true },
	{ "Contact hardening", "SoftShadows", "ContactHardening", true, true },
	{ "Hardening penumbra", "SoftShadows", "PenumbraScale", true, true },
	{ "Hardening min width", "SoftShadows", "MinWidth", true, true },
	{ "Hardening max width", "SoftShadows", "MaxWidth", true, true },
	{ "Precise far depth", "DepthBuffer", "StartEnabled", true, true },
	{ "All shadow effects", nullptr, nullptr, true, true },
	{ "Frame dump", nullptr, nullptr, false },
};
const core::MenuDef kDef = { core::MENU_SHADOWS, "AC2 Shadow Overhaul - Shadows & AO", "Shadow menu", "Shadows & AO settings", kItems, ITEM_COUNT,
	true, true };

// Soft shadow width as the menu shows it: 0 = off (the game's own filter), else 1..4.
int SoftWidth() { return SoftShadows_Active() ? SoftShadows_LiveWidth() : 0; }

// Ambient occlusion menu modes: off, on, then the debug views (AO, the indirect light buffer, contact
// shadows, the sun light buffer).
const char* const kAoModes[] = { "OFF", "ON", "show AO only", "show indirect light", "show contact shadows only", "show sun light" };
int AoMode() { return AO_View() ? AO_View() + 1 : AO_Active() ? 1 : 0; }

// "All effects": off switches the distance tweaks, soft shadows, AO (and its debug view) and contact
// shadows off together, for before/after comparisons; on puts back whatever was on before.
bool g_allOn = true;
struct
{
	bool tweaks, soft, ao, cs, reverseZ;
	int view;
} g_allSaved;

void SetAllOn(bool on)
{
	if (on == g_allOn)
		return;
	g_allOn = on;
	if (!on)
	{
		g_allSaved = { Shadows_TweaksOn(), SoftShadows_Active(), AO_Active(), CS_Active(), core::ReverseZ_On(), AO_View() };
		if (Shadows_Installed())
			Shadows_SetTweaksOn(false);
		SoftShadows_SetActive(false);
		core::ReverseZ_SetOn(false);
		if (AO_Enabled())
		{
			AO_SetView(0);
			AO_SetOn(false);
			CS_SetOn(false);
		}
	}
	else
	{
		// Only switch back on what was on before: anything the user switched on in the menu while
		// everything was off stays on (the snapshot is older than that edit, so it mustn't win).
		if (Shadows_Installed() && g_allSaved.tweaks)
			Shadows_SetTweaksOn(true);
		if (g_allSaved.reverseZ)
			core::ReverseZ_SetOn(true);
		if (g_allSaved.soft)
			SoftShadows_SetActive(true);
		if (AO_Enabled())
		{
			if (g_allSaved.ao)
				AO_SetOn(true);
			if (!AO_View())
				AO_SetView(g_allSaved.view);
			if (g_allSaved.cs)
				CS_SetOn(true);
		}
	}
}

class ShadowMenu : public core::Menu
{
public:
	ShadowMenu() : Menu(kDef) {}

protected:
	// The frame dump entry only when [Debug] FrameDump=1.
	int Count() const override { return FrameDump_Available() ? ITEM_COUNT : ITEM_COUNT - 1; }

	bool ListedInSimple(int item) const override { return item == ITEM_ALL_ON && !g_allOn; } // off: so it can be switched back on

	void IniValue(int item, char* buf, size_t n) override
	{
		switch (item)
		{
		case ITEM_DISTANCE:
		case ITEM_SPLIT:
		case ITEM_CASTER:
		case ITEM_DRAW:
			snprintf(buf, n, "%.1f", Shadows_GetSetting(item));
			break;
		case ITEM_SOFT_WIDTH:
			snprintf(buf, n, "%d", SoftWidth());
			break;
		case ITEM_AO_MODE:
			snprintf(buf, n, "%d", AO_View());
			break;
		case ITEM_AO_RADIUS:
			snprintf(buf, n, "%.2f", AO_Radius());
			break;
		case ITEM_AO_STRENGTH:
			snprintf(buf, n, "%.2f", AO_Strength());
			break;
		case ITEM_CS_ON:
			snprintf(buf, n, "%d", CS_Active() ? 1 : 0);
			break;
		case ITEM_CS_LENGTH:
			snprintf(buf, n, "%.2f", CS_Length());
			break;
		case ITEM_CS_STRENGTH:
			snprintf(buf, n, "%.2f", CS_Strength());
			break;
		case ITEM_NORMALS:
			snprintf(buf, n, "%d", AO_ShadingNormals() ? 1 : 0);
			break;
		case ITEM_CH_ON:
			snprintf(buf, n, "%d", SoftShadows_ContactHardening() ? 1 : 0);
			break;
		case ITEM_CH_SCALE:
			snprintf(buf, n, "%.3f", SoftShadows_Pcss().penumbraScale);
			break;
		case ITEM_CH_MIN:
			snprintf(buf, n, "%.2f", SoftShadows_Pcss().minWidth);
			break;
		case ITEM_CH_MAX:
			snprintf(buf, n, "%.2f", SoftShadows_Pcss().maxWidth);
			break;
		case ITEM_REVERSE_Z:
			snprintf(buf, n, "%d", core::ReverseZ_On() ? 1 : 0);
			break;
		default:
			buf[0] = 0;
			break;
		}
	}

	void AfterSave(int item) override
	{
		if (item == ITEM_AO_MODE)
			IniWrite("AmbientOcclusion", "StartEnabled", AO_Active() ? "1" : "0");
	}

	void Format(int item, char* buf, size_t n) override
	{
		switch (item)
		{
		case ITEM_DISTANCE:
		case ITEM_SPLIT:
		case ITEM_CASTER:
		case ITEM_DRAW:
			if (!Shadows_Installed())
				snprintf(buf, n, "n/a");
			else
				snprintf(buf, n, "x%.1f", Shadows_GetSetting(item));
			break;
		case ITEM_SOFT_WIDTH:
			if (SoftWidth() && SoftShadows_ContactHardening())
				snprintf(buf, n, "%d (contact hardening sets it)", SoftWidth());
			else if (SoftWidth())
				snprintf(buf, n, "%d (%d taps)", SoftWidth(), (SoftWidth() + 1) * (SoftWidth() + 1));
			else
				snprintf(buf, n, "OFF (game's filter)");
			break;
		case ITEM_AO_MODE:
			snprintf(buf, n, "%s", !AO_Configured() ? "n/a (Enabled=0)" : kAoModes[AoMode()]);
			break;
		case ITEM_AO_RADIUS:
			snprintf(buf, n, AO_Configured() ? "%.2f m" : "n/a (Enabled=0)", AO_Radius());
			break;
		case ITEM_AO_STRENGTH:
			snprintf(buf, n, AO_Configured() ? "%.2f" : "n/a (Enabled=0)", AO_Strength());
			break;
		case ITEM_CS_ON:
			snprintf(buf, n, "%s", !CS_Configured() ? "n/a (Enabled=0)" : CS_Active() ? "ON" : "OFF");
			break;
		case ITEM_CS_LENGTH:
			snprintf(buf, n, CS_Configured() ? "%.2f m" : "n/a (Enabled=0)", CS_Length());
			break;
		case ITEM_CS_STRENGTH:
			snprintf(buf, n, CS_Configured() ? "%.2f" : "n/a (Enabled=0)", CS_Strength());
			break;
		case ITEM_NORMALS:
			// For AO, contact shadows and SSGI: n/a only with all three off in the ini.
			snprintf(buf, n, "%s", !AO_Outputs() ? "n/a (AO, contact shadows, SSGI off)" : AO_ShadingNormals() ? "ON (the surfaces')" : "OFF (from depth)");
			break;
		case ITEM_CH_ON:
			snprintf(buf, n, "%s", !SoftShadows_ContactHardening() ? "OFF" : SoftWidth() ? "ON" : "ON (soft shadows off)");
			break;
		case ITEM_CH_SCALE:
			snprintf(buf, n, "%.3f m per m", SoftShadows_Pcss().penumbraScale);
			break;
		case ITEM_CH_MIN:
			snprintf(buf, n, "%.2f texels", SoftShadows_Pcss().minWidth);
			break;
		case ITEM_CH_MAX:
			snprintf(buf, n, "%.2f texels", SoftShadows_Pcss().maxWidth);
			break;
		case ITEM_REVERSE_Z:
			snprintf(buf, n, "%s", core::ReverseZ_Status());
			break;
		case ITEM_ALL_ON:
			snprintf(buf, n, "%s", g_allOn ? "ON" : "OFF (vanilla)");
			break;
		default:
			snprintf(buf, n, "%s", FrameDump_Busy() ? "writing..." : "Right writes one");
			break;
		}
	}

	// AO's and contact shadows' own settings do nothing (and aren't read from the ini) with Enabled=0:
	// changing them here would save over what the ini has.
	bool Change(int item, int dir) override
	{
		switch (item)
		{
		case ITEM_DISTANCE:
		case ITEM_SPLIT:
		case ITEM_CASTER:
		case ITEM_DRAW:
		{
			if (!Shadows_Installed())
				return false;
			float v = Shadows_GetSetting(item) + 0.5f * dir;
			v = v < 0.5f ? 0.5f : v > 20.0f ? 20.0f : v;
			Shadows_SetSetting(item, v);
			return true;
		}
		case ITEM_SOFT_WIDTH:
		{
			int w = SoftWidth() + dir;
			w = w < 0 ? 0 : w > 4 ? 4 : w;
			SoftShadows_SetActive(w > 0);
			if (w > 0)
				SoftShadows_SetLiveWidth(w);
			return true;
		}
		case ITEM_AO_MODE:
		{
			if (!AO_Configured())
				return false;
			int mode = AoMode() + dir;
			const int last = core::Menu_Advanced() ? 5 : 1; // the debug views: advanced mode only
			mode = mode < 0 ? 0 : mode > last ? last : mode;
			AO_SetOn(mode >= 1);
			AO_SetView(mode >= 2 ? mode - 1 : 0);
			return true;
		}
		case ITEM_AO_RADIUS:
			if (!AO_Configured())
				return false;
			AO_SetRadius(AO_Radius() + 0.25f * dir);
			return true;
		case ITEM_AO_STRENGTH:
			if (!AO_Configured())
				return false;
			AO_SetStrength(AO_Strength() + 0.25f * dir);
			return true;
		case ITEM_CS_ON:
			if (!CS_Configured())
				return false;
			CS_SetOn(dir > 0);
			return true;
		case ITEM_CS_LENGTH:
			if (!CS_Configured())
				return false;
			// 0.05 m steps up to half a metre, 0.25 m above
			CS_SetLength(CS_Length() + ((dir > 0 ? CS_Length() < 0.499f : CS_Length() < 0.501f) ? 0.05f : 0.25f) * dir);
			return true;
		case ITEM_CS_STRENGTH:
			if (!CS_Configured())
				return false;
			CS_SetStrength(CS_Strength() + 0.1f * dir);
			return true;
		case ITEM_NORMALS:
			if (!AO_Outputs())
				return false;
			AO_SetShadingNormals(dir > 0);
			return true;
		case ITEM_CH_ON:
			SoftShadows_SetContactHardening(dir > 0);
			return true;
		case ITEM_CH_SCALE:
		case ITEM_CH_MIN:
		case ITEM_CH_MAX:
		{
			// Penumbra: 0.005 steps up to 0.05, 0.01 above; widths: quarter texels.
			SoftShadowsPcss p = SoftShadows_Pcss();
			if (item == ITEM_CH_SCALE)
				p.penumbraScale += ((dir > 0 ? p.penumbraScale < 0.0499f : p.penumbraScale < 0.0501f) ? 0.005f : 0.01f) * dir;
			else
				(item == ITEM_CH_MIN ? p.minWidth : p.maxWidth) += 0.25f * dir;
			SoftShadows_SetPcss(p);
			return true;
		}
		case ITEM_REVERSE_Z:
			if (!core::ReverseZ_Configured())
				return false;
			core::ReverseZ_SetOn(dir > 0);
			return true;
		case ITEM_ALL_ON:
			Flush(); // unsaved changes: the values as set, not as the switch leaves them
			SetAllOn(dir > 0);
			return true;
		default: // frame dump: Right writes one (not a setting, nothing to log or save)
			if (dir > 0)
			{
				LogInfo("Menu: frame dump requested.");
				FrameDump_Request();
			}
			return false;
		}
	}
};

ShadowMenu g_menu;

} // namespace

// ---- Init --------------------------------------------------------------------------------------

bool Tuning_Enabled() { return g_menu.Enabled(); }

void Tuning_OnPresent(IDirect3DDevice9* dev) { g_menu.OnPresent(dev); }

void Tuning_Flush() { g_menu.Flush(); }

bool Tuning_Init()
{
	if (!g_menu.Init())
		return false;
	if (IniInt("Menu", "StartVisible", 0) != 0)
		g_menu.Show();
	SoftShadows_SetMenuVariants(true);
	return true;
}

void Tuning_SetAllOn(bool on) { SetAllOn(on); }
bool Tuning_AllOn() { return g_allOn; }
