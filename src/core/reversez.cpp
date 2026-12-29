// See reversez.h.
#include "core/reversez.h"
#include "core/scene.h"
#include "core/fxpass.h"
#include "common.h"
#include "taa/vsjitter.h"
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <unordered_map>

namespace core
{

static bool g_configured = false; // [DepthBuffer] Enabled: the vertex shaders are rewritten for it
static bool g_on = false;         // the menu's switch
static const char* g_blocked = "no device yet"; // why it can't run (null: it can)
static D3DFORMAT g_format = D3DFMT_UNKNOWN; // the best the device has

static IDirect3DSurface9* g_backBuffer = nullptr; // not referenced
static IDirect3DSurface9* g_autoDepth = nullptr;  // not referenced

static IDirect3DSurface9* g_ours = nullptr;   // our depth buffer
static UINT g_oursW = 0, g_oursH = 0;
static D3DFORMAT g_oursFormat = D3DFMT_UNKNOWN; // g_format, or D24S8 when that couldn't be made
static CreateRetry g_retry("Reversed depth buffer"); // it couldn't be made: later
static IDirect3DSurface9* g_target = nullptr; // the game's depth surface ours stands in for, this frame (not referenced)
static IDirect3DSurface9* g_gameDs = nullptr; // what the game has bound (not referenced)
static IDirect3DSurface9* g_seen = nullptr;   // bound at this frame's main pass
static bool g_bound = false;                  // ours is bound in its place
static float g_oneMinusA = 0, g_minusB = 0;   // the projection's terms for this frame
static bool g_logged = false;
static void ForgetProbe();
static void ProbeFrame(IDirect3DDevice9* dev, bool running);

// ---- Settings ----------------------------------------------------------------------------------

bool ReverseZ_Init()
{
	g_configured = IniInt("DepthBuffer", "Enabled", 1) != 0;
	g_on = g_configured && IniInt("DepthBuffer", "StartEnabled", 0) != 0;
	LogInfo("Reversed depth buffer: %s.", !g_configured ? "off (Enabled=0)" : g_on ? "on" : "off at start");
	return g_configured;
}

bool ReverseZ_Configured() { return g_configured; }
bool ReverseZ_On() { return g_on; }
void ReverseZ_SetOn(bool on) { g_on = on && g_configured; }

const char* ReverseZ_Status()
{
	if (!g_configured)
		return "n/a (Enabled=0)";
	if (!g_on)
		return "OFF (game's)";
	if (g_blocked)
		return "n/a (see the log)";
	if (g_retry.Waiting())
		return "ON (no memory, retrying)";
	return !g_target ? "ON (waiting for a scene)" : g_oursFormat == D3DFMT_D24FS8 ? "ON (reversed, float)" : "ON (reversed, 24-bit)";
}

// It can't go on (for this session): the game's own depth buffer from the next frame.
static void Block(const char* why)
{
	if (g_blocked)
		return;
	g_blocked = why;
	LogWarn("Reversed depth buffer: switched off, %s.", why);
}

// ---- Device ------------------------------------------------------------------------------------

void ReverseZ_OnDeviceCreated(IDirect3D9* d3d, UINT adapter, IDirect3DDevice9* dev, const D3DPRESENT_PARAMETERS* pp, const char* blocked)
{
	if (!g_configured)
		return;
	g_blocked = blocked;
	g_logged = false;
	g_retry.Reset();
	if (blocked)
	{
		LogInfo("Reversed depth buffer: not available, %s.", blocked);
		return;
	}
	D3DDEVICE_CREATION_PARAMETERS cp = {};
	D3DDEVTYPE type = SUCCEEDED(dev->GetCreationParameters(&cp)) && cp.DeviceType ? cp.DeviceType : D3DDEVTYPE_HAL;
	D3DDISPLAYMODE mode = {};
	d3d->GetAdapterDisplayMode(adapter, &mode);
	D3DFORMAT adapterFmt = pp && !pp->Windowed && pp->BackBufferFormat != D3DFMT_UNKNOWN ? pp->BackBufferFormat : mode.Format;
	if (adapterFmt == D3DFMT_UNKNOWN)
		adapterFmt = D3DFMT_X8R8G8B8;
	// The scene is drawn with an FP16 target, its z/w with an R32F one, and the game draws into the
	// back buffer with the scene's depth bound.
	bool ok = SUCCEEDED(d3d->CheckDeviceFormat(adapter, type, adapterFmt, D3DUSAGE_DEPTHSTENCIL, D3DRTYPE_SURFACE, D3DFMT_D24FS8));
	const D3DFORMAT back = pp && pp->BackBufferFormat != D3DFMT_UNKNOWN ? pp->BackBufferFormat : adapterFmt;
	for (D3DFORMAT rt : { D3DFMT_A16B16G16R16F, D3DFMT_R32F, back })
		ok = ok && SUCCEEDED(d3d->CheckDepthStencilMatch(adapter, type, adapterFmt, rt, D3DFMT_D24FS8));
	g_format = ok ? D3DFMT_D24FS8 : D3DFMT_D24S8;
	LogInfo("Reversed depth buffer: %s. (D32F_LOCKABLE: %s.)",
		ok ? "D24FS8 (floating point) available" : "the GPU has no D24FS8 (floating point); using D24S8, which gains less",
		SUCCEEDED(d3d->CheckDeviceFormat(adapter, type, adapterFmt, D3DUSAGE_DEPTHSTENCIL, D3DRTYPE_SURFACE, D3DFMT_D32F_LOCKABLE)) ? "yes" : "no");
}

static void Forget()
{
	ForgetProbe();
	ReleaseObject(g_ours);
	g_oursW = g_oursH = 0;
	g_target = g_seen = nullptr;
	g_bound = false;
}

// ---- c254 --------------------------------------------------------------------------------------

enum VsKind
{
	VSK_DEPTH = 1, // reads c254 as ours (the rewrite is in)
	VSK_WORLD = 2, // goes through the game's matrices
	VSK_READS = 4, // reads a c254 of the game's
};
struct VsMap
{
	CRITICAL_SECTION cs;
	std::unordered_map<void*, int> kind;
	VsMap() { InitializeCriticalSection(&cs); }
};
static VsMap& Shaders()
{
	static VsMap m; // never deleted, as the game's loading threads create shaders until the end
	return m;
}
static IDirect3DVertexShader9* g_vs = nullptr;
static int g_vsKind = -1;          // of g_vs; -1: not looked up yet
static volatile LONG g_vsGen = 0;  // a shader was created (perhaps at the address of an old one)
static LONG g_vsKindGen = 0;

static float g_c254[4];
static bool g_c254Known = false;
static float g_gameC254[4];        // the game's value, for the shaders of its own that read it
static bool g_gameWrote = false, g_gameValueRead = true;

void ReverseZ_OnCreateVertexShader(IDirect3DVertexShader9* vs, const DWORD* gameCode, bool hasDepthPart, bool world)
{
	if (!g_configured || !vs || !gameCode)
		return;
	const int kind = (hasDepthPart ? VSK_DEPTH : 0) | (world ? VSK_WORLD : 0) |
		(!hasDepthPart && taa::VsJitter_ReadsJitterReg(gameCode, taa::kDepthReg) ? VSK_READS : 0);
	VsMap& m = Shaders();
	EnterCriticalSection(&m.cs);
	m.kind[vs] = kind;
	LeaveCriticalSection(&m.cs);
	InterlockedIncrement(&g_vsGen);
}

void ReverseZ_AfterSetVertexShader(IDirect3DVertexShader9* vs)
{
	g_vs = vs;
	g_vsKind = -1;
}

void ReverseZ_AfterVertexConstants(UINT start, UINT count)
{
	if (start > (UINT)taa::kDepthReg || start + count <= (UINT)taa::kDepthReg)
		return;
	g_c254Known = false;
	g_gameWrote = true;
	g_gameValueRead = false;
}

static int CurrentKind()
{
	if (g_vsKind < 0 || g_vsKindGen != g_vsGen)
	{
		g_vsKindGen = g_vsGen;
		g_vsKind = 0;
		if (g_vs)
		{
			VsMap& m = Shaders();
			EnterCriticalSection(&m.cs);
			auto it = m.kind.find(g_vs);
			if (it != m.kind.end())
				g_vsKind = it->second;
			LeaveCriticalSection(&m.cs);
		}
	}
	return g_vsKind;
}

static void SetC254(IDirect3DDevice9* dev, float x, float y, float z)
{
	const float v[4] = { x, y, z, 0 };
	if (g_c254Known && memcmp(v, g_c254, sizeof(v)) == 0)
		return;
	if (g_gameWrote && !g_gameValueRead)
	{
		// The game's value is still in the register: kept, in case a shader of its own reads it.
		dev->GetVertexShaderConstantF(taa::kDepthReg, g_gameC254, 1);
		g_gameValueRead = true;
	}
	memcpy(g_c254, v, sizeof(v));
	g_c254Known = true;
	Orig().SetVertexShaderConstantF(dev, taa::kDepthReg, v, 1);
}

// ---- Binding -----------------------------------------------------------------------------------

void ReverseZ_OnDeviceReady(IDirect3DSurface9* backBuffer, IDirect3DSurface9* autoDepth)
{
	Forget();
	g_backBuffer = backBuffer;
	g_autoDepth = g_gameDs = autoDepth;
	g_vs = nullptr;
	g_vsKind = -1;
	g_c254Known = false;
	g_gameWrote = false;
	g_gameValueRead = true;
}

void ReverseZ_OnLostDevice()
{
	Forget();
	g_retry.Reset(); // the Reset frees video memory: try again at once
}

void ReverseZ_OnDeviceDestroyed()
{
	// The game may go on with this device (if it can't make the new one). Ours left bound would be read
	// back by the game as its own, so the device gets its automatic depth buffer, as after a Reset, until
	// the game binds one. Not the game's that ours stands in for: the device doesn't hold that one, and
	// the game may have released it.
	IDirect3DDevice9* dev = nullptr;
	if (g_bound && g_ours && SUCCEEDED(g_ours->GetDevice(&dev)) && dev)
	{
		Orig().SetDepthStencilSurface(dev, g_autoDepth);
		g_gameDs = g_autoDepth;
		dev->Release();
	}
	Forget();
}

IDirect3DSurface9* ReverseZ_DepthFor(IDirect3DSurface9* s)
{
	if (s && s == g_ours && g_target)
		s = g_target; // got past ReverseZ_HideOurs
	g_gameDs = s;
	g_bound = false;
	if (!s || s != g_target || !g_ours)
		return s;
	// The address is all that identifies it: it must still be a surface of that size.
	D3DSURFACE_DESC d;
	if (FAILED(s->GetDesc(&d)) || d.Width != g_oursW || d.Height != g_oursH || d.MultiSampleType != D3DMULTISAMPLE_NONE)
	{
		g_target = nullptr;
		return s;
	}
	g_bound = true;
	return g_ours;
}

void ReverseZ_HideOurs(IDirect3DSurface9** s)
{
	if (!g_bound || !g_gameDs || *s != g_ours)
		return;
	g_gameDs->AddRef();
	(*s)->Release();
	*s = g_gameDs;
}

void ReverseZ_AfterSetRenderTarget(DWORD index)
{
	if (index == 1 && g_configured && !g_seen && Scene().inOpaquePass)
		g_seen = g_gameDs;
}

static int g_clears = 0; // of our buffer's depth, this frame

float ReverseZ_ClearDepth(DWORD flags, float z)
{
	if (!g_bound || !(flags & D3DCLEAR_ZBUFFER))
		return z;
	g_clears++;
	return 1.0f - z;
}

// What next frame's main scene is drawn into. Decided between frames: the game clears its depth
// buffer before it draws the scene, so nothing in it is carried over.
void ReverseZ_BeforePresent(IDirect3DDevice9* dev)
{
	if (!g_configured)
		return;
	IDirect3DSurface9* seen = g_seen;
	g_seen = nullptr;
	const SceneState& S = Scene();
	const Camera& cam = S.camera.ok ? S.camera : S.prevCamera;
	IDirect3DSurface9* target = nullptr;
	D3DSURFACE_DESC d;
	if (g_on && !g_blocked && seen && seen != g_autoDepth && cam.ok && SUCCEEDED(seen->GetDesc(&d)) && d.MultiSampleType == D3DMULTISAMPLE_NONE)
	{
		if (g_ours && (g_oursW != d.Width || g_oursH != d.Height))
			ReleaseObject(g_ours);
		if (!g_ours && g_retry.Due())
		{
			g_oursFormat = g_format;
			HRESULT hr = dev->CreateDepthStencilSurface(d.Width, d.Height, g_oursFormat, D3DMULTISAMPLE_NONE, 0, FALSE, &g_ours, nullptr);
			if (FAILED(hr) && g_oursFormat == D3DFMT_D24FS8)
			{
				// For this surface only: the next one (after a Reset or a new size) tries D24FS8 again.
				const HRESULT first = hr;
				g_oursFormat = D3DFMT_D24S8;
				hr = dev->CreateDepthStencilSurface(d.Width, d.Height, g_oursFormat, D3DMULTISAMPLE_NONE, 0, FALSE, &g_ours, nullptr);
				if (SUCCEEDED(hr))
					LogWarn("Reversed depth buffer: could not make a %ux%u D24FS8 surface (0x%08lX); using D24S8.", d.Width, d.Height, first);
			}
			if (FAILED(hr) || !g_ours)
			{
				g_ours = nullptr; // the game's own depth buffer until a later attempt works
				g_retry.Failed("could not create its depth surface", FAILED(hr) ? hr : E_FAIL);
			}
			else
				g_retry.Succeeded();
			g_oursW = d.Width;
			g_oursH = d.Height;
		}
		if (g_ours)
		{
			target = seen;
			// Worked out from float matrices, 1 - A (about -5.6e-5) comes out up to 2% different from frame
			// to frame, and with it the far plane: kept while it is the same projection, and with the far
			// plane 3% further out, so nothing at the horizon is clipped that the game shows.
			const double oneMinusA = (1.0 - cam.A) * 0.97, minusB = -cam.B;
			if (fabs(oneMinusA - g_oneMinusA) > 0.05 * fabs(oneMinusA) || fabs(minusB - g_minusB) > 0.05 * minusB)
			{
				g_oneMinusA = (float)oneMinusA;
				g_minusB = (float)minusB;
			}
			if (!g_logged)
			{
				g_logged = true;
				LogInfo("Reversed depth buffer: the main scene is drawn into a %ux%u %s buffer (near %.3f m, far %.0f m).", d.Width, d.Height,
					g_oursFormat == D3DFMT_D24FS8 ? "D24FS8" : "D24S8", cam.nearZ, cam.farZ);
			}
		}
	}
	// Off, or another surface: the game's own goes back if ours is still bound.
	if (g_bound && target != g_target)
	{
		Orig().SetDepthStencilSurface(dev, g_gameDs);
		g_bound = false;
	}
	g_target = target;
	ProbeFrame(dev, target != nullptr);
	g_clears = 0;
	// Should the hooks be taken away (framedump.cpp, the watchdog), 0 leaves the game's depth alone.
	if (g_c254Known)
		SetC254(dev, 0, 0, 0);
}

// The states changed for the draw, and what the game had.
static struct
{
	bool func, bias, slope, viewport;
	DWORD funcWas, biasWas, slopeWas;
	D3DVIEWPORT9 viewportWas;
} g_restore;

// ---- Self-check --------------------------------------------------------------------------------

// Shortly after it starts (and the next times it is switched on), one frame's sample draws go to the
// log with what the device really had for them, read back, and how many pixels passed the depth test.
enum { PROBE_OPAQUE, PROBE_SKY, PROBE_LATER, PROBE_KINDS };
static const char* const kProbeNames[PROBE_KINDS] = { "scene", "sky", "after the sky" };
static const int kProbeMax[PROBE_KINDS] = { 6, 4, 4 }, kProbeEvery[PROBE_KINDS] = { 25, 1, 10 };
static const int kProbes = 14;
static struct Probe
{
	IDirect3DQuery9* q;
	char text[400];
} g_probes[kProbes];
static int g_probeCount = 0, g_probeSeen[PROBE_KINDS], g_probeTaken[PROBE_KINDS];
static int g_probeWait = 0, g_probeRounds = 3; // frames until the next check; checks left
static bool g_probing = false, g_probeWasRunning = false;
static IDirect3DQuery9* g_probeOpen = nullptr;

static void ForgetProbe()
{
	for (Probe& p : g_probes)
		ReleaseObject(p.q);
	g_probeCount = 0;
	g_probeWait = 0;
	g_probing = g_probeWasRunning = false;
	g_probeOpen = nullptr;
}

// Between frames.
static void ProbeFrame(IDirect3DDevice9* dev, bool running)
{
	if (!LogEnabled())
		return; // it only writes to the log, and waits for the GPU to do it
	if (g_probing)
	{
		g_probing = false;
		LogInfo("Reversed depth self-check: %d depth clear(s) of our buffer, %d scene / %d sky / %d later draws.", g_clears, g_probeSeen[PROBE_OPAQUE],
			g_probeSeen[PROBE_SKY], g_probeSeen[PROBE_LATER]);
		for (int i = 0; i < g_probeCount; i++)
		{
			Probe& p = g_probes[i];
			DWORD pixels = 0;
			HRESULT hr = p.q ? S_FALSE : E_FAIL;
			const DWORD start = GetTickCount();
			while (hr == S_FALSE && GetTickCount() - start < 200)
				hr = p.q->GetData(&pixels, sizeof(pixels), D3DGETDATA_FLUSH);
			char count[32];
			snprintf(count, sizeof(count), hr == S_OK ? "%lu pixels" : "pixels unknown", pixels);
			LogInfo("  %s: %s", p.text, count);
			ReleaseObject(p.q);
		}
		g_probeCount = 0;
	}
	if (running && !g_probeWasRunning && g_probeRounds > 0)
	{
		g_probeRounds--;
		g_probeWait = 10;
	}
	g_probeWasRunning = running;
	if (!running)
		g_probeWait = 0;
	else if (g_probeWait > 0)
	{
		// Loading screens and menus don't count: only frames with a 3D scene.
		if (Scene().camera.ok && --g_probeWait == 0)
		{
			g_probing = true;
			memset(g_probeSeen, 0, sizeof(g_probeSeen));
			memset(g_probeTaken, 0, sizeof(g_probeTaken));
		}
	}
}

// After everything for the draw is set.
static void ProbeBegin(IDirect3DDevice9* dev, bool sky)
{
	const SceneState& S = Scene();
	if (S.rt0 != S.sceneColour || !S.sceneColour)
		return;
	const int k = sky ? PROBE_SKY : S.inOpaquePass ? PROBE_OPAQUE : PROBE_LATER;
	if (g_probeSeen[k]++ % kProbeEvery[k] != 0 || g_probeTaken[k] >= kProbeMax[k] || g_probeCount >= kProbes)
		return;
	g_probeTaken[k]++;
	Probe& p = g_probes[g_probeCount++];
	DWORD test = 0, write = 0, func = 0;
	dev->GetRenderState(D3DRS_ZENABLE, &test);
	dev->GetRenderState(D3DRS_ZWRITEENABLE, &write);
	dev->GetRenderState(D3DRS_ZFUNC, &func);
	float bias = 0, c[4] = {}, m[2][4] = {};
	DWORD biasBits = 0;
	dev->GetRenderState(D3DRS_DEPTHBIAS, &biasBits);
	memcpy(&bias, &biasBits, 4);
	dev->GetVertexShaderConstantF(taa::kDepthReg, c, 1);
	dev->GetVertexShaderConstantF(2, m[0], 2);
	D3DVIEWPORT9 vp = {};
	dev->GetViewport(&vp);
	IDirect3DSurface9* ds = nullptr;
	if (FAILED(Orig().GetDepthStencilSurface(dev, &ds)))
		ds = nullptr;
	snprintf(p.text, sizeof(p.text),
		"%s draw %d: %s, test %lu write %lu func %lu (game's %lu), c254 (%.7g, %.7g, %.7g), viewport %.7g..%.7g (game's %.7g..%.7g), bias %g (game's %g), "
		"c2 (%g %g %g %g) c3 (%g %g %g %g)",
		kProbeNames[k], g_probeSeen[k] - 1, ds == g_ours ? "our buffer" : "ANOTHER BUFFER", test, write, func, g_restore.func ? g_restore.funcWas : func, c[0], c[1],
		c[2], vp.MinZ, vp.MaxZ, g_restore.viewport ? g_restore.viewportWas.MinZ : vp.MinZ, g_restore.viewport ? g_restore.viewportWas.MaxZ : vp.MaxZ, bias, g_restore.bias ? *(const float*)&g_restore.biasWas : bias, m[0][0], m[0][1], m[0][2],
		m[0][3], m[1][0], m[1][1], m[1][2], m[1][3]);
	if (ds)
		ds->Release();
	p.q = nullptr;
	if (SUCCEEDED(dev->CreateQuery(D3DQUERYTYPE_OCCLUSION, &p.q)) && p.q)
	{
		p.q->Issue(D3DISSUE_BEGIN);
		g_probeOpen = p.q;
	}
}

// ---- Draws -------------------------------------------------------------------------------------

static DWORD Turned(DWORD func)
{
	switch (func)
	{
	case D3DCMP_LESS: return D3DCMP_GREATER;
	case D3DCMP_LESSEQUAL: return D3DCMP_GREATEREQUAL;
	case D3DCMP_GREATER: return D3DCMP_LESS;
	case D3DCMP_GREATEREQUAL: return D3DCMP_LESSEQUAL;
	}
	return func;
}

void ReverseZ_BeforeDraw(IDirect3DDevice9* dev)
{
	if (!g_configured)
		return;
	const int kind = CurrentKind();
	if (!g_bound)
	{
		if (kind & VSK_DEPTH)
			SetC254(dev, 0, 0, 0);
		else if ((kind & VSK_READS) && g_gameWrote && g_gameValueRead && g_c254Known)
		{
			Orig().SetVertexShaderConstantF(dev, taa::kDepthReg, g_gameC254, 1);
			g_c254Known = false;
		}
		return;
	}

	DWORD test = 0, func = D3DCMP_LESSEQUAL, biasBits = 0, slopeBits = 0;
	dev->GetRenderState(D3DRS_ZENABLE, &test);
	dev->GetRenderState(D3DRS_ZFUNC, &func);
	if (!(kind & VSK_DEPTH) && test && func != D3DCMP_ALWAYS && func != D3DCMP_NEVER)
		Block("a draw into the main scene has a vertex shader that could not be rewritten");
	if (test && Turned(func) != func)
	{
		g_restore.func = true;
		g_restore.funcWas = func;
		dev->SetRenderState(D3DRS_ZFUNC, Turned(func));
	}
	// The constant bias goes into z' (z'/w moves by -bias, as z/w would by +bias): a float depth
	// buffer may scale the render state by the depth's exponent. The slope's part only turns round.
	float bias = 0;
	dev->GetRenderState(D3DRS_DEPTHBIAS, &biasBits);
	dev->GetRenderState(D3DRS_SLOPESCALEDEPTHBIAS, &slopeBits);
	memcpy(&bias, &biasBits, 4);
	if (bias != 0)
	{
		g_restore.bias = true;
		g_restore.biasWas = biasBits;
		dev->SetRenderState(D3DRS_DEPTHBIAS, 0);
	}
	if (slopeBits & 0x7FFFFFFF)
	{
		g_restore.slope = true;
		g_restore.slopeWas = slopeBits;
		dev->SetRenderState(D3DRS_SLOPESCALEDEPTHBIAS, slopeBits ^ 0x80000000u);
	}
	// The scene's viewport range (0..0.9999) serves as it is: 0 is far now. The sky's (1..1, behind
	// everything) must not become 0..0: Direct3D widens an empty range to 0.001, silently, which at 1..1
	// makes no difference but at 0 is everything beyond 100 m. So a flat range's depth comes from the
	// vertex shader, over an ordinary range.
	// The device's own viewport, not the tracked one: a state block the game applies can change it
	// without a SetViewport.
	D3DVIEWPORT9 vp;
	if (FAILED(dev->GetViewport(&vp)))
		vp = Scene().viewport;
	const bool flat = vp.MaxZ - vp.MinZ < 0.002f || IsSkyViewport(vp);
	if (flat || vp.MinZ > 0)
	{
		g_restore.viewport = true;
		g_restore.viewportWas = vp;
		D3DVIEWPORT9 v = vp;
		v.MinZ = flat ? 0.0f : 1.0f - vp.MaxZ;
		v.MaxZ = flat ? 1.0f : 1.0f - vp.MinZ;
		Orig().SetViewport(dev, &v);
	}
	if (!(kind & VSK_DEPTH))
		return;
	if (flat)
	{
		const float depth = 1.0f - vp.MaxZ - bias; // the sky: 0, the far end
		SetC254(dev, depth > 0 ? depth : 0.0f, -1.0f, 0);
		if (g_probing)
			ProbeBegin(dev, IsSkyViewport(vp));
		return;
	}
	// The scene through its projection: from w alone. Everything else (full-screen passes, the HUD's
	// flat projections on the back buffer): w - z, right for any projection.
	if ((kind & VSK_WORLD) && Scene().rt0 != g_backBuffer)
		SetC254(dev, g_oneMinusA - bias, -1.0f, g_minusB);
	else
		SetC254(dev, 1.0f - bias, -2.0f, 0);
	if (g_probing)
		ProbeBegin(dev, false);
}

void ReverseZ_AfterDraw(IDirect3DDevice9* dev)
{
	if (g_probeOpen)
	{
		g_probeOpen->Issue(D3DISSUE_END);
		g_probeOpen = nullptr;
	}
	if (g_restore.func)
		dev->SetRenderState(D3DRS_ZFUNC, g_restore.funcWas);
	if (g_restore.bias)
		dev->SetRenderState(D3DRS_DEPTHBIAS, g_restore.biasWas);
	if (g_restore.slope)
		dev->SetRenderState(D3DRS_SLOPESCALEDEPTHBIAS, g_restore.slopeWas);
	if (g_restore.viewport)
		Orig().SetViewport(dev, &g_restore.viewportWas);
	g_restore.func = g_restore.bias = g_restore.slope = g_restore.viewport = false;
}

} // namespace core
