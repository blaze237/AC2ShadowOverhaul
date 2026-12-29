// See scene.h.
#include "core/scene.h"
#include "core/shaderinfo.h"
#include "core/fxpass.h"
#include "common.h"
#include <math.h>
#include <unordered_map>
#include <string>
#include <stdio.h>

namespace core
{

static SceneState S;

const SceneState& Scene() { return S; }

bool Scene_MsaaRecently() { return (int)S.frame - S.msaaFrame < 120; }

bool Scene_CameraCut() { return S.camera.ok && S.prevCamera.ok && IsCameraCut(S.camera, S.prevCamera); }

// ---- TAA -----------------------------------------------------------------------------------------

// What c255 holds now (TAA's reports): the jitter while TAA draws the scene, else 0.
static struct
{
	bool on = false;
	float ndc[2] = {}, px[2] = {};
} g_liveJitter;

void Scene_TaaJitter(bool on, const float ndc[2], const float px[2])
{
	g_liveJitter.on = on;
	for (int k = 0; k < 2; k++)
	{
		g_liveJitter.ndc[k] = on ? ndc[k] : 0.0f;
		g_liveJitter.px[k] = on ? px[k] : 0.0f;
	}
}

void Scene_TaaFrame(bool historyValid, unsigned frame, bool assist)
{
	S.taa.running = true;
	S.taa.historyValid = historyValid;
	S.taa.frame = frame;
	S.taa.assist = assist;
}

void Scene_SetWaterMask(IDirect3DTexture9* mask) { S.waterMask = mask; }

bool Scene_TaaAssist() { return S.taa.running && S.taa.assist; }

float Scene_NoiseOffset()
{
	if (!Scene_TaaAssist())
		return 0.0f;
	const double g = 0.6180339887498949, n = (double)S.taa.frame;
	return (float)(n * g - floor(n * g));
}

ZwBinding InspectRt1(IDirect3DSurface9* s, IDirect3DSurface9* rt0)
{
	ZwBinding b;
	if (!s || !rt0)
		return b;
	D3DSURFACE_DESC d = {}, c = {};
	if (FAILED(s->GetDesc(&d)) || FAILED(rt0->GetDesc(&c)))
		return b;
	if (d.Format != D3DFMT_R32F || !(d.Usage & D3DUSAGE_RENDERTARGET) || d.MultiSampleType != D3DMULTISAMPLE_NONE ||
		c.Width != d.Width || c.Height != d.Height)
		return b;
	b.zw = true;
	b.width = d.Width;
	b.height = d.Height;
	b.colourMsaa = c.MultiSampleType != D3DMULTISAMPLE_NONE;
	b.colourFormat = c.Format;
	b.colourClamps = c.Format < D3DFMT_R16F || c.Format > D3DFMT_A32B32G32R32F; // the float formats are 111-116
	IDirect3DTexture9* tex = nullptr;
	if (SUCCEEDED(s->GetContainer(kIID_Texture9, (void**)&tex)) && tex)
	{
		b.zwTexture = true;
		tex->Release();
	}
	tex = nullptr;
	if (SUCCEEDED(rt0->GetContainer(kIID_Texture9, (void**)&tex)) && tex)
	{
		b.colourTexture = tex;
		tex->Release(); // the game holds it
	}
	return b;
}

// The last RT1 binding the tracker inspected, and the targets it was inspected with. The game binds
// RT1 again for every opaque batch, and the effects each ask what that binding is (AO, SSGI, the
// volumetrics, TAA): four GetDesc and two GetContainer calls per ask, through objects that may be
// wrapped (ReShade), several times per batch. The tracker sees every bind first (framedump.cpp), so
// it inspects once and the effects take its answer. Keyed on both surfaces: RT0 can change after RT1
// was bound, and an effect called with other targets (the tests do) gets them inspected afresh. Only
// the game's binds reach the tracker (the effects' own go through the original functions or a
// pass-through scope), so the effects' passes can't leave another surface here.
static struct
{
	bool valid = false;
	IDirect3DSurface9* s = nullptr;   // not referenced
	IDirect3DSurface9* rt0 = nullptr; // not referenced
	ZwBinding b;
} g_rt1;

static void ForgetRt1() { g_rt1.valid = false; g_rt1.s = g_rt1.rt0 = nullptr; }

ZwBinding Scene_Rt1Binding(IDirect3DSurface9* s, IDirect3DSurface9* rt0)
{
	if (g_rt1.valid && s == g_rt1.s && rt0 == g_rt1.rt0)
		return g_rt1.b;
	return InspectRt1(s, rt0);
}

// ---- Vertex shaders: where the camera matrices are ------------------------------------------------

// Game vertex shader -> its g_WorldViewProj / g_World registers. Shaders are created on the loading
// threads too, so the map is locked.
static SRWLOCK g_vsLock = SRWLOCK_INIT;
static std::unordered_map<void*, CameraRegisters> g_vsMatrices;

void Scene_OnCreateVertexShader(IDirect3DVertexShader9* vs, const DWORD* code)
{
	if (!vs)
		return;
	ConstantTable t;
	CameraRegisters r;
	if (code && (code[0] & 0xFFFF0000) == 0xFFFE0000 && ReadConstantTable(code, t))
		r = FindCameraRegisters(t);
	AcquireSRWLockExclusive(&g_vsLock);
	if (r.Found())
		g_vsMatrices[vs] = r;
	else
		g_vsMatrices.erase(vs); // the address may have belonged to a released shader
	ReleaseSRWLockExclusive(&g_vsLock);
}

// ---- Pixel shaders: where the sun and fog constants are ---------------------------------------------

struct LightRegisters
{
	int sun = -1, sunCount = 0, fog = -1;
	bool world = false; // a world material (see CaptureLights)
};
static SRWLOCK g_psLock = SRWLOCK_INIT;
static std::unordered_map<void*, LightRegisters> g_psLights;

void Scene_OnCreatePixelShader(IDirect3DPixelShader9* ps, const DWORD* code)
{
	if (!ps)
		return;
	ConstantTable t;
	LightRegisters r;
	if (code && (code[0] & 0xFFFF0000) == 0xFFFF0000 && ReadConstantTable(code, t))
	{
		if (const ShaderConstant* c = t.Find("g_ShadowedDirect", RS_FLOAT4)) // struct { m_Direction; m_Color; ... }
		{
			r.sun = c->reg;
			r.sunCount = c->count;
			for (const ShaderConstant& k : t.constants)
				r.world = r.world || k.name.compare(0, 6, "Layer0") == 0;
		}
		r.fog = t.Register("g_FogColor", RS_FLOAT4);
	}
	AcquireSRWLockExclusive(&g_psLock);
	if (r.sun >= 0 || r.fog >= 0)
		g_psLights[ps] = r;
	else
		g_psLights.erase(ps); // the address may have belonged to a released shader
	ReleaseSRWLockExclusive(&g_psLock);
}

// The game lights its characters with another sun colour than the world, in the same constant (frame
// dumps: 0.63, 0.56, 0.48 on every character shader, 1.32, 1.11, 0.84 on the world's), and which is
// drawn first changes with the view. So the colour is the one the world's materials get (their
// parameters are named Layer0...), kept through frames that draw none; the characters' only stands
// in until the first world material is seen.
static void CaptureLights(IDirect3DDevice9* dev, IDirect3DPixelShader9* ps)
{
	if (!ps)
		return;
	LightRegisters r;
	AcquireSRWLockShared(&g_psLock);
	auto it = g_psLights.find(ps);
	if (it != g_psLights.end())
		r = it->second;
	ReleaseSRWLockShared(&g_psLock);
	float v[8];
	if (r.sun >= 0 && (!S.sunOk || (r.world && !S.sunColourOk && r.sunCount >= 2)) &&
		SUCCEEDED(dev->GetPixelShaderConstantF(r.sun, v, r.sunCount >= 2 ? 2 : 1)))
	{
		float len = sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
		if (len > 0.5f && len < 2.0f) // a direction (not an unset register)
		{
			for (int k = 0; k < 3; k++)
				S.sunDir[k] = v[k] / len;
			if (!S.sunKnown)
				LogInfo("Main pass: sun direction found (%.3f, %.3f, %.3f).", S.sunDir[0], S.sunDir[1], S.sunDir[2]);
			S.sunOk = S.sunKnown = true;
			if (r.sunCount >= 2 && (r.world || !S.sunColourWorld))
			{
				for (int k = 0; k < 3; k++)
					S.sunColour[k] = v[4 + k] > 0 ? v[4 + k] : 0;
				S.sunColourKnown = true;
				if (r.world)
					S.sunColourOk = S.sunColourWorld = true;
			}
		}
	}
	if (r.fog >= 0 && !S.fogOk && SUCCEEDED(dev->GetPixelShaderConstantF(r.fog, S.fogColour, 1)))
		S.fogOk = true;
}

// ---- Pass census (log only) ------------------------------------------------------------------------
//
// Every z/w pass of a frame (RT1 an R32F target the size of RT0) counts as the main pass, and the
// camera is the first one read in any of them. A frame with more than one such pass (a full-size
// reflection, say) or a camera with the other handedness would point every effect at the wrong
// target or view. The log gets the frame's passes, where the camera came from and its handedness,
// the first time and whenever that changes, so players' logs can be compared with ours.

static struct
{
	IDirect3DSurface9* colour[8] = {}; // not referenced
	UINT w[8] = {}, h[8] = {};
	int binds[8] = {};
	int n = 0;
	int cameraPass = -1; // index into colour[] of the pass the camera was read in
	double handedness = 0;
	std::string last;
} g_census;

static int CensusPass(IDirect3DSurface9* colour)
{
	for (int i = 0; i < g_census.n; i++)
		if (g_census.colour[i] == colour)
			return i;
	return -1;
}

static void CensusBind(IDirect3DSurface9* colour, UINT w, UINT h)
{
	if (!LogEnabled())
		return;
	int i = CensusPass(colour);
	if (i < 0 && g_census.n < 8)
	{
		i = g_census.n++;
		g_census.colour[i] = colour;
		g_census.w[i] = w;
		g_census.h[i] = h;
		g_census.binds[i] = 0;
	}
	if (i >= 0)
		g_census.binds[i]++;
}

static void CensusEndFrame()
{
	if (g_census.n > 0 && LogEnabled())
	{
		std::string d, key; // key: what's compared with the last line logged (not the batch counts, which vary)
		char buf[160];
		for (int i = 0; i < g_census.n; i++)
		{
			snprintf(buf, sizeof(buf), "%ux%u%s;", g_census.w[i], g_census.h[i], i == g_census.cameraPass ? "c" : "");
			key += buf;
			snprintf(buf, sizeof(buf), "%s#%d %ux%u (%d batch%s)%s", i ? ", " : "", i + 1, g_census.w[i], g_census.h[i], g_census.binds[i],
				g_census.binds[i] == 1 ? "" : "es", i == g_census.cameraPass ? " [camera]" : "");
			d += buf;
		}
		if (g_census.cameraPass < 0)
			d += "; no camera";
		else
		{
			snprintf(buf, sizeof(buf), "; camera handedness %s", g_census.handedness > 0 ? "+" : "-");
			d += buf;
			key += buf;
		}
		if (key != g_census.last)
		{
			g_census.last = key;
			LogInfo("Scene passes (z/w target next to a same-size colour target) in frame %u: %s.", S.frame, d.c_str());
		}
	}
	g_census.n = 0;
	g_census.cameraPass = -1;
}

// ---- Camera ------------------------------------------------------------------------------------

static void CaptureCamera(IDirect3DDevice9* dev, IDirect3DVertexShader9* vs)
{
	if (!vs)
		return;
	CameraRegisters r;
	AcquireSRWLockShared(&g_vsLock);
	auto it = g_vsMatrices.find(vs);
	if (it != g_vsMatrices.end())
		r = it->second;
	ReleaseSRWLockShared(&g_vsLock);
	if (!r.Found())
		return;
	// Needs a device that keeps shader constants readable (not a pure device).
	float wvp[16], world[16];
	if (FAILED(dev->GetVertexShaderConstantF(r.wvp, wvp, 4)) || FAILED(dev->GetVertexShaderConstantF(r.world, world, 4)))
		return;
	char why[160];
	Camera cam;
	if (!CameraFromMatrices(wvp, world, cam, why, sizeof(why)))
	{
		static bool warned = false;
		if (!warned)
		{
			warned = true;
			LogWarn("Main pass: could not read the camera from the shader constants (%s).", why);
		}
		return;
	}

	// ---- JITTER: TAA's projection offset ---------------------------------------------------------
	// These matrices are the game's, unjittered: TAA moves the image by its sub-pixel offset inside the
	// vertex shaders (c255, see taa/vsjitter.h), not in the constants. So `camera` stays unjittered
	// (TAA's resolve reprojects its unjittered history with it), and `rasterCamera` gets the offset
	// this draw was rasterised with, folded into the projection: c255 here is the value every scene
	// draw of this frame gets (TAA sets it per frame, before the depth prepass). The previous frame's
	// raster camera (with its own offset) becomes prevRasterCamera at Present.
	S.taa.jittered = g_liveJitter.on;
	for (int k = 0; k < 2; k++)
	{
		S.taa.jitterNdc[k] = g_liveJitter.on ? g_liveJitter.ndc[k] : 0.0f;
		S.taa.jitterPx[k] = g_liveJitter.on ? g_liveJitter.px[k] : 0.0f;
	}
	S.rasterCamera = S.taa.jittered ? Jittered(cam, S.taa.jitterNdc[0], S.taa.jitterNdc[1]) : cam;

	static bool logged = false;
	if (!logged)
	{
		logged = true;
		LogInfo("Main pass: camera found (near %.3f m, far %.0f m, horizontal fov %.1f deg).", -cam.f.B / cam.f.A,
			cam.f.B / (1.0f - cam.f.A), 2.0 * atan(1.0 / cam.f.P00) * 57.29578);
	}
	S.camera = cam;
	if (LogEnabled())
	{
		g_census.cameraPass = CensusPass(S.sceneColour);
		// Sign of det(right row, up row, forward row) of the view-projection: a mirrored view flips it.
		const double* r0 = cam.viewProj.m[0];
		const double* r1 = cam.viewProj.m[1];
		const double* r3 = cam.viewProj.m[3];
		g_census.handedness = r0[0] * (r1[1] * r3[2] - r1[2] * r3[1]) - r0[1] * (r1[0] * r3[2] - r1[2] * r3[0]) +
			r0[2] * (r1[0] * r3[1] - r1[1] * r3[0]);
	}
}

// ---- Hooks ---------------------------------------------------------------------------------------

void Scene_AfterSetRenderTarget(DWORD index, IDirect3DSurface9* s)
{
	if (index == 0)
	{
		// The answer cached for RT1 was for the old RT0 (the key would miss anyway; this also keeps a
		// freed surface's address, reused by a new one, from matching it).
		ForgetRt1();
		S.rt0 = s;
		if (s)
		{
			// D3D9 resets the viewport to the full target when RT0 changes.
			D3DSURFACE_DESC d;
			if (SUCCEEDED(s->GetDesc(&d)))
				S.viewport = { 0, 0, d.Width, d.Height, 0.0f, 1.0f };
		}
		return;
	}
	if (index != 1)
		return;
	S.rt1 = s;
	ForgetRt1();
	if (!s)
	{
		// Between batches, or the end of the opaque pass.
		S.inOpaquePass = false;
		return;
	}
	// The game's anti-aliasing: its z/w target or the colour next to it is multisampled. (Any R32F
	// render target as RT1 counts here, so the warning shows even when the rest doesn't match.)
	D3DSURFACE_DESC d;
	if (SUCCEEDED(s->GetDesc(&d)) && d.Format == D3DFMT_R32F && (d.Usage & D3DUSAGE_RENDERTARGET))
	{
		D3DSURFACE_DESC c;
		if (d.MultiSampleType != D3DMULTISAMPLE_NONE || (S.rt0 && SUCCEEDED(S.rt0->GetDesc(&c)) && c.MultiSampleType != D3DMULTISAMPLE_NONE))
			S.msaaFrame = (int)S.frame;
	}
	// Binding something else as RT1 doesn't end the pass (only unbinding does), as in the effects.
	const ZwBinding b = InspectRt1(s, S.rt0);
	g_rt1.valid = true;
	g_rt1.s = s;
	g_rt1.rt0 = S.rt0;
	g_rt1.b = b;
	if (!b.MainPass())
		return;
	S.passSeen = S.inOpaquePass = true;
	S.sceneColour = S.rt0;
	S.sceneColourTexture = b.colourTexture;
	S.zw = s;
	S.width = b.width;
	S.height = b.height;
	CensusBind(S.rt0, b.width, b.height);
}

void Scene_AfterSetViewport(const D3DVIEWPORT9* vp)
{
	if (vp)
		S.viewport = *vp;
}

void Scene_BeforeDraw(IDirect3DDevice9* dev, IDirect3DVertexShader9* vs, IDirect3DPixelShader9* ps)
{
	if (S.inOpaquePass)
	{
		// The first opaque draw with the camera matrices sets this frame's camera; the first ones
		// with the sun and fog constants, the sun and fog. A pure device can't read its constants
		// back: no point asking it on every opaque draw of every frame.
		if (S.pureDevice)
			return;
		if (!S.camera.ok)
			CaptureCamera(dev, vs);
		if (!S.sunOk || !S.sunColourOk || !S.fogOk)
			CaptureLights(dev, ps);
		return;
	}
	if (S.passSeen && S.rt0 == S.sceneColour && IsSkyViewport(S.viewport))
		S.skySeen = true;
}

void Scene_EndFrame()
{
	CensusEndFrame();
	if (S.camera.ok)
	{
		S.prevCamera = S.camera;
		S.prevRasterCamera = S.rasterCamera;
		S.taa.prevJittered = S.taa.jittered;
		for (int k = 0; k < 2; k++)
		{
			S.taa.prevJitterNdc[k] = S.taa.jitterNdc[k];
			S.taa.prevJitterPx[k] = S.taa.jitterPx[k];
		}
	}
	S.camera.ok = S.rasterCamera.ok = false;
	S.taa.running = S.taa.assist = S.taa.historyValid = S.taa.jittered = false;
	for (int k = 0; k < 2; k++)
		S.taa.jitterNdc[k] = S.taa.jitterPx[k] = 0.0f;
	S.sunOk = S.sunColourOk = S.fogOk = false;
	S.passSeen = S.inOpaquePass = S.skySeen = false;
	S.waterMask = nullptr;
	S.sceneColour = nullptr;
	S.sceneColourTexture = nullptr;
	S.zw = nullptr;
	S.frame++;
}

void Scene_OnLostDevice()
{
	ForgetRt1(); // Reset frees the game's targets: their addresses may come back as other surfaces
	g_census.n = 0;
	g_census.cameraPass = -1;
	S.passSeen = S.inOpaquePass = S.skySeen = false;
	S.waterMask = nullptr;
	S.sceneColour = nullptr;
	S.sceneColourTexture = nullptr;
	S.zw = nullptr;
	S.camera.ok = S.prevCamera.ok = S.rasterCamera.ok = S.prevRasterCamera.ok = false;
	S.sunOk = S.sunColourOk = S.fogOk = false;
	const unsigned taaFrame = S.taa.frame;
	S.taa = TaaFrameState();
	S.taa.frame = taaFrame;
	float zero[2] = { 0, 0 };
	Scene_TaaJitter(false, zero, zero); // Reset sets every shader constant to 0
}

void Scene_SetPureDevice(bool pure) { S.pureDevice = pure; }

void Scene_OnDeviceReady(IDirect3DSurface9* backBuffer)
{
	Scene_OnLostDevice();
	S.rt0 = backBuffer;
	S.rt1 = nullptr;
	D3DSURFACE_DESC d;
	if (backBuffer && SUCCEEDED(backBuffer->GetDesc(&d)))
		S.viewport = { 0, 0, d.Width, d.Height, 0.0f, 1.0f };
}

} // namespace core
