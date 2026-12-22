// GPU benchmark of the fullscreen passes: two versions of the shaders side by side on the real GPU.
// Not part of run_tests.sh (its times mean something only on a real GPU). It runs the ps_3_0 bytecode on
// Direct3D 11, translated instruction by instruction (Translate): that also works while no monitor is
// attached or the session is disconnected, when Direct3D 9 has no adapter at all.
//
//   gpu_bench.exe <old src folder> <new src folder> [width height] [filter]
//
// Both folders are laid out like this repo's src/ (e.g. from `git worktree add ../old main`). Every pass
// runs on the same inputs (a ray traced street under a low sun, the camera moving a little per frame)
// with the old and the new shader; printed are the GPU time of each (timestamp queries, the median of
// many alternating runs) and how far the new picture is from the old one.
#include <windows.h>
#include <d3d11.h>
#include <d3dcommon.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <algorithm>
#include <functional>
#include <map>
#include <string>
#include <vector>
#include <atomic>
#include <thread>
#include "core/camera.h"
#include "sm3.h"
#include "vol/noise.h"

static ID3D11Device* dev;
static ID3D11DeviceContext* ctx;
static UINT ScrW = 1920, ScrH = 1080;
static std::string g_dir[2];
static const char* g_filter = "";
#define CHECK(x) \
	do \
	{ \
		HRESULT hr_ = (x); \
		if (FAILED(hr_)) \
		{ \
			printf("FAILED line %d: 0x%08lX\n", __LINE__, hr_); \
			exit(1); \
		} \
	} while (0)

// ---- Shaders -------------------------------------------------------------------------------------

typedef HRESULT(WINAPI* PFN_Compile)(const void*, SIZE_T, const char*, const void*, void*, const char*, const char*, UINT, UINT, ID3DBlob**, ID3DBlob**);
static PFN_Compile g_compile;

static ID3DBlob* Compile(const std::string& src, const char* entry, const char* profile)
{
	ID3DBlob *code = nullptr, *err = nullptr;
	if (FAILED(g_compile(src.data(), src.size(), entry, nullptr, nullptr, entry, profile, 1u << 15, 0, &code, &err)))
	{
		printf("%s (%s): %s\n", entry, profile, err ? (const char*)err->GetBufferPointer() : "?");
		exit(1);
	}
	return code;
}

static std::string ReadFile(const std::string& path)
{
	std::string s;
	FILE* f = fopen(path.c_str(), "rb");
	if (!f)
	{
		printf("cannot read %s\n", path.c_str());
		exit(1);
	}
	char buf[4096];
	size_t n;
	while ((n = fread(buf, 1, sizeof(buf), f)) > 0)
		s.append(buf, n);
	fclose(f);
	return s;
}

// ps_3_0 bytecode as Direct3D 11 HLSL, one statement per instruction, so what is timed is the program
// the plugin ships (its branches, loops and fetches), not what the compiler would make of the same
// source for a newer shader model. Covers what the fullscreen passes use; anything else stops the run.
static std::string Translate(const DWORD* code, const char* name)
{
	std::vector<Inst> insts;
	size_t end;
	if (!Parse(code, insts, end))
	{
		printf("%s: not ps_3_0\n", name);
		exit(1);
	}
	std::string decl, body, defs, samplers;
	bool volume[16] = {}, colour[4] = {};
	int loops = 0;
	auto num = [](DWORD d) {
		char b[40];
		snprintf(b, sizeof(b), "asfloat(0x%08Xu)", (unsigned)d);
		return std::string(b);
	};
	auto reg = [&](DWORD t) {
		const int type = RegType(t), n = RegNum(t);
		const std::string s = std::to_string(n);
		switch (type)
		{
		case REG_TEMP: return "r" + s;
		case REG_CONST: return "c" + s;
		case REG_COLOROUT: colour[n] = true; return "oC" + s;
		case 17: return std::string("vPos");
		case 7: return "i" + s;
		}
		printf("%s: register type %d not handled\n", name, type);
		exit(1);
	};
	const char* xyzw = "xyzw";
	auto src = [&](DWORD t, int comps = 4) { // a source, swizzled, with its modifier
		std::string s = reg(t) + ".";
		for (int k = 0; k < comps; k++)
			s += xyzw[SwzComp(t, k)];
		switch (SrcMod(t))
		{
		case 0: return s;
		case 1: return "(-" + s + ")";
		case 0xB: return "abs(" + s + ")";
		case 0xC: return "(-abs(" + s + "))";
		}
		printf("%s: source modifier %d not handled\n", name, SrcMod(t));
		exit(1);
	};
	static const char* const kCmp[] = { "?", ">", "==", ">=", "<", "!=", "<=" };
	for (const Inst& in : insts)
	{
		const DWORD* p = code + in.pos + 1;
		const char* cmp = kCmp[(code[in.pos] >> 16) & 7];
		std::string v; // the value of a float4 expression
		switch (in.op)
		{
		case OP_COMMENT: continue;
		case OP_DCL:
			if (RegType(p[1]) == REG_SAMPLER)
				volume[RegNum(p[1])] = ((p[0] >> 27) & 15) == 4;
			continue;
		case OP_DEF:
			defs += "\tstatic const float4 c" + std::to_string(RegNum(p[0])) + " = float4(" + num(p[1]) + ", " + num(p[2]) + ", " + num(p[3]) + ", " + num(p[4]) + ");\n";
			continue;
		case OP_DEFI:
			defs += "\tstatic const int4 i" + std::to_string(RegNum(p[0])) + " = int4(" + std::to_string((int)p[1]) + ", 0, 0, 0);\n";
			continue;
		case OP_REP:
		{
			const std::string l = "l" + std::to_string(loops++);
			body += "\t[loop] for (int " + l + " = 0; " + l + " < " + reg(p[0]) + ".x; " + l + "++) {\n";
			continue;
		}
		case OP_ENDREP:
		case OP_ENDIF: body += "\t}\n"; continue;
		case OP_ELSE: body += "\t} else {\n"; continue;
		case OP_IFC: body += "\t[branch] if (" + src(p[0], 1) + " " + cmp + " " + src(p[1], 1) + ") {\n"; continue;
		case OP_BREAKC: body += "\t[branch] if (" + src(p[0], 1) + " " + cmp + " " + src(p[1], 1) + ") break;\n"; continue;
		case OP_BREAK: body += "\tbreak;\n"; continue;
		case OP_MOV: v = src(p[1]); break;
		case OP_ADD: v = src(p[1]) + " + " + src(p[2]); break;
		case OP_MUL: v = src(p[1]) + " * " + src(p[2]); break;
		case OP_MAD: v = src(p[1]) + " * " + src(p[2]) + " + " + src(p[3]); break;
		case OP_LRP: v = "lerp(" + src(p[3]) + ", " + src(p[2]) + ", " + src(p[1]) + ")"; break;
		case OP_RCP: v = "(1.0 / " + src(p[1], 1) + ").xxxx"; break;
		case OP_RSQ: v = "rsqrt(abs(" + src(p[1], 1) + ")).xxxx"; break;
		case OP_EXP: v = "exp2(" + src(p[1], 1) + ").xxxx"; break;
		case OP_LOG: v = "log2(abs(" + src(p[1], 1) + ")).xxxx"; break;
		case OP_POW: v = "pow(abs(" + src(p[1], 1) + "), " + src(p[2], 1) + ").xxxx"; break;
		case OP_FRC: v = "frac(" + src(p[1]) + ")"; break;
		case OP_ABS: v = "abs(" + src(p[1]) + ")"; break;
		case OP_MIN: v = "min(" + src(p[1]) + ", " + src(p[2]) + ")"; break;
		case OP_MAX: v = "max(" + src(p[1]) + ", " + src(p[2]) + ")"; break;
		case OP_DP3: v = "dot(" + src(p[1], 3) + ", " + src(p[2], 3) + ").xxxx"; break;
		case OP_DP4: v = "dot(" + src(p[1]) + ", " + src(p[2]) + ").xxxx"; break;
		case OP_DP2ADD: v = "(dot(" + src(p[1], 2) + ", " + src(p[2], 2) + ") + " + src(p[3], 1) + ").xxxx"; break;
		case OP_CRS: v = "float4(cross(" + src(p[1], 3) + ", " + src(p[2], 3) + "), 0)"; break;
		case OP_NRM: v = src(p[1]) + " * rsqrt(dot(" + src(p[1], 3) + ", " + src(p[1], 3) + "))"; break;
		case OP_CMP: v = "(" + src(p[1]) + " >= 0 ? " + src(p[2]) + " : " + src(p[3]) + ")"; break;
		case OP_SINCOS: v = "float4(cos(" + src(p[1], 1) + "), sin(" + src(p[1], 1) + "), 0, 0)"; break;
		case OP_TEXLDL:
		{
			const std::string s = std::to_string(RegNum(p[2]));
			v = "t" + s + ".SampleLevel(s" + s + ", (" + src(p[1]) + ")." + (volume[RegNum(p[2])] ? "xyz" : "xy") + ", (" + src(p[1]) + ").w)";
			break;
		}
		default: printf("%s: instruction 0x%X not handled\n", name, in.op); exit(1);
		}
		if (p[0] & (1u << 20))
			v = "saturate(" + v + ")";
		std::string mask;
		for (int k = 0; k < 4; k++)
			if (DstMask(p[0]) & (1 << k))
				mask += xyzw[k];
		body += "\t" + reg(p[0]) + "." + mask + " = (" + v + ")." + mask + ";\n";
	}
	std::string consts;
	for (int k = 0; k < 224; k++)
		consts += "\tfloat4 c" + std::to_string(k) + ";\n"; // (the def'd ones are hidden by locals)
	for (int k = 0; k < 16; k++)
		samplers += (volume[k] ? "Texture3D t" : "Texture2D t") + std::to_string(k) + " : register(t" + std::to_string(k) + "); SamplerState s" + std::to_string(k) +
			" : register(s" + std::to_string(k) + ");\n";
	std::string temps = "\tfloat4 vPos = float4(pos.xy - 0.5, 0, 0);\n";
	for (int k = 0; k < 32; k++)
		temps += "\tfloat4 r" + std::to_string(k) + " = 0;\n";
	std::string outs;
	for (int k = 0; k < 4; k++)
		if (colour[k] || k == 0)
			outs += ", out float4 oC" + std::to_string(k) + " : SV_Target" + std::to_string(k);
	std::string init;
	for (int k = 0; k < 4; k++)
		if (colour[k] || k == 0)
			init += "\toC" + std::to_string(k) + " = 0;\n";
	return "cbuffer C : register(b0) {\n" + consts + "};\n" + samplers + "void main(float4 pos : SV_Position" + outs + ")\n{\n" + defs + temps + init + body + "}\n";
}

// v = 0: the old folder's shader, 1: the new one's.
static ID3D11PixelShader* Ps(int v, const char* file, const char* entry)
{
	static std::map<std::string, ID3D11PixelShader*> cache;
	const std::string key = g_dir[v] + "/" + file + ":" + entry;
	auto it = cache.find(key);
	if (it != cache.end())
		return it->second;
	ID3DBlob* sm3 = Compile(ReadFile(g_dir[v] + "/" + file), entry, "ps_3_0");
	ID3DBlob* sm5 = Compile(Translate((const DWORD*)sm3->GetBufferPointer(), entry), "main", "ps_5_0");
	ID3D11PixelShader* ps = nullptr;
	CHECK(dev->CreatePixelShader(sm5->GetBufferPointer(), sm5->GetBufferSize(), nullptr, &ps));
	return cache[key] = ps;
}

// ---- Textures ------------------------------------------------------------------------------------

enum Format
{
	RGBA16F = DXGI_FORMAT_R16G16B16A16_FLOAT,
	RG16F = DXGI_FORMAT_R16G16_FLOAT,
	R32F = DXGI_FORMAT_R32_FLOAT
};

struct Tex
{
	ID3D11Texture2D* t = nullptr;
	ID3D11ShaderResourceView* srv = nullptr;
	ID3D11RenderTargetView* rtv = nullptr;
	UINT w = 0, h = 0;
	Format f = RGBA16F;
};

static Tex MakeRt(UINT w, UINT h, Format f = RGBA16F)
{
	Tex x;
	const D3D11_TEXTURE2D_DESC d = { w, h, 1, 1, (DXGI_FORMAT)f, { 1, 0 }, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0, 0 };
	CHECK(dev->CreateTexture2D(&d, nullptr, &x.t));
	CHECK(dev->CreateShaderResourceView(x.t, nullptr, &x.srv));
	CHECK(dev->CreateRenderTargetView(x.t, nullptr, &x.rtv));
	x.w = w;
	x.h = h;
	x.f = f;
	return x;
}

static uint16_t ToHalf(float f)
{
	uint32_t x;
	memcpy(&x, &f, 4);
	const uint32_t s = (x >> 16) & 0x8000;
	const int e = (int)((x >> 23) & 0xFF) - 112;
	if (e <= 0)
		return (uint16_t)s;
	if (e >= 31)
		return (uint16_t)(s | 0x7BFF);
	return (uint16_t)(s | (e << 10) | ((x >> 13) & 0x3FF));
}

static float FromHalf(uint16_t h)
{
	const int e = (h >> 10) & 31, m = h & 1023;
	const float v = e == 0 ? ldexpf((float)m, -24) : e == 31 ? (m ? NAN : INFINITY) : ldexpf((float)(m + 1024), e - 25);
	return h & 0x8000 ? -v : v;
}

static UINT Channels(Format f) { return f == R32F ? 1 : f == RG16F ? 2 : 4; }

static void Upload(Tex& x, const std::vector<float>& d)
{
	if (x.f == R32F)
	{
		ctx->UpdateSubresource(x.t, 0, nullptr, d.data(), x.w * 4, 0);
		return;
	}
	std::vector<uint16_t> h(d.size());
	for (size_t i = 0; i < d.size(); i++)
		h[i] = ToHalf(d[i]);
	ctx->UpdateSubresource(x.t, 0, nullptr, h.data(), x.w * Channels(x.f) * 2, 0);
}

static std::vector<float> Download(const Tex& x)
{
	const D3D11_TEXTURE2D_DESC sd = { x.w, x.h, 1, 1, (DXGI_FORMAT)x.f, { 1, 0 }, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0 };
	ID3D11Texture2D* st;
	CHECK(dev->CreateTexture2D(&sd, nullptr, &st));
	ctx->CopyResource(st, x.t);
	D3D11_MAPPED_SUBRESOURCE m;
	CHECK(ctx->Map(st, 0, D3D11_MAP_READ, 0, &m));
	const UINT n = x.w * Channels(x.f);
	std::vector<float> d((size_t)n * x.h);
	for (UINT y = 0; y < x.h; y++)
	{
		const char* row = (const char*)m.pData + (size_t)y * m.RowPitch;
		for (UINT i = 0; i < n; i++)
			d[(size_t)y * n + i] = x.f == R32F ? ((const float*)row)[i] : FromHalf(((const uint16_t*)row)[i]);
	}
	ctx->Unmap(st, 0);
	st->Release();
	return d;
}

// ---- Running a pass --------------------------------------------------------------------------------

enum Filter
{
	POINT_CLAMP,
	LINEAR_CLAMP,
	LINEAR_BORDER,
	TRILINEAR_WRAP,
	LINEAR_WRAP
};

struct In
{
	ID3D11ShaderResourceView* t;
	Filter f;
	In(const Tex& x, Filter f = POINT_CLAMP) : t(x.srv), f(f) {}
	In(ID3D11ShaderResourceView* t, Filter f = POINT_CLAMP) : t(t), f(f) {}
};
static const In kNone((ID3D11ShaderResourceView*)nullptr);

static float g_consts[224][4];
static void SetConsts(UINT r, const float* v, UINT n) { memcpy(g_consts[r], v, n * 16); }

static void Bind(const std::vector<In>& in)
{
	static ID3D11SamplerState* samplers[5];
	static ID3D11Buffer* cb;
	if (!cb)
	{
		static const D3D11_FILTER fl[5] = { D3D11_FILTER_MIN_MAG_MIP_POINT, D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT, D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT,
			D3D11_FILTER_MIN_MAG_MIP_LINEAR, D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT };
		static const D3D11_TEXTURE_ADDRESS_MODE ad[5] = { D3D11_TEXTURE_ADDRESS_CLAMP, D3D11_TEXTURE_ADDRESS_CLAMP, D3D11_TEXTURE_ADDRESS_BORDER,
			D3D11_TEXTURE_ADDRESS_WRAP, D3D11_TEXTURE_ADDRESS_WRAP };
		for (int k = 0; k < 5; k++)
		{
			const D3D11_SAMPLER_DESC d = { fl[k], ad[k], ad[k], ad[k], 0, 1, D3D11_COMPARISON_NEVER, { 0, 0, 0, 0 }, 0, D3D11_FLOAT32_MAX };
			CHECK(dev->CreateSamplerState(&d, &samplers[k]));
		}
		const D3D11_BUFFER_DESC b = { sizeof(g_consts), D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0 };
		CHECK(dev->CreateBuffer(&b, nullptr, &cb));
	}
	ctx->UpdateSubresource(cb, 0, nullptr, g_consts, 0, 0);
	ctx->PSSetConstantBuffers(0, 1, &cb);
	for (UINT s = 0; s < 8; s++)
	{
		ID3D11ShaderResourceView* t = s < in.size() ? in[s].t : nullptr;
		ctx->PSSetShaderResources(s, 1, &t);
		ctx->PSSetSamplers(s, 1, &samplers[s < in.size() ? in[s].f : POINT_CLAMP]);
	}
}

static void Target(const Tex& t, const Tex* t1)
{
	ID3D11ShaderResourceView* none[8] = {};
	ctx->PSSetShaderResources(0, 8, none);
	ID3D11RenderTargetView* r[2] = { t.rtv, t1 ? t1->rtv : nullptr };
	ctx->OMSetRenderTargets(2, r, nullptr);
	const D3D11_VIEWPORT vp = { 0, 0, (float)t.w, (float)t.h, 0, 1 };
	ctx->RSSetViewports(1, &vp);
}

template <class T> static T Get(ID3D11Query* q)
{
	T v = {};
	while (ctx->GetData(q, &v, sizeof(v), 0) == S_FALSE)
		;
	return v;
}

static double TimeDraws()
{
	static ID3D11Query *a, *b, *dj;
	if (!a)
	{
		const D3D11_QUERY_DESC ts = { D3D11_QUERY_TIMESTAMP, 0 }, d = { D3D11_QUERY_TIMESTAMP_DISJOINT, 0 };
		CHECK(dev->CreateQuery(&ts, &a));
		CHECK(dev->CreateQuery(&ts, &b));
		CHECK(dev->CreateQuery(&d, &dj));
	}
	const int n = 4;
	ctx->Begin(dj);
	ctx->End(a);
	for (int i = 0; i < n; i++)
		ctx->Draw(3, 0);
	ctx->End(b);
	ctx->End(dj);
	const UINT64 t0 = Get<UINT64>(a), t1 = Get<UINT64>(b);
	const D3D11_QUERY_DATA_TIMESTAMP_DISJOINT d = Get<D3D11_QUERY_DATA_TIMESTAMP_DISJOINT>(dj);
	return (double)(t1 - t0) * 1000.0 / (double)d.Frequency / n;
}

struct Variant
{
	ID3D11PixelShader* ps;
	std::vector<In> in;
	const Tex* extra = nullptr; // a second render target
};
static Variant Var(int v, const char* file, const char* entry, const std::vector<In>& in, const Tex* extra = nullptr)
{
	return { Ps(v, file, entry), in, extra };
}

static double g_total[2];

// Draws one version of a pass, not timed (an input only that version's next pass reads).
static void Draw(const Tex& out, const Variant& v)
{
	Target(out, v.extra);
	Bind(v.in);
	ctx->PSSetShader(v.ps, nullptr, 0);
	ctx->Draw(3, 0);
}

// Times one pass, old and new, each drawing into its own target, and compares them. Leaves the old
// result in `out` (the next pass's input), so both versions always see the same inputs.
static void Pass(const char* name, Tex& out, const Variant& a, const Variant& b, double share = 1.0)
{
	const bool timed = strstr(name, g_filter) != nullptr;
	static std::map<std::pair<std::pair<UINT, UINT>, int>, Tex> spare;
	Tex& o2 = spare[{ { out.w, out.h }, (int)out.f }];
	if (!o2.t)
		o2 = MakeRt(out.w, out.h, out.f);
	const Tex* outs[2] = { &out, &o2 };
	const Variant* v[2] = { &a, &b };
	std::vector<double> t[2];
	// The driver compiles a shader quickly at first and better in the background once it is used.
	for (int k = 0; timed && k < 2; k++)
		for (int pass = 0; pass < 2; pass++, Sleep(250))
			for (const DWORD start = GetTickCount(); GetTickCount() - start < 250;)
			{
				Target(*outs[k], v[k]->extra);
				Bind(v[k]->in);
				ctx->PSSetShader(v[k]->ps, nullptr, 0);
				TimeDraws();
			}
	for (int r = 0; r < (timed ? 15 : 1); r++)
		for (int k = 0; k < 2; k++)
		{
			Target(*outs[k], v[k]->extra);
			Bind(v[k]->in);
			ctx->PSSetShader(v[k]->ps, nullptr, 0);
			const double ms = TimeDraws();
			if (r || !timed)
				t[k].push_back(ms);
		}
	if (!timed)
		return;
	for (auto& x : t)
		std::sort(x.begin(), x.end());
	const double m0 = t[0][t[0].size() / 2], m1 = t[1][t[1].size() / 2];
	g_total[0] += m0 * share;
	g_total[1] += m1 * share;
	const std::vector<float> p = Download(out), q = Download(o2);
	double sum = 0, mx = 0, mag = 0;
	size_t off = 0, bad = 0;
	for (size_t i = 0; i < p.size(); i++)
	{
		if (!(fabsf(q[i]) < 1e30f) && fabsf(p[i]) < 1e30f)
		{
			bad++;
			continue;
		}
		const double d = fabs((double)p[i] - q[i]);
		if (!(d < 1e30))
			continue;
		sum += d;
		mag += fabs(p[i]);
		mx = std::max(mx, d);
		off += d > 0.004 * std::max(1.0, fabs((double)p[i]));
	}
	printf("%-26s %8.3f %8.3f ms  %+6.1f%%   diff: mean %.1e of the mean, max %.3g, %.4f%% of values off by > 0.4%%%s\n", name, m0, m1,
		(m1 / m0 - 1) * 100, sum / std::max(mag, 1e-9), mx, 100.0 * off / p.size(), bad ? "  NAN/INF!" : "");
}

static void Both(const char* name, Tex& out, const char* file, const char* entry, const std::vector<In>& in, double share = 1.0)
{
	Pass(name, out, Var(0, file, entry, in), Var(1, file, entry, in), share);
}

static void Const(UINT r, std::initializer_list<float> v)
{
	std::vector<float> d(v);
	d.resize((d.size() + 3) / 4 * 4);
	SetConsts(r, d.data(), (UINT)d.size() / 4);
}

// ---- The scene ---------------------------------------------------------------------------------------

struct V3
{
	double x, y, z;
	V3 operator+(V3 o) const { return { x + o.x, y + o.y, z + o.z }; }
	V3 operator*(double s) const { return { x * s, y * s, z * s }; }
};
static double Dot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
static V3 Cross(V3 a, V3 b) { return { a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x }; }
static V3 Norm(V3 a) { return a * (1 / sqrt(Dot(a, a))); }

struct Box
{
	V3 lo, hi;
	float col[3];
};
static std::vector<Box> g_boxes;

static void MakeScene()
{
	uint32_t s = 7;
	auto rnd = [&]() { return (s = s * 1664525u + 1013904223u) / 4294967296.0; };
	for (int side = -1; side <= 1; side += 2) // a street along x between two rows of houses
		for (double x = -20; x < 260;)
		{
			const double w = 6 + rnd() * 10, h = 6 + rnd() * 12, gap = rnd() < 0.4 ? 3 : 0, set = rnd() * 1.5;
			const double y0 = side > 0 ? 6 + set : -26, y1 = side > 0 ? 26 : -6 - set;
			g_boxes.push_back({ { x, y0, 0 }, { x + w, y1, h }, { (float)(0.4 + 0.4 * rnd()), (float)(0.35 + 0.3 * rnd()), 0.3f } });
			// A ledge, and posts in front.
			g_boxes.push_back({ { x + 1, side > 0 ? y0 - 0.6 : y1, 3 }, { x + w - 1, side > 0 ? y0 : y1 + 0.6, 3.3 }, { 0.5f, 0.45f, 0.4f } });
			g_boxes.push_back({ { x + 2, side * 4.0 - 0.1, 0 }, { x + 2.2, side * 4.0 + 0.1, 3 }, { 0.3f, 0.2f, 0.1f } });
			x += w + gap;
		}
	for (int i = 0; i < 25; i++) // crates
	{
		const double x = 3 + rnd() * 60, y = -5 + rnd() * 10, z = 0.3 + rnd();
		if (fabs(y) > 0.8)
			g_boxes.push_back({ { x, y, 0 }, { x + z, y + z, z }, { 0.6f, 0.4f, 0.2f } });
	}
	g_boxes.push_back({ { 3.6, -0.3, 0 }, { 3.9, 0.3, 1.8 }, { 0.8f, 0.8f, 0.75f } }); // the player
}

// Runs f(row) for every row, on all the CPU's threads.
template <class F> static void Rows(UINT n, F f)
{
	std::vector<std::thread> th;
	std::atomic<UINT> next{ 0 };
	for (unsigned k = 0; k < std::max(1u, std::thread::hardware_concurrency()); k++)
		th.emplace_back([&] {
			for (UINT y; (y = next++) < n;)
				f(y);
		});
	for (auto& x : th)
		x.join();
}

static double Trace(V3 o, V3 d, V3& n, int& id) // id: -2 nothing, -1 the ground, else a box
{
	double best = 1e9;
	id = -2;
	if (d.z < 0 && o.z > 0)
	{
		best = -o.z / d.z;
		n = { 0, 0, 1 };
		id = -1;
	}
	for (size_t i = 0; i < g_boxes.size(); i++)
	{
		const Box& b = g_boxes[i];
		double t0 = 1e-6, t1 = best;
		V3 nn = {};
		const double O[3] = { o.x, o.y, o.z }, D[3] = { d.x, d.y, d.z }, L[3] = { b.lo.x, b.lo.y, b.lo.z }, Hi[3] = { b.hi.x, b.hi.y, b.hi.z };
		bool hit = true;
		for (int k = 0; k < 3 && hit; k++)
		{
			if (fabs(D[k]) < 1e-12)
			{
				hit = O[k] > L[k] && O[k] < Hi[k];
				continue;
			}
			double a = (L[k] - O[k]) / D[k], c = (Hi[k] - O[k]) / D[k];
			if (a > c)
				std::swap(a, c);
			if (a > t0)
			{
				t0 = a;
				const double sg = D[k] > 0 ? -1.0 : 1.0;
				nn = { k == 0 ? sg : 0, k == 1 ? sg : 0, k == 2 ? sg : 0 };
			}
			t1 = std::min(t1, c);
			hit = t0 <= t1;
		}
		if (hit && t0 > 1e-5 && t0 < best)
		{
			best = t0;
			n = nn;
			id = (int)i;
		}
	}
	return best;
}

static const V3 kSun = Norm({ 0.45, -0.5, 0.62 });

static core::Camera MakeCamera(int frame)
{
	const V3 eye = { 0.06 * frame, 0.02 * frame, 1.9 };
	const V3 f = Norm({ 1, 0.05 + 0.006 * frame, 0.03 }), r = Norm(Cross(f, { 0, 0, 1 })), u = Cross(r, f);
	const double n = 0.1, fa = 2000, A = fa / (fa - n), B = -n * A, P11 = 1.9, P00 = P11 * ScrH / ScrW;
	const double rows[4][4] = { { P00 * r.x, P00 * r.y, P00 * r.z, -P00 * Dot(r, eye) }, { P11 * u.x, P11 * u.y, P11 * u.z, -P11 * Dot(u, eye) },
		{ A * f.x, A * f.y, A * f.z, B - A * Dot(f, eye) }, { f.x, f.y, f.z, -Dot(f, eye) } };
	float vp[16];
	for (int i = 0; i < 16; i++)
		vp[i] = (float)rows[i / 4][i % 4];
	const float id[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
	core::Camera c;
	char why[200];
	if (!core::CameraFromMatrices(vp, id, c, why, sizeof(why)))
	{
		printf("camera: %s\n", why);
		exit(1);
	}
	return c;
}

struct Frame
{
	core::Camera cam, raster;
	float jx, jy; // jitter, pixels
	Tex zw, colour, indirect, sun, geo, halfZ, water;
};

static Frame MakeFrame(int n)
{
	Frame F;
	static const float J[2][2] = { { 0.25f, -0.3f }, { -0.2f, 0.1f } };
	F.jx = J[n & 1][0];
	F.jy = J[n & 1][1];
	F.cam = MakeCamera(n);
	F.raster = core::Jittered(F.cam, 2 * F.jx / ScrW, -2 * F.jy / ScrH);
	const core::CameraFloats& c = F.raster.f;
	std::vector<float> zw((size_t)ScrW * ScrH), col((size_t)ScrW * ScrH * 4), ind((size_t)ScrW * ScrH * 4), sun((size_t)ScrW * ScrH * 4);
	const V3 R = { c.right[0], c.right[1], c.right[2] }, U = { c.up[0], c.up[1], c.up[2] }, Fwd = { c.forward[0], c.forward[1], c.forward[2] };
	const V3 eye = { F.raster.eye[0], F.raster.eye[1], F.raster.eye[2] };
	Rows(ScrH, [&](UINT y) {
		for (UINT x = 0; x < ScrW; x++)
		{
			const double nx = 2.0 * x / ScrW - 1, ny = 1 - 2.0 * y / ScrH;
			const V3 d = R * ((nx - c.P02) / c.P00) + U * ((ny - c.P12) / c.P11) + Fwd;
			V3 nrm;
			int id;
			const double t = Trace(eye, d, nrm, id);
			const size_t i = (size_t)y * ScrW + x;
			if (id == -2 || t > 1900)
			{
				const V3 dn = Norm(d);
				const float g = (float)(0.6 + 0.6 * dn.z), s = (float)pow(std::max(Dot(dn, kSun), 0.0), 200.0) * 20;
				zw[i] = 1.0f;
				col[i * 4] = 0.5f * g + s;
				col[i * 4 + 1] = 0.7f * g + s;
				col[i * 4 + 2] = 1.0f * g + s;
				continue;
			}
			const V3 p = eye + d * t;
			zw[i] = (float)(F.raster.A + F.raster.B / t);
			V3 n2;
			int id2;
			const double nl = Dot(nrm, kSun);
			const bool lit = nl > 0 && Trace(p + nrm * 1e-4, kSun, n2, id2) >= 1e8;
			const float brick = ((int)floor(p.x * 4) + (int)floor(p.y * 4) + (int)floor(p.z * 6)) & 1 ? 1.0f : 0.8f;
			const uint32_t hash = (uint32_t)((int)floor(p.x * 60) * 73856093) ^ (uint32_t)((int)floor(p.y * 60) * 19349663) ^ (uint32_t)((int)floor(p.z * 60) * 83492791);
			const float grain = 0.9f + 0.2f * (float)(hash % 97) / 97;
			for (int k = 0; k < 3; k++)
			{
				const float a = (id < 0 ? 0.5f : g_boxes[id].col[k]) * brick * grain;
				ind[i * 4 + k] = a * (0.35f + 0.1f * k);
				sun[i * 4 + k] = lit ? a * (float)nl * (2.4f - 0.3f * k) : 0;
				col[i * 4 + k] = ind[i * 4 + k] + sun[i * 4 + k];
			}
			col[i * 4 + 3] = 1;
			// The shading normal: octahedral + 2, bumped a little.
			const V3 b = Norm(nrm + V3{ 0.15 * sin(p.x * 23 + p.z * 11), 0.15 * sin(p.y * 19), 0.1 * sin(p.x * 7 + p.y * 13) });
			const double s = fabs(b.x) + fabs(b.y) + fabs(b.z);
			double ox = b.x / s, oy = b.y / s;
			if (b.z < 0)
			{
				const double tx = (1 - fabs(oy)) * (ox >= 0 ? 1 : -1);
				oy = (1 - fabs(ox)) * (oy >= 0 ? 1 : -1);
				ox = tx;
			}
			ind[i * 4 + 3] = (float)ox + 2;
			sun[i * 4 + 3] = (float)oy + 2;
		}
	});
	F.zw = MakeRt(ScrW, ScrH, R32F);
	F.colour = MakeRt(ScrW, ScrH);
	F.indirect = MakeRt(ScrW, ScrH);
	F.sun = MakeRt(ScrW, ScrH);
	F.geo = MakeRt((ScrW + 1) / 2, (ScrH + 1) / 2);
	F.halfZ = MakeRt((ScrW + 1) / 2, (ScrH + 1) / 2, R32F);
	Upload(F.zw, zw);
	Upload(F.colour, col);
	Upload(F.indirect, ind);
	Upload(F.sun, sun);
	return F;
}

// The sun's shadow atlas: 4 cascades side by side, coarsest first (like the game's).
static const float kRange[4] = { 120, 50, 20, 8 };
static float g_light[3][4];

static Tex MakeAtlas(UINT S)
{
	const V3 z = kSun, x = Norm(Cross({ 0, 0, 1 }, z)), y = Cross(z, x);
	const V3 axes[3] = { x, y, z };
	for (int k = 0; k < 3; k++)
	{
		g_light[k][0] = (float)axes[k].x;
		g_light[k][1] = (float)axes[k].y;
		g_light[k][2] = (float)axes[k].z;
	}
	std::vector<float> d((size_t)S * 4 * S);
	for (int c = 0; c < 4; c++)
		Rows(S, [&](UINT j) {
			for (UINT i = 0; i < S; i++)
			{
				const double lx = ((i + 0.5) / S * 2 - 1) * kRange[c], ly = (1 - (j + 0.5) / S * 2) * kRange[c];
				V3 n;
				int id;
				const double t = Trace(x * lx + y * ly + z * 300, z * -1.0, n, id);
				d[(size_t)j * S * 4 + c * S + i] = id == -2 ? 0.0f : (float)((300 - t) * 0.001 + 0.5);
			}
		});
	Tex a = MakeRt(S * 4, S, R32F);
	Upload(a, d);
	return a;
}

// ---- The passes, with the constants the plugin sets ------------------------------------------------

static const char* kAo = "shaders/ao.hlsl";
static const char* kGeo = "core/shaders/geoprep.hlsl";
static const char* kGi = "ssgi/shaders/ssgi.hlsl";
static const char* kVol = "vol/shaders/volumetrics.hlsl";
static const char* kTaa = "taa/shaders/taa.hlsl";
static const char* kMb = "mb/shaders/motionblur.hlsl";
static const char* kWat = "water/shaders/water.hlsl";

static float FW() { return (float)ScrW; }
static float FH() { return (float)ScrH; }

static void GeoPrep(Frame& F)
{
	const core::CameraFloats& c = F.raster.f;
	const float hw = (float)((ScrW + 1) / 2), hh = (float)((ScrH + 1) / 2);
	Const(0, { FW(), FH(), 1 / FW(), 1 / FH(), hw, hh, 1 / hw, 1 / hh, c.A, c.B, c.P00, c.P11, c.P02, c.P12, 0, 0, c.right[0], c.right[1], c.right[2], 0,
		c.up[0], c.up[1], c.up[2], 0, c.forward[0], c.forward[1], c.forward[2], 0 });
	const std::vector<In> in = { F.zw, F.indirect, F.sun };
	Pass("geoprep", F.geo, Var(0, kGeo, "PS_GeoPrepNormals", in), Var(1, kGeo, "PS_GeoPrepNormals", in, &F.halfZ));
}

static void Ao(Frame& F)
{
	const core::CameraFloats& c = F.raster.f;
	const UINT hw = (ScrW + 1) / 2, hh = (ScrH + 1) / 2;
	const float fw = (float)hw, fh = (float)hh;
	auto toSun = [&](const float a[3]) { return (float)(a[0] * kSun.x + a[1] * kSun.y + a[2] * kSun.z); };
	Const(0, { FW(), FH(), 1 / FW(), 1 / FH(), fw, fh, 1 / fw, 1 / fh, c.A, c.B, c.P00, c.P11, c.P02, c.P12, 0, 0, 1.0f, 0.5f * c.P00 * ScrW, 0.1f * ScrH, 0.6f,
		0.5f, 0, 1, 0, toSun(c.right), toSun(c.up), toSun(c.forward), 0.5f, 0.05f, 0.01f, 1.0f, 0.002f, 1, 1, 0, 0 });
	Tex ao0 = MakeRt(hw, hh), ao1 = MakeRt(hw, hh), comp = MakeRt(ScrW, ScrH);
	Pass("ao: gtao + contact", ao0, Var(0, kAo, "PS_GTAO", { F.zw, F.geo }), Var(1, kAo, "PS_GTAO", { F.zw, F.geo, F.halfZ }));
	Both("ao: blur across", ao1, kAo, "PS_Blur", { F.zw, ao0 });
	Const(5, { 0.5f, 0, 0, 1 });
	Both("ao: blur down", ao0, kAo, "PS_Blur", { F.zw, ao1 });
	Pass("ao: composite", comp, Var(0, kAo, "PS_Composite", { F.zw, ao0, F.indirect, F.sun }),
		Var(1, kAo, "PS_Composite", { F.zw, { ao0, LINEAR_CLAMP }, F.indirect, F.sun }));
}

static void Ssgi(Frame& P, Frame& F)
{
	const UINT hw = (ScrW + 1) / 2, hh = (ScrH + 1) / 2, qw = (hw + 1) / 2, qh = (hh + 1) / 2;
	Tex hist[2], out[2];
	for (int i = 0; i < 2; i++)
	{
		hist[i] = MakeRt(hw, hh);
		out[i] = MakeRt(hw, hh);
	}
	Tex rad = MakeRt(hw, hh), raw = MakeRt(hw, hh), rawq = MakeRt(qw, qh), tmp = MakeRt(hw, hh), coarse = MakeRt(hw / 8, hh / 8);
	for (int n = 0; n < 6; n++) // frames 0-4 build a history from the first camera; the last one is timed
	{
		Frame& C = n < 5 ? P : F;
		const char* keep = g_filter;
		if (n < 5)
			g_filter = "(untimed)";
		const core::CameraFloats& c = C.raster.f;
		float r[3][4];
		core::ReprojectionRows(P.raster.viewProj, C.raster.viewProj, ScrW, ScrH, r);
		static const float kT[4][2] = { { 0, 0 }, { 1, 1 }, { 1, 0 }, { 0, 1 } };
		const float fw = (float)hw, fh = (float)hh, fb = n ? 0.5f : 0.0f;
		Const(0, { FW(), FH(), 1 / FW(), 1 / FH(), fw, fh, 1 / fw, 1 / fh, c.A, c.B, c.P00, c.P11, c.P02, c.P12, (float)n, 4, 7, 0.5f * c.P00 * ScrW, FH(), 0.5f,
			1, 8, 2, 0, r[0][0], r[0][1], r[0][2], r[0][3], r[1][0], r[1][1], r[1][2], r[1][3], r[2][0], r[2][1], r[2][2], r[2][3], 0.1f, 0.05f,
			n ? 1.0f : 0.0f, 10, 1, 0, 0, 1, r[0][0], r[0][1], r[0][2], r[0][3], r[1][0], r[1][1], r[1][2], r[1][3], r[2][0], r[2][1], r[2][2], r[2][3],
			fb, 1.5f, 0.1f, 0, (float)qw, (float)qh, kT[n % 4][0], kT[n % 4][1] });
		const int cur = n & 1, prev = 1 - cur;
		Both("ssgi: radiance", rad, kGi, "PS_Radiance", { C.geo, { C.colour, LINEAR_CLAMP }, { out[prev], LINEAR_CLAMP } });
		Both("ssgi: trace (quarter)", rawq, kGi, "PS_TraceQuarter", { C.geo, rad });
		Both("ssgi: upsample", raw, kGi, "PS_Upsample", { C.geo, rawq });
		Both("ssgi: temporal", hist[cur], kGi, "PS_Temporal", { C.geo, raw, hist[prev], P.geo });
		Both("ssgi: blur across", tmp, kGi, "PS_Blur", { C.geo, hist[cur] });
		Const(10, { 0, 1, 1, 0 });
		Both("ssgi: blur down", out[cur], kGi, "PS_Blur", { C.geo, tmp });
		Both("ssgi: coarse", coarse, kGi, "PS_Coarse", { C.geo, out[cur] });
		g_filter = keep;
	}
}

static ID3D11ShaderResourceView* NoiseVolume()
{
	std::vector<std::vector<uint8_t>> lv;
	vol::MakeNoiseVolume(64, lv);
	std::vector<D3D11_SUBRESOURCE_DATA> sub;
	for (UINT l = 0; l < (UINT)lv.size(); l++)
		sub.push_back({ lv[l].data(), 64u >> l, (64u >> l) * (64u >> l) });
	const D3D11_TEXTURE3D_DESC d = { 64, 64, 64, (UINT)lv.size(), DXGI_FORMAT_R8_UNORM, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0 };
	ID3D11Texture3D* t;
	CHECK(dev->CreateTexture3D(&d, sub.data(), &t));
	ID3D11ShaderResourceView* v;
	CHECK(dev->CreateShaderResourceView(t, nullptr, &v));
	return v;
}

static void Fog(Frame& P, Frame& F, const Tex& atlas)
{
	const core::CameraFloats& c = F.raster.f;
	const UINT lw = (ScrW + 1) / 2, lh = (ScrH + 1) / 2, sw = (ScrW + 3) / 4, sh = (ScrH + 3) / 4;
	float k[32][4] = {};
	auto s4 = [&](int r, float x, float y, float z, float w) {
		const float v[4] = { x, y, z, w };
		memcpy(k[r], v, 16);
	};
	s4(0, FW(), FH(), 1 / FW(), 1 / FH());
	s4(1, (float)lw, (float)lh, 1.0f / lw, 1.0f / lh);
	s4(2, c.A, c.B, c.P00, c.P11);
	s4(3, c.P02, c.P12, 2, (float)(c.A + c.B / (0.99 * c.farZ)));
	s4(4, c.eye[0], c.eye[1], c.eye[2], 300);
	s4(5, c.right[0], c.right[1], c.right[2], 40);
	s4(6, c.up[0], c.up[1], c.up[2], 0);
	s4(7, c.forward[0], c.forward[1], c.forward[2], 4);
	for (int r = 0; r < 3; r++)
		s4(8 + r, g_light[r][0], g_light[r][1], g_light[r][2], g_light[r][3]);
	s4(11, 0.001f, 0.5f, 1, 0);
	s4(12, kRange[1], kRange[2], kRange[3], 0);
	s4(13, kRange[0], kRange[1], kRange[2], kRange[3]);
	for (int i = 0; i < 4; i++)
	{
		k[14][i] = 0.125f / kRange[i];
		k[15][i] = -0.5f / kRange[i];
		k[16][i] = 0.25f * i + 0.125f;
		k[17][i] = 0.5f;
		k[18][i] = 0.0001f * kRange[i] / 8;
	}
	s4(19, -108, 1 / 12.0f, 0, 0);
	s4(21, (float)kSun.x, (float)kSun.y, (float)kSun.z, 0.6f);
	s4(22, 2.4f * 0.3f, 2.1f * 0.3f, 1.8f * 0.3f, 0);
	s4(23, 0.1f, 0.12f, 0.16f, 0);
	s4(24, 0.0012f, 0.02f, -5, 0.37f);
	s4(27, 0.5f, 12, 0.5f, 0);
	s4(28, 0.8f, 0.7f, 0.6f, 1);
	s4(29, (float)sw, (float)sh, 1.0f / sw, 1.0f / sh);
	const double tile = 8 * 15;
	s4(30, 0.3f, 0.6f, 0.1f, 1);
	s4(31, (float)(1 / tile), (float)(log2(64 / tile) + 0.5), 0.8f, (float)(kSun.z / 0.001));
	SetConsts(0, k[0], 32);

	{
		// The lit shaders' part (lit.hlsl).
		static const char* kLit = "../tests/perf/lit.hlsl";
		const std::vector<In> in = { F.zw, atlas };
		Tex o = MakeRt(ScrW, ScrH);
		Pass("lit: soft shadow filter", o, Var(1, kLit, "PS_Shadow25", in), Var(1, kLit, "PS_Shadow17", in));
		// Last frame's GI: white, with the previous frame's view z.
		std::vector<float> g = Download(P.geo);
		for (size_t i = 0; i < g.size(); i += 4)
			g[i] = g[i + 1] = g[i + 2] = 1;
		Tex gi = MakeRt(lw, lh);
		Upload(gi, g);
		float r[3][4];
		core::ReprojectionRows(P.raster.viewProj, F.raster.viewProj, ScrW, ScrH, r);
		SetConsts(33, r[0], 3);
		Const(36, { (float)lw, (float)lh, 1.0f / lw, 1.0f / lh });
		const std::vector<In> gin = { F.zw, kNone, { gi, LINEAR_CLAMP } };
		Pass("lit: SSGI lookup", o, Var(1, kLit, "PS_Gi5", gin), Var(1, kLit, "PS_Gi1", gin));
	}
	Tex f0 = MakeRt(lw, lh), f1 = MakeRt(lw, lh), s0 = MakeRt(sw, sh), s1 = MakeRt(sw, sh), comp = MakeRt(ScrW, ScrH);
	Tex fz = MakeRt(lw, lh, RG16F);
	ID3D11ShaderResourceView* noise = NoiseVolume();
	const std::vector<In> marchIn = { F.zw, atlas, kNone, kNone, kNone, kNone, { noise, TRILINEAR_WRAP } };
	std::vector<In> marchNew = marchIn;
	marchNew[6].f = LINEAR_WRAP;
	Pass("fog: march", f0, Var(0, kVol, "PS_FogMarch", marchIn), Var(1, kVol, "PS_FogMarch", marchNew, &fz));
	Const(25, { 1, 0, 0, 0 });
	Both("fog: blur across", f1, kVol, "PS_FogBlur", { F.zw, kNone, kNone, f0, kNone, kNone, kNone, fz });
	Const(25, { 0, 1, 0, 0 });
	Both("fog: blur down", f0, kVol, "PS_FogBlur", { F.zw, kNone, kNone, f1, kNone, kNone, kNone, fz });
	auto toSun = [&](const float a[3]) { return a[0] * kSun.x + a[1] * kSun.y + a[2] * kSun.z; };
	const double vz = toSun(c.forward);
	const float su = (float)(c.P00 * toSun(c.right) / vz * 0.5 + 0.5), sv = (float)(0.5 - c.P11 * toSun(c.up) / vz * 0.5);
	Both("fog: shafts mask", s0, kVol, "PS_ShaftsMask", { F.zw, kNone, kNone, kNone, { F.colour, LINEAR_CLAMP } });
	Const(26, { su, sv, 0.75f / 16, 0.93f });
	Both("fog: shafts blur 1", s1, kVol, "PS_ShaftsBlur", { F.zw, kNone, kNone, kNone, kNone, { s0, LINEAR_BORDER } });
	Const(26, { su, sv, 0.75f / 256, 1 });
	Both("fog: shafts blur 2", s0, kVol, "PS_ShaftsBlur", { F.zw, kNone, kNone, kNone, kNone, { s1, LINEAR_BORDER } });
	Pass("fog: composite", comp, Var(0, kVol, "PS_Composite", { F.zw, kNone, kNone, f0, kNone, { s0, LINEAR_BORDER } }),
		Var(1, kVol, "PS_Composite", { F.zw, kNone, kNone, { f0, LINEAR_CLAMP }, kNone, { s0, LINEAR_BORDER }, kNone, { fz, LINEAR_CLAMP } }));
}

static void Taa(Frame& P, Frame& F, bool water)
{
	Tex hist[2] = { MakeRt(ScrW, ScrH), MakeRt(ScrW, ScrH) }, outp = MakeRt(ScrW, ScrH);
	for (int n = 0; n < 5; n++)
	{
		Frame& C = n < 4 ? P : F;
		const char* keep = g_filter;
		if (n < 4)
			g_filter = "(untimed)";
		const core::Camera& c = C.cam;
		float r[4][4];
		core::ReprojectionMatrix(c, P.cam, r);
		Const(0, { FW(), FH(), 1 / FW(), 1 / FH(), C.jx, C.jy, n ? 1.0f : 0.0f, 0, r[0][0], r[0][1], r[0][2], r[0][3], r[1][0], r[1][1], r[1][2], r[1][3],
			r[2][0], r[2][1], r[2][2], r[2][3], r[3][0], r[3][1], r[3][2], r[3][3], c.f.A, c.f.B, c.f.P00, c.f.P11, c.f.P02, c.f.P12, 0, 0, 0.05f, 0.2f, 16,
			0.05f, 0.5f, 1.25f, 0.25f, 0.6f, 0.75f, water ? 1.0f : 0.0f, 0, 0, 0.3f, 0, 0.25f, 0 });
		float w[12] = {}, sum = 0; // as taa.cpp JitterWeights
		for (int k = 0; k < 9; k++)
			sum += w[k] = expf(-2.29f * (powf(k % 3 - 1 - C.jx, 2) + powf(k / 3 - 1 - C.jy, 2)));
		for (int k = 0; k < 9; k++)
			w[k] /= sum;
		SetConsts(12, w, 3);
		const int cur = n & 1, prev = 1 - cur;
		const In mask = water ? In(F.water) : kNone;
		Both(water ? "taa: resolve (water)" : "taa: resolve", hist[cur], kTaa, "PS_Resolve", { C.colour, { hist[prev], LINEAR_CLAMP }, C.zw, hist[prev], mask });
		if (!water)
			Both("taa: output", outp, kTaa, "PS_Output", { kNone, hist[cur] });
		g_filter = keep;
	}
}

static void Mb(Frame& P, Frame& F)
{
	const UINT K = 16, tx = (ScrW + K - 1) / K, ty = (ScrH + K - 1) / K;
	const core::Camera& c = F.raster;
	float r[4][4];
	core::ReprojectionMatrix(F.cam, P.cam, r);
	const float jx = 2 * F.jx / ScrW, jy = -2 * F.jy / ScrH;
	Const(0, { FW(), FH(), 1 / FW(), 1 / FH(), c.f.A, c.f.B, c.f.P00, c.f.P11, c.f.P02, c.f.P12, jx, jy, r[0][0], r[0][1], r[0][2], r[0][3], r[1][0], r[1][1],
		r[1][2], r[1][3], r[2][0], r[2][1], r[2][2], r[2][3], r[3][0], r[3][1], r[3][2], r[3][3], 2, 0.5f, 0, (float)K, 16, 0.05f, 0, 0, (float)tx, (float)ty,
		1.0f / tx, 1.0f / ty, 3, 0.25f, 0, 0, 1, 0, 1 / FW(), 1 / FH() });
	Tex prep = MakeRt(ScrW, ScrH), rows = MakeRt(tx, ScrH), tile = MakeRt(tx, ty), nmax = MakeRt(tx, ty), out = MakeRt(ScrW, ScrH);
	Both("mb: prep", prep, kMb, "PS_Prep", { F.zw });
	Tex rows1 = MakeRt(tx, ScrH), tile1 = MakeRt(tx, ty), nmax1 = MakeRt(tx, ty); // the new ones: they hold more
	Pass("mb: tiles across", rows, Var(0, kMb, "PS_TileMax", { prep }), Var(1, kMb, "PS_TileMax", { prep }));
	Draw(rows1, Var(1, kMb, "PS_TileMax", { prep }));
	Const(11, { 0, 1, 1.0f / tx, 1 / FH() });
	Pass("mb: tiles down", tile, Var(0, kMb, "PS_TileMax", { rows }), Var(1, kMb, "PS_TileMax", { rows1 }));
	Draw(tile1, Var(1, kMb, "PS_TileMax", { rows1 }));
	Pass("mb: neighbour max", nmax, Var(0, kMb, "PS_NeighborMax", { tile }), Var(1, kMb, "PS_NeighborMax", { tile1 }));
	Draw(nmax1, Var(1, kMb, "PS_NeighborMax", { tile1 }));
	Pass("mb: reconstruct", out, Var(0, kMb, "PS_Reconstruct", { F.colour, prep, nmax }), Var(1, kMb, "PS_Reconstruct", { F.colour, prep, nmax1 }));
}

static void Waves()
{
	// (One level 0 tile; the plugin draws two tiles with all their mips: 2.67 x this.)
	Tex t = MakeRt(512, 512);
	Const(0, { 0.01f, 0.1f, 1.0f / 512, 0 });
	float w[28][4];
	for (int i = 0; i < 28; i++)
	{
		w[i][0] = 6.2831853f * (i % 9 - 3);
		w[i][1] = 6.2831853f * (i / 3 + 1);
		w[i][2] = 0.02f / (i + 1);
		w[i][3] = 0.7f * i;
	}
	SetConsts(8, w[0], 28);
	Both("water: wave tile level 0", t, kWat, "PS_Waves", {}, 2.67);
}

int main(int argc, char** argv)
{
	setvbuf(stdout, nullptr, _IONBF, 0);
	if (argc < 3)
		return printf("gpu_bench <old src> <new src> [w h] [filter]\n"), 1;
	g_dir[0] = argv[1];
	g_dir[1] = argv[2];
	if (argc > 4)
	{
		ScrW = atoi(argv[3]);
		ScrH = atoi(argv[4]);
	}
	if (argc > 5)
		g_filter = argv[5];
	g_compile = (PFN_Compile)(void*)GetProcAddress(LoadLibraryA("d3dcompiler_47.dll"), "D3DCompile");
	CHECK(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr, &ctx));
	IDXGIDevice* dxgi;
	IDXGIAdapter* ad;
	CHECK(dev->QueryInterface(__uuidof(IDXGIDevice), (void**)&dxgi));
	CHECK(dxgi->GetAdapter(&ad));
	DXGI_ADAPTER_DESC desc;
	ad->GetDesc(&desc);
	printf("%ls, %ux%u\n%-26s %8s %8s\n", desc.Description, ScrW, ScrH, "pass", "old", "new");
	ID3DBlob* vsc = Compile("float4 V(uint i : SV_VertexID) : SV_Position { return float4(i == 2 ? 3 : -1, i == 1 ? 3 : -1, 0, 1); }", "V", "vs_5_0");
	ID3D11VertexShader* vs;
	CHECK(dev->CreateVertexShader(vsc->GetBufferPointer(), vsc->GetBufferSize(), nullptr, &vs));
	ctx->VSSetShader(vs, nullptr, 0);
	ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

	MakeScene();
	Frame P = MakeFrame(0), F = MakeFrame(1);
	{
		// TAA's water mask: the lower left of the screen.
		std::vector<float> m((size_t)ScrW * ScrH * 4);
		for (UINT y = ScrH * 2 / 3; y < ScrH; y++)
			for (UINT x = 0; x < ScrW / 2; x++)
			{
				m[((size_t)y * ScrW + x) * 4] = 1;
				m[((size_t)y * ScrW + x) * 4 + 1] = 5;
			}
		F.water = MakeRt(ScrW, ScrH);
		Upload(F.water, m);
	}
	const Tex atlas = MakeAtlas(1024);
	const char* keep = g_filter;
	g_filter = "(untimed)";
	GeoPrep(P);
	g_filter = keep;
	GeoPrep(F);
	auto wanted = [](const char* effect) { return !*g_filter || !strncmp(g_filter, effect, strlen(effect)); };
	if (wanted("ao"))
		Ao(F);
	if (wanted("ssgi"))
		Ssgi(P, F);
	if (wanted("fog") || wanted("lit"))
		Fog(P, F, atlas);
	if (wanted("taa"))
	{
		Taa(P, F, false);
		const double t0 = g_total[0], t1 = g_total[1];
		Taa(P, F, true);
		g_total[0] = t0; // the same pass again: not in the sum
		g_total[1] = t1;
	}
	if (wanted("mb"))
		Mb(P, F);
	if (wanted("water"))
		Waves();
	printf("%-26s %8.3f %8.3f ms  %+6.1f%%\n", "sum", g_total[0], g_total[1], (g_total[1] / g_total[0] - 1) * 100);
	return 0;
}
