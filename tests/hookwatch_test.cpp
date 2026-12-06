// End-to-end test for how the plugin attaches to Direct3D, built as AssassinsCreedIIGame.exe over the
// mock d3d9.dll (which, like the real one, gives every IDirect3D9 the same vtable). Modes:
//   normal - the game goes through its Direct3DCreate9 import, as usual: the device is hooked, F5
//            works, and no warning comes up.
//   bypass - something else hooked the import over ours and calls d3d9.dll directly: the fallback
//            hook in the IDirect3D9 vtable still catches the device, so Present (F5) runs.
//   late   - the plugin is loaded after the game made its window and device (a loader that loads
//            plugins too late): it says so in the log and in a message box.
// And an overlay that takes the device hooks away after the plugin set them (as the Steam overlay
// did on one player's setup); the watchdog must put them back without breaking the overlay:
//   restore - the overlay writes d3d9.dll's original methods back into the shared vtable;
//   swap    - it swaps the device's vtable for a copy of the original with its own Present hook,
//             which calls the original it saved: ours goes in front, and both run every frame;
//   loop    - as swap, but its Present calls through the vtable: the call comes back to us, and
//             must reach d3d9 exactly once per frame (no recursion, no second pass of ours);
//   war     - it puts its Present back in the vtable every frame: the plugin gives up after a few
//             repairs and the game keeps running.
// Prints yes / NO per check and exits 1 if any check failed.
#include <windows.h>
#include <d3d9.h>
#include <stdio.h>
#include <string.h>
#include <string>
#include "mockd3d/mock_api.h"

static int g_failed = 0;
static void Check(const char* what, bool ok)
{
	printf("%s: %s\n", what, ok ? "yes" : "NO");
	if (!ok)
		g_failed++;
}

static bool PatchAsiImport(HMODULE mod, const char* func, void* repl)
{
	unsigned char* base = (unsigned char*)mod;
	auto nt = (IMAGE_NT_HEADERS*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
	auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
	for (auto imp = (IMAGE_IMPORT_DESCRIPTOR*)(base + dir.VirtualAddress); imp->Name; imp++)
	{
		auto names = (IMAGE_THUNK_DATA*)(base + imp->OriginalFirstThunk);
		auto iat = (IMAGE_THUNK_DATA*)(base + imp->FirstThunk);
		for (; names->u1.AddressOfData; names++, iat++)
		{
			if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal))
				continue;
			if (strcmp((const char*)((IMAGE_IMPORT_BY_NAME*)(base + names->u1.AddressOfData))->Name, func) == 0)
			{
				DWORD old;
				VirtualProtect(&iat->u1.Function, 4, PAGE_READWRITE, &old);
				iat->u1.Function = (uintptr_t)repl;
				return true;
			}
		}
	}
	return false;
}

// Keys, focus and D3DX are faked as in framedump_test.cpp; the message box is recorded, not shown.
static volatile bool g_keys[256];
static SHORT WINAPI FakeGetAsyncKeyState(int vk) { return vk > 0 && vk < 256 && g_keys[vk] ? (SHORT)0x8000 : 0; }
static HWND g_wnd;
static HWND WINAPI FakeGetForegroundWindow() { return g_wnd; }
static FARPROC WINAPI FakeGetProcAddress(HMODULE m, LPCSTR name)
{
	if ((uintptr_t)name > 0xFFFF && strcmp(name, "D3DXCreateFontA") == 0)
		return nullptr;
	return GetProcAddress(m, name);
}
static volatile LONG g_boxes = 0;
static int WINAPI FakeMessageBoxA(HWND, LPCSTR text, LPCSTR, UINT)
{
	printf("message box: %.80s...\n", text);
	InterlockedIncrement(&g_boxes);
	return IDOK;
}

static HMODULE LoadAsi()
{
	HMODULE asi = LoadLibraryA("scripts\\AC2ShadowOverhaul.asi");
	if (!asi)
		return nullptr;
	PatchAsiImport(asi, "GetAsyncKeyState", (void*)FakeGetAsyncKeyState);
	PatchAsiImport(asi, "GetProcAddress", (void*)FakeGetProcAddress);
	PatchAsiImport(asi, "GetForegroundWindow", (void*)FakeGetForegroundWindow);
	PatchAsiImport(asi, "MessageBoxA", (void*)FakeMessageBoxA);
	return asi;
}

static std::string ReadLog()
{
	std::string text;
	FILE* f = fopen("scripts\\AC2ShadowOverhaul.log", "rb");
	if (!f)
		return text;
	char buf[4096];
	size_t n;
	while ((n = fread(buf, 1, sizeof(buf), f)) > 0)
		text.append(buf, n);
	fclose(f);
	return text;
}
static bool LogHas(const char* s) { return ReadLog().find(s) != std::string::npos; }

static bool WaitForLog(const char* s, DWORD ms)
{
	for (DWORD t = GetTickCount(); GetTickCount() - t < ms; Sleep(20))
		if (LogHas(s))
			return true;
	return false;
}

static IDirect3DDevice9* MakeDevice(IDirect3D9* d3d)
{
	D3DPRESENT_PARAMETERS pp = {};
	pp.Windowed = TRUE;
	pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
	pp.BackBufferFormat = D3DFMT_X8R8G8B8;
	pp.BackBufferWidth = 320;
	pp.BackBufferHeight = 240;
	pp.EnableAutoDepthStencil = TRUE;
	pp.AutoDepthStencilFormat = D3DFMT_D24S8;
	IDirect3DDevice9* dev = nullptr;
	d3d->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, g_wnd, D3DCREATE_SOFTWARE_VERTEXPROCESSING, &pp, &dev);
	return dev;
}

// ---- The overlay ----
enum { kSlots = 119, kPresent = 17 };
typedef HRESULT(__stdcall* PFN_Present)(IDirect3DDevice9*, const RECT*, const RECT*, HWND, const RGNDATA*);
static void* g_pristine[kSlots]; // the mock device's vtable before the plugin hooked it
static void** g_copy;            // the overlay's copy (swap, loop)
static volatile LONG g_overlayPresents = 0;
static volatile LONG g_inOverlay = 0;

static void CapturePristine()
{
	IDirect3D9* d3d = Direct3DCreate9(D3D_SDK_VERSION);
	D3DPRESENT_PARAMETERS pp = {};
	pp.Windowed = TRUE;
	IDirect3DDevice9* dev = nullptr;
	d3d->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, NULL, 0, &pp, &dev);
	memcpy(g_pristine, *(void***)dev, sizeof(g_pristine));
}

static void WriteSlots(void** vt, int first, void* const* values, int n)
{
	DWORD old;
	VirtualProtect(&vt[first], n * sizeof(void*), PAGE_READWRITE, &old);
	memcpy(&vt[first], values, n * sizeof(void*));
	VirtualProtect(&vt[first], n * sizeof(void*), old, &old);
}

// Calls the original it saved.
static HRESULT __stdcall OverlayPresent(IDirect3DDevice9* dev, const RECT* a, const RECT* b, HWND w, const RGNDATA* r)
{
	InterlockedIncrement(&g_overlayPresents);
	return ((PFN_Present)g_pristine[kPresent])(dev, a, b, w, r);
}

// Calls through the vtable, guarding only against itself.
static HRESULT __stdcall OverlayPresentThroughVtable(IDirect3DDevice9* dev, const RECT* a, const RECT* b, HWND w, const RGNDATA* r)
{
	if (g_inOverlay)
		return ((PFN_Present)g_pristine[kPresent])(dev, a, b, w, r);
	InterlockedIncrement(&g_overlayPresents);
	g_inOverlay = 1;
	HRESULT hr = ((PFN_Present)(*(void***)dev)[kPresent])(dev, a, b, w, r);
	g_inOverlay = 0;
	return hr;
}

static void ApplyOverlay(const std::string& mode, IDirect3DDevice9* dev)
{
	void** vt = *(void***)dev;
	if (mode == "restore")
		WriteSlots(vt, 0, g_pristine, kSlots);
	else if (mode == "swap" || mode == "loop")
	{
		g_copy = new void*[kSlots];
		memcpy(g_copy, g_pristine, sizeof(g_pristine));
		g_copy[kPresent] = mode == "swap" ? (void*)OverlayPresent : (void*)OverlayPresentThroughVtable;
		*(void***)dev = g_copy;
	}
	else if (mode == "war")
	{
		void* p = (void*)OverlayPresent;
		WriteSlots(vt, kPresent, &p, 1);
	}
}

// Presents for `ms`, tapping F5 (the all-effects key) once along the way. The "war" overlay puts its
// Present back before every frame. Returns the frames presented.
static int Run(IDirect3DDevice9* dev, DWORD ms, const std::string& mode = "")
{
	DWORD start = GetTickCount();
	int frame = 0;
	for (; GetTickCount() - start < ms; frame++)
	{
		if (mode == "war" && (*(void***)dev)[kPresent] != (void*)OverlayPresent)
			ApplyOverlay(mode, dev);
		g_keys[VK_F5] = frame == 20; // after the overlay modes' repair
		dev->Present(NULL, NULL, NULL, NULL);
		Sleep(10);
	}
	g_keys[VK_F5] = false;
	return frame;
}

int main(int argc, char** argv)
{
	const std::string mode = argc > 1 ? argv[1] : "normal";
	CreateDirectoryA("scripts", NULL);
	DeleteFileA("scripts\\AC2ShadowOverhaul.log");
	DeleteFileA("scripts\\AC2ShadowOverhaul.ini");
	char ini[MAX_PATH];
	GetFullPathNameA("scripts\\AC2ShadowOverhaul.ini", MAX_PATH, ini, nullptr);
	WritePrivateProfileStringA("Debug", "EnableLogging", "1", ini);
	WritePrivateProfileStringA("Debug", "HookWatchSeconds", "1", ini);

	HMODULE asi = nullptr;
	IDirect3D9* d3d = nullptr;
	IDirect3DDevice9* dev = nullptr;
	if (mode == "late")
	{
		g_wnd = CreateWindowA("STATIC", "late", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 0, 0, 320, 240, NULL, NULL, NULL, NULL);
		d3d = Direct3DCreate9(D3D_SDK_VERSION);
		dev = MakeDevice(d3d);
		asi = LoadAsi();
	}
	else
	{
		const bool overlay = mode == "restore" || mode == "swap" || mode == "loop" || mode == "war";
		if (overlay)
			CapturePristine();
		asi = LoadAsi();
		if (mode == "bypass")
		{
			// As a loader that hooked the import over ours would: straight into d3d9.dll, after the
			// plugin's startup (the game makes its window and device well after that).
			Check("fallback hook installed", WaitForLog("Direct3D fallback hook: CreateDevice hooked", 3000));
			auto create = (IDirect3D9 * (WINAPI*)(UINT)) GetProcAddress(GetModuleHandleA("d3d9.dll"), "Direct3DCreate9");
			d3d = create(D3D_SDK_VERSION);
		}
		g_wnd = CreateWindowA("STATIC", "game", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 0, 0, 320, 240, NULL, NULL, NULL, NULL);
		if (!d3d)
			d3d = Direct3DCreate9(D3D_SDK_VERSION); // through the exe's import, which the plugin patched
		dev = MakeDevice(d3d);
		if (overlay && dev)
			ApplyOverlay(mode, dev); // after the plugin hooked the device
	}
	printf("mode %s: asi %p, device %p\n", mode.c_str(), (void*)asi, (void*)dev);
	if (!asi || !dev)
		return 2;
	auto mockLog = MockExport<PFN_MockGetLog>("MockGetLog");
	const int presentsBefore = mockLog ? mockLog()->presents : 0;
	const LONG overlayBefore = g_overlayPresents;
	const int frames = Run(dev, 2500, mode); // past HookWatchSeconds
	const int mockPresents = mockLog ? mockLog()->presents - presentsBefore : -1;
	const int overlayPresents = (int)(g_overlayPresents - overlayBefore);
	printf("%d frames, %d reached the mock, %d through the overlay\n", frames, mockPresents, overlayPresents);

	const std::string log = ReadLog();
	const bool hooked = log.find("First Present seen") != std::string::npos;
	const bool f12 = log.find("All-effects key: every effect off") != std::string::npos;
	const bool warned = log.find("No Direct3D device seen") != std::string::npos;
	Check("startup module list", log.find("Modules at startup:") != std::string::npos &&
									 log.find("AssassinsCreedIIGame.exe") != std::string::npos);
	if (mode == "late")
	{
		Check("late load noticed at startup", log.find("Loaded after the game opened its window") != std::string::npos);
		Check("no device warning logged", warned);
		Check("message box shown once", g_boxes == 1);
		Check("device not hooked (it was made before the plugin loaded)", !hooked);
	}
	else
	{
		if (mode != "war") // there the overlay takes Present back before nearly every frame
		{
			Check("device hooked (Present seen)", hooked);
			Check("F5 switches the effects", f12);
		}
		Check("no warning", !warned && g_boxes == 0 && log.find("Loaded after the game") == std::string::npos);
		Check("modules since startup listed at device creation", log.find("Modules loaded since, at device creation:") != std::string::npos);
		const bool bypassNote = log.find("didn't go through our import hook") != std::string::npos;
		if (mode == "bypass")
			Check("bypass noted in the log", bypassNote);
		else
			Check("import hook used (no bypass note)", !bypassNote && log.find("Direct3DCreate9(32) hooked") != std::string::npos);
		const bool lost = log.find("Device hooks lost") != std::string::npos;
		const bool repaired = log.find("Device hooks repaired") != std::string::npos;
		const bool inFront = log.find("placed in front of another hook (") != std::string::npos &&
							 log.find(" 0 placed in front") == std::string::npos;
		const bool loopNote = log.find("came back through the vtable") != std::string::npos;
		const bool gaveUp = log.find("giving up") != std::string::npos;
		Check("every frame reached d3d9 exactly once", mockPresents == frames);
		if (mode == "normal" || mode == "bypass")
			Check("no hooks lost", !lost && !repaired);
		else
		{
			Check("hooks lost noted", lost);
			Check("hooks repaired", repaired);
		}
		if (mode == "restore")
			Check("put back, nothing chained", !inFront && log.find("vtable swapped") == std::string::npos);
		if (mode == "swap" || mode == "loop")
		{
			Check("vtable swap noted", log.find("the device's vtable swapped for a copy") != std::string::npos);
			Check("ours placed in front of the overlay's Present", inFront && log.find("Present -> ") != std::string::npos);
			Check("the overlay's Present still runs", overlayPresents > frames / 2);
		}
		if (mode == "swap")
			Check("no loop", !loopNote);
		if (mode == "loop")
			Check("the loop caught and logged", loopNote);
		if (mode == "war")
		{
			Check("gave up after the repairs", gaveUp);
			Check("the overlay's Present still runs", overlayPresents > frames / 2);
		}
		else
			Check("did not give up", !gaveUp);
	}
	printf("%s\n", g_failed ? "FAILED" : "all passed");
	return g_failed ? 1 : 0;
}
