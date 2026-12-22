// See riding.h.
//
// UPlay exe, static analysis plus an in-game call trace (2026-12-22):
//   0x1E23360  AssassinTask vtable: the state machine that drives the player character.
//   +0x14      GetClassHash: 0x11D7300, "mov eax, 0xC41BC202; ret" (CRC-32 of "AssassinTask").
//   +0x48      0x1204D80, its update. The current state is the byte at this+0x1959; the id of the
//              riding state is at this+0x1978 (both 0 until the task sets its states up).
//   Entering the riding state (0x11E5860) broadcasts MountHorseEvent, leaving it (0x11E5950)
//   DismountHorseEvent. Other riders' mount events go to their own entities, not the broadcast.
//   0x1DBD7C4 / 0x1DBD7D0  the "invoke" slots of a global listener's two delegates for those
//              broadcasts. In game each ran exactly once, as Ezio mounted and dismounted.
//   0x2210AC0  the engine; +0x4C is the current World. The update returns at once for a task whose own
//              world ([[this+8]+8]+0x6C) isn't that one.
// There can be several of these tasks (idle ones, ones of another world), and all of them run the
// update. So the task found riding is remembered, and only that one ends it: by leaving the state, by
// its world no longer being the current one, or by being deleted (a load while riding). The events
// set the flag as well, which covers a rider whose update isn't seen.
#include "riding.h"
#include "common.h"
#include <windows.h>
#include <stdio.h>
#include <string.h>

static volatile LONG g_riding = 0;
static void* volatile g_rider = nullptr; // the task last found riding
static volatile LONG g_updates = 0, g_mounts = 0, g_dismounts = 0; // for the log
static uintptr_t g_updateOrig = 0, g_deleteOrig = 0, g_mountOrig = 0, g_dismountOrig = 0;

// The tasks seen, for the log.
struct SeenTask
{
	void* volatile task;
	volatile LONG state, current;
};
static SeenTask g_seen[8] = {};

static void NoteTask(const BYTE* task)
{
	const DWORD engine = *(const DWORD*)0x2210AC0;
	const DWORD world = engine ? *(const DWORD*)(uintptr_t)(engine + 0x4C) : 0;
	const BYTE* owner = *(const BYTE* const*)(*(const BYTE* const*)(task + 8) + 8); // the update reads it too
	const bool current = world && *(const DWORD*)(owner + 0x6C) == world;
	const BYTE state = task[0x1959];

	if (current && state && state == task[0x1978])
	{
		g_rider = (void*)task;
		g_riding = 1;
	}
	else if (g_rider == task)
	{
		g_rider = nullptr;
		g_riding = 0;
	}

	InterlockedIncrement(&g_updates);
	for (SeenTask& t : g_seen)
	{
		if (!t.task)
			InterlockedCompareExchangePointer((PVOID volatile*)&t.task, (void*)task, nullptr);
		if (t.task == task)
		{
			t.state = state;
			t.current = current;
			break;
		}
	}
}

static DWORD __fastcall AssassinTaskUpdate_Hook(void* task, void* edx)
{
	NoteTask((const BYTE*)task);
	return ((DWORD(__fastcall*)(void*, void*))g_updateOrig)(task, edx);
}

static void* __fastcall AssassinTaskDelete_Hook(void* task, void* edx, DWORD flags)
{
	if (g_rider == task)
	{
		g_rider = nullptr;
		g_riding = 0;
	}
	for (SeenTask& t : g_seen)
		if (t.task == task)
			t.task = nullptr;
	return ((void*(__fastcall*)(void*, void*, DWORD))g_deleteOrig)(task, edx, flags);
}

ASM(MountEvent_Hook)
{
	__asm
	{
		mov dword ptr [g_riding], 1
		lock inc dword ptr [g_mounts]
		jmp dword ptr [g_mountOrig]
	}
}

ASM(DismountEvent_Hook)
{
	__asm
	{
		mov dword ptr [g_riding], 0
		lock inc dword ptr [g_dismounts]
		jmp dword ptr [g_dismountOrig]
	}
}

namespace core
{

namespace
{

const DWORD kTaskVtable = 0x1E23360;
const DWORD kClassHashSlot = kTaskVtable + 0x14, kClassHashFn = 0x11D7300;
const BYTE kClassHashCode[] = { 0xB8, 0x02, 0xC2, 0x1B, 0xC4, 0xC3 }; // mov eax, 0xC41BC202; ret
// The change to the riding state, which has both state offsets in it:
// mov al, [esi+0x1978]; mov ecx, esi; mov [esi+0x1959], al
const DWORD kEnterRiding = 0x11E714E;
const BYTE kEnterRidingCode[] = { 0x8A, 0x86, 0x78, 0x19, 0x00, 0x00, 0x8B, 0xCE, 0x88, 0x86, 0x59, 0x19, 0x00, 0x00 };
const BYTE kUpdateCode[] = { 0x56, 0x8B, 0xF1, 0x8B, 0x46, 0x08, 0x8B, 0x48, 0x08 };
const BYTE kDeleteCode[] = { 0x55, 0x8B, 0xEC, 0x56, 0x8B, 0xF1, 0xE8 };
// The current world: mov eax, [0x2210AC0]; test eax, eax; je; mov eax, [eax+0x4C]; ret
const DWORD kGetWorld = 0x42C4B0;
const BYTE kGetWorldCode[] = { 0xA1, 0xC0, 0x0A, 0x21, 0x02, 0x85, 0xC0, 0x74, 0x04, 0x8B, 0x40, 0x4C, 0xC3 };
// Both delegates' invoke: tail-calls the bound handler.
const BYTE kInvokeCode[] = { 0x55, 0x8B, 0xEC, 0x8B, 0xC1, 0x8B, 0x48, 0x04, 0x8B, 0x50, 0x08, 0x5D, 0xFF, 0xE2 };

struct SlotHook
{
	DWORD slot, fn;
	const BYTE* code;
	size_t codeSize;
	uintptr_t* orig;
	const void* hook;
};
const SlotHook kHooks[] = {
	{ kTaskVtable + 0x48, 0x1204D80, kUpdateCode, sizeof(kUpdateCode), &g_updateOrig, (const void*)&AssassinTaskUpdate_Hook },
	{ kTaskVtable, 0x11EE640, kDeleteCode, sizeof(kDeleteCode), &g_deleteOrig, (const void*)&AssassinTaskDelete_Hook },
	{ 0x1DBD7C4, 0x9CA8E0, kInvokeCode, sizeof(kInvokeCode), &g_mountOrig, (const void*)&MountEvent_Hook },
	{ 0x1DBD7D0, 0x9CA960, kInvokeCode, sizeof(kInvokeCode), &g_dismountOrig, (const void*)&DismountEvent_Hook },
};

bool ReadBytes(DWORD at, void* out, size_t n)
{
	SIZE_T got = 0;
	return ReadProcessMemory(GetCurrentProcess(), (const void*)(uintptr_t)at, out, n, &got) && got == n;
}

bool SlotIs(DWORD slot, DWORD fn)
{
	DWORD v = 0;
	return ReadBytes(slot, &v, sizeof(v)) && v == fn;
}

bool CodeIs(DWORD at, const BYTE* code, size_t n)
{
	BYTE buf[16] = {};
	return n <= sizeof(buf) && ReadBytes(at, buf, n) && memcmp(buf, code, n) == 0;
}

int g_installed = -1; // -1: not tried yet
bool g_onHorse = false;
LONG g_loggedMounts = 0, g_loggedDismounts = 0;

bool KnownBuild()
{
	if (!SlotIs(kClassHashSlot, kClassHashFn) || !CodeIs(kClassHashFn, kClassHashCode, sizeof(kClassHashCode)) ||
		!CodeIs(kEnterRiding, kEnterRidingCode, sizeof(kEnterRidingCode)) ||
		!CodeIs(kGetWorld, kGetWorldCode, sizeof(kGetWorldCode)))
		return false;
	for (const SlotHook& h : kHooks)
		if (!SlotIs(h.slot, h.fn) || !CodeIs(h.fn, h.code, h.codeSize))
			return false;
	return true;
}

} // namespace

bool Riding_Init()
{
	if (g_installed >= 0)
		return g_installed != 0;
	g_installed = 0;
	if (!KnownBuild())
	{
		LogWarn("Horseback detection: this game build's player code isn't the one known; riding settings stay on the on-foot values.");
		return false;
	}
	int in = 0;
	for (const SlotHook& h : kHooks)
	{
		*h.orig = h.fn;
		const DWORD to = (DWORD)(uintptr_t)h.hook;
		if (WriteMemory(h.slot, &to, sizeof(to)))
			in++;
		else
			LogWarn("Horseback detection: couldn't hook slot %08lX.", h.slot);
	}
	g_installed = in > 0;
	if (in)
		LogInfo("Horseback detection: player state hooked (%d of %d hooks).", in, (int)(sizeof(kHooks) / sizeof(kHooks[0])));
	return in > 0;
}

bool Riding_Available() { return g_installed == 1; }

bool Riding_OnHorse()
{
	if (g_installed != 1)
		return false;
	const bool on = g_riding != 0;
	const LONG mounts = g_mounts, dismounts = g_dismounts;
	if (on != g_onHorse || mounts != g_loggedMounts || dismounts != g_loggedDismounts)
	{
		g_onHorse = on;
		g_loggedMounts = mounts;
		g_loggedDismounts = dismounts;
		char tasks[256] = "";
		int n = 0;
		for (const SeenTask& t : g_seen)
			if (void* task = t.task)
				n += snprintf(tasks + n, sizeof(tasks) - n, " %p:%ld%s%s", task, t.state, t.current ? "" : " (other world)", task == g_rider ? " (rider)" : "");
		LogInfo("Horseback detection: %s (player updates %ld, mounts %ld, dismounts %ld; tasks and states:%s).",
			on ? "on horseback" : "on foot", g_updates, mounts, dismounts, n ? tasks : " none");
	}
	return on;
}

} // namespace core
