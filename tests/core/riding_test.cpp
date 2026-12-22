// Horseback detection (core/riding.cpp) on the game's own code: maps the real AssassinsCreedIIGame.exe
// (UPlay) at its own address without running it, installs the hooks, and drives the game's player
// update, its change to the riding state and the two event delegates through the patched vtables.
#include "../../src/common.cpp"
#include "../../src/core/riding.cpp"
#include <initializer_list>
#include <stdio.h>
#include <string.h>

static int g_fails = 0;
static void Check(bool ok, const char* what)
{
	printf("%s  %s\n", ok ? "ok  " : "FAIL", what);
	if (!ok)
		g_fails++;
}

// The transition asks a component for the horse: an object whose virtuals all return a null horse.
static void* __fastcall NullHorse(void*, void*) { return nullptr; }
static void* g_horseVt[32];
static void** g_horseObj = g_horseVt;
static void* __fastcall GetHorseObj(void*, void*, int) { return &g_horseObj; }

static void* g_listener = nullptr;
static void* g_event = nullptr;
static void __fastcall Handler(void* self, void*, void* ev) { g_listener = self; g_event = ev; }

// Stands in for the rest of the game's update when a task is in the current world: that needs a whole game.
static int g_origCalls = 0;
static DWORD __fastcall UpdateStub(void*, void*) { g_origCalls++; return 0; }
static void* __fastcall DeleteStub(void* self, void*, DWORD flags) { return flags == 1 ? self : nullptr; }

static const DWORD kBase = 0x400000, kSize = 0x2400000; // room for the game's image

// Something (a stack, a heap) may land at the game's address as a process starts, so the test starts
// itself again suspended and takes the range first.
static int RunChild(const char* exe)
{
	char self[MAX_PATH], cmd[2 * MAX_PATH + 32];
	GetModuleFileNameA(nullptr, self, sizeof(self));
	snprintf(cmd, sizeof(cmd), "\"%s\" \"%s\" child", self, exe);
	for (int i = 0; i < 20; i++)
	{
		STARTUPINFOA si = { sizeof(si) };
		PROCESS_INFORMATION pi = {};
		if (!CreateProcessA(self, cmd, nullptr, nullptr, TRUE, CREATE_SUSPENDED, nullptr, nullptr, &si, &pi))
			break;
		const bool got = VirtualAllocEx(pi.hProcess, (void*)kBase, kSize, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE) != nullptr;
		if (got)
			ResumeThread(pi.hThread);
		else
			TerminateProcess(pi.hProcess, 1);
		WaitForSingleObject(pi.hProcess, INFINITE);
		DWORD code = 1;
		GetExitCodeProcess(pi.hProcess, &code);
		CloseHandle(pi.hThread);
		CloseHandle(pi.hProcess);
		if (got)
			return (int)code;
	}
	printf("FAIL  couldn't reserve the game's address range (error %lu)\n", GetLastError());
	return 1;
}

static bool MapGame(const char* exe)
{
	FILE* f = fopen(exe, "rb");
	if (!f)
		return false;
	unsigned char head[0x1000];
	bool ok = fread(head, 1, sizeof(head), f) == sizeof(head);
	auto nt = (IMAGE_NT_HEADERS*)(head + ((IMAGE_DOS_HEADER*)head)->e_lfanew);
	ok = ok && nt->OptionalHeader.ImageBase == kBase && nt->OptionalHeader.SizeOfImage <= kSize;
	IMAGE_SECTION_HEADER* s = IMAGE_FIRST_SECTION(nt);
	for (int i = 0; ok && i < nt->FileHeader.NumberOfSections; i++)
	{
		const DWORD n = s[i].SizeOfRawData < s[i].Misc.VirtualSize ? s[i].SizeOfRawData : s[i].Misc.VirtualSize;
		ok = fseek(f, s[i].PointerToRawData, SEEK_SET) == 0 && fread((void*)(uintptr_t)(kBase + s[i].VirtualAddress), 1, n, f) == n;
	}
	fclose(f);
	return ok;
}

int main(int argc, char** argv)
{
	setvbuf(stdout, nullptr, _IONBF, 0);
	const char* exe = argc > 1 ? argv[1] : "../AssassinsCreedIIGame.exe";
	if (argc < 3)
		return RunChild(exe);
	Check(!core::Riding_OnHorse() && !core::Riding_Available(), "before init: on foot, not available");

	if (!MapGame(exe))
	{
		printf("FAIL  couldn't map %s\n", exe);
		return 1;
	}
	Check(core::Riding_Init() && core::Riding_Available(), "the hooks go in on the real exe");
	Check(core::Riding_Init(), "a second init changes nothing");

	static unsigned char task[0x19B0], param[0x20], world[0x80], comp[0x10];
	static void* compVt[32];
	void** vt = (void**)0x1E23360;
	for (void*& p : g_horseVt)
		p = (void*)&NullHorse;
	for (void*& p : compVt)
		p = (void*)&GetHorseObj;
	*(void**)comp = compVt;
	*(void**)task = vt;
	*(void**)(task + 8) = param;
	*(void**)(task + 0x10) = comp;
	*(void**)(param + 8) = world;
	*(int*)(world + 0x6C) = 1; // not the current world (null here), so the game's update returns at once

	auto update = [&] { ((void(__fastcall*)(void*, void*))vt[0x48 / 4])(task, nullptr); };
	update();
	Check(!core::Riding_OnHorse(), "states not set up yet (all 0): on foot");
	// From here on the task is in the current world.
	static unsigned char engine[0x80];
	*(int*)(engine + 0x4C) = 1;
	*(void**)0x2210AC0 = engine;
	const uintptr_t realUpdate = g_updateOrig;
	g_updateOrig = (uintptr_t)&UpdateStub;
	update();
	Check(!core::Riding_OnHorse() && g_origCalls == 1, "in the current world, states not set up: on foot; the game's update still runs");
	// The ids 0x11E0D90 gives the states.
	task[0x195A] = 2;
	task[0x1978] = 12;
	task[0x1959] = 2;
	update();
	Check(!core::Riding_OnHorse(), "another state: on foot");
	((void(__fastcall*)(void*, void*, void*))0x11E7060)(task, nullptr, nullptr); // the game's change to riding
	Check(task[0x1959] == 12, "the game's transition sets the riding state");
	update();
	Check(core::Riding_OnHorse(), "riding state: on horseback");
	for (int i = 0; i < 100; i++)
		update();
	Check(core::Riding_OnHorse(), "stays on horseback");
	task[0x1959] = 2;
	update();
	Check(!core::Riding_OnHorse(), "back to another state: on foot");

	struct { void* vt; void* self; void* fn; } mount = { (void*)0x1DBD7C0, &mount, (void*)&Handler }, dismount = { (void*)0x1DBD7CC, &dismount, (void*)&Handler };
	int ev = 0;
	((void(__fastcall*)(void*, void*, void*))(*(void***)&mount)[1])(&mount, nullptr, &ev);
	Check(core::Riding_OnHorse(), "mount event: on horseback");
	Check(g_listener == &mount && g_event == &ev, "the game's mount handler still gets its call");
	((void(__fastcall*)(void*, void*, void*))(*(void***)&dismount)[1])(&dismount, nullptr, &ev);
	Check(!core::Riding_OnHorse(), "dismount event: on foot");
	Check(g_listener == &dismount && g_event == &ev, "the game's dismount handler still gets its call");

	// Several tasks at once: the others are idle, or in another world.
	auto fire = [&](auto& d) { ((void(__fastcall*)(void*, void*, void*))(*(void***)&d)[1])(&d, nullptr, &ev); };
	static unsigned char idle[0x19B0], away[0x19B0], awayParam[0x20], awayWorld[0x80];
	memcpy(idle, task, sizeof(task));
	memcpy(away, task, sizeof(task));
	*(void**)(away + 8) = awayParam;
	*(void**)(awayParam + 8) = awayWorld;
	*(int*)(awayWorld + 0x6C) = 2;
	auto updateOf = [&](unsigned char* t) { ((void(__fastcall*)(void*, void*))vt[0x48 / 4])(t, nullptr); };
	task[0x1959] = 12;
	fire(mount);
	bool stayed = true;
	for (int i = 0; i < 100; i++)
		for (unsigned char* t : { idle, task, away, idle })
		{
			updateOf(t);
			stayed = stayed && core::Riding_OnHorse();
		}
	Check(stayed, "idle tasks' updates don't end the ride");
	fire(dismount);
	task[0x1959] = 2;
	updateOf(task);
	Check(!core::Riding_OnHorse(), "dismounted with other tasks about: on foot");
	fire(mount);
	updateOf(idle);
	updateOf(away);
	Check(core::Riding_OnHorse(), "the mount event alone holds against other tasks' updates");
	fire(dismount);
	away[0x1959] = 12;
	updateOf(away);
	Check(!core::Riding_OnHorse(), "a rider in another world doesn't count");

	task[0x1959] = 12;
	updateOf(task);
	Check(core::Riding_OnHorse(), "riding again");
	*(int*)(world + 0x6C) = 3;
	updateOf(task);
	Check(!core::Riding_OnHorse(), "the rider's world is no longer the current one: on foot");
	*(int*)(world + 0x6C) = 1;
	updateOf(task);
	g_deleteOrig = (uintptr_t)&DeleteStub;
	auto del = [&](unsigned char* t) { return ((void*(__fastcall*)(void*, void*, DWORD))vt[0])(t, nullptr, 1); };
	Check(del(idle) == idle && core::Riding_OnHorse(), "an idle task deleted: still riding");
	Check(del(task) == task && !core::Riding_OnHorse(), "the rider deleted (a load while riding): on foot");
	g_updateOrig = realUpdate;
	*(int*)(world + 0x6C) = 9;
	updateOf(task);
	Check(!core::Riding_OnHorse(), "the game's own update still runs through the hook");

	printf(g_fails ? "%d FAILED\n" : "all passed\n", g_fails);
	return g_fails != 0;
}
