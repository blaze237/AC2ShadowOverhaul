// See menu.h.
#include "core/menu.h"
#include "core/fxpass.h"
#include "common.h"
#include <stdio.h>
#include <string.h>
#include <initializer_list>
#include <vector>

namespace core
{

// ---- Which menu is open --------------------------------------------------------------------------

static volatile LONG g_menuOwner = MENU_NONE;
int MenuOwner() { return (int)g_menuOwner; }
void MenuClaim(int id) { InterlockedExchange(&g_menuOwner, id); }
void MenuRelease(int id) { InterlockedCompareExchange(&g_menuOwner, MENU_NONE, id); }

// ---- Minimal ID3DXFont ---------------------------------------------------------------------------

struct TextFont::Font
{
	struct Vtbl
	{
		void* QueryInterface;
		void* AddRef;
		ULONG(__stdcall* Release)(Font*);
		void* GetDevice;
		void* GetDescA;
		void* GetDescW;
		void* GetTextMetricsA;
		void* GetTextMetricsW;
		HDC(__stdcall* GetDC)(Font*);
		HRESULT(__stdcall* GetGlyphData)(Font*, UINT glyph, IDirect3DTexture9** tex, RECT* blackBox, POINT* cellInc);
		void* PreloadCharacters;
		void* PreloadGlyphs;
		void* PreloadTextA;
		void* PreloadTextW;
		INT(__stdcall* DrawTextA)(Font*, void* sprite, LPCSTR text, INT count, RECT* rect, DWORD format, D3DCOLOR color);
		void* DrawTextW;
		HRESULT(__stdcall* OnLostDevice)(Font*);
		HRESULT(__stdcall* OnResetDevice)(Font*);
	};
	Vtbl* vt;
};
typedef HRESULT(WINAPI* PFN_D3DXCreateFontA)(IDirect3DDevice9*, INT, UINT, UINT, UINT, BOOL, DWORD, DWORD, DWORD, DWORD, LPCSTR, void**);

// ---- The text's quads ----------------------------------------------------------------------------
//
// All text of a BackBufferOverlay is collected and drawn when it ends: one draw for each glyph texture
// D3DX made (a big font has several, and the letters of a line come from all of them), first the drop
// shadows (anything black), then the rest.

struct TextVertex
{
	float x, y, z, rhw;
	D3DCOLOR color;
	float u, v;
};
static const DWORD kTextFvf = D3DFVF_XYZRHW | D3DFVF_DIFFUSE | D3DFVF_TEX1;

struct TextBatch
{
	IDirect3DTexture9* tex; // the font's reference
	bool shadow;
	std::vector<TextVertex> quads; // two triangles a glyph
};
static std::vector<TextBatch> g_batches;                // kept from frame to frame (emptied) for their memory
static IDirect3DStateBlock9* g_textState = nullptr;     // D3DPOOL_DEFAULT: released before a Reset
static IDirect3DDevice9* g_textStateDev = nullptr;
static bool g_textDrawn = false;                        // since the last frame's end

static void AddGlyph(IDirect3DTexture9* tex, const RECT& src, float du, float dv, int x, int y, D3DCOLOR color)
{
	const bool shadow = (color & 0xFFFFFF) == 0;
	TextBatch* batch = nullptr;
	for (TextBatch& b : g_batches)
		if (b.tex == tex && b.shadow == shadow)
			batch = &b;
	if (!batch)
	{
		g_batches.push_back({ tex, shadow, {} });
		batch = &g_batches.back();
	}
	// Texel centres on pixel centres.
	const float x0 = (float)x - 0.5f, y0 = (float)y - 0.5f, x1 = x0 + (float)(src.right - src.left), y1 = y0 + (float)(src.bottom - src.top);
	const float u0 = (float)src.left * du, v0 = (float)src.top * dv, u1 = (float)src.right * du, v1 = (float)src.bottom * dv;
	const TextVertex a = { x0, y0, 0, 1, color, u0, v0 }, b = { x1, y0, 0, 1, color, u1, v0 }, c = { x0, y1, 0, 1, color, u0, v1 },
					 d = { x1, y1, 0, 1, color, u1, v1 };
	batch->quads.insert(batch->quads.end(), { a, b, c, c, b, d });
}

static void ReleaseTextState()
{
	if (g_textState)
		g_textState->Release();
	g_textState = nullptr;
	g_textStateDev = nullptr;
	g_batches.clear();
}

// Once a frame. The state block holds references to the textures, buffers and shaders the game had bound
// when it was captured, and would keep them in memory long after the last text: a frame without any lets
// it go.
static void ReleaseIdleTextState()
{
	if (!g_textDrawn && g_textState)
		ReleaseTextState();
	g_textDrawn = false;
}

// Saves the device's state for the text (a whole state block, kept: recording a smaller one with
// BeginStateBlock would make the runtime put its own methods back over our hooks).
static bool SaveTextState(IDirect3DDevice9* dev)
{
	if (g_textState && g_textStateDev != dev)
	{
		g_textState->Release(); // (not ReleaseTextState: the text to draw is waiting in g_batches)
		g_textState = nullptr;
	}
	HRESULT hr;
	if (g_textState)
		hr = g_textState->Capture();
	else if (FAILED(hr = dev->CreateStateBlock(D3DSBT_ALL, &g_textState))) // captures as well
		g_textState = nullptr;
	g_textStateDev = dev;
	g_textDrawn = true;
	if (SUCCEEDED(hr) && g_textState)
		return true;
	static bool logged = false;
	if (!logged)
	{
		logged = true;
		LogWarn("On-screen text: the game's state could not be saved (0x%08lX); the menus and notes are not drawn while that lasts.", hr);
	}
	return false;
}

static void DrawBatches(IDirect3DDevice9* dev)
{
	static const DWORD kRender[][2] = { { D3DRS_ZENABLE, FALSE }, { D3DRS_ZWRITEENABLE, FALSE }, { D3DRS_STENCILENABLE, FALSE },
		{ D3DRS_ALPHATESTENABLE, FALSE }, { D3DRS_ALPHABLENDENABLE, TRUE }, { D3DRS_SRCBLEND, D3DBLEND_SRCALPHA },
		{ D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA }, { D3DRS_BLENDOP, D3DBLENDOP_ADD }, { D3DRS_SEPARATEALPHABLENDENABLE, FALSE },
		{ D3DRS_CULLMODE, D3DCULL_NONE }, { D3DRS_FILLMODE, D3DFILL_SOLID }, { D3DRS_SHADEMODE, D3DSHADE_GOURAUD }, { D3DRS_FOGENABLE, FALSE },
		{ D3DRS_LIGHTING, FALSE }, { D3DRS_SPECULARENABLE, FALSE }, { D3DRS_SCISSORTESTENABLE, FALSE }, { D3DRS_CLIPPING, TRUE },
		{ D3DRS_CLIPPLANEENABLE, 0 }, { D3DRS_COLORWRITEENABLE, 0xF }, { D3DRS_SRGBWRITEENABLE, FALSE }, { D3DRS_WRAP0, 0 },
		{ D3DRS_MULTISAMPLEMASK, 0xFFFFFFFF } };
	static const DWORD kStage[][3] = { { 0, D3DTSS_COLOROP, D3DTOP_MODULATE }, { 0, D3DTSS_COLORARG1, D3DTA_TEXTURE },
		{ 0, D3DTSS_COLORARG2, D3DTA_DIFFUSE }, { 0, D3DTSS_ALPHAOP, D3DTOP_MODULATE }, { 0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE },
		{ 0, D3DTSS_ALPHAARG2, D3DTA_DIFFUSE }, { 0, D3DTSS_RESULTARG, D3DTA_CURRENT }, { 0, D3DTSS_TEXCOORDINDEX, 0 },
		{ 0, D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_DISABLE }, { 1, D3DTSS_COLOROP, D3DTOP_DISABLE }, { 1, D3DTSS_ALPHAOP, D3DTOP_DISABLE } };
	static const DWORD kSampler[][2] = { { D3DSAMP_MINFILTER, D3DTEXF_POINT }, { D3DSAMP_MAGFILTER, D3DTEXF_POINT }, { D3DSAMP_MIPFILTER, D3DTEXF_NONE },
		{ D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP }, { D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP }, { D3DSAMP_MAXMIPLEVEL, 0 }, { D3DSAMP_MIPMAPLODBIAS, 0 },
		{ D3DSAMP_SRGBTEXTURE, FALSE } };
	enum { kStreams = 8 };
	bool any = false;
	for (const TextBatch& b : g_batches)
		any = any || !b.quads.empty();
	if (!any || !SaveTextState(dev))
	{
		for (TextBatch& b : g_batches)
			b.quads.clear();
		return;
	}
	// The streams by hand, as core::PassState does: DrawPrimitiveUP leaves stream 0 empty and must run
	// with instancing off.
	IDirect3DVertexBuffer9* vb = nullptr;
	UINT offset = 0, stride = 0, freq[kStreams];
	if (FAILED(dev->GetStreamSource(0, &vb, &offset, &stride)))
		vb = nullptr;
	for (UINT i = 0; i < kStreams; i++)
	{
		freq[i] = 1;
		dev->GetStreamSourceFreq(i, &freq[i]);
		if (freq[i] != 1)
			dev->SetStreamSourceFreq(i, 1);
	}
	for (const auto& r : kRender)
		dev->SetRenderState((D3DRENDERSTATETYPE)r[0], r[1]);
	for (const auto& t : kStage)
		dev->SetTextureStageState(t[0], (D3DTEXTURESTAGESTATETYPE)t[1], t[2]);
	for (const auto& p : kSampler)
		dev->SetSamplerState(0, (D3DSAMPLERSTATETYPE)p[0], p[1]);
	dev->SetVertexShader(nullptr);
	dev->SetPixelShader(nullptr);
	dev->SetFVF(kTextFvf);
	for (const bool shadow : { true, false })
		for (TextBatch& b : g_batches)
			if (b.shadow == shadow && !b.quads.empty())
			{
				dev->SetTexture(0, b.tex);
				dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, (UINT)(b.quads.size() / 3), b.quads.data(), sizeof(TextVertex));
				b.quads.clear();
			}
	g_textState->Apply();
	dev->SetStreamSource(0, vb, offset, stride);
	for (UINT i = 0; i < kStreams; i++)
		if (freq[i] != 1)
			dev->SetStreamSourceFreq(i, freq[i]);
	if (vb)
		vb->Release();
}

// ---- Fonts ---------------------------------------------------------------------------------------

// A font D3DX couldn't make: that may pass. One for all of them, as what stops one stops the others.
static CreateRetry g_fontRetry("On-screen text");

bool TextFont::Ensure(IDirect3DDevice9* dev, UINT height, const char* failLog)
{
	if (m_font && height == m_height && dev == m_dev)
		return true;
	if (!g_fontRetry.Due())
		return false; // (a font of another height stays until then)
	// D3DX: the version the game loads, else the last one. Without it there is no text, for good.
	static PFN_D3DXCreateFontA create = nullptr;
	static bool looked = false;
	if (!looked)
		for (const char* d : { "d3dx9_42.dll", "d3dx9_43.dll" })
		{
			HMODULE m = GetModuleHandleA(d);
			if (!m)
				m = LoadLibraryA(d);
			if (m && (create = (PFN_D3DXCreateFontA)GetProcAddress(m, "D3DXCreateFontA")) != nullptr)
				break;
		}
	looked = true;
	if (!create)
	{
		static bool logged = false;
		if (failLog && !logged)
		{
			logged = true;
			LogWarn("%s", failLog);
		}
		return false;
	}
	ForgetGlyphs();
	if (m_font)
		m_font->vt->Release(m_font);
	m_font = nullptr;
	m_dev = nullptr;
	void* font = nullptr;
	HRESULT hr = create(dev, (INT)height, 0, FW_BOLD, 1, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, ANTIALIASED_QUALITY,
		DEFAULT_PITCH | FF_DONTCARE, "Consolas", &font);
	if (FAILED(hr) || !font)
	{
		g_fontRetry.Failed("could not create a D3DX font", FAILED(hr) ? hr : E_FAIL);
		return false;
	}
	g_fontRetry.Succeeded();
	m_font = (Font*)font;
	m_height = height;
	m_dev = dev;
	return true;
}

// Where each printable ASCII character is in D3DX's glyph textures, asked once: DrawTextA lays the text
// out through GDI and looks every glyph up again at each call, about 0.1 ms a line on the game's render
// thread, then draws it with up to a draw call a letter, so an open menu (each line drawn twice, for its
// shadow) cost milliseconds a frame.
void TextFont::FindGlyphs()
{
	m_glyphsTried = true;
	HDC dc = m_font->vt->GetDC(m_font);
	if (!dc)
		return;
	char chars[kGlyphs];
	WORD index[kGlyphs];
	INT width[kGlyphs];
	for (int i = 0; i < kGlyphs; i++)
		chars[i] = (char)(kFirstChar + i);
	if (GetGlyphIndicesA(dc, chars, kGlyphs, index, GGI_MARK_NONEXISTING_GLYPHS) != kGlyphs ||
		!GetCharWidth32A(dc, kFirstChar, kFirstChar + kGlyphs - 1, width))
		return;
	m_glyphsOk = true;
	for (int i = 0; i < kGlyphs && m_glyphsOk; i++)
	{
		Glyph& g = m_glyphs[i];
		g.advance = width[i];
		// (no texture: a blank, the space)
		m_glyphsOk = index[i] != 0xFFFF && SUCCEEDED(m_font->vt->GetGlyphData(m_font, index[i], &g.tex, &g.src, &g.offset));
		D3DSURFACE_DESC d;
		if (m_glyphsOk && g.tex && (m_glyphsOk = SUCCEEDED(g.tex->GetLevelDesc(0, &d)) && d.Width && d.Height))
		{
			g.du = 1.0f / (float)d.Width;
			g.dv = 1.0f / (float)d.Height;
		}
	}
	if (!m_glyphsOk)
		ForgetGlyphs(true);
}

void TextFont::ForgetGlyphs(bool tried)
{
	for (Glyph& g : m_glyphs)
	{
		if (g.tex)
			g.tex->Release();
		g = Glyph();
	}
	m_glyphsOk = false;
	m_glyphsTried = tried;
	g_batches.clear(); // they name the textures
}

void TextFont::Draw(const char* text, RECT r, DWORD format, D3DCOLOR color)
{
	if (!m_font)
		return;
	if (!m_glyphsTried)
		FindGlyphs();
	// One line from the top of r, as every caller wants it; anything else is D3DX's.
	bool ours = m_glyphsOk && (format & ~(DWORD)(DT_CENTER | DT_RIGHT)) == (DT_TOP | DT_NOCLIP | DT_SINGLELINE);
	int width = 0;
	for (const char* c = text; *c && ours; c++)
	{
		const unsigned i = (unsigned char)*c - (unsigned)kFirstChar;
		ours = i < kGlyphs;
		width += ours ? m_glyphs[i].advance : 0;
	}
	if (!ours)
	{
		KeepHooks keep(m_dev); // D3DX's sprite records a state block at its first draw
		m_font->vt->DrawTextA(m_font, nullptr, text, -1, &r, format, color);
		return;
	}
	int x = format & DT_RIGHT ? r.right - width : format & DT_CENTER ? r.left + (r.right - r.left - width) / 2 : r.left;
	for (const char* c = text; *c; c++)
	{
		const Glyph& g = m_glyphs[(unsigned char)*c - kFirstChar];
		if (g.tex && g.src.right > g.src.left)
			AddGlyph(g.tex, g.src, g.du, g.dv, x + g.offset.x, r.top + g.offset.y, color);
		x += g.advance;
	}
}

void TextFont::OnLostDevice()
{
	g_fontRetry.Reset(); // the Reset frees video memory: try again at once
	ForgetGlyphs();
	if (m_font)
		m_font->vt->OnLostDevice(m_font);
}

void TextFont::OnResetDevice()
{
	if (m_font)
		m_font->vt->OnResetDevice(m_font);
}

void TextFont::Release()
{
	g_fontRetry.Reset();
	ForgetGlyphs();
	if (m_font)
		m_font->vt->Release(m_font);
	m_font = nullptr;
	m_dev = nullptr;
}

// ---- Drawing on the back buffer ----------------------------------------------------------------------

BackBufferOverlay::BackBufferOverlay(IDirect3DDevice9* dev) : m_dev(dev)
{
	if (!dev || FAILED(dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &m_bb)) || !m_bb)
	{
		m_bb = nullptr;
		return;
	}
	D3DSURFACE_DESC d;
	if (FAILED(m_bb->GetDesc(&d)) || !d.Width || !d.Height)
	{
		m_bb->Release();
		m_bb = nullptr;
		return;
	}
	m_w = d.Width;
	m_h = d.Height;
}

bool BackBufferOverlay::Begin()
{
	if (!m_bb || m_bound)
		return false;
	m_dev->GetRenderTarget(0, &m_oldRt);
	m_dev->GetViewport(&m_oldVp);
	m_oldScissorOk = SUCCEEDED(m_dev->GetScissorRect(&m_oldScissor));
	m_dev->SetRenderTarget(0, m_bb); // resets both
	D3DVIEWPORT9 vp = { 0, 0, m_w, m_h, 0.0f, 1.0f };
	m_dev->SetViewport(&vp);
	m_bound = true;
	m_inScene = SUCCEEDED(m_dev->BeginScene());
	return m_inScene;
}

BackBufferOverlay::~BackBufferOverlay()
{
	if (!m_bb)
		return;
	if (m_bound)
	{
		if (m_inScene)
		{
			DrawBatches(m_dev);
			m_dev->EndScene();
		}
		m_dev->SetRenderTarget(0, m_oldRt ? m_oldRt : m_bb);
		m_dev->SetViewport(&m_oldVp);
		if (m_oldScissorOk)
			m_dev->SetScissorRect(&m_oldScissor);
		if (m_oldRt)
			m_oldRt->Release();
	}
	m_bb->Release();
}

// ---- Menus ---------------------------------------------------------------------------------------

static TextFont g_font; // all menus (one is shown at a time)
static SHORT(WINAPI* g_keyStateForTests)(int) = nullptr;
static bool (*g_focusForTests)() = nullptr;

void Menu_OnLostDevice()
{
	g_font.OnLostDevice();
	ReleaseTextState();
}

void Menu_OnResetDevice() { g_font.OnResetDevice(); }

void Menu_OnDeviceDestroyed()
{
	g_font.Release();
	ReleaseTextState();
}

void Menu_SetInputForTests(SHORT(WINAPI* keyState)(int), bool (*hasFocus)())
{
	g_keyStateForTests = keyState;
	g_focusForTests = hasFocus;
}

// GetAsyncKeyState is called through the import table each time (the end-to-end tests replace it there).
static bool KeyDown(int vk)
{
	if (vk <= 0 || vk >= 256)
		return false;
	SHORT s = g_keyStateForTests ? g_keyStateForTests(vk) : GetAsyncKeyState(vk);
	return (s & 0x8000) != 0;
}

static bool HasFocus() { return g_focusForTests ? g_focusForTests() : GameHasFocus(); }

// "F9" for the function keys, else the virtual-key code.
static void KeyName(int vk, char* buf, size_t n)
{
	if (vk >= VK_F1 && vk <= VK_F24)
		snprintf(buf, n, "F%d", vk - VK_F1 + 1);
	else
		snprintf(buf, n, "key 0x%02X", vk);
}

// ---- The keys hidden from the game --------------------------------------------------------------

static const BYTE kMenuKeys[] = { VK_UP, VK_DOWN, VK_LEFT, VK_RIGHT, VK_RETURN, '0', '1', '2', '3', '4', '5', '6', '7', '8', '9', VK_NUMPAD0,
	VK_NUMPAD1, VK_NUMPAD2, VK_NUMPAD3, VK_NUMPAD4, VK_NUMPAD5, VK_NUMPAD6, VK_NUMPAD7, VK_NUMPAD8, VK_NUMPAD9, VK_DELETE,
	VK_OEM_PLUS, VK_ADD, VK_OEM_MINUS, VK_SUBTRACT }; // at most 32
static volatile LONG g_heldKeys = 0; // held when the menus closed and not released since

unsigned MenuKeyBit(int vk)
{
	for (unsigned i = 0; i < sizeof(kMenuKeys); i++)
		if (vk == kMenuKeys[i])
			return 1u << i;
	return 0;
}

// The owner is read first: CloseMenus sets the held keys before it clears the owner, so there is no
// moment between the two when a reader finds neither.
unsigned MenuHiddenKeys() { return MenuOwner() != MENU_NONE ? ~0u : (unsigned)g_heldKeys; }

// Closes whatever is open. Without the held keys the game would see the key that closed the menu (it
// is still down) as a fresh press.
static void CloseMenus()
{
	LONG held = 0;
	for (BYTE vk : kMenuKeys)
		if (KeyDown(vk))
			held |= (LONG)MenuKeyBit(vk);
	InterlockedExchange(&g_heldKeys, held);
	InterlockedExchange(&g_menuOwner, MENU_NONE);
}

// Every poll, with or without focus: a key let go in another window must not stay hidden.
static void UpdateHeldKeys()
{
	LONG held = g_heldKeys;
	if (!held)
		return;
	for (BYTE vk : kMenuKeys)
		if ((held & (LONG)MenuKeyBit(vk)) && !KeyDown(vk))
			held &= ~(LONG)MenuKeyBit(vk);
	InterlockedExchange(&g_heldKeys, held);
}

// ---- The main menu ------------------------------------------------------------------------------

static Menu* g_menus[8]; // in Init order
static int g_menuCount = 0;
static int g_mainKey = -1; // [Menu] MainMenuKey, read once
static int g_mainSelected = 0;
static bool g_advanced = false; // [Menu] AdvancedMode, read with the key
static bool g_modeKeyWas = true;
static bool g_mainKeyWas = false, g_mainUpWas = true, g_mainDownWas = true, g_mainOpenWas = true, g_mainNumWas[10];

bool Menu_Advanced() { return g_advanced; }

int Menu_MainKey()
{
	if (g_mainKey < 0)
	{
		g_advanced = IniInt("Menu", "AdvancedMode", 0) != 0;
		g_mainKey = IniInt("Menu", "MainMenuKey", VK_F1);
		if (g_mainKey <= 0 || g_mainKey >= 256)
		{
			g_mainKey = 0;
			LogInfo("Menu: off ([Menu] MainMenuKey=0).");
		}
		else
		{
			char key[16];
			KeyName(g_mainKey, key, sizeof(key));
			LogInfo("Menu: %s shows/hides the main menu; Enter opens a feature's menu, 0 goes back, Del switches between simple and advanced "
					"(now %s); changes are saved to the ini.", key, g_advanced ? "advanced" : "simple");
		}
	}
	return g_mainKey;
}

bool Menu::Init()
{
	m_visible = false;
	m_enabled = Menu_MainKey() != 0;
	if (!m_enabled)
		return false;
	bool listed = false;
	for (int i = 0; i < g_menuCount; i++)
		listed = listed || g_menus[i] == this;
	if (!listed && g_menuCount < (int)(sizeof(g_menus) / sizeof(g_menus[0])))
		g_menus[g_menuCount++] = this;
	return true;
}

void Menu::Show()
{
	if (m_enabled)
		MenuClaim(MENU_MAIN); // the main menu's list
}

void Menu::Flush()
{
	if (m_dirty)
		SaveDirty();
}

void Menu::SaveDirty()
{
	for (int i = 0; i < m_def.itemCount; i++)
	{
		const MenuItem& it = m_def.items[i];
		const char* section = SectionOf(i);
		if (!(m_dirty & (1u << i)) || !section)
			continue;
		char v[32];
		IniValue(i, v, sizeof(v));
		if (IniWrite(section, it.key, v))
		{
			if (m_def.logSaves)
				LogInfo("Menu: saved [%s] %s=%s", section, it.key, v);
		}
		else
			LogWarn("Menu: could not write [%s] %s=%s to %s (error %lu)", section, it.key, v, IniPath(), GetLastError());
		AfterSave(i);
	}
	m_dirty = 0;
}

void Menu::DoChange(int item, int dir)
{
	if (!Change(item, dir))
		return;
	const MenuItem& it = m_def.items[item];
	const char* section = SectionOf(item);
	char value[64];
	Format(item, value, sizeof(value));
	if (!m_def.logIniOnChange)
		LogInfo("Menu: %s = %s", it.name, value);
	else if (!section)
		LogInfo("Menu: %s = %s   (not saved)", it.name, value);
	else
		LogInfo("Menu: %s = %s   (ini: [%s] %s)", it.name, value, section, it.key);
	if (section)
	{
		m_dirty |= 1u << item;
		m_lastChange = GetTickCount();
	}
}

int Menu::Listed(int (&items)[32]) const
{
	int n = 0;
	for (int i = 0; i < Count() && n < 32; i++)
		if (g_advanced || !m_def.items[i].advanced || ListedInSimple(i))
			items[n++] = i;
	return n;
}

static int PagesOf(int count) { return (count + kMenuPageLines - 1) / kMenuPageLines; }

// If the selected item isn't listed (any more), the one listed before it is selected instead. A held
// Left / Right then waits for its release: it was meant for the item that went.
int Menu::SelectListed(const int* items, int n)
{
	int at = 0;
	for (int i = 0; i < n && items[i] <= m_selected; i++)
		at = i;
	if (n && items[at] != m_selected)
	{
		m_selected = items[at];
		m_heldDir = 2;
	}
	return at;
}

// While shown, Up / Down and 1-9 select, + / - turn the page, 0 goes back, Left / Right change (holding repeats).
void Menu::PollInput()
{
	if (m_dirty && GetTickCount() - m_lastChange > 1000)
		SaveDirty();
	if (!HasFocus())
	{
		m_heldDir = 0;
		return;
	}
	// Opened and closed through the main menu: open while it owns the menus.
	bool open = MenuOwner() == m_def.id;
	if (open != m_visible)
	{
		m_visible = open;
		OnVisibleChanged(open);
		LogInfo("%s %s.", m_def.logName, open ? "shown" : "hidden");
	}
	int items[32];
	const int count = Listed(items);
	int at = SelectListed(items, count);
	if (!m_visible)
	{
		// Keys held while the menu opens don't count until released (2: Left / Right wait for it).
		m_heldDir = 2;
		m_upWas = m_downWas = m_nextWas = m_prevWas = true;
		for (bool& w : m_numWas)
			w = true;
		return;
	}
	const int pageStart = at - at % kMenuPageLines; // 1-9 are this page's lines
	for (int i = 0; i < 10; i++)
	{
		bool down = KeyDown(i < 9 ? '1' + i : '0') || KeyDown(i < 9 ? VK_NUMPAD1 + i : VK_NUMPAD0);
		bool press = down && !m_numWas[i];
		m_numWas[i] = down;
		if (press && i == 9)
		{
			// 0: back to the main menu.
			InterlockedCompareExchange(&g_menuOwner, MENU_MAIN, m_def.id);
			m_visible = false;
			m_heldDir = 0;
			OnVisibleChanged(false);
			LogInfo("%s hidden.", m_def.logName);
			return;
		}
		if (press && pageStart + i < count)
			at = pageStart + i;
	}
	bool up = KeyDown(VK_UP), dn = KeyDown(VK_DOWN);
	if (up && !m_upWas)
		at = (at + count - 1) % count;
	if (dn && !m_downWas)
		at = (at + 1) % count;
	// + and - (with or without Shift, or the numpad's): the first item of the next or previous page, round the ends.
	const bool next = KeyDown(VK_OEM_PLUS) || KeyDown(VK_ADD), prev = KeyDown(VK_OEM_MINUS) || KeyDown(VK_SUBTRACT);
	const int pages = PagesOf(count), turn = (next && !m_nextWas ? 1 : 0) - (prev && !m_prevWas ? 1 : 0);
	if (turn && pages > 1)
		at = (at / kMenuPageLines + turn + pages) % pages * kMenuPageLines;
	m_nextWas = next;
	m_prevWas = prev;
	m_selected = items[at];
	m_upWas = up;
	m_downWas = dn;
	int dir = KeyDown(VK_RIGHT) ? 1 : KeyDown(VK_LEFT) ? -1 : 0;
	DWORD now = GetTickCount();
	if (m_heldDir == 2)
	{
		if (!dir)
			m_heldDir = 0;
	}
	else if (dir != m_heldDir)
	{
		m_heldDir = dir;
		m_heldSince = m_lastRepeat = now;
		if (dir)
			DoChange(m_selected, dir);
	}
	else if (dir && m_def.items[m_selected].repeat && now - m_heldSince > 400 && now - m_lastRepeat > 120)
	{
		m_lastRepeat = now;
		DoChange(m_selected, dir);
	}
}

// Top right: title, help, status (if any), then the lines, each right-aligned with a drop shadow.
// `body(line)` draws them: line(text, color).
template <class F> static void DrawPanel(IDirect3DDevice9* dev, F body)
{
	BackBufferOverlay o(dev);
	if (!o.Ok())
		return;
	UINT height = o.Height() / 45;
	if (height < 14)
		height = 14;
	if (!g_font.Ensure(dev, height, "Menu: could not create a D3DX font; the menu can't be drawn (keys still work, see the log)."))
		return;
	if (!o.Begin())
		return;
	const int h = (int)g_font.Height();
	const int right = (int)o.Width() - h, step = (int)(h * 1.25f), shadow = h / 12 + 1;
	int y = h / 2;
	auto line = [&](const char* text, D3DCOLOR color) {
		const DWORD fmt = DT_RIGHT | DT_TOP | DT_NOCLIP | DT_SINGLELINE;
		g_font.Draw(text, { 0, y + shadow, right + shadow, y + h * 2 }, fmt, D3DCOLOR_ARGB(200, 0, 0, 0));
		g_font.Draw(text, { 0, y, right, y + h * 2 }, fmt, color);
		y += step;
	};
	body(line);
}

static const D3DCOLOR kTitle = D3DCOLOR_XRGB(200, 200, 200), kHelp = D3DCOLOR_XRGB(160, 160, 160), kSelected = D3DCOLOR_XRGB(255, 50, 50),
					  kNormal = D3DCOLOR_XRGB(255, 255, 255);

static const char* ModeName() { return g_advanced ? "Advanced" : "Simple"; }
static const char* ModeLine() { return g_advanced ? "Del  Switch to simple" : "Del  Switch to advanced"; }

static char NumberOf(int i) { return i < 9 ? (char)('1' + i) : ' '; }

// Title: "... - TAA (Simple)". Items: "<number>  <name>   <value>" (1-9, counting the page's lines; later ones by the arrows only),
// the selected one in red; below them the page, if there is more than one; last "0  Back" and what Del does.
void Menu::Draw(IDirect3DDevice9* dev)
{
	DrawPanel(dev, [&](auto& line) {
		char text[160], key[16], value[64], status[128];
		KeyName(g_mainKey, key, sizeof(key));
		snprintf(text, sizeof(text), "%s (%s)", m_def.title, ModeName());
		line(text, kTitle);
		snprintf(text, sizeof(text), "Up/Down select, Left/Right change, 0 back, %s close", key);
		line(text, kHelp);
		if (Status(status, sizeof(status)))
		{
			snprintf(text, sizeof(text), "Status: %s", status);
			line(text, D3DCOLOR_XRGB(255, 220, 120));
		}
		int items[32];
		const int count = Listed(items);
		const int at = SelectListed(items, count); // the last change can have taken the selected one off the list
		const int page = at / kMenuPageLines, pages = PagesOf(count), first = page * kMenuPageLines;
		for (int n = first; n < count && n < first + kMenuPageLines; n++)
		{
			const int i = items[n];
			Format(i, value, sizeof(value));
			snprintf(text, sizeof(text), "%c  %s   %s", NumberOf(n - first), m_def.items[i].name, value);
			line(text, i == m_selected ? kSelected : kNormal);
		}
		if (pages > 1)
		{
			snprintf(text, sizeof(text), "Page %d of %d   (+ next page, - previous page)", page + 1, pages);
			line(text, kTitle);
		}
		line("0  Back", kHelp);
		line(ModeLine(), kHelp);
	});
}

static void DrawMain(IDirect3DDevice9* dev)
{
	DrawPanel(dev, [&](auto& line) {
		char text[160], key[16];
		KeyName(g_mainKey, key, sizeof(key));
		snprintf(text, sizeof(text), "AC2 Shadow Overhaul (%s)", ModeName());
		line(text, kTitle);
		snprintf(text, sizeof(text), "Up/Down select, Enter open, 0 back, %s close", key);
		line(text, kHelp);
		for (int i = 0; i < g_menuCount; i++)
		{
			snprintf(text, sizeof(text), "%c  %s", NumberOf(i), g_menus[i]->HubName());
			line(text, i == g_mainSelected ? kSelected : kNormal);
		}
		line("0  Back", kHelp);
		line(ModeLine(), kHelp);
	});
}

// Main menu key: closes whatever is open, else opens the list. While the list is shown, Up / Down
// and 1-9 select, Enter / Right open, 0 closes. Del switches between simple and advanced in every menu.
// Keys held when the list appears don't count.
static void PollMain()
{
	if (!HasFocus())
		return;
	bool key = KeyDown(g_mainKey);
	if (key && !g_mainKeyWas)
	{
		bool open = MenuOwner() != MENU_NONE;
		if (open)
			CloseMenus();
		else
			InterlockedExchange(&g_menuOwner, MENU_MAIN);
		LogInfo("Main menu %s.", open ? "hidden" : "shown");
		g_mainKeyWas = true;
		g_mainUpWas = g_mainDownWas = g_mainOpenWas = g_modeKeyWas = true;
		for (bool& w : g_mainNumWas)
			w = true;
		return; // the list's keys count from the next poll
	}
	g_mainKeyWas = key;
	const bool modeKey = KeyDown(VK_DELETE);
	if (modeKey && !g_modeKeyWas && MenuOwner() != MENU_NONE)
	{
		g_advanced = !g_advanced;
		LogInfo("Menu: %s mode.", g_advanced ? "advanced" : "simple");
		if (!IniWrite("Menu", "AdvancedMode", g_advanced ? "1" : "0"))
			LogWarn("Menu: could not write [Menu] AdvancedMode to %s (error %lu)", IniPath(), GetLastError());
	}
	g_modeKeyWas = modeKey;
	if (MenuOwner() != MENU_MAIN || g_menuCount == 0)
	{
		g_mainUpWas = g_mainDownWas = g_mainOpenWas = true;
		for (bool& w : g_mainNumWas)
			w = true;
		return;
	}
	if (g_mainSelected >= g_menuCount)
		g_mainSelected = 0;
	for (int i = 0; i < 10; i++)
	{
		bool down = KeyDown(i < 9 ? '1' + i : '0') || KeyDown(i < 9 ? VK_NUMPAD1 + i : VK_NUMPAD0);
		bool press = down && !g_mainNumWas[i];
		g_mainNumWas[i] = down;
		if (press && i == 9)
		{
			CloseMenus();
			LogInfo("Main menu hidden.");
			return;
		}
		if (press && i < g_menuCount)
			g_mainSelected = i;
	}
	bool up = KeyDown(VK_UP), dn = KeyDown(VK_DOWN);
	if (up && !g_mainUpWas)
		g_mainSelected = (g_mainSelected + g_menuCount - 1) % g_menuCount;
	if (dn && !g_mainDownWas)
		g_mainSelected = (g_mainSelected + 1) % g_menuCount;
	g_mainUpWas = up;
	g_mainDownWas = dn;
	bool enter = KeyDown(VK_RETURN) || KeyDown(VK_RIGHT);
	if (enter && !g_mainOpenWas)
		InterlockedCompareExchange(&g_menuOwner, g_menus[g_mainSelected]->Id(), MENU_MAIN);
	g_mainOpenWas = enter;
}

void Menu_MainOnPresent(IDirect3DDevice9* dev)
{
	ReleaseIdleTextState();
	if (Menu_MainKey() == 0)
		return;
	UpdateHeldKeys();
	PollMain();
	if (MenuOwner() == MENU_MAIN && dev)
		DrawMain(dev);
}

void Menu::OnPresent(IDirect3DDevice9* dev)
{
	if (!m_enabled)
		return;
	PollInput();
	if (m_visible && dev)
		Draw(dev);
}

} // namespace core

namespace core
{
bool MenuKeyHeld(int vk) { return HasFocus() && KeyDown(vk); }
}
