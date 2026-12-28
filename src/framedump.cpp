// Frame dump: records how one frame is put together (render targets, depth buffers, clears,
// draw batches, which render-target textures are read where) and writes it to a text file
// when the hotkey is pressed. Used to work out which of AC2's depth buffers is the real scene
// depth and where in the frame effects such as AO should be injected.
//
// With [Debug] FrameDumpDepth the game's depth buffers are created as INTZ textures, so the dump
// can also read them back and compare each with the game's own z/w target (to see whether the
// depth prepass holds the whole scene). Every shader drawn is exported with the values of its
// named constants at its first draw (camera matrices, sun direction, ambient terms...).
//
// Hooks: the game's import of d3d9!Direct3DCreate9 -> IDirect3D9::CreateDevice -> the device
// vtable. If ReShade is installed as d3d9.dll these are ReShade's wrapper objects, so we see the
// calls exactly as the game makes them, and the return addresses point into the game exe.
// The import hook alone misses the device if something else hooks the same import without passing
// the call on, so CreateDevice is also hooked in the IDirect3D9 vtable directly (shared by every
// IDirect3D9 that d3d9.dll makes). If neither sees a device while the game shows a window (the
// plugin was loaded after the game set up Direct3D), the player is told; see the hook watch below.
// Another overlay can take the device hooks away after we set them; a watchdog puts them back (see
// "Device hooks and their watchdog"). Only the game's own device is worked on: the throwaway devices
// overlays make to find the device methods are left alone (see "Which device is the game's").

#include "common.h"
#include "softshadows.h"
#include "ao.h"
#include "litshader.h"
#include "features.h"
#include "shaders_gen.h"
#include "core/shaderinfo.h"
#include "core/scene.h"
#include "core/reversez.h"
#include "core/fxpass.h"
#include "core/geoprep.h"
#include "core/menu.h"
#include <d3d9.h>
#include <tlhelp32.h>
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <vector>
#include <algorithm>
#include <unordered_map>
#include <math.h>

// Vtable slots (checked against d3d9.h by tools/vtbl_check.c at build time).
enum
{
	D3D9_CreateDevice = 16,

	DEV_Reset = 16,
	DEV_Present = 17,
	DEV_CreateTexture = 23,
	DEV_CreateRenderTarget = 28,
	DEV_CreateDepthStencilSurface = 29,
	DEV_GetRenderTargetData = 32,
	DEV_StretchRect = 34,
	DEV_ColorFill = 35,
	DEV_SetRenderTarget = 37,
	DEV_SetDepthStencilSurface = 39,
	DEV_GetDepthStencilSurface = 40,
	DEV_BeginScene = 41,
	DEV_EndScene = 42,
	DEV_Clear = 43,
	DEV_SetViewport = 47,
	DEV_SetTexture = 65,
	DEV_SetSamplerState = 69,
	DEV_DrawPrimitive = 81,
	DEV_DrawIndexedPrimitive = 82,
	DEV_DrawPrimitiveUP = 83,
	DEV_DrawIndexedPrimitiveUP = 84,
	DEV_CreateVertexShader = 91,
	DEV_SetVertexShader = 92,
	DEV_SetVertexShaderConstantF = 94,
	DEV_CreatePixelShader = 106,
	DEV_SetPixelShader = 107,
};

static const GUID kIID_Texture9 = { 0x85c31227, 0x3de5, 0x4f00, { 0x9b, 0x3a, 0xf1, 0x1a, 0xc3, 0x8c, 0x18, 0xb5 } };
static const D3DFORMAT kFmtINTZ = (D3DFORMAT)MAKEFOURCC('I', 'N', 'T', 'Z');

// [Debug] FrameDumpDepth: the game's depth buffers are created as INTZ depth textures (same
// 24-bit depth + 8-bit stencil, but readable from a shader) so the dump can read them back.
static bool g_readableDepth = false;
static bool g_intzSupported = false;

static bool g_dumpEnabled = false;            // [Debug] FrameDump
static volatile bool g_dumpRequested = false; // from the menu; starts at the next Present
static int g_dumpKey = 0;                      // [Debug] FrameDumpKey: optional hotkey, 0 = none (the default)
static int g_framesToCapture = 1;

static CRITICAL_SECTION g_lock;
struct Lock
{
	Lock() { EnterCriticalSection(&g_lock); }
	~Lock() { LeaveCriticalSection(&g_lock); }
};

// ---- Address formatting ------------------------------------------------------------------------

static uintptr_t g_exeBase, g_exeEnd, g_exePreferredBase;

static void InitExeRange()
{
	HMODULE exe = GetModuleHandleA(NULL);
	auto dos = (IMAGE_DOS_HEADER*)exe;
	auto nt = (IMAGE_NT_HEADERS*)((unsigned char*)exe + dos->e_lfanew);
	g_exeBase = (uintptr_t)exe;
	g_exeEnd = g_exeBase + nt->OptionalHeader.SizeOfImage;
	g_exePreferredBase = nt->OptionalHeader.ImageBase;
}

// Game addresses are printed at the exe's preferred base (0x400000) so they match a disassembler.
static std::string Where(void* addr)
{
	char buf[MAX_PATH + 32];
	uintptr_t a = (uintptr_t)addr;
	if (a >= g_exeBase && a < g_exeEnd)
	{
		snprintf(buf, sizeof(buf), "game:%08X", (unsigned)(a - g_exeBase + g_exePreferredBase));
		return buf;
	}
	HMODULE mod = NULL;
	if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)addr, &mod) && mod)
	{
		char path[MAX_PATH];
		GetModuleFileNameA(mod, path, MAX_PATH);
		const char* name = strrchr(path, '\\');
		snprintf(buf, sizeof(buf), "%s+%X", name ? name + 1 : path, (unsigned)(a - (uintptr_t)mod));
		return buf;
	}
	snprintf(buf, sizeof(buf), "%08X", (unsigned)a);
	return buf;
}

#define CALLER Where(__builtin_return_address(0))

// ---- Formats -----------------------------------------------------------------------------------

static std::string FormatName(D3DFORMAT f)
{
	switch (f)
	{
#define F(x) case D3DFMT_##x: return #x;
		F(UNKNOWN) F(A8R8G8B8) F(X8R8G8B8) F(R5G6B5) F(X1R5G5B5) F(A1R5G5B5) F(A4R4G4B4) F(A8) F(A2B10G10R10)
		F(A8B8G8R8) F(X8B8G8R8) F(G16R16) F(A2R10G10B10) F(A16B16G16R16) F(L8) F(A8L8) F(L16) F(V8U8) F(Q8W8V8U8)
		F(V16U16) F(R16F) F(G16R16F) F(A16B16G16R16F) F(R32F) F(G32R32F) F(A32B32G32R32F) F(D16_LOCKABLE) F(D32)
		F(D15S1) F(D24S8) F(D24X8) F(D24X4S4) F(D16) F(D32F_LOCKABLE) F(D24FS8) F(DXT1) F(DXT2) F(DXT3) F(DXT4) F(DXT5)
#undef F
	default:
		break;
	}
	char buf[16];
	unsigned v = (unsigned)f;
	if (v > 0xFFFF) // FOURCC, e.g. INTZ / DF24 / NULL / RAWZ
		snprintf(buf, sizeof(buf), "%c%c%c%c", v & 0xFF, (v >> 8) & 0xFF, (v >> 16) & 0xFF, (v >> 24) & 0xFF);
	else
		snprintf(buf, sizeof(buf), "fmt%u", v);
	return buf;
}

// ---- Resource registry -------------------------------------------------------------------------
//
// Every render target / depth resource gets a short stable name:
//   T#   texture created with RENDERTARGET or DEPTHSTENCIL usage (T#.n = its mip level n surface)
//   R#   CreateRenderTarget surface      D#  CreateDepthStencilSurface surface
//   BB   swap chain back buffer          AUTODEPTH  device's automatic depth buffer
//   S#   any other surface seen during the dump

struct Res
{
	std::string name;
	UINT w = 0, h = 0;
	D3DFORMAT fmt = D3DFMT_UNKNOWN;    // as requested by the game
	D3DFORMAT actual = D3DFMT_UNKNOWN; // as created (differs if something upgrades formats)
	DWORD usage = 0;
	D3DMULTISAMPLE_TYPE ms = D3DMULTISAMPLE_NONE;
	std::string creator;
	bool isTexture = false; // can be bound with SetTexture
	bool transient = false; // resolved lazily during a dump; dropped at the next dump
	bool intz = false;      // depth surface we created as level 0 of an INTZ texture
};

static std::unordered_map<void*, Res> g_res;
static int g_nextId = 1;
static UINT g_bbW, g_bbH;

static std::string Describe(const Res& r)
{
	char buf[200];
	std::string fmt = FormatName(r.fmt);
	if (r.actual != D3DFMT_UNKNOWN && r.actual != r.fmt)
		fmt += " (created as " + FormatName(r.actual) + ")";
	snprintf(buf, sizeof(buf), "%s %ux%u %s%s%s%s", r.name.c_str(), r.w, r.h, fmt.c_str(),
		(r.usage & D3DUSAGE_RENDERTARGET) ? " RT" : "", (r.usage & D3DUSAGE_DEPTHSTENCIL) ? " DEPTH" : "",
		r.ms ? (" MSAAx" + std::to_string((int)r.ms)).c_str() : "");
	return buf;
}

static void Register(void* ptr, char prefix, UINT w, UINT h, D3DFORMAT fmt, D3DFORMAT actual, DWORD usage, D3DMULTISAMPLE_TYPE ms,
	bool isTexture, const std::string& creator)
{
	Res r;
	r.actual = actual;
	r.name = std::string(1, prefix) + std::to_string(g_nextId++);
	r.w = w;
	r.h = h;
	r.fmt = fmt;
	r.usage = usage;
	r.ms = ms;
	r.isTexture = isTexture;
	r.creator = creator;
	g_res[ptr] = r;
	LogInfo("Created %s (by %s)", Describe(r).c_str(), creator.c_str());
}

static void RegisterSwapChain(IDirect3DDevice9* dev, IDirect3DSurface9** bbOut, IDirect3DSurface9** dsOut)
{
	*bbOut = *dsOut = nullptr;
	for (auto it = g_res.begin(); it != g_res.end();)
		it = (it->second.name == "BB" || it->second.name == "AUTODEPTH") ? g_res.erase(it) : std::next(it);
	IDirect3DSurface9* s = nullptr;
	D3DSURFACE_DESC d;
	if (SUCCEEDED(dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &s)) && s)
	{
		s->GetDesc(&d);
		Res r;
		r.name = "BB";
		g_bbW = d.Width;
		g_bbH = d.Height;
		r.w = d.Width; r.h = d.Height; r.fmt = d.Format; r.usage = d.Usage; r.ms = d.MultiSampleType;
		r.creator = "swap chain";
		g_res[s] = r;
		*bbOut = s;
		s->Release();
	}
	s = nullptr;
	if (SUCCEEDED(dev->GetDepthStencilSurface(&s)) && s)
	{
		s->GetDesc(&d);
		Res r;
		r.name = "AUTODEPTH";
		r.w = d.Width; r.h = d.Height; r.fmt = d.Format; r.usage = d.Usage; r.ms = d.MultiSampleType;
		r.creator = "swap chain";
		g_res[s] = r;
		*dsOut = s;
		s->Release();
	}
}

// Name of a surface bound as render target / depth. Surfaces of RT textures are resolved to
// their texture via GetContainer.
static std::string SurfName(IDirect3DSurface9* s, bool full)
{
	if (!s)
		return "null";
	auto it = g_res.find(s);
	if (it != g_res.end())
		return full ? Describe(it->second) : it->second.name;

	Res r;
	D3DSURFACE_DESC d;
	if (SUCCEEDED(s->GetDesc(&d)))
	{
		r.w = d.Width; r.h = d.Height; r.fmt = d.Format; r.usage = d.Usage; r.ms = d.MultiSampleType;
	}
	r.transient = true;
	IDirect3DTexture9* tex = nullptr;
	if (SUCCEEDED(s->GetContainer(kIID_Texture9, (void**)&tex)) && tex)
	{
		auto t = g_res.find(tex);
		int level = 0;
		for (DWORD i = 0; i < tex->GetLevelCount(); i++)
		{
			IDirect3DSurface9* lv = nullptr;
			if (SUCCEEDED(tex->GetSurfaceLevel(i, &lv)) && lv)
			{
				bool match = lv == s;
				lv->Release();
				if (match)
				{
					level = (int)i;
					break;
				}
			}
		}
		r.name = (t != g_res.end() ? t->second.name : "T?" + std::to_string(g_nextId++)) + "." + std::to_string(level);
		tex->Release();
	}
	else
	{
		r.name = "S" + std::to_string(g_nextId++);
	}
	g_res[s] = r;
	return full ? Describe(r) : r.name;
}

// ---- Shader hashes -----------------------------------------------------------------------------

static std::unordered_map<void*, uint32_t> g_psHash;
static std::unordered_map<void*, uint32_t> g_vsHash;
// Soft shadows: shader handed to the game (rewritten) -> the game's original shader, used when
// soft shadows are toggled off and for exporting the original bytecode, and the other variants
// the menu switches to. Only the handed variant and the original are made with the shader; the
// menu's other widths and contact hardening are built from `code` when first drawn with them
// (h_SetPixelShader). Released when the game releases its shader (h_PsRelease).
struct SoftSet
{
	IDirect3DPixelShader9* original = nullptr; // owned
	IDirect3DPixelShader9* byWidth[5] = {};    // owned, except the one handed to the game; null until built
	IDirect3DPixelShader9* pcss = nullptr;     // contact hardening; owned, except when handed to the game
	IDirect3DPixelShader9* handed = nullptr;   // the shader the game holds (not owned)
	int pcssVersion = -1;                      // the contact hardening settings `pcss` was built with (-1 never tried)
	unsigned widthTried = 0;                   // bit w: building width w was tried (a failure isn't retried every draw)
	std::vector<DWORD> code;                   // the game's bytecode, to build the other variants (menu only)
	void Release()
	{
		if (original)
			original->Release();
		for (int w = 1; w <= 4; w++)
			if (byWidth[w] && byWidth[w] != handed)
				byWidth[w]->Release();
		if (pcss && pcss != handed)
			pcss->Release();
	}
};
static std::unordered_map<void*, SoftSet> g_softOriginal;
// With the frame dump on: the game's own bytecode of every pixel shader we changed (soft shadows
// and/or the AO output), so dumps export what the game shipped.
static std::unordered_map<void*, std::vector<DWORD>> g_gameCode;
// Shaders handed to the game that own something above (a SoftSet or game code) -> a number given
// at creation, never reused. The Release hook (h_PsRelease) looks it up before the shader is
// released and frees the entries only if it is unchanged afterwards: once the game's last
// reference is gone the address can be handed out again, and a shader created there by another
// thread in the meantime must keep its own entries.
static std::unordered_map<void*, uint32_t> g_psSerial;
static uint32_t g_psNextSerial = 0;
// Guards g_softOriginal, g_gameCode and g_psSerial. Unlike g_lock it is never held across a call
// into Direct3D or while taking another lock, so the Release hook, which runs on whichever thread
// releases a shader and inside whatever locks that caller (or a wrapper's d3d9.dll) holds, can
// always take it without risking a deadlock.
static CRITICAL_SECTION g_shaderLock;
struct ShaderLock
{
	ShaderLock() { EnterCriticalSection(&g_shaderLock); }
	~ShaderLock() { LeaveCriticalSection(&g_shaderLock); }
};
// Pixel shaders (as the game knows them) that write the AO output; drawing anything else in the
// opaque pass leaves the AO target undefined there, which gets logged.
static std::unordered_map<void*, bool> g_aoOutput;
static volatile bool g_softAny = false;
static LONG g_softRewritten = 0, g_softSkipped = 0, g_softFailed = 0;
// Bumped (under g_shaderLock) whenever g_softOriginal or a set's variants change, or a pixel shader
// is created (its address may be a released one's): h_SetPixelShader's cache drops older entries.
static volatile LONG g_softGen = 0;
// The last shader the opaque-pass AO check (BeforeDraw) looked up; reset when a pixel shader is
// created, as the address may be reused.
static void* volatile g_aoCheckedPs = nullptr;
// h_SetPixelShader's cache: game shader -> the shader it hands to Direct3D for the settings in `key`.
struct PsSubCache
{
	void* ps;
	IDirect3DPixelShader9* sub;
	int key;
	LONG gen;
};
enum { kPsSubCache = 64 };
static PsSubCache g_psSubCache[kPsSubCache];

static uint32_t HashShader(const DWORD* code)
{
	uint32_t h = 2166136261u;
	if (!code)
		return 0;
	for (size_t i = 0; i < (1u << 20); i++)
	{
		DWORD tok = code[i];
		for (int b = 0; b < 4; b++)
		{
			h ^= (tok >> (8 * b)) & 0xFF;
			h *= 16777619u;
		}
		if (tok == 0x0000FFFF) // D3DSIO_END
			break;
	}
	return h;
}

// Number of tokens in shader bytecode, the end token included. Walks the instructions rather than
// stopping at the first 0x0000FFFF, which can also be a value inside a comment (the constant table)
// or an immediate constant. SM1 has no instruction lengths: there only comments are skipped.
static size_t ShaderTokenCount(const DWORD* code)
{
	const bool sm2 = ((code[0] >> 8) & 0xFF) >= 2;
	for (size_t i = 1; i < (1u << 20);)
	{
		DWORD tok = code[i];
		if (tok == 0x0000FFFF) // end
			return i + 1;
		if ((tok & 0xFFFF) == 0xFFFE) // comment: length in bits 16..30
			i += 1 + ((tok >> 16) & 0x7FFF);
		else
			i += sm2 ? 1 + ((tok >> 24) & 0xF) : 1; // SM2+: instruction length in tokens
	}
	return 1u << 20;
}

// ---- Tracked device state ----------------------------------------------------------------------

enum { kTexStages = 20 }; // 16 pixel samplers + displacement + 4 vertex samplers (mapped to 16..19)

static IDirect3DSurface9* g_rt[4];
static IDirect3DSurface9* g_ds;
static IDirect3DBaseTexture9* g_tex[kTexStages];
static void* g_ps;
static void* g_vs;
static D3DVIEWPORT9 g_vp;

static void ResetTrackedState(IDirect3DSurface9* bb, IDirect3DSurface9* autoDepth)
{
	memset(g_rt, 0, sizeof(g_rt));
	memset(g_tex, 0, sizeof(g_tex));
	g_rt[0] = bb;
	g_ds = autoDepth;
	g_ps = nullptr;
	g_vs = nullptr;
	memset(&g_vp, 0, sizeof(g_vp));
}

// ---- Capture -----------------------------------------------------------------------------------

static volatile bool g_capturing = false;
static int g_framesLeft = 0;
static std::string g_out;
static int g_lines = 0;
static int g_event = 0;
static std::string g_deviceInfo;

struct Segment
{
	int draws = 0, prims = 0, zTest = 0, zWrite = 0, blend = 0, noColor = 0;
	std::vector<void*> ps;
	std::vector<std::pair<void*, int>> reads; // RT texture, stage
} g_seg;

// Pixel shaders that sample the sun shadow atlas this capture, with the sampler stage and draw count.
struct ShadowPs
{
	void* ps;
	int stage, draws;
};
static std::vector<ShadowPs> g_shadowPs;

// How each depth buffer was used this capture (to tell the prepass buffer from the main one, and
// the viewport depth range its values were written with).
struct DepthUse
{
	int draws = 0, zWrite = 0, colourOff = 0, firstEvent = 0;
	float minZ = 0, maxZ = 1; // viewport depth range of the last depth-writing draw
	bool mixedRange = false;  // depth-writing draws used more than one viewport depth range
};
static std::unordered_map<void*, DepthUse> g_depthUse;
static std::vector<void*> g_capDepth; // depth surfaces in order of first use (alive this frame)

// Shader constants at the first draw of each vertex / pixel shader this capture, to find where
// the game keeps its camera matrices, sun direction, ambient terms and so on.
enum { kVsConsts = 256, kPsConsts = 224, kMaxSnaps = 400 };
struct ShaderSnap
{
	void* shader;
	bool vertex;
	int draws, event;
	std::string bindings;
	std::vector<float> consts; // float4 registers c0..
};
static std::vector<ShaderSnap> g_snaps;
static std::unordered_map<void*, size_t> g_snapIndex[2]; // [vertex]

// The sun shadow atlas: a render-target texture four cascades wide (e.g. 16384x4096 R32F).
static bool IsShadowAtlas(const Res& r)
{
	return r.isTexture && r.h >= 256 && r.w == 4 * r.h;
}

static void Out(const char* fmt, ...)
{
	if (g_lines > 100000)
		return;
	char buf[1024];
	va_list a;
	va_start(a, fmt);
	vsnprintf(buf, sizeof(buf), fmt, a);
	va_end(a);
	g_out += buf;
	g_out += '\n';
	if (++g_lines == 100000)
		g_out += "... (truncated)\n";
}

static std::string Bindings()
{
	std::string s = "RT0=" + SurfName(g_rt[0], false);
	for (int i = 1; i < 4; i++)
		if (g_rt[i])
			s += " RT" + std::to_string(i) + "=" + SurfName(g_rt[i], false);
	s += " DS=" + SurfName(g_ds, false);
	return s;
}

static void FlushSegment()
{
	if (!g_seg.draws)
		return;
	std::string ps;
	for (size_t i = 0; i < g_seg.ps.size() && i < 8; i++)
	{
		auto it = g_psHash.find(g_seg.ps[i]);
		char h[16];
		if (!g_seg.ps[i])
			snprintf(h, sizeof(h), "none");
		else if (it != g_psHash.end())
			snprintf(h, sizeof(h), "%08X", it->second);
		else
			snprintf(h, sizeof(h), "?");
		ps += (i ? " " : "") + std::string(h);
	}
	if (g_seg.ps.size() > 8)
		ps += " +" + std::to_string(g_seg.ps.size() - 8);
	std::string reads;
	for (auto& r : g_seg.reads)
	{
		auto it = g_res.find(r.first);
		reads += " " + (it != g_res.end() ? it->second.name : std::string("?")) + "@s" + std::to_string(r.second);
	}
	Out("      %4d draws %7d prims | ztest %d zwrite %d blend %d colour-off %d | [%s] | ps: %s%s%s",
		g_seg.draws, g_seg.prims, g_seg.zTest, g_seg.zWrite, g_seg.blend, g_seg.noColor, Bindings().c_str(), ps.c_str(),
		reads.empty() ? "" : " | reads:", reads.c_str());
	g_seg = Segment();
}

static void Event(const std::string& text, const std::string& caller)
{
	// The hooks look at g_capturing before they take the lock: one may get it only after EndCapture
	// (or a Reset) ended the capture, and from then on the output is EndCapture's alone.
	if (!g_capturing)
		return;
	FlushSegment();
	Out("%5d %-90s <- %s", ++g_event, text.c_str(), caller.c_str());
}

static std::vector<void*> g_capTex; // RT textures sampled during the dump (we hold a reference)

// A reference to what the capture keeps for EndCapture (sampled RT textures, depth buffers, drawn
// shaders), so nothing the game releases or streams out in between is freed before it is read.
// From the device where it can be asked (the binding is the device's, so the object is alive);
// nullptr if the device has something else bound than the tracked state says (an effect's pass
// left it changed): that one is left out of the dump. A pure device can't be asked for its textures
// (`hr` failed); then the tracked pointer is taken as it is.
template <typename T> static T* HoldBound(T* tracked, HRESULT hr, T* bound)
{
	if (FAILED(hr))
	{
		tracked->AddRef();
		return tracked;
	}
	if (bound == tracked)
		return bound; // the getter's reference becomes ours
	if (bound)
		bound->Release();
	return nullptr;
}

static void ReleaseCaptureRefs();

static void OnDraw(IDirect3DDevice9* dev, UINT prims)
{
	if (!g_capturing)
		return;
	// Query the real state (the game may set it through state blocks, which bypass SetRenderState).
	DWORD zEnable = 0, zWrite = 0, blend = 0, colorWrite = 0xF;
	dev->GetRenderState(D3DRS_ZENABLE, &zEnable);
	dev->GetRenderState(D3DRS_ZWRITEENABLE, &zWrite);
	dev->GetRenderState(D3DRS_ALPHABLENDENABLE, &blend);
	dev->GetRenderState(D3DRS_COLORWRITEENABLE, &colorWrite);
	Lock l;
	if (!g_capturing)
		return; // ended while this thread waited for the lock
	g_seg.draws++;
	g_seg.prims += prims;
	if (zEnable && g_ds)
	{
		g_seg.zTest++;
		if (zWrite)
			g_seg.zWrite++;
	}
	if (blend)
		g_seg.blend++;
	bool colourOff = !(colorWrite & 0xF) || !g_rt[0];
	if (colourOff)
		g_seg.noColor++;
	if (g_ds)
	{
		auto ins = g_depthUse.emplace(g_ds, DepthUse());
		DepthUse& u = ins.first->second;
		if (ins.second)
		{
			u.firstEvent = g_event;
			// Pure devices answer this one too: failing, nothing is bound.
			IDirect3DSurface9* bound = nullptr;
			if (FAILED(dev->GetDepthStencilSurface(&bound)))
				bound = nullptr;
			if (HoldBound(g_ds, S_OK, bound))
				g_capDepth.push_back(g_ds);
		}
		u.draws++;
		if (colourOff)
			u.colourOff++;
		if (zEnable && zWrite)
		{
			if (u.zWrite && (u.minZ != g_vp.MinZ || u.maxZ != g_vp.MaxZ))
				u.mixedRange = true;
			u.zWrite++;
			u.minZ = g_vp.MinZ;
			u.maxZ = g_vp.MaxZ;
		}
	}
	for (int vertex = 0; vertex < 2; vertex++)
	{
		void* sh = vertex ? g_vs : g_ps;
		if (!sh)
			continue;
		auto it = g_snapIndex[vertex].find(sh);
		if (it != g_snapIndex[vertex].end())
		{
			g_snaps[it->second].draws++;
			continue;
		}
		if (g_snaps.size() >= kMaxSnaps)
			continue;
		// The game is drawing with it, so it is alive; held until EndCapture reads its bytecode.
		((IUnknown*)sh)->AddRef();
		ShaderSnap sn;
		sn.shader = sh;
		sn.vertex = vertex != 0;
		sn.draws = 1;
		sn.event = g_event;
		sn.bindings = Bindings();
		sn.consts.assign((vertex ? kVsConsts : kPsConsts) * 4, 0.0f);
		if (vertex)
			dev->GetVertexShaderConstantF(0, sn.consts.data(), kVsConsts);
		else
			dev->GetPixelShaderConstantF(0, sn.consts.data(), kPsConsts);
		g_snapIndex[vertex][sh] = g_snaps.size();
		g_snaps.push_back(std::move(sn));
	}
	if (std::find(g_seg.ps.begin(), g_seg.ps.end(), g_ps) == g_seg.ps.end())
		g_seg.ps.push_back(g_ps);
	for (int i = 0; i < kTexStages; i++)
	{
		if (!g_tex[i])
			continue;
		auto it = g_res.find(g_tex[i]);
		if (it == g_res.end() || !it->second.isTexture)
			continue;
		if (std::find(g_capTex.begin(), g_capTex.end(), g_tex[i]) == g_capTex.end())
		{
			IDirect3DBaseTexture9* bound = nullptr;
			HRESULT hr = dev->GetTexture(i < 16 ? (DWORD)i : D3DVERTEXTEXTURESAMPLER0 + (DWORD)(i - 16), &bound);
			if (HoldBound(g_tex[i], hr, bound))
				g_capTex.push_back(g_tex[i]);
		}
		std::pair<void*, int> key(g_tex[i], i);
		if (std::find(g_seg.reads.begin(), g_seg.reads.end(), key) == g_seg.reads.end())
			g_seg.reads.push_back(key);
		if (g_ps && i < 16 && IsShadowAtlas(it->second))
		{
			auto sp = std::find_if(g_shadowPs.begin(), g_shadowPs.end(), [&](const ShadowPs& x) { return x.ps == g_ps && x.stage == i; });
			if (sp == g_shadowPs.end())
			{
				((IUnknown*)g_ps)->AddRef(); // held until EndCapture exports it, like the snapshots' shaders
				g_shadowPs.push_back({ g_ps, i, 1 });
			}
			else
				sp->draws++;
		}
	}
}

static void BeginCapture()
{
	ReleaseCaptureRefs(); // nothing should be left; never carry a reference into the next capture
	Lock l;
	for (auto it = g_res.begin(); it != g_res.end();)
		it = it->second.transient ? g_res.erase(it) : std::next(it);
	g_out.clear();
	g_lines = 0;
	g_event = 0;
	g_seg = Segment();
	g_capTex.clear();
	g_shadowPs.clear();
	g_depthUse.clear();
	g_capDepth.clear();
	g_snaps.clear();
	g_snapIndex[0].clear();
	g_snapIndex[1].clear();
	g_framesLeft = g_framesToCapture;

	SYSTEMTIME t;
	GetLocalTime(&t);
	Out("AC2ShadowOverhaul frame dump %04d-%02d-%02d %02d:%02d:%02d", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
	Out("%s", g_deviceInfo.c_str());
	Out("");
	Out("Render target / depth resources (name, size, format, created by):");
	std::vector<std::pair<int, const Res*>> list;
	for (auto& kv : g_res)
	{
		const Res& r = kv.second;
		int order = atoi(r.name.c_str() + 1);
		list.push_back({ r.name[0] == 'B' || r.name[0] == 'A' ? -1 : order, &r });
	}
	std::sort(list.begin(), list.end(), [](const std::pair<int, const Res*>& a, const std::pair<int, const Res*>& b) { return a.first < b.first; });
	for (auto& e : list)
		Out("  %-60s %s", Describe(*e.second).c_str(), e.second->creator.c_str());
	Out("");
	Out("Legend: event lines show state changes with the calling game address. Indented lines summarise the");
	Out("draws between two events: draw / primitive counts, how many had depth test / depth write / alpha blend");
	Out("enabled or colour writes off (depth-only), the bindings, pixel shader hashes and RT textures sampled.");
	Out("");
	Out("Start bindings: %s", Bindings().c_str());
	g_capturing = true;
}

// ---- Readback of single-channel float targets (to see what a "depth" colour target contains) ---

static uint32_t Crc32(const unsigned char* p, size_t n, uint32_t c = 0xFFFFFFFFu)
{
	static uint32_t table[256];
	if (!table[1])
		for (uint32_t i = 0; i < 256; i++)
		{
			uint32_t v = i;
			for (int k = 0; k < 8; k++)
				v = (v & 1) ? 0xEDB88320u ^ (v >> 1) : v >> 1;
			table[i] = v;
		}
	for (size_t i = 0; i < n; i++)
		c = table[(c ^ p[i]) & 0xFF] ^ (c >> 8);
	return c;
}

static void Put32(std::string& s, uint32_t v)
{
	s += (char)(v >> 24);
	s += (char)(v >> 16);
	s += (char)(v >> 8);
	s += (char)v;
}

static void PngChunk(std::string& out, const char* type, const std::string& data)
{
	Put32(out, (uint32_t)data.size());
	std::string body = std::string(type, 4) + data;
	out += body;
	Put32(out, Crc32((const unsigned char*)body.data(), body.size()) ^ 0xFFFFFFFFu);
}

// 8-bit greyscale (channels 1) or RGB (channels 3) PNG, uncompressed (stored deflate blocks).
static bool WritePng(const char* path, const std::vector<unsigned char>& px, unsigned w, unsigned h, unsigned channels = 1)
{
	std::string raw;
	size_t row = (size_t)w * channels;
	raw.reserve((row + 1) * h);
	for (unsigned y = 0; y < h; y++)
	{
		raw += '\0';
		raw.append((const char*)&px[(size_t)y * row], row);
	}
	std::string z("\x78\x01", 2);
	size_t pos = 0;
	do
	{
		size_t len = std::min<size_t>(65535, raw.size() - pos);
		bool last = pos + len >= raw.size();
		z += (char)(last ? 1 : 0);
		z += (char)(len & 0xFF);
		z += (char)(len >> 8);
		z += (char)(~len & 0xFF);
		z += (char)((~len >> 8) & 0xFF);
		z.append(raw, pos, len);
		pos += len;
	} while (pos < raw.size());
	uint32_t a = 1, b = 0;
	for (unsigned char c : raw)
	{
		a = (a + c) % 65521;
		b = (b + a) % 65521;
	}
	Put32(z, (b << 16) | a);

	std::string png("\x89PNG\r\n\x1a\n", 8);
	std::string ihdr;
	Put32(ihdr, w);
	Put32(ihdr, h);
	ihdr += std::string(channels == 3 ? "\x08\x02\x00\x00\x00" : "\x08\x00\x00\x00\x00", 5); // 8-bit grey / RGB
	PngChunk(png, "IHDR", ihdr);
	PngChunk(png, "IDAT", z);
	PngChunk(png, "IEND", "");
	FILE* f = fopen(path, "wb");
	if (!f)
		return false;
	fwrite(png.data(), 1, png.size(), f);
	fclose(f);
	return true;
}

static float HalfToFloat(uint16_t h)
{
	uint32_t sign = (uint32_t)(h >> 15) << 31, exp = (h >> 10) & 0x1F, man = h & 0x3FF, bits;
	if (exp == 0)
	{
		float v = man / 1024.0f / 16384.0f;
		return sign ? -v : v;
	}
	if (exp == 31)
		bits = sign | 0x7F800000u | (man << 13);
	else
		bits = sign | ((exp + 112) << 23) | (man << 13);
	float f;
	memcpy(&f, &bits, 4);
	return f;
}

// ---- Shadow shader export ----------------------------------------------------------------------
// Writes every pixel shader that sampled the shadow atlas: raw bytecode as <hash>.cso (for offline
// work) and a D3DX disassembly into one text file. D3DX comes from the d3dx9_42.dll the game
// already loads; only the one function and ID3DXBuffer's vtable are declared here.

struct D3DXBufferVtbl
{
	void* qi;
	void* addRef;
	ULONG(__stdcall* Release)(void*);
	void*(__stdcall* GetBufferPointer)(void*);
	DWORD(__stdcall* GetBufferSize)(void*);
};
struct D3DXBuffer
{
	D3DXBufferVtbl* vt;
};
typedef HRESULT(WINAPI* PFN_D3DXDisassembleShader)(const DWORD*, BOOL, LPCSTR, D3DXBuffer**);

typedef HRESULT(WINAPI* PFN_D3DDisassemble)(const void*, SIZE_T, UINT, LPCSTR, D3DXBuffer**); // ID3DBlob = same vtable

static std::string DisassembleShader(const DWORD* code, UINT size)
{
	// The game's d3dx9_42.dll first; D3DCompiler (also handles SM3 bytecode) as a fallback.
	static PFN_D3DXDisassembleShader d3dx = nullptr;
	static PFN_D3DDisassemble compiler = nullptr;
	static bool looked = false;
	if (!looked)
	{
		looked = true;
		for (const char* d : { "d3dx9_42.dll", "d3dx9_43.dll" })
		{
			HMODULE m = GetModuleHandleA(d);
			if (!m)
				m = LoadLibraryA(d);
			if (m && (d3dx = (PFN_D3DXDisassembleShader)GetProcAddress(m, "D3DXDisassembleShader")) != nullptr)
				break;
		}
		if (!d3dx)
			for (const char* d : { "D3DCompiler_43.dll", "D3DCompiler_47.dll" })
			{
				HMODULE m = LoadLibraryA(d);
				if (m && (compiler = (PFN_D3DDisassemble)GetProcAddress(m, "D3DDisassemble")) != nullptr)
					break;
			}
	}
	D3DXBuffer* buf = nullptr;
	HRESULT hr = E_FAIL;
	if (d3dx)
		hr = d3dx(code, FALSE, nullptr, &buf);
	else if (compiler)
		hr = compiler(code, size, 0, nullptr, &buf);
	else
		return "(no shader disassembler available)\n";
	if (FAILED(hr) || !buf)
		return "(disassembly failed)\n";
	std::string text((const char*)buf->vt->GetBufferPointer(buf), buf->vt->GetBufferSize(buf));
	buf->vt->Release(buf);
	while (!text.empty() && text.back() == '\0')
		text.pop_back();
	return text;
}

// True if SM2/SM3 bytecode declares sampler register `stage` (a "dcl_* sN" instruction). The game
// leaves the atlas bound for the whole frame, so being bound doesn't mean a shader samples it.
static bool ShaderDeclaresSampler(const DWORD* code, size_t count, int stage)
{
	if (count < 2 || (code[0] & 0xFFFF0000) != 0xFFFF0000 || ((code[0] >> 8) & 0xFF) < 2)
		return false;
	for (size_t i = 1; i < count;)
	{
		DWORD tok = code[i];
		if (tok == 0x0000FFFF) // end
			break;
		if ((tok & 0xFFFF) == 0xFFFE) // comment: length in bits 16..30
		{
			i += 1 + ((tok >> 16) & 0x7FFF);
			continue;
		}
		size_t len = (tok >> 24) & 0xF; // SM2+: instruction length in tokens
		if ((tok & 0xFFFF) == 0x1F && len >= 2 && i + 2 < count) // dcl usage, dest
		{
			DWORD dst = code[i + 2];
			int type = (int)(((dst >> 28) & 7) | ((dst >> 8) & 0x18));
			if (type == 10 /* D3DSPR_SAMPLER */ && (int)(dst & 0x7FF) == stage)
				return true;
		}
		i += 1 + len;
	}
	return false;
}

static std::vector<DWORD> ShaderCode(void* shader, bool vertex)
{
	UINT size = 0;
	std::vector<DWORD> code;
	if (vertex)
	{
		auto vs = (IDirect3DVertexShader9*)shader;
		if (FAILED(vs->GetFunction(nullptr, &size)) || !size || size > (1u << 20))
			return code;
		code.resize((size + 3) / 4);
		if (FAILED(vs->GetFunction(code.data(), &size)))
			code.clear();
	}
	else
	{
		{
			ShaderLock l;
			auto it = g_gameCode.find(shader);
			if (it != g_gameCode.end())
				return it->second; // the game's original, not our rewrite
		}
		auto ps = (IDirect3DPixelShader9*)shader;
		if (FAILED(ps->GetFunction(nullptr, &size)) || !size || size > (1u << 20))
			return code;
		code.resize((size + 3) / 4);
		if (FAILED(ps->GetFunction(code.data(), &size)))
			code.clear();
	}
	return code;
}

static void ExportShadowShaders(const char* base)
{
	std::vector<ShadowPs> list;
	{
		Lock l;
		list = g_shadowPs;
	}
	std::sort(list.begin(), list.end(), [](const ShadowPs& a, const ShadowPs& b) { return a.draws > b.draws; });

	struct Found
	{
		ShadowPs sp;
		std::vector<DWORD> code;
		UINT size;
		uint32_t hash;
	};
	std::vector<Found> found;
	for (const ShadowPs& sp : list)
	{
		std::vector<DWORD> code = ShaderCode(sp.ps, false); // the game's original, not our rewrite
		UINT size = (UINT)code.size() * 4;
		if (code.empty() || !ShaderDeclaresSampler(code.data(), code.size(), sp.stage))
			continue;
		uint32_t h = HashShader(code.data());
		found.push_back({ sp, std::move(code), size, h });
	}
	Out("");
	Out("Pixel shaders sampling the shadow atlas: %d of %d drawn with it bound (disassembly in %s_shaders.txt)", (int)found.size(),
		(int)list.size(), strrchr(base, '\\') ? strrchr(base, '\\') + 1 : base);
	if (found.empty())
		return;

	char dir[MAX_PATH];
	snprintf(dir, sizeof(dir), "%s_shaders", base);
	CreateDirectoryA(dir, nullptr);
	std::string text;
	int written = 0;
	for (Found& fd : found)
	{
		const ShadowPs& sp = fd.sp;
		std::vector<DWORD>& code = fd.code;
		UINT size = fd.size;
		uint32_t h = fd.hash;
		Out("  PS %08X  atlas at s%d  %d draws  %u bytes", h, sp.stage, sp.draws, size);

		char path[MAX_PATH];
		snprintf(path, sizeof(path), "%s\\%08X.cso", dir, h);
		if (FILE* f = fopen(path, "wb"))
		{
			fwrite(code.data(), 1, size, f);
			fclose(f);
		}
		char head[160];
		snprintf(head, sizeof(head), "==== PS %08X | shadow atlas at s%d | %d draws | %u bytes ====\n", h, sp.stage, sp.draws, size);
		text += head;
		text += DisassembleShader(code.data(), size);
		text += "\n\n";
		written++;
	}
	char path[MAX_PATH];
	snprintf(path, sizeof(path), "%s_shaders.txt", base);
	if (FILE* f = fopen(path, "w"))
	{
		fwrite(text.data(), 1, text.size(), f);
		fclose(f);
	}
	LogInfo("Exported %d shadow-sampling pixel shaders to %s_shaders.txt / %s.", written, base, dir);
}

// ---- Device hook slots ---------------------------------------------------------------------------
//
// What each hooked vtable slot holds and how the hooks there are chained (see "Device hooks and their
// watchdog" below). Declared here for HOOK_ENTRY, at the start of every device hook.

enum
{
	kDeviceSlots = 119, // IDirect3DDevice9's methods
	kMaxRepairs = 5,
};

// The threads inside one slot's call down the chain. Thread ids rather than thread_local (see
// features.h); claimed with interlocked operations, since the game calls the device from its loading
// threads too. A thread finding every entry taken goes unguarded.
struct ThreadSet
{
	volatile LONG ids[8];
	int Add(DWORD id)
	{
		for (int i = 0; i < 8; i++)
			if (InterlockedCompareExchange(&ids[i], (LONG)id, 0) == 0)
				return i;
		return -1;
	}
	void Remove(int i)
	{
		if (i >= 0)
			InterlockedExchange(&ids[i], 0);
	}
	bool Has(DWORD id) const
	{
		for (int i = 0; i < 8; i++)
			if ((DWORD)ids[i] == id)
				return true;
		return false;
	}
};

struct SlotHook
{
	const char* name;
	void* hook;          // our h_ function
	void** orig;         // its o_ pointer: what it calls on to
	void* up;            // chained: the thunk in the slot
	void* down;          // chained: what o_ points to
	void* volatile next; // chained: the other hook, which Down calls
	void* volatile real; // chained: what o_ was before; Up's way out of a loop
	volatile bool chained;
	volatile LONG loopLogged;
	ThreadSet inDown, inFallback;
	volatile unsigned calls;    // our hook's calls on the game's device (HOOK_ENTRY; not exact across threads)
	void* volatile cameBack;    // chained: `next` called our hook directly (HOOK_ENTRY); the watchdog unchains
	// The watchdog's view of another hook found in the slot (StillReachesUs).
	void* accepted;             // known to call ours: left in the slot
	void* watched;              // being watched since watchedSince, when calls was watchedCalls
	unsigned watchedCalls;
	DWORD watchedSince;
	bool watchedLost;           // watched long enough without a call reaching ours: taken as lost
};
static SlotHook g_slots[kDeviceSlots]; // by vtable index; hook is null for slots we don't hook
static std::vector<int> g_hookedSlots;

// The game's device (see "Which device is the game's" below). Every device of its class shares the
// vtable, and so the hooks: another one's calls are passed straight on (HOOK_ENTRY).
static IDirect3DDevice9* volatile g_gameDev;

// Our hook was called directly by the hook we put ours in front of (it saved ours as its original):
// this thread is inside our call down the chain on that slot. The call goes on to what our hook
// called before (as if we weren't chained), and the watchdog puts that hook back in front of ours.
static bool CameBackDirectly(int slot)
{
	SlotHook& s = g_slots[slot];
	if (!s.inDown.Has(GetCurrentThreadId()))
		return false;
	if (!s.cameBack)
		s.cameBack = s.next;
	return true;
}

// Original device functions (filled in by HookDevice).
#define ORIG(name, ret, ...) typedef ret(__stdcall* PFN_##name)(IDirect3DDevice9*, ##__VA_ARGS__); static PFN_##name o_##name;

ORIG(Reset, HRESULT, D3DPRESENT_PARAMETERS*)
ORIG(Present, HRESULT, const RECT*, const RECT*, HWND, const RGNDATA*)
ORIG(CreateTexture, HRESULT, UINT, UINT, UINT, DWORD, D3DFORMAT, D3DPOOL, IDirect3DTexture9**, HANDLE*)
ORIG(CreateRenderTarget, HRESULT, UINT, UINT, D3DFORMAT, D3DMULTISAMPLE_TYPE, DWORD, BOOL, IDirect3DSurface9**, HANDLE*)
ORIG(CreateDepthStencilSurface, HRESULT, UINT, UINT, D3DFORMAT, D3DMULTISAMPLE_TYPE, DWORD, BOOL, IDirect3DSurface9**, HANDLE*)
ORIG(StretchRect, HRESULT, IDirect3DSurface9*, const RECT*, IDirect3DSurface9*, const RECT*, D3DTEXTUREFILTERTYPE)
ORIG(ColorFill, HRESULT, IDirect3DSurface9*, const RECT*, D3DCOLOR)
ORIG(SetRenderTarget, HRESULT, DWORD, IDirect3DSurface9*)
ORIG(SetDepthStencilSurface, HRESULT, IDirect3DSurface9*)
ORIG(GetDepthStencilSurface, HRESULT, IDirect3DSurface9**)
ORIG(BeginScene, HRESULT)
ORIG(EndScene, HRESULT)
ORIG(Clear, HRESULT, DWORD, const D3DRECT*, DWORD, D3DCOLOR, float, DWORD)
ORIG(SetViewport, HRESULT, const D3DVIEWPORT9*)
ORIG(SetTexture, HRESULT, DWORD, IDirect3DBaseTexture9*)
ORIG(GetRenderTargetData, HRESULT, IDirect3DSurface9*, IDirect3DSurface9*)
ORIG(SetSamplerState, HRESULT, DWORD, D3DSAMPLERSTATETYPE, DWORD)
ORIG(SetVertexShaderConstantF, HRESULT, UINT, const float*, UINT)
ORIG(DrawPrimitive, HRESULT, D3DPRIMITIVETYPE, UINT, UINT)
ORIG(DrawIndexedPrimitive, HRESULT, D3DPRIMITIVETYPE, INT, UINT, UINT, UINT, UINT)
ORIG(DrawPrimitiveUP, HRESULT, D3DPRIMITIVETYPE, UINT, const void*, UINT)
ORIG(DrawIndexedPrimitiveUP, HRESULT, D3DPRIMITIVETYPE, UINT, UINT, UINT, const void*, D3DFORMAT, const void*, UINT)
ORIG(CreateVertexShader, HRESULT, const DWORD*, IDirect3DVertexShader9**)
ORIG(SetVertexShader, HRESULT, IDirect3DVertexShader9*)
ORIG(CreatePixelShader, HRESULT, const DWORD*, IDirect3DPixelShader9**)
ORIG(SetPixelShader, HRESULT, IDirect3DPixelShader9*)

// The start of every device hook, cheap as it runs on every call: a call that came back to us
// directly from the hook we put ours in front of (CameBackDirectly; only looked at while the slot is
// chained) goes on to what we called before; another device's call is passed straight on; the game's
// is counted for the watchdog (StillReachesUs).
#define HOOK_ENTRY(name, ...) \
	if (g_slots[DEV_##name].chained && CameBackDirectly(DEV_##name)) \
		return ((PFN_##name)g_slots[DEV_##name].real)(dev, ##__VA_ARGS__); \
	if (dev != g_gameDev) \
		return o_##name(dev, ##__VA_ARGS__); \
	g_slots[DEV_##name].calls++

// Text overlays (menus, warnings) draw through the device vtable: pass their calls straight on.
// Only on the thread that asked for it (features.h): a loading thread's calls are the game's.
#define FX_PASSTHROUGH(name, ...) \
	if (Fx_Passthrough()) \
	return o_##name(dev, ##__VA_ARGS__)


// Reads level 0 of an R32F / R16F render-target texture into floats.
static bool ReadFloats(IDirect3DDevice9* dev, IDirect3DTexture9* tex, std::vector<float>& v, UINT& w, UINT& h, std::string& err)
{
	D3DSURFACE_DESC d = {};
	if (FAILED(tex->GetLevelDesc(0, &d)))
	{
		err = "GetLevelDesc failed";
		return false;
	}
	if (d.Format != D3DFMT_R32F && d.Format != D3DFMT_R16F)
	{
		err = "not R32F / R16F";
		return false;
	}
	IDirect3DSurface9 *src = nullptr, *sys = nullptr;
	if (FAILED(tex->GetSurfaceLevel(0, &src)) || !src)
	{
		err = "GetSurfaceLevel failed";
		return false;
	}
	bool ok = false;
	if (FAILED(dev->CreateOffscreenPlainSurface(d.Width, d.Height, d.Format, D3DPOOL_SYSTEMMEM, &sys, NULL)) || !sys)
	{
		err = "CreateOffscreenPlainSurface failed";
	}
	else
	{
		D3DLOCKED_RECT lr;
		if (FAILED(dev->GetRenderTargetData(src, sys)) || FAILED(sys->LockRect(&lr, NULL, D3DLOCK_READONLY)))
		{
			err = "GetRenderTargetData/LockRect failed";
		}
		else
		{
			w = d.Width;
			h = d.Height;
			v.resize((size_t)w * h);
			for (UINT y = 0; y < h; y++)
			{
				const unsigned char* row = (const unsigned char*)lr.pBits + (size_t)y * lr.Pitch;
				for (UINT x = 0; x < w; x++)
					v[(size_t)y * w + x] = d.Format == D3DFMT_R32F ? ((const float*)row)[x] : HalfToFloat(((const uint16_t*)row)[x]);
			}
			sys->UnlockRect();
			ok = true;
		}
		sys->Release();
	}
	src->Release();
	return ok;
}

static const char* FileName(const char* path)
{
	const char* name = strrchr(path, '\\');
	return name ? name + 1 : path;
}

// Statistics of a depth-like float image (cleared to 1.0) plus a greyscale picture of it.
static std::string AnalyseFloats(const std::vector<float>& v, UINT w, UINT h, const char* label, const char* pngPath)
{
	const float clearValue = 1.0f; // the game clears its float targets and depth buffers to 1
	std::vector<float> geo;
	geo.reserve(v.size() / 4);
	size_t cleared = 0, above1 = 0, negative = 0, samples = 0;
	for (size_t i = 0; i < v.size(); i += 4) // every 4th pixel is plenty for statistics
	{
		samples++;
		if (v[i] == clearValue)
			cleared++;
		else
			geo.push_back(v[i]);
		if (v[i] > 1.0f)
			above1++;
		if (v[i] < 0.0f)
			negative++;
	}
	if (!samples)
		return "empty";
	std::sort(geo.begin(), geo.end());
	auto pct = [&](double p) { return geo.empty() ? 0.0f : geo[(size_t)(p * (geo.size() - 1))]; };
	float lo = pct(0.01), hi = pct(0.99);
	auto at = [&](double fx, double fy) { return v[(size_t)(fy * (h - 1)) * w + (size_t)(fx * (w - 1))]; };
	char buf[700];
	snprintf(buf, sizeof(buf),
		"%s %ux%u | cleared (==1.0) %.1f%% | >1.0 %.1f%% | <0 %.1f%% | geometry min %g p1 %g p25 %g p50 %g p75 %g p99 %g max %g | "
		"centre %g, lower-centre %g, left %g, right %g",
		label, w, h, 100.0 * cleared / samples, 100.0 * above1 / samples, 100.0 * negative / samples, geo.empty() ? 0.0f : geo.front(),
		lo, pct(0.25), pct(0.5), pct(0.75), hi, geo.empty() ? 0.0f : geo.back(), at(0.5, 0.5), at(0.5, 0.75), at(0.25, 0.5),
		at(0.75, 0.5));
	std::string result = buf;

	// Image: geometry from p1 (black) to p99 (light grey), cleared pixels white. The values are z/w,
	// which bunches everything past a few metres just below 1.0; log(1 - z/w) is log distance
	// (distance ~ near / (1 - z/w)), so equal grey steps are equal distance ratios.
	unsigned step = (w + 1279) / 1280;
	unsigned ow = w / step, oh = h / step;
	std::vector<unsigned char> px((size_t)ow * oh);
	auto logDist = [](float f) { return -logf(fmaxf(1.0f - f, 1e-7f)); };
	float logLo = logDist(lo), logHi = logDist(hi);
	float range = logHi > logLo ? logHi - logLo : 1.0f;
	for (unsigned y = 0; y < oh; y++)
		for (unsigned x = 0; x < ow; x++)
		{
			float f = v[(size_t)(y * step) * w + x * step];
			float n = (logDist(f) - logLo) / range;
			n = n < 0 ? 0 : (n > 1 ? 1 : n);
			px[(size_t)y * ow + x] = f == clearValue ? 255 : (unsigned char)(n * 230.0f);
		}
	if (WritePng(pngPath, px, ow, oh))
		result += std::string(" | image ") + FileName(pngPath);
	return result;
}

// ---- Depth buffer readback ---------------------------------------------------------------------
// With [Debug] FrameDumpDepth the game's depth buffers are INTZ textures. To read one, it is drawn
// into an R32F render target with a tiny pixel shader and that target is read back.

static IDirect3DPixelShader9* g_depthPs; // shaders survive Reset; kept for the device's lifetime

// Our own calls go straight to the original device functions so the dump's tracked bindings stay
// the game's; render targets, depth buffer and all other state are restored afterwards.
static bool ReadDepth(IDirect3DDevice9* dev, IDirect3DSurface9* depthSurf, std::vector<float>& v, UINT& w, UINT& h, std::string& err)
{
	IDirect3DTexture9* depthTex = nullptr;
	if (FAILED(depthSurf->GetContainer(kIID_Texture9, (void**)&depthTex)) || !depthTex)
	{
		err = "not a texture";
		return false;
	}
	D3DSURFACE_DESC d = {};
	depthTex->GetLevelDesc(0, &d);
	if (!g_depthPs && FAILED(o_CreatePixelShader(dev, kDepthToColourPs, &g_depthPs)))
		g_depthPs = nullptr;
	IDirect3DTexture9* rt = nullptr;
	IDirect3DSurface9* rtSurf = nullptr;
	if (!g_depthPs)
		err = "could not create the copy shader";
	else if (FAILED(o_CreateTexture(dev, d.Width, d.Height, 1, D3DUSAGE_RENDERTARGET, D3DFMT_R32F, D3DPOOL_DEFAULT, &rt, NULL)) || !rt)
		err = "could not create an R32F render target";
	else if (FAILED(rt->GetSurfaceLevel(0, &rtSurf)))
		rtSurf = nullptr;

	bool ok = false;
	if (rtSurf)
	{
		IDirect3DStateBlock9* sb = nullptr;
		if (FAILED(dev->CreateStateBlock(D3DSBT_ALL, &sb)))
			sb = nullptr;
		IDirect3DSurface9* oldRt[4] = {};
		IDirect3DSurface9* oldDs = nullptr;
		for (DWORD i = 0; i < 4; i++)
			if (FAILED(dev->GetRenderTarget(i, &oldRt[i])))
				oldRt[i] = nullptr;
		if (FAILED(o_GetDepthStencilSurface(dev, &oldDs)))
			oldDs = nullptr;

		o_SetRenderTarget(dev, 0, rtSurf);
		for (DWORD i = 1; i < 4; i++)
			o_SetRenderTarget(dev, i, nullptr);
		o_SetDepthStencilSurface(dev, nullptr);
		D3DVIEWPORT9 vp = { 0, 0, d.Width, d.Height, 0.0f, 1.0f };
		o_SetViewport(dev, &vp);
		static const D3DRENDERSTATETYPE kOff[] = { D3DRS_ZENABLE, D3DRS_ZWRITEENABLE, D3DRS_STENCILENABLE, D3DRS_ALPHABLENDENABLE,
			D3DRS_ALPHATESTENABLE, D3DRS_SCISSORTESTENABLE, D3DRS_SRGBWRITEENABLE, D3DRS_FOGENABLE, D3DRS_CLIPPLANEENABLE,
			D3DRS_SEPARATEALPHABLENDENABLE, D3DRS_TWOSIDEDSTENCILMODE };
		for (D3DRENDERSTATETYPE rs : kOff)
			dev->SetRenderState(rs, 0);
		dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
		dev->SetRenderState(D3DRS_FILLMODE, D3DFILL_SOLID);
		dev->SetRenderState(D3DRS_COLORWRITEENABLE, 0xF);
		o_SetVertexShader(dev, nullptr);
		dev->SetFVF(D3DFVF_XYZRHW | D3DFVF_TEX1);
		o_SetPixelShader(dev, g_depthPs);
		o_SetTexture(dev, 0, depthTex);
		dev->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
		dev->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
		dev->SetSamplerState(0, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
		dev->SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
		dev->SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
		dev->SetSamplerState(0, D3DSAMP_SRGBTEXTURE, 0);
		struct V
		{
			float x, y, z, rhw, u, v;
		};
		float fw = (float)d.Width - 0.5f, fh = (float)d.Height - 0.5f; // D3D9 half-pixel offset
		V quad[4] = { { -0.5f, -0.5f, 0, 1, 0, 0 }, { fw, -0.5f, 0, 1, 1, 0 }, { -0.5f, fh, 0, 1, 0, 1 }, { fw, fh, 0, 1, 1, 1 } };
		bool began = SUCCEEDED(o_BeginScene(dev));
		HRESULT hr = o_DrawPrimitiveUP(dev, D3DPT_TRIANGLESTRIP, 2, quad, sizeof(V));
		if (began)
			o_EndScene(dev);
		o_SetTexture(dev, 0, nullptr);

		for (DWORD i = 0; i < 4; i++)
			if (i > 0 || oldRt[i])
				o_SetRenderTarget(dev, i, oldRt[i]);
		o_SetDepthStencilSurface(dev, oldDs);
		if (sb)
		{
			sb->Apply();
			sb->Release();
		}
		for (IDirect3DSurface9* s : oldRt)
			if (s)
				s->Release();
		if (oldDs)
			oldDs->Release();

		if (FAILED(hr))
			err = "draw failed";
		else
			ok = ReadFloats(dev, rt, v, w, h, err);
		rtSurf->Release();
	}
	if (rt)
		rt->Release();
	depthTex->Release();
	return ok;
}

// Compares a depth buffer with the game's own z/w target (T6) pixel by pixel. The depth buffer
// holds minZ + z/w * (maxZ - minZ) for the viewport depth range it was drawn with. With n = near
// plane, 1 - z/w is roughly n / distance, so ratio = (1 - zDepth) / (1 - zT6) ~ distT6 / distDepth:
//   ~1  both see the same surface               (grey: brighter = nearer)
//   < 1 the depth buffer sees something farther (red: geometry missing from the depth buffer)
//   > 1 the depth buffer sees something nearer  (blue: e.g. occluders the final image doesn't have)
//   depth buffer has geometry where T6 is sky   (yellow), both sky (black)
static std::string CompareDepth(const std::vector<float>& dv, const DepthUse& use, const std::vector<float>& tv, UINT w, UINT h,
	const char* pngPath)
{
	float range = use.maxZ - use.minZ;
	if (range <= 0)
		range = 1;
	unsigned step = (w + 1279) / 1280;
	unsigned ow = w / step, oh = h / step;
	std::vector<unsigned char> px((size_t)ow * oh * 3);
	size_t bothSky = 0, onlyDepth = 0, onlyT = 0, same = 0, farther = 0, nearer = 0;
	std::vector<float> ratios;
	ratios.reserve((size_t)ow * oh);
	for (unsigned y = 0; y < oh; y++)
		for (unsigned x = 0; x < ow; x++)
		{
			size_t i = (size_t)(y * step) * w + x * step;
			float t = tv[i];
			float d = (dv[i] - use.minZ) / range;
			bool tSky = t >= 1.0f, dSky = d >= 0.99999f;
			unsigned char* c = &px[((size_t)y * ow + x) * 3];
			unsigned char r = 0, g = 0, b = 0;
			if (tSky && dSky)
			{
				bothSky++;
			}
			else if (tSky)
			{
				onlyDepth++;
				r = 230, g = 200, b = 40;
			}
			else if (dSky)
			{
				onlyT++;
				r = 255, g = 0, b = 0;
			}
			else
			{
				float ratio = (1.0f - d) / (1.0f - t);
				ratios.push_back(ratio);
				if (ratio < 0.97f)
				{
					farther++;
					r = 230, g = 40, b = 40;
				}
				else if (ratio > 1.03f)
				{
					nearer++;
					r = 60, g = 90, b = 255;
				}
				else
				{
					same++;
					float n = sqrtf((1.0f - t) / 0.06f);
					r = g = b = (unsigned char)(50 + 190 * (n > 1 ? 1 : n));
				}
			}
			c[0] = r, c[1] = g, c[2] = b;
		}
	size_t geo = (size_t)ow * oh - bothSky;
	if (!geo)
		return "no geometry in either";
	float median = 0;
	if (!ratios.empty())
	{
		std::nth_element(ratios.begin(), ratios.begin() + ratios.size() / 2, ratios.end());
		median = ratios[ratios.size() / 2];
	}
	char buf[600];
	snprintf(buf, sizeof(buf),
		"of the %.1f%% of pixels with geometry: same surface %.1f%% | MISSING from the depth buffer %.1f%% (it sees farther %.1f%%, "
		"sky %.1f%%) | depth buffer nearer %.1f%% | depth buffer has geometry where T6 is sky %.1f%% | median distance ratio %.4f "
		"(depth range %g..%g)",
		100.0 * geo / ((size_t)ow * oh), 100.0 * same / geo, 100.0 * (farther + onlyT) / geo, 100.0 * farther / geo, 100.0 * onlyT / geo,
		100.0 * nearer / geo, 100.0 * onlyDepth / geo, median, use.minZ, use.maxZ);
	std::string result = buf;
	if (WritePng(pngPath, px, ow, oh, 3))
		result += std::string(" | image ") + FileName(pngPath);
	return result;
}

// Writes every vertex / pixel shader drawn this capture: bytecode (<base>_allshaders\vs_ / ps_<hash>.cso)
// and, in <base>_vs.txt / <base>_ps.txt, the value of each named constant at the shader's first draw
// followed by its disassembly.
static void ExportShaderSnaps(const char* base)
{
	char dir[MAX_PATH];
	snprintf(dir, sizeof(dir), "%s_allshaders", base);
	CreateDirectoryA(dir, nullptr);
	static const char* kClass[] = { "scalar", "vector", "matrix (row-major: one register per row)",
		"matrix (column-major: one register per column)", "object", "struct" };
	static const char* kSet[] = { "bool", "int4", "float4", "sampler" };
	int counts[2] = {};
	for (int vertex = 1; vertex >= 0; vertex--)
	{
		std::vector<const ShaderSnap*> list;
		for (const ShaderSnap& s : g_snaps)
			if (s.vertex == (vertex != 0))
				list.push_back(&s);
		std::sort(list.begin(), list.end(), [](const ShaderSnap* a, const ShaderSnap* b) { return a->draws > b->draws; });
		std::string text;
		for (const ShaderSnap* s : list)
		{
			std::vector<DWORD> code = ShaderCode(s->shader, vertex != 0);
			if (code.empty())
				continue;
			uint32_t h = HashShader(code.data());
			char path[MAX_PATH];
			snprintf(path, sizeof(path), "%s\\%s_%08X.cso", dir, vertex ? "vs" : "ps", h);
			if (FILE* f = fopen(path, "wb"))
			{
				fwrite(code.data(), 4, code.size(), f);
				fclose(f);
			}
			char line[400];
			snprintf(line, sizeof(line), "==== %s %08X | %d draws | first drawn after event %d [%s] ====\n", vertex ? "VS" : "PS", h,
				s->draws, s->event, s->bindings.c_str());
			text += line;
			text += "Constants at the first draw:\n";
			int regs = vertex ? kVsConsts : kPsConsts;
			core::ConstantTable table;
			core::ReadConstantTable(code.data(), table, code.size());
			for (const core::ShaderConstant& ce : table.constants)
			{
				snprintf(line, sizeof(line), "  %s %s  %s%d..%d  %s%s\n", ce.set < 4 ? kSet[ce.set] : "?", ce.name.c_str(),
					ce.set == 3 ? "s" : ce.set == 2 ? "c" : ce.set == 1 ? "i" : "b", ce.reg, ce.reg + ce.count - 1,
					ce.cls < 6 ? kClass[ce.cls] : "?", ce.rows > 1 || ce.cols > 1 ? (" " + std::to_string(ce.rows) + "x" + std::to_string(ce.cols)).c_str() : "");
				text += line;
				if (ce.set != 2)
					continue;
				for (int r = ce.reg; r < ce.reg + ce.count && r < regs; r++)
				{
					const float* c = &s->consts[(size_t)r * 4];
					snprintf(line, sizeof(line), "      c%-3d = (%.7g, %.7g, %.7g, %.7g)\n", r, c[0], c[1], c[2], c[3]);
					text += line;
				}
			}
			text += DisassembleShader(code.data(), (UINT)code.size() * 4);
			text += "\n\n";
			counts[vertex]++;
		}
		char path[MAX_PATH];
		snprintf(path, sizeof(path), "%s_%s.txt", base, vertex ? "vs" : "ps");
		if (FILE* f = fopen(path, "w"))
		{
			fwrite(text.data(), 1, text.size(), f);
			fclose(f);
		}
	}
	Out("");
	Out("Shaders drawn: %d vertex, %d pixel (named constants at first draw + disassembly in %s_vs.txt / %s_ps.txt, bytecode in "
		"%s_allshaders)",
		counts[1], counts[0], FileName(base), FileName(base), FileName(base));
}

static void EndCapture(IDirect3DDevice9* dev)
{
	SYSTEMTIME t;
	GetLocalTime(&t);
	char base[MAX_PATH];
	snprintf(base, sizeof(base), "%sAC2ShadowOverhaul_FrameDump_%04d%02d%02d_%02d%02d%02d", ModuleDir(), t.wYear, t.wMonth, t.wDay,
		t.wHour, t.wMinute, t.wSecond);

	{
		Lock l;
		if (!g_capturing)
			return;
		FlushSegment();
		g_capturing = false;
	}
	// The slow part (readbacks, disassembly, files) runs without g_lock, which the loading threads'
	// shader and texture hooks take. The capture's lists and output are this thread's alone now: the
	// hooks check g_capturing again under the lock before adding to them, and the next capture starts
	// from Present on this thread. g_res stays shared (the Create hooks register into it), so it is
	// only looked at under the lock. The readbacks' device calls pass straight through, unseen by the
	// effects (TAA, motion blur) and the tracked state.
	FxPassthroughScope passthrough;
	auto resName = [](void* p, std::string* name, bool* intz) {
		Lock l;
		auto it = g_res.find(p);
		if (it == g_res.end())
			return false;
		*name = it->second.name;
		if (intz)
			*intz = it->second.intz;
		return true;
	};
	std::string text;
	{
		Out("");
		Out("Screen-sized float render targets sampled this frame (read back at Present):");
		int n = 0;
		struct FloatImage
		{
			std::string name;
			std::vector<float> v;
			UINT w, h;
		};
		std::vector<FloatImage> screenFloats; // R32F ones, compared with the depth buffers below
		for (void* tex : g_capTex)
		{
			std::string resN;
			if (!resName(tex, &resN, nullptr))
				continue;
			D3DSURFACE_DESC d = {};
			auto t9 = (IDirect3DTexture9*)tex;
			if (FAILED(t9->GetLevelDesc(0, &d)) || d.Width != g_bbW || d.Height != g_bbH)
				continue;
			if (d.Format != D3DFMT_R32F && d.Format != D3DFMT_R16F)
				continue;
			char png[MAX_PATH];
			snprintf(png, sizeof(png), "%s_%s.png", base, resN.c_str());
			FloatImage img = { resN, {}, 0, 0 };
			std::string err;
			if (!ReadFloats(dev, t9, img.v, img.w, img.h, err))
				Out("  %s: %s", img.name.c_str(), err.c_str());
			else
			{
				Out("  %s: %s", img.name.c_str(), AnalyseFloats(img.v, img.w, img.h, FormatName(d.Format).c_str(), png).c_str());
				if (d.Format == D3DFMT_R32F)
				{
					// Raw copy ("AC2F", width, height, then floats row by row) for replaying the frame offline
					// (tests/ao_warp_test.cpp replay <file>).
					char raw[MAX_PATH];
					snprintf(raw, sizeof(raw), "%s_%s.f32", base, img.name.c_str());
					if (FILE* f = fopen(raw, "wb"))
					{
						const uint32_t hdr[3] = { 0x46324341u, img.w, img.h };
						fwrite(hdr, 4, 3, f);
						fwrite(img.v.data(), 4, img.v.size(), f);
						fclose(f);
						Out("    raw floats: %s", FileName(raw));
					}
					screenFloats.push_back(std::move(img));
				}
			}
			n++;
		}
		if (!n)
			Out("  (none)");
		Out("");
		Out("Ambient occlusion / contact shadow inputs (pixel shader constants c0-c7 of the last pass):");
		Out("  %s", AO_FrameInfo().c_str());

		Out("");
		Out("Depth buffers used this frame (draws / depth-writing / colour-off, viewport depth range of the depth writes):");
		for (void* s : g_capDepth)
		{
			std::string name;
			bool intz = false;
			const bool known = resName(s, &name, &intz);
			if (!known)
			{
				Lock l;
				name = SurfName((IDirect3DSurface9*)s, false);
			}
			const DepthUse& u = g_depthUse[s];
			Out("  %s: %d draws, %d depth-writing, %d colour-off, first after event %d, depth range %g..%g%s", name.c_str(), u.draws,
				u.zWrite, u.colourOff, u.firstEvent, u.minZ, u.maxZ, u.mixedRange ? " (MIXED ranges)" : "");
			if (!g_readableDepth)
				continue;
			if (!known || !intz)
			{
				Out("    not readable (not created as INTZ)");
				continue;
			}
			std::vector<float> v;
			UINT w = 0, h = 0;
			std::string err;
			if (!ReadDepth(dev, (IDirect3DSurface9*)s, v, w, h, err))
			{
				Out("    readback failed: %s", err.c_str());
				continue;
			}
			char png[MAX_PATH];
			snprintf(png, sizeof(png), "%s_%s.png", base, name.c_str());
			Out("    %s", AnalyseFloats(v, w, h, "INTZ", png).c_str());
			for (const FloatImage& img : screenFloats)
			{
				if (img.w != w || img.h != h)
					continue;
				snprintf(png, sizeof(png), "%s_%s_vs_%s.png", base, name.c_str(), img.name.c_str());
				Out("    vs %s: %s", img.name.c_str(), CompareDepth(v, u, img.v, w, h, png).c_str());
			}
		}
		if (g_capDepth.empty())
			Out("  (none)");
		ExportShadowShaders(base);
		ExportShaderSnaps(base);
		text.swap(g_out);
	}
	ReleaseCaptureRefs();
	char path[MAX_PATH];
	snprintf(path, sizeof(path), "%s.txt", base);
	FILE* f = fopen(path, "w");
	if (f)
	{
		fwrite(text.data(), 1, text.size(), f);
		fclose(f);
		LogInfo("Frame dump written to %s (%d lines).", path, g_lines);
		MessageBeep(MB_OK);
	}
	else
	{
		LogWarn("Could not write frame dump to %s.", path);
	}
}

// Drops the references OnDraw took for EndCapture. The lists are emptied under the lock and the
// objects released after it (a pixel shader's Release goes through h_PsRelease).
static void ReleaseCaptureRefs()
{
	std::vector<IUnknown*> refs;
	{
		Lock l;
		for (void* p : g_capTex)
			refs.push_back((IUnknown*)p);
		for (void* p : g_capDepth)
			refs.push_back((IUnknown*)p);
		for (const ShaderSnap& s : g_snaps)
			refs.push_back((IUnknown*)s.shader);
		for (const ShadowPs& sp : g_shadowPs)
			refs.push_back((IUnknown*)sp.ps);
		g_capTex.clear();
		g_capDepth.clear();
		g_snaps.clear();
		g_snapIndex[0].clear();
		g_snapIndex[1].clear();
		g_shadowPs.clear();
	}
	for (IUnknown* u : refs)
		u->Release();
}

// Ends a capture without writing it: before a Reset (render targets in the default pool must all be
// released for it to succeed) and when the game makes a new device.
static void AbortCapture(const char* why)
{
	{
		Lock l;
		if (!g_capturing)
			return;
		g_capturing = false;
		g_out.clear();
	}
	ReleaseCaptureRefs();
	LogWarn("Frame dump abandoned (%s).", why);
}

// ---- Device hooks ------------------------------------------------------------------------------

static std::string DescribePresent(const D3DPRESENT_PARAMETERS* pp)
{
	char buf[512];
	snprintf(buf, sizeof(buf),
		"back buffer %ux%u %s x%u, MSAA type %d quality %lu, windowed %d, auto depth %d (%s), swap effect %d, flags 0x%lX, interval 0x%X",
		pp->BackBufferWidth, pp->BackBufferHeight, FormatName(pp->BackBufferFormat).c_str(), pp->BackBufferCount,
		(int)pp->MultiSampleType, pp->MultiSampleQuality, pp->Windowed, pp->EnableAutoDepthStencil,
		FormatName(pp->AutoDepthStencilFormat).c_str(), (int)pp->SwapEffect, pp->Flags, pp->PresentationInterval);
	return buf;
}

static void AfterDeviceReady(IDirect3DDevice9* dev)
{
	Lock l;
	IDirect3DSurface9 *bb, *ds;
	RegisterSwapChain(dev, &bb, &ds);
	ResetTrackedState(bb, ds);
	core::Scene_OnDeviceReady(bb);
	core::ReverseZ_OnDeviceReady(bb, ds);
}

// Ambient occlusion runs inside the hooks below (right after the opaque pass); dumps note where.
static void NoteAO(bool applied)
{
	if (applied && g_capturing)
	{
		Lock l;
		Event("Ambient occlusion applied (GTAO, blur, composite into the scene colour)", "AC2ShadowOverhaul");
	}
}

static void BeforeDraw(IDirect3DDevice9* dev)
{
	core::Scene_BeforeDraw(dev, (IDirect3DVertexShader9*)g_vs, (IDirect3DPixelShader9*)g_ps);
	NoteAO(AO_BeforeDraw(dev));
	Fx_BeforeDraw(dev);
	if (AO_InPass() && g_ps)
	{
		// Only a warning in the log: nothing to do without a log, and the lookup is skipped while the
		// same shader keeps drawing.
		static int logged = 0;
		if (logged >= 10 || !LogEnabled() || g_ps == g_aoCheckedPs)
			return;
		Lock l;
		g_aoCheckedPs = g_ps;
		auto it = g_aoOutput.find(g_ps);
		if (it == g_aoOutput.end() || !it->second)
		{
			g_aoOutput[g_ps] = true; // log each shader once
			auto h = g_psHash.find(g_ps);
			logged++;
			LogWarn("Ambient occlusion: shader %08X is drawn in the opaque pass without the AO output (AO may be wrong on it).",
				h != g_psHash.end() ? h->second : 0u);
		}
	}
}

static volatile LONG g_presentSeen = 0;      // a Present reached h_Present
static volatile bool g_gamePresented = false; // the game's current device has presented (IsGameDevice)
static volatile DWORD g_watchFastSince = 0;  // the device was created or reset: the watchdog checks often

static HRESULT __stdcall h_Reset(IDirect3DDevice9* dev, D3DPRESENT_PARAMETERS* pp)
{
	HOOK_ENTRY(Reset, pp);
	g_watchFastSince = GetTickCount(); // overlays may hook again around a Reset
	LogInfo("Device Reset: %s", DescribePresent(pp).c_str());
	AbortCapture("device reset");
	core::Scene_OnLostDevice();
	core::Geo_OnLostDevice();
	AO_OnLostDevice();
	core::ReverseZ_OnLostDevice();
	Fx_OnLostDevice();
	HRESULT hr;
	{
		FxPassthroughScope others; // as in h_Present
		hr = o_Reset(dev, pp);
	}
	if (SUCCEEDED(hr))
	{
		AfterDeviceReady(dev);
		Fx_OnResetDevice(dev, pp);
	}
	else
		LogWarn("Device Reset failed: 0x%08lX", hr);
	return hr;
}

static HRESULT __stdcall h_Present(IDirect3DDevice9* dev, const RECT* a, const RECT* b, HWND w, const RGNDATA* r)
{
	HOOK_ENTRY(Present, a, b, w, r);
	FX_PASSTHROUGH(Present, a, b, w, r);
	g_gamePresented = true;
	if (!InterlockedExchange(&g_presentSeen, 1))
	{
		LogInfo("First Present seen%s.", g_dumpEnabled ? "; frame dump available from the menu" : "");
	}
	NoteAO(AO_BeforePresent(dev));
	Fx_BeforePresent(dev);
	core::ReverseZ_BeforePresent(dev);
	core::Scene_EndFrame(); // after every effect used this frame's camera
	if (g_capturing)
	{
		bool done;
		{
			Lock l;
			Event("Present", CALLER);
			done = --g_framesLeft <= 0;
		}
		if (done)
			EndCapture(dev);
	}

	if (!g_capturing)
	{
		FxPassthroughScope scope;
		core::Menu_MainOnPresent(dev); // before the feature menus: it opens and closes them
		if (Tuning_Enabled())
			Tuning_OnPresent(dev);
		Fx_DrawOverlays(dev);
	}
	HRESULT hr;
	{
		// Another overlay hooked below us draws in here, through the device's vtable, and puts the state
		// back with a state block, which we don't see: none of its calls are the game's.
		FxPassthroughScope others;
		hr = o_Present(dev, a, b, w, r);
	}

	static bool keyWas = false;
	bool key = g_dumpKey > 0 && g_dumpKey < 256 && (GetAsyncKeyState(g_dumpKey) & 0x8000) != 0;
	if (key && !keyWas && GameHasFocus())
		g_dumpRequested = true;
	keyWas = key;
	if (g_dumpRequested && !g_capturing)
	{
		g_dumpRequested = false;
		BeginCapture();
	}
	return hr;
}

static HRESULT __stdcall h_CreateTexture(IDirect3DDevice9* dev, UINT w, UINT h, UINT levels, DWORD usage, D3DFORMAT fmt, D3DPOOL pool,
	IDirect3DTexture9** out, HANDLE* shared)
{
	HOOK_ENTRY(CreateTexture, w, h, levels, usage, fmt, pool, out, shared);
	FX_PASSTHROUGH(CreateTexture, w, h, levels, usage, fmt, pool, out, shared);
	HRESULT hr = o_CreateTexture(dev, w, h, levels, usage, fmt, pool, out, shared);
	if (SUCCEEDED(hr) && out && *out && (usage & (D3DUSAGE_RENDERTARGET | D3DUSAGE_DEPTHSTENCIL)))
	{
		Lock l;
		D3DSURFACE_DESC d = {};
		(*out)->GetLevelDesc(0, &d);
		Register(*out, 'T', w, h, fmt, d.Format, usage, D3DMULTISAMPLE_NONE, true, CALLER);
	}
	return hr;
}

static HRESULT __stdcall h_CreateRenderTarget(IDirect3DDevice9* dev, UINT w, UINT h, D3DFORMAT fmt, D3DMULTISAMPLE_TYPE ms, DWORD q,
	BOOL lockable, IDirect3DSurface9** out, HANDLE* shared)
{
	HOOK_ENTRY(CreateRenderTarget, w, h, fmt, ms, q, lockable, out, shared);
	FX_PASSTHROUGH(CreateRenderTarget, w, h, fmt, ms, q, lockable, out, shared);
	HRESULT hr = o_CreateRenderTarget(dev, w, h, fmt, ms, q, lockable, out, shared);
	if (SUCCEEDED(hr) && out && *out)
	{
		Lock l;
		D3DSURFACE_DESC d = {};
		(*out)->GetDesc(&d);
		Register(*out, 'R', w, h, fmt, d.Format, D3DUSAGE_RENDERTARGET, ms, false, CALLER);
	}
	return hr;
}

// [Debug] FrameDumpDepth: hand the game level 0 of an INTZ depth texture instead of a plain depth
// surface. The surface keeps the texture alive (its reference count is the texture's), so the
// texture goes away when the game releases the surface. Not for MSAA (INTZ can't be multisampled)
// or the shadow atlas depth buffer.
static bool CreateReadableDepth(IDirect3DDevice9* dev, UINT w, UINT h, D3DFORMAT fmt, D3DMULTISAMPLE_TYPE ms, IDirect3DSurface9** out,
	HANDLE* shared)
{
	if (!g_readableDepth || !g_intzSupported || ms != D3DMULTISAMPLE_NONE || shared || !out)
		return false;
	if (fmt != D3DFMT_D24S8 && fmt != D3DFMT_D24X8)
		return false;
	if (h >= 256 && w == 4 * h)
		return false;
	IDirect3DTexture9* tex = nullptr;
	if (FAILED(o_CreateTexture(dev, w, h, 1, D3DUSAGE_DEPTHSTENCIL, kFmtINTZ, D3DPOOL_DEFAULT, &tex, nullptr)) || !tex)
	{
		LogWarn("Readable depth: could not create a %ux%u INTZ texture; using a normal depth buffer.", w, h);
		return false;
	}
	IDirect3DSurface9* s = nullptr;
	HRESULT hr = tex->GetSurfaceLevel(0, &s);
	tex->Release();
	if (FAILED(hr) || !s)
		return false;
	*out = s;
	return true;
}

static HRESULT __stdcall h_CreateDepthStencilSurface(IDirect3DDevice9* dev, UINT w, UINT h, D3DFORMAT fmt, D3DMULTISAMPLE_TYPE ms,
	DWORD q, BOOL discard, IDirect3DSurface9** out, HANDLE* shared)
{
	HOOK_ENTRY(CreateDepthStencilSurface, w, h, fmt, ms, q, discard, out, shared);
	FX_PASSTHROUGH(CreateDepthStencilSurface, w, h, fmt, ms, q, discard, out, shared);
	if (CreateReadableDepth(dev, w, h, fmt, ms, out, shared))
	{
		Lock l;
		Register(*out, 'D', w, h, fmt, kFmtINTZ, D3DUSAGE_DEPTHSTENCIL, ms, false, CALLER);
		g_res[*out].intz = true;
		return D3D_OK;
	}
	HRESULT hr = o_CreateDepthStencilSurface(dev, w, h, fmt, ms, q, discard, out, shared);
	if (SUCCEEDED(hr) && out && *out)
	{
		Lock l;
		D3DSURFACE_DESC d = {};
		(*out)->GetDesc(&d);
		Register(*out, 'D', w, h, fmt, d.Format, D3DUSAGE_DEPTHSTENCIL, ms, false, CALLER);
	}
	return hr;
}

static HRESULT __stdcall h_StretchRect(IDirect3DDevice9* dev, IDirect3DSurface9* src, const RECT* sr, IDirect3DSurface9* dst,
	const RECT* dr, D3DTEXTUREFILTERTYPE filter)
{
	HOOK_ENTRY(StretchRect, src, sr, dst, dr, filter);
	FX_PASSTHROUGH(StretchRect, src, sr, dst, dr, filter);
	if (g_capturing)
	{
		Lock l;
		Event("StretchRect " + SurfName(src, true) + " -> " + SurfName(dst, true), CALLER);
	}
	NoteAO(AO_BeforeOther(dev));
	Fx_BeforeCopyFrom(dev, src, true);
	return o_StretchRect(dev, src, sr, dst, dr, filter);
}

static HRESULT __stdcall h_ColorFill(IDirect3DDevice9* dev, IDirect3DSurface9* s, const RECT* r, D3DCOLOR c)
{
	HOOK_ENTRY(ColorFill, s, r, c);
	FX_PASSTHROUGH(ColorFill, s, r, c);
	if (g_capturing)
	{
		Lock l;
		char buf[32];
		snprintf(buf, sizeof(buf), " colour %08lX", c);
		Event("ColorFill " + SurfName(s, true) + buf, CALLER);
	}
	NoteAO(AO_BeforeOther(dev));
	Fx_BeforeOther(dev);
	return o_ColorFill(dev, s, r, c);
}

static HRESULT __stdcall h_SetRenderTarget(IDirect3DDevice9* dev, DWORD index, IDirect3DSurface9* s)
{
	HOOK_ENTRY(SetRenderTarget, index, s);
	FX_PASSTHROUGH(SetRenderTarget, index, s);
	NoteAO(AO_BeforeSetRenderTarget(dev, index, s));
	Fx_BeforeSetRenderTarget(dev, index, s);
	HRESULT hr = o_SetRenderTarget(dev, index, s);
	if (SUCCEEDED(hr))
	{
		core::Scene_AfterSetRenderTarget(index, s);
		core::ReverseZ_AfterSetRenderTarget(index);
	}
	if (SUCCEEDED(hr) && index < 4)
	{
		bool changed = g_rt[index] != s;
		if (g_capturing && changed)
		{
			Lock l;
			Event("SetRenderTarget(" + std::to_string(index) + ", " + SurfName(s, true) + ")", CALLER);
		}
		g_rt[index] = s;
		if (index == 0 && s)
		{
			// D3D9 resets the viewport to the full target when RT0 changes.
			D3DSURFACE_DESC d;
			if (SUCCEEDED(s->GetDesc(&d)))
			{
				g_vp.X = g_vp.Y = 0;
				g_vp.Width = d.Width;
				g_vp.Height = d.Height;
				g_vp.MinZ = 0.0f;
				g_vp.MaxZ = 1.0f;
			}
		}
		AO_AfterSetRenderTarget(dev, index, s, g_rt[0]);
	}
	if (SUCCEEDED(hr))
		Fx_AfterSetRenderTarget(dev, index, s, index < 4 ? g_rt[0] : nullptr);
	return hr;
}

static HRESULT __stdcall h_SetDepthStencilSurface(IDirect3DDevice9* dev, IDirect3DSurface9* s)
{
	HOOK_ENTRY(SetDepthStencilSurface, s);
	FX_PASSTHROUGH(SetDepthStencilSurface, s);
	HRESULT hr = o_SetDepthStencilSurface(dev, core::ReverseZ_DepthFor(s));
	if (SUCCEEDED(hr))
	{
		if (g_capturing && g_ds != s)
		{
			Lock l;
			Event("SetDepthStencilSurface(" + SurfName(s, true) + ")", CALLER);
		}
		g_ds = s;
	}
	return hr;
}

// The game notes the bound depth buffer for each batch it prepares and binds that again to draw it.
static HRESULT __stdcall h_GetDepthStencilSurface(IDirect3DDevice9* dev, IDirect3DSurface9** out)
{
	HOOK_ENTRY(GetDepthStencilSurface, out);
	FX_PASSTHROUGH(GetDepthStencilSurface, out);
	HRESULT hr = o_GetDepthStencilSurface(dev, out);
	if (SUCCEEDED(hr) && out)
		core::ReverseZ_HideOurs(out);
	return hr;
}

static HRESULT __stdcall h_BeginScene(IDirect3DDevice9* dev)
{
	HOOK_ENTRY(BeginScene);
	FX_PASSTHROUGH(BeginScene);
	if (g_capturing)
	{
		Lock l;
		Event("BeginScene", CALLER);
	}
	return o_BeginScene(dev);
}

static HRESULT __stdcall h_EndScene(IDirect3DDevice9* dev)
{
	HOOK_ENTRY(EndScene);
	FX_PASSTHROUGH(EndScene);
	if (g_capturing)
	{
		Lock l;
		Event("EndScene", CALLER);
	}
	NoteAO(AO_BeforeOther(dev));
	Fx_BeforeOther(dev);
	FxPassthroughScope others; // as in h_Present
	return o_EndScene(dev);
}

static HRESULT __stdcall h_Clear(IDirect3DDevice9* dev, DWORD count, const D3DRECT* rects, DWORD flags, D3DCOLOR c, float z, DWORD stencil)
{
	HOOK_ENTRY(Clear, count, rects, flags, c, z, stencil);
	FX_PASSTHROUGH(Clear, count, rects, flags, c, z, stencil);
	if (g_capturing)
	{
		Lock l;
		char buf[160];
		snprintf(buf, sizeof(buf), "Clear%s%s%s colour %08lX z %g stencil %lu rects %lu | ", (flags & D3DCLEAR_TARGET) ? " COLOUR" : "",
			(flags & D3DCLEAR_ZBUFFER) ? " DEPTH" : "", (flags & D3DCLEAR_STENCIL) ? " STENCIL" : "", c, z, stencil, count);
		Event(buf + Bindings(), CALLER);
	}
	NoteAO(AO_BeforeOther(dev));
	Fx_BeforeOther(dev);
	return o_Clear(dev, count, rects, flags, c, core::ReverseZ_ClearDepth(flags, z), stencil);
}

static HRESULT __stdcall h_SetViewport(IDirect3DDevice9* dev, const D3DVIEWPORT9* vp)
{
	HOOK_ENTRY(SetViewport, vp);
	FX_PASSTHROUGH(SetViewport, vp);
	HRESULT hr = o_SetViewport(dev, vp);
	if (SUCCEEDED(hr) && vp)
	{
		if (g_capturing && memcmp(vp, &g_vp, sizeof(*vp)) != 0)
		{
			Lock l;
			char buf[128];
			snprintf(buf, sizeof(buf), "SetViewport %lu,%lu %lux%lu z %g..%g", vp->X, vp->Y, vp->Width, vp->Height, vp->MinZ, vp->MaxZ);
			Event(buf, CALLER);
		}
		g_vp = *vp;
		core::Scene_AfterSetViewport(vp);
	}
	return hr;
}

static HRESULT __stdcall h_SetTexture(IDirect3DDevice9* dev, DWORD stage, IDirect3DBaseTexture9* tex)
{
	HOOK_ENTRY(SetTexture, stage, tex);
	FX_PASSTHROUGH(SetTexture, stage, tex);
	int slot = -1;
	if (stage < 16)
		slot = (int)stage;
	else if (stage >= D3DVERTEXTEXTURESAMPLER0 && stage <= D3DVERTEXTEXTURESAMPLER3)
		slot = 16 + (int)(stage - D3DVERTEXTEXTURESAMPLER0);
	if (slot >= 0)
		g_tex[slot] = tex;
	Fx_BeforeSetTexture(stage, tex);
	HRESULT hr = o_SetTexture(dev, stage, tex);
	if (SUCCEEDED(hr))
		Fx_AfterSetTexture(stage, tex);
	return hr;
}

static HRESULT __stdcall h_SetSamplerState(IDirect3DDevice9* dev, DWORD sampler, D3DSAMPLERSTATETYPE type, DWORD value)
{
	HOOK_ENTRY(SetSamplerState, sampler, type, value);
	FX_PASSTHROUGH(SetSamplerState, sampler, type, value);
	return o_SetSamplerState(dev, sampler, type, Fx_SamplerState(sampler, type, value));
}

static HRESULT __stdcall h_SetVertexShaderConstantF(IDirect3DDevice9* dev, UINT start, const float* v, UINT count)
{
	HOOK_ENTRY(SetVertexShaderConstantF, start, v, count);
	HRESULT hr = o_SetVertexShaderConstantF(dev, start, v, count);
	if (!Fx_Passthrough())
	{
		Fx_AfterVertexConstants(dev, start, count);
		core::ReverseZ_AfterVertexConstants(start, count);
	}
	return hr;
}

static HRESULT __stdcall h_GetRenderTargetData(IDirect3DDevice9* dev, IDirect3DSurface9* src, IDirect3DSurface9* dst)
{
	HOOK_ENTRY(GetRenderTargetData, src, dst);
	FX_PASSTHROUGH(GetRenderTargetData, src, dst);
	Fx_BeforeCopyFrom(dev, src, false);
	return o_GetRenderTargetData(dev, src, dst);
}

static HRESULT __stdcall h_DrawPrimitive(IDirect3DDevice9* dev, D3DPRIMITIVETYPE t, UINT start, UINT count)
{
	HOOK_ENTRY(DrawPrimitive, t, start, count);
	FX_PASSTHROUGH(DrawPrimitive, t, start, count);
	BeforeDraw(dev);
	OnDraw(dev, count);
	core::ReverseZ_BeforeDraw(dev);
	while (Fx_BeforePrePass(dev))
	{
		o_DrawPrimitive(dev, t, start, count);
		Fx_AfterPrePass(dev);
	}
	HRESULT hr = o_DrawPrimitive(dev, t, start, count);
	core::ReverseZ_AfterDraw(dev);
	Fx_AfterDraw(dev);
	return hr;
}

static HRESULT __stdcall h_DrawIndexedPrimitive(IDirect3DDevice9* dev, D3DPRIMITIVETYPE t, INT base, UINT minIdx, UINT numV, UINT start, UINT count)
{
	HOOK_ENTRY(DrawIndexedPrimitive, t, base, minIdx, numV, start, count);
	FX_PASSTHROUGH(DrawIndexedPrimitive, t, base, minIdx, numV, start, count);
	BeforeDraw(dev);
	OnDraw(dev, count);
	core::ReverseZ_BeforeDraw(dev);
	while (Fx_BeforePrePass(dev))
	{
		o_DrawIndexedPrimitive(dev, t, base, minIdx, numV, start, count);
		Fx_AfterPrePass(dev);
	}
	HRESULT hr = o_DrawIndexedPrimitive(dev, t, base, minIdx, numV, start, count);
	core::ReverseZ_AfterDraw(dev);
	Fx_AfterDraw(dev);
	return hr;
}

static HRESULT __stdcall h_DrawPrimitiveUP(IDirect3DDevice9* dev, D3DPRIMITIVETYPE t, UINT count, const void* data, UINT stride)
{
	HOOK_ENTRY(DrawPrimitiveUP, t, count, data, stride);
	FX_PASSTHROUGH(DrawPrimitiveUP, t, count, data, stride);
	BeforeDraw(dev);
	OnDraw(dev, count);
	core::ReverseZ_BeforeDraw(dev);
	while (Fx_BeforePrePass(dev))
	{
		o_DrawPrimitiveUP(dev, t, count, data, stride);
		Fx_AfterPrePass(dev);
	}
	HRESULT hr = o_DrawPrimitiveUP(dev, t, count, data, stride);
	core::ReverseZ_AfterDraw(dev);
	Fx_AfterDraw(dev);
	return hr;
}

static HRESULT __stdcall h_DrawIndexedPrimitiveUP(IDirect3DDevice9* dev, D3DPRIMITIVETYPE t, UINT minIdx, UINT numV, UINT count,
	const void* idx, D3DFORMAT idxFmt, const void* data, UINT stride)
{
	HOOK_ENTRY(DrawIndexedPrimitiveUP, t, minIdx, numV, count, idx, idxFmt, data, stride);
	FX_PASSTHROUGH(DrawIndexedPrimitiveUP, t, minIdx, numV, count, idx, idxFmt, data, stride);
	BeforeDraw(dev);
	OnDraw(dev, count);
	core::ReverseZ_BeforeDraw(dev);
	while (Fx_BeforePrePass(dev))
	{
		o_DrawIndexedPrimitiveUP(dev, t, minIdx, numV, count, idx, idxFmt, data, stride);
		Fx_AfterPrePass(dev);
	}
	HRESULT hr = o_DrawIndexedPrimitiveUP(dev, t, minIdx, numV, count, idx, idxFmt, data, stride);
	core::ReverseZ_AfterDraw(dev);
	Fx_AfterDraw(dev);
	return hr;
}

// Creates a pixel shader with what the effects need added to it when it is part of the main opaque
// pass (it writes the z/w target as oC1): the AO / contact shadow outputs and the SSGI bounce light,
// both from one rewrite (litshader.h); otherwise as given. kind: 0 no AO output, 1 AO output = 0,
// 2 AO output = indirect light. If the driver rejects the shader with both parts, AO's alone is
// tried, then SSGI's with the AO outputs as zero (never SSGI's without them while AO is on); if
// every one with the AO outputs was rejected, the outputs as zero alone (kind 1) before the game's
// code. The game's own shader writes nothing to oC2 / oC3 while AO's targets are bound
// there, so they would keep the light of a surface hidden behind it, and the AO composite would
// take that away from this one.
static LONG g_aoMatched = 0, g_aoZero = 0, g_aoFailed = 0;
static HRESULT CreatePs(IDirect3DDevice9* dev, const DWORD* code, IDirect3DPixelShader9** out, int* kind, std::string* why)
{
	if (kind)
		*kind = 0;
	LitParts want;
	want.ao = AO_Outputs();
	want.gi = Fx_GiShaders();
	if (!want.ao && !want.gi)
		return o_CreatePixelShader(dev, code, out);
	const uint32_t hash = HashShader(code);
	LitParts tries[3] = { want, want, want };
	tries[1].gi = false; // AO only
	if (want.ao)
		tries[2].aoZero = true; // SSGI, AO's outputs as zero
	else
		tries[2].ao = false;    // SSGI only
	std::string giWhy;
	// A rewrite with the AO outputs was rejected; one with nothing but the zero outputs was (an
	// unmatched AO-only rewrite is exactly that, so it isn't tried twice).
	bool aoRejected = false, zeroRejected = false;
	for (int t = 0; t < 3; t++)
	{
		std::vector<DWORD> lit;
		LitRewriteResult r;
		if (!Lit_RewritePS(code, tries[t], lit, r))
		{
			if (t == 0)
				giWhy = r.giWhy;
			break;
		}
		if (t == 0)
			giWhy = r.giWhy;
		HRESULT hr = o_CreatePixelShader(dev, lit.data(), out);
		if (SUCCEEDED(hr))
		{
			if (kind)
				*kind = r.ao ? (r.aoMatched ? 2 : 1) : 0;
			if (why)
				*why = r.aoWhy;
			if (want.gi)
				Fx_NoteGiRewrite(hash, r.gi, giWhy);
			return hr;
		}
		if (r.ao)
		{
			aoRejected = true;
			zeroRejected |= !r.aoMatched && !r.gi;
		}
		if (r.gi)
		{
			static LONG failed = 0;
			if (InterlockedIncrement(&failed) <= 10)
				LogWarn("SSGI: the driver rejected rewritten shader %08X (0x%08lX).", hash, hr);
		}
		else if (InterlockedIncrement(&g_aoFailed) <= 10)
			LogWarn("Ambient occlusion: the driver rejected the AO output for shader %08X (0x%08lX); using it without.", hash, hr);
		if (t == 0 && r.gi)
			giWhy = "the driver rejected it";
		if (t == 0 && !(r.ao && r.gi))
			break; // only one part applied: nothing smaller to try
	}
	if (want.gi)
		Fx_NoteGiRewrite(hash, false, giWhy);
	// Last: the AO targets written as zero (nothing taken away there), the smallest change there is.
	if (want.ao && aoRejected && !zeroRejected)
	{
		LitParts zero;
		zero.zeroOnly = true;
		std::vector<DWORD> lit;
		LitRewriteResult r;
		if (Lit_RewritePS(code, zero, lit, r))
		{
			HRESULT hr = o_CreatePixelShader(dev, lit.data(), out);
			if (SUCCEEDED(hr))
			{
				if (kind)
					*kind = 1;
				if (why)
					*why = "the driver rejected the full rewrite";
				return hr;
			}
			if (InterlockedIncrement(&g_aoFailed) <= 10)
				LogWarn("Ambient occlusion: the driver rejected even the zero AO outputs for shader %08X (0x%08lX); using the game's.", hash, hr);
		}
	}
	return o_CreatePixelShader(dev, code, out);
}

// The contact hardening variant of a shader the plain soft shadow rewrite took, or null (it then
// keeps the plain filter, which the menu falls back to).
static LONG g_pcssSkipped = 0;
static IDirect3DPixelShader9* CreatePcss(IDirect3DDevice9* dev, const DWORD* code, const SoftShadowsPcss& p, int* kind, std::string* why)
{
	std::vector<DWORD> v;
	std::string reason;
	if (!SoftShadows_RewritePcss(code, p, v, reason))
	{
		if (InterlockedIncrement(&g_pcssSkipped) <= 10)
			LogInfo("Contact hardening: shader %08X keeps the plain soft shadow filter (%s).", HashShader(code), reason.c_str());
		return nullptr;
	}
	IDirect3DPixelShader9* ps = nullptr;
	HRESULT hr = CreatePs(dev, v.data(), &ps, kind, why);
	if (FAILED(hr) || !ps)
	{
		if (InterlockedIncrement(&g_pcssSkipped) <= 10)
			LogWarn("Contact hardening: the driver rejected shader %08X (0x%08lX); it keeps the plain soft shadow filter.", HashShader(code), hr);
		return nullptr;
	}
	return ps;
}

// ---- Pixel shader Release ----------------------------------------------------------------------
// The variants in a SoftSet (and the game code kept for dumps) belong to the shader handed to the
// game, so they go when the game lets go of it. The device has no call for that, so Release is
// hooked on the pixel shader vtable: every pixel shader of the device shares it (the game's, our
// variants, the effects' own passes). Under a wrapper d3d9.dll such as ReShade it is the vtable of
// whatever objects the wrapper hands back, the same for all of them. A layer that hooked the slot
// before us is called as the original; one that hooks it after us calls this as its original.
//
// Release returns the public reference count. At 0 the game holds no reference any more (D3D9
// keeps a shader that is still bound alive by an internal reference until it is replaced, so this
// is true even mid-frame), and our variants can be released: one bound in place of the game's
// shader likewise stays alive until the next SetPixelShader. Our variants are never keys, so
// releasing them comes back through here and only passes on; that happens outside g_shaderLock.
//
// The address stays the key (the game identifies its shader only by its pointer, and shaders have
// no private data); the serial guards the moment after the original Release, when the address may
// already belong to a new shader. h_CreatePixelShader still drops stale entries at a reused
// address, for shaders whose Release this hook never sees (another vtable, or a caller holding
// the original function).
enum { PS_Release = 2 };
typedef ULONG(__stdcall* PFN_PsRelease)(IDirect3DPixelShader9*);
static PFN_PsRelease o_PsRelease;
// Hooking was attempted (not retried after a failure). Only the first vtable seen is hooked, so
// o_PsRelease is always its original; a shader of any other vtable (none is expected) is left to
// the stale-address cleanup.
static bool g_psVtblTried = false;

static ULONG __stdcall h_PsRelease(IDirect3DPixelShader9* ps)
{
	// Read before releasing: until then the caller's reference keeps the shader alive, so an entry
	// at this address is this shader's.
	uint32_t serial = 0;
	{
		ShaderLock l;
		auto it = g_psSerial.find(ps);
		if (it != g_psSerial.end())
			serial = it->second;
	}
	ULONG n = o_PsRelease(ps);
	if (n != 0 || !serial)
		return n;
	SoftSet set;
	bool haveSet = false;
	{
		ShaderLock l;
		auto it = g_psSerial.find(ps);
		if (it != g_psSerial.end() && it->second == serial)
		{
			g_psSerial.erase(it);
			InterlockedIncrement(&g_softGen);
			auto s = g_softOriginal.find(ps);
			if (s != g_softOriginal.end())
			{
				set = std::move(s->second);
				haveSet = true;
				g_softOriginal.erase(s);
			}
			g_gameCode.erase(ps);
		}
	}
	if (haveSet)
		set.Release(); // `ps` itself (the handed shader) is skipped, it is the game's
	return n;
}

// Hooks Release on `ps`'s vtable the first time a shader gets entries, before they are made (so
// none is ever missed). Under g_shaderLock, so two threads can't both install it; the outcome of
// the one attempt is returned in `attempt` (1 hooked, -1 failed, 0 not this time) to be logged
// after the lock is left.
static void HookPsRelease(IDirect3DPixelShader9* ps, int* attempt)
{
	*attempt = 0;
	if (g_psVtblTried)
		return;
	g_psVtblTried = true;
	void** vt = *(void***)ps;
	*attempt = -1;
	if (vt[PS_Release] == (void*)h_PsRelease)
		return; // can't be ours on a first attempt; never chain to ourselves
	// The original is stored before the slot is written (x86 keeps stores in order, and WriteMemory
	// is an outside call the compiler can't move it past), so a thread that already sees the hook
	// also sees where it leads.
	o_PsRelease = (PFN_PsRelease)vt[PS_Release];
	void* p = (void*)h_PsRelease;
	if (!WriteMemory((uintptr_t)&vt[PS_Release], &p, sizeof(p)))
		return;
	*attempt = 1;
}

static HRESULT __stdcall h_CreatePixelShader(IDirect3DDevice9* dev, const DWORD* code, IDirect3DPixelShader9** out)
{
	HOOK_ENTRY(CreatePixelShader, code, out);
	FX_PASSTHROUGH(CreatePixelShader, code, out);
	SoftSet set;
	bool haveSet = false;
	HRESULT hr = E_FAIL;
	int aoKind = 0;
	std::string aoWhy;
	if (code && out)
	{
		const int width = SoftShadows_Width();
		std::vector<DWORD> soft;
		std::string reason;
		if (SoftShadows_Rewrite(code, width, soft, reason))
		{
			// Contact hardening on at start: its variant is handed to the game, and the plain one is made
			// only if it fails (with the menu, also later when it is turned off there).
			if (SoftShadows_ContactHardeningAtStart())
			{
				SoftShadowsPcss p;
				set.pcssVersion = SoftShadows_PcssBuilt(&p);
				int pcssKind = 0;
				std::string pcssWhy;
				set.pcss = CreatePcss(dev, code, p, &pcssKind, &pcssWhy);
				if (set.pcss)
				{
					*out = set.pcss;
					hr = S_OK;
					aoKind = pcssKind;
					aoWhy = pcssWhy;
				}
			}
			if (!set.pcss)
			{
				hr = CreatePs(dev, soft.data(), out, &aoKind, &aoWhy);
				if (FAILED(hr))
				{
					LONG n = InterlockedIncrement(&g_softFailed);
					if (n <= 10)
						LogWarn("Soft shadows: the driver rejected rewritten shader %08X (0x%08lX); using the original.", HashShader(code), hr);
				}
				else
					set.byWidth[width] = *out;
			}
			if (SUCCEEDED(hr))
			{
				haveSet = true;
				set.handed = *out;
				// With the menu, its other widths and contact hardening are made from the game's code
				// when a shader is first drawn with them (h_SetPixelShader), not all up front.
				if (SoftShadows_MenuVariants())
					set.code.assign(code, code + ShaderTokenCount(code));
				// The game's filter (soft shadows off, F5), made now so switching to it never stalls. It
				// gets the AO output too, as any variant may be drawn in the opaque pass.
				if (FAILED(CreatePs(dev, code, &set.original, nullptr, nullptr)))
					set.original = nullptr;
				LONG n = InterlockedIncrement(&g_softRewritten);
				if (n == 1 || n % 50 == 0)
					LogInfo("Soft shadows: %ld shadow shaders rewritten so far.", n);
			}
		}
		else if (reason != "no shadow sampler" && reason != "not ps_3_0")
		{
			LONG n = InterlockedIncrement(&g_softSkipped);
			if (n <= 20)
				LogInfo("Soft shadows: shader %08X left unchanged (%s).", HashShader(code), reason.c_str());
		}
	}
	if (FAILED(hr))
		hr = code && out ? CreatePs(dev, code, out, &aoKind, &aoWhy) : o_CreatePixelShader(dev, code, out);
	if (SUCCEEDED(hr) && out && *out)
	{
		uint32_t h = HashShader(code);
		if (aoKind == 2)
		{
			LONG n = InterlockedIncrement(&g_aoMatched);
			if (n == 1 || n % 50 == 0)
				LogInfo("Ambient occlusion: %ld opaque shaders given the indirect light output so far.", n);
		}
		else if (aoKind == 1)
		{
			LONG n = InterlockedIncrement(&g_aoZero);
			if (n <= 30)
				LogInfo("Ambient occlusion: shader %08X gets no AO (%s).", h, aoWhy.c_str());
		}
		{
			Lock l;
			g_psHash[*out] = h;
			g_aoOutput[*out] = aoKind != 0;
			g_aoCheckedPs = nullptr;
			core::Scene_OnCreatePixelShader(*out, code);
			Fx_OnCreatePixelShader(*out, code);
		}
		const bool keepCode = g_dumpEnabled && (haveSet || aoKind);
		std::vector<DWORD> gameCode;
		if (keepCode)
			gameCode.assign(code, code + ShaderTokenCount(code));
		SoftSet stale;
		bool haveStale = false;
		int hookAttempt = 0;
		{
			ShaderLock l;
			// The address may belong to a shader released earlier that the Release hook didn't see:
			// drop its stale data (its variants are released below, outside the lock).
			auto it = g_softOriginal.find(*out);
			if (it != g_softOriginal.end())
			{
				stale = std::move(it->second);
				haveStale = true;
				g_softOriginal.erase(it);
			}
			g_gameCode.erase(*out);
			g_psSerial.erase(*out);
			InterlockedIncrement(&g_softGen);
			if (haveSet || keepCode)
			{
				HookPsRelease(*out, &hookAttempt);
				if (++g_psNextSerial == 0)
					g_psNextSerial = 1; // 0 means "none" to the Release hook
				g_psSerial[*out] = g_psNextSerial;
			}
			if (haveSet)
			{
				g_softOriginal[*out] = std::move(set);
				g_softAny = true;
			}
			if (keepCode)
				g_gameCode[*out] = std::move(gameCode);
		}
		if (haveStale)
			stale.Release();
		if (hookAttempt > 0)
			LogInfo("Pixel shader Release hooked (at %s): a shader's soft shadow variants go when the game releases it.",
				Where((void*)o_PsRelease).c_str());
		else if (hookAttempt < 0)
			LogWarn("Could not hook pixel shader Release; soft shadow variants are freed only when a shader's address is reused.");
	}
	return hr;
}

static HRESULT __stdcall h_CreateVertexShader(IDirect3DDevice9* dev, const DWORD* code, IDirect3DVertexShader9** out)
{
	HOOK_ENTRY(CreateVertexShader, code, out);
	FX_PASSTHROUGH(CreateVertexShader, code, out);
	// TAA: shaders that transform geometry get the sub-pixel jitter added to their position.
	std::vector<DWORD> jittered;
	HRESULT hr = E_FAIL;
	// The reversed depth buffer's part goes into the same rewrite; without it if the driver won't have it.
	VsGiven given;
	bool rewritten = Fx_RewriteVS(code, jittered, true, given);
	if (rewritten)
		hr = o_CreateVertexShader(dev, jittered.data(), out);
	if (FAILED(hr) && given.depth && (rewritten = Fx_RewriteVS(code, jittered, false, given)))
		hr = o_CreateVertexShader(dev, jittered.data(), out);
	if (FAILED(hr))
		given.depth = false;
	if (rewritten)
	{
		static bool warned = false;
		if (FAILED(hr) && !warned)
		{
			warned = true;
			LogWarn("TAA: the driver rejected a rewritten vertex shader (0x%08lX); using the original (logged once).", hr);
		}
	}
	if (FAILED(hr))
		hr = o_CreateVertexShader(dev, code, out);
	Fx_OnCreateVertexShader(SUCCEEDED(hr) && out ? *out : nullptr, code);
	if (SUCCEEDED(hr) && code && out && *out)
	{
		uint32_t h = HashShader(code);
		{
			Lock l;
			g_vsHash[*out] = h;
		}
		core::Scene_OnCreateVertexShader(*out, code);
		core::ReverseZ_OnCreateVertexShader(*out, code, given.depth, given.world);
	}
	return hr;
}

static HRESULT __stdcall h_SetVertexShader(IDirect3DDevice9* dev, IDirect3DVertexShader9* vs)
{
	HOOK_ENTRY(SetVertexShader, vs);
	FX_PASSTHROUGH(SetVertexShader, vs);
	g_vs = vs;
	HRESULT hr = o_SetVertexShader(dev, vs);
	if (SUCCEEDED(hr))
	{
		Fx_AfterSetVertexShader(vs);
		core::ReverseZ_AfterSetVertexShader(vs);
	}
	return hr;
}

static HRESULT __stdcall h_SetPixelShader(IDirect3DDevice9* dev, IDirect3DPixelShader9* ps)
{
	HOOK_ENTRY(SetPixelShader, ps);
	FX_PASSTHROUGH(SetPixelShader, ps);
	g_ps = ps;
	Fx_AfterSetPixelShader(ps);
	if (ps && g_softAny)
	{
		bool active = SoftShadows_Active();
		int width = SoftShadows_LiveWidth();
		bool ch = SoftShadows_ContactHardening();
		int version = ch ? SoftShadows_PcssBuilt(nullptr) : 0;
		if (!active || width != SoftShadows_Width() || ch != SoftShadows_ContactHardeningAtStart() || version != 0)
		{
			// A small cache of the shader handed for each game shader with these settings, so the lock and
			// lookup are skipped for the rest of the session once the menu has changed them. An entry
			// counts only while g_softGen is unchanged (no variant changed, no shader released or created
			// at a reused address since).
			const int key = (active ? 1 : 0) | (ch ? 2 : 0) | (width << 2) | (version << 8);
			PsSubCache& c = g_psSubCache[((uintptr_t)ps >> 4) % kPsSubCache];
			if (c.ps == ps && c.key == key && c.gen == g_softGen)
				return o_SetPixelShader(dev, c.sub);
			// The shader to hand for these settings, given the variants built so far.
			auto pick = [&](const SoftSet& set) { return !active ? set.original : ch && set.pcss ? set.pcss : set.byWidth[width]; };
			// A variant this shader doesn't have yet for these settings: the contact hardening one (or its
			// rebuild after the menu changed its settings) or the plain one at this width. Each is tried
			// once (a failure keeps the fallback: the variant handed to the game).
			enum { BuildNone, BuildPcss, BuildWidth } build = BuildNone;
			std::vector<DWORD> code;
			{
				ShaderLock l;
				IDirect3DPixelShader9* game = ps;
				auto it = g_softOriginal.find(ps);
				if (it != g_softOriginal.end())
				{
					SoftSet& set = it->second;
					if (active && !set.code.empty())
					{
						if (ch && set.pcssVersion != version)
							build = BuildPcss;
						else if (!(ch && set.pcss) && !set.byWidth[width] && !(set.widthTried & (1u << width)))
							build = BuildWidth;
					}
					if (build != BuildNone)
						code = set.code;
					else if (IDirect3DPixelShader9* sub = pick(set))
						ps = sub;
				}
				if (build == BuildNone)
				{
					c.ps = game;
					c.sub = ps;
					c.key = key;
					c.gen = g_softGen; // read under the lock, which every change to it holds
				}
			}
			if (build != BuildNone)
			{
				// Built when the shader is first drawn with the menu's new settings (outside the lock: it
				// creates shaders), then put in its set under the lock.
				IDirect3DPixelShader9* fresh = nullptr;
				if (build == BuildPcss)
				{
					SoftShadowsPcss p;
					version = SoftShadows_PcssBuilt(&p);
					fresh = CreatePcss(dev, code.data(), p, nullptr, nullptr);
				}
				else
				{
					std::vector<DWORD> v;
					std::string why;
					HRESULT hr = SoftShadows_Rewrite(code.data(), width, v, why) ? CreatePs(dev, v.data(), &fresh, nullptr, nullptr) : E_FAIL;
					if (FAILED(hr))
					{
						fresh = nullptr;
						if (InterlockedIncrement(&g_softFailed) <= 10)
							LogWarn("Soft shadows: width %d of shader %08X could not be made (0x%08lX); it keeps the variant it has.", width,
								HashShader(code.data()), hr);
					}
				}
				IDirect3DPixelShader9* old = nullptr; // released after the lock, like every Release here
				{
					ShaderLock l;
					auto it = g_softOriginal.find(ps);
					if (it != g_softOriginal.end())
					{
						SoftSet& set = it->second;
						if (build == BuildPcss)
						{
							if (fresh)
							{
								if (set.pcss && set.pcss != set.handed)
									old = set.pcss;
								set.pcss = fresh;
								fresh = nullptr;
							}
							set.pcssVersion = version; // also when it failed: keep the old variant, don't retry every draw
						}
						else
						{
							if (fresh && !set.byWidth[width])
							{
								set.byWidth[width] = fresh;
								fresh = nullptr;
							}
							set.widthTried |= 1u << width; // also when it failed: not retried every draw
						}
						InterlockedIncrement(&g_softGen);
						if (IDirect3DPixelShader9* sub = pick(set))
							ps = sub;
					}
				}
				if (old)
					old->Release(); // if it is still bound, the device keeps it alive until it isn't
				if (fresh)
					fresh->Release(); // the game's shader went meanwhile
			}
		}
	}
	return o_SetPixelShader(dev, ps);
}

template <typename T> static void HookSlot(void** vtbl, int index, T hook, T& orig)
{
	if (vtbl[index] == (void*)hook)
		return; // already hooked
	orig = (T)vtbl[index];
	void* p = (void*)hook;
	WriteMemory((uintptr_t)&vtbl[index], &p, sizeof(p));
}

// ---- Device hooks and their watchdog -----------------------------------------------------------
//
// The device's methods are hooked in its vtable. Another overlay can take them away after that: on
// one player's clean setup, with the Steam overlay (which had hooked CreateDevice before us), the
// game ran for a minute without one call reaching our hooks, so no effect, menu or soft shadow ran.
// So the hook watch thread keeps checking the game's device (WatchDevice), logs what replaced our
// hooks, and puts them back ([Debug] HookRepair=0 only logs):
//  - a slot holding what our hook calls on to anyway (the original put back, or a copy of the
//    vtable made before we hooked) just gets our hook back;
//  - a slot holding someone else's hook gets ours in front of it, calling on to theirs, so their
//    overlay keeps working. That goes through two thunks per slot: Up in the slot, Down as the o_
//    function. If their hook calls through the vtable rather than the original it saved, our call
//    down comes back into Up, which sees this thread is in Down on that slot and calls the function
//    we called before instead (if that comes back too, the call fails rather than recurse forever);
//  - a vtable that moved (the device's vtable pointer swapped for a copy) is followed only if it is
//    a copy of the one we hooked (the methods we don't hook are mostly the same), so a device freed
//    meanwhile or a wrapper object is never written to. Reads go through ReadProcessMemory, which
//    fails rather than faults, and only code addresses are chained to;
//  - at most kMaxRepairs times per device: if something keeps taking the hooks, we stop and say so.
// But a hook put in the slot after ours that saved ours as its original and calls it directly (not
// through the vtable) still reaches us: it is left in place, not chained to (ours in front of it would
// call it, it would call ours, and so on until the stack overflows). Our hooks count their calls on
// the game's device; a slot holding another hook is watched for a moment, and if the calls go on, that
// hook leads to ours (StillReachesUs). One that is chained to and then calls ours directly after all
// (a method called too rarely to tell) is caught by HOOK_ENTRY, which passes the call on to what our
// hook called before, and the watchdog then puts that hook back in front of ours (UnchainCameBack).

static void NoteChainLoop(int slot)
{
	SlotHook& s = g_slots[slot];
	if (!InterlockedExchange(&s.loopLogged, 1))
		LogWarn("Device hooks: %s came back through the vtable from the hook after ours (%s); those calls go straight to %s.", s.name,
			Where(s.next).c_str(), Where(s.real).c_str());
}

template <int Slot, typename F> struct ChainThunk;
template <int Slot, typename... A> struct ChainThunk<Slot, HRESULT(__stdcall*)(IDirect3DDevice9*, A...)>
{
	typedef HRESULT(__stdcall* Fn)(IDirect3DDevice9*, A...);
	static HRESULT __stdcall Up(IDirect3DDevice9* dev, A... a)
	{
		SlotHook& s = g_slots[Slot];
		const DWORD me = GetCurrentThreadId();
		if (!s.inDown.Has(me))
			return ((Fn)s.hook)(dev, a...);
		NoteChainLoop(Slot);
		if (s.inFallback.Has(me))
			return D3DERR_INVALIDCALL;
		const int k = s.inFallback.Add(me);
		HRESULT hr = ((Fn)s.real)(dev, a...);
		s.inFallback.Remove(k);
		return hr;
	}
	static HRESULT __stdcall Down(IDirect3DDevice9* dev, A... a)
	{
		SlotHook& s = g_slots[Slot];
		const int k = s.inDown.Add(GetCurrentThreadId());
		HRESULT hr = ((Fn)s.next)(dev, a...);
		s.inDown.Remove(k);
		return hr;
	}
};

template <int Slot, typename F> static void AddSlot(const char* name, F hook, F* orig)
{
	SlotHook& s = g_slots[Slot];
	s.name = name;
	s.hook = (void*)hook;
	s.orig = (void**)orig;
	s.up = (void*)&ChainThunk<Slot, F>::Up;
	s.down = (void*)&ChainThunk<Slot, F>::Down;
	g_hookedSlots.push_back(Slot);
}

static void InitSlots()
{
	if (!g_hookedSlots.empty())
		return;
#define SLOT(name) AddSlot<DEV_##name>(#name, h_##name, &o_##name)
	SLOT(Reset);
	SLOT(Present);
	SLOT(CreateTexture);
	SLOT(CreateRenderTarget);
	SLOT(CreateDepthStencilSurface);
	SLOT(StretchRect);
	SLOT(ColorFill);
	SLOT(SetRenderTarget);
	SLOT(SetDepthStencilSurface);
	SLOT(GetDepthStencilSurface);
	SLOT(BeginScene);
	SLOT(EndScene);
	SLOT(Clear);
	SLOT(SetViewport);
	SLOT(SetTexture);
	SLOT(GetRenderTargetData);
	SLOT(SetSamplerState);
	SLOT(SetVertexShaderConstantF);
	SLOT(DrawPrimitive);
	SLOT(DrawIndexedPrimitive);
	SLOT(DrawPrimitiveUP);
	SLOT(DrawIndexedPrimitiveUP);
	SLOT(CreateVertexShader);
	SLOT(SetVertexShader);
	SLOT(CreatePixelShader);
	SLOT(SetPixelShader);
#undef SLOT
}

static CRITICAL_SECTION g_hookLock; // HookDevice (the game's thread), the watchdog and recording a state block (core::KeepHooks)

// The effects draw their passes through these, below the hooks (after a repair that chained onto
// another hook, through Down: the other hook, then the original).
static void PublishDeviceFns()
{
	core::DeviceFns fx;
	fx.Reset = o_Reset;
	fx.CreateTexture = o_CreateTexture;
	fx.StretchRect = o_StretchRect;
	fx.ColorFill = o_ColorFill;
	fx.SetRenderTarget = o_SetRenderTarget;
	fx.SetDepthStencilSurface = o_SetDepthStencilSurface;
	fx.GetDepthStencilSurface = o_GetDepthStencilSurface;
	fx.SetViewport = o_SetViewport;
	fx.SetTexture = o_SetTexture;
	fx.SetSamplerState = o_SetSamplerState;
	fx.DrawPrimitiveUP = o_DrawPrimitiveUP;
	fx.CreateVertexShader = o_CreateVertexShader;
	fx.SetVertexShader = o_SetVertexShader;
	fx.SetVertexShaderConstantF = o_SetVertexShaderConstantF;
	fx.CreatePixelShader = o_CreatePixelShader;
	fx.SetPixelShader = o_SetPixelShader;
	fx.LockHooks = [] { EnterCriticalSection(&g_hookLock); };
	fx.UnlockHooks = [] { LeaveCriticalSection(&g_hookLock); };
	core::SetDeviceFns(fx);
}

struct HookLock
{
	HookLock() { EnterCriticalSection(&g_hookLock); }
	~HookLock() { LeaveCriticalSection(&g_hookLock); }
};

static void** g_watchVt;                      // the vtable our hooks are in
static std::vector<void**> g_hookedVts;       // every vtable HookDevice hooked
static void* g_vtSnapshot[kDeviceSlots];      // its slots once hooked, to recognise a copy of it
static int g_repairs;
static unsigned g_lastReport;                 // what the last "hooks lost" message described
static bool g_gaveUpLogged;
static bool g_hookRepair = true;              // [Debug] HookRepair

static bool ReadPtrs(const void* at, void** out, size_t n)
{
	SIZE_T got = 0;
	return ReadProcessMemory(GetCurrentProcess(), at, out, n * sizeof(void*), &got) && got == n * sizeof(void*);
}

static bool IsCode(const void* p)
{
	MEMORY_BASIC_INFORMATION mbi;
	return p && VirtualQuery(p, &mbi, sizeof(mbi)) && mbi.State == MEM_COMMIT &&
		   (mbi.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) &&
		   !(mbi.Protect & PAGE_GUARD);
}

static bool WriteSlot(void** vt, int i, void* p)
{
	if (WriteMemory((uintptr_t)&vt[i], &p, sizeof(p)))
		return true;
	LogWarn("Device hooks: could not write %s in the vtable at %s.", g_slots[i].name, Where(vt).c_str());
	return false;
}

// The game's device was created: hooks its vtable. A vtable hooked before (the game made its device
// again; every device of the class has the same one) is left to the watchdog: a slot there holding
// another hook may be one put in after ours that calls ours, and taking that as the original (as
// for a new vtable) would make the two call each other.
static void HookDevice(IDirect3DDevice9* dev)
{
	HookLock l;
	InitSlots();
	void** vt = *(void***)dev;
	g_watchVt = vt;
	g_repairs = 0;
	g_lastReport = 0;
	g_gaveUpLogged = false;
	g_watchFastSince = GetTickCount();
	if (std::find(g_hookedVts.begin(), g_hookedVts.end(), vt) != g_hookedVts.end())
	{
		// Only the original put back gets our hook back here.
		int putBack = 0;
		for (int i : g_hookedSlots)
		{
			SlotHook& s = g_slots[i];
			if (vt[i] != (s.chained ? s.real : *s.orig))
				continue;
			*s.orig = vt[i];
			MemoryBarrier();
			s.chained = false;
			MemoryBarrier();
			putBack += WriteSlot(vt, i, s.hook);
		}
		PublishDeviceFns();
		LogInfo("Device hooks: the vtable at %s was hooked already (%d methods put back); the watchdog checks the rest.", Where(vt).c_str(),
			putBack);
		return;
	}
	g_hookedVts.push_back(vt);
	const std::string present = Where(vt[DEV_Present]), reset = Where(vt[DEV_Reset]);
	int failed = 0;
	for (int i : g_hookedSlots)
	{
		SlotHook& s = g_slots[i];
		s.accepted = s.watched = nullptr;
		s.cameBack = nullptr;
		void* cur = vt[i];
		if (cur == s.hook || cur == s.up)
			continue; // already hooked (a copy of a vtable we hooked)
		s.chained = false;
		*s.orig = cur;
		MemoryBarrier(); // o_ before the slot: a call through it must find its way on
		if (!WriteSlot(vt, i, s.hook))
			failed++;
	}
	PublishDeviceFns();
	if (!ReadPtrs(vt, g_vtSnapshot, kDeviceSlots))
		memset(g_vtSnapshot, 0, sizeof(g_vtSnapshot));
	LogInfo("Device hooks: %d methods hooked in the vtable at %s%s (Present was at %s, Reset at %s).", (int)g_hookedSlots.size() - failed,
		Where(vt).c_str(), failed ? ", some could not be written" : "", present.c_str(), reset.c_str());
}

static std::string ModuleOf(void* p)
{
	const std::string w = Where(p);
	const size_t plus = w.find('+');
	return plus == std::string::npos ? w : w.substr(0, plus);
}

// Another hook `c` in slot i (not the original, nor what we chained to): true while it is not taken
// as lost. It is watched for kWatchMs; if our hook's calls on the game's device go on meanwhile, they
// come through it (nothing else calls our hook), so it was put in after ours, saved ours and calls it:
// left in the slot for good. A method called too rarely to tell is taken as lost after that time
// (ours goes in front of it; CameBackDirectly catches it if it calls ours after all).
enum
{
	kWatchMs = 250,
	kCallsToTrust = 3, // more than calls already under way when it was put in
};
static bool StillReachesUs(int i, void* c, DWORD now)
{
	SlotHook& s = g_slots[i];
	if (c == (s.chained ? s.next : *s.orig) || (s.chained && c == s.real) || !IsCode(c))
		return false; // the original, or what we chained to: put back as before
	if (s.watched != c)
	{
		s.watched = c;
		s.watchedCalls = s.calls;
		s.watchedSince = now;
		s.watchedLost = false;
		return true;
	}
	if (s.watchedLost)
		return false;
	if (s.calls - s.watchedCalls >= kCallsToTrust)
	{
		s.accepted = c;
		s.watched = nullptr;
		LogInfo("Device hooks: %s was hooked after ours (by %s), and that hook calls ours: left in place.", s.name, ModuleOf(c).c_str());
		return true;
	}
	if (now - s.watchedSince < kWatchMs)
		return true;
	s.watchedLost = true;
	return false;
}

// A hook we put ours in front of called ours directly (CameBackDirectly): it goes back in the slot
// in front of ours, and ours calls on to what it called before. Returns whether any did.
static bool UnchainCameBack(void** vt, void** cur)
{
	bool any = false;
	for (int i : g_hookedSlots)
	{
		SlotHook& s = g_slots[i];
		void* c = s.cameBack;
		if (!c)
			continue;
		s.cameBack = nullptr;
		if (!s.chained || c != s.next)
			continue;
		*s.orig = s.real; // first: ours calls on to the original before theirs is back in front
		MemoryBarrier();
		s.chained = false;
		MemoryBarrier();
		if (cur[i] == s.up && WriteSlot(vt, i, c))
			cur[i] = c;
		s.accepted = c;
		any = true;
		LogInfo("Device hooks: %s: the hook ours was put in front of (%s) calls ours directly; it goes back in front of ours.", s.name,
			Where(c).c_str());
	}
	return any;
}

// Called by the watchdog: finds our hooks gone from the game's device and puts them back.
static void CheckDeviceHooks()
{
	HookLock l;
	IDirect3DDevice9* dev = g_gameDev;
	void** vt = nullptr;
	void* cur[kDeviceSlots];
	if (!dev || !g_watchVt || !ReadPtrs(dev, (void**)&vt, 1) || !vt || !ReadPtrs(vt, cur, kDeviceSlots))
		return; // gone, or not readable now
	const bool moved = vt != g_watchVt;
	if (UnchainCameBack(vt, cur))
		PublishDeviceFns();
	const DWORD now = GetTickCount();
	std::vector<int> lost;
	unsigned sig = 2166136261u; // what is wrong, so each state is reported once
	for (int i : g_hookedSlots)
	{
		SlotHook& s = g_slots[i];
		if (cur[i] == s.hook || cur[i] == s.up || cur[i] == s.accepted || StillReachesUs(i, cur[i], now))
			continue;
		lost.push_back(i);
		sig = (sig ^ (unsigned)(uintptr_t)cur[i]) * 16777619u;
	}
	if (!moved && lost.empty())
		return;
	sig = (sig ^ (unsigned)(uintptr_t)vt) * 16777619u;
	const bool report = sig != g_lastReport;
	g_lastReport = sig;
	if (moved)
	{
		int same = 0, other = 0;
		for (int i = 0; i < kDeviceSlots; i++)
			if (!g_slots[i].hook)
				(cur[i] == g_vtSnapshot[i] ? same : other)++;
		if (same * 4 < (same + other) * 3)
		{
			if (report)
				LogWarn("Device hooks: the game's device now has another vtable (%s), not a copy of the hooked one (%d of %d other "
						"methods differ); left alone.",
					Where(vt).c_str(), other, same + other);
			return;
		}
		if (lost.empty())
		{
			LogInfo("Device hooks: the game's device now has a copy of the vtable (%s), with the hooks in it.", Where(vt).c_str());
			g_watchVt = vt;
			return;
		}
	}
	if (report)
	{
		std::string what;
		for (size_t n = 0; n < lost.size(); n++)
		{
			if (n == 6)
			{
				what += ", " + std::to_string(lost.size() - n) + " more";
				break;
			}
			what += std::string(n ? ", " : "") + g_slots[lost[n]].name + " -> " + Where(cur[lost[n]]);
		}
		LogWarn("Device hooks lost%s%s: %d of %d methods no longer reach the plugin (%s).", moved ? ", the device's vtable swapped for a copy at " : "",
			moved ? Where(vt).c_str() : "", (int)lost.size(), (int)g_hookedSlots.size(), what.c_str());
	}
	if (!g_hookRepair)
	{
		if (report)
			LogWarn("Device hooks: not repaired ([Debug] HookRepair=0); the effects and menus will not run.");
		return;
	}
	if (g_repairs >= kMaxRepairs)
	{
		if (!g_gaveUpLogged && (g_gaveUpLogged = true))
			LogWarn("Device hooks: taken away again after %d repairs; giving up. Something keeps replacing them (an overlay "
					"such as Steam's or Ubisoft's?): try the game with that overlay switched off.",
				kMaxRepairs);
		return;
	}
	g_repairs++;
	int putBack = 0, inFront = 0, skipped = 0;
	std::string others;
	for (int i : lost)
	{
		SlotHook& s = g_slots[i];
		void* c = cur[i];
		if (s.chained && c == s.real)
		{
			// The original back in the slot: unchain.
			*s.orig = s.real;
			s.chained = false;
			MemoryBarrier();
			putBack += WriteSlot(vt, i, s.hook);
		}
		else if (c == (s.chained ? s.next : *s.orig))
			putBack += WriteSlot(vt, i, s.chained ? s.up : s.hook); // what our hook calls on to anyway
		else if (!IsCode(c))
			skipped++;
		else
		{
			// Someone else's hook: ours goes in front, calling on to theirs.
			if (!s.chained)
				s.real = *s.orig;
			s.next = c;
			MemoryBarrier(); // next and real before Down can be called
			s.chained = true;
			*s.orig = s.down;
			MemoryBarrier(); // o_ before the slot
			inFront += WriteSlot(vt, i, s.up);
			const std::string mod = ModuleOf(c);
			if (others.find(mod) == std::string::npos)
				others += (others.empty() ? "" : ", ") + mod;
		}
	}
	g_watchVt = vt;
	PublishDeviceFns();
	LogInfo("Device hooks repaired (%d of %d): %d put back, %d placed in front of another hook%s%s%s%s.", g_repairs, (int)kMaxRepairs, putBack,
		inFront, others.empty() ? "" : " (", others.c_str(), others.empty() ? "" : ")",
		skipped ? ", some left alone (not code)" : "");
}

static void LogNoPresent()
{
	HookLock l;
	IDirect3DDevice9* dev = g_gameDev;
	void** vt = nullptr;
	void* present = nullptr;
	if (!dev || !ReadPtrs(dev, (void**)&vt, 1) || !vt || !ReadPtrs(&vt[DEV_Present], &present, 1))
		return;
	const SlotHook& s = g_slots[DEV_Present];
	LogWarn("No Present has reached the plugin 5 s after the device was created; its Present is at %s (%s), vtable at %s.",
		Where(present).c_str(), present == s.hook || present == s.up ? "our hook" : "not ours", Where(vt).c_str());
}

// The watchdog: often just after the device is created or reset (when other overlays set up their
// hooks), then less often for as long as the game runs. A check reads a few dozen pointers.
static void WatchDevice()
{
	bool noPresentLogged = false;
	for (;;)
	{
		CheckDeviceHooks();
		const DWORD age = GetTickCount() - g_watchFastSince;
		if (!g_presentSeen && !noPresentLogged && g_gameDev && age > 5000)
		{
			noPresentLogged = true;
			LogNoPresent();
		}
		Sleep(age < 5000 ? 10 : age < 60000 ? 100 : 1000);
	}
}

// ---- IDirect3D9 hooks --------------------------------------------------------------------------

typedef HRESULT(__stdcall* PFN_CreateDevice)(IDirect3D9*, UINT, D3DDEVTYPE, HWND, DWORD, D3DPRESENT_PARAMETERS*, IDirect3DDevice9**);
static PFN_CreateDevice o_CreateDevice;
typedef IDirect3D9*(WINAPI* PFN_Direct3DCreate9)(UINT);
static PFN_Direct3DCreate9 o_Direct3DCreate9;
static volatile LONG g_importCalled = 0; // the game called Direct3DCreate9 through our import hook
static volatile LONG g_deviceSeen = 0;   // h_CreateDevice saw the game's device
static HANDLE g_deviceEvent;              // set with it: wakes the hook watch at once

// ---- Which device is the game's ------------------------------------------------------------------
//
// CreateDevice is hooked in an IDirect3D9 vtable that every IDirect3D9 of its class shares, so the
// hook sees every device made in the process. Overlays (Discord, Overwolf, RTSS...) make throwaway
// devices, often on another thread in the middle of a frame, to find the device methods' addresses.
// Such a device must not become the one the hooks and effects work on (the scene tracker would take
// its back buffer, freed soon after, and the effects check its caps), so CreateDevice just returns it,
// and its calls, which go through our hooks too (the device vtable is shared as well), are passed
// straight on (HOOK_ENTRY). The game's device:
//  - is a hardware (HAL) one;
//  - when the game went through our import hook, is made from an IDirect3D9 that the import returned
//    (with ReShade, dgVoodoo or DXVK as d3d9.dll, their wrapper: what the game holds). Overlays make
//    an IDirect3D9 of their own;
//  - when it didn't (the fallback hook), is made from code in the game exe, or for a window that
//    looks like the game's: a top-level window of this process with a back buffer of at least
//    320x200 (an overlay's is a message-only, hidden-and-tiny or another process's window, or none).
// Once the game's device has presented, a new device replaces it only if made for the same window
// (and on the same thread, when only the window tells): the game making its device again. The effects
// then drop what they made on the old device (DropDeviceObjects), before the new one is made, and start
// afresh on the new one, or go on with the old one if it couldn't be made.

static IDirect3D9* volatile g_gameD3D[4]; // what the game's Direct3DCreate9 import returned (the last 4)
static volatile LONG g_gameD3DCount = 0;
static HWND g_gameWnd;                    // the game's device's window
static DWORD g_gameThread;                // the thread that made it
static volatile LONG g_ignoredDevices = 0;
enum
{
	kIgnoredLogged = 10, // ignored devices logged (some overlays make one now and then)
};

static void NoteGameD3D(IDirect3D9* d3d)
{
	HookLock l;
	const LONG n = g_gameD3DCount;
	g_gameD3D[n % 4] = d3d;
	g_gameD3DCount = n + 1;
}

static bool IsGameD3D(IDirect3D9* d3d)
{
	for (LONG i = 0; i < g_gameD3DCount && i < 4; i++)
		if (g_gameD3D[i] == d3d)
			return true;
	return false;
}

static bool InExe(const void* p) { return (uintptr_t)p >= g_exeBase && (uintptr_t)p < g_exeEnd; }

// What makes `w` unlike the game's window (nullptr: nothing). The back buffer size, if not given
// (windowed), is the window's client area.
static const char* WindowProblem(HWND w, const D3DPRESENT_PARAMETERS* pp, UINT* bbW, UINT* bbH)
{
	*bbW = pp ? pp->BackBufferWidth : 0;
	*bbH = pp ? pp->BackBufferHeight : 0;
	if (!w || !IsWindow(w))
		return "no window";
	DWORD pid = 0;
	GetWindowThreadProcessId(w, &pid);
	if (pid != GetCurrentProcessId())
		return "another process's window";
	if (GetAncestor(GetAncestor(w, GA_ROOT), GA_PARENT) != GetDesktopWindow())
		return "a message-only window";
	RECT r;
	if ((!*bbW || !*bbH) && GetClientRect(w, &r))
	{
		*bbW = *bbW ? *bbW : (UINT)(r.right - r.left);
		*bbH = *bbH ? *bbH : (UINT)(r.bottom - r.top);
	}
	if (*bbW < 320 || *bbH < 200)
		return IsWindowVisible(w) ? "a small window" : "a small hidden window";
	return nullptr;
}

// Why a device just made is not the game's (nullptr: it is). Under the hook lock.
static const char* NotGameDevice(IDirect3D9* d3d, D3DDEVTYPE type, HWND w, const char* wndProblem, void* caller)
{
	if (type != D3DDEVTYPE_HAL)
		return "not a hardware device";
	const bool inUse = g_gameDev && g_gamePresented; // then only the game making it again replaces it
	const bool sameWindow = w == g_gameWnd || !IsWindow(g_gameWnd);
	if (g_gameD3DCount)
	{
		if (!IsGameD3D(d3d))
			return "not made from the game's IDirect3D9";
		if (inUse && wndProblem)
			return wndProblem;
		if (inUse && !sameWindow)
			return "made for another window while the game's device is in use";
		return nullptr;
	}
	// The import hook was bypassed.
	if (InExe(caller))
		return nullptr;
	if (wndProblem)
		return wndProblem;
	if (inUse && (!sameWindow || GetCurrentThreadId() != g_gameThread))
		return "made for another window or on another thread while the game's device is in use";
	return nullptr;
}

static void LogIgnoredDevice(const char* why, D3DDEVTYPE type, HWND w, UINT bbW, UINT bbH, void* caller)
{
	const LONG n = InterlockedIncrement(&g_ignoredDevices);
	if (n > kIgnoredLogged)
		return;
	char cls[64] = "";
	if (w && IsWindow(w))
		GetClassNameA(w, cls, sizeof(cls));
	LogInfo("Direct3D device ignored (not the game's: %s): made from %s on thread %lu, type %d, window %p (%s), back buffer %ux%u.%s", why,
		Where(caller).c_str(), GetCurrentThreadId(), (int)type, (void*)w, cls[0] ? cls : "-", bbW, bbH,
		n == kIgnoredLogged ? " Further ignored devices are not logged." : "");
}

// The game is making its device again: everything the effects and the frame dump made on the last one
// goes (shaders, state blocks, render targets, fonts, queries). Each object holds a reference on its
// device, so the last one couldn't go while we have any, even released by the game, and in exclusive
// fullscreen Direct3D makes no second device next to it.
//
// They are made again when next needed, on the new device or, if that couldn't be made, on the last.
// So what is tracked of the last one's state stays (AfterDeviceReady resets it for a new one). It may be
// gone after this, if ours were the last references: nothing here uses it but through an object of ours
// that is still there. (The hooks are in the vtable, which is d3d9.dll's and outlives the devices.)
static void DropDeviceObjects()
{
	AbortCapture("the game is making a new device");
	core::Scene_SetWaterMask(nullptr); // the water's, which goes here
	core::Geo_OnDeviceDestroyed();
	AO_OnDeviceDestroyed();
	core::ReverseZ_OnDeviceDestroyed();
	Fx_OnDeviceDestroyed();
	core::ReleaseFullscreenDecl();
	core::ReleaseObject(g_depthPs);
}

static void LogD3D9Module();

// Every DLL in the game that isn't part of Windows, with its version: the differences between two
// players' setups that the rest of the log doesn't show. Listed at startup (the ASI loader and the
// mods loaded with us, even if the device is never seen), then once the device exists only those
// loaded since (by then ReShade and its add-ons, DXVK, overlays and driver hooks).
static std::vector<std::string> g_loggedModules;

static void LogLoadedModules(const char* when)
{
	if (!LogEnabled())
		return;
	Lock l; // the hook watch thread and the device thread
	const bool first = g_loggedModules.empty();
	LogInfo("Modules %s%s:", first ? "" : "loaded since, ", when);
	int listed = 0;
	char winDir[MAX_PATH] = "";
	GetWindowsDirectoryA(winDir, MAX_PATH);
	const size_t winLen = strlen(winDir);
	HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, GetCurrentProcessId());
	if (snap == INVALID_HANDLE_VALUE)
		return;
	MODULEENTRY32 me = {};
	me.dwSize = sizeof(me);
	int windows = 0;
	for (BOOL ok = Module32First(snap, &me); ok; ok = Module32Next(snap, &me))
	{
		if (winLen && _strnicmp(me.szExePath, winDir, winLen) == 0)
		{
			windows++;
			continue;
		}
		bool seen = false;
		for (const std::string& m : g_loggedModules)
			seen = seen || _stricmp(m.c_str(), me.szExePath) == 0;
		if (seen)
			continue;
		g_loggedModules.push_back(me.szExePath);
		listed++;
		char ver[48] = "";
		DWORD dummy = 0, size = GetFileVersionInfoSizeA(me.szExePath, &dummy);
		std::vector<char> info(size ? size : 1);
		VS_FIXEDFILEINFO* fi = nullptr;
		UINT len = 0;
		if (size && GetFileVersionInfoA(me.szExePath, 0, size, info.data()) && VerQueryValueA(info.data(), "\\", (void**)&fi, &len) && fi)
			snprintf(ver, sizeof(ver), " (version %lu.%lu.%lu.%lu)", fi->dwFileVersionMS >> 16, fi->dwFileVersionMS & 0xFFFF,
				fi->dwFileVersionLS >> 16, fi->dwFileVersionLS & 0xFFFF);
		LogInfo("Module: %s%s", me.szExePath, ver);
	}
	CloseHandle(snap);
	if (first)
		LogInfo("Module: (%d more from %s not listed)", windows, winDir);
	else if (!listed)
		LogInfo("Module: (none)");
}

static HRESULT __stdcall h_CreateDevice(IDirect3D9* d3d, UINT adapter, D3DDEVTYPE type, HWND wnd, DWORD flags, D3DPRESENT_PARAMETERS* pp,
	IDirect3DDevice9** out)
{
	void* caller = __builtin_return_address(0);
	const HWND w = pp && pp->hDeviceWindow ? pp->hDeviceWindow : wnd;
	bool drop = false; // this would be the game's new device, not an overlay's (which leaves the last alone)
	{
		HookLock l;
		UINT bbW, bbH;
		drop = g_gameDev && !NotGameDevice(d3d, type, w, WindowProblem(w, pp, &bbW, &bbH), caller);
	}
	if (drop)
		DropDeviceObjects();
	HRESULT hr = o_CreateDevice(d3d, adapter, type, wnd, flags, pp, out);
	if (FAILED(hr) || !out || !*out)
	{
		LogWarn("CreateDevice failed: 0x%08lX (%s; called from %s)%s", hr, pp ? DescribePresent(pp).c_str() : "no params", Where(caller).c_str(),
			drop ? "; if the game goes on with its last device, the effects make their resources there again" : "");
		return hr;
	}
	IDirect3DDevice9* old = nullptr;
	{
		HookLock l;
		UINT bbW, bbH;
		const char* wndProblem = WindowProblem(w, pp, &bbW, &bbH);
		if (const char* why = NotGameDevice(d3d, type, w, wndProblem, caller))
		{
			LogIgnoredDevice(why, type, w, bbW, bbH, caller);
			if (*out == g_gameDev)
				g_gameDev = nullptr; // the game's is gone, and this one got its address
			return hr;
		}
		old = g_gameDev;
		g_gameDev = *out; // from here the hooks work on this one (the old one's calls are passed on)
		g_gameWnd = w;
		g_gameThread = GetCurrentThreadId();
		g_gamePresented = false;
	}
	if (old)
	{
		LogInfo("The game made its Direct3D device again (%p, the last was %p): the effects make their resources again.", (void*)*out,
			(void*)old);
		DropDeviceObjects(); // anything made on the old one since
	}
	std::string params = pp ? DescribePresent(pp) : "(no params)";
	if (!InterlockedExchange(&g_deviceSeen, 1) && !g_importCalled)
		LogInfo("The game's Direct3DCreate9 didn't go through our import hook (another mod or the loader hooks it too); "
				"the device was caught in the IDirect3D9 vtable instead.");
	char buf[1024];
	snprintf(buf, sizeof(buf), "Device: adapter %u, behaviour flags 0x%lX, %s", adapter, flags, params.c_str());
	g_deviceInfo = buf;
	LogInfo("%s", buf);

	// What the GPU offers for effects that need the scene depth (INTZ) and extra render targets (MRT).
	D3DADAPTER_IDENTIFIER9 id = {};
	d3d->GetAdapterIdentifier(adapter, 0, &id);
	D3DDISPLAYMODE mode = {};
	d3d->GetAdapterDisplayMode(adapter, &mode);
	D3DFORMAT adapterFmt = pp && !pp->Windowed && pp->BackBufferFormat != D3DFMT_UNKNOWN ? pp->BackBufferFormat : mode.Format;
	if (adapterFmt == D3DFMT_UNKNOWN)
		adapterFmt = D3DFMT_X8R8G8B8;
	g_intzSupported = SUCCEEDED(d3d->CheckDeviceFormat(adapter, type, adapterFmt, D3DUSAGE_DEPTHSTENCIL, D3DRTYPE_TEXTURE, kFmtINTZ));
	D3DCAPS9 caps;
	memset(&caps, 0, sizeof(caps));
	(*out)->GetDeviceCaps(&caps);
	snprintf(buf, sizeof(buf),
		"GPU: %.200s (vendor 0x%04lX device 0x%04lX) | INTZ depth textures: %s | MRT: %lu targets, independent bit depths %s, "
		"post-blend %s | PS %lu.%lu, max PS instructions executed %lu | readable depth (FrameDumpDepth): %s",
		id.Description, id.VendorId, id.DeviceId, g_intzSupported ? "yes" : "NO", caps.NumSimultaneousRTs,
		(caps.PrimitiveMiscCaps & D3DPMISCCAPS_MRTINDEPENDENTBITDEPTHS) ? "yes" : "no",
		(caps.PrimitiveMiscCaps & D3DPMISCCAPS_MRTPOSTPIXELSHADERBLENDING) ? "yes" : "no", (caps.PixelShaderVersion >> 8) & 0xFF,
		caps.PixelShaderVersion & 0xFF, caps.MaxPixelShader30InstructionSlots ? caps.MaxPShaderInstructionsExecuted : 0,
		!g_readableDepth ? "off" : g_intzSupported ? "on" : "unavailable");
	g_deviceInfo += "\n";
	g_deviceInfo += buf;
	LogInfo("%s", buf);
	LogD3D9Module(); // at startup d3d9.dll is usually not loaded yet
	LogLoadedModules("at device creation");
	HookDevice(*out);
	if (g_deviceEvent)
		SetEvent(g_deviceEvent); // the watchdog starts now, not at its next poll
	AfterDeviceReady(*out);
	Fx_OnDeviceCreated(d3d, adapter, *out, flags, pp);
	core::ReverseZ_OnDeviceCreated(d3d, adapter, *out, pp,
		(flags & D3DCREATE_PUREDEVICE) ? "the device is a pure device (its state can't be read back)"
		: g_readableDepth			   ? "[Debug] FrameDump reads the game's depth buffers back (FrameDumpDepth=1)"
									   : nullptr);
	return hr;
}

static bool InModuleImage(const void* p)
{
	HMODULE m = NULL;
	return GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)p, &m) && m;
}

// Hooks CreateDevice in this IDirect3D9's vtable, once per vtable: from the import hook and from the
// fallback below, possibly on two threads at once. A vtable we hooked is never hooked again, even if
// something else has since put its own hook in the slot (that one calls ours; taking it as the
// original would make the two call each other). Only a vtable in a DLL's image is shared by every
// object of its class; one on the heap belongs to that object alone, so it is hooked as before but
// not remembered (the address may be reused), and the fallback (`sharedOnly`) leaves it alone.
static bool HookCreateDevice(IDirect3D9* d3d, bool sharedOnly)
{
	static std::vector<void**> hooked;
	void** vt = *(void***)d3d;
	const bool shared = InModuleImage(vt);
	if (!shared && sharedOnly)
		return false;
	Lock l;
	if (shared)
	{
		if (std::find(hooked.begin(), hooked.end(), vt) != hooked.end())
			return false;
		hooked.push_back(vt);
	}
	HookSlot(vt, D3D9_CreateDevice, h_CreateDevice, o_CreateDevice);
	return true;
}

static IDirect3D9* WINAPI h_Direct3DCreate9(UINT sdk)
{
	InterlockedExchange(&g_importCalled, 1);
	IDirect3D9* d3d = o_Direct3DCreate9(sdk);
	if (d3d)
	{
		NoteGameD3D(d3d);
		HookCreateDevice(d3d, false);
		LogInfo("Direct3DCreate9(%u) hooked (CreateDevice at %s).", sdk, Where((void*)o_CreateDevice).c_str());
	}
	return d3d;
}

// ---- Hook watch --------------------------------------------------------------------------------
//
// Runs on its own thread from startup (outside the loader lock, so it may call into d3d9.dll):
//  1. lists the loaded modules (the ASI loader and the other mods; see LogLoadedModules);
//  2. unless the game has already been through our import hook, makes an IDirect3D9 of its own and
//     hooks CreateDevice in its vtable, which d3d9.dll shares between all of them (also ReShade's,
//     dgVoodoo's and DXVK's wrappers). Then the game's device is caught even if another mod or the
//     ASI loader hooked the Direct3DCreate9 import over ours and calls d3d9.dll directly;
//  3. if no device has been created once the game has shown a window for a while, the plugin was
//     loaded after the game created its device (or the game reaches Direct3D some other way). Only
//     the shadow distances then work: no soft shadows, effects or menus. That is logged, and the
//     player is told once in a message box ([Debug] HookWarning=0 turns the box off);
//  4. once there is a device, becomes the watchdog that keeps the device hooks in place (see
//     "Device hooks and their watchdog" above).

static bool g_loadedLate = false; // the game had a window when we were loaded
static int g_hookWatchSeconds = 15; // [Debug] HookWatchSeconds (for the tests)
static bool g_hookWarningBox = true;

struct WindowSearch
{
	DWORD pid;
	bool found;
};
static BOOL CALLBACK FindGameWindow(HWND w, LPARAM p)
{
	WindowSearch* s = (WindowSearch*)p;
	DWORD pid = 0;
	GetWindowThreadProcessId(w, &pid);
	if (pid != s->pid || !IsWindowVisible(w))
		return TRUE;
	char cls[16] = "";
	GetClassNameA(w, cls, sizeof(cls));
	if (strcmp(cls, "#32770") == 0) // a message box, e.g. a startup error
		return TRUE;
	s->found = true;
	return FALSE;
}

// A visible top-level window of the game's process (not a message box).
static bool GameWindowShown()
{
	WindowSearch s = { GetCurrentProcessId(), false };
	EnumWindows(FindGameWindow, (LPARAM)&s);
	return s.found;
}

static void HookD3D9Vtable()
{
	PFN_Direct3DCreate9 create = o_Direct3DCreate9;
	HMODULE d3d9 = GetModuleHandleA("d3d9.dll");
	if (!create && d3d9)
		create = (PFN_Direct3DCreate9)GetProcAddress(d3d9, "Direct3DCreate9");
	if (!create)
	{
		LogWarn("Direct3D fallback hook: d3d9.dll's Direct3DCreate9 not found.");
		return;
	}
	IDirect3D9* d3d = create(D3D_SDK_VERSION);
	if (!d3d)
	{
		LogWarn("Direct3D fallback hook: Direct3DCreate9 failed.");
		return;
	}
	void** vt = *(void***)d3d;
	const bool shared = InModuleImage(vt);
	const bool fresh = HookCreateDevice(d3d, true);
	d3d->Release();
	if (!shared)
		LogInfo("Direct3D fallback hook: not possible here (this d3d9.dll gives each IDirect3D9 a vtable of its own).");
	else
		LogInfo("Direct3D fallback hook: CreateDevice %s in the IDirect3D9 vtable (%s).", fresh ? "hooked" : "was already hooked",
			Where(vt).c_str());
}

static void WaitForDevice(DWORD ms)
{
	if (!g_deviceEvent || WaitForSingleObject(g_deviceEvent, ms) == WAIT_FAILED)
		Sleep(ms);
}

static DWORD WINAPI HookWatch(LPVOID)
{
	LogLoadedModules("at startup");
	if (!g_importCalled && !g_deviceSeen)
		HookD3D9Vtable();
	DWORD shownSince = 0;
	for (;;)
	{
		if (g_deviceSeen)
		{
			WatchDevice(); // never returns
			return 0;
		}
		const DWORD now = GetTickCount();
		if (!GameWindowShown())
			shownSince = 0;
		else if (!shownSince)
			shownSince = now ? now : 1;
		else if (now - shownSince >= (DWORD)g_hookWatchSeconds * 1000)
			break;
		WaitForDevice(250);
	}
	LogWarn("No Direct3D device seen %d s after the game showed its window: %s. Soft shadows, ambient occlusion, contact "
			"shadows, SSGI, volumetrics, TAA, motion blur and the menus are not running; only the shadow distance patches are. "
			"Install Ultimate ASI Loader as dinput8.dll next to AssassinsCreedIIGame.exe (the Modules list above shows what is "
			"there now).",
		g_hookWatchSeconds,
		g_loadedLate ? "AC2ShadowOverhaul.asi was loaded after the game had started (its window was already open)"
					 : "the game created it without going through d3d9.dll's Direct3DCreate9 as hooked here");
	if (g_hookWarningBox)
		MessageBoxA(NULL,
			"AC2 Shadow Overhaul couldn't attach to the game's Direct3D device, so soft shadows, ambient occlusion, SSGI, "
			"volumetric fog, TAA, motion blur and the in-game menus (F1) are not running. Only the longer shadow "
			"distances are active, which makes shadows look blocky.\n\n"
			"This usually means the mod was loaded too late: install Ultimate ASI Loader as dinput8.dll in the game "
			"folder (next to AssassinsCreedIIGame.exe) and put AC2ShadowOverhaul.asi in its scripts folder.\n\n"
			"If that doesn't help, set EnableLogging=1 under [Debug] in AC2ShadowOverhaul.ini and include "
			"AC2ShadowOverhaul.log with your report.",
			"AC2 Shadow Overhaul", MB_OK | MB_ICONWARNING | MB_SETFOREGROUND | MB_TOPMOST);
	// A device made after all (a very slow start) still gets the watchdog.
	while (!g_deviceSeen)
		WaitForDevice(250);
	WatchDevice();
	return 0;
}

static void LogD3D9Module()
{
	HMODULE d3d9 = GetModuleHandleA("d3d9.dll");
	char path[MAX_PATH] = "(not loaded yet)";
	if (d3d9)
		GetModuleFileNameA(d3d9, path, MAX_PATH);
	bool reshade = d3d9 && GetProcAddress(d3d9, "ReShadeRegisterAddon");
	LogInfo("d3d9.dll: %s%s", path, reshade ? " (ReShade)" : "");
	if (GetModuleHandleA("ReShade32.dll"))
		LogInfo("ReShade32.dll is loaded.");
}

bool FrameDump_Available() { return g_dumpEnabled && (o_Direct3DCreate9 || g_deviceSeen); }
bool FrameDump_Busy() { return g_dumpRequested || g_capturing; }
void FrameDump_Request()
{
	if (FrameDump_Available())
		g_dumpRequested = true;
}

void FrameDump_Init(bool deviceHooksNeeded)
{
	// Off unless asked for, as in the shipped ini: on, it also substitutes the game's depth buffers
	// (FrameDumpDepth), which an older ini without [Debug] must not get by default.
	bool dump = IniInt("Debug", "FrameDump", 0) != 0;
	if (!dump)
	{
		LogInfo("Frame dump disabled.");
		if (!deviceHooksNeeded)
			return;
	}
	g_dumpEnabled = dump;
	g_dumpKey = dump ? IniInt("Debug", "FrameDumpKey", 0) : 0;
	if (g_dumpKey > 0 && g_dumpKey < 256)
		LogInfo("Frame dump hotkey: 0x%02X.", g_dumpKey);
	g_readableDepth = dump && IniInt("Debug", "FrameDumpDepth", 1) != 0;
	g_framesToCapture = IniInt("Debug", "FrameDumpFrames", 1);
	if (g_framesToCapture < 1)
		g_framesToCapture = 1;
	if (g_framesToCapture > 4)
		g_framesToCapture = 4;
	InitializeCriticalSection(&g_lock);
	InitializeCriticalSection(&g_shaderLock);
	InitializeCriticalSection(&g_hookLock);
	InitExeRange();
	LogD3D9Module();

	g_hookWatchSeconds = IniInt("Debug", "HookWatchSeconds", 15);
	if (g_hookWatchSeconds < 1)
		g_hookWatchSeconds = 1;
	g_hookWarningBox = IniInt("Debug", "HookWarning", 1) != 0;
	g_hookRepair = IniInt("Debug", "HookRepair", 1) != 0;
	g_loadedLate = GameWindowShown();
	if (g_loadedLate)
		LogWarn("Loaded after the game opened its window: the game has probably set up Direct3D already, so the effects "
				"and menus may not be able to attach. Ultimate ASI Loader as dinput8.dll loads plugins early enough.");

	void* prev = PatchImport(NULL, "d3d9.dll", "Direct3DCreate9", (void*)h_Direct3DCreate9);
	if (!prev)
		LogWarn("Could not hook the game's Direct3DCreate9 import; relying on the fallback hook.");
	else
	{
		o_Direct3DCreate9 = (PFN_Direct3DCreate9)prev;
		if (dump)
			LogInfo("Frame dump ready: choose \"Frame dump\" in the menu to write AC2ShadowOverhaul_FrameDump_*.txt (%d frame(s)).",
				g_framesToCapture);
		else
			LogInfo("Direct3D hooks installed (needed by soft shadows).");
	}
	g_deviceEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
	HANDLE watch = CreateThread(NULL, 0, HookWatch, NULL, 0, NULL);
	if (watch)
		CloseHandle(watch);
}
