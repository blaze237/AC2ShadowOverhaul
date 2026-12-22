// The reversed depth buffer (src/core/reversez.cpp) end to end, over the mock d3d9.dll: a frame laid
// out as the game's (depth prepass and shadows in depth buffers of their own, the main scene in a
// third, the sky at viewport 1..1, decals with a depth bias, a full-screen pass and the HUD with the
// scene's depth still bound).
//
// The depth each draw gives a point is worked out here from what the device was given (the constants,
// the viewport, the depth test), so the checks are about the picture: whatever was in front in the
// game's depth buffer still is, and close surfaces far away, which its precision loses, are told apart.
//
// Usage: AssassinsCreedIIGame.exe all | alone | off | menu
#include "e2e_common.h"
#include <d3dcompiler.h>
#include <math.h>

static int g_failures = 0;
static void Check(bool ok, const char* fmt, ...)
{
	va_list a;
	va_start(a, fmt);
	printf(ok ? "ok    " : "FAIL  ");
	vprintf(fmt, a);
	printf("\n");
	va_end(a);
	g_failures += !ok;
}

static std::vector<DWORD> Compile(const char* src, const char* profile)
{
	auto fn = (decltype(&D3DCompile))(void*)GetProcAddress(LoadLibraryA("d3dcompiler_47.dll"), "D3DCompile");
	ID3DBlob *code = nullptr, *err = nullptr;
	if (!fn || FAILED(fn(src, strlen(src), nullptr, nullptr, nullptr, "main", profile, 0, 0, &code, &err)))
	{
		printf("compile failed: %s\n", err ? (const char*)err->GetBufferPointer() : "?");
		exit(2);
	}
	const DWORD* p = (const DWORD*)code->GetBufferPointer();
	return std::vector<DWORD>(p, p + code->GetBufferSize() / 4);
}

static const char* kWorldVs = "float4x4 g_WorldViewProj : register(c0); float4x4 g_World : register(c8); struct O { float4 p : POSITION; float4 t : "
	"TEXCOORD0; }; O main(float4 p : POSITION) { O o; o.p = mul(p, g_WorldViewProj); o.t = mul(p, g_World); return o; }";
static const char* kFullVs = "struct O { float4 p : POSITION; float4 t : TEXCOORD0; }; O main(float4 p : POSITION) { O o; o.p = p; o.t = p; return o; }";
static const char* kLitPs = "struct O { float4 c : COLOR0; float4 d : COLOR1; }; O main(float4 t : TEXCOORD0) { O o; o.c = t; o.d = t.z; return o; }";
static const char* kPs = "float4 main(float4 t : TEXCOORD0) : COLOR { return t; }";

static const double kNear = 0.1, kFar = 1779.0;

struct Scene
{
	IDirect3DDevice9* dev = nullptr;
	MockLog* log = nullptr;
	UINT W = 640, H = 360;
	IDirect3DTexture9 *colour = nullptr, *zw = nullptr, *atlas = nullptr;
	IDirect3DSurface9 *colourS = nullptr, *zwS = nullptr, *atlasS = nullptr, *bb = nullptr;
	IDirect3DSurface9 *dsPre = nullptr, *dsAtlas = nullptr, *dsMain = nullptr;
	IDirect3DVertexShader9 *world = nullptr, *full = nullptr;
	IDirect3DPixelShader9 *lit = nullptr, *ps = nullptr;
	struct Tags
	{
		size_t pre, shadow, scene, decal, sky, trans, post, hud;
		float clearZ;
		IDirect3DSurface9* clearDs;
		IDirect3DSurface9* notedDs; // what the game was told is bound
		DWORD funcAfter, biasAfter; // the game's state after its draws
		D3DVIEWPORT9 vpAfter;
	};

	void Targets()
	{
		dev->CreateTexture(W, H, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A16B16G16R16F, D3DPOOL_DEFAULT, &colour, nullptr);
		dev->CreateTexture(W, H, 1, D3DUSAGE_RENDERTARGET, D3DFMT_R32F, D3DPOOL_DEFAULT, &zw, nullptr);
		dev->CreateTexture(1024, 256, 1, D3DUSAGE_RENDERTARGET, D3DFMT_R32F, D3DPOOL_DEFAULT, &atlas, nullptr);
		colour->GetSurfaceLevel(0, &colourS);
		zw->GetSurfaceLevel(0, &zwS);
		atlas->GetSurfaceLevel(0, &atlasS);
		dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb);
		dev->CreateDepthStencilSurface(W, H, D3DFMT_D24S8, D3DMULTISAMPLE_NONE, 0, FALSE, &dsPre, nullptr);
		dev->CreateDepthStencilSurface(1024, 256, D3DFMT_D24S8, D3DMULTISAMPLE_NONE, 0, FALSE, &dsAtlas, nullptr);
		dev->CreateDepthStencilSurface(W, H, D3DFMT_D24S8, D3DMULTISAMPLE_NONE, 0, FALSE, &dsMain, nullptr);
		Constants();
	}
	D3DPRESENT_PARAMETERS Params()
	{
		D3DPRESENT_PARAMETERS pp = {};
		pp.BackBufferWidth = W;
		pp.BackBufferHeight = H;
		pp.BackBufferFormat = D3DFMT_X8R8G8B8;
		pp.Windowed = TRUE;
		pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
		pp.EnableAutoDepthStencil = TRUE;
		pp.AutoDepthStencilFormat = D3DFMT_D24S8;
		return pp;
	}
	bool Create()
	{
		IDirect3D9* d3d = Direct3DCreate9(D3D_SDK_VERSION);
		D3DPRESENT_PARAMETERS pp = Params();
		if (!d3d || FAILED(d3d->CreateDevice(0, D3DDEVTYPE_HAL, g_wnd, D3DCREATE_HARDWARE_VERTEXPROCESSING, &pp, &dev)))
			return false;
		auto getLog = MockExport<PFN_MockGetLog>("MockGetLog");
		log = getLog ? getLog() : nullptr;
		dev->CreateVertexShader(Compile(kWorldVs, "vs_3_0").data(), &world);
		dev->CreateVertexShader(Compile(kFullVs, "vs_3_0").data(), &full);
		dev->CreatePixelShader(Compile(kLitPs, "ps_3_0").data(), &lit);
		dev->CreatePixelShader(Compile(kPs, "ps_3_0").data(), &ps);
		Targets();
		return log != nullptr;
	}
	// A camera at the origin looking along +z, and an identity world matrix.
	void Constants()
	{
		const float A = (float)(kFar / (kFar - kNear)), B = (float)(-kNear * kFar / (kFar - kNear));
		const float wvp[16] = { 1.3f, 0, 0, 0, 0, 2.3f, 0, 0, 0, 0, A, B, 0, 0, 1, 0 };
		const float id[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
		dev->SetVertexShaderConstantF(0, wvp, 4);
		dev->SetVertexShaderConstantF(8, id, 4);
	}
	Tags Frame()
	{
		Tags t = {};
		auto draw = [&] {
			dev->DrawIndexedPrimitive(D3DPT_TRIANGLELIST, 0, 0, 3, 0, 1);
			return log->draws.size() - 1;
		};
		const D3DVIEWPORT9 vp = { 0, 0, W, H, 0.0f, 0.9999f }, sky = { 0, 0, W, H, 1.0f, 1.0f };
		dev->BeginScene();
		dev->SetRenderState(D3DRS_ZFUNC, D3DCMP_LESSEQUAL);
		dev->SetVertexShader(world);
		dev->SetPixelShader(ps);
		dev->SetRenderTarget(0, colourS);
		dev->SetDepthStencilSurface(dsPre);
		dev->SetViewport(&vp);
		dev->Clear(0, nullptr, D3DCLEAR_ZBUFFER, 0, 1.0f, 0);
		t.pre = draw();
		dev->SetRenderTarget(0, atlasS);
		dev->SetDepthStencilSurface(dsAtlas);
		t.shadow = draw();
		dev->SetRenderTarget(0, colourS);
		dev->SetDepthStencilSurface(dsMain);
		dev->SetViewport(&vp);
		dev->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL, 0, 1.0f, 0);
		t.clearZ = log->lastClearZ;
		t.clearDs = log->lastClearDs;
		dev->SetRenderTarget(1, zwS);
		dev->SetPixelShader(lit);
		// The game does this for each batch: it notes the depth buffer the device has when it prepares
		// the batch, and binds that when it draws it. It must get its own surface, not ours.
		IDirect3DSurface9* noted = nullptr;
		dev->GetDepthStencilSurface(&noted);
		t.notedDs = noted;
		dev->SetDepthStencilSurface(noted);
		if (noted)
			noted->Release();
		t.scene = draw();
		const float bias = -2e-6f, slope = -1.0f;
		dev->SetRenderState(D3DRS_DEPTHBIAS, *(const DWORD*)&bias);
		dev->SetRenderState(D3DRS_SLOPESCALEDEPTHBIAS, *(const DWORD*)&slope);
		t.decal = draw();
		dev->GetRenderState(D3DRS_ZFUNC, &t.funcAfter);
		dev->GetRenderState(D3DRS_DEPTHBIAS, &t.biasAfter);
		dev->SetRenderState(D3DRS_DEPTHBIAS, 0);
		dev->SetRenderState(D3DRS_SLOPESCALEDEPTHBIAS, 0);
		dev->SetRenderTarget(1, nullptr);
		dev->SetPixelShader(ps);
		dev->SetViewport(&sky);
		t.sky = draw();
		dev->GetViewport(&t.vpAfter);
		dev->SetViewport(&vp);
		dev->SetRenderState(D3DRS_ZFUNC, D3DCMP_LESS);
		t.trans = draw();
		dev->SetRenderState(D3DRS_ZFUNC, D3DCMP_LESSEQUAL);
		dev->SetRenderTarget(0, bb);
		dev->SetViewport(&vp);
		dev->SetVertexShader(full);
		t.post = draw();
		dev->SetVertexShader(world);
		t.hud = draw();
		dev->SetDepthStencilSurface(dsPre); // the game's next frame starts elsewhere
		dev->EndScene();
		dev->Present(nullptr, nullptr, nullptr, nullptr);
		return t;
	}
};

// The value in the depth buffer for view depth z in one draw (vertex maths in float, as the GPU's).
static double DepthOf(const MockDraw& d, bool full, float z, bool biased = true)
{
	volatile float cz = full ? z : d.vsConst[2][2] * z + d.vsConst[2][3], cw = full ? 1.0f : z;
	volatile float r = d.c254[1] * cz + cz;
	r = d.c254[0] * cw + r;
	r = r + d.c254[2];
	float bias;
	memcpy(&bias, &d.depthBias, 4);
	return d.vp.MinZ + (double)(d.vp.MaxZ - d.vp.MinZ) * (double)(float)(r / cw) + (biased ? bias : 0);
}
static bool Passes(DWORD func, double z, double stored)
{
	return func == D3DCMP_LESSEQUAL ? z <= stored : func == D3DCMP_GREATEREQUAL ? z >= stored : func == D3DCMP_LESS ? z < stored : func == D3DCMP_GREATER && z > stored;
}
static double Quantise(D3DFORMAT f, double v)
{
	if (f != D3DFMT_D24FS8)
		return floor(v * 16777215.0 + 0.5) / 16777215.0;
	int e;
	double m = frexp(v, &e);
	return ldexp(floor(m * 2097152.0 + 0.5) / 2097152.0, e);
}

static void CheckUntouched(Scene& s, const Scene::Tags& t, const char* when)
{
	bool ok = t.clearZ == 1.0f && t.clearDs == s.dsMain;
	for (size_t i : { t.pre, t.shadow, t.scene, t.decal, t.sky, t.trans, t.post, t.hud })
	{
		const MockDraw& d = s.log->draws[i];
		ok = ok && (d.zFunc == D3DCMP_LESSEQUAL || (i == t.trans && d.zFunc == D3DCMP_LESS)) && !d.c254[0] && !d.c254[1] && !d.c254[2];
	}
	ok = ok && s.log->draws[t.scene].ds == s.dsMain && s.log->draws[t.sky].vp.MinZ > 0.99f;
	Check(ok, "%s: the game's depth buffer, tests, clear and depths as they were", when);
}

static void CheckReversed(Scene& s, const Scene::Tags& t, const char* when)
{
	const MockDraw &pre = s.log->draws[t.pre], &shadow = s.log->draws[t.shadow], &scene = s.log->draws[t.scene], &decal = s.log->draws[t.decal],
				   &sky = s.log->draws[t.sky], &trans = s.log->draws[t.trans], &post = s.log->draws[t.post], &hud = s.log->draws[t.hud];
	printf("-- %s\n", when);
	Check(pre.ds == s.dsPre && shadow.ds == s.dsAtlas && !pre.c254[1] && !shadow.c254[1] && pre.zFunc == D3DCMP_LESSEQUAL && shadow.zFunc == D3DCMP_LESSEQUAL,
		"the prepass and the shadows keep their depth buffers, tests and depths");
	D3DSURFACE_DESC d = {};
	if (scene.ds)
		scene.ds->GetDesc(&d);
	Check(scene.ds && scene.ds != s.dsMain && d.Format == D3DFMT_D24FS8 && d.Width == s.W && d.Height == s.H, "the scene is drawn into a D24FS8 buffer of its size");
	Check(t.clearDs == scene.ds && t.clearZ == 0.0f, "cleared to 0 (far)");
	Check(t.notedDs == s.dsMain, "the game asking for the depth buffer gets its own");
	Check(decal.ds == scene.ds && sky.ds == scene.ds && trans.ds == scene.ds && post.ds == scene.ds && hud.ds == scene.ds,
		"everything the game draws with the scene's depth bound uses it");
	const double n = DepthOf(scene, false, (float)(kNear * 1.0001)), f = DepthOf(scene, false, (float)kFar), mid = DepthOf(scene, false, 100.0f);
	Check(n <= 0.9999001 && n > 0.9997 && f >= 0 && f < 4e-6 && mid > f && mid < n, "near plane at %.6f, 100 m at %.6f, far plane at %.2g: nothing is clipped that wasn't", n, mid, f);
	// Two surfaces a millimetre apart sort right all the way out; with the game's maths and buffer they don't.
	int wrong = 0, wrongBefore = 0, count = 0;
	MockDraw game = scene;
	memset(game.c254, 0, sizeof(game.c254));
	for (float z = 5; z < 1500; z *= 1.013f, count++)
	{
		const float front = z - 0.001f;
		wrong += !Passes(scene.zFunc, Quantise(d.Format, DepthOf(scene, false, front)), Quantise(d.Format, DepthOf(scene, false, z))) ||
			Passes(scene.zFunc, Quantise(d.Format, DepthOf(scene, false, z)), Quantise(d.Format, DepthOf(scene, false, front)));
		const double a = Quantise(D3DFMT_D24S8, DepthOf(game, false, front)), b = Quantise(D3DFMT_D24S8, DepthOf(game, false, z));
		wrongBefore += !(a < b);
	}
	Check(wrong == 0 && wrongBefore > count / 3, "surfaces 1 mm apart, 5 to 1500 m: %d of %d sort wrong (the game's buffer: %d)", wrong, count, wrongBefore);
	// The decal's bias still pulls it towards the camera by as much, and is no render state any more.
	const double pull = DepthOf(decal, false, 50.0f) - DepthOf(scene, false, 50.0f);
	float slope;
	memcpy(&slope, &decal.slopeBias, 4);
	Check(fabs(pull - 2e-6 * 0.9999) < 1e-8 && decal.depthBias == 0 && slope == 1.0f, "a depth bias of -2e-6 brings a decal nearer by %.3g", pull);
	Check(t.funcAfter == D3DCMP_LESSEQUAL && *(const float*)&t.biasAfter == -2e-6f && t.vpAfter.MinZ > 0.99f && t.vpAfter.MaxZ == 1.0f,
		"after each draw the game's depth test, bias and viewport are back");
	// Whatever the dome's own distance: the runtime widens an empty viewport range, so it can't be left to that.
	bool skyBehind = true;
	for (float dome : { 0.11f, 1.0f, 50.0f, 1000.0f, 5000.0f })
	{
		const double skyZ = DepthOf(sky, false, dome);
		skyBehind = skyBehind && Passes(sky.zFunc, skyZ, 0.0) && !Passes(sky.zFunc, skyZ, DepthOf(scene, false, 1700.0f)) && skyZ >= 0;
	}
	Check(skyBehind, "the sky shows where nothing was drawn, and only there, whatever its dome's size");
	Check(trans.zFunc == D3DCMP_GREATER && Passes(trans.zFunc, DepthOf(trans, false, 9.9f), DepthOf(scene, false, 10.0f)) &&
			!Passes(trans.zFunc, DepthOf(trans, false, 10.1f), DepthOf(scene, false, 10.0f)),
		"transparents: hidden behind the scene, shown in front (LESS became GREATER)");
	Check(Passes(post.zFunc, DepthOf(post, true, 0.0f), mid) && !Passes(post.zFunc, DepthOf(post, true, 1.0f), mid), "a full-screen pass at z 0 is in front, at z 1 behind");
	Check(hud.c254[0] == 1.0f && hud.c254[1] == -2.0f && Passes(hud.zFunc, DepthOf(hud, false, 5.0f), mid) && !Passes(hud.zFunc, DepthOf(hud, false, 500.0f), mid),
		"draws onto the back buffer (any projection) test against the scene's depth");
}

int main(int argc, char** argv)
{
	const std::string mode = argc > 1 ? argv[1] : "alone";
	DeleteFileA(E2E_LOG);
	if (!E2E_WriteIni(mode == "all" ? E2EEffects::All() : E2EEffects()))
		return 1;
	E2E_SetIni("DepthBuffer", "StartEnabled", "1");
	if (mode == "off")
		E2E_SetIni("DepthBuffer", "Enabled", "0");
	if (!E2E_LoadPlugin())
		return 1;
	Scene s;
	if (!s.Create())
	{
		printf("FAIL  no mock device\n");
		return 1;
	}
	Scene::Tags t = s.Frame();
	CheckUntouched(s, t, "first frame (the scene isn't known yet)");
	for (int i = 0; i < 3; i++)
		t = s.Frame();
	if (mode == "off")
	{
		CheckUntouched(s, t, "Enabled=0");
		return g_failures ? 1 : 0;
	}
	CheckReversed(s, t, "running");

	// Off and on with the all-effects key.
	auto tap = [&](int vk) {
		g_keys[vk] = true;
		s.Frame();
		g_keys[vk] = false;
		return s.Frame();
	};
	tap(VK_F5);
	CheckUntouched(s, s.Frame(), "switched off (F5)");
	tap(VK_F5);
	CheckReversed(s, s.Frame(), "switched on again");

	// The game writing c254 itself: ours goes back in.
	const float theirs[8] = { 9, 9, 9, 9, 9, 9, 9, 9 };
	s.dev->SetVertexShaderConstantF(252, theirs, 4 - 1 + 0);
	CheckReversed(s, s.Frame(), "after the game wrote c252-c254");

	// A Reset to another size.
	s.W = 800;
	s.H = 450;
	D3DPRESENT_PARAMETERS pp = s.Params();
	s.dev->Reset(&pp);
	s.Targets();
	CheckUntouched(s, s.Frame(), "first frame after a Reset");
	s.Frame();
	CheckReversed(s, s.Frame(), "after a Reset to another size");
	for (int i = 0; i < 12; i++)
		s.Frame();
	Check(E2E_LogCount("Reversed depth self-check: 1 depth clear") >= 1 && E2E_LogCount("sky draw 0: our buffer") >= 1 && E2E_LogCount("ANOTHER BUFFER") == 0,
		"the self-check logs a frame's draws");
	Check(E2E_LogCount("Reversed depth buffer: switched off") == 0, "it never gave up");
	printf(g_failures ? "FAILED (%d)\n" : "all passed\n", g_failures);
	return g_failures ? 1 : 0;
}
