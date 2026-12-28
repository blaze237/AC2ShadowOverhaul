// Tests src/core/inputblock.cpp with fake DirectInput objects (vtables made here) and a fake keyboard:
//  - the menus' keys are hidden from the game (GetDeviceState, GetDeviceData, GetAsyncKeyState) while a
//    menu is open, other keys, releases and the mouse aren't;
//  - keys still down when the menus close stay hidden until released, also when that happens without
//    focus, and are seen again on their next press;
//  - a vtable slot is hooked once: another tool's hook on top of ours isn't hooked again (the two would
//    call each other for ever);
//  - a second vtable keeps its own originals, a failed write leaves everything as it was, and vtables
//    past the limit are left alone.
#include <windows.h>
static bool g_failWrites = false;
static BOOL WINAPI TestWriteProcessMemory(HANDLE process, LPVOID to, LPCVOID from, SIZE_T size, SIZE_T* written)
{
	if (!g_failWrites)
		return WriteProcessMemory(process, to, from, size, written);
	SetLastError(ERROR_NOACCESS);
	return FALSE;
}
#define WriteProcessMemory TestWriteProcessMemory
#include "../../src/common.cpp"
#undef WriteProcessMemory
#include "../../src/core/inputblock.cpp"
#include <string>
#include <vector>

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

// ---- The keyboard --------------------------------------------------------------------------------

static bool g_vk[256];      // down, for GetAsyncKeyState (the menus' and the game's)
static bool g_vkSince[256]; // pressed since the game's last call
static bool g_focus = true;
static BYTE g_dik[256];
static std::vector<DIDEVICEOBJECTDATA> g_events;

static SHORT WINAPI MenuKeyState(int vk) { return g_vk[vk & 255] ? (SHORT)0x8000 : 0; }
static SHORT WINAPI GameKeyState(int vk)
{
	SHORT s = (SHORT)((g_vk[vk & 255] ? 0x8000 : 0) | (g_vkSince[vk & 255] ? 1 : 0));
	g_vkSince[vk & 255] = false;
	return s;
}
static bool Focus() { return g_focus; }

static void Key(int vk, BYTE dik, bool down)
{
	g_vk[vk] = down;
	g_vkSince[vk] = g_vkSince[vk] || down;
	g_dik[dik] = down ? 0x80 : 0;
	DIDEVICEOBJECTDATA e = {};
	e.dwOfs = dik;
	e.dwData = down ? 0x80 : 0;
	g_events.push_back(e);
}
static void Poll() { core::Menu_MainOnPresent(nullptr); } // one Present

static const core::MenuDef kDef = { core::MENU_SSGI, "Test", "Menu", "Test settings", nullptr, 0, false, false };
static struct TestMenu : core::Menu // the main menu's one entry
{
	TestMenu() : Menu(kDef) {}
	void Format(int, char* buf, size_t) override { buf[0] = 0; }
	void IniValue(int, char* buf, size_t) override { buf[0] = 0; }
	bool Change(int, int) override { return false; }
} g_menu;

// ---- Fake DirectInput ----------------------------------------------------------------------------

struct Fake // an IDirectInput8 or a device of it
{
	void** vtbl;
};

static HRESULT ReadState(DWORD size, LPVOID data)
{
	memcpy(data, g_dik, size < 256 ? size : 256);
	return S_OK;
}
static HRESULT ReadData(DWORD size, LPDIDEVICEOBJECTDATA data, LPDWORD inOut)
{
	DWORD n = 0;
	for (; n < *inOut && n < g_events.size(); n++)
		memcpy((BYTE*)data + n * size, &g_events[n], size);
	g_events.clear();
	*inOut = n;
	return S_OK;
}

// Implementation N of the device's two methods: counts its calls.
static int g_stateCalls[8], g_dataCalls[8], g_createCalls[2];
template <int N> static HRESULT __stdcall RealState(IDirectInputDevice8A*, DWORD size, LPVOID data)
{
	g_stateCalls[N]++;
	return ReadState(size, data);
}
template <int N> static HRESULT __stdcall RealData(IDirectInputDevice8A*, DWORD size, LPDIDEVICEOBJECTDATA data, LPDWORD inOut, DWORD)
{
	g_dataCalls[N]++;
	return ReadData(size, data, inOut);
}
static Fake* g_nextDevice;
template <int N> static HRESULT __stdcall RealCreate(IDirectInput8A*, REFGUID, LPDIRECTINPUTDEVICE8A* out, LPUNKNOWN)
{
	g_createCalls[N]++;
	*out = (IDirectInputDevice8A*)g_nextDevice;
	return S_OK;
}
static Fake* g_nextInput;
static HRESULT WINAPI RealDirectInput8Create(HINSTANCE, DWORD, REFIID, LPVOID* out, LPUNKNOWN)
{
	*out = g_nextInput;
	return S_OK;
}

template <int N> static void** DeviceVtbl()
{
	static void* vt[32];
	vt[9] = (void*)RealState<N>;
	vt[10] = (void*)RealData<N>;
	return vt;
}
template <int N> static void** InputVtbl()
{
	static void* vt[11];
	vt[3] = (void*)RealCreate<N>;
	return vt;
}

// The game's side.
static const GUID kMouse = { 0x6F1D2B60, 0xD5A0, 0x11CF, { 0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00 } };
static void CreateInput(Fake* input)
{
	g_nextInput = input;
	void* out = nullptr;
	core::h_DirectInput8Create(NULL, 0x0800, kMouse, &out, nullptr);
}
static void CreateDevice(Fake* input, Fake* device, const GUID& guid)
{
	g_nextDevice = device;
	IDirectInputDevice8A* out = nullptr;
	((core::PFN_CreateDevice)input->vtbl[3])((IDirectInput8A*)input, guid, &out, nullptr);
	CHECK(out == (IDirectInputDevice8A*)device, "CreateDevice didn't return the device");
}
static HRESULT GetState(Fake* d, BYTE (&keys)[256])
{
	memset(keys, 0xEE, sizeof(keys));
	return ((core::PFN_GetDeviceState)d->vtbl[9])((IDirectInputDevice8A*)d, 256, keys);
}
static bool SeesState(Fake* d, BYTE dik)
{
	BYTE keys[256];
	CHECK(GetState(d, keys) == S_OK, "GetDeviceState failed");
	return (keys[dik] & 0x80) != 0;
}
// The events as text: "+c8" a press, "-c8" a release.
static std::string Events(Fake* d)
{
	DIDEVICEOBJECTDATA e[16];
	DWORD n = 16;
	HRESULT hr = ((core::PFN_GetDeviceData)d->vtbl[10])((IDirectInputDevice8A*)d, sizeof(e[0]), e, &n, 0);
	CHECK(hr == S_OK, "GetDeviceData failed");
	std::string s;
	char buf[16];
	for (DWORD i = 0; SUCCEEDED(hr) && i < n; i++)
	{
		snprintf(buf, sizeof(buf), "%c%02lx", e[i].dwData & 0x80 ? '+' : '-', e[i].dwOfs);
		s += buf;
	}
	return s;
}

// ---- Another tool's hooks, put on top of ours ------------------------------------------------------

static core::PFN_GetDeviceState t_state;
static core::PFN_GetDeviceData t_data;
static core::PFN_CreateDevice t_create;
static int g_depth = 0, g_deepest = 0;
struct Depth
{
	Depth() { g_deepest = ++g_depth > g_deepest ? g_depth : g_deepest; }
	~Depth() { g_depth--; }
	bool TooDeep() const { return g_depth > 20; } // ours calls the tool's, which calls ours...
};
static HRESULT __stdcall ToolState(IDirectInputDevice8A* d, DWORD size, LPVOID data)
{
	Depth depth;
	return depth.TooDeep() ? E_FAIL : t_state(d, size, data);
}
static HRESULT __stdcall ToolData(IDirectInputDevice8A* d, DWORD size, LPDIDEVICEOBJECTDATA data, LPDWORD inOut, DWORD flags)
{
	Depth depth;
	return depth.TooDeep() ? E_FAIL : t_data(d, size, data, inOut, flags);
}
static HRESULT __stdcall ToolCreate(IDirectInput8A* di, REFGUID guid, LPDIRECTINPUTDEVICE8A* out, LPUNKNOWN outer)
{
	Depth depth;
	return depth.TooDeep() ? E_FAIL : t_create(di, guid, out, outer);
}

int main()
{
	const std::string ini = std::string(".\\inputblock_test.ini");
	char full[MAX_PATH];
	GetFullPathNameA(ini.c_str(), MAX_PATH, full, nullptr);
	WritePrivateProfileStringA("Menu", "MainMenuKey", "0x70", full);
	IniSetPath(full);
	LogInit("inputblock_test.log", true);
	core::Menu_SetInputForTests(MenuKeyState, Focus);
	g_menu.Init();
	core::o_DirectInput8Create = RealDirectInput8Create;
	core::o_GetAsyncKeyState = GameKeyState;
	auto async = [](int vk) { return core::h_GetAsyncKeyState(vk); };
	auto tap = [](int vk) { g_vk[vk] = true; Poll(); g_vk[vk] = false; Poll(); };

	Fake input = { InputVtbl<0>() }, keyboard = { DeviceVtbl<0>() }, mouse = { DeviceVtbl<0>() };
	CreateInput(&input);
	CreateDevice(&input, &keyboard, core::kGUID_SysKeyboard);
	CreateDevice(&input, &mouse, kMouse);
	CHECK(keyboard.vtbl[9] != (void*)RealState<0> && keyboard.vtbl[10] != (void*)RealData<0>, "the keyboard isn't hooked");

	// Closed: the game sees every key. Open: not the menus' (Enter included), still the others.
	const struct { int vk; BYTE dik; const char* name; } keys[] = { { VK_UP, DIK_UP, "Up" }, { VK_RETURN, DIK_RETURN, "Enter" },
		{ VK_RETURN, DIK_NUMPADENTER, "numpad Enter" }, { '0', DIK_0, "0" }, { '7', DIK_7, "7" }, { VK_NUMPAD0, DIK_NUMPAD0, "numpad 0" },
		{ VK_OEM_PLUS, DIK_EQUALS, "+" }, { VK_ADD, DIK_ADD, "numpad +" },
		{ VK_OEM_MINUS, DIK_MINUS, "-" }, { VK_SUBTRACT, DIK_SUBTRACT, "numpad -" }, { VK_DELETE, DIK_DELETE, "Del" },
		{ VK_DELETE, DIK_DECIMAL, "numpad Del" } };
	for (int open = 0; open < 2; open++)
	{
		for (const auto& k : keys)
		{
			char press[8], release[8];
			snprintf(press, sizeof(press), "+%02x", k.dik);
			snprintf(release, sizeof(release), "-%02x", k.dik);
			Key(k.vk, k.dik, true); // not polled: the menu doesn't act on it
			CHECK(SeesState(&keyboard, k.dik) == !open, "%s, menu %s: wrong in GetDeviceState", k.name, open ? "open" : "closed");
			CHECK(SeesState(&mouse, k.dik), "%s: the other device's data was changed", k.name);
			std::string e = Events(&keyboard);
			CHECK(e == (open ? "" : press), "%s, menu %s: events \"%s\"", k.name, open ? "open" : "closed", e.c_str());
			CHECK((async(k.vk) != 0) == !open, "%s, menu %s: wrong in GetAsyncKeyState", k.name, open ? "open" : "closed");
			Key(k.vk, k.dik, false);
			e = Events(&keyboard);
			CHECK(e == release, "%s, menu %s: the release came as \"%s\"", k.name, open ? "open" : "closed", e.c_str());
			async(k.vk);
		}
		Key('W', DIK_W, true);
		CHECK(SeesState(&keyboard, DIK_W) && Events(&keyboard) == "+11" && async('W') != 0, "W hidden");
		Key('W', DIK_W, false);
		Events(&keyboard);
		if (!open)
			tap(VK_F1);
	}

	// 0 closes the menu and is still down: hidden until let go, its release seen, then an ordinary key.
	CHECK(core::MenuOwner() == core::MENU_MAIN, "the menu isn't open");
	auto hiddenEverywhere = [&](int vk, BYTE dik) { return !SeesState(&keyboard, dik) && Events(&keyboard) == "" && async(vk) == 0; };
	auto pressSeen = [&](int vk, BYTE dik) {
		Key(vk, dik, true);
		Poll();
		bool seen = SeesState(&keyboard, dik) && Events(&keyboard).size() == 3 && (async(vk) & 0x8000);
		Key(vk, dik, false);
		Poll();
		return seen && !SeesState(&keyboard, dik) && Events(&keyboard).size() == 3;
	};
	Key('0', DIK_0, true);
	Key('W', DIK_W, true);
	Poll();
	CHECK(core::MenuOwner() == core::MENU_NONE, "0 didn't close the menu");
	CHECK(SeesState(&keyboard, DIK_W) && !SeesState(&keyboard, DIK_0), "after closing with 0: wrong in GetDeviceState");
	std::string e = Events(&keyboard);
	CHECK(e == "+11", "after closing with 0: events \"%s\"", e.c_str());
	for (int i = 0; i < 3; i++)
	{
		Poll();
		CHECK(hiddenEverywhere('0', DIK_0), "0 seen by the game, %d polls after it closed the menu", i + 1);
	}
	Key('W', DIK_W, false);
	Key('0', DIK_0, false);
	e = Events(&keyboard);
	CHECK(e == "-11-0b", "releases after closing: \"%s\"", e.c_str());
	CHECK(async('0') == 0, "GetAsyncKeyState tells of the hidden press after the release (%04x)", (unsigned short)async('0'));
	Poll();
	CHECK(pressSeen('0', DIK_0), "0 isn't seen on its next press");

	// The main menu key closes with other keys down: the numpad's 8 as Up (Num Lock off), and the Enter
	// that opened a feature's menu.
	tap(VK_F1);
	Key(VK_UP, DIK_NUMPAD8, true);
	Key(VK_RETURN, DIK_NUMPADENTER, true);
	Poll();
	CHECK(core::MenuOwner() == core::MENU_SSGI, "Enter didn't open the feature's menu");
	Events(&keyboard);
	tap(VK_F1);
	CHECK(core::MenuOwner() == core::MENU_NONE, "F1 didn't close the menu");
	CHECK(hiddenEverywhere(VK_UP, DIK_NUMPAD8) && hiddenEverywhere(VK_RETURN, DIK_NUMPADENTER), "keys held through F1 are seen");
	Key(VK_UP, DIK_NUMPAD8, false);
	Poll();
	Events(&keyboard);
	CHECK(pressSeen(VK_UP, DIK_NUMPAD8) && !SeesState(&keyboard, DIK_NUMPADENTER), "each key should end on its own release");

	// Enter is let go while another window has focus: not stuck.
	g_focus = false;
	Key(VK_RETURN, DIK_NUMPADENTER, false);
	Poll();
	Events(&keyboard);
	Key(VK_RETURN, DIK_NUMPADENTER, true); // and pressed again before the focus is back
	Poll();
	g_focus = true;
	Poll();
	CHECK(SeesState(&keyboard, DIK_NUMPADENTER) && async(VK_RETURN) != 0, "a key released without focus stayed hidden");
	Key(VK_RETURN, DIK_NUMPADENTER, false);
	Poll();
	Events(&keyboard);

	// Another tool hooks the slots after us; the game then makes its objects again.
	t_state = (core::PFN_GetDeviceState)keyboard.vtbl[9];
	t_data = (core::PFN_GetDeviceData)keyboard.vtbl[10];
	t_create = (core::PFN_CreateDevice)input.vtbl[3];
	keyboard.vtbl[9] = (void*)ToolState;
	keyboard.vtbl[10] = (void*)ToolData;
	input.vtbl[3] = (void*)ToolCreate;
	CreateInput(&input);
	CreateDevice(&input, &keyboard, core::kGUID_SysKeyboard);
	int calls = g_stateCalls[0];
	BYTE state[256];
	CHECK(GetState(&keyboard, state) == S_OK && g_stateCalls[0] == calls + 1, "GetDeviceState through the tool's hook");
	Events(&keyboard);
	CHECK(g_deepest == 1, "our hook and the tool's call each other (%d deep)", g_deepest);
	CHECK(keyboard.vtbl[9] == (void*)ToolState && keyboard.vtbl[10] == (void*)ToolData && input.vtbl[3] == (void*)ToolCreate, "hooked on top of the tool");
	tap(VK_F1);
	Key(VK_UP, DIK_UP, true);
	CHECK(hiddenEverywhere(VK_UP, DIK_UP), "keys are seen with the tool's hook in between");
	Key(VK_UP, DIK_UP, false);
	Events(&keyboard);
	tap(VK_F1);

	// A second kind of object (A / W, a wrapper) with vtables of its own: each keeps its originals. The
	// write failing at first changes nothing, for either.
	Fake input1 = { InputVtbl<1>() }, keyboard1 = { DeviceVtbl<1>() };
	CreateInput(&input1);
	g_failWrites = true;
	CreateDevice(&input1, &keyboard1, core::kGUID_SysKeyboard);
	g_failWrites = false;
	CHECK(g_createCalls[1] == 1, "the second CreateDevice didn't reach its original");
	auto callsGoTo = [&](Fake* d, int n) {
		int s = g_stateCalls[n], t = g_dataCalls[n];
		BYTE k[256];
		CHECK(GetState(d, k) == S_OK, "GetDeviceState failed");
		Events(d);
		return g_stateCalls[n] == s + 1 && g_dataCalls[n] == t + 1;
	};
	CHECK(keyboard1.vtbl[9] == (void*)RealState<1> && callsGoTo(&keyboard1, 1), "a failed write left the second keyboard changed");
	CHECK(callsGoTo(&keyboard, 0), "a failed write lost the first keyboard's originals");
	CreateDevice(&input1, &keyboard1, core::kGUID_SysKeyboard);
	CHECK(keyboard1.vtbl[9] != (void*)RealState<1>, "the second keyboard isn't hooked on the next try");
	CHECK(callsGoTo(&keyboard1, 1) && callsGoTo(&keyboard, 0), "two vtables: a call went to the other's original");
	tap(VK_F1);
	Key(VK_UP, DIK_UP, true);
	CHECK(!SeesState(&keyboard1, DIK_UP), "keys are seen by the second keyboard");
	Key(VK_UP, DIK_UP, false);
	Events(&keyboard);
	tap(VK_F1);

	// More kinds than there are records for: the last is left alone, the others work on.
	Fake more[3] = { { DeviceVtbl<2>() }, { DeviceVtbl<3>() }, { DeviceVtbl<4>() } };
	for (Fake& m : more)
		CreateDevice(&input1, &m, core::kGUID_SysKeyboard);
	CHECK(more[1].vtbl[9] != (void*)RealState<3> && more[2].vtbl[9] == (void*)RealState<4>, "the limit of hooked vtables");
	CHECK(callsGoTo(&keyboard, 0) && callsGoTo(&keyboard1, 1) && callsGoTo(&more[0], 2) && callsGoTo(&more[1], 3) && callsGoTo(&more[2], 4),
		"past the limit: a call went to the wrong original");

	printf(g_fail ? "%d FAILURES\n" : "all input blocking checks passed\n", g_fail);
	DeleteFileA(full);
	return g_fail ? 1 : 0;
}
