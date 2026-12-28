// See location.h.
//
// The game keeps the World it has loaded in its engine singleton, and the seven main worlds as links
// in its accomplishment data (AccomplishmentManagerAssassinData: Venezia, Firenze, Toscana, Roma,
// Wetlands, Mountains, Villa), which its own "entered city" accomplishments compare against the
// current World (0x9A55B0; also AC2CurrentWorldCondition, 0x1255E90). This does the same comparison
// (UPlay exe, found by static analysis):
//   world = [[0x2210AC0] + 0x4C]                      (GetCurrentWorld, 0x42C4B0; vtable 0x1CAB51C)
//   data  = [[0x2210C54] + 0x20]                      (AccomplishmentManager, vtable 0x1CAC038; its
//                                                      data's vtable 0x1DC2218)
//   handle i = [data + 0x70 + 4 i]; its object = [handle] if bit 31 of [handle + 8] is set (resolved)
// None of it is the plugin's memory and a world loads or unloads under it, so every read goes through
// ReadProcessMemory (a bad pointer fails the read instead of crashing) and every object's vtable is
// checked. Anything that doesn't match (the present day, the loading room, a loading screen, a world
// that isn't one of the seven) is LOC_OTHER.
#include "location.h"
#include "common.h"
#include <windows.h>
#include <string.h>

namespace core
{

const char* LocationName(int loc)
{
	static const char* const kNames[LOC_COUNT] = { "Other", "Florence", "Tuscany", "Monteriggioni", "Romagna", "Venice", "Apennines", "Rome" };
	return loc >= 0 && loc < LOC_COUNT ? kNames[loc] : kNames[LOC_OTHER];
}

namespace
{

const DWORD kEngine = 0x2210AC0, kEngineWorld = 0x4C, kWorldVtbl = 0x1CAB51C;
const DWORD kAccomplishments = 0x2210C54, kAccVtbl = 0x1CAC038, kAccData = 0x20, kDataVtbl = 0x1DC2218, kDataWorlds = 0x70;
// The links' order in the data, as locations.
const int kWorldLoc[7] = { LOC_VENICE, LOC_FLORENCE, LOC_TUSCANY, LOC_ROME, LOC_ROMAGNA, LOC_APENNINES, LOC_MONTERIGGIONI };
// GetCurrentWorld's first instructions: mov eax, [0x2210AC0]
const BYTE kGetWorld[] = { 0xA1, 0xC0, 0x0A, 0x21, 0x02 };
const DWORD kGetWorldAt = 0x42C4B0;

int g_available = -1; // -1: not checked yet
DWORD g_lastWorld = 0;
int g_loc = LOC_OTHER;
unsigned g_frames = 0;
float g_waterLevel = -1e5f; // the current world's sea level, -1e5: unknown

bool Read(DWORD at, DWORD& v)
{
	SIZE_T got = 0;
	return at >= 0x10000 && ReadProcessMemory(GetCurrentProcess(), (const void*)(uintptr_t)at, &v, sizeof(v), &got) && got == sizeof(v);
}

bool ReadObject(DWORD at, DWORD vtbl)
{
	DWORD v = 0;
	return Read(at, v) && v == vtbl;
}

// Which of the seven `world` is, or LOC_OTHER. `objs` gets the seven resolved links (for the log).
int Identify(DWORD world, DWORD objs[7])
{
	for (int i = 0; i < 7; i++)
		objs[i] = 0;
	DWORD acc = 0, data = 0;
	if (!world || !Read(kAccomplishments, acc) || !acc || !ReadObject(acc, kAccVtbl) || !Read(acc + kAccData, data) || !ReadObject(data, kDataVtbl))
		return LOC_OTHER;
	int found = LOC_OTHER, matches = 0;
	for (int i = 0; i < 7; i++)
	{
		DWORD h = 0, obj = 0, flags = 0;
		if (!Read(data + kDataWorlds + 4 * i, h) || !h || !Read(h + 8, flags) || !(flags & 0x80000000u) || !Read(h, obj))
			continue;
		objs[i] = obj;
		if (obj == world)
		{
			found = kWorldLoc[i];
			matches++;
		}
	}
	return matches == 1 ? found : LOC_OTHER;
}

} // namespace

bool Location_Available()
{
	if (g_available < 0)
	{
		BYTE code[sizeof(kGetWorld)] = {};
		SIZE_T got = 0;
		g_available = ReadProcessMemory(GetCurrentProcess(), (const void*)(uintptr_t)kGetWorldAt, code, sizeof(code), &got) && got == sizeof(code) &&
			memcmp(code, kGetWorld, sizeof(code)) == 0;
		if (!g_available)
			LogInfo("Location: this game build isn't the one the location detection knows; every place counts as Other.");
	}
	return g_available != 0;
}

float Location_WaterLevel()
{
	return g_waterLevel;
}

int Location_Current()
{
	if (!Location_Available())
		return LOC_OTHER;
	DWORD eng = 0, world = 0;
	if (!Read(kEngine, eng) || !eng || !Read(eng + kEngineWorld, world) || (world && !ReadObject(world, kWorldVtbl)))
		world = 0;
	if (!world)
	{
		g_waterLevel = -1e5f;
		g_lastWorld = 0; // read again at once, even if the world comes back at the same address
		return g_loc; // loading: keep the last place's settings (no water is drawn meanwhile)
	}
	// Again when the world changes, and twice a second (its links may resolve after it loads).
	if (world == g_lastWorld && (++g_frames & 31) != 0)
		return g_loc;
	{
		DWORD level = 0;
		float l = -1e5f;
		if (Read(world + 0xC, level))
			memcpy(&l, &level, sizeof(l));
		g_waterLevel = l == l && l > -1000.0f && l < 1000.0f ? l : -1e5f;
	}
	const bool changed = world != g_lastWorld;
	g_lastWorld = world;
	DWORD objs[7];
	const int loc = Identify(world, objs);
	if (changed || loc != g_loc)
	{
		DWORD topo = 0, level = 0;
		Read(world + 8, topo);
		Read(world + 0xC, level);
		float waterLevel;
		memcpy(&waterLevel, &level, sizeof(waterLevel));
		LogInfo("Location: %s (world %08lX, topology %08lX, water level %.2f; links %08lX %08lX %08lX %08lX %08lX %08lX %08lX).", LocationName(loc),
				world, topo, (double)waterLevel, objs[0], objs[1], objs[2], objs[3], objs[4], objs[5], objs[6]);
	}
	g_loc = loc;
	return loc;
}

} // namespace core
