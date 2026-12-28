// SSGI: settings, opaque-pass tracking and the passes. See gi.h for the overview, src/litshader.cpp
// for the shader rewrite and shaders/ssgi.hlsl for the passes.
//
// The frame (from AC2ShadowOverhaul's F8 dumps): ... the main opaque pass with RT0 = scene colour and
// RT1 = z/w (R32F), split into batches with RT1 unbound and re-bound between them; then RT1 is
// unbound for good and the sky is drawn, then transparents. While RT0 is the scene colour our GI
// texture (last frame's result) is bound to s13 and the reprojection rows to c216-c218. The first
// thing after the pass (a draw, a clear, another RT0, ...) runs our passes, which write the GI for
// the next frame.

#include "gi.h"
#include "gicut.h"
#include "common.h"
#include "shaders_gen.h"
#include "core/scene.h"
#include "core/fxpass.h"
#include "core/geoprep.h"
#include "core/gputimer.h"
#include <math.h>
#include <string.h>
#include <stdio.h>

namespace ssgi
{

// ---- Settings ----------------------------------------------------------------------------------

static bool g_enabled = false;
static volatile bool g_on = true;
static volatile float g_intensity = 2.0f;
static volatile int g_view = 0;
static float g_radius = 7.0f, g_maxScreenRadius = 1.0f, g_thickness = 0.5f, g_minBlend = 0.1f, g_radianceClamp = 4.0f, g_depthTolerance = 0.05f;
static volatile float g_historyClip = 1.5f; // history clipped to this frame's mean +- this many standard deviations (0 = off)
// Intensity is capped at 2: the radiance pass keeps the bounce feeding back into itself from gaining
// more than it does at intensity 1 (see PS_Radiance in shaders/ssgi.hlsl), which holds up to 2.
static const float kMaxIntensity = 2.0f;
static int g_slices = 1, g_steps = 8;
static volatile bool g_quarter = true; // trace one texel of each 2x2 half-res block per frame, then upsample
static volatile bool g_historyReset = false; // set when switched on/off (no stale light when turned back on)

bool GI_Enabled() { return g_enabled; }
bool GI_Active() { return g_enabled && g_on; }
float GI_Intensity() { return g_intensity; }
int GI_View() { return g_view; }

static float Clamp(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }

bool GI_Init()
{
	const char* S = "SSGI";
	g_enabled = IniInt(S, "Enabled", 1) != 0;
	// The settings are read even when it's disabled: its menu still shows them and saves changes to them.
	g_on = IniInt(S, "StartEnabled", 1) != 0;
	g_intensity = Clamp(IniFloat(S, "Intensity", 2.0f), 0.0f, kMaxIntensity);
	g_radius = Clamp(IniFloat(S, "Radius", 7.0f), 0.25f, 50.0f);
	g_maxScreenRadius = Clamp(IniFloat(S, "MaxScreenRadius", 1.0f), 0.05f, 4.0f);
	g_thickness = Clamp(IniFloat(S, "Thickness", 0.5f), 0.02f, 10.0f);
	g_slices = (int)Clamp((float)IniInt(S, "Slices", 1), 1, 8);
	g_steps = (int)Clamp((float)IniInt(S, "Steps", 8), 2, 24);
	g_minBlend = Clamp(IniFloat(S, "TemporalBlend", 0.1f), 0.02f, 1.0f);
	g_radianceClamp = Clamp(IniFloat(S, "RadianceClamp", 4.0f), 0.1f, 1000.0f);
	g_historyClip = Clamp(IniFloat(S, "HistoryClamp", 1.5f), 0.0f, 4.0f);
	g_quarter = IniInt(S, "QuarterResTrace", 1) != 0;
	g_view = (int)Clamp((float)IniInt(S, "DebugView", 0), 0, 3);
	if (!g_enabled)
	{
		LogInfo("SSGI: off ([SSGI] Enabled=0); shaders left unchanged.");
		return false;
	}
	LogInfo("SSGI: intensity %.2f, radius %.2f m (at most %.2f x screen height), thickness %.2f m, %d slices x %d steps, temporal blend %.2f, radiance clamp %.1f, history clamp %.2f, %s-res trace%s.",
		(double)g_intensity, (double)g_radius, (double)g_maxScreenRadius, (double)g_thickness, g_slices, g_steps, (double)g_minBlend, (double)g_radianceClamp,
		(double)g_historyClip, g_quarter ? "quarter" : "half", g_on ? "" : " (starting off)");
	return true;
}

// ---- Live settings (debug menu) -----------------------------------------------------------------

float GI_GetSetting(int s)
{
	switch (s)
	{
	case GS_ON: return g_on ? 1.0f : 0.0f;
	case GS_VIEW: return (float)g_view;
	case GS_INTENSITY: return g_intensity;
	case GS_RADIUS: return g_radius;
	case GS_MAX_SCREEN: return g_maxScreenRadius;
	case GS_THICKNESS: return g_thickness;
	case GS_SLICES: return (float)g_slices;
	case GS_STEPS: return (float)g_steps;
	case GS_BLEND: return g_minBlend;
	case GS_CLAMP: return g_radianceClamp;
	case GS_HISTORY_CLAMP: return g_historyClip;
	case GS_QUARTER: return g_quarter ? 1.0f : 0.0f;
	}
	return 0;
}

void GI_SetSetting(int s, float v)
{
	switch (s)
	{
	case GS_ON:
		if ((v > 0.5f) != g_on)
		{
			g_on = v > 0.5f;
			g_historyReset = true;
		}
		break;
	case GS_VIEW: g_view = (int)Clamp(v + 0.5f, 0, 3); break;
	case GS_INTENSITY: g_intensity = Clamp(v, 0.0f, kMaxIntensity); break;
	case GS_RADIUS: g_radius = Clamp(v, 0.25f, 50.0f); break;
	case GS_MAX_SCREEN: g_maxScreenRadius = Clamp(v, 0.05f, 4.0f); break;
	case GS_THICKNESS: g_thickness = Clamp(v, 0.02f, 10.0f); break;
	case GS_SLICES: g_slices = (int)Clamp(v + 0.5f, 1, 8); break;
	case GS_STEPS: g_steps = (int)Clamp(v + 0.5f, 2, 24); break;
	case GS_BLEND: g_minBlend = Clamp(v, 0.02f, 1.0f); break;
	case GS_CLAMP: g_radianceClamp = Clamp(v, 0.1f, 1000.0f); break;
	case GS_HISTORY_CLAMP: g_historyClip = Clamp(v, 0.0f, 4.0f); break;
	case GS_QUARTER: g_quarter = v > 0.5f; break;
	}
}

// ---- Camera ------------------------------------------------------------------------------------

// This frame's camera is core::Scene().rasterCamera (the first opaque draw with the camera
// matrices, with TAA's jitter of this frame folded in, if any); g_camOk says it was there by the time
// our pass drew. g_prevCam: the raster camera of the frame that wrote g_out[g_outBound] / the
// history, so with that frame's own jitter.
//
// Every position here is a pixel of a jittered target: the z/w target and geometry prep of this
// frame (trace, temporal), last frame's geometry prep and history (temporal), and in the game's
// shaders the pixel being shaded now (c216-c218). Each frame's raster camera maps them to and from
// view / world space exactly; with the unjittered cameras every reprojection would be off by the
// difference of the two frames' jitter (up to a pixel).
static bool g_camOk = false;
static core::Camera g_prevCam;
static const core::Camera& Cam() { return core::Scene().rasterCamera; }

// ---- Device resources --------------------------------------------------------------------------

static const core::DeviceFns& D = core::Orig();

static core::RenderTarget g_rawQuarter; // made when first wanted (QuarterTarget)
static UINT g_qw, g_qh;
static bool g_quarterFailed = false;    // it couldn't be made: half res until the targets are made again
static core::RenderTarget g_rad, g_raw, g_hist[2], g_tmp, g_out[2], g_black, g_colourCopy;
// g_out has GI_LEVELS mip levels; only the first and the last are written and read (see gi.h). The
// last is drawn into g_coarse and copied into g_outLast (drawing into it while reading the first
// level of the same texture isn't defined in D3D9).
static core::RenderTarget g_coarse;
static IDirect3DSurface9* g_outLast[2];
static D3DFORMAT g_colourCopyFmt = D3DFMT_UNKNOWN;
static UINT g_w, g_h, g_hw, g_hh;
static core::PassState g_state;
// What the passes set (RunPasses, and the geometry prep's c0-c6 and samplers 0-2): samplers 0-3, c0-c15.
static const core::PassStateDesc kPassState = { 4, 16 };
static IDirect3DVertexShader9* g_vsFull;
static IDirect3DPixelShader9 *g_psRadiance, *g_psTrace, *g_psTraceQuarter, *g_psUpsample, *g_psTemporal, *g_psBlur, *g_psCoarse, *g_psDebug;
static IDirect3DVertexDeclaration9* g_decl;
static bool g_failed = false; // can't run on this device: no pixel shader 3.0, or the shaders failed (for good)
static bool g_capsChecked = false;
static core::CreateRetry g_retry("SSGI"); // its render targets / state block couldn't be made: later

// Frame-to-frame state.
static int g_cur = 0;             // history written this frame; 1 - g_cur = last frame's
static int g_outBound = 0;        // GI texture the game's shaders read this frame
static bool g_outValid = false;   // g_out[g_outBound] holds a result
static bool g_outWritten = false; // this frame's g_out is complete, its last level too
static bool g_histValid = false;  // g_hist[1 - g_cur] holds last frame's (its geometry: core::Geo_Previous())
static bool g_wroteThisFrame = false;
static int g_frameOn = -1; // GI_Active() at this frame's first opaque pass (-1: none yet), so a
                           // toggle mid-frame can't release and make the targets again in one frame
static unsigned g_frame = 0;

static bool g_inPass, g_pending, g_giBound;
static bool g_done = false; // our passes ran this frame (or were skipped for good)
static bool g_cut = false;  // this frame's camera jumped (GiNeedsReset): no GI from the last frame
static int g_passDraws = 0;
static IDirect3DSurface9 *g_depthSurf, *g_colourSurf;
static IDirect3DBaseTexture9* g_gameTex13; // holds a reference (SetGameTex13)

// Keeps a reference to what the game bound to s13, so it is still there to put back if the game
// releases it while it stays bound (or after we bound ours over it).
static void SetGameTex13(IDirect3DBaseTexture9* tex)
{
	if (tex)
		tex->AddRef();
	if (g_gameTex13)
		g_gameTex13->Release();
	g_gameTex13 = tex;
}

// dev: if our texture is bound to s13, the game's (or nothing) goes back there first, so the
// rewritten shaders don't keep sampling a texture we no longer hold (nullptr: a Reset, which
// clears every binding itself). keepBlack (switched off): the 1x1 black stays, and goes on s13 in
// place of our GI texture.
static void ReleaseTargets(IDirect3DDevice9* dev, bool keepBlack = false)
{
	if (keepBlack)
	{
		if (dev && g_giBound && g_black.tex)
			D.SetTexture(dev, GI_SAMPLER, g_black.tex);
	}
	else
	{
		// Not g_giBound alone: UnbindGi leaves our black there when the game has no texture of its own.
		if (dev && g_black.tex && (g_giBound || !g_gameTex13))
			D.SetTexture(dev, GI_SAMPLER, g_gameTex13);
		g_giBound = false;
	}
	for (int i = 0; i < 2; i++)
	{
		g_hist[i].Release();
		if (g_outLast[i])
			g_outLast[i]->Release();
		g_outLast[i] = nullptr;
		g_out[i].Release();
	}
	g_coarse.Release();
	g_rad.Release();
	g_raw.Release();
	g_rawQuarter.Release();
	g_quarterFailed = false;
	g_tmp.Release();
	if (!keepBlack)
		g_black.Release();
	g_colourCopy.Release();
	g_colourCopyFmt = D3DFMT_UNKNOWN;
	g_state.Release();
	g_w = g_h = 0;
	g_outValid = g_histValid = g_wroteThisFrame = false;
}

static void Fail(IDirect3DDevice9* dev, const char* what, HRESULT hr)
{
	LogWarn("SSGI disabled: %s (0x%08lX).", what, hr);
	g_failed = true;
	ReleaseTargets(dev);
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
		if (caps.PixelShaderVersion < D3DPS_VERSION(3, 0))
		{
			Fail(dev, "the GPU lacks pixel shader 3.0", 0);
			return false;
		}
	}
	if (!g_vsFull)
	{
		HRESULT hr;
		if (FAILED(hr = D.CreateVertexShader(dev, kGiFullscreenVs, &g_vsFull)) || FAILED(hr = D.CreatePixelShader(dev, kGiRadiancePs, &g_psRadiance)) ||
			FAILED(hr = D.CreatePixelShader(dev, kGiTracePs, &g_psTrace)) ||
			FAILED(hr = D.CreatePixelShader(dev, kGiTraceQuarterPs, &g_psTraceQuarter)) ||
			FAILED(hr = D.CreatePixelShader(dev, kGiUpsamplePs, &g_psUpsample)) ||
			FAILED(hr = D.CreatePixelShader(dev, kGiTemporalPs, &g_psTemporal)) ||
			FAILED(hr = D.CreatePixelShader(dev, kGiBlurPs, &g_psBlur)) || FAILED(hr = D.CreatePixelShader(dev, kGiCoarsePs, &g_psCoarse)) ||
			FAILED(hr = D.CreatePixelShader(dev, kGiDebugPs, &g_psDebug)) ||
			!(g_decl = core::FullscreenDecl(dev)))
		{
			Fail(dev, "could not create its shaders", hr);
			return false;
		}
	}
	if (g_out[0].tex && g_w == w && g_h == h)
		return true;
	if (!g_retry.Due())
		return false; // the last attempt failed: no SSGI until its pause is over
	ReleaseTargets(dev);
	UINT hw = (w + 1) / 2, hh = (h + 1) / 2;
	const D3DFORMAT F = D3DFMT_A16B16G16R16F;
	bool ok = SUCCEEDED(g_rad.Create(dev, hw, hh, F)) && SUCCEEDED(g_raw.Create(dev, hw, hh, F)) && SUCCEEDED(g_tmp.Create(dev, hw, hh, F)) &&
		SUCCEEDED(g_black.Create(dev, 1, 1, F));
	for (int i = 0; i < 2 && ok; i++)
		ok = SUCCEEDED(g_hist[i].Create(dev, hw, hh, F)) && SUCCEEDED(g_out[i].Create(dev, hw, hh, F, GI_LEVELS)) &&
			SUCCEEDED(g_out[i].tex->GetSurfaceLevel(GI_LEVELS - 1, &g_outLast[i])) && g_outLast[i];
	if (ok)
	{
		// The last level's size, as D3D9 makes it.
		D3DSURFACE_DESC d = {};
		ok = SUCCEEDED(g_outLast[0]->GetDesc(&d)) && SUCCEEDED(g_coarse.Create(dev, d.Width, d.Height, F));
	}
	HRESULT hr = ok ? g_state.Create(dev, kPassState) : E_FAIL;
	if (!ok || FAILED(hr))
	{
		// May be a passing shortage of video memory (core::CreateRetry): release and try again later.
		ReleaseTargets(dev);
		g_retry.Failed(ok ? "could not create a state block" : "could not create its render targets", hr);
		return false;
	}
	g_retry.Succeeded();
	dev->ColorFill(g_black.surf, NULL, 0);
	// A new render target holds whatever was in that memory, NaN included, so the GI texture's levels
	// below the first (which is always drawn before anything reads it) start black. The last one, the
	// shaders' fallback (gi.h), is filled by a copy that can fail. The middle ones are never drawn nor
	// read today (the shaders pick their level explicitly): for a later change that reads them.
	for (int i = 0; i < 2; i++)
		for (UINT level = 1; level < GI_LEVELS; level++)
		{
			IDirect3DSurface9* s = nullptr;
			if (SUCCEEDED(g_out[i].tex->GetSurfaceLevel(level, &s)) && s)
			{
				dev->ColorFill(s, NULL, 0);
				s->Release();
			}
		}
	g_w = w;
	g_h = h;
	g_hw = hw;
	g_hh = hh;
	LogInfo("SSGI: render targets created for %ux%u (GI at %ux%u).", w, h, hw, hh);
	return true;
}

// Switched off: the render targets go (tens of MB at 1440p, in a 32-bit process), the shaders
// stay. Only the 1x1 black is kept, for the rewritten shaders to read in the opaque pass (they
// still sample s13). EnsureResources makes the rest again when switched back on.
static bool EnsureOff(IDirect3DDevice9* dev)
{
	if (g_out[0].tex)
	{
		ReleaseTargets(dev, true);
		LogInfo("SSGI: off; render targets released.");
	}
	if (g_black.tex)
		return true;
	if (FAILED(g_black.Create(dev, 1, 1, D3DFMT_A16B16G16R16F)))
	{
		g_black.Release();
		return false;
	}
	dev->ColorFill(g_black.surf, NULL, 0);
	return true;
}

void GI_OnLostDevice()
{
	ReleaseTargets(nullptr);
	g_retry.Reset(); // the Reset frees video memory: try again at once
	// It can come in the middle of a frame, with no Present to end it (as in AO_OnLostDevice).
	g_inPass = g_pending = g_giBound = false;
	g_done = g_cut = g_camOk = false;
	g_passDraws = 0;
	g_frameOn = -1;
	g_depthSurf = g_colourSurf = nullptr;
	SetGameTex13(nullptr);
}

void GI_OnDeviceDestroyed()
{
	// No Reset clears the bindings here, and the game may go on with this device (if it can't make the
	// new one): the game's texture goes back on s13. (Our black one is there whenever ours may be.)
	IDirect3DDevice9* dev = nullptr;
	if (g_black.tex && SUCCEEDED(g_black.tex->GetDevice(&dev)) && dev)
	{
		ReleaseTargets(dev);
		dev->Release();
	}
	GI_OnLostDevice();
	g_failed = g_capsChecked = false; // the next device may do better
	// Made again on the new device.
	for (IDirect3DPixelShader9** ps : { &g_psRadiance, &g_psTrace, &g_psTraceQuarter, &g_psUpsample, &g_psTemporal, &g_psBlur, &g_psCoarse, &g_psDebug })
		core::ReleaseObject(*ps);
	core::ReleaseObject(g_vsFull);
	g_decl = nullptr; // not ours (core::FullscreenDecl)
}

// ---- Opaque pass tracking ----------------------------------------------------------------------

// g_inPass: the game's z/w target is bound as RT1. g_pending: the pass ended; our passes are due
// before the next thing that draws. g_giBound: s13 holds our texture (else black or the game's).
// g_depthSurf / g_colourSurf: the game's z/w and scene colour targets of the pass. g_gameTex13:
// what the game itself last bound to s13. (Declared above ReleaseTargets.)
static bool g_constsDirty = false;

void GI_OnSetTexture(DWORD stage, IDirect3DBaseTexture9* tex)
{
	if (stage == GI_SAMPLER)
	{
		SetGameTex13(tex);
		g_giBound = false;
		g_constsDirty = true; // rebind ours before the next draw in the pass
	}
}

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
			LogWarn("SSGI: the scene is multisampled (in-game anti-aliasing); SSGI is not supported with it.");
		}
		return false;
	}
	if (!b.zwTexture)
		return false;
	w = b.width;
	h = b.height;
	return true;
}

// The GI texture the game's shaders should read now: last frame's result, or black.
static IDirect3DBaseTexture9* GiTexture()
{
	if (GI_Active() && g_outValid && !g_cut)
		return g_out[g_outBound].tex;
	return g_black.tex;
}

static void BindGi(IDirect3DDevice9* dev, bool frameKnown)
{
	if (!g_black.tex)
		return;
	D.SetTexture(dev, GI_SAMPLER, frameKnown ? GiTexture() : g_black.tex);
	core::SetSamplerClamp(dev, GI_SAMPLER, D3DTEXF_LINEAR);
	D.SetSamplerState(dev, GI_SAMPLER, D3DSAMP_MIPFILTER, D3DTEXF_POINT); // the shaders pick the level (gi.h)
	g_giBound = true;
}

// While the scene colour isn't the target (reflections, shadow maps, post-processing), the
// rewritten shaders get black: their pixels aren't where our texture expects them.
static void UnbindGi(IDirect3DDevice9* dev)
{
	if (!g_giBound)
		return;
	D.SetTexture(dev, GI_SAMPLER, g_gameTex13 ? g_gameTex13 : g_black.tex);
	g_giBound = false;
}

static void RunPasses(IDirect3DDevice9* dev);

bool GI_BeforeSetRenderTarget(IDirect3DDevice9* dev, DWORD index, IDirect3DSurface9* s)
{
	if (!g_pending || index != 0 || s == g_colourSurf)
		return false;
	RunPasses(dev);
	return true;
}

void GI_AfterSetRenderTarget(IDirect3DDevice9* dev, DWORD index, IDirect3DSurface9* s, IDirect3DSurface9* rt0)
{
	// A pure device never gives us the camera (core/scene.h): off, as if the resources had failed.
	if (!g_enabled || g_failed || core::Scene().pureDevice)
		return;
	if (index == 0)
	{
		// Leaving the scene colour: hide our texture. Coming back (transparents): show it again.
		if (s != g_colourSurf)
			UnbindGi(dev);
		else if (g_colourSurf && !g_giBound)
			g_constsDirty = true;
		return;
	}
	if (index != 1)
		return;
	if (s)
	{
		UINT w, h;
		if (g_done || !IsOpaquePass(s, rt0, w, h))
			return;
		if (g_frameOn < 0)
			g_frameOn = GI_Active() ? 1 : 0;
		if (!(g_frameOn ? EnsureResources(dev, w, h) : EnsureOff(dev)))
			return;
		if (g_historyReset)
		{
			// Toggled: start again from this frame (no light from before the toggle).
			g_historyReset = false;
			g_outValid = g_histValid = false;
		}
		g_inPass = true;
		g_pending = false;
		g_depthSurf = s;
		g_colourSurf = rt0;
		g_constsDirty = true;
	}
	else if (g_inPass)
	{
		g_inPass = false;
		if (g_passDraws > 0)
			g_pending = true;
	}
}

// Rows for the shaders and the temporal pass, and whether last frame's GI is usable.
//
// With TAA: the game's shader gets (z/w, vPos) of the pixel it shades now, rasterised with this
// frame's jitter, so this frame's raster camera (jittered) takes it back to the world point that
// pixel shows. The GI texture was traced last frame from last frame's geometry prep: texel i holds
// the light at the surface seen at full-res pixel 2i of last frame's jittered image, so the world
// point goes into that texture through last frame's raster camera, with last frame's jitter. Then
// every lit sample reads the light of its own surface point. (With the unjittered projections the
// lookup would wander by up to half a pixel from frame to frame with the jitter, and TAA would
// average that into a slightly blurred bounce light.)
static void GiRows(float rows[3][4])
{
	bool reproject = g_outValid && g_camOk && core::ReprojectionRows(g_prevCam.viewProj, Cam().viewProj, g_w, g_h, rows);
	if (!reproject)
		core::IdentityRows(g_w, g_h, rows);
}

static void SetFrameConstants(IDirect3DDevice9* dev)
{
	float rows[GI_CONSTS][4];
	GiRows(rows);
	// c219: (z/w, x, y, 1) -> 1 / (view z now), from z/w = A + B / z.
	const core::CameraFloats& cam = Cam().f;
	const float invB = cam.B != 0 ? 1.0f / cam.B : 0.0f;
	const float zRow[4] = { invB, 0, 0, -cam.A * invB };
	memcpy(rows[3], zRow, sizeof(zRow));
	dev->SetPixelShaderConstantF(GI_CONST, &rows[0][0], GI_CONSTS);
	// c215: the GI texture's size, for the edge texels (gi.h, GI_LEVELS).
	const float texel[4] = { (float)g_hw, (float)g_hh, g_hw ? 1.0f / g_hw : 0.0f, g_hh ? 1.0f / g_hh : 0.0f };
	dev->SetPixelShaderConstantF(GI_TEXEL_CONST, texel, 1);
}

// Only a jump or a turn that leaves little of last frame's view on screen (gicut.h); after a smaller
// turn last frame's GI is still reprojected, checked texel by texel against this frame's depth.
// There is no fresh result to show instead on such a frame: the game's shaders read the GI while
// they draw the pass, and this frame's is traced from that pass's output.
static void CheckCut()
{
	if (!g_camOk || (!g_outValid && !g_histValid))
		return;
	if (GiNeedsReset(Cam(), g_prevCam))
	{
		g_cut = true;
		g_histValid = false;
	}
}

bool GI_BeforeDraw(IDirect3DDevice9* dev)
{
	if (g_pending)
	{
		RunPasses(dev);
		return true;
	}
	if (g_inPass)
	{
		g_passDraws++;
		if (!g_camOk && Cam().ok)
		{
			// The first opaque draw with the camera matrices set this frame's camera.
			g_camOk = true;
			CheckCut();
			g_constsDirty = true;
		}
	}
	if (!g_constsDirty || !g_colourSurf || !g_black.tex)
		return false;
	bool scene = g_inPass;
	if (!scene)
	{
		// Transparents etc. after the pass: only while drawing into the scene colour.
		IDirect3DSurface9* rt = nullptr;
		if (SUCCEEDED(dev->GetRenderTarget(0, &rt)) && rt)
		{
			scene = rt == g_colourSurf;
			rt->Release();
		}
	}
	if (!scene)
		return false;
	if (g_camOk && g_frameOn == 1)
		SetFrameConstants(dev); // off: black on s13, so the shaders' lookup doesn't matter
	BindGi(dev, g_camOk);
	g_constsDirty = !g_camOk && g_inPass; // try the camera again on the next draw
	return false;
}

bool GI_InPass() { return g_inPass; }

bool GI_BeforeOther(IDirect3DDevice9* dev)
{
	if (!g_pending)
		return false;
	RunPasses(dev);
	return true;
}

bool GI_BeforePresent(IDirect3DDevice9* dev)
{
	bool ran = GI_BeforeOther(dev);
	g_inPass = false;
	if (g_wroteThisFrame)
	{
		g_outBound = 1 - g_outBound;
		g_outValid = g_outWritten; // else black for a frame; the history is fine and goes on
		g_histValid = true;
		g_cur = 1 - g_cur;
		g_prevCam = Cam();
	}
	// The passes didn't run (the geometry prep's targets or the copy of the scene colour couldn't be
	// made, no camera, no opaque pass, switched off): the last result is of an older frame. Kept, the
	// game would go on lighting with it, frozen, for as long as that lasts, and the history would come
	// back against the wrong frame's geometry (ambient occlusion goes on making that). No bounce light
	// until there is a new one.
	if (!g_wroteThisFrame || !GI_Active())
		g_outValid = g_histValid = false;
	g_done = g_pending = g_wroteThisFrame = g_cut = false;
	g_camOk = false;
	g_passDraws = 0;
	g_frameOn = -1;
	return ran;
}

// ---- The passes --------------------------------------------------------------------------------

// The scene colour as a texture: the target itself if it is one, else a copy.
static IDirect3DTexture9* ColourTexture(IDirect3DDevice9* dev)
{
	IDirect3DTexture9* tex = nullptr;
	if (SUCCEEDED(g_colourSurf->GetContainer(core::kIID_Texture9, (void**)&tex)) && tex)
	{
		tex->Release(); // the game holds it
		return tex;
	}
	D3DSURFACE_DESC d = {};
	if (FAILED(g_colourSurf->GetDesc(&d)))
		return nullptr;
	if (!g_colourCopy.tex || g_colourCopyFmt != d.Format)
	{
		g_colourCopy.Release();
		if (FAILED(g_colourCopy.Create(dev, d.Width, d.Height, d.Format)))
		{
			g_colourCopy.Release();
			static bool warned = false;
			if (!warned)
			{
				warned = true;
				LogWarn("SSGI: the scene colour isn't a texture and can't be copied (format %d).", (int)d.Format);
			}
			return nullptr;
		}
		g_colourCopyFmt = d.Format;
		LogInfo("SSGI: the scene colour isn't a texture; copying it each frame.");
	}
	if (FAILED(D.StretchRect(dev, g_colourSurf, NULL, g_colourCopy.surf, NULL, D3DTEXF_NONE)))
		return nullptr;
	return g_colourCopy.tex;
}

// The quarter-res trace target; false (trace at half res) if it can't be made.
static bool QuarterTarget(IDirect3DDevice9* dev)
{
	if (g_rawQuarter.tex)
		return true;
	if (g_quarterFailed)
		return false;
	g_qw = (g_hw + 1) / 2;
	g_qh = (g_hh + 1) / 2;
	HRESULT hr = g_rawQuarter.Create(dev, g_qw, g_qh, D3DFMT_A16B16G16R16F);
	if (SUCCEEDED(hr))
		return true;
	g_rawQuarter.Release();
	g_quarterFailed = true;
	LogWarn("SSGI: could not create the quarter-res trace target (0x%08lX); tracing at half res.", hr);
	return false;
}

static void RunPasses(IDirect3DDevice9* dev)
{
	g_pending = false;
	g_done = true;
	if (!GI_Active() || !g_out[0].tex) // switched on mid-frame: from the next frame
		return;
	if (!g_camOk)
	{
		static bool warned = false;
		if (!warned)
		{
			warned = true;
			LogWarn("SSGI: skipped a frame without camera matrices (logged once).");
		}
		return;
	}
	if (!g_state.Ready() || !g_depthSurf || !g_colourSurf)
		return;
	IDirect3DTexture9* depthTex = nullptr;
	if (FAILED(g_depthSurf->GetContainer(core::kIID_Texture9, (void**)&depthTex)) || !depthTex)
		return;

	g_state.Save(dev);
	core::GpuTimer_Begin(dev, core::GT_SSGI); // the colour copy and the shared normals (if made here) count too
	IDirect3DTexture9* colourTex = ColourTexture(dev);
	g_state.BeginPasses(dev, g_decl, g_vsFull);
	const core::CameraFloats& cam = Cam().f;
	// Normals and depth at half res: ambient occlusion's, if it ran this frame, else made here.
	IDirect3DTexture9* geo = colourTex ? core::Geo_Ensure(dev, depthTex, g_w, g_h, cam) : nullptr;
	IDirect3DTexture9* prevGeo = core::Geo_Previous();
	for (DWORD s = 0; s < 4; s++)
		core::SetSamplerClamp(dev, s, D3DTEXF_POINT);

	const int cur = g_cur, prev = 1 - g_cur;
	// The same blend with and without TAA. Doubling it while TAA runs (so the two histories together
	// settle as fast as ours alone) was dropped: TAA has no motion vectors, so on characters it rejects
	// its history and the noise the doubled blend let through showed raw (in game, 2026-11-22).
	const float minBlend = g_minBlend;
	float rows[3][4];
	bool reproject = g_histValid && prevGeo && !g_cut && core::ReprojectionRows(g_prevCam.viewProj, Cam().viewProj, g_w, g_h, rows);
	if (!reproject)
		core::IdentityRows(g_w, g_h, rows);
	// The GI the game's shaders read this frame and where they read it, for the radiance pass to take
	// part of it back out above intensity 1 (PS_Radiance). Nothing to take out where they got black.
	IDirect3DBaseTexture9* giRead = GiTexture();
	float giRows[3][4];
	GiRows(giRows);
	const float feedback = giRead != g_black.tex && g_intensity > 1.0f ? 1.0f - 1.0f / g_intensity : 0.0f;
	// Which texel of each 2x2 block this frame traces: all four in turn, opposite corners first.
	static const float kTraced[4][2] = { { 0, 0 }, { 1, 1 }, { 1, 0 }, { 0, 1 } };
	const bool quarter = g_quarter && QuarterTarget(dev);
	const float* traced = kTraced[g_frame % 4];
	const float c[16][4] = {
		{ (float)g_w, (float)g_h, 1.0f / g_w, 1.0f / g_h },
		{ (float)g_hw, (float)g_hh, 1.0f / g_hw, 1.0f / g_hh },
		{ cam.A, cam.B, cam.P00, cam.P11 },
		{ cam.P02, cam.P12, (float)(g_frame % 64), g_radianceClamp },
		{ g_radius, 0.5f * cam.P00 * g_w, g_maxScreenRadius * g_h, g_thickness },
		{ (float)g_slices, (float)g_steps, g_intensity, (float)g_view },
		{ rows[0][0], rows[0][1], rows[0][2], rows[0][3] },
		{ rows[1][0], rows[1][1], rows[1][2], rows[1][3] },
		{ rows[2][0], rows[2][1], rows[2][2], rows[2][3] },
		{ minBlend, g_depthTolerance, reproject ? 1.0f : 0.0f, 1.0f / minBlend },
		{ 1.0f, 0, 0, quarter ? 1.0f : 0.0f },
		{ giRows[0][0], giRows[0][1], giRows[0][2], giRows[0][3] },
		{ giRows[1][0], giRows[1][1], giRows[1][2], giRows[1][3] },
		{ giRows[2][0], giRows[2][1], giRows[2][2], giRows[2][3] },
		{ feedback, g_historyClip, kGiDepthTolerance, (float)(GI_LEVELS - 1) },
		{ (float)g_qw, (float)g_qh, traced[0], traced[1] },
	};
	dev->SetPixelShaderConstantF(0, &c[0][0], 16);

	if (geo) // else nothing is written, and GI_BeforePresent drops the last result
	{
		g_frame++;
		// The lit colour at half res: the scene colour now, after the ambient occlusion and contact
		// shadows (composited just before this), so the bounce light comes from the occluded light.
		core::SetTarget(dev, g_rad.surf, g_hw, g_hh);
		D.SetTexture(dev, 0, geo);
		D.SetTexture(dev, 1, colourTex);
		D.SetTexture(dev, 2, giRead);
		core::SetSamplerClamp(dev, 1, D3DTEXF_LINEAR);
		core::SetSamplerClamp(dev, 2, D3DTEXF_LINEAR);
		D.SetSamplerState(dev, 2, D3DSAMP_MIPFILTER, D3DTEXF_POINT); // read like the game's shaders read it
		D.SetPixelShader(dev, g_psRadiance);
		core::DrawFullscreen(dev);
		core::SetSamplerClamp(dev, 1, D3DTEXF_POINT);
		core::SetSamplerClamp(dev, 2, D3DTEXF_POINT);
		D.SetTexture(dev, 2, nullptr);

		// Trace.
		if (quarter)
			core::SetTarget(dev, g_rawQuarter.surf, g_qw, g_qh);
		else
			core::SetTarget(dev, g_raw.surf, g_hw, g_hh);
		D.SetTexture(dev, 0, geo);
		D.SetTexture(dev, 1, g_rad.tex);
		D.SetPixelShader(dev, quarter ? g_psTraceQuarter : g_psTrace);
		core::DrawFullscreen(dev);
		if (quarter)
		{
			core::SetTarget(dev, g_raw.surf, g_hw, g_hh);
			D.SetTexture(dev, 1, g_rawQuarter.tex);
			D.SetPixelShader(dev, g_psUpsample);
			core::DrawFullscreen(dev);
		}

		// Temporal.
		core::SetTarget(dev, g_hist[cur].surf, g_hw, g_hh);
		D.SetTexture(dev, 1, g_raw.tex);
		D.SetTexture(dev, 2, g_hist[prev].tex);
		D.SetTexture(dev, 3, reproject ? prevGeo : nullptr);
		D.SetPixelShader(dev, g_psTemporal);
		core::DrawFullscreen(dev);
		D.SetTexture(dev, 2, nullptr);
		D.SetTexture(dev, 3, nullptr);

		// Blur across, then down into the texture the game reads next frame (x intensity).
		const int next = 1 - g_outBound;
		core::SetTarget(dev, g_tmp.surf, g_hw, g_hh);
		D.SetTexture(dev, 1, g_hist[cur].tex);
		D.SetPixelShader(dev, g_psBlur);
		core::DrawFullscreen(dev);
		const float down[4] = { 0, 1.0f, 1, 0 };
		dev->SetPixelShaderConstantF(10, down, 1);
		core::SetTarget(dev, g_out[next].surf, g_hw, g_hh);
		D.SetTexture(dev, 1, g_tmp.tex);
		core::DrawFullscreen(dev);

		// Its last level, for the texels that show another surface (gi.h).
		D3DSURFACE_DESC cd = {};
		g_coarse.surf->GetDesc(&cd);
		core::SetTarget(dev, g_coarse.surf, cd.Width, cd.Height);
		D.SetTexture(dev, 1, g_out[next].tex);
		D.SetPixelShader(dev, g_psCoarse);
		core::DrawFullscreen(dev);
		D.SetTexture(dev, 1, nullptr);
		HRESULT chr = D.StretchRect(dev, g_coarse.surf, NULL, g_outLast[next], NULL, D3DTEXF_NONE);
		if (FAILED(chr))
		{
			static bool warned = false;
			if (!warned)
			{
				warned = true;
				LogWarn("SSGI: could not copy the GI texture's last level (0x%08lX); no bounce light after frames where that fails.", chr);
			}
		}
		// The game's shaders would read that level unwritten or from an older frame: not this result.
		g_outWritten = SUCCEEDED(chr);
		g_wroteThisFrame = true;

		if (g_view)
		{
			core::SetTarget(dev, g_colourSurf, g_w, g_h);
			D.SetTexture(dev, 1, g_view == 2 ? g_raw.tex : g_out[next].tex);
			D.SetTexture(dev, 2, geo);
			core::SetSamplerClamp(dev, 1, D3DTEXF_LINEAR);
			D.SetPixelShader(dev, g_psDebug);
			core::DrawFullscreen(dev);
		}
	}

	core::GpuTimer_End(core::GT_SSGI);

	g_state.Restore(dev);
	depthTex->Release();

	static bool first = true;
	if (first && g_wroteThisFrame)
	{
		first = false;
		LogInfo("SSGI: first frame traced.");
	}
}

// ---- Status (debug menu) -------------------------------------------------------------------------

GiStatus GI_GetStatus()
{
	GiStatus st;
	st.framesTraced = g_frame;
	st.failed = g_failed;
	st.retrying = g_retry.Waiting();
	st.pureDevice = core::Scene().pureDevice;
	const bool quarter = g_quarter && g_rawQuarter.tex;
	st.traceW = quarter ? g_qw : g_hw;
	st.traceH = quarter ? g_qh : g_hh;
	return st;
}

} // namespace ssgi
