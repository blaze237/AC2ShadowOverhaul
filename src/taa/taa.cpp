// See taa.h for the overview, vsjitter.cpp for the vertex shader side, shaders/taa.hlsl for the passes.
#include "taa.h"
#include "vsjitter.h"
#include "common.h"
#include "shaders_gen.h"
#include "core/scene.h"
#include "core/fxpass.h"
#include "core/gputimer.h"
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <map>
#include <unordered_map>

namespace taa
{

static_assert(kJitterReg == core::kJitterRegister, "TAA's jitter register is the one the effects' passes clear");

// ---- Settings ----------------------------------------------------------------------------------

static bool g_enabled = false;
static volatile bool g_on = true;
static float g_feedback = 0.95f;      // history weight when still
static float g_motionFeedback = 0.8f; // history weight in fast motion
static float g_motionPixels = 16.0f;  // motion (pixels per frame) counted as fast
// [TAA] MotionSharpness: under camera motion the history is fetched between texel centres every
// frame, and each such resample softens it a little; carried over many frames that compounds into
// the blur TAA is known for. This raises the new frame's weight by how far between texel centres
// the fetch lands (taa.hlsl), up to 0.5 at 1; a still camera is unaffected. 0 = as before.
static float g_motionSharpness = 0.3f;
// [TAA] SharpEdgeHistory: beside the edge of something nearer, fetch the history with
// Catmull-Rom like everywhere else instead of bilinearly (taa.hlsl, candidate A). Sharper there,
// slightly less accurate in the tests; off by default.
static bool g_sharpEdgeHistory = false;
static float g_depthTolerance = 0.05f;
static float g_sharpness = 0.5f;
// [TAA] SharpenOvershoot: how far past the range of a pixel and its 4 neighbours the sharpen may go,
// as a fraction of that range (taa.hlsl PS_Output). 0 = never (no halos, but the sharpen hardly
// shows); higher = punchier, with faint halos.
static float g_sharpenOvershoot = 0.25f;
static float g_clipGamma = 1.25f;
static float g_mipBias = -0.5f;
static float g_jitterScale = 1.0f;
static int g_debugView = 0;
// [TAA] WaterResponse: on the water (where the water's mask says it was drawn, core/scene.h) each
// frame weighs at least this much. The waves change every frame, so the usual long average flattens
// their bends of the reflection; 1 = no averaging on water.
static float g_waterResponse = 0.75f;
// [TAA] AssistEffects: while TAA runs, the other effects lean on its averaging (core/scene.h
// Scene_TaaAssist): the fog varies its ray-march noise per frame, and the water its reflection trace's. (AO, contact shadows and SSGI used to
// as well, and blurred less: dropped, see ao.cpp's top.) The jitter-correct reconstruction doesn't depend on it:
// that is a matter of correctness, not taste.
static bool g_assist = true;
// Strength k of the reversible c / (1 + k luma) the history is kept in (taa.hlsl Compress): damps
// fireflies while keeping the 0..1 range nearly linear (k = 1 darkened edges in tests).
static const float kHdrCompression = 0.25f;
// A history further than this from the frame's jitter-free estimate (in units of the local
// contrast) is trusted less: it was uncovered from behind something at the same depth (taa.hlsl).
static const float kDistrust = 0.6f;

bool Taa_Enabled() { return g_enabled; }
bool Taa_Active() { return g_enabled && g_on; }

static float Clamp(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }

TaaSettings Taa_GetSettings()
{
	TaaSettings t;
	t.on = g_on;
	t.feedback = g_feedback;
	t.motionFeedback = g_motionFeedback;
	t.sharpness = g_sharpness;
	t.mipBias = g_mipBias;
	t.jitterScale = g_jitterScale;
	t.clipBox = g_clipGamma;
	t.depthTolerance = g_depthTolerance;
	t.debugView = g_debugView;
	t.assist = g_assist;
	t.waterResponse = g_waterResponse;
	t.motionSharpness = g_motionSharpness;
	t.motionPixels = g_motionPixels;
	t.sharpEdgeHistory = g_sharpEdgeHistory;
	t.sharpenOvershoot = g_sharpenOvershoot;
	return t;
}

// Called on the render thread (the menu runs at Present). The mip bias goes on or off at the next
// render target change, which comes many times before the next scene draw.
void Taa_SetSettings(const TaaSettings& t)
{
	g_on = t.on;
	g_feedback = Clamp(t.feedback, 0.0f, 0.98f);
	g_motionFeedback = Clamp(t.motionFeedback, 0.0f, 0.98f);
	g_sharpness = Clamp(t.sharpness, 0.0f, 2.0f);
	g_mipBias = Clamp(t.mipBias, -2.0f, 1.0f);
	g_jitterScale = Clamp(t.jitterScale, 0.0f, 2.0f);
	g_clipGamma = Clamp(t.clipBox, 0.5f, 4.0f);
	g_depthTolerance = Clamp(t.depthTolerance, 0.001f, 1.0f);
	g_debugView = t.debugView < 0 ? 0 : t.debugView > 3 ? 3 : t.debugView;
	g_assist = t.assist;
	g_waterResponse = Clamp(t.waterResponse, 0.0f, 1.0f);
	g_motionSharpness = Clamp(t.motionSharpness, 0.0f, 1.0f);
	g_motionPixels = Clamp(t.motionPixels, 1.0f, 64.0f);
	g_sharpEdgeHistory = t.sharpEdgeHistory;
	g_sharpenOvershoot = Clamp(t.sharpenOvershoot, 0.0f, 1.0f);
}

static CRITICAL_SECTION& VsLock(); // (below)

bool Taa_Init()
{
	VsLock(); // made here, on the main thread, before the game's loading threads create shaders
	const char* S = "TAA";
	g_enabled = IniInt(S, "Enabled", 1) != 0;
	// The settings are read even when it's disabled: its menu still shows them and saves changes to them.
	g_on = IniInt(S, "StartEnabled", 1) != 0;
	g_feedback = Clamp(IniFloat(S, "Feedback", 0.95f), 0.0f, 0.98f);
	g_motionFeedback = Clamp(IniFloat(S, "MotionFeedback", 0.8f), 0.0f, 0.98f);
	g_sharpness = Clamp(IniFloat(S, "Sharpness", 0.5f), 0.0f, 2.0f);
	g_sharpenOvershoot = Clamp(IniFloat(S, "SharpenOvershoot", 0.25f), 0.0f, 1.0f);
	g_motionSharpness = Clamp(IniFloat(S, "MotionSharpness", 0.3f), 0.0f, 1.0f);
	g_sharpEdgeHistory = IniInt(S, "SharpEdgeHistory", 0) != 0;
	g_motionPixels = Clamp(IniFloat(S, "MotionPixels", 16.0f), 1.0f, 64.0f);
	g_mipBias = Clamp(IniFloat(S, "MipBias", -0.5f), -2.0f, 1.0f);
	g_jitterScale = Clamp(IniFloat(S, "JitterScale", 1.0f), 0.0f, 2.0f);
	g_clipGamma = Clamp(IniFloat(S, "ClipBox", 1.25f), 0.5f, 4.0f);
	g_depthTolerance = Clamp(IniFloat(S, "DepthTolerance", 0.05f), 0.001f, 1.0f);
	g_debugView = IniInt(S, "DebugView", 0);
	if (g_debugView < 0 || g_debugView > 3)
		g_debugView = 0; // the menu names only views 0-3
	g_waterResponse = Clamp(IniFloat(S, "WaterResponse", 0.75f), 0.0f, 1.0f);
	g_assist = IniInt(S, "AssistEffects", 1) != 0;
	if (!g_enabled)
	{
		LogInfo("TAA: off ([TAA] Enabled=0).");
		return false;
	}
	LogInfo("TAA: feedback %.2f (moving %.2f at %.0f px), motion sharpness %.2f, sharpness %.2f (overshoot %.2f), mip bias %.2f, jitter %.2f, clip box %.2f, depth tolerance %.3f, water response %.2f%s%s%s%s.",
		(double)g_feedback, (double)g_motionFeedback, (double)g_motionPixels, (double)g_motionSharpness, (double)g_sharpness, (double)g_sharpenOvershoot, (double)g_mipBias, (double)g_jitterScale, (double)g_clipGamma,
		(double)g_depthTolerance, (double)g_waterResponse, g_on ? "" : " (starting off)", g_debugView ? ", debug view on" : "",
		g_assist ? ", averaging the fog" : ", fog as without TAA", g_sharpEdgeHistory ? ", sharp edge history" : "");
	return true;
}

// ---- Vertex shaders ----------------------------------------------------------------------------

static std::map<std::string, int> g_skipReasons;
static int g_vsRewritten = 0, g_vsSkipped = 0;

// The lock around the counts above. Taa_RewriteVS runs on the game's loading threads, several at
// once, so a "made yet?" flag could let two of them initialise it. A function-local static is
// initialised exactly once even then (C++11; the build doesn't turn that off with
// -fno-threadsafe-statics). Taa_Init makes it early anyway; the tests call Taa_RewriteVS without it.
static CRITICAL_SECTION& VsLock()
{
	struct Lock
	{
		CRITICAL_SECTION cs;
		Lock() { InitializeCriticalSection(&cs); }
	};
	static Lock lock; // never deleted: loading threads may still use it while the process exits
	return lock.cs;
}

bool Taa_RewriteVS(const DWORD* code, std::vector<DWORD>& out, VsJitterInfo& info, unsigned otherParts)
{
	std::string reason;
	bool ok = VsJitter_Rewrite(code, out, info, reason, VS_JITTER | otherParts);
	CRITICAL_SECTION& lock = VsLock();
	EnterCriticalSection(&lock);
	if (info.jitter)
		g_vsRewritten++;
	else
	{
		g_vsSkipped++;
		int& n = g_skipReasons[reason];
		if (n++ == 0)
			LogInfo("TAA: vertex shader left unjittered: %s (further ones with this reason are only counted).", reason.c_str());
	}
	int total = g_vsRewritten + g_vsSkipped;
	if (total == 1 || total % 200 == 0)
		LogInfo("TAA: %d vertex shaders jitterable, %d left alone.", g_vsRewritten, g_vsSkipped);
	LeaveCriticalSection(&lock);
	return ok && g_enabled;
}

// ---- Camera ------------------------------------------------------------------------------------

// This frame's camera is core::Scene().camera (the first opaque draw with the camera matrices; they
// are unjittered: the jitter is added in the vertex shaders). g_camOk: it was there by the time the
// main pass drew into this frame's scene targets. g_prevCam: the camera of the history.
static bool g_camOk = false;
static core::Camera g_prevCam;

// ---- Device state ------------------------------------------------------------------------------

static const core::DeviceFns& D = core::Orig();

static bool g_failed = false; // TAA can't run on this device: no shader model 3, or the shaders failed (logged once)
static core::CreateRetry g_retry("TAA"); // its history targets / state block couldn't be made: later
// A pure device never gives us the camera (core/scene.h): TAA is off, as if it had failed.
static bool Unavailable() { return g_failed || core::Scene().pureDevice; }
static core::RenderTarget g_hist[2];
static int g_histIndex = 0; // the one written next
static UINT g_histW, g_histH;
static core::PassState g_state;
// What the passes set (Resolve): samplers 0-4, c0-c14.
static const UINT kPassConsts = 15;
static const core::PassStateDesc kPassState = { 5, kPassConsts };
static IDirect3DVertexShader9* g_vsFull;
static IDirect3DPixelShader9 *g_psResolve, *g_psOutput;
static IDirect3DVertexDeclaration9* g_decl;

// Per frame.
static bool g_inScene = false;         // the main pass was seen this frame
static bool g_resolved = false;        // the resolve ran (or was attempted) this frame
static bool g_resolvedOk = false;      // ... and produced a new history
static IDirect3DSurface9* g_sceneSurf; // the game's scene colour / z/w targets this frame
static IDirect3DTexture9* g_sceneTex;
static IDirect3DSurface9* g_depthSurf;
static UINT g_sceneW, g_sceneH;        // size of the last scene seen (render targets of this size get jitter)
static IDirect3DBaseTexture9* g_bound[21]; // textures bound per sampler (0-15, then the 5 vertex samplers)
static DWORD g_sceneBound = 0;         // samplers where the scene colour is bound now
static DWORD g_sceneRead = 0;          // ... and bound there since the main pass began (what the resolve waits for:
                                       // a binding left from the last frame's post-processing isn't a read)

// Across frames.
static bool g_historyValid = false;    // the last frame produced a history this frame can use
static bool g_jitterFrame = false;     // this frame is rendered with jitter
static float g_jitterPx[2];            // this frame's jitter in pixels (scene moved by this, y down)
static unsigned g_frame = 0;
static float g_c255[4];                // what c255 should hold for the jittered shaders (the jitter or 0)
static bool g_c255Known = false;       // c255 holds g_c255 (never while the game's value is in it)
static bool g_jitterOn = false;        // c255 currently holds the jitter (and the mip bias is applied)
static DWORD g_gameBias[16];           // the game's own D3DSAMP_MIPMAPLODBIAS per sampler

static void ReleaseResources()
{
	for (int i = 0; i < 2; i++)
		g_hist[i].Release();
	g_state.Release();
	g_histW = g_histH = 0;
	g_historyValid = false;
}

static void ForgetDevice();

static void Fail(const char* what, HRESULT hr)
{
	LogWarn("TAA disabled: %s (0x%08lX).", what, hr);
	g_failed = true;
	ReleaseResources();
}

void Taa_OnDeviceCreated(IDirect3D9* d3d, UINT adapter, IDirect3DDevice9* dev)
{
	ForgetDevice();
	D3DCAPS9 caps = {};
	dev->GetDeviceCaps(&caps);
	D3DDISPLAYMODE mode = {};
	d3d->GetAdapterDisplayMode(adapter, &mode);
	bool filter = SUCCEEDED(d3d->CheckDeviceFormat(adapter, caps.DeviceType, mode.Format != D3DFMT_UNKNOWN ? mode.Format : D3DFMT_X8R8G8B8,
		D3DUSAGE_QUERY_FILTER, D3DRTYPE_TEXTURE, D3DFMT_A16B16G16R16F));
	LogInfo("TAA: GPU has vertex shader %lu.%lu, pixel shader %lu.%lu (%lu instruction slots), float16 filtering %s.",
		(caps.VertexShaderVersion >> 8) & 0xFF, caps.VertexShaderVersion & 0xFF, (caps.PixelShaderVersion >> 8) & 0xFF,
		caps.PixelShaderVersion & 0xFF, caps.MaxPixelShader30InstructionSlots, filter ? "yes" : "NO");
	if (caps.PixelShaderVersion < D3DPS_VERSION(3, 0) || caps.VertexShaderVersion < D3DVS_VERSION(3, 0))
		Fail("the GPU lacks shader model 3", 0);
	else if (caps.MaxPixelShader30InstructionSlots < 1024)
		Fail("the GPU's pixel shaders are too short for the resolve (it needs about 790 instruction slots)", 0);
	else if (!filter)
		LogWarn("TAA: the GPU can't filter float16 textures; the history will look blocky in motion.");
}

static bool EnsureResources(IDirect3DDevice9* dev, UINT w, UINT h)
{
	if (g_failed)
		return false;
	HRESULT hr;
	if (!g_vsFull)
	{
		// Our own full-screen VS goes to the original CreateVertexShader (never jittered).
		if (FAILED(hr = D.CreateVertexShader(dev, kTaaFullscreenVs, &g_vsFull)) || FAILED(hr = dev->CreatePixelShader(kTaaResolvePs, &g_psResolve)) ||
			FAILED(hr = dev->CreatePixelShader(kTaaOutputPs, &g_psOutput)) || !(g_decl = core::FullscreenDecl(dev)))
		{
			Fail("could not create its shaders", hr);
			return false;
		}
	}
	if (g_hist[0].tex && g_histW == w && g_histH == h)
		return true;
	if (!g_retry.Due())
		return false; // the last attempt failed: no resolve (so no jitter) until its pause is over
	ReleaseResources();
	// A failure here may be a passing shortage of video memory (core::CreateRetry): release and try
	// again later.
	const char* what = nullptr;
	for (int i = 0; i < 2 && !what; i++)
		if (FAILED(hr = g_hist[i].Create(dev, w, h, D3DFMT_A16B16G16R16F)))
			what = "could not create its history targets";
	if (!what && FAILED(hr = g_state.Create(dev, kPassState)))
		what = "could not create a state block";
	if (what)
	{
		ReleaseResources();
		g_retry.Failed(what, hr);
		return false;
	}
	g_retry.Succeeded();
	g_histW = w;
	g_histH = h;
	g_historyValid = false;
	LogInfo("TAA: history targets created for %ux%u.", w, h);
	return true;
}

// ---- Jitter ------------------------------------------------------------------------------------

static float Halton(unsigned i, unsigned base)
{
	float f = 1.0f, r = 0.0f;
	for (; i; i /= base)
	{
		f /= (float)base;
		r += f * (float)(i % base);
	}
	return r;
}

// ---- c255: the game's or ours ------------------------------------------------------------------
//
// c255 is free in every vertex shader of AC2's frame dump, but a game shader elsewhere may read it (a
// bone or instance array reaching it). Such shaders are left unjittered (vsjitter.cpp) and must see
// the game's value there, while the jittered ones must see ours. So c255 changes hands: the game's
// writes go through untouched and c255 holds the game's value from then on; before a draw whose
// vertex shader wants the other value, it gets it (Taa_BeforeGameDraw). Until the game first writes
// c255 that never happens, and a draw costs one compare. Our passes save and restore c255 with the
// rest of the game's state (core::PassState), so they don't change whose value is in it.
static bool g_gameWroteC255 = false; // the game has written c255 since the last Reset: draws check whose value it holds
static bool g_gameOwnsC255 = false;  // c255 holds the game's value (then not g_c255: g_c255Known is false)
static float g_gameC255[4];          // the game's value, while c255 holds ours
// Every vertex shader the game made through the hooks: does it read the game's c255?
static SRWLOCK g_vsReadsLock = SRWLOCK_INIT;
static std::unordered_map<IDirect3DVertexShader9*, bool> g_vsReads;
static IDirect3DVertexShader9* g_curVs; // the game's bound vertex shader
static int g_curVsReads = -1;          // ... reads the game's c255 (-1: not looked up yet)

// Called on the game's loading threads too.
void Taa_OnCreateVertexShader(IDirect3DVertexShader9* vs, const DWORD* gameCode)
{
	if (!vs || !g_enabled)
		return;
	bool reads = VsJitter_ReadsJitterReg(gameCode);
	AcquireSRWLockExclusive(&g_vsReadsLock);
	g_vsReads[vs] = reads; // the address may have belonged to a released shader
	ReleaseSRWLockExclusive(&g_vsReadsLock);
}

static bool ReadsGameC255(IDirect3DVertexShader9* vs)
{
	if (!vs)
		return false; // fixed function
	AcquireSRWLockShared(&g_vsReadsLock);
	auto it = g_vsReads.find(vs);
	int known = it == g_vsReads.end() ? -1 : it->second ? 1 : 0;
	ReleaseSRWLockShared(&g_vsReadsLock);
	if (known >= 0)
		return known != 0;
	// Made before the hooks were in place, so never rewritten: its code is the game's.
	bool reads = false;
	UINT size = 0;
	if (SUCCEEDED(vs->GetFunction(nullptr, &size)) && size >= 4)
	{
		std::vector<DWORD> code(size / 4 + 1, 0x0000FFFF);
		reads = SUCCEEDED(vs->GetFunction(code.data(), &size)) && VsJitter_ReadsJitterReg(code.data());
	}
	AcquireSRWLockExclusive(&g_vsReadsLock);
	g_vsReads[vs] = reads;
	ReleaseSRWLockExclusive(&g_vsReadsLock);
	return reads;
}

void Taa_AfterSetVertexShader(IDirect3DVertexShader9* vs)
{
	g_curVs = vs;
	g_curVsReads = -1; // looked up at a draw, and only once the game has written c255
}

void Taa_AfterVertexConstants(IDirect3DDevice9*, UINT start, UINT count)
{
	if (start > (UINT)kJitterReg || start + count <= (UINT)kJitterReg)
		return;
	g_gameOwnsC255 = true; // it went through: ours goes back in before the next jittered draw
	g_c255Known = false;
	if (!g_gameWroteC255)
	{
		g_gameWroteC255 = true;
		static bool logged = false;
		if (!logged)
		{
			logged = true;
			LogInfo("TAA: the game writes vertex shader constant c255 (c%u-c%u); its shaders that read it get its value, the "
					"jittered ones the jitter (logged once).",
				start, start + count - 1);
		}
	}
}

void Taa_BeforeGameDraw(IDirect3DDevice9* dev)
{
	if (!g_gameWroteC255)
		return;
	if (g_curVsReads < 0)
		g_curVsReads = ReadsGameC255(g_curVs) ? 1 : 0;
	if ((g_curVsReads != 0) == g_gameOwnsC255)
		return;
	if (g_curVsReads)
	{
		D.SetVertexShaderConstantF(dev, kJitterReg, g_gameC255, 1);
		g_gameOwnsC255 = true;
		g_c255Known = false;
		return;
	}
	// The game's value is still in c255 (nothing of ours wrote it since): keep it for its shaders.
	if (FAILED(dev->GetVertexShaderConstantF(kJitterReg, g_gameC255, 1)))
	{
		memset(g_gameC255, 0, sizeof(g_gameC255)); // a pure device: they get 0
		static bool warned = false;
		if (!warned)
		{
			warned = true;
			LogWarn("TAA: c255 can't be read back (pure device); the game's shaders that read it get 0 after a jittered draw (logged once).");
		}
	}
	D.SetVertexShaderConstantF(dev, kJitterReg, g_c255, 1);
	g_gameOwnsC255 = false;
	g_c255Known = true;
}

static void SetC255(IDirect3DDevice9* dev, const float v[4])
{
	if (g_c255Known && memcmp(v, g_c255, sizeof(g_c255)) == 0)
		return;
	memcpy(g_c255, v, sizeof(g_c255));
	if (g_gameOwnsC255)
		return; // the game's value stays until a draw with a jittered shader (Taa_BeforeGameDraw)
	g_c255Known = true;
	D.SetVertexShaderConstantF(dev, kJitterReg, v, 1);
}

static void ApplyMipBias(IDirect3DDevice9* dev, bool on)
{
	for (DWORD s = 0; s < 16; s++)
	{
		float b;
		memcpy(&b, &g_gameBias[s], 4);
		b += on ? g_mipBias : 0.0f;
		DWORD v;
		memcpy(&v, &b, 4);
		D.SetSamplerState(dev, s, D3DSAMP_MIPMAPLODBIAS, v);
	}
}

// Jitter goes on scene-sized render target textures until the resolve (the depth prepass and main
// pass targets; not the back buffer, shadow maps or half-res targets).
static bool IsJitterTarget(IDirect3DSurface9* s)
{
	if (!s || !g_sceneW)
		return false;
	D3DSURFACE_DESC d = {};
	if (FAILED(s->GetDesc(&d)) || d.Width != g_sceneW || d.Height != g_sceneH)
		return false;
	IDirect3DTexture9* tex = nullptr;
	if (FAILED(s->GetContainer(core::kIID_Texture9, (void**)&tex)) || !tex)
		return false;
	tex->Release();
	return true;
}

static void UpdateJitter(IDirect3DDevice9* dev)
{
	bool on = g_jitterFrame && !g_resolved && Taa_Active() && IsJitterTarget(core::Scene().rt0);
	float v[4] = { 0, 0, 0, 0 };
	if (on)
	{
		v[0] = 2.0f * g_jitterPx[0] / (float)g_sceneW;
		v[1] = -2.0f * g_jitterPx[1] / (float)g_sceneH;
	}
	SetC255(dev, v);
	core::Scene_TaaJitter(on, v, g_jitterPx); // the camera read of the frame takes what the scene draws get
	if (on != g_jitterOn)
	{
		g_jitterOn = on;
		ApplyMipBias(dev, on);
	}
}

DWORD Taa_SamplerState(DWORD sampler, D3DSAMPLERSTATETYPE type, DWORD value)
{
	if (type != D3DSAMP_MIPMAPLODBIAS || sampler >= 16)
		return value;
	g_gameBias[sampler] = value;
	if (!g_jitterOn || g_mipBias == 0.0f)
		return value;
	float b;
	memcpy(&b, &value, 4);
	b += g_mipBias;
	memcpy(&value, &b, 4);
	return value;
}

// ---- Frame tracking ----------------------------------------------------------------------------

static int SamplerSlot(DWORD stage)
{
	if (stage < 16)
		return (int)stage;
	if (stage >= D3DDMAPSAMPLER && stage <= D3DVERTEXTEXTURESAMPLER3)
		return 16 + (int)(stage - D3DDMAPSAMPLER);
	return -1;
}

void Taa_OnSetTexture(DWORD stage, IDirect3DBaseTexture9* tex)
{
	int slot = SamplerSlot(stage);
	if (slot < 0)
		return;
	g_bound[slot] = tex;
	if (g_sceneTex && tex == static_cast<IDirect3DBaseTexture9*>(g_sceneTex))
	{
		g_sceneBound |= 1u << slot;
		g_sceneRead |= 1u << slot;
	}
	else
	{
		g_sceneBound &= ~(1u << slot);
		g_sceneRead &= ~(1u << slot);
	}
}

// The game's z/w target bound as render target 1 next to a scene colour target of the same size.
static bool IsMainPass(IDirect3DSurface9* s, IDirect3DSurface9* rt0, UINT& w, UINT& h, IDirect3DTexture9*& sceneTex)
{
	const core::ZwBinding b = core::Scene_Rt1Binding(s, rt0); // inspected once per bind (core/scene.h)
	if (!b.zw || !b.zwTexture)
		return false;
	if (b.colourMsaa || !b.colourTexture)
	{
		static bool warned = false;
		if (!warned)
		{
			warned = true;
			LogWarn("TAA: the scene colour is %s; TAA needs the in-game anti-aliasing (MSAA) switched off.",
				b.colourMsaa ? "multisampled" : "not a texture");
		}
		return false;
	}
	sceneTex = b.colourTexture;
	w = b.width;
	h = b.height;
	return true;
}

void Taa_AfterSetRenderTarget(IDirect3DDevice9* dev, DWORD index, IDirect3DSurface9* s)
{
	if (!g_enabled || Unavailable())
		return;
	if (index == 0)
	{
		UpdateJitter(dev);
		return;
	}
	if (index != 1)
		return;
	if (!s || g_inScene || g_resolved || !Taa_Active())
		return;
	IDirect3DSurface9* rt0 = core::Scene().rt0;
	UINT w, h;
	IDirect3DTexture9* tex = nullptr;
	if (!IsMainPass(s, rt0, w, h, tex))
		return;
	g_inScene = true;
	g_sceneSurf = rt0;
	g_sceneTex = tex;
	g_depthSurf = s;
	g_sceneBound = 0;
	for (int i = 0; i < 21; i++)
		if (g_bound[i] == static_cast<IDirect3DBaseTexture9*>(tex))
			g_sceneBound |= 1u << i;
	g_sceneRead = 0; // only bindings from here on read this frame's scene
	if (w != g_sceneW || h != g_sceneH)
	{
		D3DSURFACE_DESC c = {};
		rt0->GetDesc(&c);
		LogInfo("TAA: scene found: %ux%u, colour format %d, z/w target R32F.", w, h, (int)c.Format);
		g_sceneW = w;
		g_sceneH = h;
		g_historyValid = false;
		// The depth prepass already drew this frame unjittered (its targets weren't the old size): no
		// jitter until the next frame, or the two passes disagree.
		g_jitterFrame = false;
		UpdateJitter(dev);
	}
	// The other effects run between here and the resolve: tell them TAA resolves this frame. Not while
	// its targets can't be made (g_retry waiting): nothing would average the noise they vary per frame.
	// So they are made here, before anyone is told, not at the resolve.
	if (EnsureResources(dev, w, h))
		core::Scene_TaaFrame(g_historyValid, g_frame, g_assist);
}

static void Resolve(IDirect3DDevice9* dev);

void Taa_BeforeDraw(IDirect3DDevice9* dev)
{
	if (!g_inScene || g_resolved)
		return;
	const core::SceneState& scene = core::Scene();
	if (g_sceneRead && scene.rt0 != g_sceneSurf)
		Resolve(dev);
	else if (!g_camOk && scene.rt0 == g_sceneSurf && scene.rt1 == g_depthSurf)
		g_camOk = scene.camera.ok; // set by the first draw into the scene targets with the camera matrices
}

void Taa_BeforeCopyFrom(IDirect3DDevice9* dev, IDirect3DSurface9* src)
{
	if (g_inScene && !g_resolved && src && src == g_sceneSurf)
		Resolve(dev);
}

void Taa_OnPresent(IDirect3DDevice9* dev)
{
	if (!g_enabled || Unavailable())
		return;
	if (g_inScene && !g_resolved)
	{
		static bool warned = false;
		if (!warned)
		{
			warned = true;
			LogWarn("TAA: a frame drew the scene but never read it back; no TAA on such frames (logged once).");
		}
	}
	// The history is usable next frame only if this frame made one.
	g_historyValid = g_resolvedOk;
	g_jitterFrame = g_resolvedOk && Taa_Active() && g_jitterScale > 0.0f;
	g_frame++;
	unsigned phase = (g_frame & 7) + 1;
	g_jitterPx[0] = (Halton(phase, 2) - 0.5f) * g_jitterScale;
	g_jitterPx[1] = (Halton(phase, 3) - 0.5f) * g_jitterScale;
	g_inScene = g_resolved = g_resolvedOk = false;
	g_sceneSurf = nullptr;
	g_sceneTex = nullptr;
	g_depthSurf = nullptr;
	g_sceneBound = g_sceneRead = 0;
	g_camOk = false;
	UpdateJitter(dev); // the back buffer is bound now: off until the next scene target
}

const char* Taa_Status()
{
	if (!g_enabled)
		return "disabled in the ini";
	if (core::Scene().pureDevice)
		return "unavailable: pure device (the camera can't be read)";
	if (g_failed)
		return "unavailable (see AC2ShadowOverhaul.log)";
	if (!g_on)
		return "off";
	if (g_retry.Waiting())
		return "waiting: could not create its history, trying again (see AC2ShadowOverhaul.log)";
	if (g_historyValid)
		return g_assist ? "working (also averaging the fog)" : "working";
	return "waiting for a 3D scene";
}

void Taa_OnLostDevice()
{
	ReleaseResources();
	g_retry.Reset(); // the Reset frees video memory: try again at once
	g_inScene = g_resolved = g_resolvedOk = false;
	g_sceneSurf = nullptr;
	g_sceneTex = nullptr;
	g_depthSurf = nullptr;
	g_sceneBound = g_sceneRead = 0;
	memset(g_bound, 0, sizeof(g_bound));
	g_jitterFrame = false;
	g_jitterOn = false;
	g_c255Known = false; // Reset sets all constants to 0 and unbinds the shaders
	g_gameWroteC255 = g_gameOwnsC255 = false;
	memset(g_gameC255, 0, sizeof(g_gameC255));
	g_curVs = nullptr;
	g_curVsReads = -1;
	memset(g_gameBias, 0, sizeof(g_gameBias));
	g_camOk = g_prevCam.ok = false;
	g_sceneW = g_sceneH = 0;
}

// What was known of the last device's state; the game makes its vertex shaders again on the new one.
static void ForgetDevice()
{
	Taa_OnLostDevice();
	g_failed = false;
	AcquireSRWLockExclusive(&g_vsReadsLock);
	g_vsReads.clear();
	ReleaseSRWLockExclusive(&g_vsReadsLock);
}

void Taa_OnDeviceDestroyed()
{
	// (The rest stays, for the game may go on with this device: ForgetDevice.)
	ReleaseResources();
	g_retry.Reset();
	// Made again on the new device.
	core::ReleaseObject(g_vsFull);
	core::ReleaseObject(g_psResolve);
	core::ReleaseObject(g_psOutput);
	g_decl = nullptr; // not ours (core::FullscreenDecl)
}

// ---- The passes --------------------------------------------------------------------------------

// The resolve's Gaussian through the 3x3 samples around a pixel (taa.hlsl c_Weights), which sit at
// (k % 3 - 1, k / 3 - 1) - jitter; normalised.
static void JitterWeights(float jx, float jy, float w[12])
{
	float sum = 0;
	for (int k = 0; k < 9; k++)
	{
		const float dx = (float)(k % 3 - 1) - jx, dy = (float)(k / 3 - 1) - jy;
		sum += w[k] = expf(-2.29f * (dx * dx + dy * dy));
	}
	for (int k = 0; k < 9; k++)
		w[k] /= sum;
	w[9] = w[10] = w[11] = 0;
}

static void Resolve(IDirect3DDevice9* dev)
{
	g_resolved = true;
	UpdateJitter(dev); // off from here on
	if (!g_camOk)
	{
		static bool warned = false;
		if (!warned)
		{
			warned = true;
			LogWarn("TAA: skipped a frame without camera matrices (logged once).");
		}
		return;
	}
	if (!EnsureResources(dev, g_sceneW, g_sceneH))
		return;

	const core::Camera& cam = core::Scene().camera;
	float reproj[4][4];
	// A camera cut (core::IsCameraCut, against the history's own camera) starts the history again: where
	// the depths of the two shots happen to agree (sky, flat ground) it would otherwise fade across.
	bool valid = g_historyValid && g_prevCam.ok && !core::IsCameraCut(cam, g_prevCam) && core::ReprojectionMatrix(cam, g_prevCam, reproj);
	if (!valid)
		memset(reproj, 0, sizeof(reproj));

	g_state.Save(dev);
	core::GpuTimer_Begin(dev, core::GT_TAA);
	g_state.BeginPasses(dev, g_decl, g_vsFull);
	for (DWORD s = 0; s < 5; s++)
	{
		core::SetSamplerClamp(dev, s, s == 1 ? D3DTEXF_LINEAR : D3DTEXF_POINT);
		D.SetSamplerState(dev, s, D3DSAMP_MIPMAPLODBIAS, 0); // not through the hook (it adds our mip bias)
	}

	IDirect3DTexture9* depthTex = nullptr;
	if (FAILED(g_depthSurf->GetContainer(core::kIID_Texture9, (void**)&depthTex)))
		depthTex = nullptr;
	const int cur = g_histIndex, prev = cur ^ 1;
	const float W = (float)g_sceneW, H = (float)g_sceneH;
	const float jx = g_jitterFrame ? g_jitterPx[0] : 0.0f, jy = g_jitterFrame ? g_jitterPx[1] : 0.0f;
	// The water's mask, if the water drew into it this frame (core/scene.h).
	IDirect3DTexture9* waterMask = core::Scene().waterMask;
	float c[kPassConsts][4] = {
		{ W, H, 1.0f / W, 1.0f / H },
		{ jx, jy, valid ? 1.0f : 0.0f, (float)g_debugView },
		{ reproj[0][0], reproj[0][1], reproj[0][2], reproj[0][3] },
		{ reproj[1][0], reproj[1][1], reproj[1][2], reproj[1][3] },
		{ reproj[2][0], reproj[2][1], reproj[2][2], reproj[2][3] },
		{ reproj[3][0], reproj[3][1], reproj[3][2], reproj[3][3] },
		{ (float)cam.A, (float)cam.B, (float)cam.P00, (float)cam.P11 },
		{ (float)cam.P02, (float)cam.P12, 0, 0 },
		{ 1.0f - g_feedback, 1.0f - g_motionFeedback, g_motionPixels, g_depthTolerance },
		{ g_sharpness, g_clipGamma, kHdrCompression, kDistrust },
		{ g_waterResponse, waterMask ? 1.0f : 0.0f, 0, 0 },
		{ g_motionSharpness, g_sharpEdgeHistory ? 1.0f : 0.0f, g_sharpenOvershoot, 0 },
	};
	JitterWeights(jx, jy, c[12]);
	dev->SetPixelShaderConstantF(0, &c[0][0], kPassConsts);

	// Resolve: scene + previous history -> new history.
	core::SetTarget(dev, g_hist[cur].surf, g_sceneW, g_sceneH);
	D.SetTexture(dev, 0, g_sceneTex);
	D.SetTexture(dev, 1, g_hist[prev].tex);
	D.SetTexture(dev, 2, depthTex);
	D.SetTexture(dev, 3, g_hist[prev].tex);
	D.SetTexture(dev, 4, waterMask);
	dev->SetPixelShader(g_psResolve);
	core::DrawFullscreen(dev);

	// Output: new history (sharpened) -> scene colour, colour channels only.
	core::SetTarget(dev, g_sceneSurf, g_sceneW, g_sceneH);
	D.SetTexture(dev, 0, nullptr);
	D.SetTexture(dev, 1, g_hist[cur].tex);
	D.SetTexture(dev, 2, nullptr);
	D.SetTexture(dev, 3, nullptr);
	D.SetTexture(dev, 4, nullptr);
	// Nor anywhere else the game left the scene colour bound: it's the target now. (The state block
	// binds it again afterwards.)
	for (int i = 4; i < 21; i++)
		if (g_sceneBound & (1u << i))
			D.SetTexture(dev, i < 16 ? (DWORD)i : D3DDMAPSAMPLER + (DWORD)(i - 16), nullptr);
	D.SetSamplerState(dev, 1, D3DSAMP_MINFILTER, D3DTEXF_POINT);
	D.SetSamplerState(dev, 1, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
	dev->SetRenderState(D3DRS_COLORWRITEENABLE, D3DCOLORWRITEENABLE_RED | D3DCOLORWRITEENABLE_GREEN | D3DCOLORWRITEENABLE_BLUE);
	dev->SetPixelShader(g_psOutput);
	core::DrawFullscreen(dev);

	core::GpuTimer_End(core::GT_TAA);
	g_state.Restore(dev);
	if (depthTex)
		depthTex->Release();
	// The state block put back c255 (the game's value or ours, as before) and the sampler biases as
	// they were when captured.
	g_c255Known = false;
	g_jitterOn = true;
	UpdateJitter(dev);

	g_histIndex = prev;
	g_prevCam = cam;
	g_resolvedOk = true;
	static bool first = true;
	if (first)
	{
		first = false;
		LogInfo("TAA: first frame resolved.");
	}
}

} // namespace taa
