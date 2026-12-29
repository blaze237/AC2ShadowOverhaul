// Ambient occlusion and contact shadows: settings, the opaque-pass tracking and the passes. See
// ao.h for the overview and litshader.cpp for the shader rewrite.
//
// The frame (from F8 dumps): ... main opaque pass with RT0 = scene colour and RT1 = z/w
// (R32F), toggled off and on between batches; then RT1 is unbound and the sky is drawn, then
// transparents. We bind our indirect-light target as RT2 and our sun-light target as RT3 whenever
// the game binds a z/w target as RT1 (each only in frames where something reads it, see
// FrameTargets), and run our passes at the first thing after the pass.
//
// The scene colour is 8-bit in the game itself and FP16 with RenoDX, which upgrades it. In 8 bits
// everything brighter than 1 is cut off, so a white sleeve in the sun holds less light than its
// sun light + indirect light. Taking the whole shadowed (warm) sun light off the cut off colour left
// too little red and green: blue contact shadows on bright surfaces (player report, 2026-12). There
// the composite first allows for what was cut off, which takes both light targets (g_sceneClamps).
//
// Camera: this frame's, from the shared scene tracker (core/scene.h, maths in core/camera.h), taken
// once AO's own pass has started: the raster camera, with TAA's jitter folded in, because GTAO and
// the contact shadows turn pixels of the (jittered) z/w target into view-space positions and back.
//
// TAA: the noise pattern and the blur are the same with and without it. Shifting the GTAO / contact
// shadow noise every frame for TAA to average (with a narrower blur) was tried and dropped: TAA only
// reprojects for the camera (the game has no motion vectors), so on anything that moves relative to
// the world - Ezio above all - its history is rejected and the per-frame noise showed through raw,
// as extra noise and swimming contact shadows on faces (in game, 2026-11-22).

#include "ao.h"
#include "features.h"
#include "common.h"
#include "shaders_gen.h"
#include "core/scene.h"
#include "core/fxpass.h"
#include "core/geoprep.h"
#include "core/gputimer.h"
#include "ssgi/gi.h"
#include <math.h>
#include <stdio.h>
#include <unordered_map>

// ---- Settings ----------------------------------------------------------------------------------

static bool g_enabled = false;     // the shared machinery (shader outputs, passes) is set up
static bool g_aoConfigured = false; // [AmbientOcclusion] Enabled
static bool g_csConfigured = false; // [ContactShadows] Enabled
static bool g_ssgiConfigured = false; // [SSGI] Enabled: the shaders get the outputs for the normals
static volatile bool g_on = true, g_csOn = true, g_normalsOn = true;
static volatile float g_radius = 1.0f, g_strength = 0.5f, g_csLength = 0.5f, g_csStrength = 1.0f;
static volatile int g_view = 0;

bool AO_Enabled() { return g_enabled; }
bool AO_Configured() { return g_aoConfigured; }
bool CS_Configured() { return g_csConfigured; }
bool AO_Outputs() { return g_enabled || g_ssgiConfigured; }
void AO_NoteSsgi(bool configured) { g_ssgiConfigured = configured; }
bool AO_ShadingNormals() { return g_normalsOn; }
void AO_SetShadingNormals(bool on) { g_normalsOn = on; }
bool AO_Active() { return g_aoConfigured && g_on; }
bool CS_Active() { return g_csConfigured && g_csOn; }
void CS_SetOn(bool on) { g_csOn = on; }
float CS_Length() { return g_csLength; }
void CS_SetLength(float m) { g_csLength = m < 0.05f ? 0.05f : m > 4.0f ? 4.0f : m; }
float CS_Strength() { return g_csStrength; }
void CS_SetStrength(float s) { g_csStrength = s < 0.0f ? 0.0f : s > 1.0f ? 1.0f : s; }
void AO_SetOn(bool on) { g_on = on; }
float AO_Radius() { return g_radius; }
void AO_SetRadius(float m) { g_radius = m < 0.25f ? 0.25f : m > 8.0f ? 8.0f : m; }
float AO_Strength() { return g_strength; }
void AO_SetStrength(float s) { g_strength = s < 0.0f ? 0.0f : s > 4.0f ? 4.0f : s; }
int AO_View() { return g_view; }
void AO_SetView(int v) { g_view = v < 0 ? 0 : v > 4 ? 4 : v; }

bool AO_Init()
{
	const char* S = "AmbientOcclusion";
	g_aoConfigured = IniInt(S, "Enabled", 1) != 0;
	g_enabled = g_aoConfigured || g_csConfigured;
	// Read even with AO off: contact shadows and SSGI use the normals too.
	g_normalsOn = IniInt(S, "ShadingNormals", 1) != 0;
	if (!g_aoConfigured)
	{
		LogInfo("Ambient occlusion: off ([AmbientOcclusion] Enabled=0).");
		return g_enabled;
	}
	AO_SetRadius(IniFloat(S, "Radius", 1.0f));
	AO_SetStrength(IniFloat(S, "Strength", 0.5f));
	AO_SetView(IniInt(S, "DebugView", 0));
	g_on = IniInt(S, "StartEnabled", 1) != 0;
	LogInfo("Ambient occlusion: radius %.2f m, strength %.2f%s.", (double)g_radius, (double)g_strength, g_on ? "" : " (starting off)");
	return true;
}

bool CS_Init()
{
	const char* S = "ContactShadows";
	g_csConfigured = IniInt(S, "Enabled", 1) != 0;
	g_enabled = g_aoConfigured || g_csConfigured;
	if (!g_csConfigured)
	{
		LogInfo("Contact shadows: off ([ContactShadows] Enabled=0).");
		return g_enabled;
	}
	CS_SetLength(IniFloat(S, "Length", 0.5f));
	CS_SetStrength(IniFloat(S, "Strength", 1.0f));
	g_csOn = IniInt(S, "StartEnabled", 1) != 0;
	LogInfo("Contact shadows: length %.2f m, strength %.2f%s.", (double)g_csLength, (double)g_csStrength, g_csOn ? "" : " (starting off)");
	return true;
}

// ---- Camera ------------------------------------------------------------------------------------

static bool g_camOk = false; // this frame's camera (core::Scene().rasterCamera) was found during our pass

// ---- Device resources --------------------------------------------------------------------------

static const core::DeviceFns& D = core::Orig();

static core::RenderTarget g_indirect, g_sun; // full size: the opaque pass's indirect and sun light
static core::RenderTarget g_ao[2];           // half size: r = AO, g = view z, b = contact shadow
static UINT g_w, g_h, g_hw, g_hh;
static bool g_removed = false; // AO took light off this frame's scene colour (AO_PutBack can add it again)
static core::PassState g_state;
// What the passes set (Composite, and the geometry prep's c0-c6 and samplers 0-2): samplers 0-3, c0-c8.
static const core::PassStateDesc kPassState = { 4, 9 };
static IDirect3DVertexShader9* g_vsFull;
static IDirect3DPixelShader9 *g_psGtao, *g_psBlur, *g_psComposite;
static IDirect3DVertexDeclaration9* g_decl;
static bool g_failed = false;     // AO can't run on this device (logged once)
static bool g_capsChecked = false;
static core::CreateRetry g_retry("Ambient occlusion"); // its render targets / state block couldn't be made: later

// Where the frame is (the opaque pass tracking below).
static bool g_inPass = false;   // the opaque pass is drawing (our targets, those in use, are bound)
static bool g_pending = false;  // the pass ended; AO is due before the next thing that draws
static bool g_done = false;     // AO applied this frame (or skipped for good this frame)
static bool g_cleared = false;  // this frame's targets chosen (FrameTargets) and cleared
static int g_passDraws = 0;
static IDirect3DSurface9* g_depthSurf;  // the game's z/w target during the pass (no reference held, nor on the next)
static IDirect3DSurface9* g_colourSurf; // the game's scene colour target during the pass

static void ReleaseTargets()
{
	g_indirect.Release();
	g_sun.Release();
	for (int i = 0; i < 2; i++)
		g_ao[i].Release();
	g_state.Release();
	g_w = g_h = 0;
	g_removed = false;
	g_cleared = false; // new targets hold whatever was in that memory: cleared before the pass draws into them
}

static void Fail(const char* what, HRESULT hr)
{
	LogWarn("Ambient occlusion disabled: %s (0x%08lX).", what, hr);
	g_failed = true;
	ReleaseTargets();
}

// A render target or the state block couldn't be made: that may pass (core::CreateRetry).
static bool Retry(const char* what, HRESULT hr)
{
	ReleaseTargets();
	g_retry.Failed(what, hr);
	return false;
}

static bool EnsureResources(IDirect3DDevice9* dev, UINT w, UINT h)
{
	if (g_failed)
		return false;
	if (!g_capsChecked)
	{
		g_capsChecked = true;
		D3DCAPS9 caps = {};
		dev->GetDeviceCaps(&caps);
		if (caps.NumSimultaneousRTs < 4 || !(caps.PrimitiveMiscCaps & D3DPMISCCAPS_MRTINDEPENDENTBITDEPTHS) ||
			caps.PixelShaderVersion < D3DPS_VERSION(3, 0))
		{
			Fail("the GPU lacks 4 render targets with independent formats or pixel shader 3.0", 0);
			return false;
		}
	}
	if (!g_vsFull)
	{
		HRESULT hr;
		if (FAILED(hr = D.CreateVertexShader(dev, kAoFullscreenVs, &g_vsFull)) || FAILED(hr = D.CreatePixelShader(dev, kAoGtaoPs, &g_psGtao)) ||
			FAILED(hr = D.CreatePixelShader(dev, kAoBlurPs, &g_psBlur)) ||
			FAILED(hr = D.CreatePixelShader(dev, kAoCompositePs, &g_psComposite)) || !(g_decl = core::FullscreenDecl(dev)))
		{
			Fail("could not create its shaders", hr);
			return false;
		}
	}
	// The passes' half size targets, unless the opaque pass runs for SSGI's normals only.
	const bool passes = AO_Active() || CS_Active() || g_view;
	const bool have = g_indirect.tex && g_w == w && g_h == h;
	if (have && (!passes || g_ao[1].tex))
		return true;
	FxPassthroughScope ours; // see Composite
	if (!g_retry.Due())
		return false; // the last attempt failed: no AO (nor our targets bound) until its pause is over
	HRESULT hr;
	UINT hw = (w + 1) / 2, hh = (h + 1) / 2;
	if (have) // AO, contact shadows or a debug view switched on since
	{
		for (int i = 0; i < 2; i++)
			if (FAILED(hr = g_ao[i].Create(dev, hw, hh, D3DFMT_A16B16G16R16F)))
				return Retry("could not create its AO targets", hr);
		g_retry.Succeeded();
		return true;
	}
	ReleaseTargets();
	if (FAILED(hr = g_indirect.Create(dev, w, h, D3DFMT_A16B16G16R16F)))
		return Retry("could not create its indirect light target", hr);
	if (FAILED(hr = g_sun.Create(dev, w, h, D3DFMT_A16B16G16R16F)))
		return Retry("could not create its sun light target", hr);
	for (int i = 0; i < 2 && passes; i++)
		if (FAILED(hr = g_ao[i].Create(dev, hw, hh, D3DFMT_A16B16G16R16F)))
			return Retry("could not create its AO targets", hr);
	if (FAILED(hr = g_state.Create(dev, kPassState)))
		return Retry("could not create a state block", hr);
	g_retry.Succeeded();
	g_w = w;
	g_h = h;
	g_hw = hw;
	g_hh = hh;
	LogInfo("Ambient occlusion: render targets created for %ux%u (AO at %ux%u).", w, h, hw, hh);
	return true;
}

// A Reset can come in the middle of a frame, with no Present to end it: what comes next is a new
// frame, on new targets. Left set, g_done, g_inPass or g_pending cost that frame its AO, and g_camOk
// ran the passes without a camera. Our targets may still be bound as 2 and 3; no reference of ours is
// left on them, which is what a Reset asks for. (If it fails, the game can only call it again: nothing
// it draws until then shows.)
void AO_OnLostDevice()
{
	ReleaseTargets();
	g_retry.Reset(); // the Reset frees video memory: try again at once
	g_inPass = g_pending = g_done = g_camOk = false;
	g_passDraws = 0;
	g_depthSurf = g_colourSurf = nullptr;
}

void AO_OnDeviceDestroyed()
{
	AO_OnLostDevice();
	core::ReleaseObject(g_vsFull); // made again on the new device
	core::ReleaseObject(g_psGtao);
	core::ReleaseObject(g_psBlur);
	core::ReleaseObject(g_psComposite);
	g_decl = nullptr; // not ours (core::FullscreenDecl)
	g_failed = g_capsChecked = false; // the next device may do better
}

// ---- Opaque pass tracking ----------------------------------------------------------------------

// The game's z/w target being bound as RT1 next to a scene colour target of the same size.
static bool IsOpaquePass(IDirect3DSurface9* s, IDirect3DSurface9* rt0, UINT& w, UINT& h)
{
	const core::ZwBinding b = core::Scene_Rt1Binding(s, rt0); // inspected once per bind (core/scene.h)
	if (!b.zw)
		return false;
	if (b.colourMsaa)
	{
		static bool warned = false;
		if (!warned)
		{
			warned = true;
			LogWarn("Ambient occlusion: the scene is multisampled (in-game anti-aliasing); AO is not supported with it yet.");
		}
		return false;
	}
	if (!b.zwTexture)
		return false;
	w = b.width;
	h = b.height;
	return true;
}

static void Composite(IDirect3DDevice9* dev);

// Which of our targets this frame's opaque pass writes, chosen once per frame at its first batch (a
// menu change mid-frame takes effect the next frame, so a target is never half written): the
// indirect light for AO and its "indirect light" view, the sun light for contact shadows and the
// "sun light" view, both for the shading normals (one octahedral component in each alpha), which
// GTAO, contact shadows (their debug views too) and SSGI read. The AO and contact shadow views
// themselves need neither colour.
static bool g_useIndirect = false, g_useSun = false, g_useNormals = false;
static bool g_sceneClamps = false; // this frame's scene colour is cut off at 1 (see the top)

static bool FrameTargets()
{
	g_useNormals = g_normalsOn && (AO_Active() || CS_Active() || g_view || ssgi::GI_Active());
	g_useIndirect = AO_Active() || g_view == 2 || g_useNormals;
	g_useSun = CS_Active() || g_view == 4 || g_useNormals;
	return AO_Active() || CS_Active() || g_view || g_useNormals;
}

static IDirect3DSurface9* OurTarget(DWORD index)
{
	if (index == 2)
		return g_useIndirect ? g_indirect.surf : nullptr;
	return index == 3 && g_useSun ? g_sun.surf : nullptr;
}

// RT1 left the z/w target: unbind ours, and AO is due once the pass drew anything.
static void EndPass(IDirect3DDevice9* dev)
{
	for (DWORD i = 2; i <= 3; i++)
		if (OurTarget(i))
			D.SetRenderTarget(dev, i, nullptr);
	g_inPass = false;
	if (g_passDraws > 0)
		g_pending = true;
}

// Between its opaque batches the game unbinds render target 1 and also resets targets 2 and 3, so
// only a change of render target 0 (or a draw, clear, ...) ends the pass.
bool AO_BeforeSetRenderTarget(IDirect3DDevice9* dev, DWORD index, IDirect3DSurface9* s)
{
	if (!g_pending || index != 0 || s == g_colourSurf)
		return false;
	Composite(dev);
	return true;
}

void AO_AfterSetRenderTarget(IDirect3DDevice9* dev, DWORD index, IDirect3DSurface9* s, IDirect3DSurface9* rt0)
{
	// On a pure device the camera can never be read (core/scene.h): our targets are never bound, so
	// the rewritten shaders' extra outputs go nowhere, as without AO.
	if (!AO_Outputs() || g_failed || index == 0 || core::Scene().pureDevice)
		return;
	if (index >= 2)
	{
		if (!g_inPass || index > 3)
			return;
		if (!s)
		{
			if (OurTarget(index))
				D.SetRenderTarget(dev, index, OurTarget(index)); // the game reset the slot: keep ours bound
		}
		else
		{
			static bool warned = false;
			if (!warned)
			{
				warned = true;
				LogWarn("Ambient occlusion: the game bound its own render target %lu during the opaque pass; AO skipped there.", index);
			}
			// Ours in the other slot (2 or 3) would stay bound into whatever the game draws next, and
			// nothing unbinds it later (the pass is over for us): take it out now. The slot the game
			// just bound holds its own target, which stays.
			const DWORD other = index == 2 ? 3 : 2;
			if (IDirect3DSurface9* ours = OurTarget(other))
			{
				IDirect3DSurface9* bound = nullptr;
				if (SUCCEEDED(dev->GetRenderTarget(other, &bound)) && bound)
				{
					if (bound == ours)
						D.SetRenderTarget(dev, other, nullptr);
					bound->Release();
				}
			}
			g_inPass = false;
			g_done = true;
		}
		return;
	}
	if (s)
	{
		UINT w, h;
		if (g_done || (!g_cleared && !FrameTargets()) || !IsOpaquePass(s, rt0, w, h) || !EnsureResources(dev, w, h))
		{
			// RT1 went straight from the z/w target to another target: the pass is over, as below.
			if (g_inPass)
				EndPass(dev);
			return;
		}
		if (!g_cleared)
		{
			const core::ZwBinding b = core::Scene_Rt1Binding(s, rt0);
			g_sceneClamps = b.colourClamps;
			if (g_sceneClamps && (AO_Active() || CS_Active()))
				g_useIndirect = g_useSun = true; // what was cut off is worked out from both
			static D3DFORMAT logged = D3DFMT_UNKNOWN;
			if (b.colourFormat != logged)
			{
				logged = b.colourFormat;
				LogInfo("Ambient occlusion: scene colour format %d%s.", (int)b.colourFormat, g_sceneClamps ? " (cut off at 1)" : "");
			}
			// 0 everywhere: no light to remove, and no normal (the geometry prep falls back to the
			// depth's) where nothing writes them.
			if (g_useIndirect)
				D.ColorFill(dev, g_indirect.surf, NULL, 0);
			if (g_useSun)
				D.ColorFill(dev, g_sun.surf, NULL, 0);
			g_cleared = true;
			g_passDraws = 0;
		}
		for (DWORD i = 2; i <= 3; i++)
			if (OurTarget(i))
				D.SetRenderTarget(dev, i, OurTarget(i));
		g_inPass = true;
		g_pending = false;
		g_depthSurf = s;
		g_colourSurf = rt0;
	}
	else if (g_inPass)
		EndPass(dev);
}

bool AO_BeforeDraw(IDirect3DDevice9* dev)
{
	if (g_pending)
	{
		Composite(dev);
		return true;
	}
	if (g_inPass)
	{
		g_passDraws++;
		if (!g_camOk)
			g_camOk = core::Scene().rasterCamera.ok;
	}
	return false;
}

bool AO_InPass() { return g_inPass; }

bool AO_BeforeOther(IDirect3DDevice9* dev)
{
	if (!g_pending)
		return false;
	Composite(dev);
	return true;
}

bool AO_BeforePresent(IDirect3DDevice9* dev)
{
	bool applied = AO_BeforeOther(dev);
	if (g_inPass)
	{
		// The pass never unbound its z/w target: leave the frame alone.
		for (DWORD i = 2; i <= 3; i++)
			if (OurTarget(i))
				D.SetRenderTarget(dev, i, nullptr);
		g_inPass = false;
	}
	g_done = g_cleared = g_pending = g_removed = false;
	g_camOk = false;
	g_passDraws = 0;
	return applied;
}

// ---- The AO passes -----------------------------------------------------------------------------

static float g_lastConsts[8][4];
static bool g_haveLastConsts = false;

std::string AO_FrameInfo()
{
	if (!g_haveLastConsts)
		return "(no AO pass has run)";
	std::string s;
	char buf[128];
	for (int i = 0; i < 8; i++)
	{
		snprintf(buf, sizeof(buf), "%sc%d = (%.9g, %.9g, %.9g, %.9g)", i ? " | " : "", i, g_lastConsts[i][0], g_lastConsts[i][1],
			g_lastConsts[i][2], g_lastConsts[i][3]);
		s += buf;
	}
	return s;
}

static void Composite(IDirect3DDevice9* dev)
{
	g_pending = false;
	g_done = true;
	// The pass wrote the shading normals: the geometry prep (made next, by GTAO below or by SSGI)
	// reads them.
	if (g_useNormals)
		core::Geo_SetShadingNormals(g_indirect.tex, g_sun.tex);
	if (!(AO_Active() || CS_Active() || g_view))
		return; // the pass ran for SSGI's normals only
	if (!g_camOk)
	{
		static bool warned = false;
		if (!warned)
		{
			warned = true;
			LogWarn("Ambient occlusion: skipped a frame without camera matrices (logged once).");
		}
		return;
	}
	if (!g_state.Ready() || !g_depthSurf || !g_colourSurf)
		return;
	IDirect3DTexture9* depthTex = nullptr;
	if (FAILED(g_depthSurf->GetContainer(core::kIID_Texture9, (void**)&depthTex)) || !depthTex)
		return;

	// The real runtime applies a state block through the device's vtable, so through our hooks (the other
	// effects are called inside such a scope, features.cpp): they must not take what Restore puts back for
	// the game's calls.
	FxPassthroughScope ours;
	g_state.Save(dev);
	core::GpuTimer_Begin(dev, core::GT_AO);
	g_state.BeginPasses(dev, g_decl, g_vsFull);
	const core::CameraFloats& cam = core::Scene().rasterCamera.f; // jittered like the z/w target
	const float noise[2] = { 0.0f, 0.0f }; // the same pattern every frame (see the top)
	// Normals at half res, shared with SSGI (which runs next and reuses them).
	IDirect3DTexture9* geo = core::Geo_Ensure(dev, depthTex, g_w, g_h, cam);
	if (!geo)
	{
		core::GpuTimer_End(core::GT_AO);
		g_state.Restore(dev);
		depthTex->Release();
		return;
	}
	for (DWORD s = 0; s < 4; s++)
		core::SetSamplerClamp(dev, s, D3DTEXF_POINT);

	const float view = (float)g_view;
	// Sun direction in view space (the scene tracker's: this frame's, else the last seen);
	// contact shadows off = length 0. AO off = strength 0 (AO^0 = 1).
	const core::SceneState& sc = core::Scene();
	float sunView[3] = { 0, 0, 0 };
	const float* axes[3] = { cam.right, cam.up, cam.forward };
	for (int k = 0; k < 3; k++)
		sunView[k] = axes[k][0] * sc.sunDir[0] + axes[k][1] * sc.sunDir[1] + axes[k][2] * sc.sunDir[2];
	const bool cs = CS_Active() && sc.sunKnown;
	const float aoStrength = AO_Active() ? g_strength : 0.0f;
	const float c[8][4] = {
		{ (float)g_w, (float)g_h, 1.0f / g_w, 1.0f / g_h },
		{ (float)g_hw, (float)g_hh, 1.0f / g_hw, 1.0f / g_hh },
		{ cam.A, cam.B, cam.P00, cam.P11 },
		{ cam.P02, cam.P12, noise[0], noise[1] }, // zw: added to the slice / step noise
		{ g_radius, 0.5f * cam.P00 * g_w, 0.1f * g_h, 0.6f },
		{ aoStrength, view, 1, 0 },
		{ sunView[0], sunView[1], sunView[2], cs ? g_csLength : 0.0f },
		{ 0.05f, 0.01f, g_csStrength, 0.002f }, // contact shadows: thickness base (m), thickness per metre, strength, depth bias per metre
	};
	dev->SetPixelShaderConstantF(0, &c[0][0], 8);
	// The composite reads only the targets written this frame (the others hold an older frame's).
	const bool clamps = g_sceneClamps && g_useIndirect && g_useSun;
	const float targets[4] = { g_useIndirect ? 1.0f : 0.0f, g_useSun ? 1.0f : 0.0f, clamps ? 1.0f : 0.0f, 0 };
	dev->SetPixelShaderConstantF(8, targets, 1);
	memcpy(g_lastConsts, c, sizeof(c));
	g_haveLastConsts = true;

	// GTAO -> ao[0]; blur across -> ao[1]; blur down -> ao[0]
	D.SetTexture(dev, 0, depthTex);
	D.SetTexture(dev, 1, geo);
	D.SetTexture(dev, 2, core::Geo_CurrentZ());
	core::SetTarget(dev, g_ao[0].surf, g_hw, g_hh);
	D.SetPixelShader(dev, g_psGtao);
	core::DrawFullscreen(dev);
	D.SetPixelShader(dev, g_psBlur);
	core::SetTarget(dev, g_ao[1].surf, g_hw, g_hh);
	D.SetTexture(dev, 1, g_ao[0].tex);
	core::DrawFullscreen(dev);
	const float down[4] = { aoStrength, view, 0, 1 };
	dev->SetPixelShaderConstantF(5, down, 1);
	core::SetTarget(dev, g_ao[0].surf, g_hw, g_hh);
	D.SetTexture(dev, 1, g_ao[1].tex);
	core::DrawFullscreen(dev);

	// Composite: scene colour -= (1 - AO) x indirect + (1 - contact) x sun (colour channels only).
	core::SetTarget(dev, g_colourSurf, g_w, g_h);
	D.SetTexture(dev, 1, g_ao[0].tex);
	core::SetSamplerClamp(dev, 1, D3DTEXF_LINEAR);
	D.SetTexture(dev, 2, g_useIndirect ? g_indirect.tex : nullptr);
	D.SetTexture(dev, 3, g_useSun ? g_sun.tex : nullptr);
	if (g_view == 0)
	{
		dev->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
		dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_ONE);
		dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_ONE);
		dev->SetRenderState(D3DRS_BLENDOP, D3DBLENDOP_REVSUBTRACT);
		dev->SetRenderState(D3DRS_COLORWRITEENABLE, D3DCOLORWRITEENABLE_RED | D3DCOLORWRITEENABLE_GREEN | D3DCOLORWRITEENABLE_BLUE);
	}
	D.SetPixelShader(dev, g_psComposite);
	core::DrawFullscreen(dev);
	g_removed = g_view == 0 && aoStrength > 0.0f && g_useIndirect;

	core::GpuTimer_End(core::GT_AO);
	g_state.Restore(dev);
	depthTex->Release();

	static bool first = true;
	if (first)
	{
		first = false;
		LogInfo("Ambient occlusion: first frame applied.");
	}
}

// The composite once more, adding instead of subtracting. Its inputs (the AO, the indirect light, the
// z/w target) stay as they are until the next frame's opaque pass.
void AO_PutBack(IDirect3DDevice9* dev, IDirect3DSurface9* copy, IDirect3DSurface9* scene)
{
	if (!g_removed || scene != g_colourSurf || !g_state.Ready())
		return;
	IDirect3DTexture9* depthTex = nullptr;
	if (FAILED(g_depthSurf->GetContainer(core::kIID_Texture9, (void**)&depthTex)) || !depthTex)
		return;
	FxPassthroughScope ours; // see Composite
	g_state.Save(dev);
	g_state.BeginPasses(dev, g_decl, g_vsFull);
	for (DWORD s = 0; s < 4; s++)
		core::SetSamplerClamp(dev, s, D3DTEXF_POINT);
	dev->SetPixelShaderConstantF(0, &g_lastConsts[0][0], 8);
	// The indirect light only: the contact shadows stay. With a scene colour cut off at 1, how much
	// AO took off depends on the contact shadows too, so the shader works it out from both (w).
	const float both = g_sceneClamps && g_useSun ? 1.0f : 0.0f;
	const float targets[4] = { 1.0f, both, both, both };
	dev->SetPixelShaderConstantF(8, targets, 1);
	core::SetTarget(dev, copy, g_w, g_h);
	D.SetTexture(dev, 0, depthTex);
	D.SetTexture(dev, 1, g_ao[0].tex);
	core::SetSamplerClamp(dev, 1, D3DTEXF_LINEAR);
	D.SetTexture(dev, 2, g_indirect.tex);
	D.SetTexture(dev, 3, both > 0.0f ? g_sun.tex : nullptr);
	dev->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
	dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_ONE);
	dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_ONE);
	dev->SetRenderState(D3DRS_BLENDOP, D3DBLENDOP_ADD);
	dev->SetRenderState(D3DRS_COLORWRITEENABLE, D3DCOLORWRITEENABLE_RED | D3DCOLORWRITEENABLE_GREEN | D3DCOLORWRITEENABLE_BLUE);
	D.SetPixelShader(dev, g_psComposite);
	core::DrawFullscreen(dev);
	g_state.Restore(dev);
	depthTex->Release();
}
