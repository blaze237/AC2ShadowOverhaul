// Water: the game's canal, river and lagoon water drawn with a new pixel shader.
//
// AC2 draws its water after the opaque pass, the AO composite, the sky and the decals, alpha-blended
// over the scene with one pixel shader (93A7C4A2 in the 2026-12-10 dump, recognised here by its
// constant table: WaterColor_*, g_ReflectionSampler, g_DepthSampler). That shader tints the scene
// behind by a depth fade, adds a planar reflection (the game renders the scene mirrored into a half
// resolution target first, T67 in the dump) bent by a scrolling normal map, and the sun's highlight.
// Nothing under the surface moves with the waves, and the waves are three layers of one texture.
//
// At each of its draws, this swaps in shaders/water.hlsl's PS_Water, which uses the same vertex shader
// outputs and the game's own constants and textures, and adds:
//  - refraction: a copy of the scene colour taken just before the first water draw of the frame,
//    sampled where the waves bend the view (and straight where the bent view would show something in
//    front of the water), absorbed along the length of the view ray under water (the game's z/w
//    target gives the bottom), with the water body's own colour scattered in where it gets deep;
//  - waves: two animated wave tiles made every frame (sums of directional waves with real speeds for
//    their lengths, chosen round a wind direction; some run the other way, as waves bounce off canal
//    walls), sampled three times at different sizes; their mipmaps carry the slope variance, which
//    widens the sun's highlight in the distance instead of letting it alias;
//  - the reflection through the wave normals with Schlick Fresnel; sun glints (Beckmann) with the
//    game's shadow map and cloud shadows; foam where the water meets walls and steps; the game's fog.
// Everything the swap changes is put back after the draw (a recorded state block), so the game's
// next draws see the state they expect.
// While TAA runs, the swapped draws also mark TAA's water mask (render target 1; core/scene.h
// SceneState::waterMask), so TAA averages fewer frames there and the moving waves don't go flat.
//
// It needs the game's z/w target and scene colour, so not with the game's MSAA, and readable
// constants (not a pure device). The menu is opened from the main menu (water/menu.cpp).
#pragma once

#include <windows.h>
#include <d3d9.h>

namespace water
{

struct WaterSettings
{
	bool on;
	float waveSize;     // scale of the wave tiles (1 = waves up to 6 m long on 10 m tiles)
	float waveStrength; // slope scale
	float waveSpeed;    // time scale
	float windDirection; // degrees, the direction the waves run towards (0 = world +x, 90 = +y)
	float clarity;      // metres: how far one sees into the water (the green-blue channels)
	float refraction;   // scale of the bend under the surface
	float reflectionDistortion;
	float sunGlints;    // specular scale
	float shoreFoam;    // 0 = none
	float nightBrightness;  // at night, the water's own light times 1 + this (0 = as the game lights it)
	float nightReflections; // at night, the reflection times 1 + this
	float tint[3];      // RGB hue of the water (multipliers, 1 = the game's colour)
	float saturation;   // of the water's colour (0 = grey, 1 = the game's, up to 4)
	float brightness;   // of the water's colour (0.01-4, 1 = the game's)
	float ssr;          // screen-space reflections over the game's planar one: 0 = off, else strength (0..1)
	bool distortionFades; // false: the waves' bend never fades with distance
	float distortionFade; // metres: the waves' bend of refraction and reflections fades to none by here (when distortionFades)
	float reflectionStrength; // the reflection's share (Fresnel) times this (0-2)
	float waveFresnel;    // 0: the Fresnel of the calm surface everywhere; 1: of each wave's slope (patches at grazing angles)
	// waveFresnel is the value at 0 m; with waveFresnelCurve > 0 it changes to waveFresnelFar by
	// waveFresnelDistance (and stays there beyond), along (distance / waveFresnelDistance)^curve.
	float waveFresnelFar;      // 0-1
	float waveFresnelDistance; // metres
	float waveFresnelCurve;    // 0: off (waveFresnel everywhere); 1 linear; more stays near waveFresnel longer (0.25-8)
	int debugView;      // 0 off, 1 normals, 2 depths and foam, 3 under the surface, 4 reflection + glints, 5 SSR hits
};

// Night is read from the game's clock (core/timeofday.h): full from 21:00 to 5:00, none from 7:00 to
// 19:00, in between at dusk and dawn.
// Settings: one set per main location of the game (core/location.h), saved in [Water.<location>]
// (keys missing there fall back to [Water], then to the defaults). The on/off switch and the debug
// view are shared by all locations and saved in [Water].
bool Water_Init(); // [Water] settings; returns Enabled
bool Water_Enabled();
bool Water_Active(); // enabled and switched on
WaterSettings Water_GetSettings(); // the location's in use now
WaterSettings Water_GetSettingsFor(int location);
void Water_SetSettings(const WaterSettings& s); // the location's in use now; clamps
// The location whose settings are in use: the one the player is in, or the one chosen in the menu.
int Water_Location();
int Water_LocationOverride(); // -1: the detected one (not saved: back to detection at the next start)
void Water_SetLocationOverride(int location);
int Water_DetectedLocation();
const char* LocationSection(int location); // "Water.Venice"
const char* Water_Status(); // one line for the menu
enum { kDebugViews = 7, kDebugViewDraws = 6 }; // 6: which water draw (a colour each)
const char* Water_DebugViewName(int view);

void Water_OnDeviceCreated(IDirect3DDevice9* dev, DWORD behaviourFlags);
void Water_OnCreatePixelShader(IDirect3DPixelShader9* ps, const DWORD* gameCode); // recognises the water shader
void Water_AfterSetPixelShader(IDirect3DPixelShader9* ps); // the game's shader (before soft shadows swap in theirs)
void Water_BeforeDraw(IDirect3DDevice9* dev); // a water draw: the wave tiles, the scene copy, the swap
void Water_AfterDraw(IDirect3DDevice9* dev);  // puts back what the swap changed
void Water_OnPresent(IDirect3DDevice9* dev);
void Water_OnLostDevice(); // before Reset
void Water_OnDeviceDestroyed(); // the game made a new device: also releases our shaders

} // namespace water
