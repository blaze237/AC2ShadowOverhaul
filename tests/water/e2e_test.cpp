// End-to-end test of the water through the real hooks of AC2ShadowOverhaul.asi, on the mock
// d3d9.dll (tests/mockd3d), with the game's own water pixel shader (93A7C4A2, from the 2026-12-10
// frame dump).
//
// Built as AssassinsCreedIIGame.exe; loads scripts\AC2ShadowOverhaul.asi like Ultimate ASI Loader and
// plays AC2's frame around its water: the main pass with the z/w target as render target 1, the
// render target unbound, a decal, then the water (the game binds its textures, blend state and
// constants and draws), then another transparent that relies on the game's cached state, then the
// post-processing and HUD. Checks:
//   - the plugin recognises the game's water shader (log) and reports its first water draw
//   - before the first water draw of each frame, the two wave tiles are drawn (and only then)
//   - the water draw runs PS_Water, with the scene copy and wave tiles on samplers 1-3, alpha
//     blending over the scene, the game's own textures on its samplers and its constants unmoved
//   - the next game draw has the game's state back: its pixel shader (the soft shadow variant the
//     plugin itself swaps in), its textures on 1-3, its blend state
//   - a second water draw in the same frame makes no new tiles or copy
//   - caustics: their pattern is made once a frame, with the wave tiles; each water draw is made once
//     more just before, into the scene copy (not bound as a texture then), multiplying it, without depth
//     writes; with [Water] Caustics=0 none of it
//   - with AO: the light it took off the scene is added back to the water's scene copy (and only there),
//     without the contact shadows', so no AO shows through the water
//
// Usage: AssassinsCreedIIGame.exe <dir with ps_93A7C4A2.cso> [off | menu | all | nocaustics]
//   (default) the water alone
//   off       [Water] StartEnabled=0: the game's water shader draws as it was
//   menu      starts on, F7 opens the water menu, Left switches it off (saved to the ini), Right on
//             again; then Florence's settings chosen in the menu, a change saved in [Water.Florence]
//             only, and back to auto (Other: the mock has no game world); the waves go on from where
//             they were over the switch to Florence's faster ones and over a pause
//   nocaustics [Water] Caustics=0: no pattern, no pre-pass
//   all       every effect on
#include "e2e_common.h"
#include "water/waves.cpp"
#include <windows.h>
#include <d3d9.h>
#include <d3dcompiler.h>
#include <stdio.h>
#include <string.h>
#include <string>
#include <vector>
#include <stdlib.h>
#include <math.h>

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

static std::vector<DWORD> ReadFileDwords(const std::string& path)
{
	std::vector<DWORD> v;
	FILE* f = fopen(path.c_str(), "rb");
	if (!f)
		return v;
	fseek(f, 0, SEEK_END);
	long n = ftell(f);
	fseek(f, 0, SEEK_SET);
	v.resize((size_t)n / 4);
	if (fread(v.data(), 4, v.size(), f) != v.size())
		v.clear();
	fclose(f);
	return v;
}

static const char* kShaders = R"(
float4x4 g_WorldViewProj : register(c0);
float4x4 g_World : register(c8);
struct SceneOut { float4 pos : POSITION; float4 world : TEXCOORD0; };
float4 g_WorldToLightProjVS[3] : register(c84);
struct WaterOut { float4 pos : POSITION; float4 world : TEXCOORD2; float3 ls : TEXCOORD7; };
WaterOut WaterVs(float4 p : POSITION) { WaterOut o; o.pos = mul(p, g_WorldViewProj); o.world = mul(p, g_World); o.ls = float3(dot(o.world, g_WorldToLightProjVS[0]), dot(o.world, g_WorldToLightProjVS[1]), dot(o.world, g_WorldToLightProjVS[2])); return o; }
SceneOut Scene(float4 p : POSITION) { SceneOut o; o.pos = mul(p, g_WorldViewProj); o.world = mul(p, g_World); return o; }
float4 Ps() : COLOR0 { return 1; }
sampler2D s1 : register(s1);
float4 Transparent(float2 uv : TEXCOORD0) : COLOR0 { return tex2D(s1, uv); }
)";

struct Game
{
	IDirect3DDevice9* dev;
	IDirect3DTexture9 *t2, *t6, *t67, *t4, *gameTex1, *gameTex2, *gameTex3;
	IDirect3DSurface9 *s2, *s6, *s4, *bb;
	IDirect3DVertexShader9 *sceneVs, *waterVs;
	IDirect3DVertexBuffer9* vb;
	IDirect3DIndexBuffer9* ib;
	IDirect3DPixelShader9 *ps, *waterPs, *transparentPs;
	MockLog* log;
	UINT W = 1920, H = 1080;

	void Create()
	{
		auto tex = [&](UINT w, UINT h, D3DFORMAT f, IDirect3DTexture9** t, IDirect3DSurface9** s) {
			dev->CreateTexture(w, h, 1, D3DUSAGE_RENDERTARGET, f, D3DPOOL_DEFAULT, t, nullptr);
			if (s)
				(*t)->GetSurfaceLevel(0, s);
		};
		tex(W, H, D3DFMT_A16B16G16R16F, &t2, &s2);
		tex(W, H, D3DFMT_R32F, &t6, &s6);
		tex(4096, 1024, D3DFMT_R32F, &t4, &s4);
		tex(W / 2, H / 2, D3DFMT_A16B16G16R16F, &t67, nullptr);
		dev->CreateTexture(256, 256, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &gameTex1, nullptr);
		dev->CreateTexture(256, 256, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &gameTex2, nullptr);
		dev->CreateTexture(256, 256, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &gameTex3, nullptr);
		dev->CreateVertexBuffer(1024, 0, 0, D3DPOOL_MANAGED, &vb, nullptr);
		dev->CreateIndexBuffer(1024, 0, D3DFMT_INDEX16, D3DPOOL_MANAGED, &ib, nullptr);
		dev->SetSamplerState(D3DVERTEXTEXTURESAMPLER0, D3DSAMP_ADDRESSU, D3DTADDRESS_BORDER);
		dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb);
	}

	// The water's constants as the game sets them (the dump's registers): marked values to check
	// they reach PS_Water unmoved.
	void WaterConstants()
	{
		float c[32][4];
		for (int i = 0; i < 32; i++)
			for (int k = 0; k < 4; k++)
				c[i][k] = 100.0f * i + k;
		dev->SetPixelShaderConstantF(0, c[0], 32);
	}

	// A camera at the origin 2 m up, looking along +y, for the effects that need one (AO).
	void Camera()
	{
		const float n = 0.1f, f = 1779.0f, A = f / (f - n), B = -n * f / (f - n), P00 = 1.317f, P11 = P00 * 16 / 9;
		const float wvp[16] = { P00, 0, 0, 0, 0, 0, P11, -2 * P11, 0, A, 0, B, 0, 1, 0, 0 };
		const float world[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
		dev->SetVertexShaderConstantF(0, wvp, 4);
		dev->SetVertexShaderConstantF(8, world, 4);
	}

	struct Tags
	{
		size_t opaque, water, water2, after, post;
	};
	Tags Frame(bool twoWaterDraws)
	{
		Tags t = {};
		auto draw = [&]() {
			dev->DrawIndexedPrimitive(D3DPT_TRIANGLELIST, 0, 0, 3, 0, 1);
			return log->draws.size() - 1;
		};
		dev->BeginScene();
		dev->SetStreamSource(0, vb, 0, 16);
		dev->SetIndices(ib);
		dev->SetRenderTarget(0, s4); // the shadow atlas
		dev->SetVertexShader(sceneVs);
		dev->SetPixelShader(ps);
		draw();
		dev->SetRenderTarget(0, s2);
		dev->SetRenderTarget(1, s6);
		t.opaque = draw();
		draw();
		dev->SetRenderTarget(1, nullptr);
		draw(); // a decal
		// The water: the game binds its textures (1-3 hold what an earlier transparent left there,
		// which the game's state cache keeps), its blend state and constants.
		dev->SetTexture(1, gameTex1);
		dev->SetTexture(2, gameTex2);
		dev->SetTexture(3, gameTex3);
		dev->SetTexture(7, t67);
		dev->SetTexture(8, t6);
		dev->SetTexture(15, t4);
		dev->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
		dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_ONE);
		dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_SRCALPHA);
		dev->SetRenderState(D3DRS_ZWRITEENABLE, TRUE); // the game's water writes depth
		dev->SetPixelShader(waterPs);
		dev->SetVertexShader(waterVs);
		WaterConstants();
		float light[3][4];
		for (int i = 0; i < 12; i++)
			light[i / 4][i % 4] = 0.5f + i;
		dev->SetVertexShaderConstantF(84, light[0], 3);
		t.water = draw();
		if (twoWaterDraws)
			t.water2 = draw();
		// A transparent that relies on the cached state (stage 1, the blend state).
		dev->SetPixelShader(transparentPs);
		dev->SetVertexShader(sceneVs);
		t.after = draw();
		dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
		dev->SetRenderTarget(0, bb);
		dev->SetTexture(0, t2);
		t.post = draw();
		dev->SetTexture(0, nullptr);
		dev->EndScene();
		dev->Present(nullptr, nullptr, nullptr, nullptr);
		return t;
	}
};

// PS_Water, or PS_WaterSSR while screen-space reflections are on (the default).
static bool IsWaterPs(const MockDraw& d)
{
	return d.psCode &&
		(!memcmp(d.psCode, water::kWaterPs, sizeof(water::kWaterPs)) || !memcmp(d.psCode, water::kWaterSsrPs, sizeof(water::kWaterSsrPs)));
}

int main(int argc, char** argv)
{
	setvbuf(stdout, nullptr, _IONBF, 0);
	if (argc < 2)
		return printf("usage: AssassinsCreedIIGame.exe <dir with ps_93A7C4A2.cso> [off | menu | all]\n"), 1;
	const std::string mode = argc > 2 ? argv[2] : "";
	const bool off = mode == "off", menu = mode == "menu", all = mode == "all", caustics = mode != "nocaustics";
	printf("Water end to end, %s\n", off ? "switched off" : menu ? "through the menu" : all ? "every effect on" : !caustics ? "without caustics" : "alone");
	std::vector<DWORD> waterCode = ReadFileDwords(std::string(argv[1]) + "\\ps_93A7C4A2.cso");
	if (waterCode.empty())
		return printf("  skipped: no %s\\ps_93A7C4A2.cso (the game's water shader from a frame dump)\n", argv[1]), 0;

	E2EEffects fx = all ? E2EEffects::All() : E2EEffects();
	fx.water = true;
	if (!E2E_WriteIni(fx))
		return 1;
	E2E_SetIni("Water", "StartEnabled", off ? "0" : "1");
	E2E_SetIni("Water", "DebugView", "0");
	E2E_SetIni("Water", "Caustics", caustics ? "1.00" : "0.00");
	if (menu)
		E2E_SetIni("Water.Florence", "WaveSpeed", "2.00");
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
	if (FAILED(d3d->CreateDevice(0, D3DDEVTYPE_HAL, g_wnd, D3DCREATE_HARDWARE_VERTEXPROCESSING, &pp, &g.dev)))
		return printf("CreateDevice failed\n"), 1;
	PFN_MockGetLog getLog = MockExport<PFN_MockGetLog>("MockGetLog");
	g.log = getLog ? getLog() : nullptr;
	if (!g.log)
		return printf("not the mock d3d9.dll\n"), 1;
	g.Create();
	std::vector<DWORD> scene = Compile(kShaders, "Scene", "vs_3_0"), psCode = Compile(kShaders, "Ps", "ps_3_0"),
					   transCode = Compile(kShaders, "Transparent", "ps_3_0");
	g.dev->CreateVertexShader(scene.data(), &g.sceneVs);
	const std::vector<DWORD> waterVs = Compile(kShaders, "WaterVs", "vs_3_0");
	g.dev->CreateVertexShader(waterVs.data(), &g.waterVs);
	g.dev->CreatePixelShader(psCode.data(), &g.ps);
	g.dev->CreatePixelShader(waterCode.data(), &g.waterPs);
	g.dev->CreatePixelShader(transCode.data(), &g.transparentPs);

	CHECK(E2E_LogCount("Water: the game's water shader 93A7C4A2 recognised") == 1, "the water shader wasn't recognised");
	CHECK(E2E_LogCount("left as the game's") == 0, "the water shader was rejected");

	// Every water pixel shader in the game's forge archives (re/forge, into ../re/shaders/water_all):
	// all but the two without fog or lightmap (and the four without a reflection, not water at all)
	// must be recognised. 720 of 726, logged every 50.
	if (mode == "every")
	{
		std::string dir = argc > 3 ? argv[3] : "";
		WIN32_FIND_DATAA fd;
		HANDLE h = FindFirstFileA((dir + "\\ps_*.cso").c_str(), &fd);
		int n = 0;
		if (h != INVALID_HANDLE_VALUE)
		{
			do
			{
				std::vector<DWORD> code = ReadFileDwords(dir + "\\" + fd.cFileName);
				IDirect3DPixelShader9* ps = nullptr;
				if (!code.empty() && SUCCEEDED(g.dev->CreatePixelShader(code.data(), &ps)))
					n++;
			} while (FindNextFileA(h, &fd));
			FindClose(h);
		}
		printf("  created %d of the game's water pixel shaders\n", n);
		if (n == 0)
			return printf("  skipped: no shaders in %s\n", dir.c_str()), 0;
		CHECK(n == 726, "expected 726 shaders, found %d", n);
		CHECK(E2E_LogCount("Water: 700 of the game's water shaders recognised so far") == 1 &&
				  E2E_LogCount("Water: 750 of the game's water shaders recognised so far") == 0,
			"not 700-749 of the game's water shaders were recognised");
		CHECK(E2E_LogCount("left as the game's") == 2, "%d water shaders rejected (expected the 2 without fog or lightmap)",
			E2E_LogCount("left as the game's"));
		printf("%s\n", g_failures ? "FAILED" : "ALL PASSED");
		return g_failures ? 1 : 0;
	}

	// What the game's water pixel shader is when the plugin leaves it alone: the soft shadow variant
	// (it samples the shadow atlas), whatever the device gets for it.
	auto checkFrame = [&](const Game::Tags& t, bool expectOurs, bool expectTiles, const char* what) {
		MockLog& L = *g.log;
		int tiles = 0;
		int splats = 0, filters = 0, beds = 0;
		for (size_t i = t.opaque; i < t.water; i++)
		{
			const char* n = E2E_PassName(L.draws[i]);
			tiles += n && !strcmp(n, "water-waves");
			splats += n && !strcmp(n, "caustics-splat");
			filters += n && !strcmp(n, "caustics-filter");
			beds += n && !strcmp(n, "bed-caustics");
		}
		const MockDraw& w = L.draws[t.water];
		if (!expectOurs)
		{
			CHECK(!IsWaterPs(w), "%s: PS_Water drew though the water is off", what);
			CHECK(splats + filters + beds == 0, "%s: caustics drawn though the water is off", what);
			CHECK(tiles == 0, "%s: %d wave tile passes though the water is off", what, tiles);
			CHECK(w.tex[1] == g.gameTex1 && w.srcBlend == D3DBLEND_ONE, "%s: the game's water draw state was changed", what);
			CHECK(w.zWrite == TRUE, "%s: the water's depth writes were changed though the water is off", what);
			return;
		}
		// Two tiles, each mip level drawn (the mock's textures have at most 4 levels).
		const int tilePasses = expectTiles ? 2 * (water::kTileLevels < 4 ? (int)water::kTileLevels : 4) + (caustics ? 2 : 0) : 0; // and the caustics' slopes
		const int chunks = (water::kCausticGrid + 2 * water::kCausticMargin) / water::kCausticChunk;
		CHECK(splats == (expectTiles && caustics ? water::kCausticDepths * chunks * chunks : 0), "%s: %d draws of the caustics' grid", what, splats);
		CHECK(filters == (expectTiles && caustics ? 4 : 0), "%s: %d caustics filter passes (4 mock mip levels)", what, filters);
		CHECK(beds == (caustics ? 1 : 0), "%s: %d pre-passes before the water draw", what, beds);
		// The pre-pass right before each water draw, into the copy that draw reads.
		auto checkBed = [&](size_t draw) {
			const MockDraw &b = L.draws[draw - 1], &m = L.draws[draw];
			const char* n = E2E_PassName(b);
			CHECK(n && !strcmp(n, "bed-caustics"), "%s: no pre-pass right before the water draw", what);
			IDirect3DTexture9* target = nullptr;
			b.rt[0]->GetContainer(__uuidof(IDirect3DTexture9), (void**)&target);
			CHECK(target && target == m.tex[1], "%s: the pre-pass isn't drawn into the scene copy", what);
			for (int s = 0; s < 16; s++)
				CHECK(b.tex[s] != target, "%s: the pre-pass reads its own target (sampler %d)", what, s);
			CHECK(!b.rt[1], "%s: the pre-pass has a second render target", what);
			CHECK(b.alphaBlend && b.srcBlend == D3DBLEND_DESTCOLOR && b.destBlend == D3DBLEND_SRCCOLOR && b.colorWrite == 7 && !b.zWrite,
				"%s: the pre-pass's blend or depth state is wrong", what);
			CHECK(b.vs == m.vs && b.ds == m.ds && b.zFunc == m.zFunc && !memcmp(b.c254, m.c254, 16) && !memcmp(b.c255, m.c255, 16) &&
					  !memcmp(&b.vp, &m.vp, sizeof(b.vp)) && b.vb0 == m.vb0 && b.ib == m.ib,
				"%s: the pre-pass doesn't draw the mesh as the water draw does", what);
			CHECK(m.colorWrite == 0xF, "%s: the water draw's colour writes weren't put back after the pre-pass", what);
			if (target)
				target->Release();
		};
		if (caustics)
		{
			checkBed(t.water);
			bool light = true;
			for (int i = 0; i < 12; i++)
				light &= L.draws[t.water - 1].c213[i / 4][i % 4] == 0.5f + i;
			CHECK(light, "%s: the sun shadow matrix doesn't reach the pre-pass", what);
		}
		CHECK(tiles == tilePasses, "%s: %d wave tile passes before the water (expected %d)", what, tiles, tilePasses);
		CHECK(IsWaterPs(w), "%s: the water draw didn't run PS_Water", what);
		CHECK(w.rt[0] == g.s2, "%s: the water isn't drawn into the scene colour", what);
		CHECK(w.tex[1] && w.tex[1] != g.gameTex1 && w.tex[2] && w.tex[2] != g.gameTex2 && w.tex[3] && w.tex[3] != g.gameTex3,
			"%s: the scene copy and wave tiles aren't on samplers 1-3", what);
		CHECK(w.tex[7] == g.t67 && w.tex[8] == g.t6 && w.tex[15] == g.t4, "%s: the game's own textures were moved", what);
		CHECK(w.alphaBlend == TRUE && w.srcBlend == D3DBLEND_SRCALPHA && w.destBlend == D3DBLEND_INVSRCALPHA, "%s: the water doesn't alpha-blend",
			what);
		bool constsOk = true;
		for (int i = 0; i < 32; i++)
			for (int k = 0; k < 4; k++)
				constsOk &= w.psConst[i][k] == 100.0f * i + k;
		CHECK(constsOk, "%s: the game's constants changed for the water draw", what);
		CHECK(w.zWrite == TRUE, "%s: PS_Water doesn't write depth (what's drawn after the water would show through it)", what);
		if (t.water2)
		{
			const MockDraw& w2 = L.draws[t.water2];
			CHECK(IsWaterPs(w2) && w2.tex[1] == w.tex[1], "%s: the second water draw isn't PS_Water with the same copy", what);
			if (caustics)
				checkBed(t.water2);
			CHECK(t.water2 == t.water + (caustics ? 2 : 1), "%s: the second water draw made new passes (copy or tiles) before it", what);
			CHECK(w2.zWrite == TRUE, "%s: the second water draw doesn't write depth", what);
		}
		const MockDraw& a = L.draws[t.after];
		CHECK(a.ps != w.ps && !IsWaterPs(a), "%s: the next game draw still has PS_Water", what);
		CHECK(a.tex[1] == g.gameTex1 && a.tex[2] == g.gameTex2 && a.tex[3] == g.gameTex3, "%s: the game's textures 1-3 weren't put back", what);
		CHECK(a.alphaBlend == TRUE && a.srcBlend == D3DBLEND_ONE && a.destBlend == D3DBLEND_SRCALPHA, "%s: the game's blend state wasn't put back", what);
		CHECK(w.vb0 == g.vb && w.ib == g.ib && a.vb0 == g.vb && a.ib == g.ib, "%s: the game's vertex or index buffer wasn't put back", what);
		CHECK(w.vsSampler0 == D3DTADDRESS_BORDER, "%s: the game's vertex sampler state wasn't put back", what);
		CHECK(a.zWrite == TRUE, "%s: the game's depth writes weren't put back", what);
	};

	// AO's composites up to the water: off the scene, then back onto the water's copy of it.
	auto checkAo = [&](const Game::Tags& t, const char* what) {
		MockLog& L = *g.log;
		int off = 0, back = 0, other = 0;
		for (size_t i = t.opaque; i < t.after; i++)
		{
			const MockDraw& d = L.draws[i];
			if (!d.psCode || memcmp(d.psCode, kAoCompositePs, sizeof(kAoCompositePs)))
				continue;
			IDirect3DTexture9* target = nullptr;
			d.rt[0]->GetContainer(__uuidof(IDirect3DTexture9), (void**)&target);
			if (d.rt[0] == g.s2 && d.blendOp == D3DBLENDOP_REVSUBTRACT && !back)
				off++;
			else if (target && target == L.draws[t.water].tex[1] && d.alphaBlend && d.srcBlend == D3DBLEND_ONE && d.destBlend == D3DBLEND_ONE &&
				d.blendOp == D3DBLENDOP_ADD && d.colorWrite == 7 && d.tex[0] == g.t6 && d.psConst[8][0] == 1 && d.psConst[8][1] == 0 && i < t.water)
				back++;
			else
				other++;
			if (target)
				target->Release();
		}
		CHECK(off == all && back == all && other == 0, "%s: AO taken off the scene %d times, put back on the water's copy %d times, %d other (expected %d, %d, 0)",
			what, off, back, other, all, all);
	};
	if (all)
		g.Camera();
	Game::Tags t = g.Frame(false);
	checkFrame(t, !off, true, "frame 1");
	checkAo(t, "frame 1");
	t = g.Frame(true);
	checkFrame(t, !off, true, "frame 2 (two water draws)");
	checkAo(t, "frame 2 (two water draws)");
	if (!off)
	{
		CHECK(E2E_LogCount("Water: first water drawn (shader 93A7C4A2)") == 1, "no first-water log line");
		CHECK(E2E_LogCount("Water: targets created") == 1, "targets created %d times (expected once)", E2E_LogCount("Water: targets created"));
	}

	// How far the waves ran between two frames: at most `seconds` of their time (the phases of tile A's
	// first level, c8.w on; the mock logs c0-c31).
	const int kLoggedWaves = 32 - 8 < water::kWaves ? 32 - 8 : (int)water::kWaves;
	auto wavesOf = [&](const Game::Tags& t) -> const MockDraw* {
		for (size_t i = t.opaque; i < t.water; i++)
			if (E2E_Effect(g.log->draws[i]) == FX_WATER)
				return &g.log->draws[i];
		return nullptr;
	};
	auto checkWaves = [&](const Game::Tags& from, const Game::Tags& to, double seconds, const char* what) {
		const MockDraw *a = wavesOf(from), *b = wavesOf(to);
		CHECK(a && b, "%s: no wave tile drawn", what);
		if (!a || !b)
			return;
		water::Tile ta, tb;
		water::BuildTiles(1.0f, 45.0f, ta, tb); // the shipped wave size and direction
		int jumped = 0, still = 0;
		for (int i = 0; i < kLoggedWaves; i++)
		{
			const double kTurn = 6.283185307179586;
			double d = fmod((double)a->psConst[8 + i][3] - b->psConst[8 + i][3] + kTurn, kTurn);
			if (d > kTurn - 1e-3)
				d = 0; // rounding
			jumped += d > ta.waves[i].omega * seconds + 1e-3;
			still += d == 0;
		}
		CHECK(jumped == 0, "%s: %d of %d waves jumped (more than %.3f s of their time)", what, jumped, kLoggedWaves, seconds);
		CHECK(still < kLoggedWaves, "%s: the waves stand still", what);
	};
	auto now = []() {
		LARGE_INTEGER f, c;
		QueryPerformanceFrequency(&f);
		QueryPerformanceCounter(&c);
		return (double)c.QuadPart / (double)f.QuadPart;
	};

	if (menu)
	{
		// F7 opens the menu (item 0, the water, selected); Left switches it off.
		auto frameWith = [&](int vk) {
			if (vk)
				g_keys[vk] = true;
			Game::Tags r = g.Frame(false);
			if (vk)
				g_keys[vk] = false;
			return r;
		};
		frameWith(VK_F1); // main menu; Water is the sixth entry
		frameWith(0);
		frameWith('6');
		frameWith(0);
		frameWith(VK_RETURN);
		frameWith(0);
		frameWith(VK_LEFT);
		t = frameWith(0);
		checkFrame(t, false, false, "switched off in the menu");
		Sleep(1300); // saved a second after the last change
		frameWith(0);
		char v[16] = {};
		GetPrivateProfileStringA("Water", "StartEnabled", "?", v, sizeof(v), E2E_INI);
		CHECK(!strcmp(v, "0"), "[Water] StartEnabled is %s after switching it off (expected 0)", v);
		frameWith(VK_RIGHT);
		t = frameWith(0);
		checkFrame(t, true, true, "switched back on");
		// Per location: item 1 chooses whose settings to change (auto, Other, Florence, ...); a change
		// then goes to that location's section only.
		CHECK(E2E_LogCount("can't be detected in this build") == 1, "no log line saying the location can't be detected (mock process)");
		frameWith(VK_DOWN);
		frameWith(0);
		frameWith(VK_RIGHT);
		frameWith(0);
		const double t0 = now();
		const Game::Tags before = frameWith(0);
		frameWith(VK_RIGHT);
		checkWaves(before, frameWith(0), 2.0 * (now() - t0), "switched to Florence's faster waves");
		CHECK(E2E_LogCount("Water: using the Florence settings (chosen in the menu)") == 1, "the menu didn't switch to Florence's settings");
		frameWith(VK_DOWN);
		frameWith(0);
		frameWith(VK_RIGHT); // wave strength 1.00 -> 1.10
		const Game::Tags paused = frameWith(0);
		Sleep(1300);
		t = frameWith(0);
		checkWaves(paused, t, 2.0 * water::WaveClock::kMaxStep, "after a pause");
		checkFrame(t, true, true, "with Florence's settings");
		GetPrivateProfileStringA("Water.Florence", "WaveStrength", "?", v, sizeof(v), E2E_INI);
		CHECK(!strcmp(v, "1.10"), "[Water.Florence] WaveStrength is %s (expected 1.10)", v);
		GetPrivateProfileStringA("Water.Other", "WaveStrength", "-", v, sizeof(v), E2E_INI);
		CHECK(!strcmp(v, "-"), "[Water.Other] WaveStrength was written (%s): the change went to the wrong location", v);
		GetPrivateProfileStringA("Water", "WaveStrength", "-", v, sizeof(v), E2E_INI);
		CHECK(strcmp(v, "1.10") != 0, "[Water] WaveStrength became 1.10: the change went to the shared section");
		// Back to auto: Other (the mock has no game world).
		frameWith(VK_UP);
		frameWith(0);
		frameWith(VK_LEFT);
		frameWith(0);
		frameWith(VK_LEFT);
		frameWith(0);
		// Left: Other (chosen), then auto (still Other: no switch).
		CHECK(E2E_LogCount("Water: using the Other settings") == 1, "back to auto didn't go back to the Other settings");
		frameWith(VK_F1);
	}

	printf(g_failures ? "%d FAILURE(S)\n" : "all water end-to-end checks passed\n", g_failures);
	return g_failures ? 1 : 0;
}
