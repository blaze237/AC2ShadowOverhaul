// The in-game menus: one engine for the six (shadows & AO, SSGI, volumetrics, TAA, motion blur,
// water), each an item table plus callbacks, reached through one main menu.
//
// The main menu key ([Menu] MainMenuKey, default F1) shows / hides the main menu in the top-right
// corner: a list of the feature menus ("Shadows & AO settings", ...). Up / Down or 1-9 select one,
// Enter (or Right) opens it, 0 closes the main menu. In a feature menu: Up / Down or 1-9 select an
// item (drawn in red), Left / Right change it (holding repeats after 400 ms, then every 120 ms), 0
// goes back to the main menu. The main menu key closes everything from anywhere. Changes apply at once, are logged, and are
// saved to the ini a second after the last change (so holding a key doesn't rewrite the file on
// every repeat) and at exit. While hidden a menu ignores every key, and keys held when it opens
// don't count until released. Only one menu is open at a time: MenuOwner() says which (MENU_MAIN
// for the main list).
//
// The menus have two modes, named in every title: simple lists only each effect's main settings,
// advanced all of them (MenuItem::advanced marks the ones only it lists). Del switches between them while
// a menu is open; the mode is saved ([Menu] AdvancedMode). It only changes what is listed: a setting
// that isn't keeps its value and its effect.
//
// A feature menu with more than kMenuPageLines items listed is split into pages: + goes to the next, - to the
// previous, and so do Up / Down past the ends of a page. 1-9 count the lines of the page shown.
//
// Text is drawn with the glyphs of an ID3DXFont from the d3dx9_42.dll the game already loads, just before Present,
// on the back buffer through the device's vtable (the hooks pass those calls straight on while
// Fx_Passthrough() holds on the render thread, features.h).
#pragma once

#include <windows.h>
#include <d3d9.h>

namespace core
{

// ---- Which menu is open --------------------------------------------------------------------------

enum MenuId
{
	MENU_NONE = 0,
	MENU_MAIN, // the main menu's list
	MENU_SHADOWS,
	MENU_SSGI,
	MENU_TAA,
	MENU_VOLUMETRICS,
	MENU_MOTIONBLUR,
	MENU_WATER,
};
// A key is held and the game window has focus (the test hooks apply). Used by the all-effects key.
bool MenuKeyHeld(int vk);

int MenuOwner();
void MenuClaim(int id);   // this menu was opened
void MenuRelease(int id); // this menu was closed (only clears ownership if it still has it)

// The menus' keys (arrows, Enter, Del, + and -, 0-9 and the numpad's), one bit each; 0 for any other key.
unsigned MenuKeyBit(int vk);
// The menu keys the game must not see right now (inputblock.cpp): all of them while a menu is open;
// once the menus have closed, the ones that were still held then, each until it is released (seen at
// a Present). Any thread may ask, without a lock.
unsigned MenuHiddenKeys();

// ---- Text ----------------------------------------------------------------------------------------

// A bold Consolas ID3DXFont (only the few methods used here are declared).
class TextFont
{
public:
	// Creates the font, or re-creates it when the height or the device changes. False without one: if
	// there is no D3DX, for good (then `failLog`, if any, is logged once); if D3DX could not make it, until
	// it is tried again (core::CreateRetry, one for all fonts; at once after a Reset or on a new device).
	bool Ensure(IDirect3DDevice9* dev, UINT height, const char* failLog = nullptr);
	UINT Height() const { return m_height; }
	// Inside a BackBufferOverlay (after Begin): what is drawn goes to the screen together when it ends.
	void Draw(const char* text, RECT r, DWORD format, D3DCOLOR color);
	void OnLostDevice();
	void OnResetDevice();
	void Release(); // it holds a reference on its device: goes when the game makes a new one

private:
	struct Font;
	enum { kFirstChar = 32, kGlyphs = 95 }; // printable ASCII; other text is left to D3DX's DrawText
	struct Glyph
	{
		IDirect3DTexture9* tex = nullptr; // holds a reference
		RECT src = {};
		POINT offset = {}; // from the pen position and the line's top
		int advance = 0;
		float du = 0, dv = 0; // a texel
	};
	void FindGlyphs();
	void ForgetGlyphs(bool tried = false);

	Font* m_font = nullptr;
	Glyph m_glyphs[kGlyphs];
	bool m_glyphsTried = false, m_glyphsOk = false;
	IDirect3DDevice9* m_dev = nullptr; // the device it was made on
	UINT m_height = 0;
};

// Draws on the back buffer with a full viewport, then puts the game's render target 0, viewport and
// scissor rectangle back: construct, check Ok(), Begin() (binds it and begins a scene), draw; the
// destructor draws the text (together, a draw call for each glyph texture), ends the scene and restores.
class BackBufferOverlay
{
public:
	explicit BackBufferOverlay(IDirect3DDevice9* dev);
	~BackBufferOverlay();
	bool Ok() const { return m_bb != nullptr; } // the back buffer and its size are known
	UINT Width() const { return m_w; }
	UINT Height() const { return m_h; }
	bool Begin(); // false if BeginScene failed (nothing to draw; still restored)

private:
	IDirect3DDevice9* m_dev;
	IDirect3DSurface9* m_bb = nullptr;
	IDirect3DSurface9* m_oldRt = nullptr;
	D3DVIEWPORT9 m_oldVp = {};
	RECT m_oldScissor = {};
	bool m_oldScissorOk = false;
	UINT m_w = 0, m_h = 0;
	bool m_bound = false, m_inScene = false;
};

// ---- Menus ---------------------------------------------------------------------------------------

struct MenuItem
{
	const char* name;
	const char* section; // ini section its value is saved in; null = not saved
	const char* key;     // ini key
	bool repeat;         // holding Left / Right repeats the change
	bool advanced = false; // listed in advanced mode only
};

enum { kMenuPageLines = 20 }; // the most items shown at once: with the lines around them they fit the screen's height

struct MenuDef
{
	int id;                 // MenuId
	const char* title;      // first line, "AC2 Shadow Overhaul - ..."
	const char* logName;    // logged as "<logName> shown." / "hidden."
	const char* hubName;    // its line in the main menu
	const MenuItem* items;
	int itemCount;          // at most 32
	bool logIniOnChange;    // changes logged with their ini key: "Menu: X = v   (ini: [S] K)" / "(not saved)"
	bool logSaves;          // "Menu: saved [S] K=v" for each write
};

class Menu
{
public:
	explicit Menu(const MenuDef& def) : m_def(def) {}
	virtual ~Menu() {}

	bool Init(); // adds it to the main menu; false if the main menu key is 0 (no menus)
	bool Enabled() const { return m_enabled; }
	bool Visible() const { return m_visible; }
	int Selected() const { return m_selected; }
	void Show(); // shows the main menu's list at start ([Menu] StartVisible)
	int Id() const { return m_def.id; }
	const char* HubName() const { return m_def.hubName; }
	// Polls the keys, then draws if shown. A null device: keys only (tests).
	void OnPresent(IDirect3DDevice9* dev);
	void Flush(); // writes unsaved changes now (at exit, and before an "All effects" switch changes the values)

protected:
	virtual int Count() const { return m_def.itemCount; } // items there are now (a prefix of the table), in advanced mode
	// An advanced item that simple mode must list for now, so that it can be switched back: a debug view
	// that is on, an "All ... effects" switch that is off.
	virtual bool ListedInSimple(int item) const { (void)item; return false; }
	virtual void Format(int item, char* buf, size_t n) = 0;   // the value as shown
	virtual void IniValue(int item, char* buf, size_t n) = 0; // the value as saved
	virtual bool Change(int item, int dir) = 0; // Left -1 / Right +1; false: nothing changed (not logged, not saved)
	virtual const char* SectionOf(int item) { return m_def.items[item].section; } // where an item is saved (null: not saved)
	virtual void AfterSave(int item) { (void)item; } // more ini writes that go with an item
	virtual bool Status(char* buf, size_t n) { (void)buf, (void)n; return false; } // "Status: ..." line, if any
	virtual void OnVisibleChanged(bool visible) { (void)visible; }

private:
	int Listed(int (&items)[32]) const; // the items the mode lists; returns how many
	int SelectListed(const int* items, int n); // moves the selection to one of them if it isn't; returns its place
	void PollInput();
	void Draw(IDirect3DDevice9* dev);
	void DoChange(int item, int dir);
	void SaveDirty();

	const MenuDef& m_def;
	bool m_enabled = false;
	bool m_visible = false;
	int m_selected = 0;
	unsigned m_dirty = 0; // bit per item
	DWORD m_lastChange = 0;
	// Input state between polls.
	bool m_upWas = false, m_downWas = false, m_nextWas = false, m_prevWas = false, m_numWas[10] = {};
	int m_heldDir = 0;
	DWORD m_heldSince = 0, m_lastRepeat = 0;
};

// The main menu: call once per Present before the feature menus' OnPresent (keys, then drawn if
// its list is shown). A null device: keys only (tests).
void Menu_MainOnPresent(IDirect3DDevice9* dev);
int Menu_MainKey(); // [Menu] MainMenuKey (0 = no menus)
bool Menu_Advanced(); // the menus are in advanced mode (else simple)

// The menus' font (all of them share it), and what all on-screen text is drawn with, across a device reset.
void Menu_OnLostDevice();
void Menu_OnResetDevice();
void Menu_OnDeviceDestroyed(); // the game is making a new device: releases it

// Tests: replaces GetAsyncKeyState and the game-focus check (null = the real ones).
void Menu_SetInputForTests(SHORT(WINAPI* keyState)(int vk), bool (*hasFocus)());

} // namespace core
