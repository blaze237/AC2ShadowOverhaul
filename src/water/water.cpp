// See water.h for the overview, shaders/water.hlsl for the shading.
#include "water.h"
#include "common.h"
#include "ao.h"
#include "shaders_gen.h"
#include "core/scene.h"
#include "core/fxpass.h"
#include "core/shaderinfo.h"
#include "core/gputimer.h"
#include "core/location.h"
#include "core/timeofday.h"
#include "waves.h"
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <string>
#include <unordered_map>
#include <vector>

namespace water
{

// ---- Settings ----------------------------------------------------------------------------------

static bool g_enabled = false;
static const WaterSettings kDefaults = { true, false, 1.0f, 1.0f, 1.0f, 0.0f, 1.0f, 45.0f, 2.5f, 1.0f, 1.0f, 1.0f, 0.3f, 1.0f, 0.5f, 4, 1.0f, 1.0f, 1.0f, { 1.0f, 1.0f, 1.0f }, 1.0f, 1.0f, 1.0f, 1, 1.0f, 0.3f, 0.3f, 200.0f, 0.0f, 0 };
// The settings in use now (the current location's, with the shared ones: CopyShared), and each location's.
static WaterSettings g_set = kDefaults;
static WaterSettings g_loc[core::LOC_COUNT];
static int g_curLoc = core::LOC_OTHER;

static float Clamp(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }
static int ClampI(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

bool Water_Enabled() { return g_enabled; }
bool Water_Active() { return g_enabled && g_set.on; }
WaterSettings Water_GetSettings() { return g_set; }
int Water_Location() { return g_curLoc; }

// The settings that are the same in every location, saved in [Water].
static void CopyShared(WaterSettings& to, const WaterSettings& from)
{
	to.on = from.on;
	to.inOther = from.inOther;
	to.causticsDivisor = from.causticsDivisor;
	to.ssrDivisor = from.ssrDivisor;
	to.debugView = from.debugView;
}

WaterSettings Water_GetSettingsFor(int loc)
{
	WaterSettings s = g_loc[ClampI(loc, 0, core::LOC_COUNT - 1)];
	CopyShared(s, g_set);
	return s;
}

// In a place that is none of the main locations, with inOther off: the game's water stays. Where the
// location can't be detected every place counts as Other, so there the setting does nothing (it would
// switch the water off everywhere).
static bool LeftToGameHere()
{
	return g_curLoc == core::LOC_OTHER && !g_set.inOther && core::Location_Available();
}

static volatile LONG g_wavesVersion = 1; // the wave tables are made again when it changes

static void Use(int loc)
{
	if (loc == g_curLoc)
		return;
	const WaterSettings before = g_set;
	g_curLoc = loc;
	g_set = Water_GetSettingsFor(loc);
	if (g_set.waveSize != before.waveSize || g_set.windDirection != before.windDirection)
		InterlockedIncrement(&g_wavesVersion);
	LogInfo("Water: using the %s settings.", core::LocationName(loc));
}

static void UpdateLocation() { Use(core::Location_Current()); }

static void Store(WaterSettings& out, const WaterSettings& s)
{
	out.on = s.on;
	out.inOther = s.inOther;
	out.waveSize = Clamp(s.waveSize, 0.25f, 4.0f);
	out.waveStrength = Clamp(s.waveStrength, 0.0f, 3.0f);
	out.waveDepth = Clamp(s.waveDepth, 0.0f, 10.0f);
	out.rippleDepth = Clamp(s.rippleDepth, 0.0f, 10.0f);
	out.waveSpeed = Clamp(s.waveSpeed, 0.0f, 3.0f);
	float dir = fmodf(s.windDirection, 360.0f);
	out.windDirection = dir < 0.0f ? dir + 360.0f : dir;
	out.clarity = Clamp(s.clarity, 0.25f, 20.0f);
	out.refraction = Clamp(s.refraction, 0.0f, 3.0f);
	out.reflectionDistortion = Clamp(s.reflectionDistortion, 0.0f, 3.0f);
	out.sunGlints = Clamp(s.sunGlints, 0.0f, 3.0f);
	out.shoreFoam = Clamp(s.shoreFoam, 0.0f, 1.0f);
	out.caustics = Clamp(s.caustics, 0.0f, 3.0f);
	out.causticsShade = Clamp(s.causticsShade, 0.0f, 1.0f);
	out.causticsSize = Clamp(s.causticsSize, 0.25f, 4.0f);
	out.nightBrightness = Clamp(s.nightBrightness, 0.0f, 4.0f);
	out.nightReflections = Clamp(s.nightReflections, 0.0f, 4.0f);
	for (int c = 0; c < 3; c++)
		out.tint[c] = Clamp(s.tint[c], 0.0f, 2.0f);
	out.saturation = Clamp(s.saturation, 0.0f, 4.0f);
	out.brightness = Clamp(s.brightness, 0.01f, 4.0f);
	out.ssr = Clamp(s.ssr, 0.0f, 1.0f);
	const auto divisor = [](int d) { return d <= 1 ? 1 : d == 2 ? 2 : 4; };
	out.ssrDivisor = divisor(s.ssrDivisor);
	out.causticsDivisor = divisor(s.causticsDivisor);
	out.reflectionStrength = Clamp(s.reflectionStrength, 0.0f, 10.0f);
	out.waveFresnel = Clamp(s.waveFresnel, 0.0f, 1.0f);
	out.waveFresnelFar = Clamp(s.waveFresnelFar, 0.0f, 1.0f);
	out.waveFresnelDistance = Clamp(s.waveFresnelDistance, 10.0f, 3000.0f);
	out.waveFresnelCurve = s.waveFresnelCurve < 0.125f ? 0.0f : Clamp(s.waveFresnelCurve, 0.25f, 8.0f); // 0: off
	out.debugView = ClampI(s.debugView, 0, kDebugViews - 1);
}

void Water_SetSettings(const WaterSettings& s)
{
	const WaterSettings before = g_set;
	Store(g_set, s);
	g_loc[g_curLoc] = g_set;
	if (g_set.waveSize != before.waveSize || g_set.windDirection != before.windDirection)
		InterlockedIncrement(&g_wavesVersion);
}

const char* Water_DebugViewName(int view)
{
	static const char* const kNames[kDebugViews] = { "off", "wave normals", "depths (r view ray, g water, b foam)", "under the surface",
		"reflection + glints", "screen-space reflections (magenta: none)", "which water draw (a colour each)", "caustics (grey: no change)",
		"what's under the water (stripes: magenta no depth, green faces away, red no sun, blue deep)",
		"wave relief (black low, white high, orange: no water there)" };
	return kNames[ClampI(view, 0, kDebugViews - 1)];
}

// The water made for each location: what differs from kDefaults there. "Other" is for the places outside
// the seven; where the location can't be detected Other stands for the whole game, and gets kDefaults.
static WaterSettings LocationDefaults(int loc)
{
	WaterSettings s = kDefaults;
	if (!core::Location_Available())
		return s;
	switch (loc)
	{
	case core::LOC_FLORENCE:
		s.waveDepth = 2.0f;
		s.rippleDepth = 1.0f;
		s.waveSize = 0.7f;
		s.waveSpeed = 0.7f;
		s.windDirection = 255.0f;
		s.clarity = 3.25f;
		s.refraction = 0.6f;
		s.reflectionDistortion = 0.4f;
		s.causticsShade = 0.0f;
		s.causticsSize = 0.95f;
		s.nightBrightness = 0.2f;
		s.nightReflections = 0.4f;
		s.tint[2] = 0.95f;
		s.saturation = 0.8f;
		s.brightness = 2.2f;
		s.waveFresnel = 0.6f;
		s.waveFresnelFar = 1.0f;
		s.waveFresnelDistance = 530.0f;
		break;
	case core::LOC_ROMAGNA:
		s.waveStrength = 0.9f;
		s.waveDepth = 1.7f;
		s.waveSize = 0.25f;
		s.waveSpeed = 0.5f;
		s.windDirection = 195.0f;
		s.clarity = 0.5f;
		s.reflectionDistortion = 0.2f;
		s.shoreFoam = 0.1f;
		s.causticsShade = 0.0f;
		s.nightBrightness = 0.0f;
		s.nightReflections = 0.9f;
		s.tint[0] = 1.05f;
		s.tint[2] = 0.8f;
		s.saturation = 0.6f;
		s.brightness = 2.6f;
		s.reflectionStrength = 1.4f;
		s.waveFresnel = 0.1f;
		break;
	case core::LOC_VENICE:
		s.waveStrength = 1.9f;
		s.waveDepth = 2.0f;
		s.rippleDepth = 2.0f;
		s.waveSize = 1.5f;
		s.waveSpeed = 0.7f;
		s.windDirection = 315.0f;
		s.clarity = 1.5f;
		s.reflectionDistortion = 0.6f;
		s.sunGlints = 2.0f;
		s.caustics = 0.5f;
		s.causticsShade = 0.0f;
		s.nightBrightness = 0.2f;
		s.nightReflections = 0.7f;
		s.tint[0] = 0.9f;
		s.tint[1] = 0.8f;
		s.tint[2] = 1.05f;
		s.saturation = 0.9f;
		s.brightness = 2.4f;
		s.reflectionStrength = 2.0f;
		s.waveFresnel = 0.0f;
		s.waveFresnelFar = 1.0f;
		s.waveFresnelDistance = 140.0f;
		s.waveFresnelCurve = 0.5f;
		break;
	case core::LOC_ROME:
		s.waveDepth = 2.0f;
		s.rippleDepth = 2.0f;
		s.windDirection = 300.0f;
		s.clarity = 2.25f;
		s.reflectionDistortion = 0.2f;
		s.tint[2] = 1.05f;
		s.saturation = 0.8f;
		s.brightness = 1.4f;
		s.reflectionStrength = 1.1f;
		s.waveFresnel = 0.4f;
		break;
	case core::LOC_OTHER:
		s.rippleDepth = 1.5f;
		s.waveSize = 0.4f;
		s.waveSpeed = 0.5f;
		s.clarity = 0.25f;
		s.refraction = 0.7f;
		s.reflectionDistortion = 0.6f;
		s.shoreFoam = 0.1f;
		s.tint[1] = 1.2f;
		s.tint[2] = 0.55f;
		s.saturation = 0.7f;
		s.brightness = 0.5f;
		s.reflectionStrength = 2.0f;
		break;
	}
	return s;
}

// The per-location keys of ini section S (missing ones keep what `s` has). Each item's ini key is the menu's (menu.cpp).
// `shared`: S is [Water], whose keys count only where they differ from kDefaults. Earlier shipped inis listed
// them all at those values, which mustn't hide the locations' own defaults. The shipped ini has none of them.
static void ReadSettings(const char* S, WaterSettings& s, bool shared)
{
	struct Reader
	{
		const char* S;
		bool shared;
		void operator()(const char* key, float& v, float def) const
		{
			const float x = IniFloat(S, key, shared ? def : v);
			if (!shared || fabsf(x - def) > 1e-4f)
				v = x;
		}
	};
	const Reader read = { S, shared };
	read("WaveSize", s.waveSize, kDefaults.waveSize);
	read("WaveStrength", s.waveStrength, kDefaults.waveStrength);
	read("WaveDepth", s.waveDepth, kDefaults.waveDepth);
	read("RippleDepth", s.rippleDepth, kDefaults.rippleDepth);
	read("WaveSpeed", s.waveSpeed, kDefaults.waveSpeed);
	read("WindDirection", s.windDirection, kDefaults.windDirection);
	read("Clarity", s.clarity, kDefaults.clarity);
	read("Refraction", s.refraction, kDefaults.refraction);
	read("ReflectionDistortion", s.reflectionDistortion, kDefaults.reflectionDistortion);
	read("SunGlints", s.sunGlints, kDefaults.sunGlints);
	read("ShoreFoam", s.shoreFoam, kDefaults.shoreFoam);
	read("Caustics", s.caustics, kDefaults.caustics);
	read("CausticsInShade", s.causticsShade, kDefaults.causticsShade);
	read("CausticsSize", s.causticsSize, kDefaults.causticsSize);
	read("NightBrightness", s.nightBrightness, kDefaults.nightBrightness);
	read("NightReflections", s.nightReflections, kDefaults.nightReflections);
	read("TintRed", s.tint[0], kDefaults.tint[0]);
	read("TintGreen", s.tint[1], kDefaults.tint[1]);
	read("TintBlue", s.tint[2], kDefaults.tint[2]);
	read("Saturation", s.saturation, kDefaults.saturation);
	read("Brightness", s.brightness, kDefaults.brightness);
	read("ScreenSpaceReflections", s.ssr, kDefaults.ssr);
	read("ReflectionStrength", s.reflectionStrength, kDefaults.reflectionStrength);
	read("WaveFresnel", s.waveFresnel, kDefaults.waveFresnel);
	read("WaveFresnelFar", s.waveFresnelFar, kDefaults.waveFresnelFar);
	read("WaveFresnelDistance", s.waveFresnelDistance, kDefaults.waveFresnelDistance);
	read("WaveFresnelCurve", s.waveFresnelCurve, kDefaults.waveFresnelCurve);
}

bool Water_Init()
{
	const char* S = "Water";
	g_enabled = IniInt(S, "Enabled", 1) != 0;
	// The settings are read even when it's disabled: its menu still shows them and saves changes to them.
	// Each location starts from its own defaults; [Water] keys changed from the defaults go over them
	// everywhere, and [Water.<location>] over those.
	WaterSettings base = kDefaults;
	base.on = IniInt(S, "StartEnabled", 1) != 0;
	base.inOther = IniInt(S, "ApplyToOther", 0) != 0;
	base.causticsDivisor = IniInt(S, "CausticsResolution", base.causticsDivisor);
	base.ssrDivisor = IniInt(S, "ReflectionResolution", base.ssrDivisor);
	base.debugView = ClampI(IniInt(S, "DebugView", 0), 0, kDebugViews - 1);
	for (int l = 0; l < core::LOC_COUNT; l++)
	{
		WaterSettings s = LocationDefaults(l);
		CopyShared(s, base);
		ReadSettings(S, s, true);
		ReadSettings(LocationSection(l), s, false);
		Store(g_loc[l], s);
		if (!g_enabled)
			continue;
		const WaterSettings& v = g_loc[l];
		LogInfo("Water, %s: waves size %.2f, strength %.2f, depth %.2f (ripples %.2f), speed %.2f towards %.0f deg; clarity %.1f m, refraction %.2f, reflection "
				"distortion %.2f, glints %.2f, shore foam %.2f, caustics %.2f (at 1/%d of the resolution, in shade %.2f, size %.2f), night brightness %.2f, night reflections %.2f, tint %.2f %.2f %.2f, saturation %.2f, brightness %.2f, SSR %.2f (at 1/%d of the resolution), reflection strength %.2f, wave Fresnel %.2f (to %.2f at %.0f m, curve %.2f; 0 = off).",
			core::LocationName(l), (double)v.waveSize, (double)v.waveStrength, (double)v.waveDepth, (double)v.rippleDepth, (double)v.waveSpeed, (double)v.windDirection, (double)v.clarity,
			(double)v.refraction, (double)v.reflectionDistortion, (double)v.sunGlints, (double)v.shoreFoam, (double)v.caustics, v.causticsDivisor, (double)v.causticsShade, (double)v.causticsSize, (double)v.nightBrightness, (double)v.nightReflections,
			(double)v.tint[0], (double)v.tint[1], (double)v.tint[2], (double)v.saturation, (double)v.brightness, (double)v.ssr, v.ssrDivisor,
			(double)v.reflectionStrength, (double)v.waveFresnel, (double)v.waveFresnelFar, (double)v.waveFresnelDistance,
			(double)v.waveFresnelCurve);
	}
	g_set = g_loc[core::LOC_OTHER];
	g_curLoc = core::LOC_OTHER;
	if (!g_enabled)
	{
		LogInfo("Water: off ([Water] Enabled=0).");
		return false;
	}
	LogInfo("Water: %s%s; %s.", base.on ? "on" : "starting off", base.debugView ? ", debug view on" : "",
		core::Location_Available() ? (base.inOther ? "settings follow the location" : "settings follow the location, the game's water in other places") : "the location can't be detected in this build: the Other settings apply");
	return true;
}

const char* LocationSection(int loc)
{
	static char names[core::LOC_COUNT][32];
	char* s = names[ClampI(loc, 0, core::LOC_COUNT - 1)];
	if (!s[0])
		snprintf(s, sizeof(names[0]), "Water.%s", core::LocationName(loc));
	return s;
}

// ---- The game's water shader ---------------------------------------------------------------------
//
// PS_Water reads the game's constants at the registers of the dumped water shader (93A7C4A2). A
// variant that keeps one elsewhere has it copied there at each draw (and put back after).
//
// The game has 726 water pixel shaders (all its forge archives, unpacked 2026-12-14): three water
// materials (one normal map; one with a second texture; two normal maps and a sediment noise), each
// in many permutations (projector lights, with or without the sun shadow). They share the engine
// constants; the material's own are named and placed differently (WaterColor_88 at c149 ...), and
// those a material lacks (DiffuseLightingColor_, SpecularColor_) are set to white. Without the sun
// shadow, the shadow and cloud constants are missing and the sun is g_DirectLights[0] (c40-41): that's
// PS_WaterNS. The sediment material's vertex shader writes everything one texcoord lower: PS_WaterT1.
// The layout is read from the game shader's own input declarations (it reads what the vertex shader
// writes). Its samplers must be where PS_Water reads them. Anything else is left to the game and
// logged once.

enum ConstNeed
{
	NEED_ALL,     // every variant
	NEED_SHADOW,  // the variants with the sun shadow
	NEED_DEFAULT, // white where the material lacks it
	NEED_ZERO,    // 0 where the shader lacks it
};

struct ConstSpec
{
	const char* name;
	bool prefix; // material constants carry a number: WaterColor_17
	int reg;     // where PS_Water reads it
	int count;
	int need;
};
static const ConstSpec kConsts[] = {
	{ "g_ReverseProjectionParams", false, 0, 1, NEED_ALL },
	{ "g_WorldToView", false, 6, 3, NEED_ALL },
	{ "g_FogColor", false, 16, 1, NEED_ALL },
	{ "g_FogParams", false, 17, 1, NEED_ALL },
	{ "g_AmbientCube", false, 24, 6, NEED_ALL },
	{ "g_ShadowedDirect", false, 52, 2, NEED_SHADOW }, // else g_DirectLights (kSunUnshadowed)
	{ "g_ShadowCascadesRangesMin", false, 64, 1, NEED_SHADOW },
	{ "g_ShadowCascadesRangesMax", false, 65, 1, NEED_SHADOW },
	{ "g_NormalShadowBiasPerCascade", false, 71, 1, NEED_ZERO }, // half the shadowed permutations lack the biases
	{ "g_LightDirShadowBiasPerCascade", false, 72, 1, NEED_ZERO },
	{ "g_ShadowFadeParams", false, 74, 1, NEED_SHADOW },
	{ "g_ShadowNearFar", false, 75, 1, NEED_SHADOW },
	{ "g_ShadowScalesX", false, 82, 1, NEED_SHADOW },
	{ "g_ShadowScalesY", false, 83, 1, NEED_SHADOW },
	{ "g_ShadowOffsetsX", false, 84, 1, NEED_SHADOW },
	{ "g_ShadowOffsetsY", false, 85, 1, NEED_SHADOW },
	{ "g_ShadowMapSize", false, 86, 1, NEED_SHADOW },
	{ "g_WorldLightmapParameters", false, 87, 1, NEED_ALL },
	{ "g_WorldLightmapUVParameters", false, 88, 1, NEED_ALL },
	{ "g_WorldLightmapZOffsetParameters", false, 89, 1, NEED_ALL },
	{ "g_VPosToUV", false, 100, 1, NEED_ALL },
	{ "g_CloudUVScaleOffset", false, 115, 1, NEED_SHADOW },
	{ "WaterColor_", true, 138, 1, NEED_ALL },
	{ "DiffuseLightingColor_", true, 144, 1, NEED_DEFAULT },
	{ "SpecularColor_", true, 145, 1, NEED_DEFAULT },
	{ "ReflectionColor_", true, 148, 1, NEED_ALL },
};
// Without the sun shadow: the sun (direction, colour) is the first of the game's g_DirectLights.
static const ConstSpec kSunUnshadowed = { "g_DirectLights", false, 52, 2, NEED_ZERO }; // none: unlit by the sun (the sediment material)
static const int kConstCount = (int)(sizeof(kConsts) / sizeof(kConsts[0]));

struct SamplerSpec
{
	const char* name;
	int reg;
};
static const SamplerSpec kSamplers[] = {
	{ "g_ReflectionSampler", 7 },
	{ "g_DepthSampler", 8 },
	{ "g_WorldLightMapSampler", 12 },
	{ "g_CloudShadowSampler", 14 }, // these two only with the sun shadow
	{ "g_ShadowSampler", 15 },
};
static const int kShadowSamplers = 2; // the last two

// Our constants (c200-c221, the pre-pass's and PS_Water's alike) and samplers. The game's s7, s8, s12, s14
// and s15 stay as they are.
enum
{
	kOurConstReg = 200,
	kOurConstCount = 22,
	kSamplerScene = 1,
	kSamplerWaveA = 2,
	kSamplerWaveB = 3,
	kSamplerPattern = 4,  // the caustics' pattern (the pre-pass reads it), then their own target at a lower resolution (PS_Water does)
	kSamplerBedLight = 5, // the pre-pass's targets (PS_Water reads them)
	kSamplerSsr = 6,
	kOurSamplerFirst = kSamplerScene,
	kOurSamplerLast = kSamplerSsr,
};

struct Remap
{
	int from, to, count; // from -1: set to white, -2: to 0
};

enum
{
	LAYOUT_NS = 1, // no sun shadow (PS_WaterNS)
	LAYOUT_T1 = 2, // one texcoord lower (PS_WaterT1)
	kLayouts = 4,
};

struct WaterPs
{
	uint32_t hash = 0;
	int layout = 0;
	int refl2Reg = -1, reflDistReg = -1; // the lagoon material's far reflection colour and its distance
	int remapCount = 0;
	Remap remap[kConstCount + 1];
};

static CRITICAL_SECTION g_mapLock;
static std::unordered_map<IDirect3DPixelShader9*, WaterPs> g_waterPs;
static WaterPs g_cur;          // the water shader bound now (copied at SetPixelShader)
static bool g_curIsWater = false;
static std::unordered_map<IDirect3DVertexShader9*, int> g_vsLight; // vertex shaders with the sun shadow matrix: its register
static IDirect3DVertexShader9* g_curVs;
static bool g_lightLogged = false;
static LONG g_recognised = 0, g_rejected = 0;

static uint32_t HashCode(const DWORD* code)
{
	uint32_t h = 2166136261u;
	for (size_t i = 0; i < (1u << 20); i++)
	{
		for (int b = 0; b < 4; b++)
		{
			h ^= (code[i] >> (8 * b)) & 0xFF;
			h *= 16777619u;
		}
		if (code[i] == 0x0000FFFF)
			break;
	}
	return h;
}

// The texcoord usage indices a ps_3_0 shader declares as inputs (bit per index).
static unsigned InputTexcoords(const DWORD* code)
{
	unsigned mask = 0;
	if (!code || (code[0] & 0xFFFF0000) != 0xFFFF0000)
		return 0;
	for (size_t i = 1; i < (1u << 18);)
	{
		DWORD tok = code[i];
		if (tok == 0x0000FFFF)
			break;
		DWORD op = tok & 0xFFFF;
		if (op == 0xFFFE) // comment: its length in DWORDs in bits 16-30
		{
			i += 1 + ((tok >> 16) & 0x7FFF);
			continue;
		}
		DWORD len = (tok >> 24) & 0x0F; // ps_3_0: instruction length in tokens
		if (op == 0x1F && len == 2) // dcl usage, register
		{
			DWORD usage = code[i + 1], reg = code[i + 2];
			DWORD regType = ((reg >> 28) & 7) | ((reg >> 8) & 0x18);
			if (regType == 1 /* input */ && (usage & 0x1F) == 5 /* texcoord */)
				mask |= 1u << ((usage >> 16) & 0xF);
		}
		i += 1 + len;
	}
	return mask;
}

static const core::ShaderConstant* FindConst(const core::ConstantTable& t, const ConstSpec& c)
{
	for (const core::ShaderConstant& k : t.constants)
	{
		if (k.set != core::RS_FLOAT4)
			continue;
		if (c.prefix ? k.name.compare(0, strlen(c.name), c.name) == 0 : k.name == c.name)
			return &k;
	}
	return nullptr;
}

void Water_OnCreatePixelShader(IDirect3DPixelShader9* ps, const DWORD* code)
{
	if (!g_enabled || !ps || !code)
		return;
	core::ConstantTable t;
	bool water = core::ReadConstantTable(code, t) && t.Register("g_ReflectionSampler", core::RS_SAMPLER) >= 0 &&
		t.Register("g_DepthSampler", core::RS_SAMPLER) >= 0;
	if (water)
	{
		ConstSpec wc = { "WaterColor_", true, 0, 1 };
		water = FindConst(t, wc) != nullptr;
	}
	if (!water)
	{
		EnterCriticalSection(&g_mapLock);
		g_waterPs.erase(ps); // an address reused by another shader
		LeaveCriticalSection(&g_mapLock);
		return;
	}
	WaterPs info;
	info.hash = HashCode(code);
	std::string why;
	const bool shadowed = t.Register("g_ShadowSampler", core::RS_SAMPLER) >= 0;
	const unsigned tc = InputTexcoords(code);
	const int lo = (tc & 1u) ? 1 : 2; // the world position's texcoord
	const unsigned need = (shadowed ? 0x3Fu : 0x1Fu) << lo;
	info.layout = (shadowed ? 0 : LAYOUT_NS) | (lo == 1 ? LAYOUT_T1 : 0);
	for (int i = 0; i < (int)(sizeof(kSamplers) / sizeof(kSamplers[0])); i++)
	{
		const SamplerSpec& s = kSamplers[i];
		if (!shadowed && i >= (int)(sizeof(kSamplers) / sizeof(kSamplers[0])) - kShadowSamplers)
			continue;
		if (t.Register(s.name, core::RS_SAMPLER) != s.reg)
		{
			why = std::string(s.name) + " is not at s" + std::to_string(s.reg);
			break;
		}
	}
	for (int i = 0; why.empty() && i <= kConstCount; i++)
	{
		const ConstSpec& c = i < kConstCount ? kConsts[i] : kSunUnshadowed;
		if (i == kConstCount ? shadowed : (c.need == NEED_SHADOW && !shadowed))
			continue;
		const core::ShaderConstant* k = FindConst(t, c);
		if (!k && (c.need == NEED_DEFAULT || c.need == NEED_ZERO))
			info.remap[info.remapCount++] = { c.need == NEED_ZERO ? -2 : -1, c.reg, c.count };
		else if (!k || k->count < c.count)
			why = std::string(c.name) + (k ? " is shorter than expected" : " is missing");
		else if (k->reg != c.reg)
			info.remap[info.remapCount++] = { k->reg, c.reg, c.count };
	}
	{
		const ConstSpec r2 = { "ReflectionColor2_", true, 0, 1, NEED_ALL }, rd = { "ReflectionColorDistance_", true, 0, 1, NEED_ALL };
		const core::ShaderConstant *k2 = FindConst(t, r2), *kd = FindConst(t, rd);
		if (k2 && kd)
		{
			info.refl2Reg = k2->reg;
			info.reflDistReg = kd->reg;
		}
	}
	if (why.empty() && (tc & need) != need)
		why = "its inputs are not the texcoords of any water vertex shader layout known";
	EnterCriticalSection(&g_mapLock);
	if (why.empty())
		g_waterPs[ps] = info;
	else
		g_waterPs.erase(ps);
	LeaveCriticalSection(&g_mapLock);
	if (why.empty())
	{
		LONG n = InterlockedIncrement(&g_recognised);
		if (n % 50 == 0)
			LogInfo("Water: %ld of the game's water shaders recognised so far.", n);
		if (n <= 10)
			LogInfo("Water: the game's water shader %08X recognised (%s%s)%s.", info.hash, shadowed ? "sun shadow" : "no sun shadow",
				lo == 1 ? ", texcoords from 1" : "", info.remapCount ? " (some constants elsewhere or missing: set at its draws)" : "");
	}
	else
	{
		LONG n = InterlockedIncrement(&g_rejected);
		if (n <= 10)
			LogWarn("Water: water shader %08X left as the game's: %s.", info.hash, why.c_str());
	}
}

void Water_OnCreateVertexShader(IDirect3DVertexShader9* vs, const DWORD* code)
{
	if (!g_enabled || !vs || !code)
		return;
	core::ConstantTable t;
	const int reg = core::ReadConstantTable(code, t) ? t.Register("g_WorldToLightProjVS", core::RS_FLOAT4, 3) : -1;
	EnterCriticalSection(&g_mapLock);
	if (reg >= 0)
		g_vsLight[vs] = reg;
	else
		g_vsLight.erase(vs); // an address reused by another shader
	LeaveCriticalSection(&g_mapLock);
}

void Water_AfterSetVertexShader(IDirect3DVertexShader9* vs)
{
	g_curVs = vs; // looked up at the water draws only
}

void Water_AfterSetPixelShader(IDirect3DPixelShader9* ps)
{
	g_curIsWater = false;
	if (!g_enabled || !ps)
		return;
	EnterCriticalSection(&g_mapLock);
	auto it = g_waterPs.find(ps);
	if (it != g_waterPs.end())
	{
		g_cur = it->second;
		g_curIsWater = true;
	}
	LeaveCriticalSection(&g_mapLock);
}

// ---- Wave tiles --------------------------------------------------------------------------------

static Tile g_tileA, g_tileB, g_tileCaustic; // the last: tile B's waves on tile A's size (waves.h)
static LONG g_builtVersion = 0;

static void BuildTiles()
{
	LONG v = g_wavesVersion;
	if (v == g_builtVersion)
		return;
	g_builtVersion = v;
	BuildTiles(g_set.waveSize, g_set.windDirection, g_tileA, g_tileB);
	BuildCausticTile(g_tileA, g_tileB, g_tileCaustic);
}

// ---- Device state ------------------------------------------------------------------------------

static const core::DeviceFns& D = core::Orig();

static bool g_canRead = true;
static bool g_failed = false;
static bool g_aniso = false; // anisotropic filtering for the wave tiles
static DWORD g_maxAniso = 1;
static core::CreateRetry g_retry("Water");
static core::RenderTarget g_waveA, g_waveB, g_copy;
// TAA's water mask (core/scene.h SceneState::waterMask): bound as render target 1 at the swapped
// water draws while TAA runs, so TAA knows where the water is (the waves change every frame: averaged
// like the rest they go flat). In the scene colour's format (render targets bound together must
// have the same bit depth), and only a float one (it holds metres). Needs MRT with blending.
static core::RenderTarget g_mask;
static bool g_mrt = false;            // the GPU blends into several render targets at once
static unsigned g_maskFrame = ~0u;    // the frame the mask was cleared for
static bool g_maskBound = false;      // this draw writes the mask: unbind it after
static IDirect3DSurface9* g_oldRt1;   // what render target 1 was before (referenced)
static UINT g_w = 0, g_h = 0;
static D3DFORMAT g_copyFmt = D3DFMT_UNKNOWN;
static core::PassState g_passState;
// What the wave tiles' and the caustics' passes set (MakeTiles, MakeCaustics): c0 and the waves from
// c8, sampler 0. (The vertex shader's c0-1 and vertex sampler 0: MakeCaustics puts them back.)
static const core::PassStateDesc kPassState = { 1, 8 + kWaves };
static IDirect3DStateBlock9* g_drawState; // records what the swap changes; captured before, applied after
static IDirect3DVertexShader9* g_vsFull;
static IDirect3DPixelShader9* g_psWaves;
static IDirect3DPixelShader9* g_psDraw; // the "which water draw" debug view
static IDirect3DPixelShader9* g_psWater[kLayouts]; // by layout (LAYOUT_*)
static IDirect3DVertexDeclaration9* g_decl;

// Caustics (made only while they're on; without them the water draws as before).
static core::RenderTarget g_causticWaves, g_caustics, g_causticsScratch; // the slopes, the pattern, its unfiltered levels
static IDirect3DVertexBuffer9* g_gridVb; // one chunk of the grid of light
static IDirect3DIndexBuffer9* g_gridIb;
static IDirect3DVertexDeclaration9* g_gridDecl;
static IDirect3DVertexShader9* g_vsSplat;
static IDirect3DPixelShader9 *g_psSplat, *g_psCausticsFilter;
static bool g_causticsOk = false; // the GPU can make them
static core::CreateRetry g_causticsRetry("Water caustics");
static unsigned g_causticsFrame = ~0u;     // the frame the pattern was made for

// The pre-pass (Water_BeforePrePass): what it makes for this draw, its shaders by that, and its targets, of
// the scene's size. Each is made only while something in it is on, and needs nothing of the other's. The
// relief and the caustics share a target and its shaders, but neither needs the other: the one that's off
// or can't be made has strength 0 there.
enum
{
	PRE_NONE,
	PRE_CAUSTICS,   // the relief, the caustics
	PRE_SSR,
	PRE_BOTH,       // all, into two targets at once
	PRE_RELIEF,     // the relief without the caustics
	PRE_RELIEF_SSR, // ... and the reflections
	// Into a smaller target, in passes of their own after the relief's, which they read.
	PRE_CAUSTICS_LOW,
	PRE_SSR_LOW,
	kPreKinds,
};
// What a kind makes.
enum
{
	MADE_BED = 1,   // g_bedLight
	MADE_SSR = 2,   // g_ssr
	MADE_LIGHT = 4, // g_causticLight
};
static const int kPreMakes[kPreKinds] = { 0, MADE_BED, MADE_SSR, MADE_BED | MADE_SSR, MADE_BED, MADE_BED | MADE_SSR, MADE_LIGHT, MADE_SSR };
static int g_prePlan[3];                 // this draw's passes
static int g_prePlanned = 0, g_preDone = 0;
static int g_preMade = 0;                // what they have made so far
static UINT g_ssrDivisor = 1;            // the reflections' target is the scene's size over this
static UINT g_causticsDivisor = 1;       // ... and the caustics' (at 1 they share g_bedLight); their pattern's: CausticPatternDivisor
static IDirect3DPixelShader9* g_psPre[kPreKinds][kLayouts];
static core::RenderTarget g_causticLight; // the caustics' own target at a lower resolution (made with the pattern)
static core::RenderTarget g_bedLight, g_ssr; // what the caustics multiply the scene by, and the relief; the reflections
static bool g_bedOk = false;                 // its shaders could be created
static bool g_ssrOk = false;                 // its shaders could be created
static bool g_bothOk = false;                // the GPU draws into two targets at once
static core::CreateRetry g_bedRetry("Water relief and caustics"), g_ssrRetry("Water reflections");
static unsigned g_bedFrame = ~0u;          // the frame its target was cleared for
static unsigned g_ssrFrame = ~0u;          // the frame its target was cleared for
static IDirect3DPixelShader9* g_mainPs;    // the draw's own shader, put back after the pre-pass

// Per frame.
static unsigned g_wavesFrame = ~0u; // the frame the tiles were made for
static bool g_copyValid = false;    // the scene copy is current (no draw into the scene since)
static bool g_swapped = false;      // this draw is ours: put the state back after it
static int g_drawsThisFrame = 0, g_drawsLastFrame = 0;
static bool g_logDraws = true; // the "which water draw" view logs the next frame's draws
static int g_skipReason = 0;        // why the last water draw was left to the game (status)
static bool g_firstLogged = false;

static LARGE_INTEGER g_qpf, g_qpc0;
static WaveClock g_waveClock; // the waves' own time (waves.h)

static void InitClock()
{
	QueryPerformanceFrequency(&g_qpf);
	QueryPerformanceCounter(&g_qpc0);
}

static double Seconds()
{
	LARGE_INTEGER now;
	QueryPerformanceCounter(&now);
	return (double)(now.QuadPart - g_qpc0.QuadPart) / (double)(g_qpf.QuadPart ? g_qpf.QuadPart : 1);
}

static void ReleaseCaustics()
{
	g_causticWaves.Release();
	g_caustics.Release();
	g_causticsScratch.Release();
	g_causticLight.Release();
	core::ReleaseObject(g_gridVb);
	core::ReleaseObject(g_gridIb);
	g_causticsFrame = ~0u;
}

static void ReleaseTargets()
{
	g_waveA.Release();
	g_waveB.Release();
	g_copy.Release();
	g_mask.Release();
	ReleaseCaustics();
	g_bedLight.Release();
	g_bedFrame = ~0u;
	g_ssr.Release();
	g_ssrFrame = ~0u;
	g_maskFrame = ~0u;
	g_passState.Release();
	if (g_drawState)
		g_drawState->Release();
	g_drawState = nullptr;
	g_w = g_h = 0;
}

static void Fail(const char* what, HRESULT hr)
{
	LogWarn("Water disabled: %s (0x%08lX); the game's water is drawn as before.", what, hr);
	g_failed = true;
	ReleaseTargets();
}

void Water_OnDeviceCreated(IDirect3DDevice9* dev, DWORD flags)
{
	g_failed = false; // what stopped it on the last device needn't here
	g_canRead = !(flags & D3DCREATE_PUREDEVICE);
	if (!g_enabled)
		return;
	D3DCAPS9 caps = {};
	dev->GetDeviceCaps(&caps);
	if (caps.PixelShaderVersion < D3DPS_VERSION(3, 0))
	{
		Fail("the GPU lacks shader model 3", 0);
		return;
	}
	if (caps.MaxPixelShader30InstructionSlots && caps.MaxPixelShader30InstructionSlots < 512)
	{
		Fail("the GPU runs too short pixel shaders", 0);
		return;
	}
	g_aniso = (caps.TextureFilterCaps & D3DPTFILTERCAPS_MINFANISOTROPIC) != 0 && caps.MaxAnisotropy > 1;
	g_maxAniso = caps.MaxAnisotropy < 8 ? caps.MaxAnisotropy : 8;
	g_mrt = caps.NumSimultaneousRTs >= 2 && (caps.PrimitiveMiscCaps & D3DPMISCCAPS_MRTPOSTPIXELSHADERBLENDING) != 0;
	if (!g_mrt)
		LogInfo("Water: the GPU can't blend into two render targets at once: no water mask for TAA (TAA averages the water like the rest).");
	g_bedOk = g_ssrOk = true;
	g_bothOk = caps.NumSimultaneousRTs >= 2;
	if (!g_bothOk)
		LogInfo("Water: the GPU draws into one render target at a time: no screen-space reflections at full resolution while the caustics or the wave depth are on.");
	// The wave tiles are filtered FP16 render targets with mipmaps.
	IDirect3D9* d3d = nullptr;
	D3DDEVICE_CREATION_PARAMETERS cp = {};
	D3DDISPLAYMODE mode = {};
	if (SUCCEEDED(dev->GetDirect3D(&d3d)) && d3d)
	{
		if (SUCCEEDED(dev->GetCreationParameters(&cp)) && SUCCEEDED(d3d->GetAdapterDisplayMode(cp.AdapterOrdinal, &mode)) &&
			FAILED(d3d->CheckDeviceFormat(cp.AdapterOrdinal, cp.DeviceType, mode.Format, D3DUSAGE_RENDERTARGET | D3DUSAGE_QUERY_FILTER,
				D3DRTYPE_TEXTURE, D3DFMT_A16B16G16R16F)))
			Fail("the GPU can't filter FP16 render targets", 0);
		// The caustics' pattern: slopes read in the vertex shader, light added up in an FP16 target.
		g_causticsOk = caps.VertexShaderVersion >= D3DVS_VERSION(3, 0) &&
			SUCCEEDED(d3d->CheckDeviceFormat(cp.AdapterOrdinal, cp.DeviceType, mode.Format, D3DUSAGE_QUERY_VERTEXTEXTURE, D3DRTYPE_TEXTURE,
				D3DFMT_A16B16G16R16F)) &&
			SUCCEEDED(d3d->CheckDeviceFormat(cp.AdapterOrdinal, cp.DeviceType, mode.Format,
				D3DUSAGE_RENDERTARGET | D3DUSAGE_QUERY_POSTPIXELSHADER_BLENDING, D3DRTYPE_TEXTURE, D3DFMT_A16B16G16R16F));
		if (!g_causticsOk)
			LogInfo("Water: the GPU can't make the caustics (vertex textures or blending in FP16): the water goes without them.");
		d3d->Release();
	}
}

// The state block of everything the swap for a water draw changes: recorded once (the values don't
// matter), then captured before each swapped draw and applied after it.
static HRESULT RecordDrawState(IDirect3DDevice9* dev)
{
	core::StateRecorder rec(dev);
	if (FAILED(rec.Begun()))
		return rec.Begun();
	rec.SetPixelShader(nullptr);
	static const float zero[4 * kOurConstCount] = {}; // the longest
	for (const ConstSpec& c : kConsts)
		dev->SetPixelShaderConstantF(c.reg, zero, c.count);
	static_assert(kOurConstCount >= 6, "zero is too short for the game's");
	dev->SetPixelShaderConstantF(kOurConstReg, zero, kOurConstCount);
	for (DWORD s = kOurSamplerFirst; s <= kOurSamplerLast; s++)
	{
		rec.SetTexture(s, nullptr);
		static const D3DSAMPLERSTATETYPE kStates[] = { D3DSAMP_ADDRESSU, D3DSAMP_ADDRESSV, D3DSAMP_MAGFILTER, D3DSAMP_MINFILTER,
			D3DSAMP_MIPFILTER, D3DSAMP_MAXANISOTROPY, D3DSAMP_MIPMAPLODBIAS, D3DSAMP_MAXMIPLEVEL, D3DSAMP_SRGBTEXTURE };
		for (D3DSAMPLERSTATETYPE t : kStates)
			rec.SetSamplerState(s, t, 0);
	}
	static const D3DRENDERSTATETYPE kRs[] = { D3DRS_ALPHABLENDENABLE, D3DRS_SRCBLEND, D3DRS_DESTBLEND, D3DRS_BLENDOP,
		D3DRS_SEPARATEALPHABLENDENABLE, D3DRS_ALPHATESTENABLE, D3DRS_COLORWRITEENABLE1 };
	for (D3DRENDERSTATETYPE r : kRs)
		dev->SetRenderState(r, 0);
	return rec.End(&g_drawState);
}

// The pre-pass's shaders for one of its kinds, once a device.
static HRESULT CreatePrePassShaders(IDirect3DDevice9* dev, int kind)
{
	static const DWORD* const kCode[kPreKinds][kLayouts] = {
		{},
		{ kPreCausticsPs, kPreCausticsNsPs, kPreCausticsT1Ps, kPreCausticsT1NsPs },
		{ kPreSsrPs, kPreSsrPs, kPreSsrT1Ps, kPreSsrT1Ps }, // no shadow in it: the same for the layouts without one
		{ kPrePassPs, kPrePassNsPs, kPrePassT1Ps, kPrePassT1NsPs },
		{ kPreReliefPs, kPreReliefPs, kPreReliefT1Ps, kPreReliefT1Ps },
		{ kPreReliefSsrPs, kPreReliefSsrPs, kPreReliefSsrT1Ps, kPreReliefSsrT1Ps },
		{ kPreCausticsLowPs, kPreCausticsLowNsPs, kPreCausticsLowT1Ps, kPreCausticsLowT1NsPs },
		{ kPreSsrLowPs, kPreSsrLowPs, kPreSsrLowT1Ps, kPreSsrLowT1Ps },
	};
	HRESULT hr = S_OK;
	for (int l = 0; SUCCEEDED(hr) && l < kLayouts; l++)
		if (!g_psPre[kind][l])
			hr = D.CreatePixelShader(dev, kCode[kind][l], &g_psPre[kind][l]);
	return hr;
}

static UINT LowSize(UINT full, UINT divisor) { return (full + divisor - 1) / divisor; }

// What the caustics' pattern needs (its shaders once a device). It's optional: a failure is tried again
// later, and the water draws without them.
static bool EnsureCaustics(IDirect3DDevice9* dev)
{
	if (!g_causticsOk)
		return false;
	if (g_caustics.tex)
		return true;
	if (!g_causticsRetry.Due())
		return false;
	HRESULT hr = S_OK;
	if (!g_vsSplat)
	{
		const D3DVERTEXELEMENT9 decl[] = { { 0, 0, D3DDECLTYPE_FLOAT2, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0 }, D3DDECL_END() };
		bool ok = SUCCEEDED(hr = dev->CreateVertexDeclaration(decl, &g_gridDecl)) && SUCCEEDED(hr = D.CreatePixelShader(dev, kCausticsSplatPs, &g_psSplat)) &&
			SUCCEEDED(hr = D.CreatePixelShader(dev, kCausticsFilterPs, &g_psCausticsFilter));
		ok = ok && SUCCEEDED(hr = CreatePrePassShaders(dev, PRE_CAUSTICS_LOW)) && SUCCEEDED(hr = D.CreateVertexShader(dev, kCausticsSplatVs, &g_vsSplat));
		if (!ok)
		{
			LogWarn("Water: could not create the caustics' shaders (0x%08lX): the water goes without them.", hr);
			g_causticsOk = false;
			return false;
		}
	}
	const UINT side = kCausticChunk + 1, vbBytes = side * side * 2 * sizeof(float), ibBytes = kCausticChunk * kCausticChunk * 6 * sizeof(WORD);
	static_assert(side * side <= 65536, "the chunk needs 32-bit indices");
	float* v = nullptr;
	WORD* ix = nullptr;
	bool ok = SUCCEEDED(hr = dev->CreateVertexBuffer(vbBytes, D3DUSAGE_WRITEONLY, 0, D3DPOOL_DEFAULT, &g_gridVb, nullptr)) && g_gridVb &&
		SUCCEEDED(hr = dev->CreateIndexBuffer(ibBytes, D3DUSAGE_WRITEONLY, D3DFMT_INDEX16, D3DPOOL_DEFAULT, &g_gridIb, nullptr)) && g_gridIb;
	if (ok && SUCCEEDED(hr = g_gridVb->Lock(0, 0, (void**)&v, 0)))
	{
		for (UINT y = 0; y < side; y++)
			for (UINT x = 0; x < side; x++)
			{
				*v++ = (float)x;
				*v++ = (float)y;
			}
		g_gridVb->Unlock();
	}
	ok = ok && SUCCEEDED(hr);
	if (ok && SUCCEEDED(hr = g_gridIb->Lock(0, 0, (void**)&ix, 0)))
	{
		for (UINT y = 0; y < kCausticChunk; y++)
			for (UINT x = 0; x < kCausticChunk; x++)
			{
				const WORD a = (WORD)(y * side + x), c = (WORD)(a + side);
				const WORD quad[6] = { a, (WORD)(a + 1), c, c, (WORD)(a + 1), (WORD)(c + 1) };
				memcpy(ix, quad, sizeof(quad));
				ix += 6;
			}
		g_gridIb->Unlock();
	}
	const int divisor = CausticPatternDivisor((int)g_causticsDivisor);
	const UINT grid = kCausticGrid / divisor, size = kCausticSize / divisor, levels = (UINT)CausticLevels(divisor);
	ok = ok && SUCCEEDED(hr) && SUCCEEDED(hr = g_causticWaves.Create(dev, grid, grid, D3DFMT_A16B16G16R16F)) &&
		SUCCEEDED(hr = g_causticsScratch.Create(dev, size, size, D3DFMT_A16B16G16R16F, levels)) &&
		SUCCEEDED(hr = g_caustics.Create(dev, size, size, D3DFMT_A16B16G16R16F, levels)) &&
		(g_causticsDivisor == 1 || SUCCEEDED(hr = g_causticLight.Create(dev, LowSize(g_w, g_causticsDivisor), LowSize(g_h, g_causticsDivisor), D3DFMT_A16B16G16R16F)));
	if (!ok)
	{
		ReleaseCaustics();
		g_causticsRetry.Failed("could not create the caustics' textures", FAILED(hr) ? hr : E_FAIL);
		return false;
	}
	g_causticsRetry.Succeeded();
	LogInfo("Water: caustics ready (%d px pattern, %d x %d cells of light).", (int)size, (int)grid, (int)grid);
	return true;
}

// The target the relief and the caustics share, as optional: without it the water is flat and has none.
static bool EnsureBedLight(IDirect3DDevice9* dev)
{
	if (!g_bedOk)
		return false;
	if (g_bedLight.tex)
		return true;
	if (!g_bedRetry.Due())
		return false;
	HRESULT hr = CreatePrePassShaders(dev, PRE_CAUSTICS);
	if (SUCCEEDED(hr))
		hr = CreatePrePassShaders(dev, PRE_RELIEF);
	if (FAILED(hr))
	{
		LogWarn("Water: could not create the shaders for the wave depth and the caustics (0x%08lX): the water goes without them.", hr);
		g_bedOk = false;
		return false;
	}
	if (FAILED(hr = g_bedLight.Create(dev, g_w, g_h, D3DFMT_A16B16G16R16F)))
	{
		g_bedLight.Release();
		g_bedRetry.Failed("could not create the target for the wave depth and the caustics", hr);
		return false;
	}
	g_bedRetry.Succeeded();
	return true;
}

// What the screen-space reflections need, as optional: without it the planar reflection shows alone.
static bool EnsureSsr(IDirect3DDevice9* dev)
{
	if (!g_ssrOk)
		return false;
	if (g_ssrDivisor != (UINT)g_set.ssrDivisor)
	{
		g_ssr.Release(); // another size
		g_ssrDivisor = (UINT)g_set.ssrDivisor;
		g_ssrRetry.Reset();
	}
	if (g_ssr.tex)
		return true;
	if (!g_ssrRetry.Due())
		return false;
	HRESULT hr = CreatePrePassShaders(dev, g_ssrDivisor > 1 ? PRE_SSR_LOW : PRE_SSR);
	if (FAILED(hr))
	{
		LogWarn("Water: could not create the screen-space reflections' shaders (0x%08lX): the water goes without them.", hr);
		g_ssrOk = false;
		return false;
	}
	if (FAILED(hr = g_ssr.Create(dev, LowSize(g_w, g_ssrDivisor), LowSize(g_h, g_ssrDivisor), D3DFMT_A16B16G16R16F)))
	{
		g_ssr.Release();
		g_ssrRetry.Failed("could not create the screen-space reflections' target", hr);
		return false;
	}
	g_ssrRetry.Succeeded();
	return true;
}

static bool EnsureResources(IDirect3DDevice9* dev, UINT w, UINT h, D3DFORMAT sceneFmt)
{
	if (g_failed)
		return false;
	HRESULT hr = S_OK;
	if (!g_vsFull)
	{
		static const DWORD* const kCode[kLayouts] = { kWaterPs, kWaterNsPs, kWaterT1Ps, kWaterT1NsPs };
		bool ok = SUCCEEDED(hr = D.CreateVertexShader(dev, kWaterFullscreenVs, &g_vsFull)) && SUCCEEDED(hr = D.CreatePixelShader(dev, kWaterWavesPs, &g_psWaves)) &&
			SUCCEEDED(hr = D.CreatePixelShader(dev, kWaterDrawPs, &g_psDraw));
		for (int l = 0; ok && l < kLayouts; l++)
			ok = SUCCEEDED(hr = D.CreatePixelShader(dev, kCode[l], &g_psWater[l]));
		if (!ok || !(g_decl = core::FullscreenDecl(dev)))
		{
			Fail("could not create its shaders", hr);
			return false;
		}
	}
	if (g_copy.tex && g_w == w && g_h == h && g_copyFmt == sceneFmt)
		return true;
	if (!g_retry.Due())
		return false;
	ReleaseTargets();
	const char* what = nullptr;
	if (FAILED(hr = g_waveA.Create(dev, kTileSize, kTileSize, D3DFMT_A16B16G16R16F, kTileLevels)) ||
		FAILED(hr = g_waveB.Create(dev, kTileSize, kTileSize, D3DFMT_A16B16G16R16F, kTileLevels)) || FAILED(hr = g_copy.Create(dev, w, h, sceneFmt)))
		what = "could not create its render targets";
	else if (FAILED(hr = g_passState.Create(dev, kPassState)))
		what = "could not create a state block";
	else if (FAILED(hr = RecordDrawState(dev)) || !g_drawState)
		what = "could not record its draw state";
	if (what)
	{
		ReleaseTargets();
		g_retry.Failed(what, FAILED(hr) ? hr : E_FAIL);
		return false;
	}
	g_retry.Succeeded();
	// The mask is optional: without it TAA averages the water like everything else.
	if (g_mrt && (sceneFmt == D3DFMT_A16B16G16R16F || sceneFmt == D3DFMT_A32B32G32R32F) && FAILED(hr = g_mask.Create(dev, w, h, sceneFmt)))
		LogWarn("Water: could not create the water mask for TAA (0x%08lX); TAA averages the water like the rest.", hr);
	g_w = w;
	g_h = h;
	g_copyFmt = sceneFmt;
	g_wavesFrame = ~0u;
	g_copyValid = false; // the new copy holds nothing yet
	LogInfo("Water: targets created for %ux%u (wave tiles %u px with mipmaps, %s filtered).", w, h, (unsigned)kTileSize,
		g_aniso ? "anisotropically" : "trilinear");
	return true;
}

// ---- The passes: wave tiles and the scene copy ---------------------------------------------------

static void DrawTile(IDirect3DDevice9* dev, core::RenderTarget& rt, const Tile& t, double time)
{
	// Every mip level drawn from the waves, filtered for it (waves.h LevelConstants), not shrunk from
	// the level above: StretchRect's filtering is the driver's, and a level made from point samples
	// of the waves above it holds a pattern that pulses as they run (it showed along the far edges of
	// the water, where the coarsest levels are used).
	for (UINT l = 0; l < kTileLevels; l++)
	{
		float c0[4], c[kWaves][4];
		LevelConstants(t, (int)l, time, c0, c);
		dev->SetPixelShaderConstantF(0, c0, 1);
		dev->SetPixelShaderConstantF(8, c[0], kWaves);
		IDirect3DSurface9* level = nullptr;
		if (FAILED(rt.tex->GetSurfaceLevel(l, &level)))
			break;
		core::SetTarget(dev, level, kTileSize >> l, kTileSize >> l);
		core::DrawFullscreen(dev);
		level->Release();
	}
}

// The caustics' pattern (shaders/water.hlsl): the waves' slopes over the tile, the grid of light through
// them onto each of its depths, and its mip levels. Between g_passState's BeginPasses and Restore.
static void MakeCaustics(IDirect3DDevice9* dev, double time)
{
	static const D3DSAMPLERSTATETYPE kStates[] = { D3DSAMP_ADDRESSU, D3DSAMP_ADDRESSV, D3DSAMP_MAGFILTER, D3DSAMP_MINFILTER, D3DSAMP_MIPFILTER,
		D3DSAMP_MIPMAPLODBIAS, D3DSAMP_MAXMIPLEVEL, D3DSAMP_SRGBTEXTURE };
	const int kStateCount = sizeof(kStates) / sizeof(kStates[0]);
	const auto wrap = [&](DWORD s, DWORD filter, DWORD mip) {
		const DWORD v[kStateCount] = { D3DTADDRESS_WRAP, D3DTADDRESS_WRAP, filter, filter, mip, 0, 0, FALSE };
		for (int i = 0; i < kStateCount; i++)
			D.SetSamplerState(dev, s, kStates[i], v[i]);
	};
	dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_ONE);
	dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_ONE);
	dev->SetRenderState(D3DRS_BLENDOP, D3DBLENDOP_ADD);

	// The setting's resolution.
	const int divisor = CausticPatternDivisor((int)g_causticsDivisor), grid = kCausticGrid / divisor, margin = kCausticMargin / divisor, pixels = kCausticSize / divisor;

	// The slopes: both tiles' waves, one over the other.
	core::SetTarget(dev, g_causticWaves.surf, grid, grid);
	dev->SetPixelShader(g_psWaves);
	for (int k = 0; k < 2; k++)
	{
		float c0[4], c[kWaves][4];
		CausticWaveConstants(k ? g_tileCaustic : g_tileA, time, c0, c, divisor);
		dev->SetPixelShaderConstantF(0, c0, 1);
		dev->SetPixelShaderConstantF(8, c[0], kWaves);
		dev->SetRenderState(D3DRS_ALPHABLENDENABLE, k ? TRUE : FALSE);
		core::DrawFullscreen(dev);
	}

	// The light, a depth in each channel.
	float vsWas[2][4] = {};
	dev->GetVertexShaderConstantF(0, vsWas[0], 2);
	DWORD sampWas[kStateCount] = {};
	for (int i = 0; i < kStateCount; i++)
		dev->GetSamplerState(D3DVERTEXTEXTURESAMPLER0, kStates[i], &sampWas[i]);
	core::SetTarget(dev, g_causticsScratch.surf, pixels, pixels);
	D.ColorFill(dev, g_causticsScratch.surf, nullptr, 0);
	D.SetTexture(dev, D3DVERTEXTEXTURESAMPLER0, g_causticWaves.tex);
	wrap(D3DVERTEXTEXTURESAMPLER0, D3DTEXF_POINT, D3DTEXF_NONE);
	D.SetVertexShader(dev, g_vsSplat);
	D.SetPixelShader(dev, g_psSplat);
	dev->SetVertexDeclaration(g_gridDecl);
	dev->SetStreamSource(0, g_gridVb, 0, 2 * sizeof(float));
	dev->SetIndices(g_gridIb);
	const float size[4] = { (float)pixels, 0, 0, 0 };
	D.SetVertexShaderConstantF(dev, 1, size, 1);
	dev->SetPixelShaderConstantF(1, size, 1);
	float depth = kCausticDepth0; // over the wave size, as is the tile's size
	for (int k = 0; k < kCausticDepths; k++, depth *= kCausticRatio)
	{
		dev->SetRenderState(D3DRS_COLORWRITEENABLE, 1u << k);
		for (int y = -margin; y < grid + margin; y += kCausticChunk)
			for (int x = -margin; x < grid + margin; x += kCausticChunk)
			{
				const float c0[4] = { (float)x, (float)y, 1.0f / (float)grid, kCausticBend * depth * g_set.waveStrength / kTileA };
				D.SetVertexShaderConstantF(dev, 0, c0, 1);
				dev->DrawIndexedPrimitive(D3DPT_TRIANGLELIST, 0, 0, (kCausticChunk + 1) * (kCausticChunk + 1), 0, 2 * kCausticChunk * kCausticChunk);
			}
	}
	D.SetTexture(dev, D3DVERTEXTEXTURESAMPLER0, nullptr); // the state block puts the game's back
	for (int i = 0; i < kStateCount; i++)
		D.SetSamplerState(dev, D3DVERTEXTEXTURESAMPLER0, kStates[i], sampWas[i]);
	D.SetVertexShaderConstantF(dev, 0, vsWas[0], 2);

	// Level 0 smoothed a little; each further level from the one above. Drawn into the scratch texture
	// and copied (same size, no filtering), as a texture can't be read while it's drawn to.
	dev->SetRenderState(D3DRS_COLORWRITEENABLE, 0xF);
	dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
	dev->SetVertexDeclaration(g_decl);
	D.SetVertexShader(dev, g_vsFull);
	D.SetPixelShader(dev, g_psCausticsFilter);
	wrap(0, D3DTEXF_LINEAR, D3DTEXF_POINT);
	for (UINT l = 0; l < (UINT)CausticLevels(divisor); l++)
	{
		IDirect3DSurface9 *to = nullptr, *copy = nullptr;
		if (FAILED((l ? g_causticsScratch : g_caustics).tex->GetSurfaceLevel(l, &to)))
			break;
		const float src = (float)(pixels >> (l ? l - 1 : 0));
		const float c0[4] = { 1.0f / (float)(pixels >> l), (l ? 0.75f : 0.5f) / src, l ? (float)(l - 1) : 0.0f, l ? 0.0f : kCausticSunBlur / (float)kCausticSize };
		dev->SetPixelShaderConstantF(0, c0, 1);
		D.SetTexture(dev, 0, (l ? g_caustics : g_causticsScratch).tex);
		core::SetTarget(dev, to, pixels >> l, pixels >> l);
		core::DrawFullscreen(dev);
		if (l && SUCCEEDED(g_caustics.tex->GetSurfaceLevel(l, &copy)))
		{
			D.StretchRect(dev, to, nullptr, copy, nullptr, D3DTEXF_NONE);
			copy->Release();
		}
		to->Release();
	}
	D.SetTexture(dev, 0, nullptr);
}

static void MakeTiles(IDirect3DDevice9* dev)
{
	BuildTiles();
	const double time = g_waveClock.Advance(Seconds(), g_set.waveSpeed);
	if (g_causticsDivisor != (UINT)g_set.causticsDivisor)
	{
		ReleaseCaustics(); // other sizes
		g_causticsDivisor = (UINT)g_set.causticsDivisor;
		g_causticsRetry.Reset();
	}
	const bool caustics = g_set.caustics > 0.0f && (g_causticsDivisor > 1 || EnsureBedLight(dev)) && EnsureCaustics(dev);
	g_passState.Save(dev);
	g_passState.BeginPasses(dev, g_decl, g_vsFull);
	dev->SetPixelShader(g_psWaves);
	DrawTile(dev, g_waveA, g_tileA, time);
	DrawTile(dev, g_waveB, g_tileB, time);
	if (caustics)
	{
		MakeCaustics(dev, time);
		g_causticsFrame = core::Scene().frame;
	}
	g_passState.Restore(dev);
}

// Whether the settings give the waves any height to march through.
static bool HasRelief() { return g_set.waveDepth > 0.0f && g_set.waveStrength > 0.0f; }

// The pre-pass's targets for the frame (before its first water draw): cleared to nothing made, as the
// refraction looks at places of the screen where no water has drawn yet, or none will.
static void ClearPrePassTargets(IDirect3DDevice9* dev)
{
	const unsigned frame = core::Scene().frame;
	if (g_causticsFrame == frame && g_causticsDivisor > 1)
		D.ColorFill(dev, g_causticLight.surf, nullptr, D3DCOLOR_ARGB(255, 255, 255, 255)); // no change
	const bool bed = ((g_causticsFrame == frame && g_causticsDivisor == 1) || HasRelief()) && EnsureBedLight(dev), ssr = g_set.ssr > 0.0f && EnsureSsr(dev);
	if (bed)
	{
		D.ColorFill(dev, g_bedLight.surf, nullptr, D3DCOLOR_ARGB(0, 255, 255, 255)); // 1: the light as it is; alpha 0: no relief
		g_bedFrame = frame;
	}
	if (ssr)
	{
		D.ColorFill(dev, g_ssr.surf, nullptr, 0); // no hit
		g_ssrFrame = frame;
	}
	HRESULT hr = S_OK;
	if (bed && ssr && g_ssrDivisor == 1 && g_bothOk && (FAILED(hr = CreatePrePassShaders(dev, PRE_BOTH)) || FAILED(hr = CreatePrePassShaders(dev, PRE_RELIEF_SSR))))
	{
		LogWarn("Water: could not create the shaders for the wave depth, caustics and screen-space reflections at once "
				"(0x%08lX): no screen-space reflections at full resolution while either of the others is on.", hr);
		g_bothOk = false;
	}
}

// ---- The swap ----------------------------------------------------------------------------------

static void SetWaveSampler(IDirect3DDevice9* dev, DWORD s) // the caustics' pattern too
{
	D.SetSamplerState(dev, s, D3DSAMP_ADDRESSU, D3DTADDRESS_WRAP);
	D.SetSamplerState(dev, s, D3DSAMP_ADDRESSV, D3DTADDRESS_WRAP);
	D.SetSamplerState(dev, s, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
	D.SetSamplerState(dev, s, D3DSAMP_MINFILTER, g_aniso ? D3DTEXF_ANISOTROPIC : D3DTEXF_LINEAR);
	D.SetSamplerState(dev, s, D3DSAMP_MIPFILTER, D3DTEXF_LINEAR);
	D.SetSamplerState(dev, s, D3DSAMP_MAXANISOTROPY, g_aniso ? g_maxAniso : 1);
	D.SetSamplerState(dev, s, D3DSAMP_MIPMAPLODBIAS, 0);
	D.SetSamplerState(dev, s, D3DSAMP_MAXMIPLEVEL, 0);
	D.SetSamplerState(dev, s, D3DSAMP_SRGBTEXTURE, FALSE);
}

// The scene copy on sampler 1.
static void SetSceneSampler(IDirect3DDevice9* dev)
{
	D.SetTexture(dev, kSamplerScene, g_copy.tex);
	D.SetSamplerState(dev, kSamplerScene, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
	D.SetSamplerState(dev, kSamplerScene, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
	D.SetSamplerState(dev, kSamplerScene, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
	D.SetSamplerState(dev, kSamplerScene, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
	D.SetSamplerState(dev, kSamplerScene, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
	D.SetSamplerState(dev, kSamplerScene, D3DSAMP_MIPMAPLODBIAS, 0);
	D.SetSamplerState(dev, kSamplerScene, D3DSAMP_SRGBTEXTURE, FALSE);
}

// What the pre-pass made, for PS_Water (after the pre-pass: a texture can't be bound while it's drawn into).
// None where nothing was made for this draw: PS_Water's strengths are 0 then (Swap), and it isn't used.
static void SetPrePassTextures(IDirect3DDevice9* dev, int made)
{
	D.SetTexture(dev, kSamplerBedLight, made & MADE_BED ? g_bedLight.tex : nullptr);
	D.SetTexture(dev, kSamplerSsr, made & MADE_SSR ? g_ssr.tex : nullptr);
	if (made & MADE_LIGHT) // in the pattern's place, which nothing after them reads
	{
		D.SetTexture(dev, kSamplerPattern, g_causticLight.tex);
		core::SetSamplerClamp(dev, kSamplerPattern, D3DTEXF_LINEAR);
	}
}

// How much it's night, 0-1: from the game's clock (full from 21:00 to 5:00, none from 7:00 to 19:00,
// smoothly in between). Where the clock can't be read, from the light falling on a level surface
// (the ambient cube's top face and the sun's colour times its height, at c28 and c52-53, where the
// swap has put them): full below 0.05, none above 0.4.
static float Night(IDirect3DDevice9* dev)
{
	const float h = core::TimeOfDay_Hour();
	float n;
	if (h >= 0.0f)
	{
		const float x = h < 12.0f ? (7.0f - h) / 2.0f : (h - 19.0f) / 2.0f;
		n = Clamp(x, 0.0f, 1.0f);
	}
	else
	{
		float amb[4] = {}, sun[2][4] = {};
		dev->GetPixelShaderConstantF(28, amb, 1);
		dev->GetPixelShaderConstantF(52, sun[0], 2);
		const float lum[3] = { 0.2126f, 0.7152f, 0.0722f };
		float level = 0.0f;
		for (int k = 0; k < 3; k++)
			level += lum[k] * (amb[k] * amb[3] + sun[1][k] * Clamp(sun[0][2], 0.0f, 1.0f));
		n = Clamp((0.4f - level) / 0.35f, 0.0f, 1.0f);
	}
	return n * n * (3.0f - 2.0f * n);
}

// The plain water material's water colour's luminance (0.07 0.09 0.07): the lagoon material's is brought down to it.
static const float kPlainWaterLum = 0.08f;

static void Swap(IDirect3DDevice9* dev)
{
	g_drawState->Capture();
	// A variant's constants where PS_Water reads them: read them all before writing any.
	float moved[kConstCount + 1][6][4];
	for (int i = 0; i < g_cur.remapCount; i++)
	{
		if (g_cur.remap[i].from >= 0)
			dev->GetPixelShaderConstantF(g_cur.remap[i].from, moved[i][0], g_cur.remap[i].count);
		else
			for (int r = 0; r < g_cur.remap[i].count; r++)
				for (int k = 0; k < 4; k++)
					moved[i][r][k] = g_cur.remap[i].from == -1 ? 1.0f : 0.0f;
	}
	for (int i = 0; i < g_cur.remapCount; i++)
		dev->SetPixelShaderConstantF(g_cur.remap[i].to, moved[i][0], g_cur.remap[i].count);

	const float a = kSwellAngle * 3.14159265f / 180.0f;
	const float s = g_set.waveSize;
	// Extinction per metre relative to clarity: red goes first, green last (canal and lagoon water
	// is green-blue); 1 / clarity scales it, so at the clarity distance green is down to 1 / e.
	// The tint's hue (not its brightness: the tint over its mean) divides it, so a channel tinted up
	// is absorbed less and what's seen through deep water takes the same hue as the water body (the
	// game's colour times the tint). At tint 1, 1, 1 it divides by exactly 1.
	// The colour multipliers: the tint, then saturation and brightness of the tinted colour, made
	// here from the game's colour (c138, where the copy above put it) as multipliers of it. At tint,
	// saturation and brightness 1 they are exactly the tint.
	float tint[3];
	{
		float wc[4] = {};
		dev->GetPixelShaderConstantF(138, wc, 1);
		float col[3], lum = 0.0f;
		for (int k = 0; k < 3; k++)
		{
			col[k] = wc[k] * g_set.tint[k];
			lum += col[k] * (k == 0 ? 0.2126f : k == 1 ? 0.7152f : 0.0722f);
		}
		for (int k = 0; k < 3; k++)
		{
			const float out = (lum + (col[k] - lum) * g_set.saturation) * g_set.brightness;
			// A channel the game's colour lacks can't be multiplied up: it keeps the tint (times the brightness).
			tint[k] = wc[k] > 1e-4f ? (out > 0.0f ? out : 0.0f) / wc[k] : g_set.tint[k] * g_set.brightness;
		}
		// The lagoon material (Venice and others: the one with a far reflection colour) has a water
		// colour ~3.5x brighter (0.16 0.25 0.20) than the plain one's (0.07 0.09 0.07): its shader draws
		// the water near opaque and uses the colour differently. As the water body's colour it glows, so
		// it's brought down to the plain material's brightness (luminance ~0.08), its hue kept.
		if (g_cur.refl2Reg >= 0)
		{
			const float wl = wc[0] * 0.2126f + wc[1] * 0.7152f + wc[2] * 0.0722f;
			const float scale = wl > kPlainWaterLum ? kPlainWaterLum / wl : 1.0f;
			for (int k = 0; k < 3; k++)
				tint[k] *= scale;
		}
	}
	const float tintMean = (tint[0] + tint[1] + tint[2]) / 3.0f;
	float hue[3];
	for (int k = 0; k < 3; k++)
		hue[k] = tintMean > 1e-3f ? Clamp(tint[k] / tintMean, 0.05f, 3.0f) : 1.0f;
	// The far reflection colour: the lagoon material's (c152 / c154, which the copies above don't
	// touch), else the one reflection colour (c148, where the copies above put it).
	float refl2[4] = {}, reflDist[4] = {};
	if (g_cur.refl2Reg >= 0)
	{
		dev->GetPixelShaderConstantF(g_cur.refl2Reg, refl2, 1);
		dev->GetPixelShaderConstantF(g_cur.reflDistReg, reflDist, 1);
		refl2[3] = reflDist[0] > 1.0f ? 1.0f / reflDist[0] : 0.0f;
	}
	else
	{
		dev->GetPixelShaderConstantF(148, refl2, 1);
		refl2[3] = 0.0f;
	}
	// Night (0-1, Night()): the water's own light and its reflection lifted by the settings.
	const float night = Night(dev);
	// TAA's water mask for this draw: while TAA runs (it reads the mask), not in the "which water draw"
	// view (a shader without the mask output).
	const bool maskOn = g_mask.tex && core::Scene().taa.running && g_set.debugView != kDebugViewDraws;
	// What this draw's pre-pass makes. Its strength is 0 below for what it doesn't. (With one render target only,
	// the relief and the caustics go before the reflections: the planar ones are still there.)
	const unsigned now = core::Scene().frame;
	const bool pre = g_set.debugView != kDebugViewDraws, bed = pre && g_bedFrame == now;
	const bool causticsLow = pre && g_causticsDivisor > 1 && g_set.caustics > 0.0f && g_causticsFrame == now;
	const bool relief = bed && HasRelief(), causticsFull = bed && g_causticsDivisor == 1 && g_set.caustics > 0.0f && g_causticsFrame == now;
	const bool caustics = causticsFull || causticsLow, full = relief || causticsFull;
	const bool ssr = pre && g_set.ssr > 0.0f && g_ssrFrame == now && (!full || g_ssrDivisor > 1 || g_bothOk);
	const bool ssrLow = ssr && g_ssrDivisor > 1, ssrFull = ssr && !ssrLow;
	g_prePlanned = g_preDone = g_preMade = 0;
	if (full || ssrFull)
		g_prePlan[g_prePlanned++] = causticsFull ? (ssrFull ? PRE_BOTH : PRE_CAUSTICS) : relief ? (ssrFull ? PRE_RELIEF_SSR : PRE_RELIEF) : PRE_SSR;
	if (causticsLow)
		g_prePlan[g_prePlanned++] = PRE_CAUSTICS_LOW;
	if (ssrLow)
		g_prePlan[g_prePlanned++] = PRE_SSR_LOW;
	// A smaller target's size and offset (c_SsrRes, c_CausticsRes).
	float ssrRes[4] = {}, causticsRes[4] = {};
	const auto lowRes = [](float res[4], UINT divisor) {
		const float w = (float)LowSize(g_w, divisor), h = (float)LowSize(g_h, divisor);
		res[0] = 1.0f / w;
		res[1] = 1.0f / h;
		res[2] = 0.5f / w - 0.5f / (float)g_w;
		res[3] = 0.5f / h - 0.5f / (float)g_h;
	};
	if (ssrLow)
		lowRes(ssrRes, g_ssrDivisor);
	if (causticsLow)
		lowRes(causticsRes, g_causticsDivisor);
	const Relief rel = MakeRelief(g_tileA, g_tileB, relief ? g_set.waveDepth * g_set.waveStrength : 0.0f, g_set.rippleDepth);
	float onX[4], onY[4];
	OnTiles(g_tileA, onX, onY);
	// The shade on what's under the water: the sun shadow matrix the game gave the water's vertex shader.
	float light[3][4] = {};
	int lightReg = -1;
	EnterCriticalSection(&g_mapLock);
	auto vsLight = g_vsLight.find(g_curVs);
	if (vsLight != g_vsLight.end())
		lightReg = vsLight->second;
	LeaveCriticalSection(&g_mapLock);
	const bool haveLight = lightReg >= 0 && SUCCEEDED(dev->GetVertexShaderConstantF(lightReg, light[0], 3));
	if (!g_lightLogged && !(g_cur.layout & LAYOUT_NS))
	{
		g_lightLogged = true;
		LogInfo("Water: the sun shadow matrix %s.", haveLight ? "found: caustics take the shade on what's under the water"
															  : "NOT found in the water's vertex shader: caustics take the water surface's shade");
	}
	const float c[kOurConstCount][4] = {
		{ rel.grazing, rel.eye, 1.0f / g_tileB.size, 1.0f },
		{ cosf(a), sinf(a), kSwellWeight, g_set.waveStrength },
		{ 1.0f / g_set.clarity, g_set.refraction, g_set.reflectionDistortion, g_set.sunGlints },
		{ 0.12f * s, 0.35f * s, g_set.shoreFoam, (float)g_set.debugView },
		{ 0.0004f, 0.0003f, 40.0f, 0.0f },
		{ 2.4f / hue[0], 1.0f / hue[1], 1.15f / hue[2], g_set.waveFresnel },
		{ tint[0], tint[1], tint[2], core::Location_WaterLevel() },
		{ 1.0f + g_set.nightBrightness * night, 1.0f + g_set.nightReflections * night, night, g_set.reflectionStrength },
		// Screen-space reflections: traced up to 2 km (or off the screen); a hit is up to 0.3 m (and 2% of the
		// depth, and the step) behind what the depth buffer shows.
		{ ssr ? g_set.ssr : 0.0f, 2000.0f, 0.3f, 0.02f },
		{ refl2[0], refl2[1], refl2[2], refl2[3] },
		// Where the screen-space reflections' steps start (a fraction of a step, per pixel): moved on every
		// frame while TAA averages them, the same every frame without it.
		// Not on the water while TAA's water mask keeps its averaging short there: the noise would show.
		{ maskOn ? 0.0f : core::Scene_NoiseOffset(), g_set.causticsShade, haveLight ? 1.0f : 0.0f, rel.low },
		// The wave Fresnel with distance (c_Absorb.w the near value): far minus near (0 with the curve off), 1 / distance, curve.
		{ g_set.waveFresnelCurve > 0.0f ? g_set.waveFresnelFar - g_set.waveFresnel : 0.0f, 1.0f / g_set.waveFresnelDistance,
			g_set.waveFresnelCurve > 0.0f ? g_set.waveFresnelCurve : 1.0f, 0.0f },
		// The caustics: faint by moonlight (mostly the art's own blue light at night, not a sharp moon's);
		// the pattern washes out over twice the clarity (murky water scatters it).
		{ (caustics ? g_set.caustics : 0.0f) * (1.0f - 0.7f * night), 1.0f / (g_tileA.size * g_set.causticsSize), 0.5f / g_set.clarity,
			1.0f / (kCausticDepth0 * s * g_set.causticsSize) },
		{ light[0][0], light[0][1], light[0][2], light[0][3] },
		{ light[1][0], light[1][1], light[1][2], light[1][3] },
		{ light[2][0], light[2][1], light[2][2], light[2][3] },
		{ rel.tileA, rel.swell, rel.sd, rel.top },
		{ onX[0], onX[1], onX[2], onX[3] },
		{ onY[0], onY[1], onY[2], onY[3] },
		{ rel.ripples, rel.slope, rel.step, rel.reach },
		{ ssrRes[0], ssrRes[1], ssrRes[2], ssrRes[3] },
		{ causticsRes[0], causticsRes[1], causticsRes[2], causticsRes[3] },
	};
	dev->SetPixelShaderConstantF(kOurConstReg, c[0], kOurConstCount);

	SetSceneSampler(dev);
	D.SetTexture(dev, kSamplerWaveA, g_waveA.tex);
	SetWaveSampler(dev, kSamplerWaveA);
	D.SetTexture(dev, kSamplerWaveB, g_waveB.tex);
	SetWaveSampler(dev, kSamplerWaveB);
	if (caustics)
	{
		D.SetTexture(dev, kSamplerPattern, g_caustics.tex);
		SetWaveSampler(dev, kSamplerPattern);
	}
	core::SetSamplerClamp(dev, kSamplerBedLight, D3DTEXF_LINEAR); // like the scene copy: the refraction reads both
	core::SetSamplerClamp(dev, kSamplerSsr, ssrLow ? D3DTEXF_LINEAR : D3DTEXF_POINT); // full size: this very pixel's
	SetPrePassTextures(dev, 0); // the pre-pass draws into them first

	// Blended over the straight view of what's under it only at the soft edge (alpha); everywhere
	// else PS_Water's colour already holds what shows through.
	dev->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
	dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
	dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
	dev->SetRenderState(D3DRS_BLENDOP, D3DBLENDOP_ADD);
	dev->SetRenderState(D3DRS_SEPARATEALPHABLENDENABLE, FALSE);
	dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
	// Depth writes are left as the game set them (on): the water's depth hides what the game draws
	// after it under the surface (seen as black holes under a boat and a bridge with them off,
	// 2026-12-17). Turning them off had been tried against Venice's overlapping water meshes
	// pulsing through each other; that pulsing was fixed otherwise, and Venice is fine with them on.
	g_mainPs = g_psWater[g_cur.layout];
	D.SetPixelShader(dev, g_mainPs);
	g_swapped = true;
	if (maskOn)
	{
		const unsigned frame = core::Scene().frame;
		if (g_maskFrame != frame)
		{
			D.ColorFill(dev, g_mask.surf, nullptr, 0);
			g_maskFrame = frame;
		}
		// Render target 1 is unbound at the game's water draws (the 2026-12-10 dump), but put back
		// whatever it was. Not through the hooks: the scene tracker and TAA mustn't see it.
		g_oldRt1 = nullptr;
		dev->GetRenderTarget(1, &g_oldRt1);
		D.SetRenderTarget(dev, 1, g_mask.surf);
		dev->SetRenderState(D3DRS_COLORWRITEENABLE1, 0xF);
		g_maskBound = true;
		core::Scene_SetWaterMask(g_mask.tex);
	}
	if (g_set.debugView == kDebugViewDraws)
	{
		static const float kDrawColours[8][4] = { { 1, 0, 0, 1 }, { 0, 1, 0, 1 }, { 0, 0, 1, 1 }, { 1, 1, 0, 1 }, { 1, 0, 1, 1 }, { 0, 1, 1, 1 },
			{ 1, 0.5f, 0, 1 }, { 1, 1, 1, 1 } };
		dev->SetPixelShaderConstantF(kOurConstReg + 6, kDrawColours[g_drawsThisFrame % 8], 1);
		dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
		D.SetPixelShader(dev, g_psDraw);
	}
	// The "which water draw" debug view: the first frame drawn with it logs each water draw, so two
	// water surfaces meeting can be told apart (their shader and material colours).
	if (g_set.debugView == kDebugViewDraws && g_logDraws)
	{
		float wc[4] = {}, rc[4] = {};
		dev->GetPixelShaderConstantF(138, wc, 1);
		dev->GetPixelShaderConstantF(148, rc, 1);
		static const char* const kColours[] = { "red", "green", "blue", "yellow", "magenta", "cyan", "orange", "white" };
		LogInfo("Water draw %d (%s): shader %08X, layout %d, %s; water colour %.3f %.3f %.3f, reflection colour %.3f %.3f %.3f, far "
				"reflection colour %.3f %.3f %.3f at %.0f m.",
			g_drawsThisFrame, kColours[g_drawsThisFrame % 8], g_cur.hash, g_cur.layout, (g_cur.layout & LAYOUT_NS) ? "no sun shadow" : "sun shadow",
			(double)wc[0], (double)wc[1], (double)wc[2], (double)rc[0], (double)rc[1], (double)rc[2], (double)refl2[0], (double)refl2[1],
			(double)refl2[2], refl2[3] > 0.0f ? (double)(1.0f / refl2[3]) : 0.0);
	}
}

void Water_BeforeDraw(IDirect3DDevice9* dev)
{
	if (!g_enabled)
		return;
	const core::SceneState& S = core::Scene();
	if (!g_curIsWater)
	{
		// Something else drawn into the scene: the copy no longer shows what's under the next water.
		// Only before the first water draw, though: a copy taken after that would hold the water
		// already drawn, and later pieces would refract it (doubled reflection, darker water, seams).
		if (g_copyValid && S.rt0 == S.sceneColour && g_drawsThisFrame == 0)
			g_copyValid = false;
		return;
	}
	g_skipReason = 0;
	if (!g_set.on || LeftToGameHere())
		return;
	if (!g_canRead || S.pureDevice)
		g_skipReason = 1;
	else if (g_failed)
		g_skipReason = 2;
	else if (!S.passSeen || !S.sceneColour || S.rt0 != S.sceneColour || !S.sceneColourTexture)
		g_skipReason = 3; // not into this frame's scene (another pass, the reflection, a menu preview)
	else if (core::Scene_MsaaRecently())
		g_skipReason = 4;
	if (g_skipReason)
		return;
	D3DSURFACE_DESC sd = {};
	if (FAILED(S.sceneColour->GetDesc(&sd)) || sd.MultiSampleType != D3DMULTISAMPLE_NONE)
	{
		g_skipReason = 4;
		return;
	}
	if (!EnsureResources(dev, sd.Width, sd.Height, sd.Format))
	{
		g_skipReason = g_failed ? 2 : 5;
		return;
	}
	const bool tiles = g_wavesFrame != S.frame, copy = !g_copyValid;
	if (tiles || copy)
		core::GpuTimer_Begin(dev, core::GT_WATER);
	if (tiles)
	{
		MakeTiles(dev);
		ClearPrePassTargets(dev);
		g_wavesFrame = S.frame;
	}
	if (copy)
	{
		D.StretchRect(dev, S.sceneColour, nullptr, g_copy.surf, nullptr, D3DTEXF_POINT);
		// Without the AO: on the bed around Ezio's legs it looked like a shadow on the water itself.
		AO_PutBack(dev, g_copy.surf, S.sceneColour);
		g_copyValid = true;
	}
	if (tiles || copy)
		core::GpuTimer_End(core::GT_WATER);
	Swap(dev);
	g_drawsThisFrame++;
	if (!g_firstLogged)
	{
		g_firstLogged = true;
		LogInfo("Water: first water drawn (shader %08X).", g_cur.hash);
	}
}

// The pre-pass: the water mesh into the relief's and caustics' target and the reflections' first (shaders/water.hlsl).
// Same vertex shader, constants, textures and depth test as the draw itself (so only where it will show);
// the targets, the shader and these states change, and AfterPrePass puts them back. (The alpha test is off
// already: Swap.) Caustics and reflections at a lower resolution come in passes of their own after it, which read
// the relief it made: scaled down, and without the depth test (the depth buffer is the scene's size: their
// shaders look at the scene's depth themselves).
static const DWORD kPrePassStates[][2] = {
	{ D3DRS_ALPHABLENDENABLE, FALSE }, // each target has its own meaning, and render targets share the blending
	{ D3DRS_ZWRITEENABLE, FALSE },
	{ D3DRS_STENCILWRITEMASK, 0 },
	{ D3DRS_COLORWRITEENABLE, 0xF },
	{ D3DRS_COLORWRITEENABLE1, 0xF },
	{ D3DRS_SRGBWRITEENABLE, FALSE },
	// From here for the smaller target only.
	{ D3DRS_ZENABLE, D3DZB_FALSE },
	{ D3DRS_STENCILENABLE, FALSE },
};
static const int kPrePassLowStates = 2;
static const int kPrePassStateCount = sizeof(kPrePassStates) / sizeof(kPrePassStates[0]);
static DWORD g_prePassWas[kPrePassStateCount];
static int g_prePassStates; // how many of them this pass changed
static IDirect3DSurface9* g_prePassRt[2]; // the draw's own targets (referenced)
static D3DVIEWPORT9 g_prePassVp;
static RECT g_prePassScissor;

bool Water_BeforePrePass(IDirect3DDevice9* dev)
{
	if (!g_swapped || g_preDone == g_prePlanned)
		return false;
	const int kind = g_prePlan[g_preDone], makes = kPreMakes[kind];
	const bool low = kind == PRE_CAUSTICS_LOW || kind == PRE_SSR_LOW;
	if (FAILED(dev->GetRenderTarget(0, &g_prePassRt[0])) || !g_prePassRt[0])
	{
		g_prePassRt[0] = nullptr;
		for (; g_preDone < g_prePlanned; g_preDone++)
			g_preMade |= kPreMakes[g_prePlan[g_preDone]];
		SetPrePassTextures(dev, g_preMade); // as cleared: nothing made
		return false;
	}
	core::GpuTimer_Begin(dev, core::GT_WATER);
	dev->GetViewport(&g_prePassVp);
	dev->GetScissorRect(&g_prePassScissor);
	// Render target 1: TAA's water mask while it's bound (Swap), else the game's (none).
	g_prePassRt[1] = nullptr;
	dev->GetRenderTarget(1, &g_prePassRt[1]);
	D.SetRenderTarget(dev, 0, makes & MADE_BED ? g_bedLight.surf : makes & MADE_LIGHT ? g_causticLight.surf : g_ssr.surf); // resets the viewport and the scissor rectangle
	D.SetRenderTarget(dev, 1, makes == (MADE_BED | MADE_SSR) ? g_ssr.surf : nullptr);
	D3DVIEWPORT9 vp = g_prePassVp;
	RECT scissor = g_prePassScissor;
	if (low)
	{
		const UINT divisor = kind == PRE_SSR_LOW ? g_ssrDivisor : g_causticsDivisor, w = LowSize(g_w, divisor), h = LowSize(g_h, divisor);
		vp.X = vp.X * w / g_w;
		vp.Y = vp.Y * h / g_h;
		vp.Width = vp.Width * w / g_w ? vp.Width * w / g_w : 1;
		vp.Height = vp.Height * h / g_h ? vp.Height * h / g_h : 1;
		scissor.left = scissor.left * (LONG)w / (LONG)g_w;
		scissor.top = scissor.top * (LONG)h / (LONG)g_h;
		scissor.right = (scissor.right * (LONG)w + (LONG)g_w - 1) / (LONG)g_w;
		scissor.bottom = (scissor.bottom * (LONG)h + (LONG)g_h - 1) / (LONG)g_h;
	}
	D.SetViewport(dev, &vp);
	dev->SetScissorRect(&scissor);
	g_prePassStates = low ? kPrePassStateCount : kPrePassStateCount - kPrePassLowStates;
	for (int i = 0; i < g_prePassStates; i++)
	{
		dev->GetRenderState((D3DRENDERSTATETYPE)kPrePassStates[i][0], &g_prePassWas[i]);
		dev->SetRenderState((D3DRENDERSTATETYPE)kPrePassStates[i][0], kPrePassStates[i][1]);
	}
	D.SetPixelShader(dev, g_psPre[kind][g_cur.layout]);
	g_preDone++;
	g_preMade |= makes;
	return true;
}

void Water_AfterPrePass(IDirect3DDevice9* dev)
{
	D.SetPixelShader(dev, g_mainPs);
	for (int i = 0; i < g_prePassStates; i++)
		dev->SetRenderState((D3DRENDERSTATETYPE)kPrePassStates[i][0], g_prePassWas[i]);
	for (DWORD i = 0; i < 2; i++)
	{
		D.SetRenderTarget(dev, i, g_prePassRt[i]);
		core::ReleaseObject(g_prePassRt[i]);
	}
	D.SetViewport(dev, &g_prePassVp);
	dev->SetScissorRect(&g_prePassScissor);
	SetPrePassTextures(dev, g_preMade); // targets no more
	core::GpuTimer_End(core::GT_WATER);
}

void Water_AfterDraw(IDirect3DDevice9* dev)
{
	if (!g_swapped)
		return;
	g_swapped = false;
	g_prePlanned = g_preDone = g_preMade = 0;
	g_drawState->Apply();
	if (g_maskBound)
	{
		g_maskBound = false;
		D.SetRenderTarget(dev, 1, g_oldRt1);
		if (g_oldRt1)
			g_oldRt1->Release();
		g_oldRt1 = nullptr;
	}
}

void Water_OnPresent(IDirect3DDevice9*)
{
	if (!g_enabled)
		return;
	g_drawsLastFrame = g_drawsThisFrame;
	if (g_set.debugView != kDebugViewDraws)
		g_logDraws = true; // log again the next time the view is chosen
	else if (g_drawsThisFrame > 0 && g_logDraws)
	{
		g_logDraws = false;
		LogInfo("Water: %d water draws this frame (the \"which water draw\" debug view).", g_drawsThisFrame);
	}
	g_drawsThisFrame = 0;
	g_copyValid = false;
	UpdateLocation();
}

void Water_OnLostDevice()
{
	ReleaseTargets();
	g_retry.Reset();
	g_causticsRetry.Reset();
	g_bedRetry.Reset();
	g_ssrRetry.Reset();
	g_prePlanned = g_preDone = g_preMade = 0;
	g_copyValid = false;
	g_swapped = false;
	g_wavesFrame = ~0u;
	g_maskBound = false;
	core::ReleaseObject(g_oldRt1);
	core::ReleaseObject(g_prePassRt[0]);
	core::ReleaseObject(g_prePassRt[1]);
}

void Water_OnDeviceDestroyed()
{
	Water_OnLostDevice(); // the draw state block too
	// Made again on the new device.
	core::ReleaseObject(g_vsFull);
	core::ReleaseObject(g_psWaves);
	core::ReleaseObject(g_psDraw);
	for (IDirect3DPixelShader9*& ps : g_psWater)
		core::ReleaseObject(ps);
	for (auto& kind : g_psPre)
		for (IDirect3DPixelShader9*& ps : kind)
			core::ReleaseObject(ps);
	core::ReleaseObject(g_gridDecl);
	core::ReleaseObject(g_vsSplat);
	core::ReleaseObject(g_psSplat);
	core::ReleaseObject(g_psCausticsFilter);
	g_decl = nullptr; // not ours (core::FullscreenDecl)
	g_curIsWater = false;
	g_curVs = nullptr;
}

const char* Water_Status()
{
	static char buf[96];
	if (!g_enabled)
		return "disabled in the ini";
	if (!g_canRead)
		return "unavailable: pure device";
	if (g_failed)
		return "unavailable (see AC2ShadowOverhaul.log)";
	if (!g_set.on)
		return "off (the game's water)";
	if (LeftToGameHere())
		return "off here (\"Water in other places\" is off)";
	if (g_retry.Waiting())
		return "waiting: could not create its textures, trying again";
	if (g_recognised == 0)
		return g_rejected ? "the game's water shader has an unknown layout (see the log)" : "waiting for the game's water shader";
	if (g_drawsLastFrame > 0)
	{
		snprintf(buf, sizeof(buf), "working (%d water draw%s)", g_drawsLastFrame, g_drawsLastFrame == 1 ? "" : "s");
		return buf;
	}
	if (g_skipReason == 4)
		return "not working: the game's anti-aliasing (MSAA) is on";
	return "no water in view";
}

static struct Startup
{
	Startup()
	{
		InitializeCriticalSection(&g_mapLock);
		InitClock();
	}
} g_startup;

} // namespace water
