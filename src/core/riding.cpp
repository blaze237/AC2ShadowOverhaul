// See riding.h.
//
// UPlay exe, static analysis (2026-12-18):
//   0x1DE9930  HorseCamera vtable (its constructor stores it; the class derives from FreeRoamingCamera).
//   +0x14      GetClassHash: 0xD5E7B0, "mov eax, 0x8F964249; ret" (HorseCamera's class hash).
//   +0x54      0xD5EA80, HorseCamera's override of the camera update (FreeRoamingCamera's is
//              0x8480D0). It takes no stack arguments ("ret"), reads the ridden horse's speed and
//              moves the camera, so a thunk at its entry only has to leave the registers alone.
// The thunk counts calls with a locked increment (the game may update on another thread) and jumps to
// the game's function; at a function's entry the flags it changes aren't live.
#include "riding.h"
#include "common.h"
#include <windows.h>
#include <string.h>
#include <stdio.h>

static volatile LONG g_horseUpdates = 0;
static uintptr_t g_horseUpdateOrig = 0;

ASM(HorseCameraUpdate_Hook)
{
	__asm
	{
		lock inc dword ptr [g_horseUpdates]
		jmp dword ptr [g_horseUpdateOrig]
	}
}

namespace core
{

namespace
{

const DWORD kVtable = 0x1DE9930;
const DWORD kClassHashSlot = kVtable + 0x14, kClassHashFn = 0xD5E7B0;
const DWORD kUpdateSlot = kVtable + 0x54, kUpdateFn = 0xD5EA80;
const BYTE kClassHashCode[] = { 0xB8, 0x49, 0x42, 0x96, 0x8F, 0xC3 }; // mov eax, 0x8F964249; ret
// HorseCamera's update entry: push ebx; mov ebx, esp; sub esp, 8; and esp, -16
const BYTE kUpdateCode[] = { 0x53, 0x8B, 0xDC, 0x83, 0xEC, 0x08, 0x83, 0xE4, 0xF0 };
// How long after the last horse camera update Ezio still counts as riding (seconds). The camera
// updates every frame while it's in use; this rides over a hitch or a loading frame.
const double kHoldSeconds = 0.25;

bool ReadBytes(DWORD at, void* out, size_t n)
{
	SIZE_T got = 0;
	return ReadProcessMemory(GetCurrentProcess(), (const void*)(uintptr_t)at, out, n, &got) && got == n;
}

bool ReadU32(DWORD at, DWORD& v) { return ReadBytes(at, &v, sizeof(v)); }

bool CodeIs(DWORD at, const BYTE* code, size_t n)
{
	BYTE buf[16] = {};
	return n <= sizeof(buf) && ReadBytes(at, buf, n) && memcmp(buf, code, n) == 0;
}

// ---- Probe ([Debug] RidingProbe=1) ---------------------------------------------------------------
// The HorseCamera hook never fired while riding (in-game test 2026-12-20). To find what does run
// only while Ezio rides, every vtable slot of these horse / rider classes is pointed at a thunk that
// counts its calls (lock inc [counter]; jmp [original]), and once a second the slots that were
// called are logged. A vtable is patched only if its GetClass slot (+0x10) is the expected
// "mov eax, [desc]; ret", so another build is left alone. (UPlay exe, static analysis.)
struct ProbeClass
{
	const char* name;
	DWORD vtable, getClassFn, descPtr;
	int slots;
};
const ProbeClass kProbe[] = {
	{ "HorseCamera", 0x1DE9930, 0xD5E7C0, 0x211F5A8, 112 },
	{ "HorseHitchController", 0x1DE95C0, 0xD59CA0, 0x211EDF0, 93 },
	{ "HorseMountingClip", 0x1DE9520, 0xD59550, 0x211E9B0, 34 },
	{ "HorseRidingConditionClip", 0x1DE9478, 0xD590F0, 0x211E8E0, 37 },
	{ "OnRidableBeastCameraActivator", 0x1CCE388, 0x77DEE0, 0x20A5AF8, 11 },
	{ "TargetRidableBeastEntityMonitor", 0x1CC1630, 0x69D300, 0x208BCB0, 17 },
	{ "AC2HorseTargetEntity", 0x1E29490, 0x124ED20, 0x21B6D60, 17 },
	{ "BhvHorseData", 0x1E21FB8, 0x11CCA00, 0x21AAD88, 9 },
	{ "HorseHitchActorData", 0x1DE9784, 0xD5BA60, 0x211EF48, 8 },
	// Event classes (no GetClass slot: getClassFn 0, descPtr holds the FNV-1a hash of the vtable).
	{ "HorseEvent", 0x1DCA2A4, 0, 0xE678221A, 10 },
	{ "DismountHorseEvent", 0x1DCA2CC, 0, 0xB97AC041, 10 },
	{ "EjectRiderEvent", 0x1DCA2F4, 0, 0x3095AFEE, 10 },
	{ "MountHorseEvent", 0x1DCA31C, 0, 0xAC9B5C43, 10 },
	{ "UpdateRidingAnimationsEvent", 0x1DCA344, 0, 0x7914FC8A, 10 },
	{ "EnableCruiseControlEvent", 0x1DCA36C, 0, 0xACD3FE67, 10 },
	{ "DisableCruiseControlEvent", 0x1DCA394, 0, 0x8B65DCA8, 10 },
	{ "HorseStateChangeEvent", 0x1DCA3BC, 0, 0x8F1106CC, 10 },
	{ "HorseForgetRiderEvent", 0x1DCA3E4, 0, 0xF00E1270, 10 },
	{ "MountDismountListener", 0x1DBD7A0, 0, 0x88A9E3C5, 14 },
};
const int kProbeClasses = sizeof(kProbe) / sizeof(kProbe[0]);
const int kMaxProbeSlots = 512;
struct ProbeSlot
{
	int cls, slot;
	volatile LONG count;
	DWORD orig;
	LONG logged;
};
ProbeSlot* g_probe = nullptr; // in the thunks' memory, so the thunks reach it by absolute address
int g_probeCount = 0;
LARGE_INTEGER g_probeLastLog = {};
bool g_probeQuiet = true;

void Probe_Install()
{
	const int n = kMaxProbeSlots;
	BYTE* mem = (BYTE*)VirtualAlloc(nullptr, n * (sizeof(ProbeSlot) + 16), MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
	if (!mem)
	{
		LogWarn("Riding probe: no memory for the thunks.");
		return;
	}
	g_probe = (ProbeSlot*)mem;
	BYTE* code = mem + n * sizeof(ProbeSlot);
	int classes = 0;
	for (int c = 0; c < kProbeClasses; c++)
	{
		const ProbeClass& pc = kProbe[c];
		DWORD getClass = 0;
		BYTE expect[6] = { 0xA1, 0, 0, 0, 0, 0xC3 }; // mov eax, [descPtr]; ret
		memcpy(expect + 1, &pc.descPtr, 4);
		DWORD table[64] = {};
		bool known;
		if (pc.getClassFn)
			known = ReadU32(pc.vtable + 0x10, getClass) && getClass == pc.getClassFn && CodeIs(pc.getClassFn, expect, sizeof(expect));
		else
		{
			known = pc.slots <= 64 && ReadBytes(pc.vtable, table, 4 * pc.slots);
			DWORD h = 0x811C9DC5;
			for (int i = 0; known && i < 4 * pc.slots; i++)
				h = (h ^ ((const BYTE*)table)[i]) * 0x01000193;
			known = known && h == pc.descPtr;
		}
		if (!known)
		{
			LogWarn("Riding probe: %s's vtable isn't the one known; not probed.", pc.name);
			continue;
		}
		for (int s = 0; s < pc.slots && g_probeCount < n; s++)
		{
			const DWORD slotAt = pc.vtable + 4 * s;
			DWORD orig = 0;
			if (!ReadU32(slotAt, orig) || !orig)
				continue;
			ProbeSlot& ps = g_probe[g_probeCount];
			ps.cls = c;
			ps.slot = s;
			ps.count = 0;
			ps.orig = orig;
			ps.logged = 0;
			BYTE* t = code + 16 * g_probeCount;
			const DWORD countAt = (DWORD)(uintptr_t)&ps.count, origAt = (DWORD)(uintptr_t)&ps.orig;
			t[0] = 0xF0; t[1] = 0xFF; t[2] = 0x05; memcpy(t + 3, &countAt, 4); // lock inc dword ptr [count]
			t[7] = 0xFF; t[8] = 0x25; memcpy(t + 9, &origAt, 4);                // jmp dword ptr [orig]
			const DWORD thunk = (DWORD)(uintptr_t)t;
			if (WriteMemory(slotAt, &thunk, sizeof(thunk)))
				g_probeCount++;
		}
		classes++;
	}
	FlushInstructionCache(GetCurrentProcess(), code, n * 16);
	LogInfo("Riding probe: counting calls on %d vtable slots of %d horse / rider classes; logged once a second.", g_probeCount, classes);
}

void Probe_Tick(const LARGE_INTEGER& now, const LARGE_INTEGER& freq)
{
	if (!g_probeCount || !freq.QuadPart)
		return;
	if (g_probeLastLog.QuadPart && (double)(now.QuadPart - g_probeLastLog.QuadPart) / (double)freq.QuadPart < 1.0)
		return;
	g_probeLastLog = now;
	bool any = false;
	for (int c = 0; c < kProbeClasses; c++)
	{
		char line[1024];
		int len = snprintf(line, sizeof(line), "Riding probe: %s:", kProbe[c].name);
		bool fired = false;
		for (int i = 0; i < g_probeCount; i++)
		{
			ProbeSlot& ps = g_probe[i];
			if (ps.cls != c)
				continue;
			const LONG cur = ps.count, d = cur - ps.logged;
			ps.logged = cur;
			if (d && len < (int)sizeof(line) - 24)
			{
				len += snprintf(line + len, sizeof(line) - len, " +%03X x%ld", ps.slot * 4, d);
				fired = true;
			}
		}
		if (fired)
		{
			LogInfo("%s", line);
			any = true;
		}
	}
	if (!any && !g_probeQuiet)
		LogInfo("Riding probe: nothing called this second.");
	g_probeQuiet = !any;
}

int g_installed = -1; // -1: not tried yet
LONG g_seenUpdates = 0;
LARGE_INTEGER g_lastUpdateAt = {};
bool g_onHorse = false;

} // namespace

static bool InstallHook()
{
	DWORD hashFn = 0, updateFn = 0;
	if (!ReadU32(kClassHashSlot, hashFn) || hashFn != kClassHashFn || !CodeIs(kClassHashFn, kClassHashCode, sizeof(kClassHashCode)) ||
		!ReadU32(kUpdateSlot, updateFn) || updateFn != kUpdateFn || !CodeIs(kUpdateFn, kUpdateCode, sizeof(kUpdateCode)))
	{
		LogWarn("Horseback detection: this game build's horse camera isn't the one known; riding settings stay on the on-foot values.");
		return false;
	}
	g_horseUpdateOrig = updateFn;
	const DWORD hook = (DWORD)(uintptr_t)&HorseCameraUpdate_Hook;
	if (!WriteMemory(kUpdateSlot, &hook, sizeof(hook)))
	{
		LogWarn("Horseback detection: couldn't hook the horse camera; riding settings stay on the on-foot values.");
		return false;
	}
	g_installed = 1;
	LogInfo("Horseback detection: horse camera hooked (vtable %08lX slot +0x54).", kVtable);
	return true;
}

bool Riding_Init()
{
	if (g_installed >= 0)
		return g_installed != 0;
	g_installed = 0;
	const bool ok = InstallHook();
	// After the hook: the probe chains through whatever a slot holds by then.
	if (IniInt("Debug", "RidingProbe", 0) != 0)
		Probe_Install();
	return ok;
}

bool Riding_Available() { return g_installed == 1; }

bool Riding_OnHorse()
{
	LARGE_INTEGER now, freq;
	QueryPerformanceCounter(&now);
	QueryPerformanceFrequency(&freq);
	Probe_Tick(now, freq);
	if (g_installed != 1)
		return false;
	const LONG n = g_horseUpdates;
	if (n != g_seenUpdates)
	{
		g_seenUpdates = n;
		g_lastUpdateAt = now;
	}
	const bool on = g_lastUpdateAt.QuadPart && freq.QuadPart &&
		(double)(now.QuadPart - g_lastUpdateAt.QuadPart) / (double)freq.QuadPart < kHoldSeconds;
	if (on != g_onHorse)
	{
		g_onHorse = on;
		LogInfo("Horseback detection: %s (horse camera updates so far: %ld).", on ? "on horseback" : "on foot", n);
	}
	return on;
}

} // namespace core
