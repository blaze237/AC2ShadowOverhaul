// End-to-end test of the camera motion blur through the real hooks of AC2ShadowOverhaul.asi, on the
// mock d3d9.dll (tests/mockd3d).
//
// Built as AssassinsCreedIIGame.exe; loads scripts\AC2ShadowOverhaul.asi like Ultimate ASI Loader
// and plays AC2's frame sequence (depth prepass, shadow atlas, main pass with the z/w target as
// render target 1, transparents, glow into the back buffer, post-processing reading the scene
// colour, HUD), with the camera moving a little every frame. Checks:
//   - frame 1 (no camera to compare with): no motion blur passes
//   - from frame 2: right before the post draw (after TAA's output when TAA is on), prep, tile max
//     (across, then down), neighbour max and the blur into the scene colour (colour channels only), the z/w target read
//   - the game's state at the post draw is its own again
//   - the prep pass gets the near fade (c10) from the shipped ini, then as changed in the F6 menu,
//     which saves it
//   - the scene colour left bound by the last frame's post-processing isn't a read: with it bound the
//     passes still come right before the post draw, which binds it again
//   - with [SSGI] Enabled=0, the SSGI menu still shows and steps the ini's values, not the defaults
//   - none while the camera stands still (or moves too little to blur a pixel), on a camera cut, on a
//     camera snap (a jump too small for a cut, src/mb/snap.h; the frame after it blurs again), on
//     the first frame after a Reset, or while the all-effects key (F5) has everything off
//
// Usage: AssassinsCreedIIGame.exe [taa | off | retry | pure]
//   (default) motion blur alone
//   taa       with TAA: the passes come after TAA's resolve and output
//   off       [MotionBlur] StartEnabled=0: nothing is drawn
//   retry     its render targets fail to create twice in a row (the mock runs out of video memory):
//             no blur while it waits, the pause grows (60, then 120 frames), then it works again;
//             a Reset ends a pause at once. (core::CreateRetry, the same for every effect.)
//   pure      every effect on, the device a pure device: none of them draws anything, binds a
//             target into the game's pass or jitters the scene (the camera can't be read)
#include "e2e_common.h"
#include <windows.h>
#include <d3d9.h>
#include <d3dcompiler.h>
#include <stdio.h>
#include <string.h>
#include <math.h>
#include <string>
#include <vector>
#include <stdlib.h>

static int g_failures = 0;
#define CHECK(cond, ...)                    \
	do                                      \
	{                                       \
		if (!(cond))                        \
		{                                   \
			printf("  FAIL: " __VA_ARGS__); \
			printf("\n");                   \
			g_failures++;                   \
		}                                   \
	} while (0)

typedef HRESULT(WINAPI* PFN_Compile)(const void*, SIZE_T, const char*, const D3D_SHADER_MACRO*, ID3DInclude*, const char*, const char*, UINT, UINT,
	ID3DBlob**, ID3DBlob**);

static std::vector<DWORD> Compile(const char* src, const char* entry, const char* profile)
{
	static PFN_Compile compile = (PFN_Compile)GetProcAddress(LoadLibraryA("d3dcompiler_47.dll"), "D3DCompile");
	ID3DBlob *code = nullptr, *err = nullptr;
	if (!compile || FAILED(compile(src, strlen(src), "e2e", nullptr, nullptr, entry, profile, 0, 0, &code, &err)))
	{
		printf("compile %s failed: %s\n", entry, err ? (const char*)err->GetBufferPointer() : "no d3dcompiler_47");
		exit(2);
	}
	std::vector<DWORD> v((const DWORD*)code->GetBufferPointer(), (const DWORD*)code->GetBufferPointer() + code->GetBufferSize() / 4);
	code->Release();
	return v;
}

static const char* kShaders = R"(
float4x4 g_WorldViewProj : register(c0);
float4x4 g_World : register(c8);
struct SceneOut { float4 pos : POSITION; float4 world : TEXCOORD0; };
SceneOut Scene(float4 p : POSITION) { SceneOut o; o.pos = mul(p, g_WorldViewProj); o.world = mul(p, g_World); return o; }
float4 Fullscreen(float4 p : POSITION) : POSITION { return p; }
float4 Ps() : COLOR0 { return 1; }
)";

static double g_back = 0; // how far the camera has backed away (metres)

// Game-style camera constants: rows of VP * World and World, the camera at eyeX looking along +z.
static void CameraConstants(IDirect3DDevice9* dev, double eyeX)
{
	const double P00 = 1.317, P11 = 1.317 * 16 / 9, n = 0.1, f = 1779, A = f / (f - n), B = -n * f / (f - n);
	double V[4][4] = { { 1, 0, 0, -eyeX }, { 0, 1, 0, -15 }, { 0, 0, 1, -200 + g_back }, { 0, 0, 0, 1 } };
	double Pm[4][4] = { { P00, 0, 0, 0 }, { 0, P11, 0, 0 }, { 0, 0, A, B }, { 0, 0, 1, 0 } };
	double Wm[4][4] = { { 1, 0, 0, 95 }, { 0, 1, 0, 12 }, { 0, 0, 1, 207 }, { 0, 0, 0, 1 } };
	double VP[4][4], WVP[4][4];
	for (int i = 0; i < 4; i++)
		for (int j = 0; j < 4; j++)
		{
			VP[i][j] = 0;
			for (int k = 0; k < 4; k++)
				VP[i][j] += Pm[i][k] * V[k][j];
		}
	for (int i = 0; i < 4; i++)
		for (int j = 0; j < 4; j++)
		{
			WVP[i][j] = 0;
			for (int k = 0; k < 4; k++)
				WVP[i][j] += VP[i][k] * Wm[k][j];
		}
	float c[8][4];
	for (int i = 0; i < 4; i++)
		for (int j = 0; j < 4; j++)
		{
			c[i][j] = (float)WVP[i][j];
			c[4 + i][j] = (float)Wm[i][j];
		}
	dev->SetVertexShaderConstantF(0, c[0], 4);
	dev->SetVertexShaderConstantF(8, c[4], 4);
}

static const RECT kPostScissor = { 11, 22, 333, 444 }; // the game's at its post draw

struct Game
{
	IDirect3DDevice9* dev;
	IDirect3DTexture9 *t8, *t4, *t2, *t6, *t9;
	IDirect3DSurface9 *s8, *s4, *s2, *s6, *s9, *bb;
	IDirect3DVertexShader9 *sceneVs, *fsVs;
	IDirect3DPixelShader9 *ps, *postPs;
	MockLog* log;
	UINT W = 1920, H = 1080;
	bool leaveBound = false; // the post-processing leaves the scene colour on samplers 0 and 5

	void Create()
	{
		auto tex = [&](UINT w, UINT h, D3DFORMAT f, IDirect3DTexture9** t, IDirect3DSurface9** s) {
			dev->CreateTexture(w, h, 1, D3DUSAGE_RENDERTARGET, f, D3DPOOL_DEFAULT, t, nullptr);
			(*t)->GetSurfaceLevel(0, s);
		};
		tex(W, H, D3DFMT_A16B16G16R16F, &t8, &s8);
		tex(4096, 1024, D3DFMT_R32F, &t4, &s4);
		tex(W, H, D3DFMT_A16B16G16R16F, &t2, &s2);
		tex(W, H, D3DFMT_R32F, &t6, &s6);
		tex(W, H, D3DFMT_A16B16G16R16F, &t9, &s9);
		dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb);
	}

	struct Tags
	{
		size_t opaque, glow, post, hud;
	};
	Tags Frame(double eyeX)
	{
		Tags t;
		auto draw = [&]() {
			dev->DrawIndexedPrimitive(D3DPT_TRIANGLELIST, 0, 0, 3, 0, 1);
			return log->draws.size() - 1;
		};
		dev->BeginScene();
		dev->SetVertexShader(sceneVs);
		dev->SetPixelShader(ps);
		CameraConstants(dev, eyeX);
		dev->SetRenderTarget(0, s8);
		draw();
		dev->SetRenderTarget(0, s4);
		draw();
		dev->SetRenderTarget(0, s2);
		dev->SetRenderTarget(1, s6);
		t.opaque = draw();
		draw();
		dev->SetRenderTarget(1, nullptr);
		draw();
		dev->SetRenderTarget(0, bb);
		t.glow = draw();
		dev->SetRenderTarget(0, s9);
		dev->SetVertexShader(fsVs);
		dev->SetPixelShader(postPs);
		dev->SetTexture(0, t2);
		if (leaveBound)
			dev->SetTexture(5, t2);
		const RECT clip = kPostScissor;
		dev->SetScissorRect(&clip);
		t.post = draw();
		if (!leaveBound)
			dev->SetTexture(0, nullptr);
		dev->SetRenderTarget(0, bb);
		t.hud = draw();
		dev->EndScene();
		dev->Present(nullptr, nullptr, nullptr, nullptr);
		return t;
	}
};

static bool g_taa = false, g_off = false, g_retry = false, g_pure = false;

int main(int argc, char** argv)
{
	setvbuf(stdout, nullptr, _IONBF, 0);
	g_taa = argc > 1 && !strcmp(argv[1], "taa");
	g_off = argc > 1 && !strcmp(argv[1], "off");
	g_retry = argc > 1 && !strcmp(argv[1], "retry");
	g_pure = argc > 1 && !strcmp(argv[1], "pure");
	printf("Motion blur end to end, %s\n",
		g_taa     ? "with TAA"
		: g_off   ? "switched off"
		: g_retry ? "its targets failing for a while"
		: g_pure  ? "every effect on a pure device"
				  : "alone");
	E2EEffects fx = g_pure ? E2EEffects::All() : E2EEffects();
	fx.mb = true;
	fx.taa = g_taa || g_pure;
	if (!E2E_WriteIni(fx))
		return 1;
	E2E_SetIni("MotionBlur", "StartEnabled", g_off ? "0" : "1"); // E2E_WriteIni leaves it off for the other suites
	E2E_SetIni("SSGI", "Intensity", "1.00");
	HMODULE m = E2E_LoadPlugin();
	printf("loaded AC2ShadowOverhaul.asi: %s\n", m ? "ok" : "FAILED");
	if (!m)
		return 1;

	IDirect3D9* d3d = Direct3DCreate9(D3D_SDK_VERSION);
	D3DPRESENT_PARAMETERS pp = {};
	pp.BackBufferWidth = 1920;
	pp.BackBufferHeight = 1080;
	pp.BackBufferFormat = D3DFMT_X8R8G8B8;
	pp.Windowed = TRUE;
	pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
	pp.EnableAutoDepthStencil = TRUE;
	pp.AutoDepthStencilFormat = D3DFMT_D24S8;
	Game g;
	const DWORD flags = D3DCREATE_HARDWARE_VERTEXPROCESSING | (g_pure ? D3DCREATE_PUREDEVICE : 0);
	if (FAILED(d3d->CreateDevice(0, D3DDEVTYPE_HAL, g_wnd, flags, &pp, &g.dev)))
		return printf("CreateDevice failed\n"), 1;
	PFN_MockGetLog getLog = MockExport<PFN_MockGetLog>("MockGetLog");
	g.log = getLog ? getLog() : nullptr;
	if (!g.log)
		return printf("not the mock d3d9.dll\n"), 1;
	g.Create();
	std::vector<DWORD> scene = Compile(kShaders, "Scene", "vs_3_0"), fs = Compile(kShaders, "Fullscreen", "vs_3_0"),
					   psCode = Compile(kShaders, "Ps", "ps_3_0");
	g.dev->CreateVertexShader(scene.data(), &g.sceneVs);
	g.dev->CreateVertexShader(fs.data(), &g.fsVs);
	g.dev->CreatePixelShader(psCode.data(), &g.ps);
	g.dev->CreatePixelShader(psCode.data(), &g.postPs);

	// The near fade the prep pass should get in c10: no blur within x m, 1 / (full blur depth - x).
	// The shipped ini's 3 and 7 m to begin with.
	float wantNear[2] = { 3.0f, 1.0f / (7.0f - 3.0f) };
	auto checkFrame = [&](const Game::Tags& t, bool expectBlur, const char* what) {
		MockLog& L = *g.log;
		std::vector<size_t> passes;
		for (size_t i = t.opaque; i <= t.hud; i++)
			if (E2E_Effect(L.draws[i]) == FX_MB)
				passes.push_back(i);
		if (!expectBlur)
		{
			CHECK(passes.empty(), "%s: %zu motion blur passes (expected none)", what, passes.size());
			return;
		}
		CHECK(passes.size() == 5, "%s: %zu motion blur passes (expected 5)", what, passes.size());
		if (passes.size() != 5)
			return;
		CHECK(passes.front() > t.glow && passes.back() == t.post - 1, "%s: the passes aren't right before the post draw", what);
		// The tile max runs twice: across the tiles' rows (c11 = 1, 0), then down them (0, 1).
		const char* order[5] = { "mb-prep", "mb-tilemax", "mb-tilemax", "mb-neighbormax", "mb-reconstruct" };
		for (int k = 0; k < 5; k++)
		{
			const char* n = E2E_PassName(L.draws[passes[k]]);
			CHECK(n && !strcmp(n, order[k]), "%s: pass %d is %s (expected %s)", what, k, n ? n : "?", order[k]);
		}
		const float *across = L.draws[passes[1]].psConst[11], *down = L.draws[passes[2]].psConst[11];
		CHECK(across[0] == 1 && across[1] == 0 && down[0] == 0 && down[1] == 1, "%s: the tile max's directions (c11) are %g, %g then %g, %g", what,
			across[0], across[1], down[0], down[1]);
		CHECK(L.draws[passes[2]].tex[0] != L.draws[passes[1]].tex[0] && L.draws[passes[3]].tex[0] != L.draws[passes[2]].tex[0],
			"%s: the tile passes don't read each other's output", what);
		CHECK(L.draws[passes[0]].tex[0] == g.t6, "%s: the prep pass doesn't read the z/w target", what);
		const float* nearC = L.draws[passes[0]].psConst[10];
		CHECK(nearC[0] == wantNear[0] && fabsf(nearC[1] - wantNear[1]) < 1e-6f, "%s: the prep pass's near fade (c10) is %g, %g (expected %g, %g)", what,
			nearC[0], nearC[1], wantNear[0], wantNear[1]);
		const MockDraw& rec = L.draws[passes.back()];
		CHECK(rec.rt[0] == g.s2 && rec.colorWrite == 7, "%s: the blur doesn't write the scene colour's colour channels", what);
		if (g_taa)
		{
			const char* before = E2E_PassName(L.draws[passes.front() - 1]);
			CHECK(before && !strcmp(before, "taa-output"), "%s: motion blur didn't follow TAA's output (%s)", what, before ? before : "a game draw");
		}
		const MockDraw& po = L.draws[t.post];
		CHECK(po.rt[0] == g.s9 && po.rt[1] == nullptr, "%s: render targets not restored", what);
		CHECK(po.tex[0] == g.t2, "%s: the scene texture binding not restored", what);
		CHECK(po.ps == g.postPs && po.vs == g.fsVs, "%s: shaders not restored", what);
		CHECK(po.colorWrite == 0xF, "%s: colour write mask not restored", what);
		CHECK(EqualRect(&po.scissor, &kPostScissor), "%s: scissor rectangle not restored (%ld,%ld,%ld,%ld)", what, po.scissor.left, po.scissor.top,
			po.scissor.right, po.scissor.bottom);
	};

	const bool on = !g_off;
	double eye = 93.5;

	if (g_retry)
	{
		PFN_MockFailRenderTargets failRts = MockExport<PFN_MockFailRenderTargets>("MockFailRenderTargets");
		if (!failRts)
			return printf("the mock d3d9.dll has no MockFailRenderTargets\n"), 1;
		// Frames until the blur is back, at most `limit` (-1: never).
		auto framesUntilBlur = [&](int limit) {
			for (int f = 1; f <= limit; f++)
			{
				eye += 0.05;
				Game::Tags t = g.Frame(eye);
				if (E2E_CountPasses(g.log, t.opaque, t.hud + 1).n[FX_MB])
				{
					checkFrame(t, true, "the first frame blurred again");
					return f;
				}
			}
			return -1;
		};
		printf("== the first two attempts fail\n");
		eye += 0.05;
		checkFrame(g.Frame(eye), false, "frame 1 (no camera to compare with)");
		failRts(2);
		eye += 0.05;
		checkFrame(g.Frame(eye), false, "frame 2 (its targets can't be created)");
		// Tried again 60 frames after the first failure (fails again), then 120 after that (works).
		int n = framesUntilBlur(400);
		CHECK(n == 180, "blurring again %d frames after the first failure (expected 180: a pause of 60, then 120)", n);
		CHECK(E2E_LogCount("Motion blur: could not create its render targets (0x8876017C); trying again in 60 frames") == 1,
			"the first failure wasn't logged with its pause");
		CHECK(E2E_LogCount("Motion blur: could not create its render targets (0x8876017C); trying again in 120 frames") == 1,
			"the second failure wasn't logged with a longer pause");
		CHECK(E2E_LogCount("Motion blur: resources created after 2 failed attempts") == 1, "the recovery wasn't logged");
		for (int f = 0; f < 3; f++)
		{
			eye += 0.05;
			checkFrame(g.Frame(eye), true, "after the recovery");
		}

		printf("== a Reset ends the pause\n");
		CHECK(SUCCEEDED(g.dev->Reset(&pp)), "Reset failed");
		g.dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &g.bb);
		eye += 0.05;
		checkFrame(g.Frame(eye), false, "frame after Reset");
		failRts(1);
		eye += 0.05;
		checkFrame(g.Frame(eye), false, "second frame after Reset (its targets can't be created)");
		CHECK(E2E_LogCount("Motion blur: could not create its render targets") == 3, "the failure after the Reset wasn't logged");
		CHECK(SUCCEEDED(g.dev->Reset(&pp)), "Reset failed");
		g.dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &g.bb);
		eye += 0.05;
		checkFrame(g.Frame(eye), false, "frame after the second Reset");
		eye += 0.05;
		checkFrame(g.Frame(eye), true, "second frame after the second Reset (tried again at once)");

		CHECK(E2E_Log().find("Motion blur disabled") == std::string::npos, "motion blur disabled itself for good: see the log");
		printf(g_failures ? "FAILED (%d)\n" : "all passed\n", g_failures);
		return g_failures ? 1 : 0;
	}

	if (g_pure)
	{
		printf("== a pure device: every effect stands down\n");
		size_t from = g.log->draws.size();
		std::vector<Game::Tags> frames;
		for (int f = 0; f < 5; f++)
		{
			eye += 0.05;
			frames.push_back(g.Frame(eye));
		}
		E2EPassCount c = E2E_CountPasses(g.log, from, g.log->draws.size());
		CHECK(c.Effects() == 0, "%d effect passes drawn on a pure device (shared %d, AO %d, SSGI %d, volumetrics %d, TAA %d, motion blur %d)",
			c.Effects(), c.n[FX_SHARED], c.n[FX_AO], c.n[FX_SSGI], c.n[FX_VOL], c.n[FX_TAA], c.n[FX_MB]);
		for (const Game::Tags& t : frames)
		{
			const MockDraw& d = g.log->draws[t.opaque];
			CHECK(d.rt[2] == nullptr && d.rt[3] == nullptr, "an effect bound its targets into the game's opaque pass");
			CHECK(d.c255[0] == 0 && d.c255[1] == 0, "the scene was jittered (TAA) on a pure device");
		}
		CHECK(E2E_LogCount("The device is a pure device") == 1, "the pure device wasn't logged");
		CHECK(E2E_LogCount("camera found") == 0, "the camera was read on a pure device");
		CHECK(E2E_LogCount("without camera matrices") == 0, "an effect kept looking for the camera (skipped frames logged)");
		CHECK(E2E_LogCount("targets created") == 0,
			"an effect made its render targets on a pure device");
		printf(g_failures ? "FAILED (%d)\n" : "all passed\n", g_failures);
		return g_failures ? 1 : 0;
	}
	printf("== frames, the camera moving\n");
	for (int f = 0; f < 5; f++)
	{
		eye += 0.05;
		char name[32];
		snprintf(name, sizeof(name), "frame %d", f + 1);
		checkFrame(g.Frame(eye), on && f > 0, name);
	}
	if (on)
		CHECK(E2E_LogCount("Motion blur: first frame blurred") == 1, "the first blurred frame wasn't logged");

	printf("== the camera standing still\n");
	checkFrame(g.Frame(eye), false, "still camera");
	// A tiny drift, as AC2's camera has while standing: far below a pixel of blur anywhere, so no passes.
	eye += 1e-6;
	checkFrame(g.Frame(eye), false, "camera drifting a millionth of a metre");
	eye += 0.05;
	checkFrame(g.Frame(eye), on, "moving again");

	printf("== the scene colour left bound by the last frame\n");
	g.leaveBound = true;
	for (int f = 0; f < 3; f++)
	{
		eye += 0.05;
		Game::Tags t = g.Frame(eye);
		checkFrame(t, on, f ? "the scene colour still bound" : "before it's left bound");
		CHECK(g.log->draws[t.post].tex[5] == g.t2, "the game's other binding of the scene colour not restored");
	}
	g.leaveBound = false;
	g.dev->SetTexture(5, nullptr);
	eye += 0.05;
	checkFrame(g.Frame(eye), on, "unbound again");

	printf("== a camera cut\n");
	eye += 40.0;
	checkFrame(g.Frame(eye), false, "camera cut");
	eye += 0.05;
	checkFrame(g.Frame(eye), on, "frame after the cut");

	// Jumps too small for the shared cut (src/mb/snap.h). The camera moves 5 cm a frame (about 4.5 px
	// of half-streak at 7 m), then 60 cm at once: many times last frame's motion and beyond half the
	// longest streak. A steady pan of 80 cm a frame blurs from its second frame; a 2.5 m jump in it is
	// only 3 times its motion but more than a metre in one frame (2.5 m: the limit grows with the
	// frame time, 40 m/s, and a mock frame could take a few tens of milliseconds).
	printf("== camera snaps\n");
	eye += 0.05;
	checkFrame(g.Frame(eye), on, "moving before the snap");
	eye += 0.6;
	checkFrame(g.Frame(eye), false, "a 60 cm snap");
	eye += 0.05;
	checkFrame(g.Frame(eye), on, "frame after the snap");
	eye += 0.8;
	checkFrame(g.Frame(eye), false, "a fast pan's first frame (a jump from 5 cm)");
	for (int f = 0; f < 3; f++)
	{
		eye += 0.8;
		checkFrame(g.Frame(eye), on, "a steady fast pan");
	}
	eye += 2.5;
	checkFrame(g.Frame(eye), false, "a 2.5 m jump in the fast pan");
	eye += 0.8;
	checkFrame(g.Frame(eye), on, "the fast pan after the jump");
	if (on)
		CHECK(E2E_LogCount("Motion blur: a camera snap") == 1, "the first snap wasn't logged (once)");

	printf("== Reset\n");
	CHECK(SUCCEEDED(g.dev->Reset(&pp)), "Reset failed");
	g.dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &g.bb);
	eye += 0.05;
	checkFrame(g.Frame(eye), false, "frame after Reset");
	eye += 0.05;
	checkFrame(g.Frame(eye), on, "second frame after Reset");

	printf("== the all-effects key (F5): off, then back\n");
	g_keys[VK_F5] = true;
	eye += 0.05;
	g.Frame(eye); // polled at this Present
	g_keys[VK_F5] = false;
	eye += 0.05;
	checkFrame(g.Frame(eye), false, "everything off (F5)");
	CHECK(E2E_LogCount("every effect off (vanilla)") == 1, "the all-effects key wasn't logged");
	g_keys[VK_F5] = true;
	eye += 0.05;
	g.Frame(eye);
	g_keys[VK_F5] = false;
	eye += 0.05;
	checkFrame(g.Frame(eye), on, "back on (F5)");
	CHECK(E2E_LogCount("every effect back as it was") == 1, "turning everything back on wasn't logged");

	// Switched on in its menu while F5 has everything off, motion blur stays on when F5 brings the
	// rest back (the key's snapshot from before is older than that and mustn't switch it off again).
	printf("== switched on in the menu while F5 has everything off\n");
	auto press = [&](int vk) { // held for one Present, where the keys are polled
		g_keys[vk] = true;
		eye += 0.05;
		g.Frame(eye);
		g_keys[vk] = false;
		eye += 0.05;
		g.Frame(eye);
	};
	press(VK_F5);
	CHECK(E2E_LogCount("every effect off (vanilla)") == 2, "the all-effects key didn't switch everything off again");
	press(VK_F1); // main menu; motion blur is the fifth entry
	press('5');
	press(VK_RETURN);
	press('1');
	press(VK_RIGHT);
	CHECK(E2E_LogCount("Menu: Motion blur = ON") == 1, "the menu didn't switch motion blur on");
	press(VK_F1);
	eye += 0.05;
	const bool taaRun = g_taa;
	g_taa = false; // TAA is still off with the rest, so there is no TAA output to follow
	checkFrame(g.Frame(eye), true, "switched on in the menu, everything else still off");
	g_taa = taaRun;
	press(VK_F5);
	CHECK(E2E_LogCount("every effect back as it was") == 2, "the all-effects key didn't bring everything back");
	eye += 0.05;
	checkFrame(g.Frame(eye), true, "back on (F5) after the menu switched it on");

	// The near fade's two items (6 and 7): the start up a step, the end down one; the prep pass gets
	// them at once, and they are saved a second after the last change.
	printf("== the near fade from the menu\n");
	press(VK_F1);
	press('5');
	press(VK_RETURN);
	press('6');
	press(VK_RIGHT);
	press('7');
	press(VK_LEFT);
	press(VK_F1);
	CHECK(E2E_LogCount("Menu: Near fade: no blur within = 3.5 m") == 1, "the menu didn't raise the near fade's start");
	CHECK(E2E_LogCount("Menu: Near fade: full blur beyond = 6.5 m") == 1, "the menu didn't lower the near fade's end");
	wantNear[0] = 3.5f;
	wantNear[1] = 1.0f / (6.5f - 3.5f);
	eye += 0.05;
	checkFrame(g.Frame(eye), true, "after changing the near fade");
	Sleep(1100);
	eye += 0.05;
	g.Frame(eye); // the menu saves at this Present
	char saved[2][32];
	GetPrivateProfileStringA("MotionBlur", "NearFadeStart", "", saved[0], sizeof(saved[0]), E2E_INI);
	GetPrivateProfileStringA("MotionBlur", "NearFadeEnd", "", saved[1], sizeof(saved[1]), E2E_INI);
	CHECK(!strcmp(saved[0], "3.5") && !strcmp(saved[1], "6.5"), "the near fade wasn't saved (NearFadeStart=%s, NearFadeEnd=%s)", saved[0], saved[1]);

	// With no near fade, a camera backing away has things behind the previous camera, whose motion can't
	// be measured: that must blur like any motion, not count as a jump.
	printf("== backing away with no near fade\n");
	press(VK_F1);
	press('5');
	press(VK_RETURN);
	press('6');
	for (int k = 0; k < 7; k++)
		press(VK_LEFT);
	press(VK_F1);
	wantNear[0] = 0.0f;
	wantNear[1] = 1.0f / 6.5f;
	eye += 0.05;
	checkFrame(g.Frame(eye), true, "no near fade");
	for (int f = 0; f < 3; f++)
	{
		g_back += 0.3;
		checkFrame(g.Frame(eye), true, f ? "backing away" : "starting to back away");
	}
	g_back += 5.0 / 2;
	checkFrame(g.Frame(eye), false, "a 2.5 m jump back");
	g_back += 0.3;
	checkFrame(g.Frame(eye), true, "backing away after the jump");
	eye += 0.05;
	checkFrame(g.Frame(eye), true, "sideways again");

	printf("== the menu of an effect disabled in the ini\n");
	press(VK_F1);
	press('2'); // SSGI
	press(VK_RETURN);
	press('3'); // Intensity: 1 in the ini
	press(VK_RIGHT);
	press(VK_F1);
	CHECK(E2E_LogCount("Menu: Intensity = 1.25") == 1, "with SSGI disabled its menu didn't step the ini's intensity (1.00)");

	CHECK(E2E_Log().find("Motion blur disabled") == std::string::npos, "motion blur disabled itself: see the log");
	printf(g_failures ? "FAILED (%d)\n" : "all passed\n", g_failures);
	return g_failures ? 1 : 0;
}
