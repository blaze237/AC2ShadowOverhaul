// Plumbing every effect's fullscreen passes share: the original device functions, saving and
// restoring the game's state around the passes, the fullscreen triangle, render target textures.
//
// The effects draw their passes in the middle of the game's frame, through the original (unhooked)
// device functions, so no effect (and not the frame dump) sees another's draws. Everything they
// touch is put back before the game's next call.
#pragma once

#include <windows.h>
#include <d3d9.h>

namespace core
{

// The original (unhooked) device functions, filled in by the hooks (framedump.cpp HookDevice).
struct DeviceFns
{
	HRESULT(__stdcall* Reset)(IDirect3DDevice9*, D3DPRESENT_PARAMETERS*);
	HRESULT(__stdcall* CreateTexture)(IDirect3DDevice9*, UINT, UINT, UINT, DWORD, D3DFORMAT, D3DPOOL, IDirect3DTexture9**, HANDLE*);
	HRESULT(__stdcall* StretchRect)(IDirect3DDevice9*, IDirect3DSurface9*, const RECT*, IDirect3DSurface9*, const RECT*, D3DTEXTUREFILTERTYPE);
	HRESULT(__stdcall* ColorFill)(IDirect3DDevice9*, IDirect3DSurface9*, const RECT*, D3DCOLOR);
	HRESULT(__stdcall* SetRenderTarget)(IDirect3DDevice9*, DWORD, IDirect3DSurface9*);
	HRESULT(__stdcall* SetDepthStencilSurface)(IDirect3DDevice9*, IDirect3DSurface9*);
	HRESULT(__stdcall* GetDepthStencilSurface)(IDirect3DDevice9*, IDirect3DSurface9**); // what is really bound (core/reversez.h)
	HRESULT(__stdcall* SetViewport)(IDirect3DDevice9*, const D3DVIEWPORT9*);
	HRESULT(__stdcall* SetTexture)(IDirect3DDevice9*, DWORD, IDirect3DBaseTexture9*);
	HRESULT(__stdcall* SetSamplerState)(IDirect3DDevice9*, DWORD, D3DSAMPLERSTATETYPE, DWORD);
	HRESULT(__stdcall* DrawPrimitiveUP)(IDirect3DDevice9*, D3DPRIMITIVETYPE, UINT, const void*, UINT);
	HRESULT(__stdcall* CreateVertexShader)(IDirect3DDevice9*, const DWORD*, IDirect3DVertexShader9**);
	HRESULT(__stdcall* SetVertexShader)(IDirect3DDevice9*, IDirect3DVertexShader9*);
	HRESULT(__stdcall* SetVertexShaderConstantF)(IDirect3DDevice9*, UINT, const float*, UINT);
	HRESULT(__stdcall* CreatePixelShader)(IDirect3DDevice9*, const DWORD*, IDirect3DPixelShader9**);
	HRESULT(__stdcall* SetPixelShader)(IDirect3DDevice9*, IDirect3DPixelShader9*);
	// Hold the hook watchdog off while the vtable is changed (KeepHooks). Null in the unit tests.
	void (*LockHooks)();
	void (*UnlockHooks)();
};
void SetDeviceFns(const DeviceFns& fns);
const DeviceFns& Orig();

// Keeps our hooks (and any overlay's) in the device's vtable across something that records a state
// block. BeginStateBlock makes the runtime write its own methods over the whole vtable, with recording
// versions of the Set methods, and EndStateBlock puts its ordinary ones there (measured on the real
// d3d9.dll with a NULLREF device, 2026-12; a wrapper such as ReShade's d3d9.dll has a vtable of its own,
// which stays). Without this every recording took all the hooks away, and used up one of the watchdog's
// few repairs. What the vtable held before is put back at the end of the scope.
class KeepHooks
{
public:
	explicit KeepHooks(IDirect3DDevice9* dev);
	~KeepHooks();
	KeepHooks(const KeepHooks&) = delete;
	KeepHooks& operator=(const KeepHooks&) = delete;
	void* Before(int slot) const { return m_slots[slot]; }

private:
	enum { kSlots = 119 }; // IDirect3DDevice9's methods
	IDirect3DDevice9* m_dev;
	void** m_vt;
	void* m_slots[kSlots];
	void (*m_unlock)();
};

// Records a state block. While recording, set the state through these, or through the device for the
// methods we don't hook: the original functions saved by the hooks (Orig()) are not the recording ones,
// so on the real runtime their calls went to the device and not into the block.
class StateRecorder
{
public:
	explicit StateRecorder(IDirect3DDevice9* dev); // BeginStateBlock
	~StateRecorder();                              // ends a recording End wasn't called for
	HRESULT Begun() const { return m_begun; }
	HRESULT End(IDirect3DStateBlock9** block);
	void SetTexture(DWORD sampler, IDirect3DBaseTexture9* t);
	void SetSamplerState(DWORD sampler, D3DSAMPLERSTATETYPE type, DWORD value);
	void SetVertexShader(IDirect3DVertexShader9* vs);
	void SetPixelShader(IDirect3DPixelShader9* ps);
	void SetVertexShaderConstantF(UINT reg, const float* c, UINT count);
	void SetViewport(const D3DVIEWPORT9* vp);

private:
	template <class Fn> Fn Method(int slot, Fn orig) const;
	KeepHooks m_keep; // first: the hooks go back after everything else
	IDirect3DDevice9* m_dev;
	HRESULT m_begun;
	bool m_open;
};

// The vertex shader constant that holds TAA's jitter (taa/vsjitter.h kJitterReg): the game's
// rewritten vertex shaders add c255.xy * clip.w to their position. It is non-zero while the game
// draws its scene, which is when AO, SSGI and the volumetrics run their passes.
enum { kJitterRegister = 255 };

// IID_IDirect3DTexture9, for GetContainer (a surface's texture), without linking dxguid.
inline const GUID kIID_Texture9 = { 0x85c31227, 0x3de5, 0x4f00, { 0x9b, 0x3a, 0xf1, 0x1a, 0xc3, 0x8c, 0x18, 0xb5 } };

// What an effect's passes change beyond what every pass does, for PassState's state block. Every
// block holds BeginPasses' render states and the blend states (SRCBLEND, DESTBLEND, BLENDOP), both
// shaders, the viewport, the scissor rectangle, c255 and the texture on every sampler (0-15, the
// displacement map and the vertex samplers: TAA and motion blur unbind the scene colour wherever the
// game left it bound).
// Anything a pass sets that isn't in its block stays changed for the game afterwards: keep these in
// step with the passes.
struct PassStateDesc
{
	DWORD samplers = 0;    // every sampler state of samplers 0 to samplers - 1
	UINT psConstants = 0;  // pixel shader float constants c0 to c(psConstants - 1)
	const D3DRENDERSTATETYPE* renderStates = nullptr; // more render states
	UINT renderStateCount = 0;
};

// The game's state around an effect's passes.
class PassState
{
public:
	// The state block, recorded from `desc` (D3DPOOL_DEFAULT: released before a Reset). Recorded
	// rather than D3DSBT_ALL, which captures and applies every render, sampler and texture stage
	// state, transform and all 480 float constants: several times a frame that cost CPU time.
	HRESULT Create(IDirect3DDevice9* dev, const PassStateDesc& desc);
	void Release();
	bool Ready() const { return m_block != nullptr; }

	// Saves everything the passes touch. The state block holds the render and sampler states,
	// shaders, constants, textures, viewport and scissor rectangle the passes set or that come with
	// their targets (PassStateDesc); render targets, the depth buffer and the vertex input are saved
	// by hand (state blocks don't hold render targets or depth; the vertex input isn't recorded in
	// the block). The game draws instanced geometry
	// (foliage), and our DrawPrimitiveUP calls reset stream 0 and must run with instancing off: a
	// stale stream or frequency on the game's next instanced draw shows up as long stretched
	// triangles. So the streams and their frequencies are saved too, and instancing is switched off
	// here.
	void Save(IDirect3DDevice9* dev);
	// Fullscreen pass setup: no depth buffer, render targets 1-3 unbound, `decl` and `vs`, and the
	// render states every pass wants (no depth / stencil / alpha test, no blending or culling, all
	// colour channels written, no sRGB, fog or clip planes). c255 (TAA's jitter) is set to 0: our
	// fullscreen vertex shaders are created through the original function, so they are never
	// rewritten to read it, but no pass should run with the scene's jitter in place either way.
	void BeginPasses(IDirect3DDevice9* dev, IDirect3DVertexDeclaration9* decl, IDirect3DVertexShader9* vs);
	// Puts all of it back and drops the references Save took. Called, like Create, with the hooks passing
	// this thread's calls through (features.h FxPassthroughScope): the runtime applies a state block
	// through the device's vtable.
	void Restore(IDirect3DDevice9* dev);

private:
	enum { kStreams = 8 };
	IDirect3DStateBlock9* m_block = nullptr;
	IDirect3DSurface9* m_rt[4] = {};
	IDirect3DSurface9* m_ds = nullptr;
	IDirect3DVertexBuffer9* m_vb[kStreams] = {};
	UINT m_offset[kStreams] = {}, m_stride[kStreams] = {}, m_freq[kStreams] = {};
	IDirect3DIndexBuffer9* m_ib = nullptr;
	IDirect3DVertexDeclaration9* m_decl = nullptr;
	DWORD m_fvf = 0;
};

// The vertex declaration of the fullscreen triangle (float4 position), for every effect's passes.
// One per device: a new device gets its own (the last one's is released).
IDirect3DVertexDeclaration9* FullscreenDecl(IDirect3DDevice9* dev);
void ReleaseFullscreenDecl(); // the game is making a new device: it would keep the last one alive
// A triangle covering the target (the vertex shaders pass the position through).
void DrawFullscreen(IDirect3DDevice9* dev);
// Render target 0 and a viewport covering it.
void SetTarget(IDirect3DDevice9* dev, IDirect3DSurface9* s, UINT w, UINT h);
// Clamped sampling without mipmaps, point or linear filtered, no mip bias. (Through the original
// function, so TAA's mip bias, which it adds to the game's own SetSamplerState calls and to samplers
// 0-15 while the scene is drawn, is replaced by 0 for our passes; the state block puts it back.)
void SetSamplerClamp(IDirect3DDevice9* dev, DWORD sampler, D3DTEXTUREFILTERTYPE filter);

// A render target texture and its surface (D3DPOOL_DEFAULT: released before a Reset).
struct RenderTarget
{
	IDirect3DTexture9* tex = nullptr;
	IDirect3DSurface9* surf = nullptr;
	HRESULT Create(IDirect3DDevice9* dev, UINT w, UINT h, D3DFORMAT fmt, UINT levels = 1); // surf: level 0
	void Release();
};

// Releases a device object an effect made and forgets it (the effects' shaders when the game's
// device is replaced by a new one: their *_OnDeviceDestroyed).
template <class T> inline void ReleaseObject(T*& p)
{
	if (p)
		p->Release();
	p = nullptr;
}

// Creating render targets or a state block can fail for a while and then work again: video memory
// runs short after an alt-tab or a resolution change, and the game is a 32-bit process. So an effect
// doesn't give up for good on such a failure: it releases what it made, and tries again after a
// pause that grows with each failure in a row (kFirstWait frames, doubling up to kMaxWait, about
// half a minute at 60 fps), so a lasting shortage doesn't cost a creation attempt (and a log line)
// every frame. A success or a device Reset starts afresh. What can't get better (missing caps,
// shaders the driver won't create) still switches the effect off for good, as before.
//
// Counted in presented frames (Scene().frame): nothing is retried while the game presents nothing,
// and the end-to-end tests can step through the pause.
class CreateRetry
{
public:
	enum { kFirstWait = 60, kMaxWait = 1920 };
	explicit CreateRetry(const char* effect) : m_effect(effect) {}
	bool Due() const; // the resources may be created now (no failure, or its pause is over)
	// Logs the failure (only the first few of a run, so a lasting shortage doesn't fill the log) and
	// starts the pause. The caller releases what it made.
	void Failed(const char* what, HRESULT hr);
	void Succeeded(); // logs a recovery after failures
	void Reset() { m_failures = 0; } // after a device Reset: video memory is freed, try at once
	bool Waiting() const { return m_failures != 0; } // the last attempt failed (for the menus' status)

private:
	const char* m_effect;
	unsigned m_failures = 0; // in a row
	unsigned m_retryFrame = 0;
};

} // namespace core
