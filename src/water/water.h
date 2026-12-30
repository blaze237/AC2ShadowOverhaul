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
//  - caustics: the net of light the waves gather on what's under the water (a tiling pattern made every
//    frame by sending light through a grid of the same waves), in the sun's share of the light only;
//  - screen-space reflections: what's on the screen (posts, boats, buildings) where the reflected view
//    ray meets it, over the planar reflection, which leaves much of it out.
//  - relief: the game's water meshes are flat; the view ray is marched through the waves' heights to where it
//    meets them, so near waves hide what's behind them, and the water's edge climbs and falls on walls.
// The last three are made by a pre-pass: each water mesh is drawn once more, just before its own draw, into
// two targets of the screen's size (what the caustics multiply the scene under the water by, with the relief
// in its alpha; and the reflections with how sure they are), and PS_Water reads them. Without the
// reflections, or with only them, the pre-pass makes one target; with all three off there's none. The targets
// are cleared (no change, flat, no reflection) before the frame's first water draw.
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
	bool inOther;       // also in places that are none of the seven main locations (LOC_OTHER); off: the game's water there
	float waveSize;     // scale of the wave tiles (1 = waves up to 6 m long on 10 m tiles)
	float waveStrength; // slope scale
	float waveDepth;    // the relief: the waves' heights times this (0 = off: a flat surface; 1 = their real height; 0-10)
	float rippleDepth;  // the ripples' (tile B's) share in the relief: their heights times this on top (0 = none, they ride on the waves as a flat picture; 0-10)
	float waveSpeed;    // time scale
	float windDirection; // degrees, the direction the waves run towards (0 = world +x, 90 = +y)
	float clarity;      // metres: how far one sees into the water (the green-blue channels)
	float refraction;   // scale of the bend under the surface
	float reflectionDistortion;
	float sunGlints;    // specular scale
	float shoreFoam;    // 0 = none
	float caustics;     // sunlight gathered by the waves on what's under the water: 0 = off, 1 = physical (0-3)
	float causticsShade; // how strong they are out of the sun: in shade, on sides facing away (0-1, 0 = none)
	int causticsDivisor; // their resolution on the screen: 1 = full, 2 = half, 4 = a quarter (and the pattern at half)
	float causticsSize; // scale of their pattern (0.25-4, 1 = as the waves above make it)
	float nightBrightness;  // at night, the water's own light times 1 + this (0 = as the game lights it)
	float nightReflections; // at night, the reflection times 1 + this
	float tint[3];      // RGB hue of the water (multipliers, 1 = the game's colour)
	float saturation;   // of the water's colour (0 = grey, 1 = the game's, up to 4)
	float brightness;   // of the water's colour (0.01-4, 1 = the game's)
	float ssr;          // screen-space reflections over the game's planar one: 0 = off, else strength (0..1)
	int ssrDivisor;     // their resolution: 1 = the screen's, 2 = half (a quarter of the pixels), 4 = a quarter
	float reflectionStrength; // the reflection's share (Fresnel) times this, at most all of it (0-10)
	float waveFresnel;    // 0: the Fresnel of the calm surface everywhere; 1: of each wave's slope (patches at grazing angles)
	// waveFresnel is the value at 0 m; with waveFresnelCurve > 0 it changes to waveFresnelFar by
	// waveFresnelDistance (and stays there beyond), along (distance / waveFresnelDistance)^curve.
	float waveFresnelFar;      // 0-1
	float waveFresnelDistance; // metres
	float waveFresnelCurve;    // 0: off (waveFresnel everywhere); 1 linear; more stays near waveFresnel longer (0.25-8)
	int debugView;      // 0 off, 1 normals, 2 depths and foam, 3 under the surface, 4 reflection + glints, 5 SSR hits, 6 which draw, 7 caustics, 8 what's under the water, 9 the relief
};

// Night is read from the game's clock (core/timeofday.h): full from 21:00 to 5:00, none from 7:00 to
// 19:00, in between at dusk and dawn.
// Settings: one set per main location of the game (core/location.h), saved in [Water.<location>]
// (keys missing there fall back to [Water] where that differs from the defaults, then to the
// location's built-in defaults). The on/off switch, inOther, the
// caustics' and reflections' resolution and the debug view are shared by all locations and saved in [Water].
bool Water_Init(); // [Water] settings; returns Enabled
bool Water_Enabled();
bool Water_Active(); // enabled and switched on
WaterSettings Water_GetSettings(); // the location's in use now
WaterSettings Water_GetSettingsFor(int location);
void Water_SetSettings(const WaterSettings& s); // the location's in use now; clamps
// The location whose settings are in use: the one the player is in.
int Water_Location();
const char* LocationSection(int location); // "Water.Venice"
const char* Water_Status(); // one line for the menu
enum { kDebugViews = 10, kDebugViewDraws = 6, kDebugViewCaustics = 7, kDebugViewUnder = 8, kDebugViewRelief = 9 }; // 6: which water draw (a colour each)
const char* Water_DebugViewName(int view);

void Water_OnDeviceCreated(IDirect3DDevice9* dev, DWORD behaviourFlags);
void Water_OnCreatePixelShader(IDirect3DPixelShader9* ps, const DWORD* gameCode); // recognises the water shader
void Water_OnCreateVertexShader(IDirect3DVertexShader9* vs, const DWORD* gameCode); // where its sun shadow matrix is
void Water_AfterSetVertexShader(IDirect3DVertexShader9* vs);
void Water_AfterSetPixelShader(IDirect3DPixelShader9* ps); // the game's shader (before soft shadows swap in theirs)
void Water_BeforeDraw(IDirect3DDevice9* dev); // a water draw: the wave tiles, the scene copy, the swap
// The pre-pass (relief, caustics, screen-space reflections): if BeforePrePass returns true, the hook makes the
// game's draw once more first (into the pre-pass's targets), calls AfterPrePass and asks again (reflections and
// caustics at a lower resolution are passes of their own); then it makes the draw itself.
bool Water_BeforePrePass(IDirect3DDevice9* dev);
void Water_AfterPrePass(IDirect3DDevice9* dev);
void Water_AfterDraw(IDirect3DDevice9* dev);  // puts back what the swap changed
void Water_OnPresent(IDirect3DDevice9* dev);
void Water_OnLostDevice(); // before Reset
void Water_OnDeviceDestroyed(); // the game made a new device: also releases our shaders

} // namespace water
