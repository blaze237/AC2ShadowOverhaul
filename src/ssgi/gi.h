// Screen-space global illumination (one bounce, plus more over frames) for Assassin's Creed II.
//
// Shader side (load time, src/litshader.cpp, one rewrite with ambient occlusion's outputs): every
// pixel shader of the main opaque pass (the ones that write the z/w target as oC1) gets its indirect
// light term raised by albedo x GI, where GI is read from our half-res GI texture (sampler s13) at
// the pixel's position in the previous frame. The game then fogs the result as usual, so the bounce
// light sits exactly where its own ambient light does. Ambient occlusion darkens only the game's
// own indirect light, not this: the trace already accounts for what occludes the bounce.
//
// Device side (gi.cpp): when the opaque pass ends, the GI for the next frame is traced from this
// frame's lit colour and z/w target (horizon-based gathering with a cosine-weighted sector mask, at
// half resolution), accumulated over frames and filtered. Because the lit colour already holds the
// previous bounce, light keeps bouncing over successive frames (above intensity 1 the radiance pass
// holds that loop to the gain it has at 1, so it can't run away: PS_Radiance in shaders/ssgi.hlsl).
#pragma once

#include <windows.h>
#include <d3d9.h>
#include <string>
#include <vector>

namespace ssgi
{

// Shader constants and sampler shared by every rewritten shader. The game's shaders use c0-c140
// and samplers s0-s4, s12, s14, s15 (F8 dump of 2026-11-19).
enum
{
	GI_SAMPLER = 13,
	GI_CONST = 216, // c216-c218: (z/w, vPos.x, vPos.y, 1) -> (u*w, v*w, w) in last frame's GI texture,
	                // c219: -> 1 / (view z now), for the depth check (see GI_LEVELS)
	GI_CONSTS = 4,
	GI_TEXEL_CONST = 215, // the GI texture's (width, height, 1 / width, 1 / height), for the edge texels (below)
	// The GI texture's mip levels. Its alpha holds the view z of each texel (0 = sky), so the game's
	// shaders can tell whether the reprojected texel shows the surface they shade: where it doesn't
	// (a surface just uncovered, or one moving with the camera such as the player), they read the
	// last level instead, a wide average, rather than another surface's light (which left a dark
	// trail of the player's outline on what was behind him when the camera turned). Where the texel
	// fails only because the filtering blended a near and a far texel (a silhouette: the half-res
	// texture's z there matches neither), the two texels at opposite corners of the filter footprint
	// are read alone first (at their centres), and the first whose z matches is used: otherwise a near
	// object's edge pixels took the background's light from the last level (issue #12). Then the
	// still texel, the one under the pixel itself, not reprojected: the player moves with the camera
	// and stays put on screen, so for him and the background he just uncovered beside him the camera's
	// reprojection fails every frame, and the last level mixed his light into the background's (a dark
	// trail following him); under the pixel, last frame showed the same surface.
	GI_LEVELS = 4,
};
static const float kGiDepthTolerance = 0.1f; // relative: |z there / z expected - 1| below this matches

// ---- Settings ([SSGI] in the ini) --------------------------------------------------------------

bool GI_Init();          // reads the ini, starts the hotkeys; returns Enabled

// Settings the debug menu changes live (clamped to the ini's ranges).
enum GiSettingId
{
	GS_ON,         // SSGI on (the toggle key)
	GS_VIEW,       // debug view 0..3
	GS_INTENSITY,
	GS_RADIUS,     // metres
	GS_MAX_SCREEN, // x screen height
	GS_THICKNESS,  // metres
	GS_SLICES,
	GS_STEPS,
	GS_BLEND,      // temporal blend
	GS_CLAMP,      // radiance clamp
	GS_HISTORY_CLAMP, // history clipped to this many standard deviations of the trace (0 = off)
	GS_QUARTER,    // the trace at quarter res (else half)
	GS_COUNT
};
float GI_GetSetting(int id);
void GI_SetSetting(int id, float v);

struct GiStatus
{
	unsigned framesTraced = 0; // counts up while the passes run
	bool failed = false;       // can't run on this GPU: no pixel shader 3.0 or its shaders failed (see the log)
	bool retrying = false;     // its textures couldn't be created; tried again after a pause (see the log)
	bool pureDevice = false;   // a pure device: the camera can't be read, so it is off
	unsigned traceW = 0, traceH = 0;
};
GiStatus GI_GetStatus();
bool GI_Enabled();       // shaders get rewritten (restart to change)
bool GI_Active();        // currently on (toggle key)
float GI_Intensity();
int GI_View();           // 0 = normal, 1 = GI light, 2 = raw trace, 3 = normals, 4 = scene without GI

// ---- Shader rewrite ----------------------------------------------------------------------------

enum
{
	GI_FORM_SUN_ALBEDO,  // mad lit, directLight, shadow, indirect (albedo from the products making up either light)
	GI_FORM_AMB_PRODUCT, // mad lit, ambient, albedo, sunLight
	GI_FORM_ADD,         // add lit, sunLight, indirect (albedo as in the first)
	GI_FORM_AMB_ONLY,    // no combine, the indirect light is all there is (a shader without the sun's shadow)
};

// The bounce light alone (Lit_RewritePS in litshader.h does it together with the AO outputs).
// Returns false (code untouched) for shaders outside the opaque pass or where the lighting can't be
// traced; `reason` says why.
bool GI_RewritePS(const DWORD* code, std::vector<DWORD>& out, std::string& reason);

// Where the last successful rewrite put things, for tests.
struct GiRewriteLayout
{
	int form = -1;
	size_t combineAt = 0;    // token index (original code) of the combine (form AMB_ONLY: of what finishes the indirect light)
	DWORD albedo = 0;        // source token of the albedo factor, as read by the instruction at albedoAt (.xyz: r, g, b)
	size_t albedoAt = 0;     // token index (original code): the combine or an earlier ambient / sun product
	bool albedoCopied = false; // its register changes before the combine, so it is copied at albedoAt
	bool depthExact = false; // z/w copied from the oC1 code (else reprojection assumes "far away")
	bool edgeTexels = false; // with it, the footprint's corner texels and the still texel before the last level (GI_LEVELS)
	int temp = -1, temp2 = -1, constReg = -1;
};
extern GiRewriteLayout g_giLastLayout;

// The camera and the reprojection rows for c216-c219 (c215: the GI texture's size) come from core/camera.h (ReprojectionRows,
// IdentityRows), the camera of each frame from core/scene.h.

// ---- Device side (called from the hooks, framedump.cpp, through features.cpp) -------------------

// Our own device calls go to the original (unhooked) functions (core/fxpass.h).

void GI_OnSetTexture(DWORD stage, IDirect3DBaseTexture9* tex);              // the game's own binding of our stage
// Render target changes: Before may run the GI passes (returns true if it did); After starts/ends the pass.
bool GI_BeforeSetRenderTarget(IDirect3DDevice9* dev, DWORD index, IDirect3DSurface9* s);
void GI_AfterSetRenderTarget(IDirect3DDevice9* dev, DWORD index, IDirect3DSurface9* s, IDirect3DSurface9* rt0);
bool GI_BeforeDraw(IDirect3DDevice9* dev); // true if the GI passes ran first
bool GI_InPass();
bool GI_BeforeOther(IDirect3DDevice9* dev);   // Clear, StretchRect, ColorFill, EndScene...
bool GI_BeforePresent(IDirect3DDevice9* dev); // also ends the frame
void GI_OnLostDevice();                       // before Reset: releases our textures
void GI_OnDeviceDestroyed();                  // the game is making a new device: also releases our shaders

} // namespace ssgi
