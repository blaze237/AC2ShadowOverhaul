// Fake d3d9.dll for the end-to-end tests on a machine without a Direct3D 9 adapter. Sits next to
// the test exe (AssassinsCreedIIGame.exe) exactly like a ReShade d3d9.dll proxy would.
//
// It keeps the device state the plugin reads and restores (constants, textures, sampler and render
// states, shaders, viewport, targets, depth, stream frequencies). Created state blocks snapshot
// everything but render targets and depth, like the real runtime's D3DSBT_ALL; recorded ones
// (BeginStateBlock / EndStateBlock) only what was set while recording. It records what the tests check
// (see mock_api.h): AO counters, the SSGI view of the game's draws, and a log of every draw.
// Drawing an INTZ texture into a target marks it as a depth copy, which GetRenderTargetData then
// fills with a fake depth minus an "object" (for the frame dump's depth comparison).
#include "mock_gen.h"
#include "mock_api.h"
#include <stdio.h>
#include <string.h>
#include <new>
#include <vector>

static const GUID kIID_Tex = { 0x85c31227, 0x3de5, 0x4f00, { 0x9b, 0x3a, 0xf1, 0x1a, 0xc3, 0x8c, 0x18, 0xb5 } };
static const D3DFORMAT kINTZ = (D3DFORMAT)MAKEFOURCC('I', 'N', 'T', 'Z');

static MockAoStats g_ao;
static MockGiStats g_gi;
static MockLog g_log;
extern "C" __declspec(dllexport) MockAoStats* WINAPI MockGetStats() { return &g_ao; }
extern "C" __declspec(dllexport) MockGiStats* WINAPI MockGetGiStats() { return &g_gi; }
extern "C" __declspec(dllexport) MockLog* WINAPI MockGetLog() { return &g_log; }

// The next n render target textures fail with D3DERR_OUTOFVIDEOMEMORY (a passing shortage).
static int g_failRenderTargets = 0, g_failSkip = 0;
extern "C" __declspec(dllexport) void WINAPI MockFailRenderTargets(int n) { g_failRenderTargets = n, g_failSkip = 0; }
extern "C" __declspec(dllexport) void WINAPI MockFailRenderTargetsAfter(int skip, int n) { g_failRenderTargets = n, g_failSkip = skip; }
static int g_renderTargetCount = 4;
extern "C" __declspec(dllexport) void WINAPI MockSetRenderTargetCount(int n) { g_renderTargetCount = n; }
static int g_failResets = 0;
extern "C" __declspec(dllexport) void WINAPI MockFailResets(int n) { g_failResets = n; }
// The next n CreateDevice calls fail.
static int g_failDevices = 0;
extern "C" __declspec(dllexport) void WINAPI MockFailCreateDevice(int n) { g_failDevices = n; }
// The next device is made at the address of one that is gone (its memory given out again).
static bool g_reuseDevice = false;
extern "C" __declspec(dllexport) void WINAPI MockReuseDeviceAddress() { g_reuseDevice = true; }
// The shader model the devices' caps give.
static int g_shaderModel = 3;
extern "C" __declspec(dllexport) void WINAPI MockSetShaderModel(int major) { g_shaderModel = major; }
// Creating the shader with this bytecode fails, or with `all` every shader (null, false: none).
static const DWORD* g_failShader = nullptr;
static bool g_failShaders = false;
extern "C" __declspec(dllexport) void WINAPI MockFailShaders(const DWORD* code, bool all)
{
	g_failShader = code;
	g_failShaders = all;
}
static bool ShaderFails(const DWORD* code)
{
	if (g_failShaders)
		return true;
	for (size_t i = 0; g_failShader && code[i] == g_failShader[i]; i++)
		if (code[i] == 0x0000FFFF)
			return true;
	return false;
}
// Timestamp queries: 0 as before (nothing made, no error), 1 there, 2 not supported. With 1, the next
// `fail` creations fail.
static int g_queries = 0, g_failQueries = 0;
extern "C" __declspec(dllexport) void WINAPI MockSetQueries(int mode, int fail)
{
	g_queries = mode;
	g_failQueries = fail;
}
// Called inside the original Present and EndScene, like an overlay with a detour in d3d9.dll's code.
typedef void(WINAPI* PFN_Overlay)(IDirect3DDevice9* dev, bool present);
static PFN_Overlay g_overlay = nullptr;
extern "C" __declspec(dllexport) void WINAPI MockSetOverlay(PFN_Overlay f) { g_overlay = f; }
// The device was created with D3DCREATE_PUREDEVICE: its shader constants can't be read back.
static bool g_pureDevice = false;

struct MockTexture;
struct MockDevice;

// Every object holds a reference on its device while it has references of its own, as in the runtime.
static void DeviceAddRef(MockDevice* dev);
static void DeviceRelease(MockDevice* dev);
static HRESULT OwnerDevice(MockDevice* dev, IDirect3DDevice9** out);
// The device whose method makes the object.
static MockDevice* g_maker = nullptr;
struct DeviceRef
{
	MockDevice* dev = g_maker;
	DeviceRef() { DeviceAddRef(dev); }
	void Up(LONG refWas, LONG held = 0)
	{
		if (refWas == held)
			DeviceAddRef(dev);
	}
	void Down(LONG refNow, LONG held = 0)
	{
		if (refNow == held)
			DeviceRelease(dev);
	}
};

struct MockSurface : Gen_IDirect3DSurface9
{
	LONG ref = 1;
	D3DSURFACE_DESC desc = {};
	MockTexture* container = nullptr;
	bool depthCopy = false; // an INTZ texture was drawn into this target (see DrawPrimitiveUP)
	DeviceRef owner;
	LONG held = 0; // references that aren't the game's: 1 for a texture's level, the back buffer...
	void HeldInside() { held = 1; DeviceRelease(owner.dev); }
	std::vector<unsigned char> data;
	UINT Bpp() const { return desc.Format == D3DFMT_R32F || desc.Format == D3DFMT_A8R8G8B8 || desc.Format == D3DFMT_X8R8G8B8 ? 4 : desc.Format == D3DFMT_R16F ? 2 : 8; }
	void Alloc()
	{
		if (data.empty())
			data.resize((size_t)desc.Width * desc.Height * Bpp());
	}
	STDMETHOD(LockRect)(D3DLOCKED_RECT* lr, const RECT*, DWORD) override
	{
		Alloc();
		lr->pBits = data.data();
		lr->Pitch = desc.Width * Bpp();
		return S_OK;
	}
	STDMETHOD(UnlockRect)() override { return S_OK; }
	STDMETHOD_(ULONG, AddRef)() override
	{
		owner.Up(ref, held);
		return ++ref;
	}
	STDMETHOD_(ULONG, Release)() override // never freed (keeps pointers unique)
	{
		owner.Down(--ref, held);
		return ref;
	}
	STDMETHOD(GetDevice)(IDirect3DDevice9** out) override { return OwnerDevice(owner.dev, out); }
	STDMETHOD(GetDesc)(D3DSURFACE_DESC* d) override
	{
		g_log.surfaceGetDescs++;
		*d = desc;
		return S_OK;
	}
	STDMETHOD(GetContainer)(REFIID riid, void** out) override;
};

struct MockTexture : Gen_IDirect3DTexture9
{
	LONG ref = 1;
	MockSurface* levels[4] = {};
	DWORD count = 0;
	DeviceRef owner;
	STDMETHOD_(ULONG, AddRef)() override
	{
		owner.Up(ref);
		return ++ref;
	}
	STDMETHOD_(ULONG, Release)() override
	{
		owner.Down(--ref);
		return ref;
	}
	STDMETHOD(GetDevice)(IDirect3DDevice9** out) override { return OwnerDevice(owner.dev, out); }
	STDMETHOD_(DWORD, GetLevelCount)() override { return count; }
	STDMETHOD_(D3DRESOURCETYPE, GetType)() override { return D3DRTYPE_TEXTURE; }
	STDMETHOD(GetLevelDesc)(UINT i, D3DSURFACE_DESC* d) override
	{
		if (i >= count)
			return D3DERR_INVALIDCALL;
		*d = levels[i]->desc;
		return S_OK;
	}
	STDMETHOD(GetSurfaceLevel)(UINT i, IDirect3DSurface9** out) override
	{
		if (i >= count)
			return D3DERR_INVALIDCALL;
		levels[i]->AddRef();
		*out = levels[i];
		return S_OK;
	}
};

HRESULT MockSurface::GetContainer(REFIID riid, void** out)
{
	g_log.surfaceGetContainers++;
	if (container && IsEqualGUID(riid, kIID_Tex))
	{
		container->AddRef();
		*out = static_cast<IDirect3DTexture9*>(container);
		return S_OK;
	}
	*out = nullptr;
	return E_NOINTERFACE;
}

static MockSurface* NewSurface(UINT w, UINT h, D3DFORMAT f, DWORD usage, D3DMULTISAMPLE_TYPE ms = D3DMULTISAMPLE_NONE)
{
	auto s = new MockSurface;
	s->desc.Width = w;
	s->desc.Height = h;
	s->desc.Format = f;
	s->desc.Usage = usage;
	s->desc.MultiSampleType = ms;
	s->desc.Type = D3DRTYPE_SURFACE;
	return s;
}

template <class I> struct MockUnknown : I
{
	LONG ref = 1;
	DeviceRef owner;
	STDMETHOD(QueryInterface)(REFIID, void** out) override
	{
		*out = nullptr;
		return E_NOINTERFACE;
	}
	STDMETHOD_(ULONG, AddRef)() override
	{
		owner.Up(ref);
		return ++ref;
	}
	STDMETHOD_(ULONG, Release)() override
	{
		if (ref <= 0)
			return 0;
		owner.Down(--ref);
		return ref;
	}
	STDMETHOD(GetDevice)(IDirect3DDevice9** out) override { return OwnerDevice(owner.dev, out); }
};

static std::vector<DWORD> CopyCode(const DWORD* code)
{
	std::vector<DWORD> v;
	for (size_t i = 0; code; i++)
	{
		v.push_back(code[i]);
		if (code[i] == 0x0000FFFF)
			break;
	}
	return v;
}

// Counted like the real runtime's (Release returns what is left), but never freed, so pointers
// stay unique and a test can still ask how many references one has (MockPsRef).
struct MockPS : Gen_IDirect3DPixelShader9
{
	std::vector<DWORD> code;
	LONG ref = 1;
	DeviceRef owner;
	STDMETHOD_(ULONG, AddRef)() override
	{
		owner.Up(ref);
		if (ref++ == 0)
			g_gi.psLive++;
		return ref;
	}
	STDMETHOD_(ULONG, Release)() override
	{
		if (ref <= 0)
		{
			g_gi.psOverReleased++; // the real runtime would have freed it already
			return 0;
		}
		if (--ref == 0)
			g_gi.psLive--;
		owner.Down(ref);
		return ref;
	}
	STDMETHOD(GetFunction)(void* data, UINT* size) override
	{
		*size = (UINT)(code.size() * 4);
		if (data)
			memcpy(data, code.data(), code.size() * 4);
		return S_OK;
	}
};

extern "C" __declspec(dllexport) LONG WINAPI MockPsRef(IDirect3DPixelShader9* ps) { return ps ? static_cast<MockPS*>(ps)->ref : 0; }

struct MockVS : MockUnknown<IDirect3DVertexShader9>
{
	std::vector<DWORD> code;
	STDMETHOD(GetFunction)(void* data, UINT* size) override
	{
		*size = (UINT)(code.size() * 4);
		if (data)
			memcpy(data, code.data(), code.size() * 4);
		return S_OK;
	}
};

struct MockDecl : MockUnknown<IDirect3DVertexDeclaration9>
{
	STDMETHOD(GetDeclaration)(D3DVERTEXELEMENT9*, UINT* n) override
	{
		*n = 0;
		return S_OK;
	}
};

// Vertex and index buffers: their size and what was written (kept, so pointers stay unique).
template <class I, class Desc> struct MockBuffer : MockUnknown<I>
{
	std::vector<unsigned char> data;
	STDMETHOD(SetPrivateData)(REFGUID, const void*, DWORD, DWORD) override { return S_OK; }
	STDMETHOD(GetPrivateData)(REFGUID, void*, DWORD*) override { return D3DERR_NOTFOUND; }
	STDMETHOD(FreePrivateData)(REFGUID) override { return S_OK; }
	STDMETHOD_(DWORD, SetPriority)(DWORD) override { return 0; }
	STDMETHOD_(DWORD, GetPriority)() override { return 0; }
	STDMETHOD_(void, PreLoad)() override {}
	STDMETHOD_(D3DRESOURCETYPE, GetType)() override { return D3DRTYPE_VERTEXBUFFER; }
	STDMETHOD(Lock)(UINT at, UINT, void** p, DWORD) override
	{
		*p = data.data() + at;
		return S_OK;
	}
	STDMETHOD(Unlock)() override { return S_OK; }
	STDMETHOD(GetDesc)(Desc*) override { return E_NOTIMPL; }
};

// Finished at once; the timestamps are a millisecond apart.
struct MockQuery : MockUnknown<IDirect3DQuery9>
{
	D3DQUERYTYPE type = D3DQUERYTYPE_TIMESTAMP;
	UINT64 stamp = 0;
	STDMETHOD_(D3DQUERYTYPE, GetType)() override { return type; }
	STDMETHOD_(DWORD, GetDataSize)() override { return type == D3DQUERYTYPE_TIMESTAMPDISJOINT ? sizeof(BOOL) : sizeof(UINT64); }
	STDMETHOD(Issue)(DWORD) override
	{
		static UINT64 clock = 0;
		stamp = clock += 1000;
		return S_OK;
	}
	STDMETHOD(GetData)(void* out, DWORD size, DWORD) override
	{
		const UINT64 v = type == D3DQUERYTYPE_TIMESTAMPDISJOINT ? 0 : type == D3DQUERYTYPE_TIMESTAMPFREQ ? 1000000 : stamp;
		memcpy(out, &v, size < sizeof(v) ? size : sizeof(v));
		return S_OK;
	}
};

// The state a D3DSBT_ALL state block holds (not render targets or depth).
struct State
{
	float vsConst[256][4] = {}, psConst[224][4] = {};
	IDirect3DBaseTexture9* tex[21] = {};
	DWORD samp[21][14] = {};
	DWORD rs[256] = {};
	IDirect3DVertexShader9* vs = nullptr;
	IDirect3DPixelShader9* ps = nullptr;
	D3DVIEWPORT9 vp = {};
	RECT scissor = {};
	State()
	{
		// The runtime's defaults for the render states the tests look at.
		rs[D3DRS_ZENABLE] = TRUE;
		rs[D3DRS_ZWRITEENABLE] = TRUE;
		rs[D3DRS_ZFUNC] = D3DCMP_LESSEQUAL;
		rs[D3DRS_SRCBLEND] = D3DBLEND_ONE;
		rs[D3DRS_DESTBLEND] = D3DBLEND_ZERO;
		rs[D3DRS_BLENDOP] = D3DBLENDOP_ADD;
		rs[D3DRS_COLORWRITEENABLE] = 0xF;
	}
};

// Which parts of State a state block holds: all of them for CreateStateBlock, what was set while
// recording for EndStateBlock (as in the runtime, Capture and Apply then touch only those).
struct StateMask
{
	bool vsConst[256] = {}, psConst[224] = {};
	bool tex[21] = {};
	bool samp[21][14] = {};
	bool rs[256] = {};
	bool vs = false, ps = false, vp = false, scissor = false;
	void SetAll() { memset(this, 1, sizeof(*this)); }
};

static void CopyMasked(State& to, const State& from, const StateMask& m)
{
	for (int i = 0; i < 256; i++)
		if (m.vsConst[i])
			memcpy(to.vsConst[i], from.vsConst[i], 16);
	for (int i = 0; i < 224; i++)
		if (m.psConst[i])
			memcpy(to.psConst[i], from.psConst[i], 16);
	for (int i = 0; i < 21; i++)
	{
		if (m.tex[i])
			to.tex[i] = from.tex[i];
		for (int t = 0; t < 14; t++)
			if (m.samp[i][t])
				to.samp[i][t] = from.samp[i][t];
	}
	for (int i = 0; i < 256; i++)
		if (m.rs[i])
			to.rs[i] = from.rs[i];
	if (m.vs)
		to.vs = from.vs;
	if (m.ps)
		to.ps = from.ps;
	if (m.vp)
		to.vp = from.vp;
	if (m.scissor)
		to.scissor = from.scissor;
}

struct MockStateBlock : MockUnknown<IDirect3DStateBlock9>
{
	State* live = nullptr;
	State saved;
	StateMask mask;
	int captures = 0, applies = 0;
	STDMETHOD(Capture)() override
	{
		captures++;
		CopyMasked(saved, *live, mask);
		return S_OK;
	}
	STDMETHOD(Apply)() override
	{
		applies++;
		CopyMasked(*live, saved, mask);
		return S_OK;
	}
};

// Sampler slot: 0-15 pixel samplers, 16 the displacement map sampler, 17-20 vertex samplers.
static int Slot(DWORD stage)
{
	if (stage < 16)
		return (int)stage;
	if (stage >= D3DDMAPSAMPLER && stage <= D3DVERTEXTEXTURESAMPLER3)
		return 16 + (int)(stage - D3DDMAPSAMPLER);
	return -1;
}

static bool Declares(const std::vector<DWORD>& code, DWORD tok)
{
	for (size_t i = 0; i + 2 < code.size(); i++)
		if ((code[i] & 0xFFFF) == 0x1F && code[i + 2] == tok)
			return true;
	return false;
}
static bool WritesOC2(const std::vector<DWORD>& code)
{
	for (DWORD t : code)
		if ((t & 0x80000000u) && ((t >> 28) & 7) == 0 && ((t >> 8) & 0x18) == 8 && (t & 0x7FF) == 2 && (t & 0x000F0000))
			return true; // a COLOROUT (8) register 2 destination
	return false;
}

struct MockDevice : Gen_IDirect3DDevice9
{
	State st;
	IDirect3DSurface9* rts[4] = {};
	IDirect3DSurface9* ds = nullptr;
	MockSurface* bb = nullptr;
	MockSurface* autoDs = nullptr;
	MockStateBlock* lastSb = nullptr;
	UINT freq[8] = { 1, 1, 1, 1, 1, 1, 1, 1 };
	LONG refs = 1; // the game's and one for each object; 0: the device is gone
	bool Gone()
	{
		g_log.goneDeviceCalls += refs <= 0;
		return refs <= 0;
	}

	void CreateSwapChain(const D3DPRESENT_PARAMETERS* pp)
	{
		g_maker = this;
		bb = NewSurface(pp->BackBufferWidth, pp->BackBufferHeight, pp->BackBufferFormat, D3DUSAGE_RENDERTARGET, pp->MultiSampleType);
		autoDs = NewSurface(pp->BackBufferWidth, pp->BackBufferHeight, pp->AutoDepthStencilFormat, D3DUSAGE_DEPTHSTENCIL, pp->MultiSampleType);
		bb->HeldInside();
		autoDs->HeldInside();
		memset(rts, 0, sizeof(rts));
		rts[0] = bb;
		ds = autoDs;
		st = State();
		st.vp = { 0, 0, pp->BackBufferWidth, pp->BackBufferHeight, 0, 1 };
		st.scissor = { 0, 0, (LONG)pp->BackBufferWidth, (LONG)pp->BackBufferHeight };
	}
	MockDevice(const D3DPRESENT_PARAMETERS* pp) { CreateSwapChain(pp); }
	STDMETHOD_(ULONG, AddRef)() override
	{
		Gone();
		return ++refs;
	}
	STDMETHOD_(ULONG, Release)() override { return refs > 0 ? --refs : 0; } // never freed
	STDMETHOD(GetDirect3D)(IDirect3D9** out) override;
	STDMETHOD(GetDeviceCaps)(D3DCAPS9* caps) override
	{
		memset(caps, 0, sizeof(*caps));
		caps->DeviceType = D3DDEVTYPE_HAL;
		caps->NumSimultaneousRTs = (DWORD)g_renderTargetCount;
		caps->PrimitiveMiscCaps = D3DPMISCCAPS_MRTINDEPENDENTBITDEPTHS | D3DPMISCCAPS_MRTPOSTPIXELSHADERBLENDING;
		caps->PixelShaderVersion = D3DPS_VERSION(g_shaderModel, 0);
		caps->VertexShaderVersion = D3DVS_VERSION(g_shaderModel, 0);
		caps->MaxPixelShader30InstructionSlots = 32768;
		caps->MaxPShaderInstructionsExecuted = 65535;
		caps->StretchRectFilterCaps = D3DPTFILTERCAPS_MINFPOINT | D3DPTFILTERCAPS_MAGFPOINT | D3DPTFILTERCAPS_MINFLINEAR | D3DPTFILTERCAPS_MAGFLINEAR;
		return S_OK;
	}

	// ---- Targets and depth -----------------------------------------------------------------------
	STDMETHOD(SetRenderTarget)(DWORD i, IDirect3DSurface9* s) override
	{
		if (i >= 4 || (i == 0 && !s))
			return D3DERR_INVALIDCALL;
		rts[i] = s;
		if (i == 0)
		{
			// Like the runtime: the viewport and the scissor rectangle are reset to the whole new target,
			// also when it is the one already bound (seen on a NULLREF device).
			D3DSURFACE_DESC d;
			s->GetDesc(&d);
			st.vp = { 0, 0, d.Width, d.Height, 0, 1 };
			st.scissor = { 0, 0, (LONG)d.Width, (LONG)d.Height };
		}
		return S_OK;
	}
	STDMETHOD(GetRenderTarget)(DWORD i, IDirect3DSurface9** out) override
	{
		*out = i < 4 ? rts[i] : nullptr;
		if (!*out)
			return D3DERR_NOTFOUND;
		(*out)->AddRef();
		return S_OK;
	}
	STDMETHOD(SetDepthStencilSurface)(IDirect3DSurface9* s) override
	{
		if (Gone())
			return D3DERR_INVALIDCALL;
		ds = s;
		return S_OK;
	}
	STDMETHOD(GetDepthStencilSurface)(IDirect3DSurface9** out) override
	{
		*out = ds;
		if (!ds)
			return D3DERR_NOTFOUND;
		ds->AddRef();
		return S_OK;
	}
	STDMETHOD(GetBackBuffer)(UINT, UINT, D3DBACKBUFFER_TYPE, IDirect3DSurface9** out) override
	{
		bb->AddRef();
		*out = bb;
		return S_OK;
	}

	// ---- State -----------------------------------------------------------------------------------
	STDMETHOD(SetViewport)(const D3DVIEWPORT9* v) override
	{
		st.vp = *v;
		// Like the runtime (seen with GetViewport on a NULLREF device): an empty depth range is widened,
		// 1..1 to 0.999..1 and 0..0 to 0..0.001.
		if (st.vp.MaxZ <= st.vp.MinZ)
		{
			if (st.vp.MinZ >= 0.001f && st.vp.MaxZ == st.vp.MinZ)
				st.vp.MinZ -= 0.001f;
			else
				st.vp.MaxZ = st.vp.MinZ + 0.001f;
		}
		recMask.vp |= recording;
		return S_OK;
	}
	STDMETHOD(GetViewport)(D3DVIEWPORT9* v) override
	{
		*v = st.vp;
		return S_OK;
	}
	STDMETHOD(SetScissorRect)(const RECT* r) override
	{
		st.scissor = *r;
		recMask.scissor |= recording;
		return S_OK;
	}
	STDMETHOD(GetScissorRect)(RECT* r) override
	{
		*r = st.scissor;
		return S_OK;
	}
	STDMETHOD(SetRenderState)(D3DRENDERSTATETYPE t, DWORD v) override
	{
		if ((UINT)t < 256)
		{
			st.rs[t] = v;
			recMask.rs[t] |= recording;
		}
		return S_OK;
	}
	STDMETHOD(GetRenderState)(D3DRENDERSTATETYPE t, DWORD* v) override
	{
		*v = (UINT)t < 256 ? st.rs[t] : 0;
		return S_OK;
	}
	STDMETHOD(SetSamplerState)(DWORD s, D3DSAMPLERSTATETYPE t, DWORD v) override
	{
		int k = Slot(s);
		if (k < 0 || (UINT)t >= 14)
			return D3DERR_INVALIDCALL;
		st.samp[k][t] = v;
		recMask.samp[k][t] |= recording;
		return S_OK;
	}
	STDMETHOD(GetSamplerState)(DWORD s, D3DSAMPLERSTATETYPE t, DWORD* v) override
	{
		int k = Slot(s);
		*v = k >= 0 && (UINT)t < 14 ? st.samp[k][t] : 0;
		return S_OK;
	}
	STDMETHOD(SetTexture)(DWORD s, IDirect3DBaseTexture9* t) override
	{
		int k = Slot(s);
		if (k < 0 || Gone())
			return D3DERR_INVALIDCALL;
		st.tex[k] = t;
		recMask.tex[k] |= recording;
		return S_OK;
	}
	STDMETHOD(GetTexture)(DWORD s, IDirect3DBaseTexture9** t) override
	{
		int k = Slot(s);
		*t = k >= 0 ? st.tex[k] : nullptr;
		if (*t)
			(*t)->AddRef();
		return S_OK;
	}
	STDMETHOD(SetVertexShaderConstantF)(UINT r, const float* v, UINT n) override
	{
		if (r + n > 256)
			return D3DERR_INVALIDCALL;
		memcpy(st.vsConst[r], v, n * 16);
		for (UINT i = 0; i < n; i++)
			recMask.vsConst[r + i] |= recording;
		return S_OK;
	}
	STDMETHOD(GetVertexShaderConstantF)(UINT r, float* v, UINT n) override
	{
		if (r + n > 256 || g_pureDevice)
			return D3DERR_INVALIDCALL;
		memcpy(v, st.vsConst[r], n * 16);
		return S_OK;
	}
	STDMETHOD(SetPixelShaderConstantF)(UINT r, const float* v, UINT n) override
	{
		if (r + n > 224)
			return D3DERR_INVALIDCALL;
		memcpy(st.psConst[r], v, n * 16);
		for (UINT i = 0; i < n; i++)
			recMask.psConst[r + i] |= recording;
		return S_OK;
	}
	STDMETHOD(GetPixelShaderConstantF)(UINT r, float* v, UINT n) override
	{
		if (r + n > 224 || g_pureDevice)
			return D3DERR_INVALIDCALL;
		memcpy(v, st.psConst[r], n * 16);
		return S_OK;
	}
	STDMETHOD(SetVertexShader)(IDirect3DVertexShader9* s) override
	{
		st.vs = s;
		recMask.vs |= recording;
		return S_OK;
	}
	STDMETHOD(GetVertexShader)(IDirect3DVertexShader9** s) override
	{
		*s = st.vs;
		return S_OK;
	}
	STDMETHOD(SetPixelShader)(IDirect3DPixelShader9* s) override
	{
		st.ps = s;
		recMask.ps |= recording;
		return S_OK;
	}
	STDMETHOD(GetPixelShader)(IDirect3DPixelShader9** s) override
	{
		*s = st.ps;
		return S_OK;
	}
	STDMETHOD(SetStreamSourceFreq)(UINT i, UINT f) override
	{
		if (i < 8)
			freq[i] = f;
		return S_OK;
	}
	STDMETHOD(GetStreamSourceFreq)(UINT i, UINT* f) override
	{
		*f = i < 8 ? freq[i] : 1;
		return S_OK;
	}
	STDMETHOD(CreateStateBlock)(D3DSTATEBLOCKTYPE, IDirect3DStateBlock9** out) override
	{
		g_maker = this;
		auto sb = new MockStateBlock;
		sb->live = &st;
		sb->saved = st;
		sb->mask.SetAll();
		lastSb = sb;
		*out = sb;
		return S_OK;
	}
	// A recorded state block: the calls between Begin and End don't change the device (as in the
	// runtime) and the block holds only what they set, with the values they set; Capture and Apply
	// then touch only that. (Here the calls go to the device as usual and End puts it back.)
	State recordFrom;
	StateMask recMask;
	bool recording = false;
	STDMETHOD(BeginStateBlock)() override
	{
		if (recording)
			return D3DERR_INVALIDCALL;
		recordFrom = st;
		recMask = StateMask();
		recording = true;
		return S_OK;
	}
	STDMETHOD(EndStateBlock)(IDirect3DStateBlock9** out) override
	{
		if (!recording || !out)
			return D3DERR_INVALIDCALL;
		recording = false;
		g_maker = this;
		auto sb = new MockStateBlock;
		sb->live = &st;
		sb->saved = st; // the recorded values (only the masked ones count)
		sb->mask = recMask;
		st = recordFrom;
		lastSb = sb;
		*out = sb;
		return S_OK;
	}
	STDMETHOD(CreateVertexDeclaration)(const D3DVERTEXELEMENT9*, IDirect3DVertexDeclaration9** out) override
	{
		g_maker = this;
		*out = new MockDecl;
		return S_OK;
	}

	// ---- Shaders ---------------------------------------------------------------------------------
	STDMETHOD(CreateVertexShader)(const DWORD* code, IDirect3DVertexShader9** out) override
	{
		if (ShaderFails(code))
			return D3DERR_INVALIDCALL;
		g_maker = this;
		auto vs = new MockVS;
		vs->code = CopyCode(code);
		g_log.vsCode.push_back(vs->code);
		*out = vs;
		return S_OK;
	}
	STDMETHOD(CreatePixelShader)(const DWORD* code, IDirect3DPixelShader9** out) override
	{
		if (ShaderFails(code))
			return D3DERR_INVALIDCALL;
		g_maker = this;
		auto ps = new MockPS;
		ps->code = CopyCode(code);
		g_gi.psCreated++;
		g_gi.psLive++;
		g_gi.psWithS13 += Declares(ps->code, 0xA00F080D);
		g_gi.psWithOC2 += WritesOC2(ps->code);
		*out = ps;
		return S_OK;
	}

	// ---- Draws -----------------------------------------------------------------------------------
	void NoteDraw(bool up)
	{
		g_ao.draws++;
		g_ao.lastRt0 = rts[0];
		g_ao.lastBlendOp = st.rs[D3DRS_BLENDOP];
		g_ao.lastAlphaBlend = st.rs[D3DRS_ALPHABLENDENABLE];
		g_ao.lastPs = st.ps;
		if (lastSb)
		{
			g_ao.stateCaptures = lastSb->captures;
			g_ao.stateApplies = lastSb->applies;
		}

		if (up)
		{
			g_gi.upDraws++;
			g_gi.upRt0 = rts[0];
		}
		else
		{
			g_gi.gameDraws++;
			g_gi.tex13 = st.tex[13];
			memcpy(g_gi.c216, st.psConst[216], sizeof(g_gi.c216));
			memcpy(g_gi.rt, rts, sizeof(rts));
			g_gi.freq1 = freq[1];
			g_gi.ps = st.ps;
		}

		MockDraw d = {};
		memcpy(d.rt, rts, sizeof(rts));
		d.ps = st.ps;
		d.psCode = st.ps ? static_cast<MockPS*>(st.ps)->code.data() : nullptr;
		d.vs = st.vs;
		d.vp = st.vp;
		d.alphaBlend = st.rs[D3DRS_ALPHABLENDENABLE];
		d.srcBlend = st.rs[D3DRS_SRCBLEND];
		d.destBlend = st.rs[D3DRS_DESTBLEND];
		d.blendOp = st.rs[D3DRS_BLENDOP];
		d.colorWrite = st.rs[D3DRS_COLORWRITEENABLE];
		d.zWrite = st.rs[D3DRS_ZWRITEENABLE];
		memcpy(d.tex, st.tex, sizeof(d.tex));
		memcpy(d.psConst, st.psConst, sizeof(d.psConst));
		memcpy(d.c213, st.psConst[213], sizeof(d.c213));
		memcpy(d.c200, st.psConst[200], sizeof(d.c200));
		memcpy(d.c216, st.psConst[216], sizeof(d.c216));
		d.colorWrite1 = st.rs[D3DRS_COLORWRITEENABLE1];
		d.srgbWrite = st.rs[D3DRS_SRGBWRITEENABLE];
		d.alphaTest = st.rs[D3DRS_ALPHATESTENABLE];
		d.stencilWriteMask = st.rs[D3DRS_STENCILWRITEMASK];
		memcpy(d.c255, st.vsConst[255], sizeof(d.c255));
		d.lodBias0 = st.samp[0][D3DSAMP_MIPMAPLODBIAS];
		d.up = up;
		d.vb0 = vb0;
		d.ib = ib;
		d.vsSampler0 = st.samp[17][D3DSAMP_ADDRESSU];
		d.ds = ds;
		d.zEnable = st.rs[D3DRS_ZENABLE];
		d.zFunc = st.rs[D3DRS_ZFUNC];
		d.depthBias = st.rs[D3DRS_DEPTHBIAS];
		d.slopeBias = st.rs[D3DRS_SLOPESCALEDEPTHBIAS];
		memcpy(d.c254, st.vsConst[254], sizeof(d.c254));
		memcpy(d.vsConst, st.vsConst[0], sizeof(d.vsConst));
		d.scissor = st.scissor;
		d.scissorTest = st.rs[D3DRS_SCISSORTESTENABLE];
		g_log.draws.push_back(d);
	}
	STDMETHOD(DrawPrimitive)(D3DPRIMITIVETYPE, UINT, UINT) override
	{
		NoteDraw(false);
		return S_OK;
	}
	STDMETHOD(DrawIndexedPrimitive)(D3DPRIMITIVETYPE, INT, UINT, UINT, UINT, UINT) override
	{
		NoteDraw(false);
		return S_OK;
	}
	// Like the real runtime, nothing restores stream state here except explicit calls.
	STDMETHOD(DrawPrimitiveUP)(D3DPRIMITIVETYPE, UINT, const void*, UINT) override
	{
		for (UINT f : freq)
			if (f != 1)
			{
				g_ao.instancedUpDraws++;
				g_gi.instancedUpDraws++;
				break;
			}
		NoteDraw(true);
		auto t = static_cast<MockTexture*>(static_cast<IDirect3DTexture9*>(st.tex[0]));
		if (t && rts[0] && t->count && t->levels[0]->desc.Format == kINTZ)
			static_cast<MockSurface*>(rts[0])->depthCopy = true;
		return S_OK;
	}
	STDMETHOD(Clear)(DWORD, const D3DRECT*, DWORD flags, D3DCOLOR, float z, DWORD) override
	{
		if (flags & D3DCLEAR_ZBUFFER)
		{
			g_log.lastClearZ = z;
			g_log.lastClearDs = ds;
		}
		return S_OK;
	}
	STDMETHOD(ColorFill)(IDirect3DSurface9* s, const RECT*, D3DCOLOR c) override
	{
		g_ao.colorFills++;
		g_log.fills.push_back({ s, c, g_log.draws.size() });
		return S_OK;
	}

	IDirect3DVertexBuffer9* vb0 = nullptr;
	UINT vb0Offset = 0, vb0Stride = 0;
	IDirect3DIndexBuffer9* ib = nullptr;
	STDMETHOD(CreateVertexBuffer)(UINT n, DWORD, DWORD, D3DPOOL, IDirect3DVertexBuffer9** out, HANDLE*) override
	{
		g_maker = this;
		auto b = new MockBuffer<IDirect3DVertexBuffer9, D3DVERTEXBUFFER_DESC>;
		b->data.resize(n);
		*out = b;
		return S_OK;
	}
	STDMETHOD(CreateIndexBuffer)(UINT n, DWORD, D3DFORMAT, D3DPOOL, IDirect3DIndexBuffer9** out, HANDLE*) override
	{
		g_maker = this;
		auto b = new MockBuffer<IDirect3DIndexBuffer9, D3DINDEXBUFFER_DESC>;
		b->data.resize(n);
		*out = b;
		return S_OK;
	}
	STDMETHOD(SetStreamSource)(UINT i, IDirect3DVertexBuffer9* b, UINT offset, UINT stride) override
	{
		if (i == 0)
			vb0 = b, vb0Offset = offset, vb0Stride = stride;
		return S_OK;
	}
	STDMETHOD(GetStreamSource)(UINT i, IDirect3DVertexBuffer9** b, UINT* offset, UINT* stride) override
	{
		*b = i == 0 ? vb0 : nullptr;
		if (*b)
			(*b)->AddRef();
		*offset = i == 0 ? vb0Offset : 0;
		*stride = i == 0 ? vb0Stride : 0;
		return S_OK;
	}
	STDMETHOD(SetIndices)(IDirect3DIndexBuffer9* b) override
	{
		ib = b;
		return S_OK;
	}
	STDMETHOD(GetIndices)(IDirect3DIndexBuffer9** b) override
	{
		*b = ib;
		if (ib)
			ib->AddRef();
		return S_OK;
	}

	// ---- Resources and the swap chain --------------------------------------------------------------
	STDMETHOD(Reset)(D3DPRESENT_PARAMETERS* pp) override
	{
		if (g_failResets > 0)
		{
			g_failResets--;
			return D3DERR_DEVICELOST;
		}
		g_log.resets++;
		CreateSwapChain(pp);
		return S_OK;
	}
	STDMETHOD(Present)(const RECT*, const RECT*, HWND, const RGNDATA*) override
	{
		g_log.presents++;
		if (g_overlay)
			g_overlay(this, true);
		return S_OK;
	}
	STDMETHOD(EndScene)() override
	{
		if (g_overlay)
			g_overlay(this, false);
		return S_OK;
	}
	STDMETHOD(CreateQuery)(D3DQUERYTYPE type, IDirect3DQuery9** out) override
	{
		if (g_queries == 2)
			return D3DERR_NOTAVAILABLE;
		if (!g_queries || !out)
			return S_OK;
		*out = nullptr;
		const bool stamps = type != D3DQUERYTYPE_OCCLUSION; // (the reversed depth's self-check)
		g_log.queryAttempts += stamps;
		if (stamps && g_failQueries > 0)
		{
			g_failQueries--;
			return D3DERR_OUTOFVIDEOMEMORY;
		}
		g_maker = this;
		auto q = new MockQuery;
		q->type = type;
		*out = q;
		return S_OK;
	}
	STDMETHOD(CreateTexture)(UINT w, UINT h, UINT levels, DWORD usage, D3DFORMAT f, D3DPOOL, IDirect3DTexture9** out, HANDLE*) override
	{
		if ((usage & D3DUSAGE_RENDERTARGET) && g_failRenderTargets > 0 && g_failSkip > 0)
			g_failSkip--;
		else if ((usage & D3DUSAGE_RENDERTARGET) && g_failRenderTargets > 0)
		{
			g_failRenderTargets--;
			*out = nullptr;
			return D3DERR_OUTOFVIDEOMEMORY;
		}
		g_maker = this;
		auto t = new MockTexture;
		t->count = levels ? (levels > 4 ? 4 : levels) : 1;
		for (DWORD i = 0; i < t->count; i++)
		{
			t->levels[i] = NewSurface(w >> i, h >> i, f, usage);
			t->levels[i]->container = t;
			t->levels[i]->HeldInside();
		}
		*out = t;
		return S_OK;
	}
	STDMETHOD(CreateRenderTarget)(UINT w, UINT h, D3DFORMAT f, D3DMULTISAMPLE_TYPE ms, DWORD, WINBOOL, IDirect3DSurface9** out, HANDLE*) override
	{
		g_maker = this;
		*out = NewSurface(w, h, f, D3DUSAGE_RENDERTARGET, ms);
		return S_OK;
	}
	STDMETHOD(CreateDepthStencilSurface)(UINT w, UINT h, D3DFORMAT f, D3DMULTISAMPLE_TYPE ms, DWORD, WINBOOL, IDirect3DSurface9** out, HANDLE*) override
	{
		g_maker = this;
		*out = NewSurface(w, h, f, D3DUSAGE_DEPTHSTENCIL, ms);
		return S_OK;
	}
	STDMETHOD(CreateOffscreenPlainSurface)(UINT w, UINT h, D3DFORMAT f, D3DPOOL, IDirect3DSurface9** out, HANDLE*) override
	{
		g_maker = this;
		*out = NewSurface(w, h, f, 0);
		return S_OK;
	}
	STDMETHOD(GetRenderTargetData)(IDirect3DSurface9* src, IDirect3DSurface9* dst) override
	{
		auto s = static_cast<MockSurface*>(src);
		auto d = static_cast<MockSurface*>(dst);
		// Fake "linear depth": cleared (1.0) top third, gradient below.
		s->Alloc();
		if (s->desc.Format == D3DFMT_R32F)
			for (UINT y = 0; y < s->desc.Height; y++)
				for (UINT x = 0; x < s->desc.Width; x++)
				{
					float v = y < s->desc.Height / 3 ? 1.0f : 0.5f * (1.0f - (float)y / s->desc.Height) + 0.001f * x / s->desc.Width;
					bool hole = x >= s->desc.Width / 4 && x < s->desc.Width / 2 && y >= s->desc.Height / 2 && y < s->desc.Height * 3 / 4;
					if (s->depthCopy && hole)
						v = 1.0f - (1.0f - v) * 0.5f; // the depth buffer sees twice as far here
					((float*)s->data.data())[y * s->desc.Width + x] = v;
				}
		d->data = s->data;
		return S_OK;
	}
};

static void DeviceAddRef(MockDevice* dev) { dev->refs++; }
static void DeviceRelease(MockDevice* dev) { dev->refs--; }
static HRESULT OwnerDevice(MockDevice* dev, IDirect3DDevice9** out)
{
	dev->AddRef();
	*out = dev;
	return S_OK;
}
extern "C" __declspec(dllexport) LONG WINAPI MockDeviceRefs(IDirect3DDevice9* dev) { return static_cast<MockDevice*>(dev)->refs; }

static std::vector<MockDevice*> g_devices;

struct MockD3D : Gen_IDirect3D9
{
	STDMETHOD_(ULONG, AddRef)() override { return 1; }
	STDMETHOD_(ULONG, Release)() override { return 0; }
	STDMETHOD_(UINT, GetAdapterCount)() override { return 1; }
	STDMETHOD(GetAdapterIdentifier)(UINT, DWORD, D3DADAPTER_IDENTIFIER9* id) override
	{
		memset(id, 0, sizeof(*id));
		strcpy(id->Description, "Mock adapter");
		return S_OK;
	}
	STDMETHOD(GetAdapterDisplayMode)(UINT, D3DDISPLAYMODE* m) override
	{
		memset(m, 0, sizeof(*m));
		m->Width = 1920;
		m->Height = 1080;
		m->Format = D3DFMT_X8R8G8B8;
		return S_OK;
	}
	STDMETHOD(CreateDevice)(UINT, D3DDEVTYPE, HWND, DWORD flags, D3DPRESENT_PARAMETERS* pp, IDirect3DDevice9** out) override
	{
		*out = nullptr;
		if (g_failDevices > 0)
		{
			g_failDevices--;
			return D3DERR_NOTAVAILABLE;
		}
		// Exclusive fullscreen: not while another device is there.
		if (!pp->Windowed && pp->BackBufferWidth)
			for (MockDevice* d : g_devices)
				if (d->refs > 0)
					return D3DERR_DEVICELOST;
		g_pureDevice = (flags & D3DCREATE_PUREDEVICE) != 0;
		if (g_reuseDevice)
			for (MockDevice* d : g_devices)
				if (d->refs <= 0)
				{
					g_reuseDevice = false;
					*out = new (d) MockDevice(pp);
					return S_OK;
				}
		auto dev = new MockDevice(pp);
		g_devices.push_back(dev);
		*out = dev;
		return S_OK;
	}
};

HRESULT MockDevice::GetDirect3D(IDirect3D9** out)
{
	static MockD3D d3d; // not counted, like the one the test creates
	*out = &d3d;
	return S_OK;
}

extern "C" __declspec(dllexport) IDirect3D9* WINAPI Direct3DCreate9(UINT) { return new MockD3D; }
