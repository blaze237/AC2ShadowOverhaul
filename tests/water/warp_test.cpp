// Runs the water shaders (src/water/shaders/water.hlsl) with D3D11's software renderer (WARP).
//
// PS_Waves: a tile with a few known waves against the same sum on the CPU (heights and slopes).
//
// PS_Water: a synthetic canal, drawn like the game draws its water (the water plane through a vertex
// shader that gives PS_Water what the game's water vertex shader does, depth-tested against the
// scene and alpha-blended over it) with the game's constants as the dump had them, the plugin's wave
// tiles (water/waves.cpp, through PS_Waves, mipmapped) and its constants. World z up, metres:
//   the water at z = 0 between walls at x = -4 and x = 4; under it a sloping floor, 0.1 m deep at the
//   left wall to 3.1 m at the right one, in a checker; a post at x 0.5-0.9, y 3-3.4 standing out of
//   the water (red above it, dark blue below); a wall far away at y = 30; a planar reflection that is
//   one sky colour. The camera at (0, -6, 2.5) looks along +y, 18 degrees down.
// Cases and checks:
//   flat      - no waves, no glints: every water pixel against a CPU reference of the same optics
//               (straight refraction, absorption along the ray, body colour, Fresnel, soft edge)
//   waves     - the default waves: deep water bends what's under it more than shallow water; above-
//               water red (the post) never shows in the water through the refraction; no NaNs
//   glints    - the sun low ahead: the glint path is bright (HDR) and only there
//   murky     - clarity 0.5 m: deep water shows hardly anything of the floor
//   debug     - each debug view draws something finite
//   night     - at a twentieth of the light, night brightness lifts the water (0 < 1 < 4); in daylight
//               night brightness and reflections 4 change nothing at all; night reflections 1 about
//               doubles the reflection at night
//   tint      - a blue tint turns what's seen through the water blue, more through deep water
//   SSR       - the screen-space reflections with the far wall gone (the sky above): the post shows in the reflection
//               in front of it, which the planar reflection (one sky colour) lacks; where the
//               reflection is the sky the planar one is left unchanged; with waves, finite;
//               a low camera and the far wall 300 m away: SSR finds the far wall over a third of
//               the water (as many pixels as even steps, WATER_SSR_EVEN, find); drawn without depth,
//               it leaves it to the planar reflection; a rail thinner than a step: the even steps
//               skip it, the noisy ones find it in every frame and over 8 frames
//               (TAA's offsets) in most of its pixels; calm water under a level camera, where the
//               reflected rays run straight down the screen: hardly a pixel finds nothing; a camera
//               looking steeply down, the rays coming back towards it: they find the wall behind the
//               water, and not a bar they pass behind by more than the thickness
//   clock     - the waves' time (waves.h WaveClock) goes on without a jump over a change of speed or a pause
//   caustics  - the pattern: a mean of 1 at every depth, and the same net as light traced through the
//               same waves on the CPU; on the canal's floor: where the CPU puts it, the mean light
//               kept, nothing in shadow, stronger with the setting
//   pre-pass  - the two draws (PS_PrePass into two targets, then PS_Water) against PS_Water making the
//               reflections itself (WATER_ONE_PASS): the same image; caustics and reflections together
//               are each what they are alone (views 5, 7, 3 and 4 the same), and with either off, what is in its
//               target makes no difference (filled with NaN here); without a relief its alpha is 0
//   relief    - the march (Relief) against a fine one on the CPU over the same tile; PS_Water reads back what the
//               pre-pass made, the same with caustics and reflections on or off; a step 10 cm under the water
//               stays mostly wet; where a wall or step stands out of the water the scene is untouched; the
//               waterline on a wall moves by about the waves' height; the fade with distance has no jump; no
//               NaN and a bounded shift at the extremes. "warp_test relief" runs these alone
//   close up  - about 1.4 mm per pixel: the rendered wave normals against the waves summed on the CPU
//               (the tiles' texel facets, the cause of the dimpled look close up, were 4.6% then)
// Writes water_warp_<case>.png (top: the scene without water, bottom: with it); the close up also
// water_warp_closeup_normals.png and _exact.png (wave normals, x red, y green, exaggerated).
//
// warp_test lagoon [pitch] [debug view] [strength] [wave size] [wind]: not a check, an investigation
// aid: an open lagoon to the horizon from 3 m up at 1920x1080, written as water_warp_lagoon<k>.png
// (WATER_FRAMES frames 0.1 s apart, default 4; WATER_B / WATER_SWELL override tile B's and the swell's
// weights; WATER_POINTMIPS / WATER_BOXMIPS make the tiles' mip levels as point samples / 2x2 boxes of
// the level above, as StretchRect without / with filtering would); WATER_SSR=<strength> draws
// screen-space reflections; WATER_DEPTH=<wave depth> gives the waves their relief, WATER_RIPPLES=<ripple depth> the ripples theirs (bench too); WATER_BED=<depth>,<y where it ends> shapes the bed; WATER_FAR=<m> how far the water goes,
// default 1900; WATER_UNDER=<r>,<g>,<b>[,<sine>] what the screen shows below the horizon (or that elevation) where there's nothing;
// WATER_EYE=<m> the eye's height, default 3; WATER_RISE=<y>,<m>: the water beyond y a second plane
// climbing to m above the sea at the far edge, as Venice's far plane does).
//
// The HLSL is compiled for shader model 4 in backwards-compatibility mode with WATER_D3D11 defined.
#include "water/waves.h"
#include <windows.h>
#include <d3d11.h>
#include <d3d11shader.h>
#include <d3dcompiler.h>
#include <stdio.h>
#include <stdint.h>
#include <math.h>
#include <string.h>
#include <string>
#include <vector>
#include <algorithm>

using namespace water;

static UINT W = 320, H = 180; // (the lagoon investigation renders larger)
static const float NEAR_ = 0.1f, FAR_ = 2000.0f;
static const float kA = FAR_ / (FAR_ - NEAR_), kB = -NEAR_ * FAR_ / (FAR_ - NEAR_);
static float g_p00 = 1.0f, g_p11 = 320.0f / 180.0f; // the projection (SetCamera)

typedef HRESULT(WINAPI* PFN_Compile)(const void*, SIZE_T, const char*, const D3D_SHADER_MACRO*, ID3DInclude*, const char*, const char*, UINT, UINT,
	ID3DBlob**, ID3DBlob**);
typedef HRESULT(WINAPI* PFN_Reflect)(const void*, SIZE_T, REFIID, void**);
static PFN_Compile g_compile;
static PFN_Reflect g_reflect;
static std::string g_src;
static const GUID kIID_Reflection = { 0x8d536ca1, 0x0cca, 0x4956, { 0xa8, 0x37, 0x78, 0x69, 0x63, 0x75, 0x55, 0x84 } };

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

static ID3D11Device* g_dev;
static ID3D11DeviceContext* g_ctx;

// ---- Small maths -------------------------------------------------------------------------------

struct V3
{
	float x, y, z;
};
static V3 operator+(V3 a, V3 b) { return { a.x + b.x, a.y + b.y, a.z + b.z }; }
static V3 operator-(V3 a, V3 b) { return { a.x - b.x, a.y - b.y, a.z - b.z }; }
static V3 operator*(V3 a, float s) { return { a.x * s, a.y * s, a.z * s }; }
static float Dot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
static V3 Norm(V3 a) { return a * (1.0f / sqrtf(Dot(a, a))); }
static float Sat(float v) { return v < 0 ? 0 : v > 1 ? 1 : v; }

// ---- Half floats, targets ----------------------------------------------------------------------

static float HalfToFloat(uint16_t h)
{
	uint32_t s = (h >> 15) & 1, e = (h >> 10) & 31, m = h & 1023, f;
	if (e == 0)
		f = m ? 0 : s << 31;
	else if (e == 31)
		f = (s << 31) | 0x7F800000 | (m << 13);
	else
		f = (s << 31) | ((e + 112) << 23) | (m << 13);
	float r;
	memcpy(&r, &f, 4);
	if (e == 0 && m)
		r = (s ? -1.0f : 1.0f) * m / 16777216.0f;
	return r;
}

static uint16_t FloatToHalf(float v)
{
	uint32_t f;
	memcpy(&f, &v, 4);
	uint32_t s = (f >> 16) & 0x8000;
	int e = (int)((f >> 23) & 255) - 112;
	uint32_t m = f & 0x7FFFFF;
	if (e <= 0)
		return (uint16_t)s;
	if (e >= 31)
		return (uint16_t)(s | 0x7C00);
	return (uint16_t)(s | (e << 10) | ((m + 0x1000) >> 13));
}

struct Target
{
	ID3D11Texture2D* tex = nullptr;
	ID3D11RenderTargetView* rtv = nullptr;
	ID3D11ShaderResourceView* srv = nullptr;
	UINT w = 0, h = 0;
};

static Target MakeTarget(UINT w, UINT h, DXGI_FORMAT fmt, const void* data = nullptr, UINT pitch = 0, UINT levels = 1)
{
	Target t;
	t.w = w;
	t.h = h;
	D3D11_TEXTURE2D_DESC d = {};
	d.Width = w;
	d.Height = h;
	d.MipLevels = levels;
	d.ArraySize = 1;
	d.Format = fmt;
	d.SampleDesc.Count = 1;
	d.Usage = D3D11_USAGE_DEFAULT;
	d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
	d.MiscFlags = levels != 1 ? D3D11_RESOURCE_MISC_GENERATE_MIPS : 0;
	D3D11_SUBRESOURCE_DATA sd = { data, pitch, 0 };
	if (FAILED(g_dev->CreateTexture2D(&d, data ? &sd : nullptr, &t.tex)))
		printf("CreateTexture2D failed\n");
	g_dev->CreateRenderTargetView(t.tex, nullptr, &t.rtv);
	g_dev->CreateShaderResourceView(t.tex, nullptr, &t.srv);
	return t;
}

static void Free(Target& t)
{
	if (t.srv) t.srv->Release();
	if (t.rtv) t.rtv->Release();
	if (t.tex) t.tex->Release();
	t = Target();
}

static std::vector<float> Read(const Target& t, UINT level = 0)
{
	D3D11_TEXTURE2D_DESC d;
	t.tex->GetDesc(&d);
	const UINT mips = d.MipLevels;
	d.Width = t.w >> level;
	d.Height = t.h >> level;
	d.BindFlags = 0;
	d.MiscFlags = 0;
	d.MipLevels = 1;
	d.Usage = D3D11_USAGE_STAGING;
	d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	ID3D11Texture2D* st = nullptr;
	g_dev->CreateTexture2D(&d, nullptr, &st);
	g_ctx->CopySubresourceRegion(st, 0, 0, 0, 0, t.tex, D3D11CalcSubresource(level, 0, mips), nullptr);
	D3D11_MAPPED_SUBRESOURCE m;
	g_ctx->Map(st, 0, D3D11_MAP_READ, 0, &m);
	std::vector<float> out((size_t)d.Width * d.Height * 4);
	for (UINT y = 0; y < d.Height; y++)
	{
		const uint16_t* row = (const uint16_t*)((const uint8_t*)m.pData + (size_t)y * m.RowPitch);
		for (UINT x = 0; x < d.Width * 4; x++)
			out[(size_t)y * d.Width * 4 + x] = HalfToFloat(row[x]);
	}
	g_ctx->Unmap(st, 0);
	st->Release();
	return out;
}

// ---- Shaders -----------------------------------------------------------------------------------

// What the game's water vertex shader gives the pixel shader (VS 98842530), in PS_Water's input order.
static const char* kTestVs = R"(
cbuffer TestVS : register(b1)
{
	float4 t_View[3];  // world -> view rows (view z negative in front)
	float4 t_Proj;     // P00, P11, A, B
	float4 t_Eye;
};
struct TestOut
{
	float4 world  : TEXCOORD2;
	float4 tanX   : TEXCOORD3;
	float4 tanY   : TEXCOORD4;
	float4 normal : TEXCOORD5;
	float3 toEye  : TEXCOORD6;
	float3 shadow : TEXCOORD7;
	float4 pos    : SV_Position;
};
TestOut VS_TestWater(float3 p : POSITION)
{
	TestOut o;
	float4 w = float4(p, 1);
	float3 v = float3(dot(t_View[0], w), dot(t_View[1], w), dot(t_View[2], w));
	float depth = -v.z;
	o.pos = float4(t_Proj.x * v.x, t_Proj.y * v.y, t_Proj.z * depth + t_Proj.w, depth);
	o.world = float4(p, 1);
	o.tanX = float4(1, 0, 0, 0);
	o.tanY = float4(0, 1, 0, 0);
	o.normal = float4(0, 0, 1, 1);
	o.toEye = t_Eye.xyz - p;
	o.shadow = float3(p.xy * 0.01, 0); // inside the first cascade; the shadow map is all lit
	return o;
}
// The same for the layout without the shadow (WaterInNS): D3D11 matches the outputs to the inputs in order.
struct TestOutNS
{
	float4 world  : TEXCOORD2;
	float3 tanX   : TEXCOORD3;
	float3 tanY   : TEXCOORD4;
	float3 normal : TEXCOORD5;
	float3 toEye  : TEXCOORD6;
	float4 pos    : SV_Position;
};
TestOutNS VS_TestWaterNS(float3 p : POSITION)
{
	TestOut w = VS_TestWater(p);
	TestOutNS o;
	o.world = w.world;
	o.tanX = w.tanX.xyz;
	o.tanY = w.tanY.xyz;
	o.normal = w.normal.xyz;
	o.toEye = w.toEye;
	o.pos = w.pos;
	return o;
}
float4 VS_Full(float4 p : POSITION) : SV_Position { return p; }
)";

// define: WATER_SSR_EVEN, the screen-space reflections' steps the same for every pixel (no noise), or
// WATER_ONE_PASS, PS_Water makes them itself.
static ID3DBlob* Compile(const char* entry, const char* profile, const char* define = nullptr)
{
	const D3D_SHADER_MACRO defs[] = { { "WATER_D3D11", "1" }, { define, "1" }, { nullptr, nullptr } };
	ID3DBlob *code = nullptr, *err = nullptr;
	HRESULT hr = g_compile(g_src.data(), g_src.size(), "water.hlsl", defs, nullptr, entry, profile,
		D3DCOMPILE_ENABLE_BACKWARDS_COMPATIBILITY | D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &err);
	if (FAILED(hr))
		printf("%s: compile failed: %s\n", entry, err ? (const char*)err->GetBufferPointer() : "?");
	return code;
}

struct Pass
{
	ID3D11PixelShader* ps = nullptr;
	std::vector<uint8_t> cb;
	std::vector<std::pair<std::string, UINT>> vars, textures, samplers;
};

static bool MakePass(Pass& p, const char* entry, const char* define = nullptr)
{
	ID3DBlob* code = Compile(entry, "ps_4_0", define);
	if (!code)
		return false;
	g_dev->CreatePixelShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &p.ps);
	ID3D11ShaderReflection* r = nullptr;
	g_reflect(code->GetBufferPointer(), code->GetBufferSize(), kIID_Reflection, (void**)&r);
	D3D11_SHADER_DESC sd = {};
	r->GetDesc(&sd);
	for (UINT i = 0; i < sd.BoundResources; i++)
	{
		D3D11_SHADER_INPUT_BIND_DESC b = {};
		r->GetResourceBindingDesc(i, &b);
		if (b.Type == D3D_SIT_TEXTURE)
			p.textures.push_back({ b.Name, b.BindPoint });
		if (b.Type == D3D_SIT_SAMPLER)
			p.samplers.push_back({ b.Name, b.BindPoint });
	}
	ID3D11ShaderReflectionConstantBuffer* cb = r->GetConstantBufferByName("$Globals");
	D3D11_SHADER_BUFFER_DESC bd = {};
	if (cb && SUCCEEDED(cb->GetDesc(&bd)))
	{
		p.cb.assign((bd.Size + 15) & ~15u, 0);
		for (UINT i = 0; i < bd.Variables; i++)
		{
			D3D11_SHADER_VARIABLE_DESC vd = {};
			cb->GetVariableByIndex(i)->GetDesc(&vd);
			p.vars.push_back({ vd.Name, vd.StartOffset });
		}
	}
	r->Release();
	code->Release();
	return true;
}

// Sets `n` float4 registers of a constant (an array or a matrix's rows) by name; unused ones are
// compiled out and ignored.
static void Set(Pass& p, const char* name, const float* v, int n = 1)
{
	for (auto& x : p.vars)
		if (x.first == name)
			for (int i = 0; i < n && x.second + 16 * (i + 1) <= p.cb.size(); i++)
				memcpy(&p.cb[x.second + 16 * i], v + 4 * i, 16);
}
static void Set4(Pass& p, const char* name, float a, float b, float c, float d)
{
	const float v[4] = { a, b, c, d };
	Set(p, name, v);
}

static ID3D11Buffer* Upload(const void* data, size_t size)
{
	ID3D11Buffer* cb = nullptr;
	D3D11_BUFFER_DESC cbd = { (UINT)((size + 15) & ~15u), D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0 };
	std::vector<uint8_t> padded(cbd.ByteWidth, 0);
	memcpy(padded.data(), data, size);
	D3D11_SUBRESOURCE_DATA cd = { padded.data(), 0, 0 };
	g_dev->CreateBuffer(&cbd, &cd, &cb);
	return cb;
}

static ID3D11SamplerState *g_point, *g_linearClamp, *g_wrapAniso, *g_wrapPoint, *g_wrapLinear;
static void WritePng(const char* path, const std::vector<uint8_t>& rgb, UINT w, UINT h);

static bool g_ssrLinear = false; // the reflections' target is a smaller one: filtered
static void BindResources(Pass& p, const std::vector<std::pair<const char*, ID3D11ShaderResourceView*>>& srvs)
{
	ID3D11ShaderResourceView* none[16] = {};
	g_ctx->PSSetShaderResources(0, 16, none);
	for (auto& t : p.textures)
		for (auto& s : srvs)
			if (t.first == s.first)
				g_ctx->PSSetShaderResources(t.second, 1, &s.second);
	for (auto& s : p.samplers)
	{
		// As the plugin sets them: wave tiles wrapped and filtered with mipmaps, the scene copy and the
		// caustics on it linear, the game's reflection linear, the screen-space ones, depths and the shadow
		// map point.
		ID3D11SamplerState* st = g_point;
		if (s.first == "s_WaveA" || s.first == "s_WaveB" || s.first == "s_Caustics")
			st = g_wrapAniso;
		else if (s.first == "s_CausticSource")
			st = g_wrapLinear; // one level at a time: the next isn't made yet (0 x whatever is there can be NaN)
		else if (s.first == "s_Scene" || s.first == "s_BedLight" || s.first == "s_CausticLight" || s.first == "s_Reflection" || s.first == "s_Cloud" || s.first == "s_Lightmap")
			st = g_linearClamp;
		if (s.first == "s_Ssr" && g_ssrLinear)
			st = g_linearClamp;
		g_ctx->PSSetSamplers(s.second, 1, &st);
	}
}

// ---- PS_Waves ----------------------------------------------------------------------------------

static ID3D11VertexShader* g_vsFull;
static ID3D11InputLayout* g_layoutFull;
static ID3D11Buffer* g_vbFull;
static Pass g_preRelief, g_preReliefSsr, g_preCausticsLow;
static Pass g_waves, g_water, g_waterOnePass, g_splat, g_filter, g_preCaustics, g_preSsr, g_preSsrEven, g_preSsrLow, g_prePass;

// As water.cpp's DrawTile: every mip level drawn by PS_Waves from the waves filtered for it.
static void DrawWaves(const Target& out, const Tile& t, double time)
{
	D3D11_TEXTURE2D_DESC td;
	out.tex->GetDesc(&td);
	for (UINT l = 0; l < td.MipLevels; l++)
	{
		float c0[4], c[kWaves][4];
		LevelConstants(t, (int)l, time, c0, c);
		Set(g_waves, "c_WaveParams", c0);
		Set(g_waves, "c_Waves", c[0], kWaves);
		ID3D11Buffer* cb = Upload(g_waves.cb.data(), g_waves.cb.size());
		ID3D11RenderTargetView* rtv = nullptr;
		D3D11_RENDER_TARGET_VIEW_DESC rd = {};
		rd.Format = td.Format;
		rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
		rd.Texture2D.MipSlice = l;
		g_dev->CreateRenderTargetView(out.tex, &rd, &rtv);
		g_ctx->OMSetRenderTargets(1, &rtv, nullptr);
		D3D11_VIEWPORT vp = { 0, 0, (float)(kTileSize >> l), (float)(kTileSize >> l), 0, 1 };
		g_ctx->RSSetViewports(1, &vp);
		g_ctx->PSSetShader(g_waves.ps, nullptr, 0);
		g_ctx->PSSetConstantBuffers(0, 1, &cb);
		UINT stride = 16, offset = 0;
		g_ctx->IASetVertexBuffers(0, 1, &g_vbFull, &stride, &offset);
		g_ctx->IASetInputLayout(g_layoutFull);
		g_ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		g_ctx->VSSetShader(g_vsFull, nullptr, 0);
		g_ctx->Draw(3, 0);
		g_ctx->OMSetRenderTargets(0, nullptr, nullptr); // else D3D11 unbinds the tile where PS_Water reads it
		rtv->Release();
		cb->Release();
		// Investigation (WATER_POINTMIPS): the levels as point samples of the one above instead, what a
		// StretchRect that doesn't filter makes.
		if (l == 0 && getenv("WATER_BOXMIPS")) // ... or a 2x2 box down the levels (a StretchRect that filters)
		{
			g_ctx->GenerateMips(out.srv);
			break;
		}
		if (l > 0 && getenv("WATER_POINTMIPS"))
		{
			Target t2 = out;
			t2.w = t2.h = kTileSize;
			std::vector<float> above = Read(t2, l - 1);
			const UINT n = kTileSize >> l;
			std::vector<uint16_t> lv((size_t)n * n * 4);
			for (UINT y = 0; y < n; y++)
				for (UINT x = 0; x < n; x++)
					for (int k = 0; k < 4; k++)
						lv[((size_t)y * n + x) * 4 + k] = FloatToHalf(above[((size_t)(2 * y) * (2 * n) + 2 * x) * 4 + k]);
			g_ctx->UpdateSubresource(out.tex, D3D11CalcSubresource(l, 0, td.MipLevels), nullptr, lv.data(), n * 8, 0);
		}
	}
}

// As water.cpp's MakeCaustics: the slopes, the grid of light onto four depths, the mip levels.
static Target MakeCaustics(float waveSize, float wind, double time, float strength, int divisor = 1)
{
	const int grid = kCausticGrid / divisor, margin = kCausticMargin / divisor, pixels = kCausticSize / divisor, levels = CausticLevels(divisor);
	Tile a, b, fitted;
	BuildTiles(waveSize, wind, a, b);
	BuildCausticTile(a, b, fitted);
	static ID3D11VertexShader* vs = nullptr;
	static ID3D11InputLayout* layout = nullptr;
	static ID3D11Buffer *vb = nullptr, *ib = nullptr;
	const UINT side = kCausticChunk + 1;
	if (!vs)
	{
		ID3DBlob* code = Compile("VS_CausticsSplat", "vs_4_0");
		g_dev->CreateVertexShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &vs);
		D3D11_INPUT_ELEMENT_DESC el = { "POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0 };
		g_dev->CreateInputLayout(&el, 1, code->GetBufferPointer(), code->GetBufferSize(), &layout);
		code->Release();
		std::vector<float> v;
		std::vector<uint16_t> ix;
		for (UINT y = 0; y < side; y++)
			for (UINT x = 0; x < side; x++)
				v.push_back((float)x), v.push_back((float)y);
		for (UINT y = 0; y + 1 < side; y++)
			for (UINT x = 0; x + 1 < side; x++)
				for (UINT k : { y * side + x, y * side + x + 1, (y + 1) * side + x, (y + 1) * side + x, y * side + x + 1, (y + 1) * side + x + 1 })
					ix.push_back((uint16_t)k);
		D3D11_BUFFER_DESC bd = { (UINT)(v.size() * 4), D3D11_USAGE_DEFAULT, D3D11_BIND_VERTEX_BUFFER, 0, 0, 0 };
		D3D11_SUBRESOURCE_DATA sd = { v.data(), 0, 0 };
		g_dev->CreateBuffer(&bd, &sd, &vb);
		bd.ByteWidth = (UINT)(ix.size() * 2);
		bd.BindFlags = D3D11_BIND_INDEX_BUFFER;
		sd.pSysMem = ix.data();
		g_dev->CreateBuffer(&bd, &sd, &ib);
	}
	const auto addBlend = [](UINT8 mask) {
		D3D11_BLEND_DESC bd = {};
		auto& r = bd.RenderTarget[0];
		r.BlendEnable = TRUE;
		r.SrcBlend = r.DestBlend = r.SrcBlendAlpha = r.DestBlendAlpha = D3D11_BLEND_ONE;
		r.BlendOp = r.BlendOpAlpha = D3D11_BLEND_OP_ADD;
		r.RenderTargetWriteMask = mask;
		ID3D11BlendState* b = nullptr;
		g_dev->CreateBlendState(&bd, &b);
		return b;
	};
	const auto target = [](const Target& t, UINT level) {
		ID3D11RenderTargetView* rtv = nullptr;
		D3D11_RENDER_TARGET_VIEW_DESC rd = {};
		rd.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
		rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
		rd.Texture2D.MipSlice = level;
		g_dev->CreateRenderTargetView(t.tex, &rd, &rtv);
		g_ctx->OMSetRenderTargets(1, &rtv, nullptr);
		D3D11_VIEWPORT vp = { 0, 0, (float)(t.w >> level), (float)(t.h >> level), 0, 1 };
		g_ctx->RSSetViewports(1, &vp);
		rtv->Release();
	};
	const auto full = [](Pass& p) {
		ID3D11Buffer* cb = Upload(p.cb.data(), p.cb.size());
		g_ctx->PSSetShader(p.ps, nullptr, 0);
		g_ctx->PSSetConstantBuffers(0, 1, &cb);
		UINT stride = 16, offset = 0;
		g_ctx->IASetVertexBuffers(0, 1, &g_vbFull, &stride, &offset);
		g_ctx->IASetInputLayout(g_layoutFull);
		g_ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		g_ctx->VSSetShader(g_vsFull, nullptr, 0);
		g_ctx->Draw(3, 0);
		cb->Release();
	};
	const DXGI_FORMAT fmt = DXGI_FORMAT_R16G16B16A16_FLOAT;
	Target slopes = MakeTarget(grid, grid, fmt), scratch = MakeTarget(pixels, pixels, fmt, nullptr, 0, levels),
		   out = MakeTarget(pixels, pixels, fmt, nullptr, 0, levels);
	const float black[4] = {};
	g_ctx->ClearRenderTargetView(slopes.rtv, black);
	g_ctx->ClearRenderTargetView(scratch.rtv, black);
	ID3D11BlendState* add = addBlend(0xF);
	target(slopes, 0);
	g_ctx->OMSetBlendState(add, nullptr, 0xFFFFFFFF);
	for (const Tile* t : { &a, &fitted })
	{
		float c0[4], c[kWaves][4];
		CausticWaveConstants(*t, time, c0, c, divisor);
		Set(g_waves, "c_WaveParams", c0);
		Set(g_waves, "c_Waves", c[0], kWaves);
		full(g_waves);
	}
	add->Release();
	D3D11_RASTERIZER_DESC rd = {};
	rd.FillMode = D3D11_FILL_SOLID;
	rd.CullMode = D3D11_CULL_NONE;
	ID3D11RasterizerState* rs = nullptr;
	g_dev->CreateRasterizerState(&rd, &rs);
	g_ctx->RSSetState(rs);
	target(scratch, 0);
	float depth = kCausticDepth0;
	for (int k = 0; k < kCausticDepths; k++, depth *= kCausticRatio)
	{
		ID3D11BlendState* one = addBlend((UINT8)(1 << k));
		g_ctx->OMSetBlendState(one, nullptr, 0xFFFFFFFF);
		for (int y = -margin; y < grid + margin; y += kCausticChunk)
			for (int x = -margin; x < grid + margin; x += kCausticChunk)
			{
				// The vertex shader's $Globals: c_Splat and c_SplatSize where the pixel shader's reflection has them.
				Set4(g_splat, "c_Splat", (float)x, (float)y, 1.0f / (float)grid, kCausticBend * depth * strength / kTileA);
				Set4(g_splat, "c_SplatSize", (float)pixels, 0, 0, 0);
				ID3D11Buffer* cb = Upload(g_splat.cb.data(), g_splat.cb.size());
				g_ctx->VSSetShader(vs, nullptr, 0);
				g_ctx->VSSetConstantBuffers(0, 1, &cb);
				g_ctx->VSSetShaderResources(0, 1, &slopes.srv);
				ID3D11SamplerState* st = g_wrapPoint;
				g_ctx->VSSetSamplers(0, 1, &st);
				g_ctx->PSSetShader(g_splat.ps, nullptr, 0);
				g_ctx->PSSetConstantBuffers(0, 1, &cb);
				UINT stride = 8, offset = 0;
				g_ctx->IASetVertexBuffers(0, 1, &vb, &stride, &offset);
				g_ctx->IASetIndexBuffer(ib, DXGI_FORMAT_R16_UINT, 0);
				g_ctx->IASetInputLayout(layout);
				g_ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
				g_ctx->DrawIndexed(6 * kCausticChunk * kCausticChunk, 0, 0);
				cb->Release();
			}
		one->Release();
	}
	g_ctx->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
	g_ctx->RSSetState(nullptr);
	rs->Release();
	for (UINT l = 0; l < (UINT)levels; l++)
	{
		const float src = (float)(pixels >> (l ? l - 1 : 0));
		Set4(g_filter, "c_CausticsFilter", 1.0f / (float)(pixels >> l), (l ? 0.75f : 0.5f) / src, l ? (float)(l - 1) : 0.0f, l ? 0.0f : kCausticSunBlur / (float)kCausticSize);
		target(l ? scratch : out, l);
		BindResources(g_filter, { { "s_CausticSource", (l ? out : scratch).srv } });
		full(g_filter);
		g_ctx->OMSetRenderTargets(0, nullptr, nullptr);
		if (l)
			g_ctx->CopySubresourceRegion(out.tex, l, 0, 0, 0, scratch.tex, l, nullptr);
	}
	Free(slopes);
	Free(scratch);
	return out;
}

// The pattern against light traced on the CPU: 1024 x 1024 rays through the waves (summed at each
// ray, not read from a texture), counted where they land, on 64 x 64 squares.
static void TestCaustics(int divisor)
{
	printf("== caustics: the pattern at 1/%d of the resolution against light traced through the waves\n", divisor);
	const double time = 1.0;
	Target t = MakeCaustics(1.0f, 45.0f, time, 1.0f, divisor);
	std::vector<float> full = Read(t), top = Read(t, CausticLevels(divisor) - 1);
	const int size = kCausticSize / divisor, block = 16 / divisor, M = size / block, R = 1024;
	// The pattern on the same squares (not a mip level: those are filtered wider).
	std::vector<float> img((size_t)M * M * 4, 0);
	for (int y = 0; y < size; y++)
		for (int x = 0; x < size; x++)
			for (int k = 0; k < 4; k++)
				img[((size_t)(y / block) * M + x / block) * 4 + k] += full[((size_t)y * size + x) * 4 + k] / (float)(block * block);
	Tile a, b, fitted;
	BuildTiles(1.0f, 45.0f, a, b);
	BuildCausticTile(a, b, fitted);
	double worstSlope = 0; // tile B's waves keep their slopes on the bigger tile
	for (int i = 0; i < kWaves; i++)
	{
		const Wave &w = b.waves[i], &f = fitted.waves[i];
		const double was = w.amp * hypot(w.kx, w.ky) / b.size, is = f.amp * hypot(f.kx, f.ky) / fitted.size;
		worstSlope = fmax(worstSlope, fabs(is / was - 1));
		CHECK(fabs(f.kx / 6.2831853 - round(f.kx / 6.2831853)) < 1e-3 && fabs(f.ky / 6.2831853 - round(f.ky / 6.2831853)) < 1e-3, "fitted wave %d doesn't tile", i);
	}
	CHECK(worstSlope < 1e-3, "a fitted wave's slope is off by %.4f", worstSlope);
	float cons[2][kWaves][4], c0[4];
	CausticWaveConstants(a, time, c0, cons[0]);
	CausticWaveConstants(fitted, time, c0, cons[1]);
	std::vector<float> land((size_t)M * M * kCausticDepths, 0);
	for (int y = 0; y < R; y++)
		for (int x = 0; x < R; x++)
		{
			const float u = (x + 0.5f) / R, v = (y + 0.5f) / R;
			float sx = 0, sy = 0;
			for (auto& set : cons)
				for (auto& w : set)
				{
					const float c = w[2] * cosf(w[0] * u + w[1] * v + w[3]) / kTileA;
					sx += c * w[0];
					sy += c * w[1];
				}
			float depth = kCausticDepth0;
			for (int k = 0; k < kCausticDepths; k++, depth *= kCausticRatio)
			{
				const float s = kCausticBend * depth / kTileA;
				// Shared between the four nearest of R x R cells: whole rays counted in the squares are noisy.
				const float fx = (u + s * sx) * R - 0.5f, fy = (v + s * sy) * R - 0.5f, wx = fx - floorf(fx), wy = fy - floorf(fy);
				for (int j = 0; j < 4; j++)
				{
					const int px = (((int)floorf(fx) + (j & 1)) & (R - 1)) * M / R, py = (((int)floorf(fy) + (j >> 1)) & (R - 1)) * M / R;
					land[((size_t)py * M + px) * kCausticDepths + k] += (j & 1 ? wx : 1 - wx) * (j >> 1 ? wy : 1 - wy) * M * M / ((float)R * R);
				}
			}
		}
	float depth = kCausticDepth0;
	for (int k = 0; k < kCausticDepths; k++, depth *= kCausticRatio)
	{
		double mean = 0, var = 0, peak = 0;
		for (size_t i = k; i < full.size(); i += 4)
			mean += full[i], var += (double)full[i] * full[i], peak = fmax(peak, full[i]);
		mean /= full.size() / 4;
		var = var / (full.size() / 4) - mean * mean;
		// Correlation on the coarse squares.
		double ga = 0, gb = 0, aa = 0, bb = 0, ab = 0;
		const int n = M * M;
		for (int i = 0; i < n; i++)
			ga += img[i * 4 + k] / n, gb += land[i * kCausticDepths + k] / n;
		for (int i = 0; i < n; i++)
		{
			const double p = img[i * 4 + k] - ga, q = land[i * kCausticDepths + k] - gb;
			aa += p * p, bb += q * q, ab += p * q;
		}
		const double corr = ab / sqrt(aa * bb);
		printf("  %.2f m: mean %.4f, contrast (RMS) %.2f, brightest %.1f; against the traced light: correlation %.3f; 1x1 level %.4f\n", depth, mean,
			sqrt(var), peak, corr, top[k]);
		CHECK(fabs(mean - 1) < 0.02 && fabs(top[k] - 1) < 0.02, "the pattern gains or loses light at %.2f m (mean %.4f)", depth, mean);
		CHECK(corr > (divisor == 2 ? 0.95 : 0.98), "the pattern at %.2f m isn't the traced light's (correlation %.3f)", depth, corr);
		CHECK(var > (divisor == 2 ? 0.005 : 0.01), "no pattern at %.2f m", depth);
	}
	if (divisor > 1)
	{
		Free(t);
		return;
	}
	std::vector<uint8_t> rgb((size_t)kCausticSize * kCausticSize * 3);
	for (int y = 0; y < kCausticSize; y++)
		for (int x = 0; x < kCausticSize; x++)
		{
			const int k = (y >= kCausticSize / 2 ? 2 : 0) + (x >= kCausticSize / 2 ? 1 : 0); // a quarter of each depth
			const float v = Sat(full[((size_t)y * kCausticSize + x) * 4 + k] / 4);
			for (int c = 0; c < 3; c++)
				rgb[((size_t)y * kCausticSize + x) * 3 + c] = (uint8_t)(powf(v, 1 / 2.2f) * 255 + 0.5f);
		}
	WritePng("water_warp_caustics_pattern.png", rgb, kCausticSize, kCausticSize);
	Free(t);
}

static void TestWaves()
{
	printf("== PS_Waves: a tile against the CPU sum\n");
	Tile t;
	t.size = 8.0f;
	const int cycles[4][2] = { { 1, 0 }, { 3, -2 }, { -5, 7 }, { 12, 9 } };
	for (int i = 0; i < 4; i++)
	{
		t.waves[i].kx = 6.2831853f * cycles[i][0];
		t.waves[i].ky = 6.2831853f * cycles[i][1];
		t.waves[i].amp = 0.05f / (i + 1);
		t.waves[i].omega = 1.0 + i;
		t.waves[i].phase0 = 0.7 * i;
	}
	Target tile = MakeTarget(kTileSize, kTileSize, DXGI_FORMAT_R16G16B16A16_FLOAT, nullptr, 0, kTileLevels);
	const double time = 3.3;
	DrawWaves(tile, t, time);
	std::vector<float> img = Read(tile);
	double worstH = 0, worstS = 0, worstS2 = 0;
	for (int y = 0; y < (int)kTileSize; y += 7)
		for (int x = 0; x < (int)kTileSize; x += 5)
		{
			double u = (x + 0.5) / kTileSize, v = (y + 0.5) / kTileSize;
			double h = 0, sx = 0, sy = 0;
			for (int i = 0; i < 4; i++)
			{
				const Wave& w = t.waves[i];
				double arg = w.kx * u + w.ky * v + WavePhase(w, time);
				h += w.amp * sin(arg);
				sx += w.amp * cos(arg) * w.kx / t.size;
				sy += w.amp * cos(arg) * w.ky / t.size;
			}
			const float* p = &img[((size_t)y * kTileSize + x) * 4];
			worstH = fmax(worstH, fabs(p[2] - h));
			worstS = fmax(worstS, fmax(fabs(p[0] - sx), fabs(p[1] - sy)));
			worstS2 = fmax(worstS2, fabs(p[3] - (sx * sx + sy * sy)));
		}
	printf("  worst error: height %.5f m, slope %.5f, squared slope %.5f\n", worstH, worstS, worstS2);
	CHECK(worstH < 2e-3 && worstS < 4e-3 && worstS2 < 4e-3, "the tile doesn't match the sum of its waves");

	// The mip levels: each drawn from the waves filtered for it. Every level's mean squared slope is
	// the tile's (the filter moves slope into variance, never loses it); the coarsest levels hold no
	// pattern, and don't change as the waves run (they're used along the far edges of the water).
	double total = 0;
	for (int i = 0; i < kWaves; i++)
	{
		const Wave& w = t.waves[i];
		const double s = w.amp * sqrt((double)w.kx * w.kx + (double)w.ky * w.ky) / t.size;
		total += 0.5 * s * s;
	}
	std::vector<float> topA = Read(tile, kTileLevels - 1);
	DrawWaves(tile, t, time + 0.37);
	std::vector<float> topB = Read(tile, kTileLevels - 1);
	double worstMean = 0, worstLevelVar = 0;
	for (UINT l = 0; l < (UINT)kTileLevels; l++)
	{
		std::vector<float> lv = Read(tile, l);
		const size_t n = lv.size() / 4;
		double mx = 0, my = 0, s2 = 0;
		for (size_t k = 0; k < n; k++)
		{
			mx += lv[k * 4];
			my += lv[k * 4 + 1];
			s2 += lv[k * 4 + 3];
		}
		mx /= n;
		my /= n;
		s2 /= n;
		worstMean = fmax(worstMean, fmax(fabs(mx), fabs(my)));
		worstLevelVar = fmax(worstLevelVar, fabs(s2 / total - 1.0));
	}
	const double topSlope = fmax(fmax(fabs(topA[0]), fabs(topA[1])), fmax(fabs(topB[0]), fabs(topB[1])));
	printf("  mip levels: mean slope at most %.5f; mean squared slope within %.1f%% of the tile's (%.5f); 1x1 level slope %.5f, "
		   "variance %.5f then %.5f\n",
		worstMean, worstLevelVar * 100.0, total, topSlope, topA[3], topB[3]);
	CHECK(worstMean < 2e-3, "a mip level's mean slope is %.5f (should be flat on average)", worstMean);
	CHECK(worstLevelVar < 0.05, "a mip level's mean squared slope is %.1f%% off the tile's", worstLevelVar * 100.0);
	CHECK(topSlope < 1e-3 && fabs(topA[3] - topB[3]) < 1e-3 * total, "the coarsest level isn't flat and steady (slope %.5f)", topSlope);
	Free(tile);
}

// ---- The canal ---------------------------------------------------------------------------------

static V3 g_eye = { 0, -6, 2.5f };
static V3 g_right, g_up, g_fwd;

// The camera looking along +y, pitched down; zoom scales the projection (1 = 90 degrees across).
static void SetCamera(V3 eye = { 0, -6, 2.5f }, float pitchDeg = -18.0f, float zoom = 1.0f)
{
	g_eye = eye;
	const float pitch = pitchDeg * 3.14159265f / 180.0f;
	g_fwd = { 0, cosf(pitch), sinf(pitch) };
	g_right = { 1, 0, 0 };
	g_up = { 0, -sinf(pitch), cosf(pitch) }; // right x forward... up = cross(right, fwd)
	g_p00 = zoom;
	g_p11 = zoom * (float)W / H;
}

static float FloorZ(float x) { return -(1.6f + 0.375f * x); } // 0.1 m deep at x = -4, 3.1 m at x = 4

// The ray through a pixel centre: dir has view depth 1 per unit t.
static V3 PixelDir(float px, float py)
{
	float nx = (px + 0.5f) / W * 2 - 1, ny = 1 - (py + 0.5f) / H * 2;
	return g_right * (nx / g_p00) + g_up * (ny / g_p11) + g_fwd;
}

struct Hit
{
	float t = 1e30f;
	V3 colour = { 0.5f, 0.65f, 0.9f }; // sky
};

static void Try(Hit& h, float t, V3 c)
{
	if (t > 1e-4f && t < h.t)
	{
		h.t = t;
		h.colour = c;
	}
}

static bool g_farWall = true;
static float g_farY = 30; // where the far wall stands
static bool g_farNoDepth = false; // the far wall drawn without depth (z/w 1, as the sky): distant scenery in game

static float g_waveSize = 1.0f, g_windDir = 45.0f; // the tiles (water.cpp: the menu's wave size and wind direction)
static bool g_lagoon = false; // an open lagoon instead of the canal: water out to kLagoon m over a flat bed 20 m down
static float kLagoon = 1900.0f;
static float g_bedDepth = 20.0f, g_bedEnd = 1e30f; // the lagoon's bed: how deep, and where it ends (sky beyond)
static bool g_underSet = false; // below the horizon with nothing there: this colour instead of the sky (the
static V3 g_under = {};
static float g_domeBottom = 0; // ...up to this sine of the elevation (the sky dome may end above eye level)         // game's lagoon shows the sky dome's bottom or the cleared target there)
static float g_railH = 0; // > 0: a thin rail across the canal at g_railY, from g_railZ up, this tall (green)
static float g_railY = 15, g_railZ = 0.6f;
static bool g_step = false; // a step along the left wall: 10 cm under the water, x to -1.5, y 0-6
static bool g_riseSet = false; // the far water a second plane from y = g_riseY, g_riseZ m up at the far edge
static float g_riseY = 0, g_riseZ = 0;

static Hit CastScene(V3 o, V3 d)
{
	Hit h;
	if (g_lagoon)
	{
		if (d.z < -1e-6f)
		{
			float t = -(o.z + g_bedDepth) / d.z;
			V3 p = o + d * t;
			bool check = ((int)floorf(p.x * 0.5f) + (int)floorf(p.y * 0.5f)) & 1;
			if (p.y < g_bedEnd)
				Try(h, t, check ? V3{ 0.45f, 0.40f, 0.30f } : V3{ 0.25f, 0.22f, 0.16f });
		}
		if (g_underSet && h.t >= 1e29f && d.z / sqrtf(d.x * d.x + d.y * d.y + d.z * d.z) < g_domeBottom)
			h.colour = g_under;
		return h;
	}
	// Sloping floor: z + 0.375 x + 1.6 = 0.
	{
		float den = d.z + 0.375f * d.x;
		if (fabsf(den) > 1e-6f)
		{
			float t = -(o.z + 0.375f * o.x + 1.6f) / den;
			V3 p = o + d * t;
			if (p.x >= -4 && p.x <= 4 && p.y < 30)
			{
				bool check = ((int)floorf(p.x * 2) + (int)floorf(p.y * 2)) & 1;
				Try(h, t, check ? V3{ 0.45f, 0.40f, 0.30f } : V3{ 0.25f, 0.22f, 0.16f });
			}
		}
	}
	// Walls x = -4 and x = 4, from the floor up to 1.5 m.
	for (float wx : { -4.0f, 4.0f })
		if (fabsf(d.x) > 1e-6f)
		{
			float t = (wx - o.x) / d.x;
			V3 p = o + d * t;
			if (p.z >= FloorZ(wx) && p.z <= 1.5f && p.y < 30)
			{
				bool course = ((int)floorf(p.z * 4)) & 1;
				Try(h, t, course ? V3{ 0.55f, 0.48f, 0.40f } : V3{ 0.45f, 0.40f, 0.34f });
			}
		}
	// The rail: only its face towards the camera (the depth buffer sees no more).
	if (g_railH > 0 && d.y > 1e-6f)
	{
		float t = (g_railY - o.y) / d.y;
		V3 p = o + d * t;
		if (fabsf(p.x) <= 4 && p.z >= g_railZ && p.z <= g_railZ + g_railH)
			Try(h, t, V3{ 0.1f, 0.9f, 0.2f });
	}
	// The far wall.
	if (g_farWall && d.y > 1e-6f)
		Try(h, (g_farY - o.y) / d.y, g_farY > 30 ? V3{ 0.9f, 0.5f, 0.1f } : V3{ 0.6f, 0.6f, 0.65f } /* orange when far: told apart from the sky */);
	// The post: a box (slab test); red above the water, dark blue below. The step: another.
	for (int box = 0; box < (g_step ? 2 : 1); box++)
	{
		const V3 lo = box ? V3{ -4.0f, 0.0f, -5.0f } : V3{ 0.5f, 3.0f, -5.0f }, hi = box ? V3{ -1.5f, 6.0f, -0.1f } : V3{ 0.9f, 3.4f, 1.5f };
		float t0 = -1e30f, t1 = 1e30f;
		const float os[3] = { o.x, o.y, o.z }, ds[3] = { d.x, d.y, d.z }, ls[3] = { lo.x, lo.y, lo.z }, hs[3] = { hi.x, hi.y, hi.z };
		bool miss = false;
		for (int a = 0; a < 3; a++)
		{
			if (fabsf(ds[a]) < 1e-9f)
			{
				if (os[a] < ls[a] || os[a] > hs[a])
					miss = true;
				continue;
			}
			float ta = (ls[a] - os[a]) / ds[a], tb = (hs[a] - os[a]) / ds[a];
			if (ta > tb)
				std::swap(ta, tb);
			t0 = fmaxf(t0, ta);
			t1 = fminf(t1, tb);
		}
		if (!miss && t0 <= t1)
		{
			V3 p = o + d * t0;
			Try(h, t0, box ? (((int)floorf(p.x * 4) + (int)floorf(p.y * 4)) & 1 ? V3{ 0.55f, 0.5f, 0.45f } : V3{ 0.4f, 0.36f, 0.32f }) :
				p.z >= 0   ? V3{ 0.9f, 0.1f, 0.1f }
						   : V3{ 0.1f, 0.15f, 0.5f });
		}
	}
	return h;
}

// Where the ray meets the water (z = 0 between the walls), or a huge t.
static float CastWater(V3 o, V3 d)
{
	if (d.z >= -1e-6f)
		return 1e30f;
	float t = -o.z / d.z;
	V3 p = o + d * t;
	if (g_lagoon)
		return fabsf(p.x) <= kLagoon && p.y >= -3 && p.y <= kLagoon ? t : 1e30f;
	return p.x >= -4 && p.x <= 4 && p.y >= -3 && p.y <= 30 ? t : 1e30f;
}

static float ZwOf(float depth) { return depth >= 1e29f ? 1.0f : kA + kB / depth; }

struct Settings
{
	float strength = 1, clarity = 2.5f, refraction = 1, reflDistort = 1, glints = 1, foam = 0.3f;
	int debug = 0;
	bool stripes = false; // the planar reflection in stripes instead of one sky colour (shows how the waves bend it)
	bool farWall = true;  // the wall at y = 30 (without it the sky shows at the top)
	float light = 1;      // scales the sun, the ambient, the scene and the planar reflection (night)
	float night = 0;      // night brightness
	float nightRefl = 0;  // night reflections
	float tint[3] = { 1, 1, 1 };
	float waveDepth = 0;  // the relief (water.cpp: 1 as shipped; most checks here are of the flat surface's)
	float rippleDepth = 0; // tile B's share in it
	float ssr = 0;        // > 0: screen-space reflections at that strength
	int causticsDivisor = 1; // their resolution: the pattern's and the screen's over this
	int ssrDivisor = 1;   // ... at the screen's resolution over this
	bool ssrEven = false; // ... with its steps the same for every pixel (WATER_SSR_EVEN)
	float frameOffset = 0; // c_Frame.x: the SSR noise's per-frame offset (water.cpp: core::Scene_NoiseOffset)
	float waveFresnel = 1; // the reference below is physical
	float reflStrength = 1;
	bool onePass = false; // PS_Water makes the reflections itself (WATER_ONE_PASS)
	bool nanTargets = false; // the pre-pass's targets hold NaN where it doesn't write them, and stay bound
	float caustics = 0;   // their strength
	bool lit = true;      // false: all in the sun's shadow
	bool halfShade = false; // the sun's shadow over half the canal: shadow space x < 0
	float shadeCaustics = 0; // the caustics' strength out of the sun
	V3 sun = Norm({ 0.3f, -0.5f, 0.8f }); // behind the camera, high: no glint in view
};

struct Frame
{
	std::vector<float> scene, out; // RGBA
	std::vector<float> waterT;     // water hit depth per pixel (1e30: none visible)
	std::vector<float> light, ssr; // the pre-pass's targets
};

static const float kWaterColor[4] = { 0.06666667f, 0.08627451f, 0.07058824f, 0 };
static const float kDiffuseLighting[4] = { 0.5843138f, 0.8f, 0.8392157f, 0 };
static const float kAmbient[6][4] = { { 0.3741289f, 0.436631f, 0.4454252f, 1 }, { 0.5254998f, 0.5492257f, 0.5259917f, 1 },
	{ 0.4063421f, 0.4350551f, 0.4311225f, 1 }, { 0.5349203f, 0.5882492f, 0.6041878f, 1 }, { 0.5583579f, 0.7115781f, 0.7459552f, 1 },
	{ 0.5092804f, 0.5567335f, 0.5702409f, 1 } };
static const float kSunColour[3] = { 1.04f, 1.007059f, 0.9882352f };
static const V3 kSky = { 0.5f, 0.6f, 0.8f }; // the planar reflection
static const float kAbsorb[3] = { 2.4f, 1.0f, 1.15f }; // water.cpp's c205

// "bench": the GPU's time for each of the water's two draws (ms; the median of many), on the real GPU.
static bool g_bench = false;
static double g_benchMs[2]; // the pre-pass, PS_Water

// The GPU's time for what `draw` does (ms; the median of 30 rounds of `times`).
template <class F> static double GpuMs(int times, F draw)
{
	ID3D11Query *disjoint, *from, *to;
	D3D11_QUERY_DESC qd = { D3D11_QUERY_TIMESTAMP_DISJOINT, 0 };
	g_dev->CreateQuery(&qd, &disjoint);
	qd.Query = D3D11_QUERY_TIMESTAMP;
	g_dev->CreateQuery(&qd, &from);
	g_dev->CreateQuery(&qd, &to);
	std::vector<double> ms;
	for (int k = 0; k < 45; k++)
	{
		D3D11_QUERY_DATA_TIMESTAMP_DISJOINT d = {};
		UINT64 a = 0, b = 0;
		g_ctx->Begin(disjoint);
		g_ctx->End(from);
		for (int n = 0; n < times; n++)
			draw();
		g_ctx->End(to);
		g_ctx->End(disjoint);
		const auto wait = [](ID3D11Query* q, void* to, UINT size) {
			while (g_ctx->GetData(q, to, size, 0) == S_FALSE)
				Sleep(0);
		};
		wait(from, &a, sizeof(a));
		wait(to, &b, sizeof(b));
		wait(disjoint, &d, sizeof(d));
		if (k >= 15 && d.Frequency) // (the driver may still be optimising the shader)
			ms.push_back((double)(b - a) * 1000 / (double)d.Frequency / times);
	}
	std::sort(ms.begin(), ms.end());
	disjoint->Release();
	from->Release();
	to->Release();
	return ms.empty() ? 0 : ms[ms.size() / 2];
}

static void DrawMesh(int pass)
{
	if (g_bench)
		g_benchMs[pass] += GpuMs(4, [] { g_ctx->Draw(12, 0); }); // (two pre-passes with smaller reflections)
	else
		g_ctx->Draw(12, 0);
}

static Frame Render(const Settings& s, double time = 1.0)
{
	Frame f;
	g_benchMs[0] = g_benchMs[1] = 0;
	g_farWall = s.farWall;
	f.scene.resize((size_t)W * H * 4);
	f.waterT.assign((size_t)W * H, 1e30f);
	std::vector<uint16_t> colour((size_t)W * H * 4), refl((size_t)W / 2 * H / 2 * 4);
	std::vector<float> zw((size_t)W * H), depth((size_t)W * H);
	for (UINT y = 0; y < H; y++)
		for (UINT x = 0; x < W; x++)
		{
			V3 d = PixelDir((float)x, (float)y);
			Hit h = CastScene(g_eye, d);
			size_t i = (size_t)y * W + x;
			const float c[4] = { h.colour.x * s.light, h.colour.y * s.light, h.colour.z * s.light, 1 };
			for (int k = 0; k < 4; k++)
			{
				f.scene[i * 4 + k] = c[k];
				colour[i * 4 + k] = FloatToHalf(c[k]);
			}
			zw[i] = g_farNoDepth && h.t < 1e29f && (g_eye + d * h.t).y > g_farY - 0.01f ? 1.0f : ZwOf(h.t);
			depth[i] = h.t >= 1e29f ? 1.0f : zw[i];
			float tw = CastWater(g_eye, d);
			if (tw < h.t)
				f.waterT[i] = tw;
		}
	for (size_t i = 0; i < refl.size(); i += 4)
	{
		const float k = (s.stripes && ((i / 4 % (W / 2)) / 3) % 2 ? 0.25f : 1.0f) * s.light; // 3 px wide stripes across x
		refl[i] = FloatToHalf(kSky.x * k);
		refl[i + 1] = FloatToHalf(kSky.y * k);
		refl[i + 2] = FloatToHalf(kSky.z * k);
		refl[i + 3] = FloatToHalf(1);
	}

	Target out = MakeTarget(W, H, DXGI_FORMAT_R16G16B16A16_FLOAT, colour.data(), W * 8);
	Target copy = MakeTarget(W, H, DXGI_FORMAT_R16G16B16A16_FLOAT, colour.data(), W * 8);
	Target zwT = MakeTarget(W, H, DXGI_FORMAT_R32_FLOAT, zw.data(), W * 4);
	Target reflT = MakeTarget(W / 2, H / 2, DXGI_FORMAT_R16G16B16A16_FLOAT, refl.data(), W / 2 * 8);
	const float one = s.lit ? 1.0f : 0.0f;
	std::vector<float> half(256, 0.0f);
	std::fill(half.begin() + 128, half.end(), 1.0f);
	Target shadowT = s.halfShade ? MakeTarget(256, 1, DXGI_FORMAT_R32_FLOAT, half.data(), 256 * 4) : MakeTarget(1, 1, DXGI_FORMAT_R32_FLOAT, &one, 4);
	const uint16_t white[4] = { FloatToHalf(1), FloatToHalf(1), FloatToHalf(1), FloatToHalf(1) };
	Target cloudT = MakeTarget(1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT, white, 8);
	const uint16_t black[4] = {};
	Target lightmapT = MakeTarget(1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT, black, 8);
	Tile ta, tb;
	BuildTiles(g_waveSize, g_windDir, ta, tb);
	Target waveA = MakeTarget(kTileSize, kTileSize, DXGI_FORMAT_R16G16B16A16_FLOAT, nullptr, 0, kTileLevels);
	Target waveB = MakeTarget(kTileSize, kTileSize, DXGI_FORMAT_R16G16B16A16_FLOAT, nullptr, 0, kTileLevels);
	DrawWaves(waveA, ta, time);
	DrawWaves(waveB, tb, time);

	// The scene's depth buffer, for the water's depth test.
	ID3D11Texture2D* ds = nullptr;
	ID3D11DepthStencilView* dsv = nullptr;
	{
		D3D11_TEXTURE2D_DESC d = {};
		d.Width = W;
		d.Height = H;
		d.MipLevels = d.ArraySize = 1;
		d.Format = DXGI_FORMAT_D32_FLOAT;
		d.SampleDesc.Count = 1;
		d.Usage = D3D11_USAGE_DEFAULT;
		d.BindFlags = D3D11_BIND_DEPTH_STENCIL;
		D3D11_SUBRESOURCE_DATA sd = { depth.data(), W * 4, 0 };
		if (FAILED(g_dev->CreateTexture2D(&d, &sd, &ds)))
			printf("depth buffer failed\n");
		g_dev->CreateDepthStencilView(ds, nullptr, &dsv);
	}

	// (Without caustics NaN for the pattern: the game's own texture is there, the pre-pass mustn't use it.)
	const uint16_t bad4[4] = { 0x7E00, 0x7E00, 0x7E00, 0x7E00 };
	Target causticsT = s.caustics > 0 ? MakeCaustics(g_waveSize, g_windDir, time, s.strength, CausticPatternDivisor(s.causticsDivisor)) : MakeTarget(1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT, bad4, 8);

	// The game's constants (the dump's values where they matter), then ours (water.cpp's Swap); the
	// same for the pre-pass.
	const float view[3][4] = { { g_right.x, g_right.y, g_right.z, -Dot(g_right, g_eye) }, { g_up.x, g_up.y, g_up.z, -Dot(g_up, g_eye) },
		{ -g_fwd.x, -g_fwd.y, -g_fwd.z, Dot(g_fwd, g_eye) } };
	Pass& main = s.onePass ? g_waterOnePass : g_water;
	const bool caustics = (s.caustics > 0 && s.causticsDivisor == 1) || s.waveDepth * s.strength > 0, ssr = s.ssr > 0 && !s.onePass; // (caustics: or the relief)
	const Relief rel = MakeRelief(ta, tb, s.waveDepth * s.strength, s.rippleDepth);
	float onX[4], onY[4];
	OnTiles(ta, onX, onY);
	const bool low = ssr && s.ssrDivisor > 1;
	const UINT lowW = (W + s.ssrDivisor - 1) / s.ssrDivisor, lowH = (H + s.ssrDivisor - 1) / s.ssrDivisor;
	g_ssrLinear = low;
	const bool causticsLow = s.caustics > 0 && s.causticsDivisor > 1, causticsFull = s.caustics > 0 && !causticsLow, relief = s.waveDepth * s.strength > 0;
	const UINT clW = (W + s.causticsDivisor - 1) / s.causticsDivisor, clH = (H + s.causticsDivisor - 1) / s.causticsDivisor;
	Pass* pre = causticsFull ? (ssr && !low ? &g_prePass : &g_preCaustics) : relief ? (ssr && !low ? &g_preReliefSsr : &g_preRelief) : ssr && !low ? (s.ssrEven ? &g_preSsrEven : &g_preSsr) : nullptr;
	const auto setConstants = [&](Pass& p) {
	std::fill(p.cb.begin(), p.cb.end(), 0);
	Set4(p, "g_ReverseProjectionParams", -1.0f / g_p00, -1.0f / g_p11, -kA, -kB);
	Set(p, "g_WorldToView", view[0], 3);
	Set4(p, "g_FogColor", 0.4f, 0.39f, 0.36f, 1);
	Set4(p, "g_FogParams", 1000, 0, 0, 0);
	float ambient[6][4];
	for (int f6 = 0; f6 < 6; f6++)
		for (int k = 0; k < 4; k++)
			ambient[f6][k] = kAmbient[f6][k] * (k < 3 ? s.light : 1.0f);
	Set(p, "g_AmbientCube", ambient[0], 6);
	Set4(p, "g_SunDir", s.sun.x, s.sun.y, s.sun.z, 0);
	Set4(p, "g_SunColour", kSunColour[0] * s.light, kSunColour[1] * s.light, kSunColour[2] * s.light, 0);
	Set4(p, "g_ShadowCascadesRangesMin", 0, 0, 0, 0);
	Set4(p, "g_ShadowCascadesRangesMax", 1e6f, -1, -1, -1);
	Set4(p, "g_ShadowFadeParams", 0, 0, 0, 0);
	Set4(p, "g_ShadowNearFar", 0, 0.5f, 0, 0);
	Set4(p, "g_ShadowOffsetsX", 0.5f, 0, 0, 0);
	Set4(p, "g_ShadowOffsetsY", 0.5f, 0, 0, 0);
	Set4(p, "g_ShadowMapSize", s.halfShade ? 256.0f : 1.0f, 1, 0, 0);
	if (s.halfShade)
		Set4(p, "g_ShadowScalesX", 100.0f / 16.0f, 0, 0, 0); // 16 m across the map
	// World to shadow space, as VS_TestWater's at the surface (z = 0) and constant along the sun below it.
	const float light[3][4] = { { 0.01f, 0, -0.01f * s.sun.x / s.sun.z, 0 }, { 0, 0.01f, -0.01f * s.sun.y / s.sun.z, 0 }, { 0, 0, 0.01f, 0 } };
	Set(p, "c_WorldToLight", light[0], 3);
	Set4(p, "g_WorldLightmapParameters", 3.46f, 0, 1000, 100);
	Set4(p, "g_WorldLightmapUVParameters", 2.5f, 1, 0.001f, 0.001f);
	Set4(p, "g_WorldLightmapZOffsetParameters", 0, 320, 0, 0);
	Set4(p, "g_VPosToUV", 1.0f / W, 1.0f / H, 1, 1);
	Set4(p, "g_CloudUVScaleOffset", 0, 0, 0, 0);
	Set(p, "WaterColor", kWaterColor);
	Set(p, "DiffuseLightingColor", kDiffuseLighting);
	Set4(p, "SpecularColor", 1, 1, 1, 1);
	Set4(p, "ReflectionColor", 1, 1, 1, 0);
	const float a = kSwellAngle * 3.14159265f / 180.0f;
	const char* wb = getenv("WATER_B"); // investigation: tile B's and the swell's weights
	const char* ws = getenv("WATER_SWELL");
	Set4(p, "c_Relief", rel.tileA, rel.swell, rel.sd, rel.top);
	Set(p, "c_OnTilesX", onX);
	Set4(p, "c_CausticsRes", causticsLow ? 1.0f / clW : 0.0f, causticsLow ? 1.0f / clH : 0.0f, 0, 0);
	Set4(p, "c_SsrRes", low ? 1.0f / lowW : 0.0f, low ? 1.0f / lowH : 0.0f, 0, 0); // (D3D11 has its pixels' centres where they are)
	Set4(p, "c_Relief2", rel.ripples, rel.slope, rel.step, rel.reach);
	Set(p, "c_OnTilesY", onY);
	Set4(p, "c_Tiles", rel.grazing, rel.eye, 1.0f / tb.size, wb ? (float)atof(wb) : 1.0f);
	Set4(p, "c_Rot", cosf(a), sinf(a), ws ? (float)atof(ws) : kSwellWeight, s.strength);
	Set4(p, "c_Optics", 1.0f / s.clarity, s.refraction, s.reflDistort, s.glints);
	Set4(p, "c_Shore", 0.12f, 0.35f, s.foam, (float)s.debug);
	Set4(p, "c_Rough", 0.0004f, 0.0003f, 40.0f, 0.0f);
	// As water.cpp's Swap: the absorption divided by the tint's hue (the tint over its mean).
	const float tintMean = (s.tint[0] + s.tint[1] + s.tint[2]) / 3.0f;
	float hue[3];
	for (int k = 0; k < 3; k++)
		hue[k] = tintMean > 1e-3f ? std::min(std::max(s.tint[k] / tintMean, 0.05f), 3.0f) : 1.0f;
	Set4(p, "c_Absorb", kAbsorb[0] / hue[0], kAbsorb[1] / hue[1], kAbsorb[2] / hue[2], s.waveFresnel);
	Set4(p, "c_Tint", s.tint[0], s.tint[1], s.tint[2], 0);
	{
		const float amount = s.light < 0.5f ? 1.0f : 0.0f; // how much it's night (water.cpp reads the game's clock)
		Set4(p, "c_Night", 1.0f + s.night * amount, 1.0f + s.nightRefl * amount, amount, s.reflStrength);
	}
	Set4(p, "c_Ssr", s.ssr, 2000.0f, 0.3f, 0.02f);
	Set4(p, "c_Refl2", 1, 1, 1, 0); // one reflection colour
	Set4(p, "c_Frame", s.frameOffset, s.shadeCaustics, 1, rel.low);
	Set4(p, "c_Fresnel", 0, 1.0f / 200.0f, 1, 0); // the wave Fresnel the same at every distance
	Set4(p, "c_Caustics", s.caustics, 1.0f / ta.size, 0.5f / s.clarity, 1.0f / (kCausticDepth0 * g_waveSize));
	};
	setConstants(main);
	if (pre)
		setConstants(*pre);
	if (low)
		setConstants(g_preSsrLow);
	if (causticsLow)
		setConstants(g_preCausticsLow);
	ID3D11Buffer* cbPs = Upload(main.cb.data(), main.cb.size());
	ID3D11Buffer* cbPre = pre ? Upload(pre->cb.data(), pre->cb.size()) : nullptr;
	struct
	{
		float view[3][4];
		float proj[4];
		float eye[4];
	} vsc;
	memcpy(vsc.view, view, sizeof(view));
	const float proj[4] = { g_p00, g_p11, kA, kB }, eye[4] = { g_eye.x, g_eye.y, g_eye.z, 1 };
	memcpy(vsc.proj, proj, 16);
	memcpy(vsc.eye, eye, 16);
	ID3D11Buffer* cbVs = Upload(&vsc, sizeof(vsc));

	// The water plane.
	const float qx = g_lagoon ? kLagoon : 4.0f, qy = g_lagoon ? kLagoon : 30.0f;
	// With a rise: flat out to y0, then a second plane from y0 tilting up to the rise at the far edge
	// (Venice's far plane climbs above the sea level towards the horizon).
	const float y0 = g_riseSet ? g_riseY : qy, zf = g_riseSet ? g_riseZ : 0.0f;
	const float quad[12][3] = { { -qx, -3, 0 }, { qx, -3, 0 }, { qx, y0, 0 }, { -qx, -3, 0 }, { qx, y0, 0 }, { -qx, y0, 0 },
		{ -qx, y0, 0 }, { qx, y0, 0 }, { qx, qy, zf }, { -qx, y0, 0 }, { qx, qy, zf }, { -qx, qy, zf } };
	ID3D11Buffer* vb = nullptr;
	{
		D3D11_BUFFER_DESC bd = { sizeof(quad), D3D11_USAGE_DEFAULT, D3D11_BIND_VERTEX_BUFFER, 0, 0, 0 };
		D3D11_SUBRESOURCE_DATA sd = { quad, 0, 0 };
		g_dev->CreateBuffer(&bd, &sd, &vb);
	}
	static ID3D11VertexShader *vs = nullptr, *vsNs = nullptr;
	static ID3D11InputLayout* layout = nullptr;
	if (!vs)
	{
		ID3DBlob* code = Compile("VS_TestWaterNS", "vs_4_0");
		g_dev->CreateVertexShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &vsNs);
		code->Release();
		code = Compile("VS_TestWater", "vs_4_0");
		g_dev->CreateVertexShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &vs);
		D3D11_INPUT_ELEMENT_DESC el = { "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0 };
		g_dev->CreateInputLayout(&el, 1, code->GetBufferPointer(), code->GetBufferSize(), &layout);
		code->Release();
	}
	// The game's water state (and water.cpp's): depth test, alpha blending.
	ID3D11BlendState* blend = nullptr;
	{
		D3D11_BLEND_DESC bd = {};
		bd.RenderTarget[0].BlendEnable = TRUE;
		bd.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
		bd.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
		bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
		bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
		bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ZERO;
		bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
		bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
		if (s.debug)
			bd.RenderTarget[0].BlendEnable = FALSE;
		g_dev->CreateBlendState(&bd, &blend);
	}
	ID3D11DepthStencilState* dss = nullptr;
	{
		D3D11_DEPTH_STENCIL_DESC dd = {};
		dd.DepthEnable = TRUE;
		dd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
		dd.DepthFunc = D3D11_COMPARISON_LESS;
		g_dev->CreateDepthStencilState(&dd, &dss);
	}
	ID3D11RasterizerState* rs = nullptr;
	{
		D3D11_RASTERIZER_DESC rd = {};
		rd.FillMode = D3D11_FILL_SOLID;
		rd.CullMode = D3D11_CULL_NONE;
		rd.DepthClipEnable = TRUE;
		g_dev->CreateRasterizerState(&rd, &rs);
	}
	// The pre-pass (water.cpp's ClearPrePassTargets and Water_BeforePrePass): the same mesh into its
	// targets, without blending.
	Target light = MakeTarget(W, H, DXGI_FORMAT_R16G16B16A16_FLOAT), ssrT = MakeTarget(low ? lowW : W, low ? lowH : H, DXGI_FORMAT_R16G16B16A16_FLOAT);
	{
		const float none = nanf(""), clearLight[4] = { 1, 1, 1, 0 }, clearSsr[4] = {}, bad[4] = { none, none, none, none };
		g_ctx->ClearRenderTargetView(light.rtv, s.nanTargets && !caustics ? bad : clearLight);
		g_ctx->ClearRenderTargetView(ssrT.rtv, s.nanTargets && !ssr ? bad : clearSsr);
	}
	if (pre)
	{
		BindResources(*pre, { { "s_Depth", zwT.srv }, { "s_Cloud", cloudT.srv }, { "s_Shadow", shadowT.srv }, { "s_Caustics", causticsT.srv },
							   { "s_Scene", copy.srv }, { "s_WaveA", waveA.srv }, { "s_WaveB", waveB.srv } });
		ID3D11RenderTargetView* rtvs[2] = { caustics ? light.rtv : ssrT.rtv, ssrT.rtv };
		g_ctx->OMSetRenderTargets(caustics && ssr && !low ? 2 : 1, rtvs, dsv);
		g_ctx->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
		g_ctx->OMSetDepthStencilState(dss, 0);
		g_ctx->RSSetState(rs);
		D3D11_VIEWPORT vp = { 0, 0, (float)W, (float)H, 0, 1 };
		g_ctx->RSSetViewports(1, &vp);
		g_ctx->VSSetShader(causticsFull ? vs : vsNs, nullptr, 0); // the shaders without caustics take the layout without the shadow
		g_ctx->VSSetConstantBuffers(1, 1, &cbVs);
		g_ctx->PSSetShader(pre->ps, nullptr, 0);
		g_ctx->PSSetConstantBuffers(0, 1, &cbPre);
		UINT stride = 12, offset = 0;
		g_ctx->IASetVertexBuffers(0, 1, &vb, &stride, &offset);
		g_ctx->IASetInputLayout(layout);
		g_ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		DrawMesh(0);
		g_ctx->OMSetRenderTargets(0, nullptr, nullptr);
	}
	Target causticLight = MakeTarget(causticsLow ? clW : 1, causticsLow ? clH : 1, DXGI_FORMAT_R16G16B16A16_FLOAT);
	// The caustics, then the reflections alone into their smaller targets, without the depth test.
	for (int k = 0; k < 2; k++)
	{
		if (!(k ? low : causticsLow))
			continue;
		Pass& small = k ? g_preSsrLow : g_preCausticsLow;
		const float none[4] = { 1, 1, 1, 1 };
		if (!k)
			g_ctx->ClearRenderTargetView(causticLight.rtv, none);
		BindResources(small, { { "s_Cloud", cloudT.srv }, { "s_Shadow", shadowT.srv }, { "s_Caustics", causticsT.srv }, { "s_Depth", zwT.srv }, { "s_Scene", copy.srv }, { "s_WaveA", waveA.srv }, { "s_WaveB", waveB.srv },
									   { "s_BedLight", caustics ? light.srv : nullptr } });
		ID3D11Buffer* cbLow = Upload(small.cb.data(), small.cb.size());
		g_ctx->OMSetRenderTargets(1, k ? &ssrT.rtv : &causticLight.rtv, nullptr);
		g_ctx->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
		g_ctx->RSSetState(rs);
		D3D11_VIEWPORT vp = { 0, 0, (float)(k ? lowW : clW), (float)(k ? lowH : clH), 0, 1 };
		g_ctx->RSSetViewports(1, &vp);
		g_ctx->VSSetShader(k ? vsNs : vs, nullptr, 0);
		g_ctx->VSSetConstantBuffers(1, 1, &cbVs);
		g_ctx->PSSetShader(small.ps, nullptr, 0);
		g_ctx->PSSetConstantBuffers(0, 1, &cbLow);
		UINT stride = 12, offset = 0;
		g_ctx->IASetVertexBuffers(0, 1, &vb, &stride, &offset);
		g_ctx->IASetInputLayout(layout);
		g_ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		DrawMesh(0);
		g_ctx->OMSetRenderTargets(0, nullptr, nullptr);
		cbLow->Release();
	}
	f.light = Read(light);
	f.ssr = Read(ssrT);
	BindResources(main, { { "s_Reflection", reflT.srv }, { "s_Depth", zwT.srv }, { "s_Lightmap", lightmapT.srv }, { "s_Cloud", cloudT.srv },
						 { "s_Shadow", shadowT.srv }, { "s_Scene", copy.srv }, { "s_WaveA", waveA.srv }, { "s_WaveB", waveB.srv },
						 { "s_CausticLight", causticsLow ? causticLight.srv : nullptr }, { "s_BedLight", caustics || s.nanTargets ? light.srv : nullptr }, { "s_Ssr", ssr || s.nanTargets ? ssrT.srv : nullptr } });
	g_ctx->OMSetRenderTargets(1, &out.rtv, dsv);
	g_ctx->OMSetBlendState(blend, nullptr, 0xFFFFFFFF);
	g_ctx->OMSetDepthStencilState(dss, 0);
	g_ctx->RSSetState(rs);
	D3D11_VIEWPORT vp = { 0, 0, (float)W, (float)H, 0, 1 };
	g_ctx->RSSetViewports(1, &vp);
	g_ctx->VSSetShader(vs, nullptr, 0);
	g_ctx->VSSetConstantBuffers(1, 1, &cbVs);
	g_ctx->PSSetShader(main.ps, nullptr, 0);
	g_ctx->PSSetConstantBuffers(0, 1, &cbPs);
	UINT stride = 12, offset = 0;
	g_ctx->IASetVertexBuffers(0, 1, &vb, &stride, &offset);
	g_ctx->IASetInputLayout(layout);
	g_ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	DrawMesh(1);
	g_ctx->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
	g_ctx->OMSetDepthStencilState(nullptr, 0);
	g_ctx->RSSetState(nullptr);
	g_ctx->OMSetRenderTargets(0, nullptr, nullptr);
	ID3D11ShaderResourceView* none[16] = {};
	g_ctx->PSSetShaderResources(0, 16, none);
	f.out = Read(out);

	blend->Release();
	dss->Release();
	rs->Release();
	vb->Release();
	cbPs->Release();
	if (cbPre)
		cbPre->Release();
	cbVs->Release();
	dsv->Release();
	ds->Release();
	for (Target* t : { &out, &copy, &zwT, &reflT, &shadowT, &cloudT, &lightmapT, &waveA, &waveB, &causticsT, &light, &ssrT, &causticLight })
		Free(*t);
	return f;
}

// ---- Output ------------------------------------------------------------------------------------

static uint32_t Crc(const uint8_t* p, size_t n)
{
	static uint32_t table[256];
	if (!table[1])
		for (uint32_t i = 0; i < 256; i++)
		{
			uint32_t c = i;
			for (int k = 0; k < 8; k++)
				c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
			table[i] = c;
		}
	uint32_t c = 0xFFFFFFFFu;
	for (size_t i = 0; i < n; i++)
		c = table[(c ^ p[i]) & 0xFF] ^ (c >> 8);
	return c;
}

static void WritePng(const char* path, const std::vector<uint8_t>& rgb, UINT w, UINT h)
{
	std::vector<uint8_t> raw;
	for (UINT y = 0; y < h; y++)
	{
		raw.push_back(0);
		raw.insert(raw.end(), &rgb[(size_t)y * w * 3], &rgb[(size_t)y * w * 3] + w * 3);
	}
	std::vector<uint8_t> z = { 0x78, 0x01 };
	uint32_t a = 1, b = 0;
	for (size_t i = 0; i < raw.size(); i += 65535)
	{
		size_t n = raw.size() - i < 65535 ? raw.size() - i : 65535;
		z.push_back(i + n == raw.size());
		z.push_back(n & 0xFF);
		z.push_back(n >> 8);
		z.push_back(~n & 0xFF);
		z.push_back((~n >> 8) & 0xFF);
		z.insert(z.end(), raw.begin() + i, raw.begin() + i + n);
	}
	for (uint8_t v : raw)
	{
		a = (a + v) % 65521;
		b = (b + a) % 65521;
	}
	uint32_t ad = (b << 16) | a;
	for (int k = 3; k >= 0; k--)
		z.push_back((ad >> (8 * k)) & 0xFF);
	FILE* f = fopen(path, "wb");
	if (!f)
		return;
	auto be = [&](uint32_t v) { uint8_t q[4] = { (uint8_t)(v >> 24), (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v }; fwrite(q, 1, 4, f); };
	auto chunk = [&](const char* type, const std::vector<uint8_t>& d) {
		be((uint32_t)d.size());
		std::vector<uint8_t> td(type, type + 4);
		td.insert(td.end(), d.begin(), d.end());
		fwrite(td.data(), 1, td.size(), f);
		be(Crc(td.data(), td.size()) ^ 0xFFFFFFFFu);
	};
	const uint8_t sig[8] = { 137, 80, 78, 71, 13, 10, 26, 10 };
	fwrite(sig, 1, 8, f);
	std::vector<uint8_t> ihdr = { (uint8_t)(w >> 24), (uint8_t)(w >> 16), (uint8_t)(w >> 8), (uint8_t)w, (uint8_t)(h >> 24), (uint8_t)(h >> 16),
		(uint8_t)(h >> 8), (uint8_t)h, 8, 2, 0, 0, 0 };
	chunk("IHDR", ihdr);
	chunk("IDAT", z);
	chunk("IEND", {});
	fclose(f);
}

static void SavePng(const char* name, const Frame& f, float exposure = 1.0f)
{
	std::vector<uint8_t> rgb((size_t)W * H * 2 * 3);
	for (UINT y = 0; y < 2 * H; y++)
		for (UINT x = 0; x < W; x++)
			for (int k = 0; k < 3; k++)
			{
				const std::vector<float>& src = y < H ? f.scene : f.out;
				float v = src[((size_t)(y % H) * W + x) * 4 + k] * exposure;
				v = v < 0 ? 0 : v > 1 ? 1 : v;
				rgb[((size_t)y * W + x) * 3 + k] = (uint8_t)(powf(v, 1.0f / 2.2f) * 255.0f + 0.5f);
			}
	char path[64];
	snprintf(path, sizeof(path), "water_warp_%s.png", name);
	WritePng(path, rgb, W, 2 * H);
}

// ---- Checks ------------------------------------------------------------------------------------

static const float* Px(const std::vector<float>& img, int x, int y) { return &img[((size_t)y * W + x) * 4]; }
static float Lum(const float* c) { return 0.2126f * c[0] + 0.7152f * c[1] + 0.0722f * c[2]; }

// The flat case on the CPU: PS_Water's optics with no waves, no glints, no fog.
static V3 Reference(int x, int y, const Frame& f, const Settings& s, float* alphaOut)
{
	V3 d = PixelDir((float)x, (float)y);
	float tw = f.waterT[(size_t)y * W + x];
	V3 p = g_eye + d * tw;
	V3 toEye = g_eye - p;
	float dist = sqrtf(Dot(toEye, toEye));
	V3 V = toEye * (1.0f / dist);
	float NdotV = Sat(V.z);
	Hit h = CastScene(g_eye, d);
	float zw = ZwOf(h.t), zBottom = -(-kB) / (zw - kA); // ViewZ
	float zWater = tw;
	// The water's depth under the pixel, and light's path from the bottom: depth / cos(refracted angle).
	float depthV = fmaxf(zBottom - zWater, 0) * dist / zWater * NdotV;
	float path = depthV / sqrtf(1 - (1 - NdotV * NdotV) / 1.777f);
	V3 refr = { f.scene[((size_t)y * W + x) * 4], f.scene[((size_t)y * W + x) * 4 + 1], f.scene[((size_t)y * W + x) * 4 + 2] };
	// Body: the ambient cube for an up normal (+z face) x the water colour, plus the sun's diffuse.
	float ndl = Sat(s.sun.z);
	V3 body;
	const float amb[3] = { kAmbient[4][0], kAmbient[4][1], kAmbient[4][2] };
	float* bp = &body.x;
	float T[3];
	for (int k = 0; k < 3; k++)
	{
		bp[k] = amb[k] * kWaterColor[k] + kWaterColor[k] * kDiffuseLighting[k] * kSunColour[k] * ndl;
		T[k] = expf(-kAbsorb[k] / s.clarity * path);
	}
	float F = 0.02f + 0.98f * powf(1 - NdotV, 5);
	float band = Sat(1 - depthV / 0.35f);
	float foam = Sat(band * band * 0.6f * s.foam); // flat: wave height 0
	const float sun[3] = { kSunColour[0], kSunColour[1], kSunColour[2] };
	V3 out;
	float* op = &out.x;
	const float* rp = &refr.x;
	const float sky[3] = { kSky.x, kSky.y, kSky.z };
	for (int k = 0; k < 3; k++)
	{
		float tw2 = (1 - F) * (1 - foam);
		float foamC = (amb[k] + sun[k] * ndl) * 0.6f;
		op[k] = rp[k] * T[k] * tw2 + bp[k] * (1 - T[k]) * tw2 + sky[k] * F * (1 - foam) + foamC * foam;
	}
	float alpha = Sat(depthV / 0.12f);
	*alphaOut = alpha;
	// Blended over the scene.
	for (int k = 0; k < 3; k++)
		op[k] = op[k] * alpha + rp[k] * (1 - alpha);
	return out;
}

// The wave slope at a world point on the CPU, summed from the waves themselves (what PS_Water's
// three tile samples approximate): tile A, tile A as the swell (rotated, bigger) and tile B.
static void ExactSlope(const Tile& ta, const Tile& tb, float x, float y, double time, float strength, float& sx, float& sy)
{
	const float a = kSwellAngle * 3.14159265f / 180.0f, c = cosf(a), s = sinf(a);
	auto add = [&](const Tile& t, float u, float v, float w, bool rotated) {
		double dx = 0, dy = 0;
		for (int i = 0; i < kWaves; i++)
		{
			const Wave& wv = t.waves[i];
			double k = wv.amp * cos(wv.kx * u + wv.ky * v + WavePhase(wv, time));
			dx += k * wv.kx / t.size;
			dy += k * wv.ky / t.size;
		}
		if (rotated) // slopes in the rotated frame: R^T back (scaling a wave up keeps its slope)
		{
			double rx = c * dx + s * dy, ry = -s * dx + c * dy;
			dx = rx;
			dy = ry;
		}
		sx += (float)(dx * w);
		sy += (float)(dy * w);
	};
	sx = sy = 0;
	add(ta, x / ta.size, y / ta.size, 1.0f, false);
	const float rs = ta.size * kSwellScale;
	add(ta, (c * x - s * y) / rs, (s * x + c * y) / rs, kSwellWeight, true);
	add(tb, x / tb.size, y / tb.size, 1.0f, false);
	sx *= strength;
	sy *= strength;
}

// Wave normals (x, y; z up) as an image: 0.5 + gain * n.xy in red and green.
static void SaveNormalsPng(const char* name, const std::vector<float>& nxy, float gain)
{
	std::vector<uint8_t> rgb((size_t)W * H * 3);
	for (size_t i = 0; i < (size_t)W * H; i++)
		for (int k = 0; k < 3; k++)
		{
			float v = k < 2 ? Sat(0.5f + gain * nxy[i * 2 + k]) : 0.5f;
			rgb[i * 3 + k] = (uint8_t)(v * 255.0f + 0.5f);
		}
	char path[64];
	snprintf(path, sizeof(path), "water_warp_%s.png", name);
	WritePng(path, rgb, W, H);
}

static bool AllFinite(const Frame& f)
{
	for (float v : f.out)
		if (!(v == v) || fabsf(v) > 1e6f)
			return false;
	return true;
}

// The largest difference of two images.
static double Apart(const std::vector<float>& a, const std::vector<float>& b)
{
	double worst = 0;
	for (size_t i = 0; i < a.size(); i++)
	{
		const double d = fabs(a[i] - b[i]);
		worst = d == d ? fmax(worst, d) : 1e30;
	}
	return worst;
}

// The waves' heights on the CPU: the tiles' texels (level 0) between their centres, as the march reads them.
struct Heights
{
	std::vector<float> tile, tileB;
	double sizeB;
	Relief r;
	float onX[4], onY[4];
	Heights(double time, float scale, float ripples = 0)
	{
		Tile a, b;
		BuildTiles(g_waveSize, g_windDir, a, b);
		Target t = MakeTarget(kTileSize, kTileSize, DXGI_FORMAT_R16G16B16A16_FLOAT, nullptr, 0, kTileLevels);
		DrawWaves(t, a, time);
		tile = Read(t);
		DrawWaves(t, b, time);
		tileB = Read(t);
		Free(t);
		sizeB = b.size;
		r = MakeRelief(a, b, scale, ripples);
		OnTiles(a, onX, onY);
	}
	static double Tex(const std::vector<float>& tile, double u, double v)
	{
		const double x = (u - floor(u)) * kTileSize - 0.5, y = (v - floor(v)) * kTileSize - 0.5, fx = x - floor(x), fy = y - floor(y);
		const int x0 = (int)floor(x), y0 = (int)floor(y), m = kTileSize - 1;
		const auto at = [&](int i, int j) { return (double)tile[((size_t)(j & m) * kTileSize + (i & m)) * 4 + 2]; };
		return (at(x0, y0) * (1 - fx) + at(x0 + 1, y0) * fx) * (1 - fy) + (at(x0, y0 + 1) * (1 - fx) + at(x0 + 1, y0 + 1) * fx) * fy;
	}
	double At(double x, double y) const
	{
		return Tex(tile, x * onX[0], y * onY[1]) * r.tileA + Tex(tile, x * onX[2] + y * onY[2], x * onX[3] + y * onY[3]) * r.swell +
			(r.ripples > 0 ? Tex(tileB, x / sizeB, y / sizeB) * r.ripples : 0.0);
	}
	// Relief for a mesh point p seen from g_eye, in steps of 1/4000 of the way.
	double March(V3 p, double* scaleOut = nullptr) const
	{
		const V3 toEye = g_eye - p;
		const double dist = sqrtf(Dot(toEye, toEye)), cosV = toEye.z / dist, far_ = std::min(std::max((dist - 40) / 50, 0.0), 1.0);
		const double scale = pow(1 - far_ * far_, 2) * std::min(1.0, dist * cosV * r.eye) / sqrt(cosV * cosV + r.grazing);
		if (scaleOut)
			*scaleOut = scale;
		const int n = 4000;
		const double lowest = -r.top - 2 * r.sd;
		const auto squeezed = [&](double h) { return h / (1 + std::max(-h, 0.0) * r.low); };
		double prev = 0, h = r.top;
		for (int k = 0; k <= n; k++)
		{
			h = r.top + (lowest - r.top) * k / n;
			const double t = squeezed(h) * scale, over = h + r.sd - At(p.x + toEye.x / dist * t, p.y + toEye.y / dist * t);
			if (over <= 0)
			{
				if (k > 0)
					h += (r.top - lowest) / n * -over / (prev - over);
				break;
			}
			prev = over;
		}
		return -squeezed(h) * scale;
	}
};

// The screen-space reflections at half and a quarter of the resolution against the full one.
static void TestLowSsr()
{
	printf("== reflections at half and a quarter of the resolution\n");
	W = 960;
	H = 540;
	SetCamera({ 0, -6, 2.5f }, -18);
	for (float strength : { 0.0f, 1.0f })
	{
		Settings s;
		s.strength = strength;
		s.waveDepth = 1;
		s.caustics = 1;
		s.waveFresnel = 0.3f;
		const Frame none = Render(s);
		s.ssr = 1;
		const Frame full = Render(s);
		double last = 0;
		for (int divisor : { 2, 4 })
		{
			s.ssrDivisor = divisor;
			const Frame low = Render(s);
			CHECK(AllFinite(low), "1/%d: non-finite output", divisor);
			CHECK(low.ssr.size() == full.ssr.size() / (divisor * divisor), "1/%d: the reflections weren't made smaller", divisor);
			// How far off, over how much the reflections change; the mean brightness; and what isn't water.
			double off = 0, change = 0, sumLow = 0, sumFull = 0;
			int touched = 0;
			for (size_t i = 0; i < full.out.size(); i++)
			{
				if (i % 4 == 3)
					continue;
				if (full.waterT[i / 4] >= 1e29f)
				{
					touched += low.out[i] != full.out[i];
					continue;
				}
				off += fabs(low.out[i] - full.out[i]), change += fabs(full.out[i] - none.out[i]);
				sumLow += low.out[i] - none.out[i], sumFull += full.out[i] - none.out[i];
			}
			printf("  %s, 1/%d: off by %.1f%% of what the reflections change; all together %.3f of the full ones' change\n", strength ? "waves" : "calm", divisor, 100 * off / change, sumLow / sumFull);
			CHECK(off / change < (strength ? 0.5 : 0.1) * (divisor == 4 ? 1.6 : 1), "1/%d: the reflections are another picture (%.2f)", divisor, off / change);
			CHECK(fabs(sumLow / sumFull - 1) < 0.1, "1/%d: the reflections are brighter or darker (x %.3f)", divisor, sumLow / sumFull);
			CHECK(off >= last, "a quarter of the resolution is closer than half");
			CHECK(touched == 0, "1/%d: the scene beside the water changes", divisor);
			last = off;
			SavePng(divisor == 2 ? "ssr_half" : "ssr_quarter", low);
		}
		SavePng("ssr_full", full);
	}
}

// The caustics at half and a quarter of the resolution against the full ones.
static void TestLowCaustics()
{
	printf("== caustics at half and a quarter of the resolution\n");
	W = 960;
	H = 540;
	SetCamera({ 0, -2, 2.2f }, -50);
	for (float depth : { 0.0f, 1.0f })
	{
		Settings s;
		s.waveDepth = depth;
		s.waveFresnel = 0.3f;
		const Frame none = Render(s);
		s.caustics = 1;
		const Frame full = Render(s);
		SavePng("lowcaustics_full", full);
		for (int divisor : { 2, 4 })
		{
			s.causticsDivisor = divisor;
			const Frame low = Render(s);
			CHECK(AllFinite(low), "1/%d: non-finite output", divisor);
			double off = 0, change = 0, sumLow = 0, sumFull = 0, n = 0;
			int touched = 0;
			for (size_t i = 0; i < full.out.size(); i++)
			{
				if (i % 4 == 3)
					continue;
				if (full.waterT[i / 4] >= 1e29f)
				{
					touched += low.out[i] != full.out[i];
					continue;
				}
				off += fabs(low.out[i] - full.out[i]), change += fabs(full.out[i] - none.out[i]);
				sumLow += low.out[i], sumFull += full.out[i], n++;
			}
			printf("  wave depth %.0f, 1/%d: off by %.1f%% of what the caustics change; the water's brightness x %.4f\n", depth, divisor, 100 * off / change, sumLow / sumFull);
			CHECK(change > 0 && off / change < (divisor == 4 ? 0.6 : 0.25), "1/%d: the caustics are another picture (%.2f)", divisor, off / change);
			CHECK(fabs(sumLow / sumFull - 1) < 0.01, "1/%d: the water is brighter or darker (x %.4f)", divisor, sumLow / sumFull);
			CHECK(touched == 0, "1/%d: the scene beside the water changes", divisor);
			if (depth > 0)
				SavePng(divisor == 2 ? "lowcaustics_half" : "lowcaustics_quarter", low);
		}
	}
}

// The relief: the march, the waterline, the fades.
static void TestRelief()
{
	W = 960;
	H = 540;
	{
		Tile a, b;
		BuildTiles(1.0f, 45.0f, a, b);
		const Relief r = MakeRelief(a, b, 1, 0);
		printf("== the relief: heights of %.1f cm (standard deviation), up to %.1f cm over the mesh and %.1f under it\n", r.sd * 100, r.top * 100, 100 / r.low);
		// The same from the tile itself.
		Heights h(1.0, 1);
		double sum = 0, sum2 = 0, most = 0;
		const int n = 40000;
		for (int k = 0; k < n; k++)
		{
			const double v = h.At(fmod(k * 7.313, 97), fmod(k * 3.717, 89));
			sum += v, sum2 += v * v, most = fmax(most, fabs(v));
		}
		const double sd = sqrt(sum2 / n - sum / n * sum / n);
		printf("  in the tile: %.1f cm, %.1f at most\n", sd * 100, most * 100);
		CHECK(fabs(sd / r.sd - 1) < 0.1 && most < 4.5 * r.sd, "the waves' heights aren't what MakeRelief says (%.1f cm)", sd * 100);
		BuildTiles(2.0f, 45.0f, a, b);
		const float bigger = MakeRelief(a, b, 0.5f, 0).sd;
		CHECK(fabsf(bigger / r.sd - 1) < 0.02f, "waves twice as big and half as strong aren't as high (x %.3f)", bigger / r.sd);
		// The ripples on top: their variance adds to it.
		Heights with(1.0, 1, 4), only(1.0, 1, 4);
		only.r.tileA = only.r.swell = 0;
		double o2 = 0, w2 = 0;
		for (int k = 0; k < n; k++)
		{
			const double x = fmod(k * 7.313, 97), y = fmod(k * 3.717, 89), v = with.At(x, y), o = only.At(x, y);
			w2 += v * v / n, o2 += o * o / n;
		}
		printf("  the ripples: %.2f cm at their real height; at 4 times it %.1f cm all together (%.1f expected)\n", sqrt(o2) / 4 * 100, sqrt(w2) * 100, with.r.sd * 100);
		CHECK(o2 > 0 && fabs(sqrt(w2) / with.r.sd - 1) < 0.1, "the heights with the ripples aren't what MakeRelief says");
	}
	printf("== the relief: the march against a fine one on the CPU\n");
	struct View
	{
		const char* name;
		V3 eye;
		float pitch, depth, ripples;
		double median, p99; // at most, in pixels' widths on the water
	};
	const View views[] = { { "near, steep", { 0, -2, 2.2f }, -50, 1, 0, 0.1, 0.6 }, { "from a quay", { 0, -6, 2.5f }, -18, 1, 0, 0.1, 0.8 }, { "grazing", { 0, -6, 0.9f }, -4, 1, 0, 0.1, 1.5 },
		{ "depth 3", { 0, -6, 2.5f }, -18, 3, 0, 0.1, 1.5 },
		// With the ripples (the march reads them at the mesh's mip level, the CPU as they are: further apart far out).
		{ "ripples, steep", { 0, -2, 2.2f }, -50, 1, 1, 0.1, 0.6 }, { "ripples, quay", { 0, -6, 2.5f }, -18, 1, 1, 0.1, 0.8 }, { "ripples 4", { 0, -2, 2.2f }, -50, 1, 4, 0.1, 0.8 },
		{ "ripples 10", { 0, -2, 2.2f }, -50, 1, 10, 0.1, 1.5 }, { "depth 10", { 0, -2, 4.5f }, -50, 10, 0, 0.1, 1.5 } };
	for (const View& v : views)
	{
		SetCamera(v.eye, v.pitch);
		Settings s;
		s.waveDepth = v.depth;
		s.rippleDepth = v.ripples;
		Frame f = Render(s);
		Heights h(1.0, v.depth, v.ripples);
		std::vector<double> height, pixels;
		double shift = 0;
		int through = 0; // a crest missed
		for (UINT y = 3; y < H; y += 6)
			for (UINT x = 3; x < W; x += 6)
			{
				const size_t i = (size_t)y * W + x;
				if (f.waterT[i] >= 1e29f)
					continue;
				double scale;
				const double want = h.March(g_eye + PixelDir((float)x, (float)y) * f.waterT[i], &scale), got = f.light[i * 4 + 3];
				// Sideways on the water, over a pixel's width there.
				const V3 d = PixelDir((float)x, (float)y);
				const double len = sqrt(Dot(d, d)), across = sqrt(1 - d.z * d.z / (len * len));
				pixels.push_back(fabs(got - want) * across / (f.waterT[i] * 2 / (W * g_p00)));
				through += fabs(got - want) / scale > 0.25 * h.r.sd;
				height.push_back(fabs(got - want) / scale * 1000);
				shift = fmax(shift, fabs(got));
			}
		std::sort(height.begin(), height.end());
		std::sort(pixels.begin(), pixels.end());
		const size_t n = height.size();
		printf("  %-12s %6u points: height off by %.3f mm (median), %.2f mm (99%%), %.1f mm (worst); on the water %.3f, %.2f, %.1f pixels; %d rays through a crest; the ray moves by up to %.2f m\n", v.name,
			(unsigned)n, height[n / 2], height[n * 99 / 100], height[n - 1], pixels[n / 2], pixels[n * 99 / 100], pixels[n - 1], through, shift);
		CHECK(pixels[n / 2] < v.median && pixels[n * 99 / 100] < v.p99 && through * 500 < (int)n, "%s: the march misses the waves", v.name);
		CHECK(shift < kReliefShift * 1.01, "%s: the relief moves the ray by %.2f m", v.name, shift);
	}

	printf("== the relief: read back as it was made, the same whatever else the pre-pass makes\n");
	SetCamera({ 0, -2, 2.2f }, -35);
	g_step = true;
	{
		Settings one;
		one.waveDepth = 1;
		one.caustics = 1;
		Settings two = one;
		one.onePass = true; // marches again itself
		const Frame f1 = Render(one), f2 = Render(two);
		// (Not to the last bit: the target holds half floats, and a glint is as bright as 40.)
		double mean = 0;
		int off = 0;
		for (size_t i = 0; i < f1.out.size(); i++)
		{
			const double d = fabs(f1.out[i] - f2.out[i]);
			mean += d / f1.out.size(), off += !(d < 0.01);
		}
		printf("  PS_Water marching itself against reading the target: %.7f on average, %d values over 0.01, %.3f at most\n", mean, off, Apart(f1.out, f2.out));
		CHECK(mean < 1e-4 && off < 200, "PS_Water doesn't use the pre-pass's relief as it is at its pixel (%.5f, %d)", mean, off);
		Frame all[4], flat;
		for (int k = 0; k < 4; k++)
		{
			Settings s;
			s.waveDepth = 1;
			s.caustics = k & 1 ? 1.0f : 0.0f;
			s.ssr = k & 2 ? 1.0f : 0.0f;
			all[k] = Render(s);
			CHECK(AllFinite(all[k]), "caustics %d, reflections %d: non-finite output", k & 1, k >> 1);
			double a = 0, rgb = 0;
			for (size_t i = 0; i < all[k].light.size(); i++)
				if (i % 4 == 3)
					a = fmax(a, fabs(all[k].light[i] - all[0].light[i]));
				else
					rgb = fmax(rgb, fabs(all[k].light[i] - 1));
			CHECK(a == 0, "caustics %d, reflections %d: another relief (%.5f m)", k & 1, k >> 1, a);
			CHECK((rgb == 0) == !(k & 1), "caustics %d, reflections %d: the light on the bed changes by %.3f", k & 1, k >> 1, rgb);
		}
		CHECK(Apart(all[0].out, all[1].out) > 0.02 && Apart(all[0].out, all[2].out) > 0.02, "caustics or reflections don't show over the relief");
		Settings none;
		CHECK(Apart(Render(none).out, all[0].out) > 0.05, "the relief doesn't show");
		none.rippleDepth = 1;
		CHECK(Apart(Render(none).light, Render(Settings()).light) == 0, "the ripples have a relief with the wave depth at 0");
		Settings ripples;
		ripples.waveDepth = ripples.rippleDepth = 1;
		CHECK(Apart(Render(ripples).light, all[0].light) > 0.002, "the ripples' relief doesn't show");
		none.nanTargets = true;
		CHECK(AllFinite(Render(none)), "the pre-pass's target is used without a relief");
	}
	printf("== the relief: a step 10 cm under the water stays mostly wet; what's out of the water is left alone\n");
	{
		int wet = 0, dry = 0, touched = 0;
		double alpha = 0;
		for (int k = 0; k < 6; k++)
		{
			Settings s;
			s.waveDepth = 1;
			s.caustics = s.ssr = 1;
			Frame f = Render(s, 1 + k * 0.7);
			s.debug = 9;
			Frame v = Render(s, 1 + k * 0.7);
			for (UINT y = 0; y < H; y++)
				for (UINT x = 0; x < W; x++)
				{
					const size_t i = (size_t)y * W + x;
					if (f.waterT[i] >= 1e29f)
						continue;
					const bool out = v.out[i * 4] == 1 && v.out[i * 4 + 2] == 0;
					if (out)
						for (int c = 0; c < 3; c++)
							touched += f.out[i * 4 + c] != HalfToFloat(FloatToHalf(f.scene[i * 4 + c]));
					const V3 d = PixelDir((float)x, (float)y), p = g_eye + d * CastScene(g_eye, d).t;
					if (fabsf(p.z + 0.1f) < 1e-3f && p.x < -1.5f)
						(out ? dry : wet)++, alpha += out ? 0 : 1;
				}
		}
		printf("  the step: %d pixels wet, %d dry (%.0f%% wet); %d values changed where there's no water\n", wet, dry, 100.0 * wet / (wet + dry), touched);
		CHECK(wet > 9 * dry, "the step falls dry");
		CHECK(touched == 0, "the scene is changed where it stands out of the water (%d values)", touched);
	}
	g_step = false;
	printf("== the relief: the waterline on a wall\n");
	{
		SetCamera({ 0, 0, 1.7f }, -20);
		g_farY = 4;
		Settings s;
		s.waveDepth = 1;
		s.debug = 9;
		std::vector<double> low, high;
		double sum = 0, sum2 = 0;
		int n = 0, gaps = 0;
		for (int k = 0; k < 12; k++)
		{
			Frame v = Render(s, 1 + k * 0.45);
			for (UINT x = W / 4; x < W * 3 / 4; x += 4)
			{
				if (k == 0)
					low.push_back(1), high.push_back(-1);
				const size_t col = (x - W / 4) / 4;
				double z = 1;
				bool wet = false;
				for (UINT y = 0; y < H; y++)
				{
					const size_t i = (size_t)y * W + x;
					if (v.waterT[i] >= 1e29f)
						continue;
					const bool out = v.out[i * 4] == 1 && v.out[i * 4 + 2] == 0;
					const V3 d = PixelDir((float)x, (float)y), p = g_eye + d * CastScene(g_eye, d).t;
					if (!wet && !out)
						z = p.z, wet = true;
					gaps += wet && out; // the wall again under the waterline
				}
				low[col] = fmin(low[col], z), high[col] = fmax(high[col], z);
				sum += z, sum2 += z * z, n++;
			}
		}
		double range = 0;
		for (size_t c = 0; c < low.size(); c++)
			range += (high[c] - low[c]) / low.size();
		printf("  it's at %.1f cm (standard deviation %.1f), and moves by %.1f cm over 5 s in a place; %d pixels out of the water under it\n", 100 * sum / n,
			100 * sqrt(sum2 / n - sum / n * sum / n), 100 * range, gaps);
		CHECK(range > 0.03 && range < 0.25, "the waterline moves by %.3f m", range);
		CHECK(gaps < n / 20, "holes in the water under the waterline (%d)", gaps);
		Settings show;
		show.waveDepth = show.caustics = show.ssr = 1;
		SavePng("relief_wall_a", Render(show, 1.0));
		SavePng("relief_wall_b", Render(show, 2.35));
		show.waveDepth = 0;
		SavePng("relief_wall_flat", Render(show, 1.0));
		SavePng("relief_wall_view9", Render(s, 1.0));
		g_farY = 30;
	}
	printf("== the relief: no line where it fades, finite at every setting\n");
	{
		g_lagoon = true;
		SetCamera({ 0, -6, 2.5f }, -6);
		Settings s;
		s.waveDepth = 1;
		// How much the relief moves the surface, by distance: 2 m apart, never a jump.
		double sq[64] = {};
		int cnt[64] = {};
		for (int k = 0; k < 6; k++)
		{
			Frame f = Render(s, 1 + 3.1 * k);
			for (size_t i = 0; i < f.waterT.size(); i++)
				if (f.waterT[i] < 1e29f)
				{
					const V3 d = PixelDir((float)(i % W), (float)(i / W));
					const double dist = f.waterT[i] * sqrt(Dot(d, d)), up = f.light[i * 4 + 3] * 2.5 / dist;
					const int b = (int)(dist / 2);
					if (b < 64)
						sq[b] += up * up, cnt[b]++;
				}
		}
		double worst = 0, last = 0;
		printf("  height (cm RMS) at 10, 20 ... 100 m:");
		for (int b = 5; b < 64; b++)
		{
			const double rms = cnt[b] ? sqrt(sq[b] / cnt[b]) * 100 : 0;
			if (b % 5 == 0 && b <= 50)
				printf(" %.2f", rms);
			if (b > 10) // (nearer there's too little water in view to average)
				worst = fmax(worst, fabs(rms - last));
			if (b >= 45)
				CHECK(rms == 0, "%d m away there's still a relief (%.3f cm)", b * 2, rms);
			last = rms;
		}
		printf("; at most %.2f cm between one 2 m and the next\n", worst);
		CHECK(worst < 0.6, "the relief jumps by %.2f cm from one distance to the next", worst);
		g_lagoon = false;
		for (float eye : { 0.05f, 0.3f, 2.5f })
			for (float pitch : { -60.0f, -2.0f })
			{
				SetCamera({ 0, 1, eye }, pitch);
				Settings hard;
				hard.waveDepth = hard.rippleDepth = 10;
				hard.strength = 3;
				hard.caustics = hard.ssr = 1;
				g_waveSize = 4;
				Frame f = Render(hard);
				double shift = 0, near_ = 0;
				for (size_t i = 0; i < f.waterT.size(); i++)
					if (f.waterT[i] < 1e29f)
					{
						const V3 d = PixelDir((float)(i % W), (float)(i / W));
						shift = fmax(shift, f.light[i * 4 + 3]), near_ = fmax(near_, -f.light[i * 4 + 3] / (f.waterT[i] * sqrtf(Dot(d, d))));
					}
				CHECK(AllFinite(f) && shift == shift, "eye %.2f m up, pitch %.0f: non-finite output", eye, pitch);
				CHECK(shift < kReliefShift * 1.01 && near_ < 0.51, "eye %.2f m up, pitch %.0f: the ray moves %.2f m on, %.2f of the way to the eye", eye, pitch, shift, near_);
				g_waveSize = 1;
			}
	}
	// To look at.
	g_step = true;
	for (int k = 0; k < 4; k++)
	{
		Settings s;
		s.waveDepth = (float)(k == 3 ? 1 : k);
		s.caustics = s.ssr = 1;
		s.debug = k == 3 ? 9 : 0;
		const char* const names[] = { "0", "1", "2", "view9" };
		char name[48];
		SetCamera({ 0, -1.5f, 2.0f }, -35);
		snprintf(name, sizeof(name), "relief_near_%s", names[k]);
		SavePng(name, Render(s));
		SetCamera({ 0, -6, 0.9f }, -6);
		snprintf(name, sizeof(name), "relief_grazing_%s", names[k]);
		SavePng(name, Render(s));
	}
	g_step = false;
	W = 320;
	H = 180;
	SetCamera();
}

int main(int argc, char** argv)
{
	HMODULE dc = LoadLibraryA("d3dcompiler_47.dll");
	g_compile = dc ? (PFN_Compile)GetProcAddress(dc, "D3DCompile") : nullptr;
	g_reflect = dc ? (PFN_Reflect)GetProcAddress(dc, "D3DReflect") : nullptr;
	if (!g_compile || !g_reflect)
		return printf("no d3dcompiler_47.dll\n"), 1;
	FILE* f = fopen("../../src/water/shaders/water.hlsl", "rb");
	if (!f)
		return printf("cannot read water.hlsl\n"), 1;
	char buf[4096];
	size_t n;
	while ((n = fread(buf, 1, sizeof(buf), f)) > 0)
		g_src.append(buf, n);
	fclose(f);
	g_src += kTestVs;
	g_bench = argc > 1 && !strcmp(argv[1], "bench");
	if (FAILED(D3D11CreateDevice(nullptr, g_bench ? D3D_DRIVER_TYPE_HARDWARE : D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &g_dev, nullptr, &g_ctx)))
		return printf("no WARP device\n"), 1;
	{
		ID3DBlob* vs = Compile("VS_Full", "vs_4_0");
		if (!vs)
			return 1;
		g_dev->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr, &g_vsFull);
		D3D11_INPUT_ELEMENT_DESC el = { "POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0 };
		g_dev->CreateInputLayout(&el, 1, vs->GetBufferPointer(), vs->GetBufferSize(), &g_layoutFull);
		vs->Release();
		const float tri[3][4] = { { -1, -1, 0, 1 }, { -1, 3, 0, 1 }, { 3, -1, 0, 1 } };
		D3D11_BUFFER_DESC bd = { sizeof(tri), D3D11_USAGE_DEFAULT, D3D11_BIND_VERTEX_BUFFER, 0, 0, 0 };
		D3D11_SUBRESOURCE_DATA sd = { tri, 0, 0 };
		g_dev->CreateBuffer(&bd, &sd, &g_vbFull);
	}
	{
		D3D11_SAMPLER_DESC sd = {};
		sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
		sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
		sd.MaxLOD = D3D11_FLOAT32_MAX;
		g_dev->CreateSamplerState(&sd, &g_point);
		sd.AddressU = sd.AddressV = D3D11_TEXTURE_ADDRESS_WRAP;
		g_dev->CreateSamplerState(&sd, &g_wrapPoint);
		sd.AddressU = sd.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
		sd.Filter = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT;
		g_dev->CreateSamplerState(&sd, &g_linearClamp);
		sd.AddressU = sd.AddressV = D3D11_TEXTURE_ADDRESS_WRAP;
		g_dev->CreateSamplerState(&sd, &g_wrapLinear);
		sd.Filter = D3D11_FILTER_ANISOTROPIC;
		sd.MaxAnisotropy = 8;
		sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
		g_dev->CreateSamplerState(&sd, &g_wrapAniso);
	}
	if (!MakePass(g_waves, "PS_Waves") || !MakePass(g_water, "PS_Water") || !MakePass(g_waterOnePass, "PS_Water", "WATER_ONE_PASS") ||
		!MakePass(g_splat, "PS_CausticsSplat") || !MakePass(g_filter, "PS_CausticsFilter") || !MakePass(g_preCaustics, "PS_PreCaustics") ||
		!MakePass(g_preSsr, "PS_PreSsr") || !MakePass(g_preSsrEven, "PS_PreSsr", "WATER_SSR_EVEN") || !MakePass(g_preSsrLow, "PS_PreSsrLow") ||
		!MakePass(g_preRelief, "PS_PreRelief") || !MakePass(g_preReliefSsr, "PS_PreReliefSsr") || !MakePass(g_preCausticsLow, "PS_PreCausticsLow") || !MakePass(g_prePass, "PS_PrePass"))
		return 1;
	SetCamera();

	{
		printf("== the waves' clock\n");
		WaveClock c;
		const double start = c.Advance(1000.0, 1.0); // the game has run a while
		double t = c.Advance(1000.1, 1.0);
		CHECK(start == 0 && fabs(t - 0.1) < 1e-9, "0.1 s at speed 1 moved the waves' time from %.4f to %.4f", start, t);
		t = c.Advance(1000.2, 3.0);
		CHECK(fabs(t - 0.4) < 1e-9, "0.1 s at speed 3 after it took their time to %.4f (expected 0.4)", t);
		CHECK(c.Advance(1000.3, 0.0) == t, "speed 0 didn't hold the waves still");
		t = c.Advance(1060.0, 1.0);
		CHECK(fabs(t - 0.4 - WaveClock::kMaxStep) < 1e-9, "a minute's pause took their time to %.4f", t);
	}

	if (g_bench)
	{
		// bench [width height]: not a test, its times mean something only against another version's.
		W = argc > 3 ? atoi(argv[2]) : 1920;
		H = argc > 3 ? atoi(argv[3]) : 1080;
		struct
		{
			const char* name;
			bool lagoon;
			V3 eye;
			float pitch;
		} const views[] = { { "canal, steep", false, { 0, -2, 2.2f }, -50 }, { "canal, from a quay", false, { 0, -6, 2.5f }, -18 },
			{ "open lagoon", true, { 0, -6, 2.5f }, -12 }, { "lagoon, high up", true, { 0, -6, 12 }, -25 } };
		for (int round = 0; round < 2; round++)
		{
			const double ms = GpuMs(1, [] { Target t = MakeCaustics(1, 45, 1, 1, CausticPatternDivisor(getenv("WATER_CAUSTICS_DIV") ? atoi(getenv("WATER_CAUSTICS_DIV")) : 1)); Free(t); });
			if (round)
				printf("the caustics' pattern: %.2f ms\n", ms);
		}
		for (int round = 0; round < 2; round++) // the first warms the driver up
			for (const auto& v : views)
				for (float depth : { 0.0f, 1.0f })
				{
					g_lagoon = v.lagoon;
					SetCamera(v.eye, v.pitch);
					Settings s;
					s.waveDepth = depth;
					s.rippleDepth = getenv("WATER_RIPPLES") ? (float)atof(getenv("WATER_RIPPLES")) : 0.0f;
					s.caustics = getenv("WATER_CAUSTICS") ? (float)atof(getenv("WATER_CAUSTICS")) : 1.0f;
					s.ssr = getenv("WATER_SSR") ? (float)atof(getenv("WATER_SSR")) : 1.0f;
					s.causticsDivisor = getenv("WATER_CAUSTICS_DIV") ? atoi(getenv("WATER_CAUSTICS_DIV")) : 1;
					s.ssrDivisor = getenv("WATER_SSR_DIV") ? atoi(getenv("WATER_SSR_DIV")) : 1;
					s.waveFresnel = 0.3f;
					Render(s);
					if (round)
						printf("%-20s wave depth %.0f: pre-pass %6.2f ms, water %6.2f ms, together %6.2f\n", v.name, depth, g_benchMs[0], g_benchMs[1],
							g_benchMs[0] + g_benchMs[1]);
				}
		return 0;
	}

	if (argc > 1 && !strcmp(argv[1], "lagoon"))
	{
		// Investigation: the open lagoon from a low camera, wave normals, a few frames apart.
		g_lagoon = true;
		W = 1920;
		H = 1080;
		SetCamera({ 0, -6, getenv("WATER_EYE") ? (float)atof(getenv("WATER_EYE")) : 3.0f }, argc > 2 ? (float)atof(argv[2]) : -4.0f);
		const int frames = getenv("WATER_FRAMES") ? atoi(getenv("WATER_FRAMES")) : 4;
		for (int k = 0; k < frames; k++)
		{
			Settings s;
			s.debug = argc > 3 ? atoi(argv[3]) : 1;
			s.strength = argc > 4 ? (float)atof(argv[4]) : 1.0f;
			g_waveSize = argc > 5 ? (float)atof(argv[5]) : 1.0f;
			g_windDir = argc > 6 ? (float)atof(argv[6]) : 45.0f;
			s.waveDepth = getenv("WATER_DEPTH") ? (float)atof(getenv("WATER_DEPTH")) : 0.0f;
			s.rippleDepth = getenv("WATER_RIPPLES") ? (float)atof(getenv("WATER_RIPPLES")) : 0.0f;
			s.ssr = getenv("WATER_SSR") ? (float)atof(getenv("WATER_SSR")) : 0.0f;
			if (getenv("WATER_BED"))
				sscanf(getenv("WATER_BED"), "%f,%f", &g_bedDepth, &g_bedEnd);
			if (getenv("WATER_RISE"))
				g_riseSet = sscanf(getenv("WATER_RISE"), "%f,%f", &g_riseY, &g_riseZ) == 2;
			if (getenv("WATER_FAR"))
				kLagoon = (float)atof(getenv("WATER_FAR"));
			if (getenv("WATER_UNDER"))
				g_underSet = sscanf(getenv("WATER_UNDER"), "%f,%f,%f,%f", &g_under.x, &g_under.y, &g_under.z, &g_domeBottom) >= 3;
			Frame fr = Render(s, 1.0 + k * 0.1);
			char name[32];
			snprintf(name, sizeof(name), "lagoon%d", k);
			SavePng(name, fr);
		}
		return 0;
	}

	if (argc > 1 && !strcmp(argv[1], "lowssr"))
	{
		TestLowSsr();
		TestLowCaustics();
		printf("%s\n", g_failures ? "FAILED" : "ALL PASSED");
		return g_failures ? 1 : 0;
	}
	if (argc > 1 && !strcmp(argv[1], "relief")) // these checks alone
	{
		TestRelief();
		return printf(g_failures ? "%d FAILURE(S)\n" : "the relief's checks passed\n", g_failures), g_failures ? 1 : 0;
	}

	TestWaves();
	for (int divisor : { 1, 2 })
		TestCaustics(divisor);
	TestRelief();
	TestLowSsr();
	TestLowCaustics();

	// ---- tiles: no wave on the tile's axes, no two waves in one direction ----
	{
		printf("== tiles: no wave on the tile's axes, no two in one direction (every wave size, wind every 5 degrees)\n");
		// Every tile is the same, so waves sharing a direction make straight lines across the whole
		// lagoon that a far pixel's long footprint doesn't average out (a grid in perspective).
		int problems = 0, cases = 0;
		for (float size = 0.25f; size <= 4.001f; size += 0.05f)
			for (int wind = 0; wind < 360; wind += 5)
			{
				Tile ta, tb;
				BuildTiles(size, (float)wind, ta, tb);
				cases++;
				for (const Tile* t : { &ta, &tb })
				{
					int dir[kWaves][2];
					for (int i = 0; i < kWaves; i++)
					{
						int m = (int)lroundf(t->waves[i].kx / 6.2831853f), n = (int)lroundf(t->waves[i].ky / 6.2831853f);
						if (m == 0 || n == 0)
						{
							problems++;
							continue;
						}
						int a = abs(m), b = abs(n);
						while (b)
						{
							int r = a % b;
							a = b;
							b = r;
						}
						dir[i][0] = m / a;
						dir[i][1] = n / a;
						if (dir[i][0] < 0)
							dir[i][0] = -dir[i][0], dir[i][1] = -dir[i][1];
						for (int j = 0; j < i; j++)
							problems += dir[j][0] == dir[i][0] && dir[j][1] == dir[i][1];
					}
				}
			}
		printf("  %d tile pairs, %d problems\n", cases, problems);
		CHECK(problems == 0, "%d waves on an axis or sharing a direction", problems);
	}

	// ---- flat ----
	{
		printf("== flat water against the CPU reference\n");
		Settings s;
		s.strength = 0;
		s.glints = 0;
		Frame fr = Render(s);
		SavePng("flat", fr);
		CHECK(AllFinite(fr), "non-finite output");
		int count = 0;
		double worst = 0;
		int wx = 0, wy = 0;
		for (int y = 0; y < (int)H; y++)
			for (int x = 0; x < (int)W; x++)
			{
				if (fr.waterT[(size_t)y * W + x] >= 1e29f)
					continue;
				float alpha;
				V3 r = Reference(x, y, fr, s, &alpha);
				const float* o = Px(fr.out, x, y);
				double e = fmax(fabs(o[0] - r.x), fmax(fabs(o[1] - r.y), fabs(o[2] - r.z)));
				if (e > worst)
					worst = e, wx = x, wy = y;
				count++;
			}
		printf("  %d water pixels, worst difference %.4f at (%d, %d)\n", count, worst, wx, wy);
		CHECK(count > W * H / 4, "too little water in view (%d pixels)", count);
		CHECK(worst < 0.01, "flat water differs from the reference by %.4f", worst);
	}

	// ---- waves ----
	{
		printf("== waves: refraction grows with depth, never pulls in what's above the water\n");
		Settings flat, s, strong;
		flat.strength = 0;
		flat.clarity = s.clarity = 20; // clear: the bend alone, not absorption's darkening of the deep side
		flat.debug = s.debug = strong.debug = 3; // under the surface only
		strong.refraction = 3;
		Frame f0 = Render(flat), f1 = Render(s), f3 = Render(strong);
		Settings shown;
		Frame fs = Render(shown);
		SavePng("waves", fs);
		SavePng("waves_under", f1);
		CHECK(AllFinite(f1) && AllFinite(fs) && AllFinite(f3), "non-finite output");
		// Mean change against flat water, in the shallow third (x < -1.5 m) and the deep third (> 1.5 m).
		double diff[2] = {}, cnt[2] = {};
		int red = 0;
		for (int y = 0; y < (int)H; y++)
			for (int x = 0; x < (int)W; x++)
			{
				float tw = f1.waterT[(size_t)y * W + x];
				if (tw >= 1e29f)
					continue;
				V3 p = g_eye + PixelDir((float)x, (float)y) * tw;
				int side = p.x < -1.5f ? 0 : p.x > 1.5f ? 1 : -1;
				const float *a = Px(f0.out, x, y), *b = Px(f1.out, x, y);
				if (side >= 0 && p.y < 12)
				{
					diff[side] += fabs(a[0] - b[0]) + fabs(a[1] - b[1]) + fabs(a[2] - b[2]);
					cnt[side]++;
				}
				const float* c = Px(f3.out, x, y);
				if (c[0] > 0.3f && c[0] > 3 * c[1])
					red++;
			}
		double shallow = diff[0] / (cnt[0] ? cnt[0] : 1), deep = diff[1] / (cnt[1] ? cnt[1] : 1);
		printf("  mean change from flat: shallow %.4f, deep %.4f; red pixels with refraction 3: %d\n", shallow, deep, red);
		// (The mean change saturates once the shift passes a checker square, so it can't show the full
		// ratio of the shifts, 2-3 x here.)
		CHECK(deep > 1.5 * shallow && deep > 0.002, "deep water should bend the view more than shallow water");
		CHECK(red == 0, "%d water pixels show the post's above-water red", red);
	}

	// ---- glints ----
	{
		printf("== glints: the sun low ahead\n");
		Settings s;
		s.sun = Norm({ 0.05f, 1.0f, 0.18f });
		Frame f = Render(s);
		SavePng("glints", f);
		CHECK(AllFinite(f), "non-finite output");
		// The mirror point of the sun is near the screen's middle column; count bright pixels there and
		// off to the sides.
		int middle = 0, sides = 0;
		float peak = 0;
		for (int y = 0; y < (int)H; y++)
			for (int x = 0; x < (int)W; x++)
			{
				if (f.waterT[(size_t)y * W + x] >= 1e29f)
					continue;
				float l = Lum(Px(f.out, x, y));
				peak = fmaxf(peak, l);
				if (l > 1.5f)
					(abs(x - (int)W / 2) < W / 6 ? middle : sides)++;
			}
		printf("  peak %.2f; pixels over 1.5: %d in the middle, %d at the sides\n", peak, middle, sides);
		CHECK(peak > 2.0f, "no HDR glint");
		CHECK(middle > 20 && middle > 4 * sides, "glints should gather on the sun's path");
	}

	// ---- murky ----
	{
		printf("== clarity: murky water hides the floor\n");
		Settings clear, murky;
		clear.strength = murky.strength = 0;
		clear.debug = murky.debug = 3; // under the surface only: no reflection varying with the angle
		clear.clarity = 10;
		murky.clarity = 0.5f;
		Frame fc = Render(clear), fm = Render(murky);
		SavePng("murky_under", fm);
		SavePng("clear_under", fc);
		// The checker's contrast in the deep half (x > 1 m, y 2-8 m): water pixels' luminance spread.
		// Water whose view rays reach the floor (further right they meet the wall at x = 4, some of it
		// just under the surface, which murky water rightly still shows); the 5th to 95th percentile.
		auto spread = [&](const Frame& f) {
			std::vector<float> l;
			for (int y = 0; y < (int)H; y++)
				for (int x = 0; x < (int)W; x++)
				{
					float tw = f.waterT[(size_t)y * W + x];
					if (tw >= 1e29f)
						continue;
					V3 p = g_eye + PixelDir((float)x, (float)y) * tw;
					if (p.x > 1.1f && p.x < 2.2f && p.y > -2 && p.y < 6)
						l.push_back(Lum(Px(f.out, x, y)));
				}
			std::sort(l.begin(), l.end());
			return l.empty() ? 0.0f : l[l.size() * 95 / 100] - l[l.size() * 5 / 100];
		};
		float c = spread(fc), m = spread(fm);
		printf("  floor contrast through deep water: clear %.4f, murky %.4f\n", c, m);
		CHECK(c > 5 * m, "murky water should hide the floor");
	}

	// ---- SSR, far away ----
	{
		// A low camera looking along the canal at a shallow angle, the far wall (orange) 300 m away: the
		// reflected rays run hundreds of metres before they meet it (in game: a far wall, hills, trees).
		// SSR must find it over most of the water (the debug view shows what SSR finds).
		printf("== SSR: a wall 300 m away, seen at a shallow angle\n");
		SetCamera({ 0.0f, -6.0f, 1.2f }, -3.0f, 1.0f);
		g_farY = 300;
		Settings s;
		s.debug = 5;
		s.ssr = 1;
		s.strength = 0.3f;
		Frame f = Render(s);
		SavePng("ssr_far", f);
		int water = 0, wall = 0, miss = 0;
		for (size_t i = 0; i < f.waterT.size(); i++)
		{
			if (f.waterT[i] >= 1e29f)
				continue;
			water++;
			const float* c = &f.out[i * 4];
			if (c[0] > 0.7f && c[1] > 0.35f && c[1] < 0.65f && c[2] < 0.3f)
				wall++;
			if (c[0] > 0.4f && c[1] < 0.1f && c[2] > 0.4f) // the debug view's magenta: nothing found
				miss++;
		}
		printf("  water pixels %d: the far wall %d (%.0f%%), nothing found %d (%.0f%%)\n", water, wall, 100.0 * wall / (water ? water : 1), miss,
			100.0 * miss / (water ? water : 1));
		CHECK(water > 1000 && wall > water / 3, "SSR found the far wall in only %d of %d water pixels", wall, water);
		// The noisy steps (TraceSsr's jit) find it as the even ones did: the last step still on the far end.
		{
			Settings e = s;
			e.ssrEven = true;
			Frame fe = Render(e);
			int wallE = 0;
			for (size_t i = 0; i < fe.waterT.size(); i++)
			{
				const float* c = &fe.out[i * 4];
				if (fe.waterT[i] < 1e29f && c[0] > 0.7f && c[1] > 0.35f && c[1] < 0.65f && c[2] < 0.3f)
					wallE++;
			}
			printf("  with even steps: the far wall %d (%.0f%%)\n", wallE, 100.0 * wallE / (water ? water : 1));
			CHECK(wall > wallE * 9 / 10, "the noisy steps found the far wall in %d water pixels, the even ones in %d", wall, wallE);
		}
		CHECK(miss < water / 5, "SSR found nothing in %d of %d water pixels", miss, water);
		// The same wall drawn without depth (the game's distant scenery may not write its z/w).
		printf("== SSR: the same wall without depth\n");
		g_farNoDepth = true;
		Frame fn = Render(s);
		SavePng("ssr_far_nodepth", fn);
		int wallN = 0, missN = 0;
		for (size_t i = 0; i < fn.waterT.size(); i++)
		{
			if (fn.waterT[i] >= 1e29f)
				continue;
			const float* c = &fn.out[i * 4];
			if (c[0] > 0.7f && c[1] > 0.35f && c[1] < 0.65f && c[2] < 0.3f)
				wallN++;
			if (c[0] > 0.4f && c[1] < 0.1f && c[2] > 0.4f)
				missN++;
		}
		printf("  the far wall %d (%.0f%%), nothing found %d (%.0f%%)\n", wallN, 100.0 * wallN / (water ? water : 1), missN, 100.0 * missN / (water ? water : 1));
		// Without depth it isn't found: left to the planar reflection (which has it), not taken from the
		// screen at the rays' far ends (near the horizon in game that's mostly empty: a lavender band).
		CHECK(wallN < water / 50, "SSR took the far wall without depth in %d of %d water pixels (should leave it to the planar one)", wallN, water);
		CHECK(missN > water / 3, "SSR found something in all but %d of %d water pixels (the wall without depth)", missN, water);
		g_farNoDepth = false;
		g_farY = 30;
		SetCamera();
	}

	// ---- SSR, rays straight down the screen ----
	{
		// Calm water and a level camera: every reflected ray keeps its screen x, so its way across is
		// only rounding, of either sign. A tiny negative one used to end the ray where it started.
		printf("== SSR: calm water, a level camera\n");
		SetCamera({ 0.0f, -6.0f, 1.2f }, 0.0f, 1.0f);
		g_farY = 300;
		Settings s;
		s.debug = 5;
		s.ssr = 1;
		s.strength = 0;
		Frame f = Render(s);
		SavePng("ssr_level", f);
		int water = 0, miss = 0;
		for (size_t i = 0; i < f.waterT.size(); i++)
		{
			if (f.waterT[i] >= 1e29f)
				continue;
			water++;
			const float* c = &f.out[i * 4];
			miss += c[0] > 0.4f && c[1] < 0.1f && c[2] > 0.4f; // magenta: nothing found
		}
		printf("  water pixels %d: nothing found in %d (%.0f%%)\n", water, miss, 100.0 * miss / (water ? water : 1));
		CHECK(water > 1000 && miss < water / 20, "SSR found nothing in %d of %d water pixels", miss, water);
		g_farY = 30;
		SetCamera();
	}

	// ---- SSR, a thin rail ----
	{
		// A rail thinner than the steps the reflected rays take across the screen (in game: railings,
		// ledges, bridge decks at 4K). With the same steps for every pixel, the water's rays all step
		// over it here (elsewhere: some rows find it and the next don't, bands moving with the camera).
		// With each pixel's steps started a different fraction of a step along, some pixels find it in
		// every frame, and over the frames TAA averages (golden ratio offsets) nearly all of them do.
		printf("== SSR: a rail thinner than a step, with even and with noisy steps\n");
		g_railH = 0.1f;
		W = 640;
		H = 360;
		SetCamera({ 0, -6, 6 }, -30.0f);
		Settings s;
		s.debug = 5;
		s.ssr = 1;
		s.strength = 0;
		s.glints = 0;
		// The water pixels whose (flat) reflection meets the rail.
		std::vector<char> want((size_t)W * H, 0);
		int wanted = 0;
		for (UINT y = 0; y < H; y++)
			for (UINT x = 0; x < W; x++)
			{
				V3 d = PixelDir((float)x, (float)y);
				float tw = CastWater(g_eye, d);
				if (tw >= CastScene(g_eye, d).t)
					continue;
				V3 p = g_eye + d * tw, r = { d.x, d.y, -d.z };
				Hit h = CastScene(p, r);
				if (h.colour.y > 0.8f && h.colour.x < 0.2f)
					want[(size_t)y * W + x] = 1, wanted++;
			}
		std::vector<char> any(want.size(), 0);
		auto count = [&](const Frame& f) {
			int found = 0;
			for (size_t i = 0; i < want.size(); i++)
			{
				const float* c = &f.out[i * 4];
				if (want[i] && c[1] > 0.7f && c[0] < 0.3f && c[2] < 0.4f)
					found++, any[i] = 1;
			}
			return found;
		};
		s.ssrEven = true;
		Frame fe = Render(s);
		const int foundEven = count(fe);
		SavePng("ssr_rail_even", fe);
		std::fill(any.begin(), any.end(), 0);
		s.ssrEven = false;
		Frame fn = Render(s);
		CHECK(AllFinite(fn), "non-finite output with the rail");
		SavePng("ssr_rail", fn);
		int fewest = count(fn);
		for (int k = 1; k < 8; k++)
		{
			s.frameOffset = (float)fmod(k * 0.6180339887498949, 1.0);
			fewest = std::min(fewest, count(Render(s)));
		}
		int found8 = 0;
		for (char c : any)
			found8 += c;
		printf("  %d water pixels reflect the rail: even steps find it in %d; noisy steps in at least %d a frame, %d (%.0f%%) in any of 8 frames\n",
			wanted, foundEven, fewest, found8, 100.0 * found8 / (wanted ? wanted : 1));
		CHECK(wanted > 60, "too little water reflects the rail (%d pixels)", wanted);
		CHECK(foundEven < wanted / 10, "the even steps found the rail in %d of %d pixels (the case should step over it)", foundEven, wanted);
		CHECK(fewest > wanted / 20, "the noisy steps found the rail in only %d of %d pixels in a frame", fewest, wanted);
		CHECK(found8 > wanted * 3 / 4, "over 8 frames the noisy steps found the rail in only %d of %d pixels", found8, wanted);
		g_railH = 0;
		W = 320;
		H = 180;
		SetCamera();
	}

	// ---- SSR, rays coming back towards the camera ----
	{
		// A camera looking steeply down at the water: the reflected rays climb the screen while their
		// depth shrinks. First the far wall behind the water, which they meet: the depth a ray covers in a
		// step used to be taken off the thickness when it shrinks, and the rays passed through the wall.
		// Then no wall, the sky, and a bar the rays pass behind: caught where they pass within the
		// thickness, as rays going away are, but nowhere further behind it.
		printf("== SSR: rays coming back towards the camera\n");
		W = 640;
		H = 360;
		SetCamera({ 0, 15.0f, 20.0f }, -45.0f, 0.6f);
		Settings s;
		s.debug = 5;
		s.ssr = 1;
		s.strength = 0;
		s.glints = 0;
		// The water pixels in view whose reflected ray comes back towards the camera, but not by so much
		// that it's faded out: calls fn with the pixel, the ray and what it meets.
		auto rays = [&](const Frame& f, auto fn) {
			for (UINT y = 0; y < H; y++)
				for (UINT x = 0; x < W; x++)
				{
					const size_t i = (size_t)y * W + x;
					if (f.waterT[i] >= 1e29f)
						continue;
					const V3 d = PixelDir((float)x, (float)y), p = g_eye + d * f.waterT[i], r = Norm({ d.x, d.y, -d.z });
					const float back = -Dot(r, g_fwd);
					if (back > 0.05f && back < 0.32f)
						fn(&f.out[i * 4], p, r, CastScene(p, r));
				}
		};
		Frame fw = Render(s);
		SavePng("ssr_back", fw);
		int wanted = 0, found = 0;
		rays(fw, [&](const float* c, V3 p, V3 r, const Hit& h) {
			const V3 q = p + r * h.t - g_eye;
			const float zq = Dot(q, g_fwd), u = 0.5f + 0.5f * Dot(q, g_right) / zq * g_p00, v = 0.5f - 0.5f * Dot(q, g_up) / zq * g_p11;
			if (p.y + r.y * h.t < 29.9f || fminf(fminf(u, 1 - u), fminf(v, 1 - v)) < 0.04f || CastScene(g_eye, q).t < 0.999f)
				return; // not the wall, or faded out at the screen's edge, or hidden from the camera
			wanted++;
			found += c[1] > 0.03f; // the debug view: magenta where nothing's found
		});
		s.farWall = false;
		Frame f0 = Render(s); // the sky alone: what the bar adds to it was caught by the bar
		g_railH = 0.6f;
		g_railY = 28.0f;
		g_railZ = 7.0f;
		Frame fb = Render(s);
		SavePng("ssr_back_bar", fb);
		int behind = 0, near_ = 0, wrong = 0;
		rays(fb, [&](const float* c, V3 p, V3 r, const Hit& h) {
			if (h.t < 1e29f)
				return; // meets something: only the ones to the sky
			// How far behind the bar the ray passes on the screen, at the least, over the thickness (c_Ssr.zw).
			float over = 1e30f;
			for (int k = 0; k < 1000; k++)
			{
				const V3 o = p + r * (0.03f * k) - g_eye;
				const float zo = Dot(o, g_fwd);
				const Hit b = zo > 0.2f ? CastScene(g_eye, o * (1.0f / zo)) : Hit();
				if (b.colour.y > 0.8f && zo > b.t)
					over = fminf(over, zo - b.t - (0.3f + 0.02f * zo));
			}
			if (over > 1e29f)
				return;
			const float* c0 = &f0.out[c - fb.out.data()];
			const bool hit = c[1] > 0.03f && c0[1] < 0.03f;
			behind += over > 0.02f;
			wrong += over > 0.02f && hit;
			near_ += over <= 0.02f && hit;
		});
		printf("  the wall: found in %d of %d water pixels (%.0f%%); the bar: %d rays pass further behind it than the thickness, "
			   "caught in %d (and %d nearer ones)\n",
			found, wanted, 100.0 * found / (wanted ? wanted : 1), behind, wrong, near_);
		CHECK(AllFinite(fw) && AllFinite(fb), "non-finite output");
		CHECK(wanted > 500 && found > wanted * 3 / 4, "SSR found the wall in only %d of %d water pixels whose rays come back", found, wanted);
		CHECK(behind > 500 && wrong == 0, "SSR took %d of %d rays passing far behind the bar for hits", wrong, behind);
		g_railH = 0;
		g_railY = 15;
		g_railZ = 0.6f;
		W = 320;
		H = 180;
		SetCamera();
	}

	// ---- the pre-pass ----
	{
		printf("== the pre-pass: as one pass would, and each effect as it is alone\n");
		// The largest and the mean difference of two images.
		auto apart = [](const std::vector<float>& a, const std::vector<float>& b, double* mean = nullptr) {
			double worst = 0, sum = 0;
			for (size_t i = 0; i < a.size(); i++)
			{
				const double d = fabs(a[i] - b[i]);
				worst = d == d ? fmax(worst, d) : 1e30;
				sum += d;
			}
			if (mean)
				*mean = sum / a.size();
			return worst;
		};
		for (int cam = 0; cam < 3; cam++)
		{
			if (cam == 1)
				SetCamera({ 0.0f, -6.0f, 1.2f }, -3.0f), g_farY = 300;
			if (cam == 2)
				SetCamera({ 0, 15.0f, 20.0f }, -45.0f, 0.6f), g_farY = 30;
			Settings two, one;
			two.ssr = one.ssr = 1;
			two.frameOffset = one.frameOffset = 0.3f;
			two.stripes = one.stripes = true;
			one.onePass = true;
			double mean;
			for (int view : { 0, 5 }) // the image, and the hits themselves (from above the Fresnel hides them)
			{
				two.debug = one.debug = view;
				Frame f2 = Render(two), f1 = Render(one);
				const double worst = apart(f2.out, f1.out, &mean);
				Settings off = two;
				off.ssr = 0;
				const double shows = apart(f2.out, Render(off).out);
				printf("  camera %d, view %d: two passes against one: %.5f at most, %.7f on average (the reflections change it by up to %.3f)\n", cam, view,
					worst, mean, shows);
				CHECK(worst < 2e-3 && mean < 5e-5, "camera %d, view %d: the pre-pass's reflections aren't those of one pass", cam, view);
				CHECK(shows > (view ? 0.3 : 0.005), "camera %d, view %d: no reflections to compare", cam, view);
			}
		}
		SetCamera();
		// Both, either and neither.
		auto with = [](float caustics, float ssr, int view, bool nan) {
			Settings s;
			s.caustics = caustics;
			s.ssr = ssr;
			s.debug = view;
			s.shadeCaustics = 0.5f;
			s.halfShade = true;
			s.nanTargets = nan;
			return Render(s);
		};
		Frame both = with(1, 1, 0, false), noSsr = with(1, 0, 0, false), noCaustics = with(0, 1, 0, false), neither = with(0, 0, 0, false);
		CHECK(AllFinite(both) && AllFinite(noSsr) && AllFinite(noCaustics) && AllFinite(neither), "non-finite output");
		CHECK(apart(both.light, noSsr.light) == 0 && apart(both.ssr, noCaustics.ssr) == 0, "the pre-pass makes something else for both than for each");
		CHECK(apart(both.out, noSsr.out) > 0.02 && apart(both.out, noCaustics.out) > 0.02 && apart(noSsr.out, neither.out) > 0.02 &&
				  apart(noCaustics.out, neither.out) > 0.02,
			"caustics or reflections don't show in one of the combinations");
		CHECK(apart(with(1, 0, 0, true).out, noSsr.out) == 0 && apart(with(0, 1, 0, true).out, noCaustics.out) == 0 && apart(with(0, 0, 0, true).out, neither.out) == 0,
			"an effect that's off reads its target");
		float alpha = 0;
		int drawn = 0;
		for (size_t i = 0; i < both.waterT.size(); i++)
		{
			alpha = fmaxf(alpha, fabsf(both.light[i * 4 + 3]));
			drawn += both.light[i * 4] != 1.0f;
			if (both.waterT[i] >= 1e29f) // off the water: as cleared
				CHECK(both.light[i * 4] == 1 && both.light[i * 4 + 1] == 1 && both.light[i * 4 + 2] == 1 && both.ssr[i * 4 + 3] == 0, "the pre-pass drew off the water");
		}
		CHECK(alpha == 0 && drawn > 1000, "the caustics' alpha isn't 0 (%.3f), or no caustics (%d pixels)", alpha, drawn);
		// The views: normals, depths and what's under the surface don't know of the reflections, nor the
		// reflections of the caustics; with both on each view shows what it does with its own effect alone.
		CHECK(apart(with(1, 1, 1, false).out, with(0, 0, 1, false).out) == 0, "view 1 (normals) changes with the effects");
		CHECK(apart(with(1, 1, 2, false).out, with(0, 0, 2, false).out) == 0, "view 2 (depths) changes with the effects");
		CHECK(apart(with(1, 1, 3, false).out, with(1, 0, 3, false).out) == 0, "view 3 (under the surface) changes with the reflections");
		CHECK(apart(with(1, 1, 4, false).out, with(0, 1, 4, false).out) == 0, "view 4 (reflection) changes with the caustics");
		CHECK(apart(with(1, 1, 5, false).out, with(0, 1, 5, false).out) == 0, "view 5 (reflections' hits) changes with the caustics");
		CHECK(apart(with(1, 1, 7, false).out, with(1, 0, 7, false).out) == 0, "view 7 (caustics) changes with the reflections");
		CHECK(apart(with(1, 1, 8, false).out, with(1, 0, 8, false).out) == 0, "view 8 (the scene marked) changes with the reflections");
		// With their effect off: 5 all magenta, 7 all grey, 8 the scene as it is.
		Frame v5 = with(0, 0, 5, true), v7 = with(0, 0, 7, true), v8 = with(0, 0, 8, true), v8on = with(1, 1, 8, false);
		int marks = 0, plain = 0, wrong = 0;
		for (size_t i = 0; i < v5.waterT.size(); i++)
		{
			if (v5.waterT[i] >= 1e29f)
				continue;
			const float *a = &v5.out[i * 4], *b = &v7.out[i * 4], *c = &v8.out[i * 4], *d = &v8on.out[i * 4], *scene = &v5.scene[i * 4];
			wrong += fabsf(a[0] - 0.6f) > 1e-3f || a[1] != 0 || fabsf(a[2] - 0.6f) > 1e-3f || b[0] != 0.5f || b[1] != 0.5f || b[2] != 0.5f;
			for (int k = 0; k < 3; k++)
				wrong += fabsf(c[k] - scene[k]) > 1e-3f;
			const bool same = fabsf(d[0] - scene[0]) < 1e-3f && fabsf(d[1] - scene[1]) < 1e-3f && fabsf(d[2] - scene[2]) < 1e-3f;
			const bool red = d[0] == 1 && d[1] == 0 && d[2] == 0, green = d[0] == 0 && d[1] == 1 && d[2] == 0, magenta = d[0] == 1 && d[1] == 0 && d[2] == 1;
			marks += !same && (red || green || magenta);
			plain += same;
			wrong += !same && !(red || green || magenta);
		}
		printf("  view 8 with half the canal in shade: %d pixels striped, %d as the game drew them\n", marks, plain);
		CHECK(wrong == 0, "views 5, 7 or 8 are wrong in %d places with the effects off, or 8 with them on", wrong);
		CHECK(marks > 200 && plain > 5 * marks, "view 8's stripes: %d pixels, %d plain", marks, plain);
	}

	// ---- debug views ----
	{
		printf("== debug views\n");
		for (int v = 1; v < 10; v++)
		{
			if (v == 6) // which water draw: a shader of its own
				continue;
			Settings s;
			s.debug = v;
			s.caustics = 1; // every view works with all on
			s.waveDepth = v == 9 ? 1.0f : 0.0f;
			s.ssr = 1;
			Frame f = Render(s);
			char name[32];
			snprintf(name, sizeof(name), "debug%d", v);
			SavePng(name, f);
			CHECK(AllFinite(f), "debug view %d: non-finite output", v);
		}
	}

	// ---- night ----
	{
		printf("== night brightness: lifts the water in the dark, never in the day\n");
		Settings day0, day4;
		day4.night = 4;
		day4.nightRefl = 4;
		Frame d0 = Render(day0), d4 = Render(day4);
		double dayDiff = 0;
		for (size_t i = 0; i < d0.out.size(); i++)
			dayDiff = fmax(dayDiff, fabs(d0.out[i] - d4.out[i]));
		Settings n[3];
		const float levels[3] = { 0, 1, 4 };
		double lum[3] = {};
		Frame fn[3];
		for (int k = 0; k < 3; k++)
		{
			n[k].light = 0.05f;
			n[k].night = levels[k];
			fn[k] = Render(n[k]);
			CHECK(AllFinite(fn[k]), "night %g: non-finite output", levels[k]);
			int cnt = 0;
			for (int y = 0; y < (int)H; y++)
				for (int x = 0; x < (int)W; x++)
					if (fn[k].waterT[(size_t)y * W + x] < 1e29f)
					{
						lum[k] += Lum(Px(fn[k].out, x, y));
						cnt++;
					}
			lum[k] /= cnt ? cnt : 1;
		}
		SavePng("night0", fn[0], 1.0f / 0.05f);
		SavePng("night1", fn[1], 1.0f / 0.05f);
		SavePng("night4", fn[2], 1.0f / 0.05f);
		printf("  day: night brightness 4 changes the output by %.2g; night water luminance %.5f (0), %.5f (1), %.5f (4)\n", dayDiff, lum[0],
			lum[1], lum[2]);
		CHECK(dayDiff == 0, "night brightness changes the water in daylight (by %g)", dayDiff);
		CHECK(lum[1] > 1.1 * lum[0] && lum[2] > 1.3 * lum[1], "night brightness should lift the water in the dark");
		// Night reflections: the reflection alone (debug view 4) doubled at 1, at night only.
		Settings r0, r1;
		r0.light = r1.light = 0.05f;
		r0.debug = r1.debug = 4;
		r1.nightRefl = 1;
		Frame fr0 = Render(r0), fr1 = Render(r1);
		double a = 0, b = 0;
		for (size_t i = 0; i < fr0.waterT.size(); i++)
			if (fr0.waterT[i] < 1e29f)
			{
				a += Lum(&fr0.out[i * 4]);
				b += Lum(&fr1.out[i * 4]);
			}
		printf("  night reflections 1: the reflection x %.3f\n", a > 0 ? b / a : 0.0);
		CHECK(a > 0 && b > 1.6 * a, "night reflections should lift the reflection at night");
	}

	// ---- tint ----
	{
		printf("== tint: the water body and what's seen through it take the hue\n");
		Settings plain, same, blue;
		plain.strength = same.strength = blue.strength = 0;
		plain.debug = same.debug = blue.debug = 3; // under the surface
		same.tint[0] = same.tint[1] = same.tint[2] = 1;
		blue.tint[0] = 0.6f;
		blue.tint[2] = 1.6f;
		Frame fp = Render(plain), fb = Render(blue);
		Settings blueShown;
		blueShown.tint[0] = 0.6f;
		blueShown.tint[2] = 1.6f;
		SavePng("tint_blue", Render(blueShown));
		// The blue share of the colour seen through deep water (x > 1 m), and through shallow (x < -2 m).
		auto blueShare = [&](const Frame& f, bool deep) {
			double b = 0, all = 0;
			for (int y = 0; y < (int)H; y++)
				for (int x = 0; x < (int)W; x++)
				{
					float tw = f.waterT[(size_t)y * W + x];
					if (tw >= 1e29f)
						continue;
					V3 p = g_eye + PixelDir((float)x, (float)y) * tw;
					if (deep ? p.x > 1.0f : p.x < -2.0f)
					{
						const float* c = Px(f.out, x, y);
						b += c[2];
						all += c[0] + c[1] + c[2];
					}
				}
			return all > 0 ? b / all : 0.0;
		};
		double pd = blueShare(fp, true), bd = blueShare(fb, true), ps = blueShare(fp, false), bs = blueShare(fb, false);
		printf("  blue share through deep water %.3f -> %.3f, shallow %.3f -> %.3f\n", pd, bd, ps, bs);
		CHECK(bd > pd + 0.05, "a blue tint should turn deep water blue");
		CHECK(bs > ps && bs - ps < bd - pd, "the tint should show more through deep water than shallow");
	}

	// ---- screen-space reflections ----
	{
		printf("== screen-space reflections: the post shows in them, the sky is left to the planar reflection\n");
		Settings off, on;
		off.strength = on.strength = 0;
		off.glints = on.glints = 0;
		off.farWall = on.farWall = false; // the sky at the top
		on.ssr = 1;
		Frame f0 = Render(off), f1 = Render(on);
		CHECK(AllFinite(f1), "non-finite output with SSR");
		// The post (red above the water, x 0.5-0.9, y 3-3.4) reflected in the water in front of it; and
		// the water in the middle (away from the walls and the post), whose reflection is the sky: the
		// rays meet nothing, so SSR leaves the planar reflection there unchanged.
		int post = 0, skyPx = 0;
		double skyDiff = 0, skyBlue = 0;
		for (int y = 0; y < (int)H; y++)
			for (int x = 0; x < (int)W; x++)
			{
				float tw = f0.waterT[(size_t)y * W + x];
				if (tw >= 1e29f)
					continue;
				V3 p = g_eye + PixelDir((float)x, (float)y) * tw;
				const float *a = Px(f0.out, x, y), *b = Px(f1.out, x, y);
				if (p.x > 0.3f && p.x < 1.1f && p.y < 3.0f && b[0] - a[0] > 0.03f && b[1] - a[1] < -0.03f)
					post++;
				if (p.x > -1.5f && p.x < 0.2f && p.y > 10.0f)
				{
					skyDiff = fmax(skyDiff, fabs(b[0] - a[0]));
					skyBlue += b[2] - a[2];
					skyPx++;
				}
			}
		skyBlue /= skyPx ? skyPx : 1;
		printf("  the post's reflection: %d pixels; reflecting the sky (%d pixels), red changes by %.4f, blue by %.4f on average\n", post, skyPx, skyDiff, skyBlue);
		CHECK(post > 30, "the post should show in the screen-space reflection");
		CHECK(skyPx > 100 && skyDiff < 2e-3 && fabs(skyBlue) < 1e-3, "where the reflection is the sky, SSR should leave the planar one");
		SavePng("ssr_flat_off", f0);
		SavePng("ssr_flat", f1);
		Settings wavy, wavyOff;
		wavy.ssr = 1;
		Frame fw = Render(wavy);
		CHECK(AllFinite(fw), "non-finite output with SSR and waves");
		SavePng("ssr", fw);
		SavePng("ssr_off", Render(wavyOff));
		Settings reflOnly = wavy;
		reflOnly.debug = 4; // reflection + glints
		Frame fr = Render(reflOnly);
		CHECK(AllFinite(fr), "non-finite reflection view with SSR");
		SavePng("ssr_reflection", fr);
	}

	// ---- caustics on the canal's floor ----
	{
		printf("== caustics on the canal's floor\n");
		W = 960;
		H = 540;
		SetCamera();
		Settings off, on, strong, shade0, shade;
		off.clarity = on.clarity = strong.clarity = shade0.clarity = shade.clarity = 20;
		on.caustics = shade.caustics = 1;
		strong.caustics = 2;
		off.debug = on.debug = strong.debug = shade0.debug = shade.debug = 3; // under the surface only
		shade0.lit = shade.lit = false;
		Frame f0 = Render(off), f1 = Render(on), f2 = Render(strong), s0 = Render(shade0), s1 = Render(shade);
		CHECK(AllFinite(f1) && AllFinite(f2), "non-finite output with caustics");
		double lum0 = 0, lum1 = 0, d1 = 0, d2 = 0, dShade = 0;
		int cnt = 0;
		for (size_t i = 0; i < f0.waterT.size(); i++)
			if (f0.waterT[i] < 1e29f)
			{
				const float a = Lum(&f0.out[i * 4]), b = Lum(&f1.out[i * 4]);
				lum0 += a, lum1 += b, cnt++;
				d1 += fabs(b - a) / fmaxf(a, 1e-3f);
				d2 += fabs(Lum(&f2.out[i * 4]) - a) / fmaxf(a, 1e-3f);
				dShade = fmax(dShade, fabs(Lum(&s1.out[i * 4]) - Lum(&s0.out[i * 4])));
			}
		printf("  mean light x %.3f; mean change %.3f, at strength 2 %.3f; in shadow at most %.5f\n", lum1 / lum0, d1 / cnt, d2 / cnt, dShade);
		CHECK(fabs(lum1 / lum0 - 1) < 0.05, "the caustics change the mean light under the water by x %.3f", lum1 / lum0);
		CHECK(d1 / cnt > 0.04 && d2 > 1.5 * d1, "the caustics hardly show");
		CHECK(dShade < 1e-4, "caustics in the sun's shadow (%.5f)", dShade);
		// Where they land: the caustics alone (view 7) against the pattern looked up for the floor points
		// the CPU finds under each pixel, near the camera (where a pixel is no bigger than the pattern's).
		Settings alone = on;
		alone.debug = 7;
		alone.clarity = 1e6f;
		Frame fa = Render(alone);
		Target t = MakeCaustics(1.0f, 45.0f, 1.0, 1.0f);
		std::vector<float> level = Read(t, 0);
		Free(t);
		double sa = 0, sb = 0, saa = 0, sbb = 0, sab = 0;
		int n = 0;
		for (UINT y = 0; y < H; y++)
			for (UINT x = 0; x < W; x++)
			{
				const size_t i = (size_t)y * W + x;
				const V3 d = PixelDir((float)x, (float)y);
				const Hit h = CastScene(g_eye, d);
				const V3 p = g_eye + d * h.t;
				if (fa.waterT[i] >= 1e29f || h.t > 9 || p.x < -3.8f || p.x > 3.8f || fabsf(p.z - FloorZ(p.x)) > 1e-3f)
					continue;
				const float hx = on.sun.x / 1.333f, hy = on.sun.y / 1.333f, hz = sqrtf(1 - hx * hx - hy * hy), depth = -p.z;
				const double u = (p.x + hx / hz * depth) / kTileA, v = (p.y + hy / hz * depth) / kTileA;
				const double k = std::min(std::max((double)(logf(depth / kCausticDepth0) / logf(kCausticRatio)), 0.0), 2.999);
				const double fx = (u - floor(u)) * kCausticSize - 0.5, fy = (v - floor(v)) * kCausticSize - 0.5;
				double want = 0;
				for (int j = 0; j < 4; j++)
				{
					const int tx = ((int)floor(fx) + (j & 1)) & (kCausticSize - 1), ty = ((int)floor(fy) + (j >> 1)) & (kCausticSize - 1);
					const float* q = &level[((size_t)ty * kCausticSize + tx) * 4];
					const double wx = fx - floor(fx), wy = fy - floor(fy);
					want += (q[(int)k] * (1 - (k - (int)k)) + q[(int)k + 1] * (k - (int)k)) * (j & 1 ? wx : 1 - wx) * (j >> 1 ? wy : 1 - wy);
				}
				const double got = fa.out[i * 4 + 1] * 2;
				sa += got, sb += want, saa += got * got, sbb += want * want, sab += got * want, n++;
			}
		const double corr = (sab - sa * sb / n) / sqrt((saa - sa * sa / n) * (sbb - sb * sb / n));
		printf("  on the floor near the camera (%d pixels): correlation with where the CPU puts them %.3f\n", n, corr);
		CHECK(n > 5000 && corr > 0.85, "the caustics don't land where they should (correlation %.3f over %d pixels)", corr, n);
		SavePng("caustics_alone", fa);
		// Half the canal in shade: what counts is the shade on the floor there, not on the water in front.
		{
			printf("== caustics take the shade on the thing itself\n");
			Settings h = alone;
			h.halfShade = true;
			Frame a = Render(h);
			h.shadeCaustics = 0.5f;
			Frame b = Render(h);
			double inShade = 0, inSun = 0, inShadeSet = 0;
			int nShade = 0, nSun = 0, apart = 0;
			for (UINT y = 0; y < H; y++)
				for (UINT x = 0; x < W; x++)
				{
					const size_t i = (size_t)y * W + x;
					const V3 d = PixelDir((float)x, (float)y);
					const Hit hit = CastScene(g_eye, d);
					const V3 p = g_eye + d * hit.t, q = g_eye + d * a.waterT[i];
					if (a.waterT[i] >= 1e29f || hit.t > 9 || p.x < -3.8f || p.x > 3.8f || fabsf(p.z - FloorZ(p.x)) > 1e-3f)
						continue;
					const float there = p.x - h.sun.x / h.sun.z * p.z;
					if (fabsf(there) < 0.15f)
						continue;
					apart += (there > 0) != (q.x > 0);
					const double v = fabs(a.out[i * 4 + 1] * 2 - 1);
					if (there < 0)
						inShade = fmax(inShade, v), inShadeSet += fabs(b.out[i * 4 + 1] * 2 - 1), nShade++;
					else
						inSun += v, nSun++;
				}
			printf("  sunlit floor %.3f (%d pixels), shaded at most %.5f, with the setting at 0.5 %.3f (%d pixels); %d pixels where the water in front "
				   "is lit the other way\n", inSun / nSun, nSun, inShade, inShadeSet / nShade, nShade, apart);
			CHECK(apart > 500, "the test doesn't tell the floor's shade from the surface's");
			CHECK(nShade > 1000 && inShade < 1e-3, "caustics on the shaded floor (%.5f)", inShade);
			CHECK(nSun > 1000 && inSun / nSun > 0.05, "no caustics on the sunlit floor");
			CHECK(inShadeSet / nShade > 0.03 && inShadeSet / nShade < inSun / nSun, "CausticsInShade doesn't show, or as strong as in the sun");
			SavePng("caustics_halfshade", b);
		}
		Settings show;
		show.caustics = 1;
		SavePng("caustics", Render(show));
		show.caustics = 0;
		SavePng("caustics_off", Render(show));
		W = 320;
		H = 180;
		SetCamera();
	}

	// ---- close up ----
	{
		// About 1.4 mm per pixel on the water, as close to the water as 4K gets (a tile B texel spans
		// several pixels): the normals PS_Water renders against the waves summed on the CPU. Filtering
		// the tiles' texels shows as an error that repeats on the texel grid (facets, dimples).
		printf("== close up: rendered wave normals against the exact sum of the waves\n");
		SetCamera({ 0.3f, 1.0f, 0.9f }, -55.0f, 5.0f);
		Settings s;
		s.debug = 1;
		const double time = 1.0;
		Frame f = Render(s, time);
		Tile ta, tb;
		BuildTiles(1.0f, 45.0f, ta, tb);
		std::vector<float> got((size_t)W * H * 2, 0), exact((size_t)W * H * 2, 0);
		double err2 = 0, slope2 = 0;
		int n = 0;
		for (int y = 0; y < (int)H; y++)
			for (int x = 0; x < (int)W; x++)
			{
				size_t i = (size_t)y * W + x;
				float tw = f.waterT[i];
				if (tw >= 1e29f)
					continue;
				V3 p = g_eye + PixelDir((float)x, (float)y) * tw;
				float sx, sy;
				ExactSlope(ta, tb, p.x, p.y, time, s.strength, sx, sy);
				V3 ne = Norm({ -sx, -sy, 1 });
				const float* o = Px(f.out, x, y);
				float gx = o[0] * 2 - 1, gy = o[1] * 2 - 1;
				got[i * 2] = gx;
				got[i * 2 + 1] = gy;
				exact[i * 2] = ne.x;
				exact[i * 2 + 1] = ne.y;
				err2 += (gx - ne.x) * (gx - ne.x) + (gy - ne.y) * (gy - ne.y);
				slope2 += ne.x * ne.x + ne.y * ne.y;
				n++;
			}
		const double rmsErr = sqrt(err2 / (n ? n : 1)), rmsN = sqrt(slope2 / (n ? n : 1));
		printf("  %d pixels: normal tilt RMS %.4f, error against the exact waves RMS %.4f (%.1f%%)\n", n, rmsN, rmsErr,
			100.0 * rmsErr / (rmsN > 0 ? rmsN : 1));
		SaveNormalsPng("closeup_normals", got, 2.5f);
		SaveNormalsPng("closeup_exact", exact, 2.5f);
		CHECK(n > (int)(W * H / 2), "too little water in the close up (%d pixels)", n);
		CHECK(rmsErr < 0.1 * rmsN, "the close-up normals are %.1f%% off the waves they sample (texel facets)", 100.0 * rmsErr / rmsN);
		Settings look;
		look.stripes = true;
		look.sun = Norm({ 0.05f, 1.0f, 0.5f });
		Frame fl = Render(look, time);
		SavePng("closeup", fl);
		CHECK(AllFinite(fl), "non-finite output close up");
		SetCamera();
	}

	printf(g_failures ? "%d FAILURE(S)\n" : "all water WARP checks passed\n", g_failures);
	return g_failures ? 1 : 0;
}
