// See inputblock.h.
#define DIRECTINPUT_VERSION 0x0800
#include "core/inputblock.h"
#include "core/menu.h"
#include "common.h"
#include <dinput.h>
#include <string.h>

namespace core
{

static const GUID kGUID_SysKeyboard = { 0x6F1D2B61, 0xD5A0, 0x11CF, { 0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00 } };
// Arrows, Enter (opens a menu), the number keys, top row and numpad (select items, 0 = Back), Del (simple /
// advanced), + and - (turn the page; =+ and -_ on a UK or US keyboard, and the numpad's), with the virtual keys the menus
// know them by. Where + and - are depends on the keyboard's layout: DikOf looks them up. With Num Lock off the numpad's 2 4 6 8 are the arrows and its . is Del.
struct MenuDik { BYTE dik, vk, vkNumLockOff; };
static const MenuDik kMenuDik[] = {
	{ DIK_UP, VK_UP }, { DIK_DOWN, VK_DOWN }, { DIK_LEFT, VK_LEFT }, { DIK_RIGHT, VK_RIGHT }, { DIK_RETURN, VK_RETURN }, { DIK_NUMPADENTER, VK_RETURN },
	{ DIK_1, '1' }, { DIK_2, '2' }, { DIK_3, '3' }, { DIK_4, '4' }, { DIK_5, '5' }, { DIK_6, '6' }, { DIK_7, '7' }, { DIK_8, '8' }, { DIK_9, '9' },
	{ DIK_0, '0' }, { DIK_NUMPAD1, VK_NUMPAD1 }, { DIK_NUMPAD2, VK_NUMPAD2, VK_DOWN }, { DIK_NUMPAD3, VK_NUMPAD3 },
	{ DIK_NUMPAD4, VK_NUMPAD4, VK_LEFT }, { DIK_NUMPAD5, VK_NUMPAD5 }, { DIK_NUMPAD6, VK_NUMPAD6, VK_RIGHT }, { DIK_NUMPAD7, VK_NUMPAD7 },
	{ DIK_NUMPAD8, VK_NUMPAD8, VK_UP }, { DIK_NUMPAD9, VK_NUMPAD9 }, { DIK_NUMPAD0, VK_NUMPAD0 },
	{ DIK_DELETE, VK_DELETE }, { DIK_DECIMAL, VK_DELETE }, { DIK_EQUALS, VK_OEM_PLUS }, { DIK_ADD, VK_ADD }, { DIK_MINUS, VK_OEM_MINUS },
	{ DIK_SUBTRACT, VK_SUBTRACT } };

// The key's DirectInput code. The menus read + and - by virtual key, which the layout puts on different
// keys (German has + on DIK_RBRACKET); DirectInput's codes are the scan codes. 0: the layout has no such key.
static BYTE DikOf(const MenuDik& k)
{
	if (k.vk != VK_OEM_PLUS && k.vk != VK_OEM_MINUS)
		return k.dik;
	const UINT scan = MapVirtualKeyA(k.vk, MAPVK_VK_TO_VSC);
	return scan < 0x80 ? (BYTE)scan : 0;
}

// `hidden` is MenuHiddenKeys() from before the keys were read: read afterwards, a key let go in
// between would be hidden no more, but still down in what was read.
static bool IsHidden(const MenuDik& k, unsigned hidden) { return (hidden & (MenuKeyBit(k.vk) | MenuKeyBit(k.vkNumLockOff))) != 0; }

static bool IsHiddenDik(DWORD ofs, unsigned hidden)
{
	for (const MenuDik& k : kMenuDik)
		if (ofs != 0 && ofs == DikOf(k))
			return IsHidden(k, hidden);
	return false;
}

// ---- DirectInput -------------------------------------------------------------------------------------

typedef HRESULT(__stdcall* PFN_GetDeviceState)(IDirectInputDevice8A*, DWORD, LPVOID);
typedef HRESULT(__stdcall* PFN_GetDeviceData)(IDirectInputDevice8A*, DWORD, LPDIDEVICEOBJECTDATA, LPDWORD, DWORD);
typedef HRESULT(__stdcall* PFN_CreateDevice)(IDirectInput8A*, REFGUID, LPDIRECTINPUTDEVICE8A*, LPUNKNOWN);
typedef HRESULT(WINAPI* PFN_DirectInput8Create)(HINSTANCE, DWORD, REFIID, LPVOID*, LPUNKNOWN);

static PFN_DirectInput8Create o_DirectInput8Create;
static void* volatile g_keyboard; // the game's keyboard device (the vtable is shared with its mouse)

// One hook function per vtable: the A and W interfaces, or a wrapper's, each have their own originals,
// and a hook that knows its number finds the right one whatever happened to the object's vtable since.
enum { kMaxVtbls = 4 };
template <typename F> struct SlotHook
{
	void** slot; // null: free
	F orig;
};
static SlotHook<PFN_GetDeviceState> g_getDeviceState[kMaxVtbls];
static SlotHook<PFN_GetDeviceData> g_getDeviceData[kMaxVtbls];
static SlotHook<PFN_CreateDevice> g_createDevice[kMaxVtbls];

// Returns whether calls through the slot reach one of our hooks. A slot is hooked once only: if
// something else is in it now, another tool has hooked it after us and calls our hook as its original.
// Hooking on top of that would make our original the tool's hook, and the two would call each other
// until the stack ran out.
template <typename F> static bool HookSlot(const char* name, void** slot, F const (&hooks)[kMaxVtbls], SlotHook<F> (&recs)[kMaxVtbls])
{
	for (F h : hooks)
		if (*slot == (void*)h)
			return true; // also a copy someone made of a vtable we hooked
	for (const SlotHook<F>& r : recs)
		if (r.slot == slot)
			return true;
	for (int i = 0; i < kMaxVtbls; i++)
	{
		SlotHook<F>& r = recs[i];
		if (r.slot)
			continue;
		r.orig = (F)*slot; // before the slot is written: a call can come in at once
		r.slot = slot;
		void* p = (void*)hooks[i];
		if (WriteMemory((uintptr_t)slot, &p, sizeof(p)))
			return true;
		r = {}; // the slot still holds the original; free for the next try
		LogWarn("Menus: could not hook %s (error %lu).", name, GetLastError());
		return false;
	}
	LogWarn("Menus: %s not hooked: more than %d kinds of DirectInput object.", name, (int)kMaxVtbls);
	return false;
}

template <int N> static HRESULT __stdcall h_GetDeviceState(IDirectInputDevice8A* d, DWORD size, LPVOID data)
{
	const unsigned hidden = MenuHiddenKeys();
	HRESULT hr = g_getDeviceState[N].orig(d, size, data);
	if (SUCCEEDED(hr) && data && d == g_keyboard && size >= 256 && hidden)
		for (const MenuDik& k : kMenuDik)
			if (IsHidden(k, hidden))
				((BYTE*)data)[DikOf(k)] = 0; // (0 is no key)
	return hr;
}

template <int N>
static HRESULT __stdcall h_GetDeviceData(IDirectInputDevice8A* d, DWORD size, LPDIDEVICEOBJECTDATA data, LPDWORD inOut, DWORD flags)
{
	const unsigned hidden = MenuHiddenKeys();
	HRESULT hr = g_getDeviceData[N].orig(d, size, data, inOut, flags);
	if (FAILED(hr) || !data || !inOut || d != g_keyboard || size < sizeof(DWORD) || !hidden)
		return hr;
	// Drop the menu keys' presses, keeping the rest in order. Releases still go through (dwData bit 7
	// clear), so a key held when the menu opened doesn't stay down for the game afterwards.
	DWORD kept = 0;
	for (DWORD i = 0; i < *inOut; i++)
	{
		BYTE* e = (BYTE*)data + (size_t)i * size;
		bool press = size < 2 * sizeof(DWORD) || (((DWORD*)e)[1] & 0x80); // dwOfs, then dwData
		if (press && IsHiddenDik(*(DWORD*)e, hidden))
			continue;
		if (kept != i)
			memmove((BYTE*)data + (size_t)kept * size, e, size);
		kept++;
	}
	*inOut = kept;
	return hr;
}

static const PFN_GetDeviceState kGetDeviceStateHooks[kMaxVtbls] = { h_GetDeviceState<0>, h_GetDeviceState<1>, h_GetDeviceState<2>,
	h_GetDeviceState<3> };
static const PFN_GetDeviceData kGetDeviceDataHooks[kMaxVtbls] = { h_GetDeviceData<0>, h_GetDeviceData<1>, h_GetDeviceData<2>, h_GetDeviceData<3> };

template <int N> static HRESULT __stdcall h_CreateDevice(IDirectInput8A* di, REFGUID guid, LPDIRECTINPUTDEVICE8A* out, LPUNKNOWN outer)
{
	HRESULT hr = g_createDevice[N].orig(di, guid, out, outer);
	if (SUCCEEDED(hr) && out && *out && IsEqualGUID(guid, kGUID_SysKeyboard))
	{
		g_keyboard = *out;
		void** vt = *(void***)*out;
		const bool state = HookSlot("GetDeviceState", &vt[9], kGetDeviceStateHooks, g_getDeviceState); // IDirectInputDevice8's slots
		const bool data = HookSlot("GetDeviceData", &vt[10], kGetDeviceDataHooks, g_getDeviceData);
		if (state && data)
			LogInfo("Menus: the game's DirectInput keyboard found; the menus' keys go to the menus only while one is open.");
		else
			LogWarn("Menus: the game's DirectInput keyboard is not fully hooked; it may see the menus' keys while one is open.");
	}
	return hr;
}

static const PFN_CreateDevice kCreateDeviceHooks[kMaxVtbls] = { h_CreateDevice<0>, h_CreateDevice<1>, h_CreateDevice<2>, h_CreateDevice<3> };

static HRESULT WINAPI h_DirectInput8Create(HINSTANCE inst, DWORD version, REFIID iid, LPVOID* out, LPUNKNOWN outer)
{
	HRESULT hr = o_DirectInput8Create(inst, version, iid, out, outer);
	if (SUCCEEDED(hr) && out && *out)
		HookSlot("CreateDevice", &(*(void***)*out)[3], kCreateDeviceHooks, g_createDevice); // IDirectInput8's slot (A and W alike)
	return hr;
}

// ---- GetAsyncKeyState ----------------------------------------------------------------------------

typedef SHORT(WINAPI* PFN_GetAsyncKeyState)(int);
static PFN_GetAsyncKeyState o_GetAsyncKeyState;

static SHORT WINAPI h_GetAsyncKeyState(int vk)
{
	const unsigned hidden = MenuHiddenKeys() & MenuKeyBit(vk);
	// Asked for even if hidden: it also clears Windows' "pressed since the last call" bit, which would
	// otherwise tell the game about the press later.
	const SHORT state = o_GetAsyncKeyState(vk);
	return hidden ? 0 : state;
}

void InputBlock_Init()
{
	o_DirectInput8Create = (PFN_DirectInput8Create)PatchImport(NULL, "dinput8.dll", "DirectInput8Create", (void*)h_DirectInput8Create);
	o_GetAsyncKeyState = (PFN_GetAsyncKeyState)PatchImport(NULL, "user32.dll", "GetAsyncKeyState", (void*)h_GetAsyncKeyState);
	if (!o_DirectInput8Create)
		LogWarn("Menus: the game's DirectInput8Create import wasn't found; the menus' keys reach the game while a menu is open.");
	if (!o_GetAsyncKeyState)
		o_GetAsyncKeyState = GetAsyncKeyState;
}

} // namespace core
