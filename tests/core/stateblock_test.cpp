// Recording a state block on the real Direct3D 9 runtime (a NULLREF device: no GPU needed), with some of
// the device's methods hooked in its vtable as the plugin does. The runtime rewrites the vtable in
// BeginStateBlock and EndStateBlock, which the mock d3d9 of the end-to-end tests doesn't:
//  - PassState::Create leaves every slot as it was, our hooks among them, with the watchdog held off;
//  - the hooked Set methods are recorded (called through the saved originals they would not be), and so
//    Save and Restore put back the textures, shaders' constants and viewport the passes change;
//  - recording goes through none of our hooks and doesn't change the device;
//  - KeepHooks and StateRecorder end a recording that was given up.
// Applying a block does call the device through its vtable, and so the hooks (the plugin's pass those calls
// on, FxPassthroughScope). Not checked, as a NULLREF device doesn't do them: render and sampler states (it
// doesn't return them), and c255 in the full block PassState::Create keeps as a guard (it comes back as 0).
#include <windows.h>
#include <d3d9.h>
#include <stdio.h>
#include <string.h>
#include "core/fxpass.h"
#include "common.h"

static int g_fail = 0;
static void Check(const char* what, bool ok)
{
	printf("%s: %s\n", what, ok ? "yes" : "NO");
	g_fail += !ok;
}

static core::DeviceFns g_orig;
static int g_hookCalls = 0, g_locks = 0, g_unlocks = 0;
static HRESULT __stdcall h_SetTexture(IDirect3DDevice9* d, DWORD s, IDirect3DBaseTexture9* t)
{
	g_hookCalls++;
	return g_orig.SetTexture(d, s, t);
}
static HRESULT __stdcall h_SetViewport(IDirect3DDevice9* d, const D3DVIEWPORT9* v)
{
	g_hookCalls++;
	return g_orig.SetViewport(d, v);
}
static HRESULT __stdcall h_SetVertexShaderConstantF(IDirect3DDevice9* d, UINT r, const float* c, UINT n)
{
	g_hookCalls++;
	return g_orig.SetVertexShaderConstantF(d, r, c, n);
}

int main()
{
	IDirect3D9* d3d = Direct3DCreate9(D3D_SDK_VERSION);
	IDirect3DDevice9* dev = nullptr;
	D3DPRESENT_PARAMETERS pp = {};
	pp.Windowed = TRUE;
	pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
	pp.hDeviceWindow = CreateWindowA("STATIC", "stateblock", WS_OVERLAPPEDWINDOW, 0, 0, 640, 640, 0, 0, 0, 0);
	pp.BackBufferWidth = pp.BackBufferHeight = 640;
	if (!d3d || FAILED(d3d->CreateDevice(0, D3DDEVTYPE_NULLREF, pp.hDeviceWindow, D3DCREATE_SOFTWARE_VERTEXPROCESSING, &pp, &dev)) || !dev)
	{
		printf("no NULLREF device: NO\n");
		return 1;
	}
	void** vt = *(void***)dev;
	auto save = [&](auto& fn, int slot) { memcpy(&fn, &vt[slot], sizeof(void*)); };
	save(g_orig.SetRenderTarget, 37);
	save(g_orig.SetDepthStencilSurface, 39);
	save(g_orig.GetDepthStencilSurface, 40);
	save(g_orig.SetViewport, 47);
	save(g_orig.SetTexture, 65);
	save(g_orig.SetSamplerState, 69);
	save(g_orig.SetVertexShader, 92);
	save(g_orig.SetVertexShaderConstantF, 94);
	save(g_orig.SetPixelShader, 107);
	g_orig.LockHooks = [] { g_locks++; };
	g_orig.UnlockHooks = [] { g_unlocks++; };
	core::SetDeviceFns(g_orig);
	auto hook = [&](int slot, void* p) { return WriteMemory((uintptr_t)&vt[slot], &p, sizeof(p)); };
	Check("hooks in", hook(47, (void*)h_SetViewport) && hook(65, (void*)h_SetTexture) && hook(94, (void*)h_SetVertexShaderConstantF));

	IDirect3DTexture9 *game = nullptr, *ours = nullptr;
	dev->CreateTexture(4, 4, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &game, nullptr);
	dev->CreateTexture(4, 4, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &ours, nullptr);
	const float gameC[4] = { 1, 2, 3, 4 }, oursC[4] = { 9, 9, 9, 9 };
	const D3DVIEWPORT9 gameVp = { 0, 0, 100, 100, 0.0f, 0.5f }, oursVp = { 0, 0, 50, 50, 0.0f, 1.0f };
	auto set = [&](IDirect3DTexture9* t, const float* c, const D3DVIEWPORT9& v) {
		g_orig.SetTexture(dev, 3, t);
		g_orig.SetVertexShaderConstantF(dev, core::kJitterRegister, c, 1);
		g_orig.SetViewport(dev, &v);
	};
	auto isGames = [&] {
		IDirect3DBaseTexture9* t = nullptr;
		float c[4] = {};
		D3DVIEWPORT9 v = {};
		dev->GetTexture(3, &t);
		dev->GetVertexShaderConstantF(core::kJitterRegister, c, 1);
		dev->GetViewport(&v);
		if (t)
			t->Release();
		return t == game && memcmp(c, gameC, sizeof(c)) == 0 && v.Width == 100 && v.MaxZ == 0.5f;
	};

	void* before[119];
	memcpy(before, vt, sizeof(before));
	set(game, gameC, gameVp);
	g_hookCalls = 0;
	{
		core::StateRecorder rec(dev);
		rec.SetTexture(3, nullptr);
		rec.SetVertexShaderConstantF(core::kJitterRegister, oursC, 1);
		rec.SetViewport(&oursVp);
		IDirect3DStateBlock9* b = nullptr;
		Check("a block is recorded", SUCCEEDED(rec.Begun()) && SUCCEEDED(rec.End(&b)) && b);
		if (b)
			b->Release();
	}
	Check("recording goes through no hook", g_hookCalls == 0);
	Check("recording leaves the device's state alone", isGames());
	Check("the watchdog was held off, and let go", g_locks == 1 && g_unlocks == 1);

	core::PassState state;
	Check("the pass state is recorded", SUCCEEDED(state.Create(dev, { 4, 9 })) && state.Ready());
	Check("every method is back in the vtable, the hooks too", *(void***)dev == vt && memcmp(before, vt, sizeof(before)) == 0);

	if (state.Ready())
	{
		set(game, gameC, gameVp);
		state.Save(dev);
		set(ours, oursC, oursVp);
		state.Restore(dev);
		Check("texture, constant and viewport put back after the passes", isGames());
	}
	g_hookCalls = 0;
	dev->SetTexture(3, nullptr);
	Check("the hook still gets the game's calls", g_hookCalls == 1);

	{
		core::StateRecorder given(dev); // no End
	}
	IDirect3DStateBlock9* block = nullptr;
	Check("a recording given up is ended", memcmp(before, vt, sizeof(before)) == 0 && g_locks == g_unlocks);
	{
		core::StateRecorder again(dev);
		Check("... so another can begin", SUCCEEDED(again.Begun()) && SUCCEEDED(again.End(&block)) && block);
	}
	if (block)
		block->Release();
	state.Release();
	game->Release();
	ours->Release();
	printf(g_fail ? "FAILED (%d)\n" : "all passed\n", g_fail);
	return g_fail ? 1 : 0;
}
