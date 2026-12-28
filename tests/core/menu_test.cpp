// Tests the shared menu engine (src/core/menu.cpp) with a fake keyboard and two small menus:
//  - hidden, a menu ignores every key; the main menu key (F1) shows the list, Enter opens the
//    selected menu, 0 goes back to the list (and closes the list), F1 closes everything;
//  - Up / Down wrap, 1-9 select (only items that are listed), Left / Right change;
//  - holding Left / Right repeats after 400 ms (not for items that don't repeat);
//  - keys held while a menu opens don't count until released; nothing happens without focus;
//  - going back and opening the other hides the first (it is told); the arrows reach only the open one;
//  - changes are logged and saved to the ini a second after the last one (plus AfterSave's
//    writes), items without an ini key are not saved, Flush saves at once;
//  - an item that flushes, then changes the other values (an "All effects" switch) leaves the values
//    from before it in the ini;
//  - simple and advanced mode: Del switches and saves it while a menu is open; simple lists and numbers only
//    its items, and an advanced one it has to list for now until that is switched back;
//  - a list longer than a page: + / - turn the page, round the ends, 1-9 are the page's lines, Up / Down cross pages;
//  - the keys hidden from the game: all the menus' while one is open, then those still held when it
//    closed, each until it is released (inputblock_test.cpp has the game's side).
// And the pass-through scope the text is drawn in (features.h): one thread's doesn't end or keep another's.
#include "core/menu.h"
#include "features.h"
#include "common.h"
#include <windows.h>
#include <stdio.h>
#include <string>

static int g_fail = 0;
#define CHECK(cond, ...)                                                                                                              \
	do                                                                                                                                \
	{                                                                                                                                 \
		if (!(cond))                                                                                                                  \
		{                                                                                                                             \
			g_fail++;                                                                                                                 \
			printf("FAIL %s:%d: ", __FILE__, __LINE__);                                                                               \
			printf(__VA_ARGS__);                                                                                                      \
			printf("\n");                                                                                                             \
		}                                                                                                                             \
	} while (0)

static bool g_keys[256];
static bool g_focus = true;
static SHORT WINAPI FakeKeyState(int vk) { return vk >= 0 && vk < 256 && g_keys[vk] ? (SHORT)0x8000 : 0; }
static bool FakeFocus() { return g_focus; }

// ---- A test menu: integer values, item 3 doesn't repeat, item 4 isn't saved ----------------------

static const core::MenuItem kItems[] = {
	{ "Alpha", "Test", "Alpha", true },
	{ "Beta", "Test", "Beta", true },
	{ "Gamma", "Test", "Gamma", true },
	{ "Once", "Test", "Once", false },
	{ "Unsaved", nullptr, nullptr, true },
	{ "Six", "Test", "Six", true },
	{ "Seven", "Test", "Seven", true },
	{ "Eight", "Test", "Eight", true },
	{ "Nine", "Test", "Nine", true },
	{ "Ten", "Test", "Ten", true },
	{ "Eleven", "Test", "Eleven", true },
};
static const int kCount = sizeof(kItems) / sizeof(kItems[0]);
static const core::MenuDef kDefA = { core::MENU_SSGI, "Test A", "Menu A", "A settings", kItems, kCount, false, true };
static const core::MenuDef kDefB = { core::MENU_TAA, "Test B", "Menu B", "B settings", kItems, 3, false, true };

class TestMenu : public core::Menu
{
public:
	explicit TestMenu(const core::MenuDef& d) : Menu(d) {}
	int value[16] = {};
	int changes = 0, afterSaves = 0, shown = 0, hidden = 0;
	int listed = kCount;
	bool allSwitch = false; // item 4 (not saved) sets Alpha and Beta to 0, as the "All effects" switches do

protected:
	int Count() const override { return listed; }
	void Format(int item, char* buf, size_t n) override { snprintf(buf, n, "%d", value[item]); }
	void IniValue(int item, char* buf, size_t n) override { snprintf(buf, n, "%d", value[item]); }
	bool Change(int item, int dir) override
	{
		if (item == 2 && value[2] + dir < 0)
			return false; // a value that can't change: not logged or saved
		if (item == 4 && allSwitch)
		{
			Flush();
			value[0] = value[1] = 0;
		}
		value[item] += dir;
		changes++;
		return true;
	}
	void AfterSave(int item) override
	{
		afterSaves++;
		if (item == 0)
			IniWrite("Test", "AlphaExtra", "1");
	}
	void OnVisibleChanged(bool visible) override { (visible ? shown : hidden)++; }
};

// Two items simple mode leaves out: the second and the last, which is listed while it isn't 0 (a debug view).
static const core::MenuItem kModeItems[] = {
	{ "One", "Mode", "One", true },
	{ "Two", "Mode", "Two", true, true },
	{ "Three", "Mode", "Three", true },
	{ "View", "Mode", "View", true, true },
};
static const core::MenuDef kDefC = { core::MENU_WATER, "Test C", "Menu C", "C settings", kModeItems, 4, false, true };
class ModeMenu : public TestMenu
{
public:
	ModeMenu() : TestMenu(kDefC) { listed = 4; }

protected:
	bool ListedInSimple(int item) const override { return item == 3 && value[3] != 0; }
};

// 32 items (the most a menu can have): pages of 20 and 12, or in simple mode the first 18 on one page.
static core::MenuItem g_longItems[32];
static const core::MenuDef kDefD = { core::MENU_VOLUMETRICS, "Test D", "Menu D", "D settings", g_longItems, 32, false, true };
class LongMenu : public core::Menu
{
public:
	LongMenu() : Menu(kDefD)
	{
		for (int i = 0; i < 32; i++)
			g_longItems[i] = { "Item", nullptr, nullptr, true, i >= 18 };
	}

protected:
	void Format(int, char* buf, size_t n) override { snprintf(buf, n, "0"); }
	void IniValue(int, char* buf, size_t n) override { snprintf(buf, n, "0"); }
	bool Change(int, int) override { return false; }
};

static TestMenu A(kDefA), B(kDefB);
static ModeMenu C;
static LongMenu D;
static std::string g_ini;

static void Poll() // one Present
{
	core::Menu_MainOnPresent(nullptr);
	A.OnPresent(nullptr);
	B.OnPresent(nullptr);
	C.OnPresent(nullptr);
	D.OnPresent(nullptr);
}

static void Press(int vk)
{
	g_keys[vk] = true;
	Poll();
	g_keys[vk] = false;
	Poll();
}

static int IniGet(const char* key) { return GetPrivateProfileIntA("Test", key, -999, g_ini.c_str()); }

volatile LONG g_fxPassthroughThreads[kFxPassthroughThreads] = {}; // features.cpp's

// Another thread's scope opens inside this thread's and closes after it.
static HANDLE g_opened, g_close;
static bool g_otherOk = false;
static DWORD WINAPI OtherScope(LPVOID)
{
	g_otherOk = !Fx_Passthrough();
	{
		FxPassthroughScope scope;
		SetEvent(g_opened);
		WaitForSingleObject(g_close, INFINITE);
		g_otherOk = g_otherOk && Fx_Passthrough();
	}
	g_otherOk = g_otherOk && !Fx_Passthrough();
	return 0;
}

static void TestPassthrough()
{
	g_opened = CreateEventA(nullptr, FALSE, FALSE, nullptr);
	g_close = CreateEventA(nullptr, FALSE, FALSE, nullptr);
	HANDLE t = nullptr;
	{
		FxPassthroughScope scope;
		{
			FxPassthroughScope inner;
			CHECK(Fx_Passthrough(), "no pass-through in a nested scope");
		}
		CHECK(Fx_Passthrough(), "a nested scope ended the outer one's pass-through");
		t = CreateThread(nullptr, 0, OtherScope, nullptr, 0, nullptr);
		WaitForSingleObject(g_opened, INFINITE);
		CHECK(Fx_Passthrough(), "another thread's scope took this one's pass-through");
	}
	CHECK(!Fx_Passthrough(), "pass-through left on");
	SetEvent(g_close);
	WaitForSingleObject(t, INFINITE);
	CHECK(g_otherOk, "the other thread's pass-through was wrong");
	CHECK(!Fx_Passthrough(), "pass-through on again after the other thread's scope ended");
}

int main()
{
	TestPassthrough();
	char dir[MAX_PATH];
	GetFullPathNameA(".", MAX_PATH, dir, nullptr);
	g_ini = std::string(dir) + "\\menu_test.ini";
	DeleteFileA(g_ini.c_str());
	WritePrivateProfileStringA("Menu", "MainMenuKey", "0x70", g_ini.c_str());
	IniSetPath(g_ini.c_str());
	LogInit("menu_test.log", true);
	core::Menu_SetInputForTests(FakeKeyState, FakeFocus);
	CHECK(A.Init() && B.Init() && A.Enabled() && B.Enabled(), "menus not enabled");

	// Hidden: nothing reacts.
	Press(VK_RIGHT);
	Press(VK_DOWN);
	CHECK(A.changes == 0 && A.Selected() == 0 && !A.Visible(), "a hidden menu reacted");

	// The main menu: F1 shows the list, 0 closes it, Enter opens the selected entry (A, the first).
	Press(VK_F1);
	CHECK(core::MenuOwner() == core::MENU_MAIN && !A.Visible(), "F1 didn't show the main menu");
	Press('0');
	CHECK(core::MenuOwner() == core::MENU_NONE, "0 didn't close the main menu");

	// Hidden from the game: every menu key while open; after closing, only what is still held.
	const unsigned k0 = core::MenuKeyBit('0'), kDown = core::MenuKeyBit(VK_DOWN);
	CHECK(k0 && kDown && k0 != kDown && core::MenuKeyBit(VK_RETURN) && !core::MenuKeyBit('W') && !core::MenuKeyBit(0), "key bits");
	CHECK(core::MenuHiddenKeys() == 0, "keys hidden with every menu closed");
	Press(VK_F1);
	CHECK((core::MenuHiddenKeys() & (k0 | kDown)) == (k0 | kDown), "the menu keys aren't hidden while a menu is open");
	Press(VK_RETURN); // into A
	g_keys['0'] = true;
	Poll(); // back to the list; still held
	CHECK(core::MenuOwner() == core::MENU_MAIN && core::MenuHiddenKeys() == ~0u, "going back to the list ended the hiding");
	g_keys['0'] = false;
	Poll();
	g_keys[VK_DOWN] = g_keys['0'] = true;
	Poll(); // Down moves to B, 0 closes the list
	CHECK(core::MenuOwner() == core::MENU_NONE && core::MenuHiddenKeys() == (k0 | kDown), "held keys not hidden after closing with 0 (%x)",
		core::MenuHiddenKeys());
	g_keys['0'] = false;
	g_focus = false; // released in another window
	Poll();
	CHECK(core::MenuHiddenKeys() == kDown, "0 still hidden after its release (%x)", core::MenuHiddenKeys());
	g_focus = true;
	g_keys[VK_DOWN] = false;
	g_keys['0'] = true; // a new press, with the menus closed: the game's
	Poll();
	CHECK(core::MenuHiddenKeys() == 0, "a key pressed with the menus closed is hidden (%x)", core::MenuHiddenKeys());
	g_keys['0'] = false;
	Poll();
	A.shown = A.hidden = 0;
	Press(VK_F1);
	Press(VK_RETURN);
	CHECK(A.Visible() && core::MenuOwner() == core::MENU_SSGI && A.shown == 1, "A not shown");
	Press(VK_UP); // wraps to the last item
	CHECK(A.Selected() == kCount - 1, "Up from the first item selected %d", A.Selected());
	Press(VK_DOWN); // wraps back
	CHECK(A.Selected() == 0, "Down from the last item selected %d", A.Selected());
	Press('0'); // back to the list, then in again: the selection is kept
	CHECK(!A.Visible() && core::MenuOwner() == core::MENU_MAIN && A.hidden == 1, "0 didn't go back to the main menu");
	Press(VK_RETURN);
	CHECK(A.Visible() && A.Selected() == 0 && A.shown == 2, "Enter didn't reopen A");
	Press(VK_NUMPAD2);
	CHECK(A.Selected() == 1, "numpad 2 selected %d", A.Selected());
	Press(VK_RIGHT);
	Press(VK_RIGHT);
	Press(VK_LEFT);
	CHECK(A.value[1] == 1 && A.changes == 3, "Beta %d after Right, Right, Left (%d changes)", A.value[1], A.changes);
	CHECK(IniGet("Beta") == -999, "saved before the delay");

	// A change that doesn't happen isn't counted (and later not saved).
	Press('3');
	Press(VK_LEFT);
	CHECK(A.value[2] == 0 && A.changes == 3, "Gamma changed below 0");

	// Fewer items listed: number keys past them do nothing, the selection stays in range.
	A.listed = 4;
	Press('6');
	CHECK(A.Selected() == 2, "6 selected item %d with 4 listed", A.Selected());
	Press(VK_DOWN);
	Press(VK_DOWN);
	CHECK(A.Selected() == 0, "Down past the 4 listed items selected %d", A.Selected());
	A.listed = kCount;

	// Holding: one change at once, repeats only after 400 ms, then about every 120 ms.
	Press('1');
	int before = A.value[0];
	g_keys[VK_RIGHT] = true;
	DWORD start = GetTickCount();
	Poll();
	while (GetTickCount() - start < 300)
	{
		Sleep(10);
		Poll();
	}
	CHECK(A.value[0] == before + 1, "held 300 ms: %d changes (expected 1)", A.value[0] - before);
	while (GetTickCount() - start < 1000)
	{
		Sleep(10);
		Poll();
	}
	g_keys[VK_RIGHT] = false;
	Poll();
	int held = A.value[0] - before;
	CHECK(held >= 4 && held <= 7, "held 1 s: %d changes (expected about 1 + 600 / 120)", held);
	// An item that doesn't repeat.
	Press('4');
	g_keys[VK_RIGHT] = true;
	start = GetTickCount();
	while (GetTickCount() - start < 700)
	{
		Poll();
		Sleep(10);
	}
	g_keys[VK_RIGHT] = false;
	Poll();
	CHECK(A.value[3] == 1, "a non-repeating item changed %d times while held", A.value[3]);

	// The unsaved item.
	Press('5');
	Press(VK_RIGHT);
	CHECK(A.value[4] == 1, "Unsaved not changed");

	// Saving: a second after the last change, on a poll.
	Sleep(1100);
	Poll();
	CHECK(IniGet("Beta") == 1 && IniGet("Alpha") == A.value[0] && IniGet("Once") == 1, "not saved after the delay (Beta %d, Alpha %d, Once %d)",
		IniGet("Beta"), IniGet("Alpha"), IniGet("Once"));
	CHECK(IniGet("Unsaved") == -999 && IniGet("Gamma") == -999, "an unsaved or unchanged item was written");
	CHECK(IniGet("AlphaExtra") == 1 && A.afterSaves == 3, "AfterSave not called for each saved item (%d)", A.afterSaves);

	// No focus: keys ignored.
	g_focus = false;
	Press(VK_RIGHT);
	CHECK(A.value[4] == 1, "a key acted without focus");
	g_focus = true;

	// Back, then B (the second entry) opens; the arrows reach only B. Keys held meanwhile don't count.
	int aChanges = A.changes;
	g_keys[VK_DOWN] = true;
	Press('0');
	Press('2');
	Press(VK_RETURN);
	Poll();
	CHECK(B.Visible() && !A.Visible() && A.hidden == 2 && core::MenuOwner() == core::MENU_TAA, "B didn't open after A");
	CHECK(B.Selected() == 0, "Down held while B opened moved its selection (%d)", B.Selected());
	g_keys[VK_DOWN] = false;
	Poll();
	Press(VK_DOWN);
	Press(VK_RIGHT);
	CHECK(B.Selected() == 1 && B.value[1] == 1 && A.changes == aChanges, "the arrows didn't go to B only");

	// Flush writes at once; closing B releases ownership.
	B.Flush();
	CHECK(IniGet("Beta") == 1, "flush didn't save");
	Press(VK_F1);
	CHECK(!B.Visible() && core::MenuOwner() == core::MENU_NONE, "F1 didn't close B");
	Press(VK_RIGHT);
	CHECK(B.value[1] == 1 && A.changes == aChanges, "a key acted with every menu closed");

	// An "All effects" switch right after a change: the change is saved as made, and only once.
	Press(VK_F1);
	Press('1');
	Press(VK_RETURN);
	Press('2');
	Press(VK_RIGHT);
	const int beta = A.value[1], saves = A.afterSaves;
	A.allSwitch = true;
	Press('5');
	Press(VK_RIGHT);
	CHECK(A.value[1] == 0 && IniGet("Beta") == beta && A.afterSaves == saves + 1, "the switch: Beta %d, saved as %d (expected %d), %d saves", A.value[1],
		IniGet("Beta"), beta, A.afterSaves - saves);
	Sleep(1100);
	Poll();
	CHECK(IniGet("Beta") == beta && IniGet("Unsaved") == -999 && A.afterSaves == saves + 1, "after the delay: Beta saved as %d (expected %d)",
		IniGet("Beta"), beta);

	// Simple mode (the default) and advanced: Del does nothing while the menus are closed.
	auto saved = [] { return GetPrivateProfileIntA("Menu", "AdvancedMode", -999, g_ini.c_str()); };
	Press(VK_F1); // closes A
	CHECK(core::MenuOwner() == core::MENU_NONE, "A not closed");
	Press(VK_DELETE);
	CHECK(!core::Menu_Advanced() && saved() == -999, "not simple by default, or Del acted with the menus closed");
	C.Init();
	Press(VK_F1);
	Press('3');
	Press(VK_RETURN);
	CHECK(C.Visible() && core::MenuKeyBit(VK_DELETE), "C not open");
	Press('2');
	CHECK(C.Selected() == 2, "simple: 2 selected item %d, not Three", C.Selected());
	Press('3'); // not listed
	CHECK(C.Selected() == 2, "simple: 3 selected item %d", C.Selected());
	Press(VK_DOWN);
	CHECK(C.Selected() == 0, "simple: Down from the last listed item selected %d", C.Selected());
	Press(VK_DELETE);
	CHECK(core::Menu_Advanced() && saved() == 1, "Del didn't switch to advanced, or it isn't saved (%d)", saved());
	Press(VK_DOWN);
	CHECK(C.Selected() == 1, "advanced: Down selected %d", C.Selected());
	Press(VK_DELETE); // Two isn't listed now: the one before it
	CHECK(!core::Menu_Advanced() && saved() == 0 && C.Selected() == 0, "back to simple: mode saved %d, item %d", saved(), C.Selected());
	Press(VK_DELETE);
	Press('4');
	Press(VK_RIGHT);
	Press(VK_DELETE);
	CHECK(C.Selected() == 3 && C.value[3] == 1, "simple: a view that's on isn't listed (item %d)", C.Selected());
	g_keys[VK_LEFT] = true; // off: it goes, and holding on doesn't change the item selected instead
	for (start = GetTickCount(); GetTickCount() - start < 700; Sleep(10))
		Poll();
	g_keys[VK_LEFT] = false;
	Poll();
	CHECK(C.value[3] == 0 && C.Selected() == 2 && C.value[2] == 0, "view switched off: item %d, Three %d, view %d", C.Selected(), C.value[2], C.value[3]);
	Press('0');
	Press(VK_DELETE); // in the main menu too
	CHECK(core::MenuOwner() == core::MENU_MAIN && core::Menu_Advanced(), "Del in the main menu didn't switch the mode");

	// Pages.
	D.Init();
	Press('4');
	Press(VK_RETURN);
	CHECK(D.Visible() && D.Selected() == 0, "D not open");
	const unsigned pageKeys[] = { VK_OEM_PLUS, VK_ADD, VK_OEM_MINUS, VK_SUBTRACT };
	for (unsigned vk : pageKeys)
	{
		CHECK(core::MenuKeyBit((int)vk), "page key 0x%02X isn't hidden from the game", vk);
		Press((int)vk); // two pages: either way goes to the other
		CHECK(D.Selected() == 20, "page key 0x%02X on page 1 selected %d", vk, D.Selected());
		Press('3');
		CHECK(D.Selected() == 22, "3 on page 2 selected %d", D.Selected());
		Press((int)vk);
		CHECK(D.Selected() == 0, "page key 0x%02X on page 2 selected %d", vk, D.Selected());
	}
	Press(VK_UP);
	CHECK(D.Selected() == 31, "Up from the first item selected %d", D.Selected());
	Press(VK_DOWN);
	Press(VK_OEM_PLUS);
	Press(VK_UP);
	CHECK(D.Selected() == 19, "Up from page 2 selected %d", D.Selected());
	Press(VK_DOWN);
	Press(VK_DELETE); // simple: one page, and the selection goes to its last item
	CHECK(!core::Menu_Advanced() && D.Selected() == 17, "simple from page 2 selected %d", D.Selected());
	Press(VK_OEM_PLUS);
	Press(VK_OEM_MINUS);
	CHECK(D.Selected() == 17, "+ or - moved the selection (%d) with one page", D.Selected());

	printf(g_fail ? "%d FAILURES\n" : "all menu engine checks passed\n", g_fail);
	DeleteFileA(g_ini.c_str());
	return g_fail ? 1 : 0;
}
