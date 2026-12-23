// See motionblur.h for the overview, shaders/motionblur.hlsl for the passes.
#include "motionblur.h"
#include "common.h"
#include "shaders_gen.h"
#include "snap.h"
#include "still.h"
#include "core/scene.h"
#include "core/camera.h"
#include "core/fxpass.h"
#include "core/gputimer.h"
#include "core/riding.h"
#include <math.h>
#include <stdio.h>
#include <string.h>

namespace mb
{

// ---- Settings ----------------------------------------------------------------------------------

static bool g_enabled = false;
static MbSettings g_set = { true, 2.0f, 0.5f, 32, 16, 0, 3.0f, 7.0f, 5.0f, 10.0f };

// Reconstruction: depths within this fraction of each other blend.
static const float kSoftDepth = 0.05f;

static float Clamp(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }
static int ClampI(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

bool Mb_Enabled() { return g_enabled; }
bool Mb_Active() { return g_enabled && g_set.on; }
MbSettings Mb_GetSettings() { return g_set; }

void Mb_SetSettings(const MbSettings& s)
{
	g_set.on = s.on;
	g_set.strength = Clamp(s.strength, 0.0f, 2.0f);
	g_set.shutter = Clamp(s.shutter, 0.05f, 1.0f);
	g_set.maxBlur = ClampI(s.maxBlur, 8, 64);
	g_set.samples = ClampI(s.samples, 4, 32);
	g_set.debugView = ClampI(s.debugView, 0, 1);
	g_set.nearStart = Clamp(s.nearStart, 0.0f, 20.0f);
	// Raising the start pushes the end along; the end can't go below the start.
	g_set.nearEnd = Clamp(s.nearEnd, g_set.nearStart, 40.0f);
	g_set.horseStart = Clamp(s.horseStart, 0.0f, 20.0f);
	g_set.horseEnd = Clamp(s.horseEnd, g_set.horseStart, 40.0f);
}

bool Mb_Init()
{
	const char* S = "MotionBlur";
	g_enabled = IniInt(S, "Enabled", 1) != 0;
	// The settings are read even when it's disabled: its menu still shows them and saves changes to them.
	MbSettings s;
	s.on = IniInt(S, "StartEnabled", 1) != 0;
	s.strength = IniFloat(S, "Strength", 2.0f);
	s.shutter = IniFloat(S, "Shutter", 0.5f);
	s.maxBlur = IniInt(S, "MaxBlur", 32);
	s.samples = IniInt(S, "Samples", 16);
	s.debugView = IniInt(S, "DebugView", 0);
	s.nearStart = IniFloat(S, "NearFadeStart", 3.0f);
	s.nearEnd = IniFloat(S, "NearFadeEnd", 7.0f);
	s.horseStart = IniFloat(S, "HorseNearFadeStart", 5.0f);
	s.horseEnd = IniFloat(S, "HorseNearFadeEnd", 10.0f);
	Mb_SetSettings(s);
	if (!g_enabled)
	{
		LogInfo("Motion blur: off ([MotionBlur] Enabled=0).");
		return false;
	}
	LogInfo("Motion blur: strength %.2f, shutter %.2f, max %d px (1080p), %d samples, near fade %.1f-%.1f m on foot, %.1f-%.1f m on horseback%s%s.",
		(double)g_set.strength, (double)g_set.shutter, g_set.maxBlur, g_set.samples, (double)g_set.nearStart, (double)g_set.nearEnd,
		(double)g_set.horseStart, (double)g_set.horseEnd, g_set.on ? "" : " (starting off)", g_set.debugView ? ", debug view on" : "");
	core::Riding_Init();
	return true;
}

// ---- Device state ------------------------------------------------------------------------------

static const core::DeviceFns& D = core::Orig();

static bool g_canRead = true; // not a pure device (the camera can be read from the constants)
static bool g_failed = false; // can't run on this device: no shader model 3, or the shaders failed (for good)
static core::CreateRetry g_retry("Motion blur"); // its targets / state block couldn't be made: later
static core::RenderTarget g_prep, g_copy;          // full size
static core::RenderTarget g_tileRows, g_tile, g_nmax; // tile size (g_tileRows: tiles across x full height)
static UINT g_w = 0, g_h = 0, g_tilesX = 0, g_tilesY = 0, g_tileK = 0;
static D3DFORMAT g_copyFmt = D3DFMT_UNKNOWN;
static core::PassState g_state;
// What the passes set: samplers 0-2, c0-c11.
static const core::PassStateDesc kPassState = { 3, 12 };
static IDirect3DVertexShader9* g_vsFull;
static IDirect3DPixelShader9 *g_psPrep, *g_psTileMax, *g_psNeighborMax, *g_psReconstruct;
static IDirect3DVertexDeclaration9* g_decl;

// Per frame.
static bool g_applied = false;               // the passes ran (or were skipped) this frame
static IDirect3DBaseTexture9* g_bound[21];   // textures bound per sampler (0-15, then the 5 vertex samplers)
static DWORD g_sceneRead = 0;                // samplers the scene colour was bound to since the main pass began (a
                                             // binding left from the last frame's post-processing isn't a read)
static unsigned g_lastCamFrame = 0;          // the frame (core::Scene().frame) that last had a camera
static bool g_lastCamKnown = false;
static CameraMotion g_lastMotion;            // last frame's camera motion: its longest half-streak (still.h)
static unsigned g_lastMotionFrame = 0;       // ... that frame
static bool g_lastMotionKnown = false;
static LARGE_INTEGER g_lastPresent = {};     // when the last frame was presented (0: not yet)
static double g_frameSeconds = 0;            // how long the last frame took, Present to Present (0: unknown)

// Status for the menu: -1 waiting for a scene, 0 camera still, 1 blurring.
static int g_lastState = -1;

// Horseback: whether Ezio rides (core::Riding_OnHorse, read at Present), and how far the near fade
// has eased from the on-foot values (0) to the horseback ones (1).
static bool g_onHorse = false;
static float g_horseBlend = 0;
static const float kHorseBlendSeconds = 0.5f;

// The near fade in use this frame (metres).
static void NearFade(float& start, float& end)
{
	const float t = g_horseBlend * g_horseBlend * (3.0f - 2.0f * g_horseBlend); // smooth step
	start = g_set.nearStart + (g_set.horseStart - g_set.nearStart) * t;
	end = g_set.nearEnd + (g_set.horseEnd - g_set.nearEnd) * t;
	if (end < start)
		end = start;
}

// The targets that depend on K.
static void ReleaseTiles()
{
	g_tileRows.Release();
	g_tile.Release();
	g_nmax.Release();
	g_tilesX = g_tilesY = g_tileK = 0;
}

static void ReleaseResources()
{
	g_prep.Release();
	g_copy.Release();
	g_state.Release();
	ReleaseTiles();
	g_w = g_h = 0;
}

static void Fail(const char* what, HRESULT hr)
{
	LogWarn("Motion blur disabled: %s (0x%08lX).", what, hr);
	g_failed = true;
	ReleaseResources();
}

void Mb_OnDeviceCreated(IDirect3DDevice9* dev, DWORD flags)
{
	Mb_OnLostDevice(); // what was known of the last device's state
	g_failed = false;
	g_canRead = !(flags & D3DCREATE_PUREDEVICE);
	if (!g_enabled)
		return;
	D3DCAPS9 caps = {};
	dev->GetDeviceCaps(&caps);
	if (caps.PixelShaderVersion < D3DPS_VERSION(3, 0))
		Fail("the GPU lacks shader model 3", 0);
}

static bool EnsureResources(IDirect3DDevice9* dev, UINT w, UINT h, UINT K, D3DFORMAT sceneFmt)
{
	if (g_failed)
		return false;
	HRESULT hr = S_OK;
	if (!g_vsFull)
	{
		if (FAILED(hr = D.CreateVertexShader(dev, kMbFullscreenVs, &g_vsFull)) || FAILED(hr = dev->CreatePixelShader(kMbPrepPs, &g_psPrep)) ||
			FAILED(hr = dev->CreatePixelShader(kMbTileMaxPs, &g_psTileMax)) || FAILED(hr = dev->CreatePixelShader(kMbNeighborMaxPs, &g_psNeighborMax)) ||
			FAILED(hr = dev->CreatePixelShader(kMbReconstructPs, &g_psReconstruct)) || !(g_decl = core::FullscreenDecl(dev)))
		{
			Fail("could not create its shaders", hr);
			return false;
		}
	}
	// Only the tile targets depend on K: a new K (the max blur changed) leaves the full-size ones.
	const bool fullOk = g_prep.tex && g_w == w && g_h == h && g_copyFmt == sceneFmt;
	if (fullOk && g_tile.tex && g_tileK == K)
		return true;
	if (!g_retry.Due())
		return false; // the last attempt failed: no blur until its pause is over
	if (fullOk)
		ReleaseTiles();
	else
		ReleaseResources();
	// A failure here may be a passing shortage of video memory (core::CreateRetry): release and try
	// again later.
	const UINT tx = (w + K - 1) / K, ty = (h + K - 1) / K;
	const char* what = nullptr;
	if (!fullOk && (FAILED(hr = g_prep.Create(dev, w, h, D3DFMT_A16B16G16R16F)) || FAILED(hr = g_copy.Create(dev, w, h, sceneFmt))))
		what = "could not create its render targets";
	else if (!fullOk && FAILED(hr = g_state.Create(dev, kPassState)))
		what = "could not create a state block";
	else if (FAILED(hr = g_tileRows.Create(dev, tx, h, D3DFMT_A16B16G16R16F)) || FAILED(hr = g_tile.Create(dev, tx, ty, D3DFMT_A16B16G16R16F)) ||
		FAILED(hr = g_nmax.Create(dev, tx, ty, D3DFMT_A16B16G16R16F)))
		what = "could not create its render targets";
	if (what)
	{
		ReleaseResources();
		g_retry.Failed(what, hr);
		return false;
	}
	g_retry.Succeeded();
	g_w = w;
	g_h = h;
	g_tileK = K;
	g_tilesX = tx;
	g_tilesY = ty;
	g_copyFmt = sceneFmt;
	LogInfo("Motion blur: targets created for %ux%u (tiles of %u px, %ux%u).", w, h, K, tx, ty);
	return true;
}

// ---- The passes --------------------------------------------------------------------------------

static bool SameMatrix(const core::Mat4& a, const core::Mat4& b) { return memcmp(&a, &b, sizeof(a)) == 0; }

static void Apply(IDirect3DDevice9* dev)
{
	g_applied = true;
	const core::SceneState& S = core::Scene();
	if (!Mb_Active() || g_failed || !g_canRead || !S.camera.ok || !S.rasterCamera.ok || !S.sceneColour || !S.zw)
		return;
	// The camera's motion: known if the last frame had a camera too (not loading, not a cut).
	float reproj[4][4];
	const bool camValid = S.prevCamera.ok && g_lastCamKnown && g_lastCamFrame + 1 == S.frame && !core::Scene_CameraCut() &&
		core::ReprojectionMatrix(S.camera, S.prevCamera, reproj);
	D3DSURFACE_DESC sd = {};
	if (FAILED(S.sceneColour->GetDesc(&sd)))
		return;
	const UINT W = sd.Width, H = sd.Height;
	const core::Camera& rc = S.rasterCamera;
	const float jx = S.taa.jittered ? S.taa.jitterNdc[0] : 0.0f, jy = S.taa.jittered ? S.taa.jitterNdc[1] : 0.0f;
	// Tiles as big as the longest half-streak (the gather reaches from -v to +v).
	const UINT K = (UINT)ClampI((int)floorf(g_set.maxBlur * 0.5f * (float)H / 1080.0f + 0.5f), 4, 64);
	float nearStart, nearEnd;
	NearFade(nearStart, nearEnd);
	// Still: the same matrices, or so little motion that no pixel would change (still.h).
	const CameraMotion motion = camValid && !SameMatrix(S.camera.viewProj, S.prevCamera.viewProj)
		? LongestHalfStreak(rc, reproj, W, H, jx, jy, g_set.strength, g_set.shutter, nearStart, nearEnd)
		: CameraMotion();
	const bool still = camValid && motion.longest < kStillHalfStreak;
	// A snap (snap.h): a jump too small for the shared cut but no motion to blur. This frame isn't
	// blurred; the next one reprojects against it and blurs as usual.
	bool snap = false;
	const float streak = ComparedMotion(motion, g_lastMotion), prevStreak = ComparedMotion(g_lastMotion, motion);
	if (camValid && !still)
	{
		double d2 = 0;
		for (int k = 0; k < 3; k++)
			d2 += (S.camera.eye[k] - S.prevCamera.eye[k]) * (S.camera.eye[k] - S.prevCamera.eye[k]);
		snap = IsSnap(streak, prevStreak, g_lastMotionKnown && g_lastMotionFrame + 1 == S.frame, (float)K, sqrt(d2), g_frameSeconds);
	}
	if (camValid)
	{
		// This frame's motion, snap or not, is what the next one is compared with.
		g_lastMotion = motion;
		g_lastMotionFrame = S.frame;
		g_lastMotionKnown = true;
	}
	if (snap)
	{
		g_lastState = 0;
		static bool logged = false;
		if (!logged)
		{
			logged = true;
			LogInfo("Motion blur: a camera snap (half-streak %.0f px, last frame %.0f px): that frame isn't blurred (logged once).", (double)streak,
				(double)prevStreak);
		}
		return;
	}
	if (!camValid || still || g_set.strength <= 0.0f)
	{
		g_lastState = 0;
		if (!g_set.debugView || !camValid)
			return; // nothing would blur
	}
	if (!EnsureResources(dev, W, H, K, sd.Format))
		return;
	IDirect3DTexture9* zwTex = nullptr;
	if (FAILED(S.zw->GetContainer(core::kIID_Texture9, (void**)&zwTex)) || !zwTex)
		return;

	g_state.Save(dev);
	core::GpuTimer_Begin(dev, core::GT_MB);
	g_state.BeginPasses(dev, g_decl, g_vsFull);
	for (DWORD s = 0; s < 3; s++)
		core::SetSamplerClamp(dev, s, D3DTEXF_POINT);

	// The near fade's ramp (the shader's NearFade): an end at the start is a hard step there.
	const float nearScale = nearEnd > nearStart ? 1.0f / (nearEnd - nearStart) : 1e4f;
	const float c[11][4] = {
		{ (float)W, (float)H, 1.0f / W, 1.0f / H },
		{ rc.f.A, rc.f.B, rc.f.P00, rc.f.P11 },
		{ rc.f.P02, rc.f.P12, jx, jy },
		{ reproj[0][0], reproj[0][1], reproj[0][2], reproj[0][3] },
		{ reproj[1][0], reproj[1][1], reproj[1][2], reproj[1][3] },
		{ reproj[2][0], reproj[2][1], reproj[2][2], reproj[2][3] },
		{ reproj[3][0], reproj[3][1], reproj[3][2], reproj[3][3] },
		{ g_set.strength, g_set.shutter, 0.0f, (float)K },
		{ (float)g_set.samples, kSoftDepth, (float)g_set.debugView, 0.0f },
		{ (float)g_tilesX, (float)g_tilesY, 1.0f / g_tilesX, 1.0f / g_tilesY },
		{ nearStart, nearScale, 0.0f, 0.0f },
	};
	dev->SetPixelShaderConstantF(0, &c[0][0], 11);

	// Every pixel's velocity.
	core::SetTarget(dev, g_prep.surf, W, H);
	D.SetTexture(dev, 0, zwTex);
	dev->SetPixelShader(g_psPrep);
	core::DrawFullscreen(dev);

	// Tiles: the tile max across each tile's rows, then down them (shaders/motionblur.hlsl).
	const float across[4] = { 1.0f, 0.0f, 1.0f / W, 1.0f / H }, down[4] = { 0.0f, 1.0f, 1.0f / g_tilesX, 1.0f / H };
	core::SetTarget(dev, g_tileRows.surf, g_tilesX, H);
	D.SetTexture(dev, 0, g_prep.tex);
	dev->SetPixelShaderConstantF(11, across, 1);
	dev->SetPixelShader(g_psTileMax);
	core::DrawFullscreen(dev);
	core::SetTarget(dev, g_tile.surf, g_tilesX, g_tilesY);
	D.SetTexture(dev, 0, g_tileRows.tex);
	dev->SetPixelShaderConstantF(11, down, 1);
	core::DrawFullscreen(dev);
	core::SetTarget(dev, g_nmax.surf, g_tilesX, g_tilesY);
	D.SetTexture(dev, 0, g_tile.tex);
	dev->SetPixelShader(g_psNeighborMax);
	core::DrawFullscreen(dev);

	// The blur, into the scene colour (colour channels only, like TAA's output).
	D.SetTexture(dev, 0, nullptr);
	HRESULT hr = D.StretchRect(dev, S.sceneColour, nullptr, g_copy.surf, nullptr, D3DTEXF_POINT);
	if (FAILED(hr))
	{
		// No copy of this frame's scene: blurring a stale one over it would smear the last frame in.
		static bool warned = false;
		if (!warned)
		{
			warned = true;
			LogWarn("Motion blur: could not copy the scene colour (0x%08lX); frames where that fails are left unblurred.", hr);
		}
		core::GpuTimer_End(core::GT_MB);
		g_state.Restore(dev);
		zwTex->Release();
		return;
	}
	// The game has the scene colour bound on some sampler (that's what triggers this); it's the
	// target now, so unbind it everywhere. (The state block binds it again afterwards.)
	for (int i = 0; i < 21; i++)
		if (g_bound[i] == static_cast<IDirect3DBaseTexture9*>(S.sceneColourTexture))
			D.SetTexture(dev, i < 16 ? (DWORD)i : D3DDMAPSAMPLER + (DWORD)(i - 16), nullptr);
	core::SetTarget(dev, S.sceneColour, W, H);
	D.SetTexture(dev, 0, g_copy.tex);
	D.SetTexture(dev, 1, g_prep.tex);
	D.SetTexture(dev, 2, g_nmax.tex);
	dev->SetRenderState(D3DRS_COLORWRITEENABLE, D3DCOLORWRITEENABLE_RED | D3DCOLORWRITEENABLE_GREEN | D3DCOLORWRITEENABLE_BLUE);
	dev->SetPixelShader(g_psReconstruct);
	core::DrawFullscreen(dev);
	for (DWORD s = 0; s < 3; s++)
		D.SetTexture(dev, s, nullptr);

	core::GpuTimer_End(core::GT_MB);
	g_state.Restore(dev);
	zwTex->Release();
	if (!still && g_set.strength > 0.0f)
		g_lastState = 1;
	static bool first = true;
	if (first)
	{
		first = false;
		LogInfo("Motion blur: first frame blurred.");
	}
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

void Mb_OnSetTexture(DWORD stage, IDirect3DBaseTexture9* tex)
{
	int slot = SamplerSlot(stage);
	if (slot < 0)
		return;
	g_bound[slot] = tex;
	const core::SceneState& S = core::Scene();
	if (S.passSeen && tex && tex == static_cast<IDirect3DBaseTexture9*>(S.sceneColourTexture))
		g_sceneRead |= 1u << slot;
	else
		g_sceneRead &= ~(1u << slot);
}

// The first read of the scene colour after the main pass (the same trigger as TAA's resolve, which
// runs just before this in the same call): a draw into another target with the scene colour bound
// since the main pass began.
void Mb_BeforeDraw(IDirect3DDevice9* dev)
{
	if (!g_enabled || g_applied)
		return;
	const core::SceneState& S = core::Scene();
	if (!S.passSeen || !S.sceneColourTexture || S.rt0 == S.sceneColour)
		return;
	for (int i = 0; i < 21; i++)
		if ((g_sceneRead & (1u << i)) && g_bound[i] == static_cast<IDirect3DBaseTexture9*>(S.sceneColourTexture))
		{
			Apply(dev);
			return;
		}
}

void Mb_BeforeCopyFrom(IDirect3DDevice9* dev, IDirect3DSurface9* src)
{
	if (!g_enabled || g_applied)
		return;
	const core::SceneState& S = core::Scene();
	if (S.passSeen && src && src == S.sceneColour)
		Apply(dev);
}

void Mb_OnPresent(IDirect3DDevice9*)
{
	if (!g_enabled)
		return;
	const core::SceneState& S = core::Scene();
	if (S.camera.ok)
	{
		g_lastCamFrame = S.frame; // Scene_EndFrame (after this) moves it to prevCamera
		g_lastCamKnown = true;
	}
	LARGE_INTEGER now, freq;
	QueryPerformanceCounter(&now);
	QueryPerformanceFrequency(&freq);
	g_frameSeconds = g_lastPresent.QuadPart && freq.QuadPart ? (double)(now.QuadPart - g_lastPresent.QuadPart) / (double)freq.QuadPart : 0.0;
	g_lastPresent = now;
	g_applied = false;
	g_sceneRead = 0;

	g_onHorse = core::Riding_OnHorse();
	const float step = g_frameSeconds > 0 ? (float)(g_frameSeconds / kHorseBlendSeconds) : 1.0f;
	g_horseBlend = Clamp(g_horseBlend + (g_onHorse ? step : -step), 0.0f, 1.0f);
}

void Mb_OnLostDevice()
{
	ReleaseResources();
	g_retry.Reset(); // the Reset frees video memory: try again at once
	g_applied = false;
	memset(g_bound, 0, sizeof(g_bound));
	g_sceneRead = 0;
	g_lastCamKnown = false;
	g_lastMotionKnown = false;
	g_lastPresent.QuadPart = 0; // a Reset takes a while: no frame time to go by
	g_frameSeconds = 0;
}

void Mb_OnDeviceDestroyed()
{
	// (g_failed stays, for the game may go on with this device: Mb_OnDeviceCreated.)
	ReleaseResources();
	g_retry.Reset();
	// Made again on the new device.
	core::ReleaseObject(g_vsFull);
	core::ReleaseObject(g_psPrep);
	core::ReleaseObject(g_psTileMax);
	core::ReleaseObject(g_psNeighborMax);
	core::ReleaseObject(g_psReconstruct);
	g_decl = nullptr; // not ours (core::FullscreenDecl)
}

const char* Mb_Status()
{
	if (!g_enabled)
		return "disabled in the ini";
	if (!g_canRead)
		return "unavailable: pure device (the camera can't be read)";
	if (g_failed)
		return "unavailable (see AC2ShadowOverhaul.log)";
	if (!g_set.on)
		return "off";
	if (g_retry.Waiting())
		return "waiting: could not create its textures, trying again (see AC2ShadowOverhaul.log)";
	if (g_lastState < 0)
		return "waiting for a 3D scene";
	if (!core::Riding_Available())
		return g_lastState ? "working (camera moving)" : "working (camera still: nothing to blur)";
	if (g_onHorse)
		return g_lastState ? "working (camera moving, on horseback)" : "working (camera still, on horseback)";
	return g_lastState ? "working (camera moving, on foot)" : "working (camera still, on foot)";
}

} // namespace mb
