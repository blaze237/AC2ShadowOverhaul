// Combined end-to-end test: every effect of AC2ShadowOverhaul.asi on at once, through its one set of
// Direct3D hooks. Built as combined/AssassinsCreedIIGame.exe next to the mock d3d9.dll
// (tests/mockd3d); statically imports d3d9!Direct3DCreate9 like the game and loads
// scripts\AC2ShadowOverhaul.asi like Ultimate ASI Loader. Frames are shaped like AC2's: sun shadow
// atlas, opaque pass (scene colour + R32F z/w as RT1, two batches), the sky (viewport depth 1..1),
// a transparent draw, a bloom draw into a target of its own, then post-processing that reads the
// scene colour into the back buffer, Present.
//
// Usage: AssassinsCreedIIGame.exe <mode>
//   order    the frame order: ambient occlusion, then SSGI at the end of the opaque pass (before the
//            sky draw), the volumetrics after the sky (before the transparents), the TAA resolve
//            right before the first draw that reads the scene colour; nothing else is drawn. The
//            geometry prep AO and SSGI share runs once, before both; SSGI's radiance pass reads the
//            scene colour after the AO / contact shadow composite wrote it; contact shadows and the
//            volumetrics use the same sun
//   menus    only one menu is open at a time (shadows, SSGI, TAA, volumetrics, from the main menu), and
//            the arrows only reach that one; F1 closes everything
//            Also runs these three, each in a process of its own:
//   saving   a menu change followed at once by F5 or the menu's own "All ... effects" switch is saved
//            as the user made it, whether that switches everything off or back on; F5 leaves a group
//            that was already off in its menu off
//   noao, nocs  only AO, or only contact shadows, has Enabled=0: its settings are shown as n/a and
//            never changed or saved, the other's work
//   msaa     a multisampled scene colour and z/w target: the MSAA warning is logged, no effect draws
//            anything, and the game's draws never get TAA's jitter (c255 stays 0)
//   taa      the effects with TAA (core/scene.h): every frame, the projection terms AO, SSGI and the
//            volumetrics get (c3.xy of their passes) are the unjittered ones plus exactly the c255
//            the game's draws got that frame; the fog's noise offset (c24.w) steps through the
//            golden ratio sequence only while TAA runs, AO's (c3.zw) stays 0 and AO's blur and SSGI's
//            blend stay as without TAA; every effect pass runs with c255 = 0, no mip bias, and its own
//            vertex shader. Switched off in the F1 menu: no jitter, offsets 0, everything as without
//            TAA; switched back on: it all comes back
//   taaoff   [TAA] Enabled=0: no jitter, offsets 0, the passes as without TAA
//   noassist [TAA] AssistEffects=0: the jitter is still folded in (that is correctness), but the
//            noise offsets stay 0, the wide AO blur and SSGI's own blend stay
//   reset    a device Reset in the middle of a frame (no Present to end it) at each point of the opaque
//            pass, and one that fails first: nothing keeps a reference to the game's or our own targets,
//            and the very next frame has its AO and SSGI, on targets cleared before the pass draws
//   scissor  the game draws with a scissor rectangle of its own: after every effect's passes, and after a
//            menu drawn over the frame, it is as the game set it
//   newdevice  the game makes its device again. CreateDevice fails while the last one is in use: the
//            effects go on there, and the device has neither our depth buffer nor our textures left
//            bound. Then the game releases the last device and makes a fullscreen one, which Direct3D
//            only does once every object of the last one is gone: ours are. A throwaway device of an
//            overlay's, also one at the address of the game's released device, changes nothing
//   failed   effects that can't run on one device (its shader model, shaders it won't create) run on
//            the next
//   overlay  another overlay draws inside the original Present and EndScene, through the device's
//            vtable, and restores the state with a state block: the effects' passes are the same
//   retry    the on-screen text's font and the frame times' queries fail for a while: tried again
//            after a pause, at once after a Reset; no timestamp queries at all: not tried again until
//            there is a new device
//   refusal  a dummy AC2SSGI.asi next to the plugin: it logs the refusal and installs no hooks (the
//            message box it shows on its own thread is closed by the test, if it appears)
#include <windows.h>
#include <d3d9.h>
#include <stdio.h>
#include <string.h>
#include <math.h>
#include <string>
#include <vector>
#include "e2e_common.h"

static int g_fails = 0;
static void Check(bool ok, const char* fmt, ...)
{
	va_list a;
	va_start(a, fmt);
	printf("%s  ", ok ? "PASS" : "FAIL");
	vprintf(fmt, a);
	printf("\n");
	va_end(a);
	if (!ok)
		g_fails++;
}

// ---- Shaders like the game's (only their constant tables matter to the plugin) --------------------

struct Blob
{
	struct
	{
		void* q;
		void* a;
		ULONG(__stdcall* Release)(void*);
		void*(__stdcall* Ptr)(void*);
		SIZE_T(__stdcall* Size)(void*);
	}* vt;
};
typedef HRESULT(WINAPI* PFN_Compile)(const void*, SIZE_T, const char*, const void*, void*, const char*, const char*, UINT, UINT, Blob**, Blob**);
static std::vector<DWORD> Compile(const char* src, const char* target)
{
	static HMODULE c = LoadLibraryA("D3DCompiler_47.dll");
	auto compile = c ? (PFN_Compile)GetProcAddress(c, "D3DCompile") : nullptr;
	Blob *code = nullptr, *err = nullptr;
	if (!compile || FAILED(compile(src, strlen(src), "test", nullptr, nullptr, "main", target, 0, 0, &code, &err)))
	{
		printf("FAIL  compile failed: %s\n", err ? (const char*)err->vt->Ptr(err) : "no compiler");
		exit(1);
	}
	const DWORD* p = (const DWORD*)code->vt->Ptr(code);
	return std::vector<DWORD>(p, p + code->vt->Size(code) / 4);
}

static const char* kGameVs = R"(
float4x4 g_WorldViewProj : register(c0);
float4x4 g_World : register(c8);
float4 g_EyePosition : register(c12);
float4 g_WorldToLightProjVS[3] : register(c84);
struct VO { float4 pos : POSITION; float4 t0 : TEXCOORD0; };
VO main(float4 p : POSITION) {
	VO o;
	o.pos = mul(p, g_WorldViewProj);
	float4 w = mul(p, g_World);
	o.t0 = float4(dot(w, g_WorldToLightProjVS[0]), dot(w, g_WorldToLightProjVS[1]), dot(w, g_WorldToLightProjVS[2]), g_EyePosition.x);
	return o;
})";

static const char* kLitPs = R"(
struct SD { float3 m_Direction; float3 m_Color; float3 m_SpecularDirection; };
SD g_ShadowedDirect : register(c52);
float4 g_FogColor : register(c16);
float4 g_FogParams : register(c17);
float4 g_ShadowCascadesRangesMin : register(c64);
float4 g_ShadowCascadesRangesMax : register(c65);
float4 g_LightDirShadowBiasPerCascade : register(c72);
float4 g_ShadowFadeParams : register(c74);
float4 g_ShadowNearFar : register(c75);
float4 g_ShadowScalesX : register(c82);
float4 g_ShadowScalesY : register(c83);
float4 g_ShadowOffsetsX : register(c84);
float4 g_ShadowOffsetsY : register(c85);
float4 g_ShadowMapSize : register(c86);
float4 g_CloudUVScaleOffset : register(c115);
sampler2D g_CloudShadowSampler : register(s14);
sampler2D g_ShadowSampler : register(s15);
struct PO { float4 c0 : COLOR0; float4 c1 : COLOR1; };
PO main(float4 t : TEXCOORD0) {
	float4 s = tex2D(g_ShadowSampler, t.xy * g_ShadowScalesX.xy + g_ShadowOffsetsX.xy + t.zw * g_ShadowScalesY.xy + g_ShadowOffsetsY.xy);
	s += tex2D(g_CloudShadowSampler, t.xy * g_CloudUVScaleOffset.xy + g_CloudUVScaleOffset.zw);
	float4 acc = g_FogColor + g_FogParams + g_ShadowCascadesRangesMin * t.x + g_ShadowCascadesRangesMax * t.y + g_LightDirShadowBiasPerCascade * t.z +
		g_ShadowFadeParams * t.w + g_ShadowNearFar + g_ShadowMapSize;
	acc.xyz += g_ShadowedDirect.m_Direction * g_ShadowedDirect.m_Color;
	PO o;
	o.c0 = acc * s;
	o.c1 = t.z / t.w;
	return o;
})";
static const char* kOtherPs = "float4 k : register(c0); float4 main(float4 t : TEXCOORD0) : COLOR { return t * k; }";
static const char* kCasterPs = "float4 main(float4 t : TEXCOORD0) : COLOR { return t.z; }";

// ---- Camera (as tests/vol/e2e_test.cpp: the sun is high, the camera looks up towards it) -------------

struct V3
{
	float x, y, z;
};
static V3 Cross(V3 a, V3 b) { return { a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x }; }
static float Dot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
static V3 Norm(V3 a)
{
	float l = sqrtf(Dot(a, a));
	return { a.x / l, a.y / l, a.z / l };
}
static void Mul(const float a[16], const float b[16], float out[16])
{
	for (int r = 0; r < 4; r++)
		for (int c = 0; c < 4; c++)
		{
			double s = 0;
			for (int k = 0; k < 4; k++)
				s += (double)a[r * 4 + k] * b[k * 4 + c];
			out[r * 4 + c] = (float)s;
		}
}

// ---- The game ------------------------------------------------------------------------------------

struct Game
{
	IDirect3DDevice9* dev = nullptr;
	MockLog* log = nullptr;
	UINT W = 640, H = 360;
	bool fullscreen = false;
	bool keepState = false; // sets its vertex shader once, and ends and begins the scene with everything set for a draw
	float vp[16] = {}, world[16] = {};
	IDirect3DSurface9* sceneDs = nullptr;
	bool msaa = false; // the scene is drawn into multisampled targets and resolved with StretchRect
	IDirect3DTexture9 *sceneTex = nullptr, *zwTex = nullptr, *atlasTex = nullptr, *cloudTex = nullptr, *bloomTex = nullptr;
	IDirect3DSurface9 *sceneSurf = nullptr, *zwSurf = nullptr, *atlas = nullptr, *bloom = nullptr, *bb = nullptr;
	IDirect3DSurface9 *scene = nullptr, *zw = nullptr; // the targets the opaque pass draws into
	IDirect3DVertexShader9* gameVs = nullptr;
	IDirect3DPixelShader9 *litPs = nullptr, *skyPs = nullptr, *transPs = nullptr, *bloomPs = nullptr, *postPs = nullptr, *casterPs = nullptr;

	// Where Frame() stops, without a Present (a Reset comes in the middle of the frame).
	enum Stop
	{
		WHOLE,
		BOUND,   // the z/w target is bound for the first batch, nothing drawn with it
		IN_PASS, // drawing the second batch
		ENDED,   // the pass's last batch is over, nothing drawn after it
		AFTER,   // the sky is drawn
	};
	Stop stop = WHOLE;
	// A scissor rectangle set after each render target (which resets it), another each time.
	bool scissor = false;
	RECT clip = {};
	std::vector<std::pair<size_t, RECT>> clipped; // the last frame's draws and the rectangle in force
	void Clip()
	{
		if (!scissor)
			return;
		clip = { clip.left % 50 + 7, clip.top % 50 + 9, clip.left % 50 + 107, clip.top % 50 + 89 };
		dev->SetScissorRect(&clip);
	}

	// Indices (in the draw log) of the game's draws in the last frame.
	struct Tags
	{
		size_t begin, shadow, firstOpaque, lastOpaque, sky, trans, bloom, post, end;
		// Surface GetDesc / GetContainer calls while the second batch binds the z/w target again.
		int rebindDescs, rebindContainers;
	};

	D3DPRESENT_PARAMETERS pp = {};
	bool Create()
	{
		IDirect3D9* d3d = Direct3DCreate9(D3D_SDK_VERSION);
		pp.BackBufferWidth = W;
		pp.BackBufferHeight = H;
		pp.BackBufferFormat = D3DFMT_X8R8G8B8;
		pp.Windowed = !fullscreen;
		pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
		pp.EnableAutoDepthStencil = TRUE;
		pp.AutoDepthStencilFormat = D3DFMT_D24S8;
		if (!d3d || FAILED(d3d->CreateDevice(0, D3DDEVTYPE_HAL, g_wnd, D3DCREATE_HARDWARE_VERTEXPROCESSING, &pp, &dev)) || !dev)
			return false;
		PFN_MockGetLog getLog = MockExport<PFN_MockGetLog>("MockGetLog");
		log = getLog ? getLog() : nullptr;
		if (!log)
			return false;
		MakeTargets();

		auto vsCode = Compile(kGameVs, "vs_3_0");
		auto litCode = Compile(kLitPs, "ps_3_0");
		auto otherCode = Compile(kOtherPs, "ps_3_0");
		auto casterCode = Compile(kCasterPs, "ps_3_0");
		dev->CreateVertexShader(vsCode.data(), &gameVs);
		dev->CreatePixelShader(litCode.data(), &litPs);
		dev->CreatePixelShader(otherCode.data(), &skyPs);
		dev->CreatePixelShader(otherCode.data(), &transPs);
		dev->CreatePixelShader(otherCode.data(), &bloomPs);
		dev->CreatePixelShader(otherCode.data(), &postPs);
		dev->CreatePixelShader(casterCode.data(), &casterPs);
		SetConstants();
		return true;
	}

	void MakeTargets()
	{
		dev->CreateTexture(W, H, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A16B16G16R16F, D3DPOOL_DEFAULT, &sceneTex, nullptr);
		dev->CreateTexture(W, H, 1, D3DUSAGE_RENDERTARGET, D3DFMT_R32F, D3DPOOL_DEFAULT, &zwTex, nullptr);
		dev->CreateTexture(4096, 1024, 1, D3DUSAGE_RENDERTARGET, D3DFMT_R32F, D3DPOOL_DEFAULT, &atlasTex, nullptr);
		dev->CreateTexture(256, 256, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &cloudTex, nullptr);
		dev->CreateTexture(W / 2, H / 2, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A16B16G16R16F, D3DPOOL_DEFAULT, &bloomTex, nullptr);
		dev->CreateDepthStencilSurface(W, H, D3DFMT_D24S8, D3DMULTISAMPLE_NONE, 0, FALSE, &sceneDs, nullptr);
		sceneTex->GetSurfaceLevel(0, &sceneSurf);
		zwTex->GetSurfaceLevel(0, &zwSurf);
		atlasTex->GetSurfaceLevel(0, &atlas);
		bloomTex->GetSurfaceLevel(0, &bloom);
		dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb);
		scene = sceneSurf;
		zw = zwSurf;
		if (msaa)
		{
			dev->CreateRenderTarget(W, H, D3DFMT_A16B16G16R16F, D3DMULTISAMPLE_4_SAMPLES, 0, FALSE, &scene, nullptr);
			dev->CreateRenderTarget(W, H, D3DFMT_R32F, D3DMULTISAMPLE_4_SAMPLES, 0, FALSE, &zw, nullptr);
		}
	}

	void SetConstants() // a Reset clears them
	{
		const float nearZ = 0.1f, farZ = 1779.0f;
		const float A = farZ / (farZ - nearZ), B = -nearZ * farZ / (farZ - nearZ), P00 = 1.317f, P11 = 1.317f * 16.0f / 9.0f;
		const V3 eye = { 93.5417f, 211.7695f, 15.05303f };
		const V3 sunRaw = { -0.2789036f, -0.434417f, 0.856443f };
		const V3 sun = Norm(sunRaw);
		V3 flat = Norm(V3{ sun.x, sun.y, 0 });
		const float pitch = 0.75f;
		const V3 f = { flat.x * cosf(pitch), flat.y * cosf(pitch), sinf(pitch) };
		const V3 r = Norm(Cross(f, V3{ 0, 0, 1 }));
		const V3 u = Cross(r, f);
		const float view[16] = { r.x, r.y, r.z, -Dot(r, eye), u.x, u.y, u.z, -Dot(u, eye), f.x, f.y, f.z, -Dot(f, eye), 0, 0, 0, 1 };
		const float proj[16] = { P00, 0, 0, 0, 0, P11, 0, 0, 0, 0, A, B, 0, 0, 1, 0 };
		const float worldM[16] = { 0, -1, 0, 94.9995f, 1, 0, 0, 207.0036f, 0, 0, 1, 11.99986f, 0, 0, 0, 1 };
		float wvp[16];
		memcpy(world, worldM, sizeof(world));
		Mul(proj, view, vp);
		Mul(vp, world, wvp);
		const float light[12] = { 0.8418254f, -0.5397499f, 0, 32.35132f, 0.4623303f, 0.7210772f, 0.516041f, -200.695f, -0.2785331f, -0.4344164f,
			0.8565639f, 104.8968f };
		const float eyeC[4] = { eye.x, eye.y, eye.z, 0 };
		dev->SetVertexShaderConstantF(0, wvp, 4);
		dev->SetVertexShaderConstantF(8, world, 4);
		dev->SetVertexShaderConstantF(12, eyeC, 1);
		dev->SetVertexShaderConstantF(84, light, 3);
		const float sunC[8] = { sunRaw.x, sunRaw.y, sunRaw.z, 0, 1.317883f, 1.111156f, 0.8398271f, 0 };
		const float fogColor[4] = { 0.549f, 0.592f, 0.647f, 1 }, fogParams[4] = { 10.94f, 0.0101f, 0.596f, 0 };
		const float rMin[4] = { 384, 96, 24, 0 }, rMax[4] = { 2400, 384, 96, 24 };
		const float bias[4] = { -0.00033f, -5.6e-05f, -1.25e-05f, -2.8e-06f }, fade[4] = { -2220, 0.005747f, 0, 0 },
					nearFar[4] = { -0.0002777778f, 0.3333333f, 0, 0 };
		const float scX[4] = { 5.198e-05f, 0.000325f, 0.0013f, 0.0052f }, scY[4] = { -0.000208f, -0.0013f, -0.0052f, -0.0208f };
		const float ofX[4] = { 0.125f, 0.375f, 0.625f, 0.875f }, ofY[4] = { 0.5f, 0.5f, 0.5f, 0.5f }, mapSize[4] = { 4096, 1024, 0, 0 };
		const float cloudUV[4] = { 0.001f, 0.001f, 0.25f, 0.5f };
		dev->SetPixelShaderConstantF(52, sunC, 2);
		dev->SetPixelShaderConstantF(16, fogColor, 1);
		dev->SetPixelShaderConstantF(17, fogParams, 1);
		dev->SetPixelShaderConstantF(64, rMin, 1);
		dev->SetPixelShaderConstantF(65, rMax, 1);
		dev->SetPixelShaderConstantF(72, bias, 1);
		dev->SetPixelShaderConstantF(74, fade, 1);
		dev->SetPixelShaderConstantF(75, nearFar, 1);
		dev->SetPixelShaderConstantF(82, scX, 1);
		dev->SetPixelShaderConstantF(83, scY, 1);
		dev->SetPixelShaderConstantF(84, ofX, 1);
		dev->SetPixelShaderConstantF(85, ofY, 1);
		dev->SetPixelShaderConstantF(86, mapSize, 1);
		dev->SetPixelShaderConstantF(115, cloudUV, 1);
	}

	// Lets go of everything it made, then of the device; returns the references that has left.
	LONG Destroy()
	{
		dev->SetVertexShader(nullptr);
		dev->SetPixelShader(nullptr);
		for (IUnknown* u : { (IUnknown*)sceneTex, (IUnknown*)zwTex, (IUnknown*)atlasTex, (IUnknown*)cloudTex, (IUnknown*)bloomTex, (IUnknown*)sceneSurf,
				 (IUnknown*)zwSurf, (IUnknown*)atlas, (IUnknown*)bloom, (IUnknown*)bb, (IUnknown*)sceneDs, (IUnknown*)gameVs, (IUnknown*)litPs,
				 (IUnknown*)skyPs, (IUnknown*)transPs, (IUnknown*)bloomPs, (IUnknown*)postPs, (IUnknown*)casterPs })
			u->Release();
		return (LONG)dev->Release();
	}

	// The camera a step to the side (still, there is no motion blur).
	void Step()
	{
		for (int r = 0; r < 4; r++)
			vp[r * 4 + 3] -= vp[r * 4] * 0.05f;
		float wvp[16];
		Mul(vp, world, wvp);
		dev->SetVertexShaderConstantF(0, wvp, 4);
	}

	bool vsSet = false;
	Tags Frame()
	{
		Tags t = {};
		auto draw = [&]() {
			dev->DrawIndexedPrimitive(D3DPT_TRIANGLELIST, 0, 0, 3, 0, 1);
			if (scissor)
				clipped.push_back({ log->draws.size() - 1, clip });
			return log->draws.size() - 1; // the game's draw comes after any passes the hooks run before it
		};
		clipped.clear();
		if (scissor)
			dev->SetRenderState(D3DRS_SCISSORTESTENABLE, TRUE);
		t.begin = log->draws.size();
		dev->BeginScene();
		if (!keepState || !vsSet)
			dev->SetVertexShader(gameVs);
		vsSet = true;
		// Sun shadow atlas.
		dev->SetRenderTarget(0, atlas);
		Clip();
		dev->SetPixelShader(casterPs);
		t.shadow = draw();
		// Opaque pass in two batches.
		dev->SetRenderTarget(0, scene);
		D3DVIEWPORT9 vpScene = { 0, 0, W, H, 0.0f, 0.9999f };
		dev->SetViewport(&vpScene);
		Clip();
		dev->SetTexture(14, cloudTex);
		dev->SetTexture(15, atlasTex);
		dev->SetRenderTarget(1, zw);
		if (stop == BOUND)
			return t;
		dev->SetPixelShader(litPs);
		if (keepState)
		{
			dev->EndScene();
			dev->BeginScene();
		}
		t.firstOpaque = draw();
		for (int i = 0; i < 2; i++)
			draw();
		dev->SetRenderTarget(1, nullptr);
		const int descs = log->surfaceGetDescs, containers = log->surfaceGetContainers;
		dev->SetRenderTarget(1, zw);
		t.rebindDescs = log->surfaceGetDescs - descs;
		t.rebindContainers = log->surfaceGetContainers - containers;
		dev->SetPixelShader(litPs);
		t.lastOpaque = draw();
		if (stop == IN_PASS)
			return t;
		dev->SetRenderTarget(1, nullptr);
		if (stop == ENDED)
			return t;
		// Sky.
		D3DVIEWPORT9 vpSky = { 0, 0, W, H, 1.0f, 1.0f };
		dev->SetViewport(&vpSky);
		dev->SetPixelShader(skyPs);
		t.sky = draw();
		if (stop == AFTER)
			return t;
		// Transparents.
		dev->SetViewport(&vpScene);
		dev->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
		dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
		dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
		dev->SetPixelShader(transPs);
		t.trans = draw();
		dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
		if (msaa)
			dev->StretchRect(scene, nullptr, sceneSurf, nullptr, D3DTEXF_NONE); // resolve the multisampled scene
		// Bloom into a target of its own, without reading the scene colour.
		dev->SetRenderTarget(0, bloom);
		Clip();
		dev->SetPixelShader(bloomPs);
		t.bloom = draw();
		// Post-processing: the first read of the scene colour.
		dev->SetRenderTarget(0, bb);
		Clip();
		dev->SetTexture(0, sceneTex);
		dev->SetTexture(1, bloomTex);
		dev->SetPixelShader(postPs);
		t.post = draw();
		dev->SetTexture(0, nullptr);
		dev->SetTexture(1, nullptr);
		dev->EndScene();
		dev->Present(nullptr, nullptr, nullptr, nullptr);
		t.end = log->draws.size();
		return t;
	}
};

// `ini` (section, key, value triples, nullptr-terminated) is written over the shipped settings.
static bool Setup(Game& g, bool msaa, const char* const* ini = nullptr)
{
	if (!E2E_WriteIni(E2EEffects::All()))
		return false;
	for (; ini && ini[0]; ini += 3)
		E2E_SetIni(ini[0], ini[1], ini[2]);
	if (!E2E_LoadPlugin())
		return false;
	g.msaa = msaa;
	if (!g.Create())
	{
		printf("FAIL  could not create the (mock) device\n");
		return false;
	}
	return true;
}

// ---- order ---------------------------------------------------------------------------------------

static int TestOrder()
{
	Game g;
	if (!Setup(g, false))
		return 1;
	Game::Tags t = {};
	for (int i = 0; i < 4; i++)
		t = g.Frame();
	const MockLog& L = *g.log;

	// Where each effect drew in the last frame.
	std::vector<size_t> at[FX_COUNT];
	std::string sequence;
	for (size_t i = t.begin; i < t.end; i++)
	{
		E2EEffect e = E2E_Effect(L.draws[i]);
		at[e].push_back(i);
		if (e != FX_NONE)
			sequence += std::string(sequence.empty() ? "" : " ") + E2E_PassName(L.draws[i]);
	}
	printf("last frame: %zu draws; opaque %zu-%zu, sky %zu, transparent %zu, bloom %zu, post %zu\n", t.end - t.begin, t.firstOpaque - t.begin,
		t.lastOpaque - t.begin, t.sky - t.begin, t.trans - t.begin, t.bloom - t.begin, t.post - t.begin);
	printf("passes: %s\n", sequence.c_str());
	auto between = [](const std::vector<size_t>& v, size_t after, size_t before) {
		bool ok = !v.empty();
		for (size_t i : v)
			ok &= i > after && i < before;
		return ok;
	};
	// The game's draws are all there, and nothing but them and the effects' passes.
	size_t game = t.end - t.begin - at[FX_SHARED].size() - at[FX_AO].size() - at[FX_SSGI].size() - at[FX_VOL].size() - at[FX_TAA].size();
	Check(game == 9, "the game's 9 draws are all there (%zu)", game);
	Check(at[FX_SHARED].size() == 1 && at[FX_AO].size() == 4 && at[FX_SSGI].size() == 7 && at[FX_VOL].size() == 7 && at[FX_TAA].size() == 2,
		"passes: shared geometry prep 1, AO 4, SSGI 7, volumetrics 7, TAA 2 (got %zu, %zu, %zu, %zu, %zu)", at[FX_SHARED].size(),
		at[FX_AO].size(), at[FX_SSGI].size(), at[FX_VOL].size(), at[FX_TAA].size());
	Check(between(at[FX_SHARED], t.lastOpaque, t.sky) && !at[FX_AO].empty() && at[FX_SHARED].front() < at[FX_AO].front(),
		"the geometry prep AO and SSGI share: once, after the opaque pass, before both");
	Check(between(at[FX_AO], t.lastOpaque, t.sky), "ambient occlusion: after the opaque pass, before the sky");
	Check(between(at[FX_SSGI], t.lastOpaque, t.sky) && !at[FX_AO].empty() && at[FX_SSGI].front() > at[FX_AO].back(),
		"SSGI: after the ambient occlusion (it traces the AO'd image), before the sky");
	Check(between(at[FX_VOL], t.sky, t.trans), "volumetrics: after the sky, before the transparents");
	Check(at[FX_TAA].size() == 2 && at[FX_TAA][0] == t.post - 2 && at[FX_TAA][1] == t.post - 1 && between(at[FX_TAA], t.bloom, t.post),
		"TAA: resolve and output right before the post draw (the first that reads the scene colour), after the bloom draw");
	// The first draw that reads the scene colour is the post draw, and every pass of every effect is
	// before it (so all of them are anti-aliased).
	size_t firstRead = t.end;
	for (size_t i = t.begin; i < t.end && firstRead == t.end; i++)
		for (IDirect3DBaseTexture9* tex : L.draws[i].tex)
			if (tex == g.sceneTex && E2E_Effect(L.draws[i]) == FX_NONE)
				firstRead = i;
	Check(firstRead == t.post, "the first game draw that reads the scene colour is the post draw (%zu)", firstRead - t.begin);
	bool allBefore = true;
	for (int e = FX_SHARED; e < FX_COUNT; e++)
		for (size_t i : at[e])
			allBefore &= i < firstRead;
	Check(allBefore, "every effect pass comes before the first read of the scene colour");
	// The game's own state at its draws after the passes.
	const MockDraw &sky = L.draws[t.sky], &trans = L.draws[t.trans], &post = L.draws[t.post];
	Check(sky.ps == g.skyPs && sky.rt[0] == g.scene && sky.rt[1] == nullptr && sky.vp.MinZ > 0.99f, "sky draw: the game's shader, targets and viewport");
	Check(trans.ps == g.transPs && trans.rt[0] == g.scene && trans.vp.MinZ == 0.0f && fabsf(trans.vp.MaxZ - 0.9999f) < 1e-6f &&
			trans.alphaBlend == TRUE && trans.srcBlend == D3DBLEND_SRCALPHA && trans.destBlend == D3DBLEND_INVSRCALPHA,
		"transparent draw: the game's shader, target, viewport and blending");
	Check(post.ps == g.postPs && post.rt[0] == g.bb && post.tex[0] == g.sceneTex && post.tex[1] == g.bloomTex && post.colorWrite == 0xF,
		"post draw: the game's shader, target, textures and colour mask");
	Check(E2E_LogCount("(MSAA) is on") == 0 && E2E_LogCount("multisampled") == 0, "no MSAA warning");
	// The game binds its z/w target again for every opaque batch: the scene tracker inspects the
	// binding once (its MSAA check: 2 GetDesc; InspectRt1: 2 GetDesc, 2 GetContainer) and AO, SSGI and
	// the volumetrics take its answer rather than each asking the surfaces again (core/scene.h).
	Check(t.rebindContainers == 2 && t.rebindDescs == 4,
		"binding the z/w target again inspects it once, not once per effect (%d GetDesc, %d GetContainer; expected 4, 2)", t.rebindDescs,
		t.rebindContainers);

	// SSGI's bounce comes from the occluded light: its radiance pass (the only SSGI pass that reads the
	// lit colour) samples the scene colour after the AO composite (AO and contact shadows) has drawn
	// into it, and nothing draws into the scene colour in between.
	{
		size_t composite = 0, radiance = 0;
		for (size_t i = t.begin; i < t.end; i++)
		{
			const char* name = E2E_PassName(L.draws[i]);
			if (name && !strcmp(name, "ao-composite") && L.draws[i].rt[0] == g.scene)
				composite = i;
			if (name && !strcmp(name, "gi-radiance"))
				radiance = i;
		}
		bool ok = composite && radiance > composite;
		bool reads = false;
		for (IDirect3DBaseTexture9* tex : radiance ? L.draws[radiance].tex : L.draws[t.begin].tex)
			reads |= radiance && tex == g.sceneTex;
		for (size_t i = composite + 1; ok && i < radiance; i++)
			ok &= L.draws[i].rt[0] != g.scene;
		Check(ok && reads, "SSGI reads the scene colour (its radiance pass) after the AO / contact shadow composite wrote it");
	}

	// One sun for everything (core/scene.h reads g_ShadowedDirect once): the contact shadows' view-space
	// direction (GTAO pass, c6) is the volumetrics' world direction (march pass, c21) seen through the
	// volumetrics' camera axes (c5-c7), and both are the game's g_ShadowedDirect, normalised.
	const MockDraw *gtao = nullptr, *march = nullptr;
	for (size_t i = t.begin; i < t.end; i++)
	{
		const char* name = E2E_PassName(L.draws[i]);
		if (name && !strcmp(name, "gtao"))
			gtao = &L.draws[i];
		if (name && !strcmp(name, "march"))
			march = &L.draws[i];
	}
	bool oneSun = gtao && march;
	if (oneSun)
	{
		const V3 sun = Norm(V3{ -0.2789036f, -0.434417f, 0.856443f }); // as Game::Create sets it
		const float* w = march->psConst[21];
		oneSun = fabsf(w[0] - sun.x) < 1e-5f && fabsf(w[1] - sun.y) < 1e-5f && fabsf(w[2] - sun.z) < 1e-5f;
		for (int k = 0; k < 3; k++)
		{
			const float* axis = march->psConst[5 + k];
			float v = axis[0] * w[0] + axis[1] * w[1] + axis[2] * w[2];
			oneSun &= fabsf(gtao->psConst[6][k] - v) < 1e-4f;
		}
		oneSun &= gtao->psConst[6][3] > 0; // contact shadows on (their length)
		printf("sun: contact shadows (view) (%.4f, %.4f, %.4f), volumetrics (world) (%.4f, %.4f, %.4f)\n", gtao->psConst[6][0],
			gtao->psConst[6][1], gtao->psConst[6][2], w[0], w[1], w[2]);
	}
	Check(oneSun, "contact shadows and volumetrics use the same sun direction (the game's g_ShadowedDirect)");
	return 0;
}

// ---- saving / noao / nocs (run by menus, each in a process of its own: they need their own ini) ----------

// A key held over one Present, then released.
static void Tap(Game& g, int vk)
{
	g_keys[vk] = true;
	g.Frame();
	g_keys[vk] = false;
	g.Frame();
}

// Opens main menu entry `entry` (closing whatever is open).
static void OpenMenu(Game& g, char entry)
{
	Tap(g, VK_F1);
	if (E2E_LogCount("Main menu shown") == E2E_LogCount("Main menu hidden"))
		Tap(g, VK_F1);
	Tap(g, entry);
	Tap(g, VK_RETURN);
}

// Longer than the menus' delay before they save.
static void WaitSaved(Game& g)
{
	E2E_SkipTime(1200);
	g.Frame();
}

static std::string IniText(const char* section, const char* key)
{
	char v[32];
	GetPrivateProfileStringA(section, key, "(none)", v, sizeof(v), E2E_INI);
	return v;
}

static void CheckIni(const char* section, const char* key, const char* expect, const char* what)
{
	std::string v = IniText(section, key);
	Check(v == expect, "%s: [%s] %s=%s (expected %s)", what, section, key, v.c_str(), expect);
}

static int PassesOf(Game& g, E2EEffect fx)
{
	Game::Tags t = g.Frame();
	return E2E_CountPasses(g.log, t.begin, t.end).n[fx];
}

// Item 1, then Up: a menu's last item ("All ... effects" in the shadow and volumetrics menus).
static void SelectAllItem(Game& g)
{
	Tap(g, '1');
	Tap(g, VK_UP);
}

static int TestSaving()
{
	// Everything starts off in the ini, so a value the user switched on differs from it and from "off".
	const char* const ini[] = { "ContactShadows", "StartEnabled", "0", "SSGI", "StartEnabled", "0", "VolumetricFog", "StartEnabled", "0", "SunShafts",
		"StartEnabled", "0", "TAA", "StartEnabled", "0", "MotionBlur", "StartEnabled", "0", "Water", "StartEnabled", "0", nullptr };
	Game g;
	if (!Setup(g, false, ini))
		return 1;
	g.Frame();

	// A change, then F5 before it is saved: the ini gets what the user set, not "off".
	const struct
	{
		char entry, item;
		int key;
		const char *section, *iniKey, *expect;
	} edits[] = {
		{ '1', '5', VK_LEFT, "SoftShadows", "FilterWidth", "3" }, // from 4
		{ '1', '6', VK_RIGHT, "AmbientOcclusion", "DebugView", "1" }, // ON -> show AO only
		{ '1', '9', VK_RIGHT, "ContactShadows", "StartEnabled", "1" },
		{ '2', '1', VK_RIGHT, "SSGI", "StartEnabled", "1" },
		{ '3', '1', VK_RIGHT, "VolumetricFog", "StartEnabled", "1" },
		{ '4', '1', VK_RIGHT, "TAA", "StartEnabled", "1" },
		{ '5', '1', VK_RIGHT, "MotionBlur", "StartEnabled", "1" },
		{ '6', '1', VK_RIGHT, "Water", "StartEnabled", "1" },
	};
	for (const auto& e : edits)
	{
		OpenMenu(g, e.entry);
		Tap(g, e.item);
		Tap(g, e.key);
		Tap(g, VK_F5);
		WaitSaved(g);
		CheckIni(e.section, e.iniKey, e.expect, "changed, then F5 at once");
		Tap(g, VK_F5);
	}
	CheckIni("AmbientOcclusion", "StartEnabled", "1", "changed, then F5 at once");
	OpenMenu(g, '1');
	Tap(g, '6');
	Tap(g, VK_LEFT); // AO: back to ON

	// In simple mode it goes no further than ON (the debug views are advanced); there it's the sixth too.
	Tap(g, VK_DELETE);
	Tap(g, '6');
	Tap(g, VK_RIGHT);
	WaitSaved(g);
	CheckIni("Menu", "AdvancedMode", "0", "Del");
	CheckIni("AmbientOcclusion", "StartEnabled", "1", "AO, Right in simple mode");
	CheckIni("AmbientOcclusion", "DebugView", "0", "AO, Right in simple mode");
	Tap(g, VK_DELETE);
	CheckIni("Menu", "AdvancedMode", "1", "Del again");

	// The same with the menus' own switches.
	Tap(g, '5');
	Tap(g, VK_LEFT);
	SelectAllItem(g);
	Tap(g, VK_LEFT);
	WaitSaved(g);
	CheckIni("SoftShadows", "FilterWidth", "2", "changed, then All shadow effects off at once");
	CheckIni("AmbientOcclusion", "StartEnabled", "1", "changed, then All shadow effects off at once");
	Tap(g, VK_RIGHT);
	OpenMenu(g, '3');
	Tap(g, '1');
	Tap(g, VK_RIGHT); // ON -> show fog only
	SelectAllItem(g);
	Tap(g, VK_LEFT);
	WaitSaved(g);
	CheckIni("VolumetricFog", "StartEnabled", "1", "changed, then All volumetric effects off at once");
	CheckIni("VolumetricFog", "DebugView", "1", "changed, then All volumetric effects off at once");

	// Changed while the switch is off, then on at once: saved as chosen, not as restored. The shafts'
	// change leaves the fog's view alone, which is off only for now.
	for (int i = 0; i < 4; i++)
		Tap(g, VK_UP);
	Tap(g, VK_RIGHT); // sun shafts ON
	SelectAllItem(g);
	Tap(g, VK_RIGHT);
	WaitSaved(g);
	CheckIni("SunShafts", "StartEnabled", "1", "changed while all volumetric effects are off");
	CheckIni("VolumetricFog", "DebugView", "1", "changed while all volumetric effects are off");
	OpenMenu(g, '1');
	Tap(g, VK_F5);
	Tap(g, '9');
	Tap(g, VK_RIGHT);
	Tap(g, VK_LEFT); // contact shadows on, then off again
	Tap(g, VK_F5);
	WaitSaved(g);
	CheckIni("ContactShadows", "StartEnabled", "0", "switched off in the menu while F5 has everything off, then F5");

	// F5 puts back what was there before it: a group already off in its menu stays off.
	const struct
	{
		char entry;
		E2EEffect fx;
		const char* name;
	} groups[] = { { '1', FX_AO, "All shadow effects" }, { '3', FX_VOL, "All volumetric effects" } };
	for (const auto& s : groups)
	{
		OpenMenu(g, s.entry);
		SelectAllItem(g);
		Check(PassesOf(g, s.fx) > 0, "%s on: it draws", s.name);
		Tap(g, VK_F5);
		Check(PassesOf(g, s.fx) == 0, "%s on, F5: off", s.name);
		Tap(g, VK_F5);
		Check(PassesOf(g, s.fx) > 0, "%s on, F5 twice: back on", s.name);
		Tap(g, VK_LEFT);
		Tap(g, VK_F5);
		Tap(g, VK_F5);
		Check(PassesOf(g, s.fx) == 0 && PassesOf(g, FX_SSGI) > 0, "%s off in the menu, F5 twice: still off (and SSGI back)", s.name);
		Tap(g, VK_F5);
		Tap(g, VK_RIGHT);
		Tap(g, VK_F5);
		Check(PassesOf(g, s.fx) > 0, "%s switched on in the menu while F5 has everything off: stays on", s.name);
	}

	// Left for the exit to save, with everything off (checked by TestMenus' process).
	E2E_SetIni("TAA", "StartEnabled", "0");
	OpenMenu(g, '4');
	Tap(g, '1');
	Tap(g, VK_RIGHT);
	Tap(g, VK_F5);
	OpenMenu(g, '4');
	Tap(g, '2');
	Tap(g, VK_LEFT); // Sharpness, changed while everything is off
	return 0;
}

// A D3DX font that keeps the text it is asked to draw: the menus as shown.
static std::string g_drawn;
// Like D3DX's, it holds a reference on its device.
struct FakeFont
{
	void** vt;
	IDirect3DDevice9* dev;
};
static int g_fontsAlive = 0, g_fontsTried = 0, g_failFonts = 0; // the next g_failFonts can't be made
static ULONG __stdcall FontRelease(void* self)
{
	FakeFont* f = (FakeFont*)self;
	f->dev->Release();
	delete f;
	g_fontsAlive--;
	return 0;
}
static HRESULT __stdcall FontOk(void*) { return S_OK; }
static HDC __stdcall FontNoDC(void*) { return nullptr; } // no glyph table: the text goes through DrawTextA, where it is seen
static INT __stdcall FontDraw(void*, void*, LPCSTR text, INT, RECT*, DWORD, D3DCOLOR)
{
	g_drawn += text;
	g_drawn += "\n";
	return 1;
}
static HRESULT WINAPI FakeCreateFont(IDirect3DDevice9* dev, INT, UINT, UINT, UINT, BOOL, DWORD, DWORD, DWORD, DWORD, LPCSTR, void** out)
{
	static void* vt[18] = {}; // ID3DXFont's: 2 Release, 8 GetDC, 14 DrawTextA, 16 OnLostDevice, 17 OnResetDevice
	vt[2] = (void*)FontRelease;
	vt[8] = (void*)FontNoDC;
	vt[14] = (void*)FontDraw;
	vt[16] = vt[17] = (void*)FontOk;
	*out = nullptr;
	g_fontsTried++;
	if (g_failFonts > 0)
	{
		g_failFonts--;
		return E_OUTOFMEMORY;
	}
	dev->AddRef();
	*out = new FakeFont{ vt, dev };
	g_fontsAlive++;
	return S_OK;
}
static FARPROC WINAPI FontGetProcAddress(HMODULE m, LPCSTR name)
{
	return (uintptr_t)name > 0xFFFF && !strcmp(name, "D3DXCreateFontA") ? (FARPROC)FakeCreateFont : GetProcAddress(m, name);
}

// Only one of AO and contact shadows has Enabled=0: its settings are n/a, and never changed or saved;
// the other's work.
static int TestDisabled(bool ao)
{
	const char* const ini[] = { "AmbientOcclusion", "Enabled", ao ? "0" : "1", "ContactShadows", "Enabled", ao ? "1" : "0", "AmbientOcclusion",
		"Radius", "2.50", "AmbientOcclusion", "Strength", "0.75", "AmbientOcclusion", "DebugView", ao ? "3" : "0", "ContactShadows", "Length", "1.5",
		"ContactShadows", "Strength", "0.7", nullptr };
	Game g;
	if (!Setup(g, false, ini))
		return 1;
	E2E_PatchImport(GetModuleHandleA("AC2ShadowOverhaul.asi"), "GetProcAddress", (void*)FontGetProcAddress);
	g.Frame();
	OpenMenu(g, '1');
	g_drawn.clear();
	g.Frame();
	const char* const names[6] = { "Ambient occlusion", "AO radius", "AO strength", "Contact shadows", "Contact shadow length", "Contact shadow strength" };
	const int off = ao ? 0 : 3;
	int na = 0, shown = 0;
	for (int i = 0; i < 6; i++)
	{
		const bool isNa = g_drawn.find(std::string(names[i]) + "   n/a (Enabled=0)\n") != std::string::npos;
		if (i >= off && i < off + 3)
			na += isNa;
		else
			shown += !isNa && g_drawn.find(std::string(names[i]) + "   ") != std::string::npos;
	}
	Check(na == 3 && shown == 3, "%s disabled in the ini: its 3 settings are shown as n/a (%d), the other effect's not (%d)", names[off], na, shown);

	const int before = E2E_LogCount("Menu: ");
	Tap(g, ao ? '6' : '9');
	for (int i = 0; i < 3; i++)
	{
		Tap(g, VK_RIGHT);
		Tap(g, VK_LEFT);
		Tap(g, VK_LEFT);
		Tap(g, VK_DOWN);
	}
	WaitSaved(g);
	Check(E2E_LogCount("Menu: ") == before, "Left / Right on them change and save nothing (%d menu lines)", E2E_LogCount("Menu: ") - before);
	const char* what = "the disabled effect's setting is left alone";
	if (ao)
	{
		CheckIni("AmbientOcclusion", "StartEnabled", "1", what);
		CheckIni("AmbientOcclusion", "DebugView", "3", what);
		CheckIni("AmbientOcclusion", "Radius", "2.50", what);
		CheckIni("AmbientOcclusion", "Strength", "0.75", what);
		Tap(g, '9');
		Tap(g, VK_LEFT);
		WaitSaved(g);
		CheckIni("ContactShadows", "StartEnabled", "0", "contact shadows still switch");
		return 0;
	}
	CheckIni("ContactShadows", "StartEnabled", "1", what);
	CheckIni("ContactShadows", "Length", "1.5", what);
	CheckIni("ContactShadows", "Strength", "0.7", what);
	// AO's debug views all work without contact shadows.
	Tap(g, '6');
	for (const char* view : { "show AO only", "show indirect light", "show contact shadows only", "show sun light" })
	{
		Tap(g, VK_RIGHT);
		Check(E2E_LogCount((std::string("Menu: Ambient occlusion = ") + view).c_str()) == 1, "AO debug view: %s", view);
	}
	WaitSaved(g);
	CheckIni("AmbientOcclusion", "StartEnabled", "1", "AO's own mode is saved");
	CheckIni("AmbientOcclusion", "DebugView", "4", "AO's own mode is saved");
	return 0;
}

// Runs this test program in another mode and waits; its checks count as one here.
static void RunMode(const char* mode)
{
	char cmd[MAX_PATH + 32], exe[MAX_PATH];
	GetModuleFileNameA(nullptr, exe, MAX_PATH);
	snprintf(cmd, sizeof(cmd), "\"%s\" %s", exe, mode);
	STARTUPINFOA si = {};
	si.cb = sizeof(si);
	PROCESS_INFORMATION pi = {};
	DWORD code = 1;
	if (CreateProcessA(exe, cmd, nullptr, nullptr, TRUE, 0, nullptr, nullptr, &si, &pi))
	{
		WaitForSingleObject(pi.hProcess, INFINITE);
		GetExitCodeProcess(pi.hProcess, &code);
		CloseHandle(pi.hThread);
		CloseHandle(pi.hProcess);
	}
	Check(code == 0, "mode %s passed (exit status %lu)", mode, code);
}

// ---- menus ---------------------------------------------------------------------------------------

static int TestMenus()
{
	RunMode("noao");
	RunMode("nocs");
	RunMode("saving");
	CheckIni("TAA", "StartEnabled", "1", "the game closed while F5 has everything off");
	CheckIni("TAA", "Sharpness", "0.45", "changed while F5 has everything off, then the game closed");

	Game g;
	if (!Setup(g, false))
		return 1;
	g.Frame();
	// Hold a key until the log has one more `expect` line (keys are polled at Present), release it.
	auto press = [&](int vk, const char* expect) {
		int before = expect ? E2E_LogCount(expect) : 0;
		g_keys[vk] = true;
		g.Frame();
		for (int i = 0; i < 20 && expect && E2E_LogCount(expect) == before; i++)
			g.Frame();
		g_keys[vk] = false;
		g.Frame();
		g.Frame();
		return !expect || E2E_LogCount(expect) == before + 1;
	};
	// Main menu entries: 1 shadows, 2 SSGI, 3 volumetrics, 4 TAA, 5 motion blur, 6 water.
	struct Menu
	{
		char entry;
		const char *shown, *hidden;
	} const shadows = { '1', "Shadow menu shown", "Shadow menu hidden" }, ssgi = { '2', "SSGI menu shown", "SSGI menu hidden" },
			vol = { '3', "Volumetrics menu shown", "Volumetrics menu hidden" }, taa = { '4', "TAA menu shown", "TAA menu hidden" };
	// From the main menu's list: select the entry, Enter.
	auto open = [&](const Menu& m) { return press(m.entry, nullptr) && press(VK_RETURN, m.shown); };

	Check(press(VK_F1, "Main menu shown"), "F1 shows the main menu");
	Check(open(shadows), "1, Enter opens the shadow menu");
	Check(press('0', shadows.hidden), "0 goes back from the shadow menu");
	Check(open(ssgi), "2, Enter opens the SSGI menu");
	// The arrows reach the SSGI menu only: one setting changes ("2 Debug view"), nothing else.
	int changes = E2E_LogCount("Menu: ");
	press(VK_DOWN, nullptr);
	bool changed = press(VK_RIGHT, "Menu: Debug view = GI light");
	Check(changed && E2E_LogCount("Menu: ") == changes + 1, "Down, Right: only the SSGI menu reacts (%d menu lines, expected 1)",
		E2E_LogCount("Menu: ") - changes);
	press(VK_LEFT, "Menu: Debug view = off");
	Check(press('0', ssgi.hidden), "0 goes back from the SSGI menu");
	Check(open(taa) && press('0', taa.hidden), "4, Enter opens the TAA menu; 0 back");
	Check(open(vol), "3, Enter opens the volumetrics menu");
	Check(press(VK_F1, vol.hidden) && E2E_LogCount("Main menu hidden") == 1, "F1 closes everything from the volumetrics menu");
	// With every menu closed the arrows do nothing.
	changes = E2E_LogCount("Menu: ");
	press(VK_RIGHT, nullptr);
	Check(E2E_LogCount("Menu: ") == changes, "all menus closed: the arrows do nothing");
	return 0;
}

// ---- msaa ----------------------------------------------------------------------------------------

static int TestMsaa()
{
	Game g;
	if (!Setup(g, true))
		return 1;
	size_t first = g.log->draws.size();
	for (int i = 0; i < 4; i++)
		g.Frame();
	E2EPassCount c = E2E_CountPasses(g.log, first, g.log->draws.size());
	std::string log = E2E_Log();
	size_t at = log.find("In-game anti-aliasing (MSAA) is on, so these are off: ");
	std::string line = at == std::string::npos ? "" : log.substr(at, log.find('\n', at) - at);
	printf("log: %s\n", line.empty() ? "(no MSAA line)" : line.c_str());
	Check(!line.empty(), "the MSAA warning is logged");
	bool all = true;
	for (const char* name : { "ambient occlusion", "contact shadows", "SSGI", "volumetric fog", "sun shafts", "TAA" })
		all &= line.find(name) != std::string::npos;
	Check(all, "it names every effect that is on (AO, contact shadows, SSGI, fog, shafts, TAA)");
	Check(c.Effects() == 0, "no effect passes (AO %d, SSGI %d, volumetrics %d, TAA %d)", c.n[FX_AO], c.n[FX_SSGI], c.n[FX_VOL], c.n[FX_TAA]);
	bool still = true;
	for (size_t i = first; i < g.log->draws.size(); i++)
		still &= g.log->draws[i].c255[0] == 0 && g.log->draws[i].c255[1] == 0;
	Check(still, "the game's draws never get TAA's jitter (c255 = 0 throughout)");
	return 0;
}

// ---- taa / taaoff / noassist -------------------------------------------------------------------------

// What one frame's draws and passes got (copies: the mock's draw log grows and moves).
struct TaaFrame
{
	float c255[2] = {};             // at the first opaque draw
	bool sceneSame = true;          // every scene draw (opaque, sky, transparent) got that c255
	MockDraw draws[4] = {};         // the GTAO, march, SSGI trace and SSGI temporal passes
	const MockDraw *gtao = nullptr, *march = nullptr, *trace = nullptr, *temporal = nullptr; // into draws[], if seen
	TaaFrame() = default;
	TaaFrame(const TaaFrame& o) { *this = o; }
	TaaFrame& operator=(const TaaFrame& o)
	{
		memcpy(c255, o.c255, sizeof(c255));
		sceneSame = o.sceneSame;
		memcpy(draws, o.draws, sizeof(draws));
		const MockDraw* const* from[4] = { &o.gtao, &o.march, &o.trace, &o.temporal };
		const MockDraw** to[4] = { &gtao, &march, &trace, &temporal };
		for (int k = 0; k < 4; k++)
			*to[k] = *from[k] ? &draws[k] : nullptr;
		aoBlur = o.aoBlur;
		passesClean = o.passesClean;
		gameBias = o.gameBias;
		taaPasses = o.taaPasses;
		return *this;
	}
	const char* aoBlur = nullptr;   // which AO blur ran
	bool passesClean = true;        // every effect pass: c255 = 0, sampler 0's mip bias 0, not the game's vertex shader
	float gameBias = 0;             // sampler 0's mip bias at the first opaque draw
	int taaPasses = 0;
};

static float BiasOf(DWORD v)
{
	float f;
	memcpy(&f, &v, 4);
	return f;
}

static TaaFrame Inspect(const Game& g, const Game::Tags& t)
{
	const MockLog& L = *g.log;
	TaaFrame f;
	const MockDraw& opaque = L.draws[t.firstOpaque];
	f.c255[0] = opaque.c255[0];
	f.c255[1] = opaque.c255[1];
	f.gameBias = BiasOf(opaque.lodBias0);
	for (size_t i : { t.firstOpaque, t.lastOpaque, t.sky, t.trans })
		f.sceneSame &= L.draws[i].c255[0] == f.c255[0] && L.draws[i].c255[1] == f.c255[1];
	for (size_t i = t.begin; i < t.end; i++)
	{
		const MockDraw& d = L.draws[i];
		const char* name = E2E_PassName(d);
		if (!name)
			continue;
		f.passesClean &= d.c255[0] == 0 && d.c255[1] == 0 && d.c255[2] == 0 && d.c255[3] == 0 && BiasOf(d.lodBias0) == 0.0f && d.vs != g.gameVs;
		const char* const kept[4] = { "gtao", "march", "gi-trace-quarter", "gi-temporal" };
		const MockDraw** slot[4] = { &f.gtao, &f.march, &f.trace, &f.temporal };
		for (int k = 0; k < 4; k++)
			if (!strcmp(name, kept[k]))
			{
				f.draws[k] = d;
				*slot[k] = &f.draws[k];
			}
		else if (!f.aoBlur && !strncmp(name, "ao-blur", 7))
			f.aoBlur = name;
		f.taaPasses += E2E_Effect(d) == FX_TAA;
	}
	return f;
}

// (b - a) mod 1 is `step` (mod 1): consecutive terms of the sequence n * step mod 1.
static bool NextInSequence(float a, float b, double step)
{
	double d = (double)b - a - step;
	d -= floor(d);
	return d < 1e-4 || d > 1 - 1e-4;
}

static const double kGolden = 0.6180339887498949;

// The frames f (indices into `fr`, f > 0) with everything as with TAA running and assisting.
static void CheckAssisted(const std::vector<TaaFrame>& fr, size_t from, const char* what)
{
	bool jitter = true, folded = true, aoSeq = true, fogSeq = true, blur = true, blend = true, clean = true, bias = true, complete = true;
	float worst = 0;
	for (size_t f = from; f < fr.size(); f++)
	{
		const TaaFrame& a = fr[f];
		const TaaFrame& p = fr[f - 1];
		complete &= a.gtao && a.march && a.trace && a.temporal && a.aoBlur && p.gtao && p.march && a.taaPasses == 2;
		if (!complete)
			break;
		jitter &= (a.c255[0] != 0 || a.c255[1] != 0) && a.sceneSame && (a.c255[0] != p.c255[0] || a.c255[1] != p.c255[1]);
		for (const MockDraw* d : { a.gtao, a.march, a.trace })
			for (int k = 0; k < 2; k++)
				worst = fmaxf(worst, fabsf(d->psConst[3][k] - a.c255[k]));
		aoSeq &= a.gtao->psConst[3][2] == 0.0f && a.gtao->psConst[3][3] == 0.0f;
		fogSeq &= NextInSequence(p.march->psConst[24][3], a.march->psConst[24][3], kGolden);
		blur &= !strcmp(a.aoBlur, "ao-blur");
		blend &= a.temporal->psConst[9][0] == 0.1f && a.temporal->psConst[9][3] == 1.0f / 0.1f;
		clean &= a.passesClean;
		bias &= a.gameBias == -0.5f;
	}
	folded = worst < 2e-6f; // the game's camera here is centred: P02 = P12 = 0 up to the float matrices' rounding
	Check(complete, "%s: every frame has the AO, SSGI, volumetrics and TAA passes", what);
	Check(jitter, "%s: the game's scene draws get TAA's jitter, the same in all of a frame's draws, a new one each frame", what);
	Check(folded, "%s: AO, SSGI and the volumetrics get P02 / P12 = the unjittered ones + the c255 the game's draws got that frame "
				  "(worst difference %.2g)",
		what, worst);
	Check(aoSeq, "%s: AO's noise offsets (c3.zw) stay 0 (TAA can't follow moving characters)", what);
	Check(fogSeq, "%s: the fog's noise offset (c24.w) steps through the golden ratio sequence frame by frame", what);
	Check(blur, "%s: AO keeps its normal blur", what);
	Check(blend, "%s: SSGI's minimum temporal blend stays the ini's (0.1)", what);
	Check(bias, "%s: the game's scene draws get TAA's mip bias (-0.5)", what);
	Check(clean, "%s: every effect pass draws with c255 = 0, no mip bias on sampler 0, and its own vertex shader", what);
}

// Frames [from, end) as without TAA. `jitterFolded`: the jitter is still there and folded in (AssistEffects=0).
static void CheckUnassisted(const std::vector<TaaFrame>& fr, size_t from, const char* what, bool taaRuns, bool jitterFolded)
{
	bool jitter = true, offsets = true, blur = true, blend = true, clean = true, complete = true;
	float worst = 0;
	for (size_t f = from; f < fr.size(); f++)
	{
		const TaaFrame& a = fr[f];
		complete &= a.gtao && a.march && a.trace && a.temporal && a.aoBlur && a.taaPasses == (taaRuns ? 2 : 0);
		if (!complete)
			break;
		jitter &= jitterFolded ? (a.c255[0] != 0 || a.c255[1] != 0) && a.sceneSame : a.c255[0] == 0 && a.c255[1] == 0;
		for (const MockDraw* d : { a.gtao, a.march, a.trace })
			for (int k = 0; k < 2; k++)
				worst = fmaxf(worst, fabsf(d->psConst[3][k] - a.c255[k]));
		offsets &= a.gtao->psConst[3][2] == 0 && a.gtao->psConst[3][3] == 0 && a.march->psConst[24][3] == 0;
		blur &= !strcmp(a.aoBlur, "ao-blur");
		blend &= a.temporal->psConst[9][0] == 0.1f && a.temporal->psConst[9][3] == 1.0f / 0.1f;
		clean &= a.passesClean;
	}
	Check(complete, "%s: every frame has the AO, SSGI and volumetrics passes%s", what, taaRuns ? " and TAA's" : ", none of TAA");
	Check(jitter && worst < 2e-6f, "%s: %s (worst difference of P02 / P12 from the c255 the game got %.2g)", what,
		jitterFolded ? "the scene is jittered and the effects get the jitter folded in" : "no jitter (c255 = 0), the effects get the unjittered P02 / P12",
		worst);
	Check(offsets, "%s: the noise offsets are 0 (AO c3.zw, fog c24.w): the same pattern every frame as without TAA", what);
	Check(blur, "%s: AO uses its usual blur", what);
	Check(blend, "%s: SSGI's minimum temporal blend is the ini's (0.1)", what);
	Check(clean, "%s: every effect pass draws with c255 = 0, no mip bias on sampler 0, and its own vertex shader", what);
}

static int TestTaa(const char* mode)
{
	const bool off = !strcmp(mode, "taaoff"), noAssist = !strcmp(mode, "noassist");
	const char* const iniOff[] = { "TAA", "Enabled", "0", nullptr };
	const char* const iniNoAssist[] = { "TAA", "AssistEffects", "0", nullptr };
	Game g;
	if (!Setup(g, false, off ? iniOff : noAssist ? iniNoAssist : nullptr))
		return 1;
	std::vector<TaaFrame> fr;
	for (int i = 0; i < 10; i++)
		fr.push_back(Inspect(g, g.Frame()));
	if (getenv("TAA_DEBUG")) // the constants frame by frame, for debugging
		for (const TaaFrame& f : fr)
			printf("  c255 %.6f %.6f | gtao c3 %.6f %.6f %.6f %.6f | march c3 %.6f %.6f c24w %.6f | trace c3 %.6f %.6f | blend %.6f %.6f | %s\n",
				f.c255[0], f.c255[1], f.gtao ? f.gtao->psConst[3][0] : -1, f.gtao ? f.gtao->psConst[3][1] : -1,
				f.gtao ? f.gtao->psConst[3][2] : -1, f.gtao ? f.gtao->psConst[3][3] : -1, f.march ? f.march->psConst[3][0] : -1,
				f.march ? f.march->psConst[3][1] : -1, f.march ? f.march->psConst[24][3] : -1, f.trace ? f.trace->psConst[3][0] : -1,
				f.trace ? f.trace->psConst[3][1] : -1, f.temporal ? f.temporal->psConst[9][0] : -1, f.temporal ? f.temporal->psConst[9][3] : -1,
				f.aoBlur ? f.aoBlur : "-");
	// TAA jitters from its third frame on (it needs one resolved frame first).
	if (off)
	{
		CheckUnassisted(fr, 1, "TAA disabled in the ini", false, false);
		return 0;
	}
	if (noAssist)
	{
		CheckUnassisted(fr, 3, "AssistEffects=0", true, true);
		return 0;
	}
	CheckAssisted(fr, 3, "TAA on");

	// Switched off in the TAA menu (its first item), then on again.
	auto press = [&](int vk, const char* expect) {
		int before = expect ? E2E_LogCount(expect) : 0;
		g_keys[vk] = true;
		g.Frame();
		for (int i = 0; i < 20 && expect && E2E_LogCount(expect) == before; i++)
			g.Frame();
		g_keys[vk] = false;
		g.Frame();
		return !expect || E2E_LogCount(expect) == before + 1;
	};
	bool menu = press(VK_F1, "Main menu shown") && press('4', nullptr) && press(VK_RETURN, "TAA menu shown") && press(VK_LEFT, "Menu: TAA = OFF");
	Check(menu, "F1, 4, Enter, Left: TAA switched off in the menu");
	fr.clear();
	for (int i = 0; i < 6; i++)
		fr.push_back(Inspect(g, g.Frame()));
	CheckUnassisted(fr, 1, "TAA switched off", false, false);
	Check(press(VK_RIGHT, "Menu: TAA = ON"), "Right: TAA switched on again");
	fr.clear();
	for (int i = 0; i < 8; i++)
		fr.push_back(Inspect(g, g.Frame()));
	CheckAssisted(fr, 3, "TAA on again");
	return 0;
}

// ---- reset ---------------------------------------------------------------------------------------

// The references left on a surface, and on its texture (the mock keeps the objects, so this works
// after the last Release too; a texture keeps one on its surface).
static ULONG Refs(IDirect3DSurface9* s)
{
	IDirect3DTexture9* t = nullptr;
	s->AddRef();
	ULONG n = s->Release() - 1;
	if (SUCCEEDED(s->GetContainer({ 0x85c31227, 0x3de5, 0x4f00, { 0x9b, 0x3a, 0xf1, 0x1a, 0xc3, 0x8c, 0x18, 0xb5 } }, (void**)&t)) && t)
		n += t->Release();
	return n;
}

static int TestReset()
{
	Game g;
	if (!Setup(g, false))
		return 1;
	PFN_MockFailResets failResets = MockExport<PFN_MockFailResets>("MockFailResets");
	if (!failResets)
		return printf("FAIL  the mock d3d9.dll has no MockFailResets\n"), 1;
	const MockLog& L = *g.log;
	auto whole = [&](const Game::Tags& t, const char* when, size_t since) {
		const E2EPassCount c = E2E_CountPasses(g.log, t.begin, t.end);
		Check(c.n[FX_SHARED] == 1 && c.n[FX_AO] == 4 && c.n[FX_SSGI] == 7, "%s: all of AO and SSGI (geometry prep %d, AO %d, SSGI %d)", when,
			c.n[FX_SHARED], c.n[FX_AO], c.n[FX_SSGI]);
		// The light targets the opaque pass draws into were cleared for this frame.
		const MockDraw& opaque = L.draws[t.firstOpaque];
		int cleared = 0;
		for (int i = 2; i <= 3; i++)
			for (const MockFill& f : L.fills)
				if (opaque.rt[i] && f.surf == opaque.rt[i] && f.draws >= since && f.draws <= t.firstOpaque)
				{
					cleared++;
					break;
				}
		Check(cleared == 2, "%s: AO's two light targets are bound and were cleared before the pass (%d)", when, cleared);
		bool camera = false;
		for (size_t i = t.begin; i < t.end; i++)
			if (const char* name = E2E_PassName(L.draws[i]))
				if (!strcmp(name, "gtao"))
					camera = L.draws[i].psConst[2][2] > 1.3f; // P00
		Check(camera, "%s: AO has the frame's camera", when);
	};
	for (int i = 0; i < 3; i++)
		g.Frame();
	const struct
	{
		Game::Stop stop;
		int fails;
		const char* name;
	} cases[] = {
		{ Game::BOUND, 0, "Reset with the z/w target just bound" },
		{ Game::IN_PASS, 0, "Reset in the opaque pass" },
		{ Game::ENDED, 0, "Reset right after the opaque pass" },
		{ Game::AFTER, 0, "Reset after AO ran" },
		{ Game::IN_PASS, 2, "Reset in the opaque pass, failing twice" },
	};
	for (const auto& c : cases)
	{
		g.stop = c.stop;
		g.Frame();
		g.stop = Game::WHOLE;
		// Bound now: the game's scene and z/w (the test's own references go first), and ours.
		IDirect3DSurface9* bound[4] = {};
		for (DWORD i = 0; i < 4; i++)
			if (SUCCEEDED(g.dev->GetRenderTarget(i, &bound[i])) && bound[i])
				bound[i]->Release();
		if (c.stop == Game::BOUND || c.stop == Game::IN_PASS)
			Check(bound[1] == g.zw && bound[2] && bound[3], "%s: AO's targets were bound", c.name);
		for (IDirect3DSurface9* s : { g.sceneSurf, g.zwSurf, g.atlas, g.bloom, g.bb })
			s->Release();
		for (IDirect3DTexture9* t : { g.sceneTex, g.zwTex, g.atlasTex, g.bloomTex })
			t->Release();
		IDirect3DSurface9* const game[] = { g.sceneSurf, g.zwSurf, g.atlas, g.bloom };
		failResets(c.fails);
		for (int i = 0; i < c.fails; i++)
			Check(FAILED(g.dev->Reset(&g.pp)), "%s: attempt %d fails", c.name, i + 1);
		Check(SUCCEEDED(g.dev->Reset(&g.pp)), "%s: it succeeds", c.name);
		ULONG left = 0;
		for (IDirect3DSurface9* s : game)
			left += Refs(s);
		for (int i = 2; i < 4; i++)
			if (bound[i])
				left += Refs(bound[i]);
		Check(left == 0, "%s: no reference left on the game's targets or ours (%lu), which would make it fail", c.name, left);
		g.MakeTargets();
		g.SetConstants();
		const size_t since = L.draws.size();
		const std::string next = std::string(c.name) + ", the next frame";
		whole(g.Frame(), next.c_str(), since);
		const size_t since2 = L.draws.size();
		const std::string after = std::string(c.name) + ", the one after";
		whole(g.Frame(), after.c_str(), since2);
	}
	return 0;
}

// ---- scissor -------------------------------------------------------------------------------------

static int TestScissor()
{
	Game g;
	if (!Setup(g, false))
		return 1;
	E2E_PatchImport(GetModuleHandleA("AC2ShadowOverhaul.asi"), "GetProcAddress", (void*)FontGetProcAddress); // so the menus draw
	g.scissor = true;
	auto same = [](const RECT& a, const RECT& b) { return EqualRect(&a, &b) != FALSE; };
	auto check = [&](const char* when) {
		Game::Tags t = g.Frame();
		const E2EPassCount c = E2E_CountPasses(g.log, t.begin, t.end);
		Check(c.n[FX_AO] == 4 && c.n[FX_SSGI] == 7 && c.n[FX_VOL] == 7 && c.n[FX_TAA] == 2, "%s: every effect's passes ran", when);
		int right = 0;
		for (const auto& d : g.clipped)
		{
			const MockDraw& m = g.log->draws[d.first];
			const bool ok = m.scissorTest && same(m.scissor, d.second);
			right += ok;
			if (!ok)
				printf("      draw %zu: scissor test %lu, rectangle %ld,%ld,%ld,%ld (the game's %ld,%ld,%ld,%ld)\n", d.first - t.begin, m.scissorTest,
					m.scissor.left, m.scissor.top, m.scissor.right, m.scissor.bottom, d.second.left, d.second.top, d.second.right, d.second.bottom);
		}
		Check(right == (int)g.clipped.size() && right == 9, "%s: all of the game's 9 draws have its scissor rectangle and test (%d)", when, right);
		RECT now = {};
		g.dev->GetScissorRect(&now);
		Check(same(now, g.clip), "%s: the rectangle is still the game's after Present (%ld,%ld,%ld,%ld)", when, now.left, now.top, now.right, now.bottom);
	};
	for (int i = 0; i < 3; i++)
		g.Frame();
	check("no menu");
	OpenMenu(g, '1');
	g_drawn.clear();
	check("a menu shown");
	Check(!g_drawn.empty(), "the menu was drawn over the frame");
	return 0;
}

// ---- refusal -------------------------------------------------------------------------------------

struct FoundBox
{
	HWND wnd;
	char text[1024];
};
static BOOL CALLBACK FindBox(HWND w, LPARAM p)
{
	DWORD pid = 0;
	GetWindowThreadProcessId(w, &pid);
	char title[128] = {};
	GetWindowTextA(w, title, sizeof(title));
	if (pid == GetCurrentProcessId() && !strcmp(title, "AC2 Shadow Overhaul"))
	{
		FoundBox* f = (FoundBox*)p;
		f->wnd = w;
		GetDlgItemTextA(w, 0xFFFF, f->text, sizeof(f->text)); // the message box's text
		return FALSE;
	}
	return TRUE;
}

static int TestRefusal()
{
	if (!E2E_WriteIni(E2EEffects::All()))
		return 1;
	// A leftover of the separate SSGI plugin next to ours (its content doesn't matter: only the name).
	const char* dummy = "scripts\\AC2SSGI.asi";
	if (FILE* f = fopen(dummy, "wb"))
	{
		fputs("not a plugin", f);
		fclose(f);
	}
	void** slot = E2E_ImportSlot(GetModuleHandleA(nullptr), "d3d9.dll", "Direct3DCreate9");
	void* before = slot ? *slot : nullptr;
	HMODULE m = E2E_LoadPlugin();
	void* after = slot ? *slot : nullptr;

	// The message box comes up on its own thread: find it and close it (it must not hold the test up).
	FoundBox box = {};
	for (int i = 0; i < 50 && !box.wnd; i++)
	{
		EnumWindows(FindBox, (LPARAM)&box);
		if (!box.wnd)
			Sleep(100);
	}
	if (box.wnd)
	{
		printf("message box: \"%.80s...\"\n", box.text);
		Check(strstr(box.text, "AC2SSGI.asi") != nullptr, "the message box names AC2SSGI.asi");
		PostMessageA(box.wnd, WM_CLOSE, 0, 0);
		for (int i = 0; i < 30 && IsWindow(box.wnd); i++)
			Sleep(100);
		printf("message box %s\n", IsWindow(box.wnd) ? "still open (left to the process exit)" : "closed");
	}
	else
		printf("(the message box was not seen within 5 s - no interactive desktop? - only the log is checked)\n");

	std::string log = E2E_Log();
	Check(m != nullptr, "the plugin loads (and does nothing)");
	Check(log.find("Found AC2SSGI.asi next to AC2ShadowOverhaul.asi") != std::string::npos && log.find("doing nothing until then") != std::string::npos,
		"the refusal is logged");
	Check(slot && before == after, "the game's Direct3DCreate9 import is left alone (no hooks)");
	Check(log.find("Direct3D hooks installed") == std::string::npos && log.find("Frame dump") == std::string::npos &&
			log.find("SSGI:") == std::string::npos && log.find("TAA:") == std::string::npos && log.find("Volumetric") == std::string::npos,
		"no effect or hook set up");

	// A frame draws nothing but the game's draws.
	Game g;
	if (!g.Create())
	{
		Check(false, "the (mock) device can still be created");
		return 0;
	}
	size_t first = g.log->draws.size();
	g.Frame();
	g.Frame();
	E2EPassCount c = E2E_CountPasses(g.log, first, g.log->draws.size());
	Check(c.Effects() == 0 && g.log->draws.size() - first == 2 * 9, "frames: only the game's draws (%zu draws, %d effect passes)",
		g.log->draws.size() - first, c.Effects());
	Check(E2E_Log().find("Device:") == std::string::npos, "the device was not hooked (nothing logged about it)");
	DeleteFileA(dummy);
	return 0;
}

// ---- The game's device made again, and what fails for a while -------------------------------------

// The effects' passes of the last of `frames` frames, the camera moving, with the scene's own depth buffer.
static std::string Passes(Game& g, int frames)
{
	Game::Tags t = {};
	for (int i = 0; i < frames; i++)
	{
		g.Step();
		g.dev->SetDepthStencilSurface(g.sceneDs);
		t = g.Frame();
	}
	std::string s;
	for (size_t i = t.begin; i < t.end; i++)
		if (const char* name = E2E_PassName(g.log->draws[i]))
			s += std::string(s.empty() ? "" : " ") + name;
	return s;
}

static bool HasAll(const std::string& passes, bool on)
{
	bool ok = true;
	for (const char* p : { "geo-prep", "gtao", "gi-trace", "march", "taa-resolve", "mb-reconstruct" })
		ok = ok && (passes.find(p) != std::string::npos) == on;
	return ok;
}

// Fonts: the frame times' (ShowFrameTimes), the clock's (TimeOfDay: "not available", drawn all the same)
// and the menus' once one is open.
static const char* const kDeviceIni[] = { "MotionBlur", "StartEnabled", "1", "Debug", "ShowFrameTimes", "1", "Debug", "TimeOfDay", "1", nullptr };

static bool SetupDevice(Game& g)
{
	if (!Setup(g, false, kDeviceIni))
		return false;
	E2E_PatchImport(GetModuleHandleA("AC2ShadowOverhaul.asi"), "GetProcAddress", (void*)FontGetProcAddress);
	return true;
}

static int TestNewDevice()
{
	Game g;
	auto failDevices = MockExport<PFN_MockFailCreateDevice>("MockFailCreateDevice");
	auto reuse = MockExport<PFN_MockReuseDeviceAddress>("MockReuseDeviceAddress");
	auto refs = MockExport<PFN_MockDeviceRefs>("MockDeviceRefs");
	auto queries = MockExport<PFN_MockSetQueries>("MockSetQueries");
	if (!failDevices || !reuse || !refs || !queries)
		return printf("FAIL  not the mock d3d9.dll\n"), 1;
	queries(1, 0);
	if (!SetupDevice(g))
		return 1;
	Tap(g, VK_F1); // the main menu's list, for its font
	const std::string before = Passes(g, 6);
	printf("passes: %s\n", before.c_str());
	Check(HasAll(before, true), "every effect runs on the first device");
	Check(g_fontsAlive == 3, "the on-screen text has its fonts (%d)", g_fontsAlive);

	// A throwaway device: nothing of ours goes.
	auto create = (IDirect3D9 * (WINAPI*)(UINT)) GetProcAddress(GetModuleHandleA("d3d9.dll"), "Direct3DCreate9");
	D3DPRESENT_PARAMETERS tiny = {};
	tiny.Windowed = TRUE;
	tiny.BackBufferWidth = tiny.BackBufferHeight = 64;
	IDirect3DDevice9* other = nullptr;
	const LONG refsBefore = refs(g.dev);
	create(D3D_SDK_VERSION)->CreateDevice(0, D3DDEVTYPE_HAL, g_wnd, D3DCREATE_HARDWARE_VERTEXPROCESSING, &tiny, &other);
	Check(other && refs(g.dev) == refsBefore && g_fontsAlive == 3, "an overlay's throwaway device: nothing of ours is released");
	other->Release();

	// The new device can't be made, and the game goes on with this one. The depth buffer bound now is
	// ours (the reversed one), in place of the scene's.
	Check(E2E_LogCount("Reversed depth buffer: the main scene is drawn into") == 1, "the reversed depth buffer is in use");
	Game failed;
	failDevices(1);
	Check(!failed.Create(), "a CreateDevice that fails");
	Check(g_fontsAlive == 0 && refs(g.dev) < refsBefore, "what we had on the device was released for it (fonts left: %d, references %ld, were %ld)",
		g_fontsAlive, refs(g.dev), refsBefore);
	IDirect3DSurface9* bound = nullptr;
	D3DSURFACE_DESC d = {};
	g.dev->GetDepthStencilSurface(&bound);
	if (bound)
		bound->GetDesc(&d);
	Check(bound && d.Format == D3DFMT_D24S8, "the depth buffer bound isn't ours (format %d)", (int)d.Format);
	if (bound)
		bound->Release();
	IDirect3DBaseTexture9* t13 = nullptr;
	g.dev->GetTexture(13, &t13);
	Check(!t13, "nor is a texture of ours left on sampler 13");
	if (t13)
		t13->Release();
	const std::string after = Passes(g, 6);
	Check(after == before, "every effect goes on with the last device, as before: %s", after == before ? "yes" : after.c_str());
	Check(g_fontsAlive == 3, "the text too (%d fonts)", g_fontsAlive);
	Check(E2E_LogCount("disabled:") == 0, "no effect disabled itself");

	// Released, and a fullscreen one made: the mock refuses while anything still holds the last one.
	const IDirect3DDevice9* last = g.dev;
	const LONG left = g.Destroy();
	printf("the game's last Release left %ld references (ours)\n", left);
	failDevices(1);
	Check(!failed.Create() && refs((IDirect3DDevice9*)last) == 0, "released by the game, the last device is gone at the next CreateDevice (%ld references)",
		refs((IDirect3DDevice9*)last));

	// An overlay's device at its address, drawn on: not the game's.
	reuse();
	create(D3D_SDK_VERSION)->CreateDevice(0, D3DDEVTYPE_HAL, g_wnd, D3DCREATE_HARDWARE_VERTEXPROCESSING, &tiny, &other);
	const int presents = E2E_LogCount("Main menu");
	g_keys[VK_F1] = true;
	other->Present(nullptr, nullptr, nullptr, nullptr);
	g_keys[VK_F1] = false;
	Check(other == last && E2E_LogCount("Main menu") == presents && g_fontsAlive == 0, "an overlay's device at the released one's address isn't taken for it");
	other->Release();

	Game g2;
	g2.fullscreen = true;
	Check(g2.Create(), "the game's fullscreen device can be made");
	if (!g2.dev)
		return 0;
	const std::string fresh = Passes(g2, 6);
	Check(fresh == before, "every effect runs on the new device: %s", fresh == before ? "yes" : fresh.c_str());
	Check(g_fontsAlive == 3, "the text too (%d fonts)", g_fontsAlive);

	// Straight to another, without the failure in between.
	g2.Destroy();
	Game g3;
	g3.fullscreen = true;
	Check(g3.Create(), "and another fullscreen one");
	if (!g3.dev)
		return 0;
	Check(Passes(g3, 6) == before, "every effect runs on that too");
	Check(g3.log->goneDeviceCalls == 0, "no call on a device that is gone (%d)", g3.log->goneDeviceCalls);
	Check(MockExport<PFN_MockGetGiStats>("MockGetGiStats")()->psOverReleased == 0, "no shader released twice");
	return 0;
}

static int TestFailed()
{
	auto shaderModel = MockExport<PFN_MockSetShaderModel>("MockSetShaderModel");
	auto failShaders = MockExport<PFN_MockFailShaders>("MockFailShaders");
	auto failDevices = MockExport<PFN_MockFailCreateDevice>("MockFailCreateDevice");
	if (!shaderModel || !failShaders || !failDevices)
		return printf("FAIL  not the mock d3d9.dll\n"), 1;
	shaderModel(2);
	Game g;
	if (!SetupDevice(g))
		return 1;
	Check(HasAll(Passes(g, 6), false), "device 1, shader model 2: no effect runs");
	Check(E2E_LogCount("TAA disabled: the GPU lacks shader model 3") == 1, "... and says so");
	// What the device lacks isn't forgotten by a CreateDevice that fails.
	Game no;
	failDevices(1);
	no.Create();
	Check(HasAll(Passes(g, 6), false), "still none after a CreateDevice that fails");
	g.Destroy();

	shaderModel(3);
	Game g2;
	if (!g2.Create())
		return 1;
	failShaders(nullptr, true);
	Check(HasAll(Passes(g2, 6), false), "device 2, its shaders can't be created: no effect runs");
	Check(E2E_LogCount("TAA disabled: could not create its shaders") == 1, "... and says so");
	failShaders(nullptr, false);
	Check(HasAll(Passes(g2, 6), false), "not tried again on the same device");
	g2.Destroy();

	Game g3;
	if (!g3.Create())
		return 1;
	failShaders(core::kGeoPrepPs, false);
	const std::string noGeo = Passes(g3, 6);
	Check(noGeo.find("gtao") == std::string::npos && noGeo.find("gi-trace") == std::string::npos && noGeo.find("march") != std::string::npos &&
			noGeo.find("taa-resolve") != std::string::npos && noGeo.find("mb-reconstruct") != std::string::npos,
		"device 3, only the shared geometry prep fails: no AO or SSGI, the others run (%s)", noGeo.c_str());
	failShaders(nullptr, false);
	g3.Destroy();

	Game g4;
	if (!g4.Create())
		return 1;
	const std::string all = Passes(g4, 6);
	Check(HasAll(all, true), "device 4: every effect runs (%s)", all.c_str());
	return 0;
}

// What an overlay hooked below us does in Present and EndScene: draws through the device's vtable with
// shaders and textures of its own, then restores with a state block (and the target by hand).
static IDirect3DPixelShader9* g_overlayPs;
static IDirect3DTexture9* g_overlayTex;
static int g_overlayDraws = 0;
static void WINAPI DrawOverlay(IDirect3DDevice9* dev, bool present)
{
	static bool inside = false;
	if (inside)
		return; // its own EndScene
	inside = true;
	IDirect3DStateBlock9* block = nullptr;
	IDirect3DSurface9 *rt = nullptr, *rt1 = nullptr, *bb = nullptr;
	dev->CreateStateBlock(D3DSBT_ALL, &block);
	dev->GetRenderTarget(0, &rt);
	if (FAILED(dev->GetRenderTarget(1, &rt1)))
		rt1 = nullptr;
	dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb);
	if (present)
		dev->BeginScene();
	dev->SetRenderTarget(1, nullptr);
	dev->SetRenderTarget(0, bb);
	D3DVIEWPORT9 vp = { 0, 0, 100, 50, 0, 1 };
	dev->SetViewport(&vp);
	dev->SetVertexShader(nullptr);
	dev->SetPixelShader(g_overlayPs);
	dev->SetTexture(0, g_overlayTex);
	dev->SetTexture(14, nullptr);
	dev->SetTexture(15, g_overlayTex);
	dev->SetSamplerState(0, D3DSAMP_MIPMAPLODBIAS, 0);
	const float tri[3][4] = {};
	dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 1, tri, sizeof(tri[0]));
	dev->DrawPrimitive(D3DPT_TRIANGLELIST, 0, 1);
	g_overlayDraws += 2;
	if (present)
		dev->EndScene();
	dev->SetRenderTarget(0, rt);
	dev->SetRenderTarget(1, rt1);
	block->Apply();
	block->Release();
	for (IDirect3DSurface9* s : { rt, rt1, bb })
		if (s)
			s->Release();
	inside = false;
}

static int TestOverlay()
{
	Game g;
	auto setOverlay = MockExport<PFN_MockSetOverlay>("MockSetOverlay");
	if (!setOverlay)
		return printf("FAIL  not the mock d3d9.dll\n"), 1;
	if (!SetupDevice(g))
		return 1;
	g.keepState = true;
	auto code = Compile(kOtherPs, "ps_3_0");
	g.dev->CreatePixelShader(code.data(), &g_overlayPs);
	g.dev->CreateTexture(64, 64, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &g_overlayTex, nullptr);

	// Every draw of a frame but the overlay's: what drew, into what, and the state the effects depend on.
	auto frames = [&](std::string& passes) {
		passes = Passes(g, 8);
		std::string s;
		size_t n = 0, from = g.log->draws.size();
		for (int f = 0; f < 2; f++)
		{
			g.Step();
			g.dev->SetDepthStencilSurface(g.sceneDs);
			g.Frame();
		}
		for (size_t i = from; i < g.log->draws.size(); i++)
		{
			const MockDraw& d = g.log->draws[i];
			if (d.ps == g_overlayPs)
				continue;
			const char* name = E2E_PassName(d);
			char b[200];
			snprintf(b, sizeof(b), "%s %d%d %lux%lu %.0f-%.0f t%d%d%d%d j%d; ", name ? name : "game", d.rt[0] == g.scene, d.rt[1] != nullptr, d.vp.Width,
				d.vp.Height, d.vp.MinZ, d.vp.MaxZ, d.tex[0] != nullptr, d.tex[13] != nullptr, d.tex[14] != nullptr, d.tex[15] != nullptr,
				d.c255[0] != 0 || d.c255[1] != 0);
			s += b;
			n++;
		}
		printf("%zu draws of the game and the effects in two frames\n", n);
		return s;
	};
	std::string passes, passesWith;
	const std::string without = frames(passes);
	Check(HasAll(passes, true), "every effect runs (%s)", passes.c_str());
	setOverlay(DrawOverlay);
	const std::string with = frames(passesWith);
	Check(g_overlayDraws > 0, "the overlay drew (%d draws)", g_overlayDraws);
	Check(passesWith == passes, "the same passes with an overlay drawing in Present and EndScene: %s", passesWith == passes ? "yes" : passesWith.c_str());
	Check(with == without, "every other draw of two frames is the same");
	if (with != without)
		printf("without: %s\nwith:    %s\n", without.c_str(), with.c_str());

	// The device the overlay holds state of is reset by the game while the overlay is there.
	D3DPRESENT_PARAMETERS pp = {};
	pp.BackBufferWidth = g.W;
	pp.BackBufferHeight = g.H;
	pp.BackBufferFormat = D3DFMT_X8R8G8B8;
	pp.Windowed = TRUE;
	pp.AutoDepthStencilFormat = D3DFMT_D24S8;
	const int before = E2E_LogCount("Device Reset:");
	g.dev->Reset(&pp);
	Check(E2E_LogCount("Device Reset:") == before + 1, "a Reset is still seen");
	setOverlay(nullptr);
	return 0;
}

static int TestRetry()
{
	auto queries = MockExport<PFN_MockSetQueries>("MockSetQueries");
	if (!queries)
		return printf("FAIL  not the mock d3d9.dll\n"), 1;
	Game g;
	if (!SetupDevice(g))
		return 1;
	auto shows = [&](const char* text) {
		g_drawn.clear();
		Passes(g, 1);
		return g_drawn.find(text) != std::string::npos;
	};
	auto reset = [&]() {
		D3DPRESENT_PARAMETERS pp = {};
		pp.BackBufferWidth = g.W;
		pp.BackBufferHeight = g.H;
		pp.BackBufferFormat = D3DFMT_X8R8G8B8;
		pp.Windowed = TRUE;
		pp.AutoDepthStencilFormat = D3DFMT_D24S8;
		g.dev->Reset(&pp);
		g.SetConstants();
	};

	printf("-- fonts\n");
	queries(1, 0);
	g_failFonts = 2;
	Passes(g, 1);
	Check(g_fontsTried == 1 && g_fontsAlive == 0, "a font can't be made: tried once (%d), not once for each text", g_fontsTried);
	int n = 1;
	for (; n < 400 && !g_fontsAlive; n++)
		Passes(g, 1);
	Check(g_fontsAlive == 2 && n == 181 && g_fontsTried == 4, "tried again 60 frames later, then 120 more: the text is there (frame %d, expected 181; %d attempts, expected 4)",
		n, g_fontsTried);
	Check(E2E_LogCount("could not create a D3DX font") == 2 && E2E_LogCount("On-screen text: resources created after 2 failed attempts") == 1,
		"logged with its pauses, and that it works again");
	Check(shows("GPU frame times"), "the frame times are drawn");
	Tap(g, VK_F1);
	g_failFonts = 0;
	Check(g_fontsAlive == 3, "the menus' font comes when a menu is shown (%d)", g_fontsAlive);

	printf("-- timestamp queries\n");
	Check(shows("Whole frame"), "the times are shown");
	const int tried = g.log->queryAttempts;
	reset();
	queries(1, 2);
	Passes(g, 1);
	Check(g.log->queryAttempts == tried + 1, "a query can't be made: one attempt in the frame (%d)", g.log->queryAttempts - tried);
	Check(shows("waiting: could not create the timestamp queries"), "the list says so");
	Passes(g, 50);
	Check(g.log->queryAttempts == tried + 1, "not tried again within the pause (%d attempts)", g.log->queryAttempts - tried);
	Passes(g, 200);
	Check(!shows("waiting:") && shows("Whole frame") && shows("TAA "), "tried again later: the times are shown");
	Check(E2E_LogCount("Frame times: could not create its timestamp queries") == 2 && E2E_LogCount("Frame times: resources created after 2 failed") == 1,
		"logged with its pauses, and that it works again");
	reset();
	queries(1, 1);
	Passes(g, 2);
	Check(shows("waiting:"), "fails again after a Reset");
	reset();
	Passes(g, 6);
	Check(!shows("waiting:"), "the next Reset ends the pause at once");

	printf("-- no timestamp queries at all\n");
	reset();
	queries(2, 0);
	Passes(g, 3);
	Check(shows("not available: the driver has no timestamp queries"), "the list says so");
	reset();
	queries(1, 0);
	const int now = g.log->queryAttempts;
	Passes(g, 200);
	Check(g.log->queryAttempts == now && shows("not available:"), "not tried again on this device");
	Check(E2E_LogCount("the driver has no GPU timestamp queries") == 1, "logged once");
	g.Destroy();
	Game g2;
	if (!g2.Create())
		return 1;
	g_drawn.clear();
	Passes(g2, 6);
	Check(g_drawn.find("Whole frame") != std::string::npos, "the next device has them: the times are shown");
	return 0;
}

int main(int argc, char** argv)
{
	setvbuf(stdout, nullptr, _IONBF, 0);
	const char* mode = argc > 1 ? argv[1] : "";
	printf("combined end to end: %s\n", mode);
	int r;
	if (!strcmp(mode, "order"))
		r = TestOrder();
	else if (!strcmp(mode, "menus"))
		r = TestMenus();
	else if (!strcmp(mode, "saving"))
		r = TestSaving();
	else if (!strcmp(mode, "noao") || !strcmp(mode, "nocs"))
		r = TestDisabled(!strcmp(mode, "noao"));
	else if (!strcmp(mode, "msaa"))
		r = TestMsaa();
	else if (!strcmp(mode, "reset"))
		r = TestReset();
	else if (!strcmp(mode, "scissor"))
		r = TestScissor();
	else if (!strcmp(mode, "refusal"))
		r = TestRefusal();
	else if (!strcmp(mode, "newdevice"))
		r = TestNewDevice();
	else if (!strcmp(mode, "failed"))
		r = TestFailed();
	else if (!strcmp(mode, "overlay"))
		r = TestOverlay();
	else if (!strcmp(mode, "retry"))
		r = TestRetry();
	else if (!strcmp(mode, "taa") || !strcmp(mode, "taaoff") || !strcmp(mode, "noassist"))
		r = TestTaa(mode);
	else
		return printf("usage: AssassinsCreedIIGame.exe order|menus|saving|noao|nocs|msaa|reset|scissor|refusal|taa|taaoff|noassist|newdevice|failed|overlay|retry\n"), 2;
	if (r)
		return r;
	printf("%s: %d failure(s)\n", g_fails ? "FAILED" : "ALL PASSED", g_fails);
	return g_fails ? 1 : 0;
}
