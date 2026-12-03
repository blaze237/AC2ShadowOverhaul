// End-to-end test for how the plugin attaches to Direct3D, built as AssassinsCreedIIGame.exe over the
// mock d3d9.dll (which, like the real one, gives every IDirect3D9 the same vtable). Modes:
//   normal - the game goes through its Direct3DCreate9 import, as usual: the device is hooked, F12
//            works, and no warning comes up.
//   bypass - something else hooked the import over ours and calls d3d9.dll directly: the fallback
//            hook in the IDirect3D9 vtable still catches the device, so Present (F12) runs.
//   late   - the plugin is loaded after the game made its window and device (a loader that loads
//            plugins too late): it says so in the log and in a message box.
// Prints yes / NO per check and exits 1 if any check failed.
#include <windows.h>
#include <d3d9.h>
#include <stdio.h>
#include <string.h>
#include <string>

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

// Presents for `ms`, tapping F12 (the all-effects key) once along the way.
static void Run(IDirect3DDevice9* dev, DWORD ms)
{
	DWORD start = GetTickCount();
	for (int frame = 0; GetTickCount() - start < ms; frame++)
	{
		g_keys[VK_F12] = frame == 3;
		dev->Present(NULL, NULL, NULL, NULL);
		Sleep(10);
	}
	g_keys[VK_F12] = false;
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
	}
	printf("mode %s: asi %p, device %p\n", mode.c_str(), (void*)asi, (void*)dev);
	if (!asi || !dev)
		return 2;
	Run(dev, 2500); // past HookWatchSeconds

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
		Check("device hooked (Present seen)", hooked);
		Check("F12 switches the effects", f12);
		Check("no warning", !warned && g_boxes == 0 && log.find("Loaded after the game") == std::string::npos);
		Check("modules since startup listed at device creation", log.find("Modules loaded since, at device creation:") != std::string::npos);
		const bool bypassNote = log.find("didn't go through our import hook") != std::string::npos;
		if (mode == "bypass")
			Check("bypass noted in the log", bypassNote);
		else
			Check("import hook used (no bypass note)", !bypassNote && log.find("Direct3DCreate9(32) hooked") != std::string::npos);
	}
	printf("%s\n", g_failed ? "FAILED" : "all passed");
	return g_failed ? 1 : 0;
}
