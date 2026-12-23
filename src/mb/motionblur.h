// Camera motion blur for AC2, at engine level.
//
// At the first read of the scene colour (after TAA's resolve, before bloom and tone mapping), every
// pixel's motion over the last frame is worked out from the camera's: its position from the game's
// z/w target, reprojected with last frame's camera. Then a reconstruction filter
// (shaders/motionblur.hlsl: tile max, neighbour max and a depth-aware gather) blurs the HDR scene
// colour along it. Only the camera's motion blurs: the game has no motion vectors for its
// characters. A figure the camera follows moves with the camera, so it shouldn't blur at all, but
// the reprojection takes it for part of the still world: the blur fades out over the first few
// metres of depth (the near fade), where Ezio and those beside him are. On horseback the camera sits
// further back and the horse fills more of the near metres, so riding has its own near fade
// (core/riding.h tells the two apart); the fade eases from one to the other over half a second.
//
// It runs on its own; with TAA it blurs TAA's resolved image (TAA's history stays sharp). Nothing
// runs while the camera stands still. The menu is opened from the main menu (mb/menu.cpp).
#pragma once

#include <windows.h>
#include <d3d9.h>

namespace mb
{

// [MotionBlur] settings; returns Enabled.
bool Mb_Init();
bool Mb_Enabled();
bool Mb_Active(); // enabled and switched on

struct MbSettings
{
	bool on;
	float strength; // scale of the camera's motion that is blurred
	float shutter;  // fraction of a frame's motion that is blurred (0.5 = a 180 degree shutter)
	int maxBlur;    // longest streak, pixels at 1080p (scaled with the resolution)
	int samples;    // gather samples per pixel
	int debugView;  // 0 off, 1 velocity
	// Near fade (metres of view depth): the camera follows Ezio, who moves with it and so shouldn't
	// blur, but the camera-only reprojection says he moved like the world behind him. No blur
	// nearer than nearStart, all of it from nearEnd on, a smooth step between.
	float nearStart;
	float nearEnd;  // at least nearStart (equal: a hard step; both 0: no fade)
	// The same on horseback.
	float horseStart;
	float horseEnd; // at least horseStart
};
MbSettings Mb_GetSettings();
void Mb_SetSettings(const MbSettings& s); // clamps
const char* Mb_Status(); // one line for the menu

void Mb_OnDeviceCreated(IDirect3DDevice9* dev, DWORD behaviourFlags);
void Mb_OnSetTexture(DWORD stage, IDirect3DBaseTexture9* tex);
void Mb_BeforeDraw(IDirect3DDevice9* dev);                              // the scene read as a texture: the passes
void Mb_BeforeCopyFrom(IDirect3DDevice9* dev, IDirect3DSurface9* src); // StretchRect / GetRenderTargetData source
void Mb_OnPresent(IDirect3DDevice9* dev);
void Mb_OnLostDevice(); // before Reset
void Mb_OnDeviceDestroyed(); // the game is making a new device: also releases our shaders

} // namespace mb
