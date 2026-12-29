// AC2ShadowOverhaul - shared helpers (logging, ini, memory patching, signature scanning)
#pragma once

#include <windows.h>
#include <stdint.h>
#include <stddef.h>

#define ASM(name) void __declspec(naked) name(void)

// ---- Logging ---------------------------------------------------------------------------------
void LogInit(const char* path, bool enabled);
bool LogEnabled();
void LogInfo(const char* fmt, ...);
void LogWarn(const char* fmt, ...);

// ---- INI -------------------------------------------------------------------------------------
// The ini lives next to the .asi with the same base name (AC2ShadowOverhaul.ini).
void IniInit(HMODULE self);
void IniSetPath(const char* path); // tests only
const char* IniPath();
const char* ModuleDir();           // directory of the .asi, with trailing backslash
float IniFloat(const char* section, const char* key, float def);
int IniInt(const char* section, const char* key, int def); // accepts decimal or 0x hex
bool IniWrite(const char* section, const char* key, const char* value); // keeps comments and other keys

// ---- Patching --------------------------------------------------------------------------------
enum { PATCH_CALL = 0xE8, PATCH_JUMP = 0xE9 };
bool WriteMemory(uintptr_t address, const void* data, size_t size);

// Code patches that go in whole or not at all. The first write that fails puts back the original
// bytes of every site written so far; later writes are then refused, so only Ok() at the end needs
// checking. Keeps no hold on the code once it goes out of scope.
class PatchGroup
{
public:
	explicit PatchGroup(const char* name) : m_name(name) {} // the name is for the log
	bool Write(uintptr_t address, const void* data, size_t size);
	// A call / jump (PATCH_CALL / PATCH_JUMP) over `size` bytes of code, NOPs after its five. All in
	// one write, so the site never holds the jump with the tail of the old instruction behind it.
	bool Hook(uintptr_t address, const void* target, int type, size_t size = 5);
	bool Ok() const { return m_ok; }

private:
	void Undo();
	struct Site
	{
		uintptr_t address;
		size_t size;
		unsigned char original[16];
	};
	const char* m_name;
	Site m_sites[8];
	int m_count = 0;
	bool m_ok = true;
};

// Scans the executable sections of `module` (NULL = game exe) for a byte pattern such as
// "8B 45 ?? 85 C0". Returns the first match; *outCount receives the number of matches.
uintptr_t FindPattern(const char* pattern, int* outCount = nullptr, HMODULE module = NULL);
// FindPattern that requires exactly one match; logs and returns 0 otherwise.
uintptr_t FindUniquePattern(const char* name, const char* pattern, HMODULE module = NULL);

// Replaces the import `dll!func` of `module` (NULL = game exe). Returns the previous pointer.
void* PatchImport(HMODULE module, const char* dll, const char* func, void* replacement);

// True when the foreground window belongs to the game (hotkeys are ignored otherwise).
bool GameHasFocus();

// ---- Features --------------------------------------------------------------------------------
void Shadows_Init(HMODULE patternModule, bool forceInstall = false);
// Live tuning: settings 0 = far cascade distance, 1 = inner cascade splits, 2 = caster distance,
// 3 = detail draw distance (the configured values; "All shadow effects" and F5 switch them against vanilla).
bool Shadows_Installed();
bool Shadows_TweaksOn();
void Shadows_SetTweaksOn(bool on);
float Shadows_GetSetting(int which);
void Shadows_SetSetting(int which, float value);
// In-game shadow menu (tuning.cpp; opened from the main menu, [Menu] MainMenuKey; see core/menu.h for the keys).
bool Tuning_Init();
void Tuning_Flush(); // writes unsaved menu changes to the ini
bool Tuning_Enabled();
void Tuning_SetAllOn(bool on); // the "All shadow effects" switch (the all-effects key; not saved)
bool Tuning_AllOn();
struct IDirect3DDevice9;
void Tuning_OnPresent(IDirect3DDevice9* dev);
void FrameDump_Init(bool deviceHooksNeeded);
bool FrameDump_Available(); // [Debug] FrameDump=1 and the hooks are in
bool FrameDump_Busy();      // a dump is requested or being written
void FrameDump_Request();   // dump the next frame(s) (the menu's "Frame dump" item)
void CrashLog_Init();
void CrashLog_Detach(bool processExit);
void LogMemoryState(const char* when);
// The game exe's LARGE_ADDRESS_AWARE flag (the "4GB patch"): without it a 32-bit game gets 2 GB of
// address space instead of 4 GB (on 64-bit Windows), and runs out much sooner with the effects'
// render targets and ReShade on top of its own memory.
bool GameLargeAddressAware();
