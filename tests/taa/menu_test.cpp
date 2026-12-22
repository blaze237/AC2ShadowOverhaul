// Tests the TAA in-game menu's input and saving (src/taa/menu.cpp on the shared menu engine) with a
// fake keyboard: F1 opens the main menu, Enter its only entry (TAA), 0 goes back, arrows select and change, values reach the TAA settings at once and
// land in the ini a second later (comments kept); keys do nothing while it's hidden.
#include <windows.h>
static bool g_keys[256];
static SHORT WINAPI FakeAsyncKeyState(int vk) { return vk >= 0 && vk < 256 && g_keys[vk] ? (SHORT)0x8000 : 0; }
static bool FakeFocus() { return true; }
#include "taa/menu.cpp"
using namespace taa;
#include <string>

static int g_failures = 0;
#define CHECK(cond, ...) do { if (!(cond)) { printf("  FAIL: " __VA_ARGS__); printf("\n"); g_failures++; } } while (0)

static void Press(int vk)
{
	g_keys[vk] = true;
	core::Menu_MainOnPresent(nullptr);
	Menu_OnPresent(nullptr);
	g_keys[vk] = false;
	core::Menu_MainOnPresent(nullptr);
	Menu_OnPresent(nullptr);
}

static std::string ReadFile(const char* path)
{
	std::string s;
	if (FILE* f = fopen(path, "rb"))
	{
		char b[4096];
		size_t n;
		while ((n = fread(b, 1, sizeof(b), f)) > 0)
			s.append(b, n);
		fclose(f);
	}
	return s;
}

int main()
{
	char dir[MAX_PATH];
	GetFullPathNameA(".", MAX_PATH, dir, nullptr);
	std::string ini = std::string(dir) + "\\menu_test.ini";
	CHECK(CopyFileA("..\\..\\AC2ShadowOverhaul.ini", ini.c_str(), FALSE), "could not copy the ini");
	IniSetPath(ini.c_str());
	LogInit("menu_test.log", true);
	core::Menu_SetInputForTests(FakeAsyncKeyState, FakeFocus);
	// Disabled in the ini: off, but its settings are the ini's (its menu shows and saves them).
	WritePrivateProfileStringA("TAA", "Enabled", "0", ini.c_str());
	WritePrivateProfileStringA("TAA", "Sharpness", "1.25", ini.c_str());
	CHECK(!Taa_Init() && !Taa_Active(), "[TAA] Enabled=0 didn't switch it off");
	CHECK(fabsf(Taa_GetSettings().sharpness - 1.25f) < 1e-4f, "disabled: sharpness %.2f, not the ini's 1.25", Taa_GetSettings().sharpness);
	WritePrivateProfileStringA("TAA", "Enabled", "1", ini.c_str());
	WritePrivateProfileStringA("TAA", "Sharpness", "0.50", ini.c_str());
	Taa_Init();
	Menu_Init();
	TaaSettings t0 = Taa_GetSettings();

	Press(VK_RIGHT); // hidden: ignored
	CHECK(Taa_GetSettings().on == t0.on, "a key acted while the menu was hidden");

	Press(VK_F1); // the main menu
	Press(VK_RIGHT); // not a change: it opens the menu, and the key is still ignored once it's open
	CHECK(g_menu.Visible() && Taa_GetSettings().on == t0.on, "Right in the main menu didn't just open the TAA menu");
	Press('0'); // back
	CHECK(!g_menu.Visible() && core::MenuOwner() == core::MENU_MAIN, "0 didn't go back to the main menu");
	Press(VK_RETURN); // open
	CHECK(g_menu.Visible(), "Enter didn't open the TAA menu");
	Press('9'); // Texture mip bias
	CHECK(g_menu.Selected() == ITEM_MIP_BIAS, "key 9 selected item %d", g_menu.Selected());
	Press(VK_DOWN); // Jitter size
	Press(VK_DOWN); // Clip box
	Press(VK_DOWN); // Depth tolerance
	Press(VK_DOWN); // Average other effects' noise ([TAA] AssistEffects)
	CHECK(g_menu.Selected() == ITEM_ASSIST, "Down 4 times from Texture mip bias selected item %d", g_menu.Selected());
	Press(VK_LEFT);
	CHECK(!Taa_GetSettings().assist, "AssistEffects not switched off");
	Press(VK_RIGHT);
	CHECK(Taa_GetSettings().assist, "AssistEffects not switched back on");
	Press(VK_DOWN); // Water response
	CHECK(g_menu.Selected() == ITEM_WATER, "Down from AssistEffects selected item %d", g_menu.Selected());
	Press(VK_LEFT);
	CHECK(fabsf(Taa_GetSettings().waterResponse - (t0.waterResponse - 0.05f)) < 1e-4f, "water response not changed (%.3f)",
		Taa_GetSettings().waterResponse);
	Press(VK_RIGHT);
	Press(VK_DOWN); // Debug view
	Press(VK_DOWN); // wraps to TAA
	Press(VK_DOWN); // Sharpness
	CHECK(g_menu.Selected() == ITEM_SHARPNESS, "number key / arrows selected item %d", g_menu.Selected());
	Press(VK_RIGHT);
	Press(VK_RIGHT);
	float sharp = Taa_GetSettings().sharpness;
	printf("sharpness %.2f -> %.2f\n", t0.sharpness, sharp);
	CHECK(fabsf(sharp - (t0.sharpness + 0.10f)) < 1e-4f, "sharpness not changed live (%.3f)", sharp);
	Press(VK_DOWN); // Sharpen overshoot
	CHECK(g_menu.Selected() == ITEM_OVERSHOOT, "Down from Sharpness selected item %d", g_menu.Selected());
	Press(VK_LEFT);
	CHECK(fabsf(Taa_GetSettings().sharpenOvershoot - (t0.sharpenOvershoot - 0.05f)) < 1e-4f, "overshoot not changed (%.3f)",
		Taa_GetSettings().sharpenOvershoot);
	Press(VK_DOWN); // Feedback
	Press(VK_DOWN); // Feedback in motion
	Press(VK_DOWN); // Sharpness in motion
	CHECK(g_menu.Selected() == ITEM_MOTION_SHARPNESS, "Down from Sharpen overshoot 3 times selected item %d", g_menu.Selected());
	Press(VK_RIGHT);
	CHECK(fabsf(Taa_GetSettings().motionSharpness - (t0.motionSharpness + 0.05f)) < 1e-4f, "motion sharpness not changed (%.3f)",
		Taa_GetSettings().motionSharpness);
	Press(VK_LEFT);
	Press(VK_DOWN); // Fast motion (px/frame)
	Press(VK_LEFT);
	CHECK(fabsf(Taa_GetSettings().motionPixels - (t0.motionPixels - 1.0f)) < 1e-4f, "motion pixels not changed (%.3f)", Taa_GetSettings().motionPixels);
	Press(VK_RIGHT);
	Press(VK_DOWN); // Sharp history at edges ([TAA] SharpEdgeHistory)
	CHECK(g_menu.Selected() == ITEM_SHARP_EDGES && !t0.sharpEdgeHistory, "item %d, starting value %d", g_menu.Selected(), (int)t0.sharpEdgeHistory);
	Press(VK_RIGHT);
	CHECK(Taa_GetSettings().sharpEdgeHistory, "SharpEdgeHistory not switched on");
	Press(VK_UP);
	for (int i = 0; i < 5; i++)
		Press(VK_UP); // back to Sharpness
	Press(VK_UP); // TAA on/off
	Press(VK_LEFT);
	CHECK(Taa_GetSettings().on != t0.on, "on/off not switched");
	Press(VK_UP); // wraps to Debug view
	Press(VK_RIGHT);
	CHECK(Taa_GetSettings().debugView == 1, "debug view not changed");
	Press(VK_LEFT);

	CHECK(ReadFile(ini.c_str()).find("\nSharpness=0.50") != std::string::npos, "saved before the delay");
	Sleep(1100);
	Menu_OnPresent(nullptr); // the delayed save happens on a poll
	std::string text = ReadFile(ini.c_str());
	CHECK(text.find("\nSharpness=0.60") != std::string::npos, "Sharpness not saved");
	// The merged ini has StartEnabled / DebugView in several sections: read [TAA]'s.
	CHECK(GetPrivateProfileIntA("TAA", "StartEnabled", -1, ini.c_str()) == 0, "on/off not saved as [TAA] StartEnabled");
	CHECK(GetPrivateProfileIntA("TAA", "DebugView", -1, ini.c_str()) == 0, "DebugView not saved");
	CHECK(GetPrivateProfileIntA("TAA", "AssistEffects", -1, ini.c_str()) == 1, "AssistEffects not saved");
	CHECK(GetPrivateProfileIntA("TAA", "SharpEdgeHistory", -1, ini.c_str()) == 1, "SharpEdgeHistory not saved");
	CHECK(text.find("\nSharpenOvershoot=0.20") != std::string::npos, "SharpenOvershoot not saved");
	CHECK(text.find("\nMotionSharpness=0.30") != std::string::npos && text.find("\nMotionPixels=16") != std::string::npos,
		"MotionSharpness / MotionPixels not saved as plain numbers");
	CHECK(text.find("; Sharpening of the result") != std::string::npos, "comments lost");

	Press(VK_F1); // close
	CHECK(!g_menu.Visible() && core::MenuOwner() == core::MENU_NONE, "F1 didn't close everything");
	Press(VK_RIGHT);
	CHECK(fabsf(Taa_GetSettings().sharpness - sharp) < 1e-4f && Taa_GetSettings().debugView == 0, "a key acted after closing");

	// A change right before exit is written by the flush.
	Press(VK_F1);
	Press(VK_RETURN);
	Press(VK_DOWN); // from Debug view (last selected) wraps to TAA
	Press(VK_DOWN); // Sharpness
	Press(VK_LEFT);
	Menu_Flush();
	CHECK(ReadFile(ini.c_str()).find("\nSharpness=0.55") != std::string::npos, "flush didn't save");
	printf(g_failures ? "FAILED (%d)\n" : "all passed\n", g_failures);
	DeleteFileA(ini.c_str());
	return g_failures ? 1 : 0;
}
