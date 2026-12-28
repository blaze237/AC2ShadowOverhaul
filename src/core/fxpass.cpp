// See fxpass.h.
#include "core/fxpass.h"
#include "core/scene.h"
#include "common.h"
#include <string.h>

namespace core
{

static DeviceFns g_fns;
void SetDeviceFns(const DeviceFns& fns) { g_fns = fns; }
const DeviceFns& Orig() { return g_fns; }

// ---- Recording state blocks ----------------------------------------------------------------------

KeepHooks::KeepHooks(IDirect3DDevice9* dev) : m_dev(dev), m_unlock(g_fns.LockHooks ? g_fns.UnlockHooks : nullptr)
{
	if (g_fns.LockHooks)
		g_fns.LockHooks();
	m_vt = *(void***)dev;
	memcpy(m_slots, m_vt, sizeof(m_slots));
}

KeepHooks::~KeepHooks()
{
	// (Another vtable altogether is left to the watchdog.)
	if (*(void***)m_dev == m_vt)
	{
		int failed = 0;
		for (int i = 0; i < kSlots; i++)
			if (m_vt[i] != m_slots[i] && !WriteMemory((uintptr_t)&m_vt[i], &m_slots[i], sizeof(void*)))
				failed++;
		if (failed)
			LogWarn("Device hooks: %d methods could not be put back after recording a state block.", failed);
	}
	if (m_unlock)
		m_unlock();
}

StateRecorder::StateRecorder(IDirect3DDevice9* dev) : m_keep(dev), m_dev(dev), m_begun(dev->BeginStateBlock()), m_open(SUCCEEDED(m_begun)) {}

StateRecorder::~StateRecorder()
{
	IDirect3DStateBlock9* block = nullptr;
	if (m_open && SUCCEEDED(End(&block)) && block)
		block->Release();
}

HRESULT StateRecorder::End(IDirect3DStateBlock9** block)
{
	m_open = false;
	const HRESULT hr = m_dev->EndStateBlock(block);
	return SUCCEEDED(hr) && !*block ? E_FAIL : hr;
}

// The runtime's recording method where BeginStateBlock put one in the vtable; else what is there may be
// our hook, so the original below it.
template <class Fn> Fn StateRecorder::Method(int slot, Fn orig) const
{
	void* now = (*(void***)m_dev)[slot];
	return now != m_keep.Before(slot) ? (Fn)now : orig;
}

// IDirect3DDevice9's vtable slots (as in framedump.cpp, checked by tools/vtbl_check.c).
enum { SLOT_SetViewport = 47, SLOT_SetTexture = 65, SLOT_SetSamplerState = 69, SLOT_SetVertexShader = 92, SLOT_SetVertexShaderConstantF = 94, SLOT_SetPixelShader = 107 };

void StateRecorder::SetTexture(DWORD s, IDirect3DBaseTexture9* t) { Method(SLOT_SetTexture, g_fns.SetTexture)(m_dev, s, t); }
void StateRecorder::SetSamplerState(DWORD s, D3DSAMPLERSTATETYPE t, DWORD v) { Method(SLOT_SetSamplerState, g_fns.SetSamplerState)(m_dev, s, t, v); }
void StateRecorder::SetVertexShader(IDirect3DVertexShader9* vs) { Method(SLOT_SetVertexShader, g_fns.SetVertexShader)(m_dev, vs); }
void StateRecorder::SetPixelShader(IDirect3DPixelShader9* ps) { Method(SLOT_SetPixelShader, g_fns.SetPixelShader)(m_dev, ps); }
void StateRecorder::SetVertexShaderConstantF(UINT r, const float* c, UINT n)
{
	Method(SLOT_SetVertexShaderConstantF, g_fns.SetVertexShaderConstantF)(m_dev, r, c, n);
}
void StateRecorder::SetViewport(const D3DVIEWPORT9* vp) { Method(SLOT_SetViewport, g_fns.SetViewport)(m_dev, vp); }

// ---- PassState -----------------------------------------------------------------------------------

// The render states BeginPasses sets, with its values.
static const DWORD kPassRenderStates[][2] = {
	{ D3DRS_ZENABLE, FALSE }, { D3DRS_ZWRITEENABLE, FALSE }, { D3DRS_STENCILENABLE, FALSE }, { D3DRS_ALPHATESTENABLE, FALSE },
	{ D3DRS_ALPHABLENDENABLE, FALSE }, { D3DRS_SEPARATEALPHABLENDENABLE, FALSE }, { D3DRS_CULLMODE, D3DCULL_NONE },
	{ D3DRS_SCISSORTESTENABLE, FALSE }, { D3DRS_COLORWRITEENABLE, 0xF }, { D3DRS_SRGBWRITEENABLE, FALSE },
	{ D3DRS_FOGENABLE, FALSE }, { D3DRS_CLIPPLANEENABLE, 0 }, { D3DRS_FILLMODE, D3DFILL_SOLID },
	{ D3DRS_TWOSIDEDSTENCILMODE, FALSE }, { D3DRS_POINTSPRITEENABLE, FALSE },
};
// The blend states the composites set (with ALPHABLENDENABLE and COLORWRITEENABLE above).
static const D3DRENDERSTATETYPE kBlendStates[] = { D3DRS_SRCBLEND, D3DRS_DESTBLEND, D3DRS_BLENDOP };

HRESULT PassState::Create(IDirect3DDevice9* dev, const PassStateDesc& desc)
{
	Release();
	// Recording: the Set calls between BeginStateBlock and EndStateBlock go into the block, not to the
	// device, so the values don't matter (each Save captures the current ones). A full block is captured around it all the same and applied after,
	// so a wrapper (an overlay, a d3d9 proxy) that got recording wrong couldn't leave the game's state
	// changed: this runs only when the effect makes its resources.
	IDirect3DStateBlock9* guard = nullptr;
	if (FAILED(dev->CreateStateBlock(D3DSBT_ALL, &guard)))
		guard = nullptr;
	HRESULT hr;
	{
		StateRecorder rec(dev);
		hr = rec.Begun();
		if (SUCCEEDED(hr))
		{
			static const float zero[224][4] = {}; // as many as there are pixel shader constants
			for (const auto& r : kPassRenderStates)
				dev->SetRenderState((D3DRENDERSTATETYPE)r[0], r[1]);
			for (D3DRENDERSTATETYPE r : kBlendStates)
				dev->SetRenderState(r, 0);
			for (UINT i = 0; i < desc.renderStateCount; i++)
				dev->SetRenderState(desc.renderStates[i], 0);
			// Every sampler's texture (cheap, and the scene colour may be unbound from any of them).
			for (DWORD s = 0; s < 16; s++)
				rec.SetTexture(s, nullptr);
			for (DWORD s = D3DDMAPSAMPLER; s <= D3DVERTEXTEXTURESAMPLER3; s++)
				rec.SetTexture(s, nullptr);
			// Every sampler state of the samplers the passes set (D3DSAMP_DMAPOFFSET is the displacement
			// map's only).
			for (DWORD s = 0; s < desc.samplers && s < 16; s++)
				for (DWORD t = D3DSAMP_ADDRESSU; t <= D3DSAMP_ELEMENTINDEX; t++)
					rec.SetSamplerState(s, (D3DSAMPLERSTATETYPE)t, 0);
			rec.SetVertexShader(nullptr);
			rec.SetPixelShader(nullptr);
			rec.SetVertexShaderConstantF(kJitterRegister, zero[0], 1);
			if (desc.psConstants)
				dev->SetPixelShaderConstantF(0, zero[0], desc.psConstants < 224 ? desc.psConstants : 224);
			// Every SetRenderTarget(0) resets these two to the whole target (even the target already bound),
			// so Restore applies the block after the targets.
			D3DVIEWPORT9 vp = { 0, 0, 1, 1, 0.0f, 1.0f };
			rec.SetViewport(&vp);
			const RECT scissor = { 0, 0, 1, 1 };
			dev->SetScissorRect(&scissor);
			hr = rec.End(&m_block);
		}
	}
	if (guard)
	{
		guard->Apply();
		guard->Release();
	}
	return hr;
}

void PassState::Release()
{
	if (m_block)
		m_block->Release();
	m_block = nullptr;
}

void PassState::Save(IDirect3DDevice9* dev)
{
	m_block->Capture();
	for (DWORD i = 0; i < 4; i++)
		if (FAILED(dev->GetRenderTarget(i, &m_rt[i])))
			m_rt[i] = nullptr;
	if (FAILED(g_fns.GetDepthStencilSurface(dev, &m_ds))) // the hooked one would hide the reversed buffer
		m_ds = nullptr;
	for (UINT i = 0; i < kStreams; i++)
	{
		m_freq[i] = 1;
		if (FAILED(dev->GetStreamSource(i, &m_vb[i], &m_offset[i], &m_stride[i])))
			m_vb[i] = nullptr;
		dev->GetStreamSourceFreq(i, &m_freq[i]);
	}
	if (FAILED(dev->GetIndices(&m_ib)))
		m_ib = nullptr;
	if (FAILED(dev->GetVertexDeclaration(&m_decl)))
		m_decl = nullptr;
	m_fvf = 0;
	dev->GetFVF(&m_fvf);
	for (UINT i = 0; i < kStreams; i++)
		if (m_freq[i] != 1)
			dev->SetStreamSourceFreq(i, 1);
}

void PassState::BeginPasses(IDirect3DDevice9* dev, IDirect3DVertexDeclaration9* decl, IDirect3DVertexShader9* vs)
{
	for (const auto& r : kPassRenderStates)
		dev->SetRenderState((D3DRENDERSTATETYPE)r[0], r[1]);
	g_fns.SetDepthStencilSurface(dev, nullptr);
	for (DWORD i = 1; i < 4; i++)
		if (m_rt[i])
			g_fns.SetRenderTarget(dev, i, nullptr);
	dev->SetVertexDeclaration(decl);
	g_fns.SetVertexShader(dev, vs);
	static const float zero[4] = { 0, 0, 0, 0 };
	g_fns.SetVertexShaderConstantF(dev, kJitterRegister, zero, 1); // restored by the state block
}

void PassState::Restore(IDirect3DDevice9* dev)
{
	for (DWORD i = 0; i < 4; i++)
		if (i == 0 || m_rt[i])
			g_fns.SetRenderTarget(dev, i, m_rt[i]);
	g_fns.SetDepthStencilSurface(dev, m_ds);
	m_block->Apply(); // after the targets: they reset the viewport and the scissor rectangle
	if (m_decl)
		dev->SetVertexDeclaration(m_decl);
	else
		dev->SetFVF(m_fvf);
	for (UINT i = 0; i < kStreams; i++)
	{
		dev->SetStreamSource(i, m_vb[i], m_offset[i], m_stride[i]);
		dev->SetStreamSourceFreq(i, m_freq[i]);
		if (m_vb[i])
			m_vb[i]->Release();
		m_vb[i] = nullptr;
	}
	dev->SetIndices(m_ib);
	if (m_ib)
		m_ib->Release();
	if (m_decl)
		m_decl->Release();
	for (DWORD i = 0; i < 4; i++)
	{
		if (m_rt[i])
			m_rt[i]->Release();
		m_rt[i] = nullptr;
	}
	if (m_ds)
		m_ds->Release();
	m_ib = nullptr;
	m_decl = nullptr;
	m_ds = nullptr;
}

// ---- Fullscreen passes ---------------------------------------------------------------------------

static IDirect3DDevice9* s_dev = nullptr;
static IDirect3DVertexDeclaration9* s_decl = nullptr;

IDirect3DVertexDeclaration9* FullscreenDecl(IDirect3DDevice9* dev)
{
	// Declarations aren't in D3DPOOL_DEFAULT: one per device, kept across resets. A new device (the
	// game made its device again) gets its own; the old one's goes, as it keeps that device alive
	// (so the address can't have come back as the new one's).
	if (s_decl && s_dev == dev)
		return s_decl;
	ReleaseObject(s_decl);
	const D3DVERTEXELEMENT9 decl[] = { { 0, 0, D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0 }, D3DDECL_END() };
	IDirect3DVertexDeclaration9* d = nullptr;
	if (FAILED(dev->CreateVertexDeclaration(decl, &d)) || !d)
		return nullptr;
	s_dev = dev;
	s_decl = d;
	return d;
}

void ReleaseFullscreenDecl()
{
	ReleaseObject(s_decl);
	s_dev = nullptr;
}

void DrawFullscreen(IDirect3DDevice9* dev)
{
	static const float tri[3][4] = { { -1, -1, 0, 1 }, { -1, 3, 0, 1 }, { 3, -1, 0, 1 } };
	g_fns.DrawPrimitiveUP(dev, D3DPT_TRIANGLELIST, 1, tri, sizeof(tri[0]));
}

void SetTarget(IDirect3DDevice9* dev, IDirect3DSurface9* s, UINT w, UINT h)
{
	g_fns.SetRenderTarget(dev, 0, s);
	D3DVIEWPORT9 vp = { 0, 0, w, h, 0.0f, 1.0f };
	g_fns.SetViewport(dev, &vp);
}

void SetSamplerClamp(IDirect3DDevice9* dev, DWORD s, D3DTEXTUREFILTERTYPE filter)
{
	g_fns.SetSamplerState(dev, s, D3DSAMP_MINFILTER, filter);
	g_fns.SetSamplerState(dev, s, D3DSAMP_MAGFILTER, filter);
	g_fns.SetSamplerState(dev, s, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
	g_fns.SetSamplerState(dev, s, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
	g_fns.SetSamplerState(dev, s, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
	g_fns.SetSamplerState(dev, s, D3DSAMP_SRGBTEXTURE, FALSE);
	g_fns.SetSamplerState(dev, s, D3DSAMP_MAXMIPLEVEL, 0);
	g_fns.SetSamplerState(dev, s, D3DSAMP_MIPMAPLODBIAS, 0);
}

// ---- RenderTarget --------------------------------------------------------------------------------

HRESULT RenderTarget::Create(IDirect3DDevice9* dev, UINT w, UINT h, D3DFORMAT fmt, UINT levels)
{
	Release();
	HRESULT hr = g_fns.CreateTexture(dev, w, h, levels, D3DUSAGE_RENDERTARGET, fmt, D3DPOOL_DEFAULT, &tex, NULL);
	if (SUCCEEDED(hr) && !tex)
		hr = E_FAIL;
	if (SUCCEEDED(hr))
		hr = tex->GetSurfaceLevel(0, &surf);
	if (SUCCEEDED(hr) && !surf)
		hr = E_FAIL;
	return hr;
}

void RenderTarget::Release()
{
	if (surf)
		surf->Release();
	if (tex)
		tex->Release();
	surf = nullptr;
	tex = nullptr;
}

// ---- CreateRetry ---------------------------------------------------------------------------------

bool CreateRetry::Due() const { return m_failures == 0 || (int)(Scene().frame - m_retryFrame) >= 0; }

void CreateRetry::Failed(const char* what, HRESULT hr)
{
	const unsigned shift = m_failures < 5 ? m_failures : 5;
	unsigned wait = (unsigned)kFirstWait << shift;
	if (wait > (unsigned)kMaxWait)
		wait = kMaxWait;
	m_failures++;
	m_retryFrame = Scene().frame + wait;
	if (m_failures <= 3)
	{
		LogWarn("%s: %s (0x%08lX); trying again in %u frames%s.", m_effect, what, hr, wait,
			m_failures == 3 ? " (further failures in a row are not logged)" : "");
		LogMemoryState("after the failure");
	}
}

void CreateRetry::Succeeded()
{
	if (m_failures)
		LogInfo("%s: resources created after %u failed attempt%s.", m_effect, m_failures, m_failures == 1 ? "" : "s");
	m_failures = 0;
}

} // namespace core
