// The on-screen text (core/menu.h TextFont) against D3DX's own DrawText, on the real d3d9.dll and
// D3DX with a NULLREF device (no GPU needed): the glyphs must land on the same pixels from the same
// texels, in a few draws, with the game's vertex input put back after; and it prints what a menu's worth costs each way.
#include "core/menu.h"
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <algorithm>
#include <tuple>
#include <vector>

static int g_failures = 0;
#define CHECK(x, ...) \
	do \
	{ \
		const bool ok_ = (x); \
		printf("%s", ok_ ? "ok    " : "FAIL  "); \
		printf(__VA_ARGS__); \
		printf("\n"); \
		g_failures += !ok_; \
	} while (0)

// One corner of a glyph as it lands on the screen.
struct Vertex
{
	float x, y;
	D3DCOLOR color;
	float u, v;
	bool operator<(const Vertex& o) const
	{
		return std::make_tuple(y, x, color, v, u) < std::make_tuple(o.y, o.x, o.color, o.v, o.u);
	}
	bool Near(const Vertex& o) const
	{
		return fabsf(x - o.x) < 0.01f && fabsf(y - o.y) < 0.01f && color == o.color && fabsf(u - o.u) < 1e-5f && fabsf(v - o.v) < 1e-5f;
	}
};
static std::vector<Vertex> g_vertices;
static int g_draws = 0;
static bool g_bad = false; // a draw that can't be read

static float Snap(float v) { return floorf(v * 64.0f + 0.5f) / 64.0f; } // so that rounding doesn't change the sort

// D3DX's sprite: world space, taken to the screen by its transforms.
typedef HRESULT(__stdcall* PFN_DIP)(IDirect3DDevice9*, D3DPRIMITIVETYPE, INT, UINT, UINT, UINT, UINT);
static PFN_DIP o_DIP;
static HRESULT __stdcall h_DIP(IDirect3DDevice9* dev, D3DPRIMITIVETYPE t, INT base, UINT minIndex, UINT count, UINT start, UINT prims)
{
	struct SpriteVertex
	{
		float x, y, z;
		D3DCOLOR color;
		float u, v;
	};
	g_draws++;
	IDirect3DVertexBuffer9* vb = nullptr;
	UINT offset = 0, stride = 0;
	void* p = nullptr;
	D3DMATRIX proj, view, world;
	D3DVIEWPORT9 vp;
	dev->GetTransform(D3DTS_PROJECTION, &proj);
	dev->GetTransform(D3DTS_VIEW, &view);
	dev->GetTransform(D3DTS_WORLD, &world);
	dev->GetViewport(&vp);
	dev->GetStreamSource(0, &vb, &offset, &stride);
	const auto mul = [](const float (&a)[4], const D3DMATRIX& m, float (&o)[4]) {
		for (int j = 0; j < 4; j++)
			o[j] = a[0] * m.m[0][j] + a[1] * m.m[1][j] + a[2] * m.m[2][j] + a[3] * m.m[3][j];
	};
	if (vb && stride == sizeof(SpriteVertex) && SUCCEEDED(vb->Lock(0, 0, &p, D3DLOCK_NOOVERWRITE)))
	{
		const SpriteVertex* v = (const SpriteVertex*)((const BYTE*)p + offset) + base + minIndex;
		for (UINT i = 0; i < count; i++)
		{
			float a[4] = { v[i].x, v[i].y, v[i].z, 1 }, b[4], c[4], d[4];
			mul(a, world, b);
			mul(b, view, c);
			mul(c, proj, d);
			g_vertices.push_back({ Snap((d[0] / d[3] + 1) * 0.5f * (float)vp.Width), Snap((1 - d[1] / d[3]) * 0.5f * (float)vp.Height), v[i].color, v[i].u,
				v[i].v });
		}
		vb->Unlock();
	}
	else
		g_bad = true;
	if (vb)
		vb->Release();
	return o_DIP(dev, t, base, minIndex, count, start, prims);
}

// Ours: already on the screen, two triangles a glyph (its corners a b c, c b d).
typedef HRESULT(__stdcall* PFN_DPUP)(IDirect3DDevice9*, D3DPRIMITIVETYPE, UINT, const void*, UINT);
static PFN_DPUP o_DPUP;
static bool g_shadowLate = false; // a shadow drawn after text
static bool g_textSeen = false;
static HRESULT __stdcall h_DPUP(IDirect3DDevice9* dev, D3DPRIMITIVETYPE t, UINT prims, const void* data, UINT stride)
{
	struct TextVertex
	{
		float x, y, z, rhw;
		D3DCOLOR color;
		float u, v;
	};
	g_draws++;
	if (stride == sizeof(TextVertex) && t == D3DPT_TRIANGLELIST && prims % 2 == 0)
	{
		const TextVertex* v = (const TextVertex*)data;
		for (UINT i = 0; i < prims * 3; i += 6)
		{
			for (int k : { 0, 1, 2, 5 })
				g_vertices.push_back({ Snap(v[i + k].x), Snap(v[i + k].y), v[i + k].color, v[i + k].u, v[i + k].v });
			g_bad |= memcmp(&v[i + 2], &v[i + 3], stride) || memcmp(&v[i + 1], &v[i + 4], stride);
			const bool shadow = (v[i].color & 0xFFFFFF) == 0;
			g_shadowLate |= shadow && g_textSeen;
			g_textSeen |= !shadow;
		}
	}
	else
		g_bad = true;
	return o_DPUP(dev, t, prims, data, stride);
}

static void Capture(void** vt, bool on)
{
	if (on)
	{
		g_vertices.clear();
		g_draws = 0;
		g_textSeen = false;
		o_DIP = (PFN_DIP)vt[82];
		o_DPUP = (PFN_DPUP)vt[83];
	}
	vt[82] = on ? (void*)h_DIP : (void*)o_DIP;
	vt[83] = on ? (void*)h_DPUP : (void*)o_DPUP;
}

// A NULLREF device has no back buffer to give while no monitor is attached: a render target in its place.
static IDirect3DSurface9* g_target = nullptr;
static HRESULT __stdcall h_GetBackBuffer(IDirect3DDevice9*, UINT, UINT, D3DBACKBUFFER_TYPE, IDirect3DSurface9** out)
{
	*out = g_target;
	if (g_target)
		g_target->AddRef();
	return g_target ? S_OK : D3DERR_INVALIDCALL;
}

typedef HRESULT(WINAPI* PFN_CreateFont)(IDirect3DDevice9*, INT, UINT, UINT, UINT, BOOL, DWORD, DWORD, DWORD, DWORD, LPCSTR, void**);
typedef INT(__stdcall* PFN_DrawText)(void*, void*, LPCSTR, INT, RECT*, DWORD, D3DCOLOR);

int main()
{
	const int W = 1920, H = 1080;
	HWND wnd = CreateWindowA("STATIC", "text", WS_POPUP, 0, 0, 64, 64, nullptr, nullptr, nullptr, nullptr);
	IDirect3D9* d3d = Direct3DCreate9(D3D_SDK_VERSION);
	D3DPRESENT_PARAMETERS pp = {};
	pp.Windowed = TRUE;
	pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
	pp.hDeviceWindow = wnd;
	pp.BackBufferWidth = W;
	pp.BackBufferHeight = H;
	IDirect3DDevice9* dev = nullptr;
	if (d3d)
		d3d->CreateDevice(0, D3DDEVTYPE_NULLREF, wnd, D3DCREATE_SOFTWARE_VERTEXPROCESSING, &pp, &dev);
	if (!dev)
		return printf("FAIL  could not create a Direct3D 9 NULLREF device\n"), 1;
	HMODULE d3dx = LoadLibraryA("d3dx9_42.dll");
	if (!d3dx)
		d3dx = LoadLibraryA("d3dx9_43.dll");
	PFN_CreateFont create = d3dx ? (PFN_CreateFont)GetProcAddress(d3dx, "D3DXCreateFontA") : nullptr;
	if (!create)
		return printf("skipped: no d3dx9_42.dll or d3dx9_43.dll\n"), 0;

	const auto now = [] {
		LARGE_INTEGER t, f;
		QueryPerformanceCounter(&t);
		QueryPerformanceFrequency(&f);
		return (double)t.QuadPart * 1000.0 / (double)f.QuadPart;
	};
	core::TextFont font;
	void** vt = *(void***)dev;
	DWORD old;
	VirtualProtect(&vt[82], 2 * sizeof(void*), PAGE_EXECUTE_READWRITE, &old);
	VirtualProtect(&vt[18], sizeof(void*), PAGE_EXECUTE_READWRITE, &old);
	const auto makeTarget = [&] {
		dev->CreateRenderTarget(W, H, D3DFMT_A8R8G8B8, D3DMULTISAMPLE_NONE, 0, FALSE, &g_target, nullptr);
		vt = *(void***)dev;
		vt[18] = (void*)h_GetBackBuffer;
	};
	const auto dropTarget = [&] {
		if (g_target)
			g_target->Release();
		g_target = nullptr;
	};
	makeTarget();
	if (!g_target)
		return printf("FAIL  no render target\n"), 1;

	for (UINT height : { 14u, 24u, 28u, 48u })
	{
		// As TextFont::Ensure makes it.
		void* theirs = nullptr;
		create(dev, (INT)height, 0, FW_BOLD, 1, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_DONTCARE,
			"Consolas", &theirs);
		if (!theirs || !font.Ensure(dev, height))
			return printf("FAIL  no font of height %u\n", height), 1;
		const auto text = [&](bool ours, DWORD align) {
			const auto draw = [&](const char* s, RECT r, D3DCOLOR c) {
				const DWORD fmt = align | DT_TOP | DT_NOCLIP | DT_SINGLELINE;
				if (ours)
					font.Draw(s, r, fmt, c);
				else
					((PFN_DrawText)(*(void***)theirs)[14])(theirs, nullptr, s, -1, &r, fmt, c);
			};
			const int step = (int)height * 5 / 4;
			char all[96];
			for (int i = 0; i < 95; i++)
				all[i] = (char)(32 + i);
			all[95] = 0;
			for (int i = 0; i < 22; i++)
			{
				char s[128];
				snprintf(s, sizeof(s), "%d  Contact shadow strength   %d.%02d m", i, i % 3, i * 7 % 100);
				const char* line = i == 0 ? all : s;
				draw(line, { 2, 12 + i * step, W - 22, 12 + i * step + (int)height * 2 }, 0xC8000000);
				draw(line, { 0, 10 + i * step, W - 24, 10 + i * step + (int)height * 2 }, 0xFFFFFFFF);
			}
		};
		const char* const names[3] = { "left", "right", "centred" };
		const DWORD aligns[3] = { DT_LEFT, DT_RIGHT, DT_CENTER };
		const auto frame = [&](bool ours, DWORD align) {
			vt[18] = (void*)h_GetBackBuffer; // BeginStateBlock (a sprite's first Begin) puts the device's own vtable back
			core::BackBufferOverlay o(dev);
			if (o.Ok() && o.Begin())
				text(ours, align);
		};
		for (int a = 0; a < 3; a++)
		{
			std::vector<Vertex> got[2];
			int draws[2];
			for (int ours = 0; ours < 2; ours++)
			{
				frame(ours != 0, aligns[a]); // glyphs made
				Capture(vt, true);
				frame(ours != 0, aligns[a]);
				Capture(vt, false);
				got[ours] = g_vertices;
				std::sort(got[ours].begin(), got[ours].end());
				draws[ours] = g_draws;
			}
			bool same = !g_bad && !got[0].empty() && got[0].size() == got[1].size();
			for (size_t i = 0; same && i < got[0].size(); i++)
				same = got[0][i].Near(got[1][i]);
			CHECK(same, "height %u, %s: the same quads as DrawText (%u and %u vertices)", height, names[a],
				(unsigned)got[0].size(), (unsigned)got[1].size());
			CHECK(draws[1] > 0 && draws[1] <= 16 && draws[1] < draws[0] && !g_shadowLate, "height %u, %s: %d draws (the shadows first), DrawText %d", height, names[a], draws[1], draws[0]);
		}
		double ms[2];
		for (int ours = 0; ours < 2; ours++)
		{
			std::vector<double> t;
			for (int i = 0; i < 60; i++)
			{
				const double t0 = now();
				frame(ours != 0, DT_RIGHT);
				t.push_back(now() - t0);
			}
			std::sort(t.begin(), t.end());
			ms[ours] = t[t.size() / 2];
		}
		CHECK(ms[1] < ms[0] * 0.5, "height %u: a menu's text takes %.3f ms, DrawText %.3f ms", height, ms[1], ms[0]);
		((ULONG(__stdcall*)(void*))(*(void***)theirs)[2])(theirs);
	}

	// The game's vertex input comes back. (Not the render, sampler and texture stage states: a NULLREF device's
	// state blocks don't put those back, whoever uses them; a real driver's do.)
	{
		IDirect3DVertexBuffer9 *vb = nullptr, *vbNow = nullptr;
		dev->CreateVertexBuffer(256, 0, 0, D3DPOOL_MANAGED, &vb, nullptr);
		dev->SetStreamSource(0, vb, 16, 32);
		dev->SetFVF(D3DFVF_XYZ | D3DFVF_NORMAL);
		dev->SetTexture(0, nullptr);
		vt[18] = (void*)h_GetBackBuffer;
		Capture(vt, true);
		{
			core::BackBufferOverlay o(dev);
			if (o.Ok() && o.Begin())
				font.Draw("text", { 0, 0, W, H }, DT_LEFT | DT_TOP | DT_NOCLIP | DT_SINGLELINE, 0xFFFFFFFF);
		}
		Capture(vt, false);
		DWORD fvf = 0;
		UINT offset = 0, stride = 0;
		IDirect3DBaseTexture9* tex = nullptr;
		dev->GetStreamSource(0, &vbNow, &offset, &stride);
		dev->GetFVF(&fvf);
		dev->GetTexture(0, &tex);
		CHECK(g_draws > 0 && vb && vbNow == vb && offset == 16 && stride == 32 && fvf == (D3DFVF_XYZ | D3DFVF_NORMAL) && !tex,
			"the game's vertex stream, format and texture are put back");
		if (tex)
			tex->Release();
		if (vbNow)
			vbNow->Release();
		dev->SetStreamSource(0, nullptr, 0, 0);
		if (vb)
			vb->Release();
	}

	// Everything held on the device goes: a Reset (which fails while a D3DPOOL_DEFAULT object is left), then the device itself.
	font.OnLostDevice();
	core::Menu_OnLostDevice();
	dropTarget();
	HRESULT hr = dev->Reset(&pp);
	CHECK(SUCCEEDED(hr), "Reset (0x%08lX)", hr);
	makeTarget();
	font.OnResetDevice();
	core::Menu_OnResetDevice();
	Capture(vt, true);
	{
		core::BackBufferOverlay o(dev);
		if (o.Ok() && o.Begin())
			font.Draw("after the Reset", { 0, 0, W, H }, DT_LEFT | DT_TOP | DT_NOCLIP | DT_SINGLELINE, 0xFFFFFFFF);
	}
	CHECK(vt[83] == (void*)h_DPUP, "drawing text leaves the hooks in the device's vtable");
	Capture(vt, false);
	CHECK(g_vertices.size() == 13 * 4, "text after the Reset (%u vertices)", (unsigned)g_vertices.size());
	font.Release();
	core::Menu_OnDeviceDestroyed();
	dropTarget();
	const ULONG refs = dev->Release();
	CHECK(refs == 0, "nothing keeps the device alive (%lu references)", refs);
	printf("%s\n", g_failures ? "FAILED" : "all passed");
	return g_failures != 0;
}
