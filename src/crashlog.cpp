// Crash logger: writes the faulting address, registers, likely call stack and the state of the
// 32-bit address space to AC2ShadowOverhaul.log when the game crashes, so a crash report can be
// traced back to game code (addresses are printed as game VAs, i.e. relative to 0x400000).
#include "common.h"
#include <stdio.h>
#include <string.h>

static uintptr_t g_gameBase = 0, g_gameEnd = 0;

static void DescribeAddress(uintptr_t a, char* out, size_t n)
{
	if (a >= g_gameBase && a < g_gameEnd)
	{
		snprintf(out, n, "game:%08X", (unsigned)(a - g_gameBase + 0x400000));
		return;
	}
	HMODULE m = NULL;
	char path[MAX_PATH];
	if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)a, &m) && m &&
		GetModuleFileNameA(m, path, MAX_PATH))
	{
		const char* name = strrchr(path, '\\');
		snprintf(out, n, "%s+%X", name ? name + 1 : path, (unsigned)(a - (uintptr_t)m));
		return;
	}
	snprintf(out, n, "%08X", (unsigned)a);
}

static bool IsCode(uintptr_t a)
{
	MEMORY_BASIC_INFORMATION mbi;
	if (!VirtualQuery((void*)a, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT)
		return false;
	return (mbi.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) != 0;
}

static unsigned g_lastUsedMB = 0;

bool GameLargeAddressAware()
{
	const uintptr_t base = (uintptr_t)GetModuleHandleA(NULL);
	auto dos = (const IMAGE_DOS_HEADER*)base;
	if (!base || dos->e_magic != IMAGE_DOS_SIGNATURE)
		return true; // can't tell: don't warn
	auto nt = (const IMAGE_NT_HEADERS*)(base + dos->e_lfanew);
	if (nt->Signature != IMAGE_NT_SIGNATURE)
		return true;
	return (nt->FileHeader.Characteristics & IMAGE_FILE_LARGE_ADDRESS_AWARE) != 0;
}

void LogMemoryState(const char* when)
{
	if (!LogEnabled())
		return; // the walk over the address space is only for the log
	MEMORYSTATUSEX ms = { sizeof(ms) };
	GlobalMemoryStatusEx(&ms);
	size_t largestFree = 0, totalFree = 0;
	uintptr_t a = 0x10000;
	MEMORY_BASIC_INFORMATION mbi;
	while (a < 0xFFFF0000u && VirtualQuery((void*)a, &mbi, sizeof(mbi)))
	{
		if (mbi.State == MEM_FREE)
		{
			totalFree += mbi.RegionSize;
			if (mbi.RegionSize > largestFree)
				largestFree = mbi.RegionSize;
		}
		uintptr_t next = (uintptr_t)mbi.BaseAddress + mbi.RegionSize;
		if (next <= a)
			break;
		a = next;
	}
	g_lastUsedMB = (unsigned)((ms.ullTotalVirtual - ms.ullAvailVirtual) >> 20);
	LogInfo("Memory (%s): address space used %u of %u MB, free %u MB, largest free block %u MB; system RAM free %u MB.", when,
		(unsigned)((ms.ullTotalVirtual - ms.ullAvailVirtual) >> 20), (unsigned)(ms.ullTotalVirtual >> 20), (unsigned)(totalFree >> 20),
		(unsigned)(largestFree >> 20), (unsigned)(ms.ullAvailPhys >> 20));
}

// The stack between esp and the top of the thread's stack: how far from esp it can be read,
// going by the page protections (never past top), so the walk can't fault on a guard page or
// past the end of the stack.
static uintptr_t ReadableEnd(uintptr_t from, uintptr_t top)
{
	uintptr_t a = from;
	MEMORY_BASIC_INFORMATION mbi;
	while (a < top && VirtualQuery((void*)a, &mbi, sizeof(mbi)))
	{
		const DWORD readable = PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE |
			PAGE_EXECUTE_WRITECOPY;
		if (mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) || !(mbi.Protect & readable))
			break;
		uintptr_t next = (uintptr_t)mbi.BaseAddress + mbi.RegionSize;
		if (next <= a)
			break;
		a = next;
	}
	return a < top ? a : top;
}

// Return addresses on the stack (heuristic: any dword pointing into executable code). top is
// the top (StackBase) of the thread's stack; only readable memory between esp and top is read.
static void LogStack(uintptr_t esp, uintptr_t top)
{
	if (!esp || esp >= top)
		return;
	esp &= ~(uintptr_t)3;
	const uintptr_t end = ReadableEnd(esp, top - esp > 4096 ? esp + 4096 : top);
	char line[1024];
	int len = 0, found = 0;
	for (uintptr_t p = esp; p + sizeof(uintptr_t) <= end && found < 24; p += sizeof(uintptr_t))
	{
		uintptr_t v = *(const uintptr_t*)p;
		if (v < 0x10000 || !IsCode(v))
			continue;
		char d[160];
		DescribeAddress(v, d, sizeof(d));
		len += snprintf(line + len, sizeof(line) - len, " %s", d);
		if (++found % 6 == 0)
		{
			LogWarn("  stack:%s", line);
			len = 0;
		}
	}
	if (len)
		LogWarn("  stack:%s", line);
}

static uintptr_t CurrentStackTop()
{
	return (uintptr_t)((NT_TIB*)NtCurrentTeb())->StackBase;
}

// A fault, copied out of the exception so it can be written up by the reporter thread.
struct Fault
{
	DWORD code, tid, tick, nparams;
	ULONG_PTR info[2];
	uintptr_t addr;
	DWORD eax, ebx, ecx, edx, esi, edi, ebp, esp;
	uintptr_t stackTop; // the faulting thread's StackBase; 0: don't walk its stack
	const char* kind;
};

static void Capture(Fault& f, EXCEPTION_POINTERS* e, const char* kind)
{
	const EXCEPTION_RECORD* r = e->ExceptionRecord;
	const CONTEXT* c = e->ContextRecord;
	f.code = r->ExceptionCode;
	f.tid = GetCurrentThreadId();
	f.tick = GetTickCount();
	f.nparams = r->NumberParameters;
	f.info[0] = r->NumberParameters >= 1 ? r->ExceptionInformation[0] : 0;
	f.info[1] = r->NumberParameters >= 2 ? r->ExceptionInformation[1] : 0;
	f.addr = (uintptr_t)r->ExceptionAddress;
	f.eax = c->Eax, f.ebx = c->Ebx, f.ecx = c->Ecx, f.edx = c->Edx;
	f.esi = c->Esi, f.edi = c->Edi, f.ebp = c->Ebp, f.esp = c->Esp;
	f.stackTop = CurrentStackTop();
	f.kind = kind;
}

static const char* CodeName(DWORD code)
{
	switch (code)
	{
	case EXCEPTION_ACCESS_VIOLATION: return "access violation";
	case EXCEPTION_ILLEGAL_INSTRUCTION: return "illegal instruction";
	case EXCEPTION_PRIV_INSTRUCTION: return "privileged instruction";
	case EXCEPTION_INT_DIVIDE_BY_ZERO: return "divide by zero";
	case EXCEPTION_STACK_OVERFLOW: return "stack overflow";
	case EXCEPTION_ARRAY_BOUNDS_EXCEEDED: return "array bounds exceeded";
	case EXCEPTION_IN_PAGE_ERROR: return "in-page error";
	case 0xE06D7363: return "C++ exception";
	default: return "exception";
	}
}

static void WriteReport(const Fault& f)
{
	char where[160];
	DescribeAddress(f.addr, where, sizeof(where));
	if (f.code == EXCEPTION_ACCESS_VIOLATION && f.nparams >= 2)
		LogWarn("EXCEPTION 0x%08lX (access violation, %s %08X) at %s, thread %lu: %s", f.code,
			f.info[0] == 0 ? "reading" : f.info[0] == 1 ? "writing" : "executing", (unsigned)f.info[1], where, f.tid, f.kind);
	else
		LogWarn("EXCEPTION 0x%08lX (%s) at %s, thread %lu: %s", f.code, CodeName(f.code), where, f.tid, f.kind);
	LogWarn("  eax=%08lX ebx=%08lX ecx=%08lX edx=%08lX esi=%08lX edi=%08lX ebp=%08lX esp=%08lX", f.eax, f.ebx, f.ecx, f.edx, f.esi,
		f.edi, f.ebp, f.esp);
	if (f.stackTop)
		LogStack(f.esp, f.stackTop);
	LogMemoryState("at exception");
}

// Crash reports are written by a thread of our own, started with the log: the crashing thread
// only copies the fault out and waits for it. Formatting on the crashing thread could fault
// again, and after a stack overflow there is too little stack left to do it at all.
static Fault g_report;
static volatile LONG g_reportBusy = 0, g_reportCount = 0;
static HANDLE g_reportReq, g_reportDone;
static DWORD g_reporterTid = 0;
static DWORD g_reportedTid = 0, g_reportedCode = 0; // the last fault reported, so it isn't reported twice
static uintptr_t g_reportedAddr = 0;

static DWORD WINAPI ReporterThread(void*)
{
	for (;;)
	{
		WaitForSingleObject(g_reportReq, INFINITE);
		WriteReport(g_report);
		SetEvent(g_reportDone);
		InterlockedExchange(&g_reportBusy, 0);
	}
	return 0;
}

// From the crashing thread: kept to a few calls and no big locals. e: capture it from the
// exception; otherwise f is an earlier capture.
static void RequestReport(EXCEPTION_POINTERS* e, const Fault* f, const char* kind)
{
	// Never from the reporter itself (a fault while writing a report must not wait for itself
	// or start another one).
	if (!g_reportReq || GetCurrentThreadId() == g_reporterTid)
		return;
	if (e && GetCurrentThreadId() == g_reportedTid && (uintptr_t)e->ExceptionRecord->ExceptionAddress == g_reportedAddr &&
		e->ExceptionRecord->ExceptionCode == g_reportedCode)
		return; // a stack overflow reported first-chance, now reaching the crash filter
	if (InterlockedCompareExchange(&g_reportBusy, 1, 0) != 0)
		return; // another thread's crash is being written up
	if (InterlockedIncrement(&g_reportCount) > 4)
	{
		InterlockedExchange(&g_reportBusy, 0);
		return;
	}
	if (e)
		Capture(g_report, e, kind);
	else
		g_report = *f;
	g_reportedTid = g_report.tid, g_reportedAddr = g_report.addr, g_reportedCode = g_report.code;
	ResetEvent(g_reportDone); // in case an earlier report finished after its wait timed out
	SetEvent(g_reportReq);
	// Bounded: if the reporter is stuck (e.g. on a lock the crashing thread holds), go on crashing.
	WaitForSingleObject(g_reportDone, 3000);
}

// First-chance faults are common and mostly harmless (the game and overlays probe memory and
// handle the fault themselves), so this only notes the latest one; nothing is logged. The full
// report comes from the crash filter below, or, if the game ends the process from a handler of
// its own without reaching that filter, from the exit hooks (as "last fault before exit").
static Fault g_lastFault;
static volatile LONG g_lastBusy = 0, g_lastValid = 0;

static LONG CALLBACK FaultNote(EXCEPTION_POINTERS* e)
{
	DWORD code = e->ExceptionRecord->ExceptionCode;
	switch (code)
	{
	case EXCEPTION_ACCESS_VIOLATION:
	case EXCEPTION_ILLEGAL_INSTRUCTION:
	case EXCEPTION_PRIV_INSTRUCTION:
	case EXCEPTION_INT_DIVIDE_BY_ZERO:
	case EXCEPTION_STACK_OVERFLOW:
	case EXCEPTION_ARRAY_BOUNDS_EXCEEDED:
	case EXCEPTION_IN_PAGE_ERROR:
		break;
	default:
		return EXCEPTION_CONTINUE_SEARCH;
	}
	if (GetCurrentThreadId() == g_reporterTid)
		return EXCEPTION_CONTINUE_SEARCH;
	if (InterlockedCompareExchange(&g_lastBusy, 1, 0) == 0)
	{
		Capture(g_lastFault, e, "last fault before exit (may have been handled)");
		g_lastFault.stackTop = 0; // the stack has moved on by the time this is written up
		InterlockedExchange(&g_lastValid, 1);
		InterlockedExchange(&g_lastBusy, 0);
	}
	// A stack overflow is reported now: the crash filter runs on what's left of the stack after
	// Windows' own unhandled-exception code, and may not get to run at all.
	if (code == EXCEPTION_STACK_OVERFLOW)
	{
		InterlockedExchange(&g_lastValid, 0);
		RequestReport(e, nullptr, "stack overflow (first chance; almost always fatal)");
	}
	return EXCEPTION_CONTINUE_SEARCH;
}

// The crash filter: Windows calls it only for an exception nothing else handled, i.e. a crash.
// The game's own calls to SetUnhandledExceptionFilter are hooked so a filter it installs later
// (e.g. a crash reporter) is chained behind this one instead of replacing it.
static LPTOP_LEVEL_EXCEPTION_FILTER g_prevFilter = nullptr;

static LONG WINAPI CrashFilter(EXCEPTION_POINTERS* e)
{
	InterlockedExchange(&g_lastValid, 0);
	RequestReport(e, nullptr, "unhandled (crash)");
	return g_prevFilter ? g_prevFilter(e) : EXCEPTION_CONTINUE_SEARCH;
}

static LPTOP_LEVEL_EXCEPTION_FILTER WINAPI SetUnhandledExceptionFilter_Hook(LPTOP_LEVEL_EXCEPTION_FILTER filter)
{
	LPTOP_LEVEL_EXCEPTION_FILTER old = g_prevFilter;
	if (filter != CrashFilter)
		g_prevFilter = filter;
	return old;
}

// Logs the address space use whenever it moves by 64 MB, so a climb towards the 4 GB limit
// shows up in the log even if the game exits through its own out-of-memory path.
static DWORD WINAPI MemoryWatchThread(void*)
{
	for (;;)
	{
		Sleep(2000);
		MEMORYSTATUSEX ms = { sizeof(ms) };
		GlobalMemoryStatusEx(&ms);
		unsigned used = (unsigned)((ms.ullTotalVirtual - ms.ullAvailVirtual) >> 20);
		if (used > g_lastUsedMB + 64 || used + 64 < g_lastUsedMB)
			LogMemoryState("changed");
		// Once per run: video memory allocations (the game's, ReShade's, ours) start failing well
		// before the address space is completely used, and the game doesn't check all of its own.
		static bool warnedLow = false;
		if (!warnedLow && (ms.ullAvailVirtual >> 20) < 256)
		{
			warnedLow = true;
			LogWarn("Address space nearly used up (%u MB of %u MB free): the game and the effects may fail to create textures and "
					"render targets, which can show as a white or garbled sky, missing textures, a black screen or a crash.%s",
				(unsigned)(ms.ullAvailVirtual >> 20), (unsigned)(ms.ullTotalVirtual >> 20),
				GameLargeAddressAware() ? "" : " The game exe has no 4GB patch: applying one doubles the space.");
		}
	}
	return 0;
}

// The game's own exit paths: logs who ended the process, so a shutdown without a hardware
// fault (e.g. an error dialog or a deliberate abort) still leaves a trace.
static void LogExit(const char* what, uintptr_t ret, unsigned code)
{
	char d[160];
	DescribeAddress(ret, d, sizeof(d));
	LogWarn("%s(%u / 0x%X) called from %s", what, code, code, d);
	uintptr_t here;
	__asm mov here, esp
	LogStack(here, CurrentStackTop());
	LogMemoryState(what);
	// A crash the game caught itself (its own handler ending the process without reaching the
	// crash filter): the fault noted just before is most likely it.
	if (InterlockedExchange(&g_lastValid, 0) && GetTickCount() - g_lastFault.tick < 10000 &&
		InterlockedCompareExchange(&g_lastBusy, 1, 0) == 0)
	{
		Fault f = g_lastFault;
		InterlockedExchange(&g_lastBusy, 0);
		RequestReport(nullptr, &f, f.kind);
	}
}

static void(WINAPI* g_origExitProcess)(UINT);
static decltype(&TerminateProcess) g_origTerminateProcess;
static void(WINAPI* g_origFatalAppExitA)(UINT, LPCSTR);
static decltype(&MessageBoxA) g_origMessageBoxA;

static void WINAPI ExitProcess_Hook(UINT code)
{
	LogExit("ExitProcess", (uintptr_t)__builtin_return_address(0), code);
	g_origExitProcess(code);
}

static BOOL WINAPI TerminateProcess_Hook(HANDLE process, UINT code)
{
	if (process == GetCurrentProcess() || GetProcessId(process) == GetCurrentProcessId())
		LogExit("TerminateProcess", (uintptr_t)__builtin_return_address(0), code);
	return g_origTerminateProcess(process, code);
}

static void WINAPI FatalAppExitA_Hook(UINT action, LPCSTR text)
{
	LogWarn("FatalAppExit: %s", text ? text : "(null)");
	LogExit("FatalAppExitA", (uintptr_t)__builtin_return_address(0), action);
	g_origFatalAppExitA(action, text);
}

static int WINAPI MessageBoxA_Hook(HWND wnd, LPCSTR text, LPCSTR caption, UINT type)
{
	char d[160];
	DescribeAddress((uintptr_t)__builtin_return_address(0), d, sizeof(d));
	LogWarn("MessageBox from %s: [%s] %s", d, caption ? caption : "", text ? text : "");
	return g_origMessageBoxA(wnd, text, caption, type);
}

template <typename T> static void HookImport(const char* dll, const char* func, T hook, T* orig)
{
	if (void* prev = PatchImport(NULL, dll, func, (void*)hook))
		*orig = (T)prev;
}

void CrashLog_Detach(bool processExit)
{
	LogInfo("AC2ShadowOverhaul unloading (%s).", processExit ? "process exit" : "FreeLibrary");
	LogMemoryState("exit");
}

void CrashLog_Init()
{
	g_gameBase = (uintptr_t)GetModuleHandleA(NULL);
	auto dos = (IMAGE_DOS_HEADER*)g_gameBase;
	auto nt = (IMAGE_NT_HEADERS*)(g_gameBase + dos->e_lfanew);
	g_gameEnd = g_gameBase + nt->OptionalHeader.SizeOfImage;
	LogMemoryState("startup");
	MEMORYSTATUSEX ms = { sizeof(ms) };
	GlobalMemoryStatusEx(&ms);
	if (GameLargeAddressAware())
		LogInfo("Game exe is large address aware (4GB patch applied): %u MB of address space.", (unsigned)(ms.ullTotalVirtual >> 20));
	else
		LogWarn("Game exe is NOT large address aware (no 4GB patch): only %u MB of address space. The game, ReShade and the effects "
				"can run out of it, which shows as a white or garbled sky, missing textures, a black screen or a crash. Apply a 4GB "
				"patch to AssassinsCreedIIGame.exe.",
			(unsigned)(ms.ullTotalVirtual >> 20));
	if (LogEnabled())
	{
		HookImport("KERNEL32.dll", "ExitProcess", ExitProcess_Hook, &g_origExitProcess);
		HookImport("KERNEL32.dll", "TerminateProcess", TerminateProcess_Hook, &g_origTerminateProcess);
		HookImport("KERNEL32.dll", "FatalAppExitA", FatalAppExitA_Hook, &g_origFatalAppExitA);
		HookImport("USER32.dll", "MessageBoxA", MessageBoxA_Hook, &g_origMessageBoxA);
		HANDLE t = CreateThread(NULL, 0, MemoryWatchThread, NULL, 0, NULL);
		if (t)
			CloseHandle(t);

		// Crash reports (see RequestReport). The crash filter does the reporting: a first-chance
		// handler would also see every fault the game or an overlay handles itself.
		g_reportReq = CreateEventA(NULL, FALSE, FALSE, NULL);
		g_reportDone = CreateEventA(NULL, FALSE, FALSE, NULL);
		t = g_reportReq && g_reportDone ? CreateThread(NULL, 0, ReporterThread, NULL, 0, &g_reporterTid) : NULL;
		if (t)
			CloseHandle(t);
		else
			g_reportReq = NULL; // no reporter: RequestReport does nothing
		AddVectoredExceptionHandler(1, FaultNote);
		g_prevFilter = SetUnhandledExceptionFilter(CrashFilter);
		PatchImport(NULL, "KERNEL32.dll", "SetUnhandledExceptionFilter", (void*)SetUnhandledExceptionFilter_Hook);
	}
}
