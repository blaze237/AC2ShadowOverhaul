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
//    from before it in the ini.
#include "core/menu.h"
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

static TestMenu A(kDefA), B(kDefB);
static std::string g_ini;

static void Poll() // one Present
{
	core::Menu_MainOnPresent(nullptr);
	A.OnPresent(nullptr);
	B.OnPresent(nullptr);
}

static void Press(int vk)
{
	g_keys[vk] = true;
	Poll();
	g_keys[vk] = false;
	Poll();
}

static int IniGet(const char* key) { return GetPrivateProfileIntA("Test", key, -999, g_ini.c_str()); }

int main()
{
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

	printf(g_fail ? "%d FAILURES\n" : "all menu engine checks passed\n", g_fail);
	DeleteFileA(g_ini.c_str());
	return g_fail ? 1 : 0;
}
