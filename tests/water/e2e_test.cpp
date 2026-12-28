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
//   - caustics: their pattern is made once a frame, with the wave tiles
//   - the pre-pass: each water draw is made once more just before, into the relief's and caustics' and
//     the reflections' targets (not bound as textures then), without blending or depth writes, reading the scene copy;
//     cleared once a frame before; the water draw then reads them. Without the reflections, or with them
//     alone, only the one target; with all off, or in the "which water draw" view, no pre-pass. Where an
//     effect isn't made its strength (the relief's heights) is 0 in PS_Water's constants
//   - TAA's water mask is on render target 1 at the water draw, not at the pre-pass
//   - every state, constant, texture and target is the game's own again right after the water draw
//   - a Reset releases the targets and they're made again; a new device gets new shaders
//   - with AO: the light it took off the scene is added back to the water's scene copy (and only there),
//     without the contact shadows', so no AO shows through the water
//
// Usage: AssassinsCreedIIGame.exe <dir with ps_93A7C4A2.cso> [mode]
//   (default) the water alone (caustics and screen-space reflections on); then a Reset and a new device
//   off       [Water] StartEnabled=0: the game's water shader draws as it was
//   menu      starts on, the main menu opens the water menu, Left switches it off (saved to the ini), Right on
//             again; then Florence's settings chosen in the menu, a change saved in [Water.Florence]
//             only, and back to auto (Other: the mock has no game world); the waves go on from where
//             they were over the switch to Florence's faster ones and over a pause
//   nocaustics [Water] Caustics=0, WaveDepth=0: no pattern, the reflections alone in the pre-pass
//   nossr     ScreenSpaceReflections=0: the relief and the caustics alone in the pre-pass
//   neither   all three 0: no pre-pass
//   flat      WaveDepth=0: the caustics and the reflections as ever, no heights in the constants
//   onlydepth Caustics=0, ScreenSpaceReflections=0: the pre-pass for the relief alone, in the caustics'
//             target and shader at strength 0, without the pattern
//   depthssr  Caustics=0: the relief and the reflections
//   draws     the "which water draw" view: no pre-pass
//   half      ReflectionResolution=2: the reflections in a second pre-pass of half the size, after the others'
//   halfcaustics CausticsResolution=2: the caustics in a pass of their own after the relief and the reflections
//   lowboth   CausticsResolution=4, ReflectionResolution=2: three passes
//   onlyhalfcaustics CausticsResolution=2, WaveDepth=0, ScreenSpaceReflections=0: that pass alone
//   quarter   ReflectionResolution=4, the reflections alone: one pre-pass, a quarter of the size
//   halfonetarget half on a GPU with one render target: nothing is left out
//   onetarget a GPU with one render target: the relief and the caustics without the reflections
//   nolight   the relief's and caustics' target can't be created at first: the reflections alone, all once it can
//   nopattern the same with the caustics' pattern: the relief and the reflections
//   nohits    the same with the reflections' target: the relief and the caustics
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
		size_t opaque, water, water2, after, post, fills;
		const char* lost; // a state the water draws left changed (nullptr: none)
	};

	// Everything of the device's state the plugin could have changed.
	struct Everything
	{
		DWORD rs[210], samp[20][14];
		IDirect3DBaseTexture9* tex[20];
		float ps[224][4], vs[256][4];
		IDirect3DSurface9 *rt[4], *ds;
		IDirect3DPixelShader9* pixel;
		IDirect3DVertexShader9* vertex;
		D3DVIEWPORT9 vp;
		RECT scissor;
		IDirect3DVertexBuffer9* vb;
		UINT offset, stride;
		IDirect3DIndexBuffer9* ib;
	};
	void Read(Everything& e)
	{
		memset(&e, 0, sizeof(e));
		for (int i = 7; i < 210; i++)
			dev->GetRenderState((D3DRENDERSTATETYPE)i, &e.rs[i]);
		for (int s = 0; s < 20; s++)
		{
			const DWORD stage = s < 16 ? s : D3DVERTEXTEXTURESAMPLER0 + s - 16;
			for (int t = 1; t < 14; t++)
				dev->GetSamplerState(stage, (D3DSAMPLERSTATETYPE)t, &e.samp[s][t]);
			dev->GetTexture(stage, &e.tex[s]);
			if (e.tex[s])
				e.tex[s]->Release();
		}
		dev->GetPixelShaderConstantF(0, e.ps[0], 224);
		dev->GetVertexShaderConstantF(0, e.vs[0], 256);
		for (int i = 0; i < 4; i++)
			if (SUCCEEDED(dev->GetRenderTarget(i, &e.rt[i])) && e.rt[i])
				e.rt[i]->Release();
		if (SUCCEEDED(dev->GetDepthStencilSurface(&e.ds)) && e.ds)
			e.ds->Release();
		dev->GetPixelShader(&e.pixel);
		dev->GetVertexShader(&e.vertex);
		dev->GetViewport(&e.vp);
		dev->GetScissorRect(&e.scissor);
		dev->GetStreamSource(0, &e.vb, &e.offset, &e.stride);
		dev->GetIndices(&e.ib);
	}
	static const char* Changed(const Everything& a, const Everything& b)
	{
		static char what[64];
		for (int i = 0; i < 210; i++)
			if (a.rs[i] != b.rs[i])
				return snprintf(what, sizeof(what), "render state %d", i), what;
		for (int s = 0; s < 20; s++)
		{
			for (int t = 0; t < 14; t++)
				if (a.samp[s][t] != b.samp[s][t])
					return snprintf(what, sizeof(what), "sampler %d's state %d", s, t), what;
			if (a.tex[s] != b.tex[s])
				return snprintf(what, sizeof(what), "sampler %d's texture", s), what;
		}
		for (int i = 0; i < 224; i++)
			if (memcmp(a.ps[i], b.ps[i], 16))
				return snprintf(what, sizeof(what), "pixel constant %d", i), what;
		for (int i = 0; i < 256; i++)
			if (memcmp(a.vs[i], b.vs[i], 16))
				return snprintf(what, sizeof(what), "vertex constant %d", i), what;
		if (memcmp(a.rt, b.rt, sizeof(a.rt)) || a.ds != b.ds)
			return "a render target or the depth buffer";
		if (a.pixel != b.pixel || a.vertex != b.vertex)
			return "a shader";
		if (memcmp(&a.vp, &b.vp, sizeof(a.vp)))
			return "the viewport";
		if (memcmp(&a.scissor, &b.scissor, sizeof(a.scissor)))
			return "the scissor rectangle";
		if (a.vb != b.vb || a.offset != b.offset || a.stride != b.stride || a.ib != b.ib)
			return "a vertex or index buffer";
		return nullptr;
	}
	Tags Frame(bool twoWaterDraws)
	{
		Tags t = {};
		t.fills = log->fills.size();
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
		// States of the game's own that the pre-pass has to change, at values it would show in.
		dev->SetRenderState(D3DRS_STENCILWRITEMASK, 0x5A);
		dev->SetRenderState(D3DRS_COLORWRITEENABLE1, 5);
		dev->SetRenderState(D3DRS_SRGBWRITEENABLE, TRUE);
		dev->SetRenderState(D3DRS_ALPHATESTENABLE, TRUE);
		for (DWORD s = 1; s < 7; s++)
			dev->SetSamplerState(s, D3DSAMP_ADDRESSU, D3DTADDRESS_MIRROR);
		const D3DVIEWPORT9 vp = { 8, 4, W - 16, H - 8, 0, 1 };
		dev->SetViewport(&vp);
		const RECT scissor = { 12, 6, (LONG)W - 12, (LONG)H - 6 };
		dev->SetScissorRect(&scissor);
		static Everything was, is;
		Read(was);
		t.water = draw();
		if (twoWaterDraws)
			t.water2 = draw();
		Read(is);
		t.lost = Changed(was, is);
		dev->SetRenderState(D3DRS_SRGBWRITEENABLE, FALSE);
		dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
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

static bool IsWaterPs(const MockDraw& d) { return d.psCode && !memcmp(d.psCode, water::kWaterPs, sizeof(water::kWaterPs)); }

// The texture a target belongs to (not referenced).
static IDirect3DTexture9* TextureOf(IDirect3DSurface9* s)
{
	IDirect3DTexture9* t = nullptr;
	if (s && SUCCEEDED(s->GetContainer(__uuidof(IDirect3DTexture9), (void**)&t)) && t)
		t->Release();
	return t;
}

int main(int argc, char** argv)
{
	setvbuf(stdout, nullptr, _IONBF, 0);
	if (argc < 2)
		return printf("usage: AssassinsCreedIIGame.exe <dir with ps_93A7C4A2.cso> [mode]\n"), 1;
	const std::string mode = argc > 2 ? argv[2] : "";
	const bool off = mode == "off", menu = mode == "menu", all = mode == "all", drawsView = mode == "draws";
	// What the settings have on, then what can be made of it (changes in the modes where a target fails).
	bool caustics = mode != "nocaustics" && mode != "neither" && mode != "onlydepth" && mode != "depthssr";
	const UINT divisor = mode == "half" || mode == "halfonetarget" || mode == "lowboth" ? 2 : mode == "quarter" ? 4 : 1;
	const UINT causticsDivisor = mode == "halfcaustics" || mode == "onlyhalfcaustics" ? 2 : mode == "lowboth" ? 4 : 1;
	if (mode == "quarter")
		caustics = false;
	bool ssr = mode != "nossr" && mode != "onlyhalfcaustics" && mode != "neither" && mode != "onlydepth", relief = mode != "nocaustics" && mode != "quarter" && mode != "onlyhalfcaustics" && mode != "neither" && mode != "flat";
	printf("Water end to end, %s\n", mode.empty() ? "alone" : mode.c_str());
	std::vector<DWORD> waterCode = ReadFileDwords(std::string(argv[1]) + "\\ps_93A7C4A2.cso");
	if (waterCode.empty())
		return printf("  skipped: no %s\\ps_93A7C4A2.cso (the game's water shader from a frame dump)\n", argv[1]), 0;

	E2EEffects fx = all ? E2EEffects::All() : E2EEffects();
	fx.water = true;
	if (!E2E_WriteIni(fx))
		return 1;
	E2E_SetIni("Water", "StartEnabled", off ? "0" : "1");
	E2E_SetIni("Water", "DebugView", drawsView ? "6" : "0");
	E2E_SetIni("Water", "Caustics", caustics ? "1.00" : "0.00");
	E2E_SetIni("Water", "ScreenSpaceReflections", ssr ? "1.00" : "0.00");
	char res[8];
	snprintf(res, sizeof(res), "%u", divisor);
	E2E_SetIni("Water", "ReflectionResolution", res);
	snprintf(res, sizeof(res), "%u", causticsDivisor);
	E2E_SetIni("Water", "CausticsResolution", res);
	E2E_SetIni("Water", "WaveDepth", relief ? "1.00" : "0.00");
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
	if (mode == "onetarget" || mode == "halfonetarget")
	{
		MockExport<PFN_MockSetRenderTargetCount>("MockSetRenderTargetCount")(1);
		ssr = mode == "halfonetarget";
	}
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
		const bool lowCaustics = caustics && causticsDivisor > 1, lowSsr = ssr && divisor > 1;
		const bool bed = (caustics && !lowCaustics) || relief; // they share a target
		MockLog& L = *g.log;
		int tiles = 0;
		int splats = 0, filters = 0, beds = 0;
		for (size_t i = t.opaque; i < t.water; i++)
		{
			const char* n = E2E_PassName(L.draws[i]);
			tiles += n && !strcmp(n, "water-waves");
			splats += n && !strcmp(n, "caustics-splat");
			filters += n && !strcmp(n, "caustics-filter");
			beds += n && !strncmp(n, "pre-", 4);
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
		const int chunks = (water::kCausticGrid + 2 * water::kCausticMargin) / water::CausticPatternDivisor((int)causticsDivisor) / water::kCausticChunk;
		CHECK(splats == (expectTiles && caustics ? water::kCausticDepths * chunks * chunks : 0), "%s: %d draws of the caustics' grid", what, splats);
		CHECK(filters == (expectTiles && caustics ? 4 : 0), "%s: %d caustics filter passes (4 mock mip levels)", what, filters);
		const bool pre = (bed || ssr || lowCaustics) && !drawsView;
		const int passes = !pre ? 0 : (bed || (ssr && !lowSsr)) + lowCaustics + lowSsr;
		CHECK(beds == passes, "%s: %d pre-passes before the water draw", what, beds);
		CHECK(!t.lost, "%s: the water draws left %s changed", what, t.lost ? t.lost : "");
		// The pre-pass right before each water draw, into the targets that draw reads; returns the draw's.
		auto checkPre = [&](size_t draw) {
			const MockDraw& m = L.draws[draw];
			// Reflections and caustics at a lower resolution are passes of their own, the reflections last: scaled down,
			// without the depth test, reading the relief.
			for (const bool reflections : { true, false })
			{
				const int row = reflections ? 4 : 5;
				if (!(reflections ? lowSsr : lowCaustics))
				{
					CHECK(m.c216[row][0] == 0 && m.c216[row][2] == 0, "%s: a target isn't taken as the screen's size", what);
					continue;
				}
				const UINT by = reflections ? divisor : causticsDivisor;
				const MockDraw& r = L.draws[draw - 1];
				const char* n = E2E_PassName(r);
				CHECK(n && !strcmp(n, reflections ? "pre-low-ssr" : "pre-low-caustics"), "%s: before the water draw comes %s", what, n ? n : "no pre-pass");
				IDirect3DTexture9* target = TextureOf(r.rt[0]);
				CHECK(target && target == m.tex[reflections ? 6 : 4] && !r.rt[1] && r.tex[6] != target && r.tex[4] != target, "%s: the smaller target isn't the one the water draw reads", what);
				if (!target)
					return;
				D3DSURFACE_DESC d = {};
				target->GetLevelDesc(0, &d);
				const UINT w = (g.W + by - 1) / by, h = (g.H + by - 1) / by;
				CHECK(d.Width == w && d.Height == h && d.Format == D3DFMT_A16B16G16R16F, "%s: the smaller target is %ux%u", what, d.Width, d.Height);
				CHECK(r.vp.X == m.vp.X * w / g.W && r.vp.Width == m.vp.Width * w / g.W && r.vp.Height == m.vp.Height * h / g.H && r.scissor.left == 12 / (LONG)by,
					"%s: the smaller pass's viewport is %lux%lu, its scissor from %ld", what, r.vp.Width, r.vp.Height, r.scissor.left);
				CHECK(!r.zEnable && m.zEnable && !r.alphaBlend && !r.zWrite && r.colorWrite == 0xF && !r.srgbWrite && !r.stencilWriteMask, "%s: the smaller pass's states are wrong, or left on", what);
				CHECK(bed ? r.tex[5] && r.tex[5] == m.tex[5] : !r.tex[5], "%s: the smaller pass doesn't read the relief", what);
				CHECK(r.tex[1] == m.tex[1] && r.tex[8] == g.t6 && r.tex[2] == m.tex[2] && r.tex[3] == m.tex[3], "%s: the smaller pass lacks the scene, depth or waves", what);
				CHECK(r.vs == m.vs && r.vb0 == m.vb0 && r.ib == m.ib && !memcmp(r.c216, m.c216, sizeof(r.c216)) && !memcmp(r.c255, m.c255, 16), "%s: the smaller pass draws something else", what);
				CHECK(reflections || (r.tex[4] && r.tex[15] == g.t4), "%s: the caustics' pass lacks the pattern or the shadow", what);
				CHECK(fabsf(m.c216[row][0] * w - 1) < 1e-5f && fabsf(m.c216[row][2] - (0.5f / w - 0.5f / g.W)) < 1e-8f, "%s: the smaller target's size is wrong in the constants", what);
				int fills = 0;
				for (size_t i = t.fills; i < L.fills.size(); i++)
					fills += TextureOf(L.fills[i].surf) == target && L.fills[i].colour == (reflections ? 0 : 0xFFFFFFFF);
				CHECK(fills == 1, "%s: the smaller target cleared %d times", what, fills);
				CHECK(m.colorWrite == 0xF && m.stencilWriteMask == 0x5A && m.srgbWrite, "%s: the water draw's writes weren't put back after the smaller pass", what);
				draw--; // the one before
			}
			if (!bed && (!ssr || lowSsr))
				return; // that was all
			const MockDraw& b = L.draws[draw - 1];
			const char* n = E2E_PassName(b);
			const bool both = bed && ssr && !lowSsr, fullCaustics = caustics && !lowCaustics;
			CHECK(n && !strcmp(n, fullCaustics ? (both ? "pre-pass" : "pre-caustics") : bed ? (both ? "pre-relief-ssr" : "pre-relief") : "pre-ssr"), "%s: before the water draw comes %s", what, n ? n : "no pre-pass");
			IDirect3DTexture9 *first = TextureOf(b.rt[0]), *second = TextureOf(b.rt[1]);
			CHECK(first && first == m.tex[bed ? 5 : 6], "%s: the water draw doesn't read the pre-pass's target", what);
			if (both)
				CHECK(second && second != first && second == m.tex[6], "%s: the water draw doesn't read the pre-pass's second target", what);
			else
				CHECK(!b.rt[1], "%s: the pre-pass has a second render target for one effect", what);
			CHECK(!b.rt[2] && !b.rt[3], "%s: the pre-pass has a third render target", what);
			for (IDirect3DTexture9* target : { first, second })
			{
				if (!target)
					continue;
				D3DSURFACE_DESC d = {};
				target->GetLevelDesc(0, &d);
				CHECK(d.Width == g.W && d.Height == g.H && d.Format == D3DFMT_A16B16G16R16F, "%s: a pre-pass target is %ux%u, format %d", what, d.Width, d.Height, (int)d.Format);
				for (int s = 0; s < 16; s++)
					CHECK(b.tex[s] != target, "%s: the pre-pass reads its own target (sampler %d)", what, s);
				// Cleared once in the frame, before its first pre-pass: the caustics to no change and the relief's alpha to flat, the reflections to none.
				int fills = 0;
				const D3DCOLOR clear = target == m.tex[5] ? 0x00FFFFFF : 0;
				for (size_t i = t.fills; i < L.fills.size(); i++)
					if (TextureOf(L.fills[i].surf) == target)
					{
						fills++;
						CHECK(L.fills[i].colour == clear && L.fills[i].draws > t.opaque && L.fills[i].draws < t.water, "%s: a pre-pass target cleared to %08lX, or too late",
							what, L.fills[i].colour);
					}
				CHECK(fills == 1, "%s: a pre-pass target cleared %d times", what, fills);
			}
			CHECK(b.tex[1] && b.tex[1] == m.tex[1] && b.tex[1] != g.gameTex1, "%s: the pre-pass doesn't read the scene copy", what);
			CHECK(b.tex[8] == g.t6 && b.tex[15] == g.t4 && b.tex[2] == m.tex[2] && b.tex[3] == m.tex[3], "%s: the pre-pass lacks the depth, shadow or waves", what);
			CHECK(!caustics || (b.tex[4] && b.tex[4] != b.tex[1]), "%s: the pre-pass lacks the caustics' pattern", what);
			CHECK(!b.alphaBlend && b.colorWrite == 0xF && b.colorWrite1 == 0xF && !b.zWrite && !b.srgbWrite && !b.alphaTest && !b.stencilWriteMask,
				"%s: the pre-pass's blend, write or test state is wrong", what);
			CHECK(b.vs == m.vs && b.ds == m.ds && b.zEnable == m.zEnable && b.zFunc == m.zFunc && !memcmp(b.c254, m.c254, 16) && !memcmp(b.c255, m.c255, 16) &&
					  !memcmp(&b.vp, &m.vp, sizeof(b.vp)) && !memcmp(&b.scissor, &m.scissor, sizeof(b.scissor)) && m.scissor.left == 12 && b.vb0 == m.vb0 && b.ib == m.ib,
				"%s: the pre-pass doesn't draw the mesh as the water draw does", what);
			CHECK(!memcmp(b.c200, m.c200, sizeof(b.c200)) && !memcmp(b.c216, m.c216, sizeof(b.c216)) && !memcmp(b.psConst, m.psConst, sizeof(b.psConst)), "%s: the pre-pass has other constants than the water draw", what);
			CHECK(m.colorWrite == 0xF && m.stencilWriteMask == 0x5A && m.srgbWrite, "%s: the water draw's writes weren't put back after the pre-pass", what);
			CHECK(L.draws[t.water].tex[5] == m.tex[5] && L.draws[t.water].tex[6] == m.tex[6], "%s: the water draws read different targets", what);
		};
		// TAA's mask on the water draw's second target, never the pre-pass's.
		auto checkMask = [&](const MockDraw& m) {
			const bool mask = all && t.water2; // TAA runs from the second frame
			IDirect3DTexture9* second = TextureOf(m.rt[1]);
			if (mask)
				CHECK(second && second != m.tex[5] && second != m.tex[6] && m.colorWrite1 == 0xF, "%s: TAA's water mask isn't the water draw's second target", what);
			if (!all)
				CHECK(!m.rt[1] && m.colorWrite1 == 5, "%s: the water draw has a second target without TAA", what);
			CHECK(!m.rt[2] && !m.rt[3], "%s: the water draw has a third target", what);
		};
		checkMask(w);
		// Where an effect isn't made: strength 0, and its target not there.
		CHECK((w.c200[8][0] > 0) == (ssr && pre) && (w.c200[12][0] > 0) == (caustics && pre), "%s: PS_Water's strengths are %.2f (reflections), %.2f (caustics)", what,
			w.c200[8][0], w.c200[12][0]);
		CHECK((w.c216[0][0] > 0) == (relief && pre) && (w.c216[0][1] > 0) == (relief && pre) && (w.c200[0][1] > 0) == (relief && pre), "%s: the relief's heights are x %.2f",
			what, w.c216[0][0]);
		CHECK((w.tex[5] != nullptr) == (bed && pre) && (w.tex[6] != nullptr) == (ssr && pre), "%s: a target bound that wasn't made, or not bound", what);
		if (pre)
			checkPre(t.water);
		if (pre && caustics)
		{
			bool light = true;
			for (int i = 0; i < 12; i++)
				light &= L.draws[t.water - passes].c213[i / 4][i % 4] == 0.5f + i;
			CHECK(light, "%s: the sun shadow matrix doesn't reach the pre-pass", what);
		}
		if (drawsView)
		{
			CHECK(!memcmp(w.psCode, water::kWaterDrawPs, sizeof(water::kWaterDrawPs)), "%s: the \"which water draw\" view isn't drawn", what);
			return;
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
			checkMask(w2);
			if (pre)
				checkPre(t.water2);
			CHECK(t.water2 == t.water + 1 + passes, "%s: the second water draw made new passes (copy or tiles) before it", what);
			CHECK(w2.zWrite == TRUE, "%s: the second water draw doesn't write depth", what);
		}
		const MockDraw& a = L.draws[t.after];
		CHECK(a.ps != w.ps && !IsWaterPs(a), "%s: the next game draw still has PS_Water", what);
		CHECK(a.tex[1] == g.gameTex1 && a.tex[2] == g.gameTex2 && a.tex[3] == g.gameTex3, "%s: the game's textures 1-3 weren't put back", what);
		CHECK(a.alphaBlend == TRUE && a.srcBlend == D3DBLEND_ONE && a.destBlend == D3DBLEND_SRCALPHA, "%s: the game's blend state wasn't put back", what);
		CHECK(w.vb0 == g.vb && w.ib == g.ib && a.vb0 == g.vb && a.ib == g.ib, "%s: the game's vertex or index buffer wasn't put back", what);
		CHECK(!a.rt[1] || a.rt[1] == g.s6, "%s: the next game draw has one of our targets", what);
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
	// One of the pre-pass's targets fails to create: water alone makes, in this order, its two wave tiles,
	// the scene copy, TAA's mask, the relief's and caustics' target, the caustics' slopes, scratch and pattern,
	// the reflections' target.
	const bool nolight = mode == "nolight", nohits = mode == "nohits", nopattern = mode == "nopattern";
	if (nolight || nohits || nopattern)
	{
		MockExport<PFN_MockFailRenderTargetsAfter>("MockFailRenderTargetsAfter")(nolight ? 4 : nopattern ? 7 : 8, 1);
		if (nohits)
			ssr = false;
		else
			caustics = false;
		if (nolight)
			relief = false;
	}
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

	if (nolight || nohits || nopattern)
	{
		CHECK(E2E_LogCount(nolight ? "Water relief and caustics: could not create the target" : nopattern ? "Water caustics: could not create the caustics' textures" : "Water reflections: could not create the screen-space reflections' target") == 1,
			"the failure wasn't logged once");
		CHECK(E2E_LogCount("Water disabled") == 0, "the water disabled itself");
		for (int f = 0; f < 60; f++)
			t = g.Frame(true);
		caustics = ssr = relief = true;
		checkFrame(t, true, true, "once its target could be created");
	}
	if (mode == "onetarget")
		CHECK(E2E_LogCount("one render target at a time") == 1, "no log line about the one render target");

	if (mode.empty())
	{
		// A Reset: everything of ours in video memory is released, and made again.
		const MockDraw was = g.log->draws[t.water];
		IDirect3DTexture9* const ours[] = { TextureOf(g.log->draws[t.water - 1].rt[0]), TextureOf(g.log->draws[t.water - 1].rt[1]) };
		CHECK(SUCCEEDED(g.dev->Reset(&pp)), "Reset failed");
		for (IDirect3DTexture9* o : ours)
		{
			o->AddRef();
			const ULONG left = o->Release();
			CHECK(left == 0, "a pre-pass target has %lu references left at a Reset", left);
		}
		g.Create();
		t = g.Frame(true);
		checkFrame(t, true, true, "after a Reset");
		const MockDraw& now = g.log->draws[t.water];
		CHECK(now.tex[5] != was.tex[5] && now.tex[6] != was.tex[6], "the pre-pass's targets weren't made again after a Reset");
		// A new device: its own shaders, the old ones released.
		IDirect3DPixelShader9* const prePs = g.log->draws[t.water - 1].ps;
		const PFN_MockPsRef psRef = MockExport<PFN_MockPsRef>("MockPsRef");
		CHECK(psRef(prePs) == 1, "the pre-pass's shader has %ld references", psRef(prePs));
		auto newDevice = [&]() {
			if (FAILED(d3d->CreateDevice(0, D3DDEVTYPE_HAL, g_wnd, D3DCREATE_HARDWARE_VERTEXPROCESSING, &pp, &g.dev)))
				return printf("another CreateDevice failed\n"), false;
			g.Create();
			g.dev->CreateVertexShader(scene.data(), &g.sceneVs);
			g.dev->CreateVertexShader(waterVs.data(), &g.waterVs);
			g.dev->CreatePixelShader(psCode.data(), &g.ps);
			g.dev->CreatePixelShader(waterCode.data(), &g.waterPs);
			g.dev->CreatePixelShader(transCode.data(), &g.transparentPs);
			return true;
		};
		if (!newDevice())
			return 1;
		CHECK(psRef(prePs) == 0, "the pre-pass's shader wasn't released with its device (%ld references)", psRef(prePs));
		g.Frame(false);
		t = g.Frame(true);
		checkFrame(t, true, true, "on a new device");
		// A device it can't run on: the game's own water there, ours again on the next one.
		const PFN_MockSetShaderModel shaderModel = MockExport<PFN_MockSetShaderModel>("MockSetShaderModel");
		shaderModel(2);
		if (!newDevice())
			return 1;
		shaderModel(3);
		g.Frame(false);
		t = g.Frame(true);
		int drawn = 0;
		for (size_t i = t.opaque; i <= t.water; i++)
			drawn += E2E_Effect(g.log->draws[i]) == FX_WATER;
		CHECK(drawn == 0, "%d draws of our water on a device without shader model 3", drawn);
		if (!newDevice())
			return 1;
		g.Frame(false);
		t = g.Frame(true);
		checkFrame(t, true, true, "on a new device after one it couldn't run on");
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
		// F1, 6, Enter open the menu (item 0, the water, selected); Left switches it off.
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
		E2E_SkipTime(1300); // saved a second after the last change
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
		// The next item: the wave depth.
		frameWith(VK_DOWN);
		frameWith(0);
		const float heights = g.log->draws[frameWith(0).water].c216[0][0];
		frameWith(VK_RIGHT);
		const float higher = g.log->draws[frameWith(0).water].c216[0][0];
		CHECK(fabsf(heights - 1.1f) < 1e-3f && fabsf(higher - 1.21f) < 1e-3f, "the wave depth's step took the heights from x %.3f to x %.3f", heights, higher);
		E2E_SkipTime(1300);
		frameWith(0);
		GetPrivateProfileStringA("Water.Florence", "WaveDepth", "?", v, sizeof(v), E2E_INI);
		CHECK(!strcmp(v, "1.10"), "[Water.Florence] WaveDepth is %s (expected 1.10)", v);
		// And the ripples': off as shipped.
		const float flat = g.log->draws[frameWith(0).water].c216[3][0];
		frameWith(VK_DOWN);
		frameWith(0);
		frameWith(VK_RIGHT);
		const float ripples = g.log->draws[frameWith(0).water].c216[3][0];
		CHECK(flat == 0 && fabsf(ripples - 0.121f) < 1e-3f, "the ripple depth's step took their heights from x %.3f to x %.3f", flat, ripples);
		E2E_SkipTime(1300);
		frameWith(0);
		GetPrivateProfileStringA("Water.Florence", "RippleDepth", "?", v, sizeof(v), E2E_INI);
		CHECK(!strcmp(v, "0.10"), "[Water.Florence] RippleDepth is %s (expected 0.10)", v);
		frameWith(VK_UP);
		frameWith(0);
		frameWith(VK_UP);
		frameWith(0);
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
