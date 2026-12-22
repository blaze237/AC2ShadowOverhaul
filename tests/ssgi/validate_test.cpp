// The game's pixel shaders, rewritten every way the plugin may create them, given to the real
// Direct3D 9 runtime (d3d9.dll's shader validator, on a NULLREF device: no GPU needed). The mock
// d3d9 of the end-to-end tests and the interpreter accept any bytecode, so a rewrite the runtime
// refuses passes them all; in game the plugin then falls back to a smaller rewrite and the effect
// is silently gone (2026-12-17: an instruction reading two constant registers left every shader
// without bounce light). Every combination the plugin tries (CreatePs in framedump.cpp) is made, on
// the game's shader, on the soft shadow rewrite and on the contact hardening one, and must also stay
// within ps_3_0's 512 instruction slots and 32 temp registers and keep the parts the game's shader
// gets without soft shadows. The variants of interp.h are checked too.
//
// Usage: validate_test.exe <folder of exported .cso pixel shaders>
#include <windows.h>
#include <d3d9.h>
#include <cstdio>
#include <string>
#include <vector>
#include "litshader.h"
#include "softshadows.h"
#include "interp.h"

bool SoftShadows_Rewrite(const DWORD* code, int width, std::vector<DWORD>& out, std::string& reason);

static IDirect3DDevice9* CreateDevice()
{
	IDirect3D9* d3d = Direct3DCreate9(D3D_SDK_VERSION);
	if (!d3d)
		return nullptr;
	HWND wnd = CreateWindowA("STATIC", "validate", WS_OVERLAPPEDWINDOW, 0, 0, 64, 64, 0, 0, 0, 0);
	D3DPRESENT_PARAMETERS pp = {};
	pp.Windowed = TRUE;
	pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
	pp.hDeviceWindow = wnd;
	pp.BackBufferWidth = pp.BackBufferHeight = 64;
	IDirect3DDevice9* dev = nullptr;
	// NULLREF validates shaders like any device and needs no GPU; HAL if it is somehow missing.
	for (D3DDEVTYPE t : { D3DDEVTYPE_NULLREF, D3DDEVTYPE_HAL })
		if (SUCCEEDED(d3d->CreateDevice(0, t, wnd, D3DCREATE_SOFTWARE_VERTEXPROCESSING, &pp, &dev)) && dev)
			return dev;
	return nullptr;
}

static bool Accepted(IDirect3DDevice9* dev, const std::vector<DWORD>& code)
{
	IDirect3DPixelShader9* ps = nullptr;
	if (FAILED(dev->CreatePixelShader(code.data(), &ps)) || !ps)
		return false;
	ps->Release();
	return true;
}

// `code` with n more instructions, on a temp of their own.
static std::vector<DWORD> Longer(std::vector<DWORD> code, int n)
{
	std::vector<Inst> insts;
	size_t end = 0;
	int maxTemp;
	bool constUsed[256];
	Parse(code.data(), insts, end);
	RegisterUsage(code.data(), insts, core::ConstantTable(), maxTemp, constUsed);
	std::vector<DWORD> more;
	for (int k = 0; k < n; k++)
		Emitter{ more }.I(OP_MOV, { Dst(REG_TEMP, maxTemp + 1, 0xF), Src(REG_CONST, 128, kIdentity) });
	code.insert(code.begin() + end, more.begin(), more.end());
	return code;
}

// Our own shaders (with a game shader's constant table) whose combine and final read constants
// where the game's read temps: nothing inserted may read two different ones in one instruction.
struct ConstantForm
{
	const char* what;
	std::vector<DWORD> code;
};
static std::vector<ConstantForm> ConstantForms(const std::string& dir)
{
	std::vector<ConstantForm> out;
	std::vector<DWORD> game;
	if (!LoadShader(dir, "EF96BECF", game))
		return out;
	auto t = [](int r, int swz = kIdentity, bool neg = false) { return Src(REG_TEMP, r, swz, neg); };
	auto k = [](int r, int swz = kIdentity) { return Src(REG_CONST, r, swz); };
	auto d = [](int r, int mask = X | Y | Z) { return Dst(REG_TEMP, r, mask); };
	const char* const what[] = { "sun x albedo + indirect, the albedo a constant", "indirect x albedo + sun, the albedo a constant",
		"indirect x albedo + sun, the indirect light a constant", "sun + indirect, both constants" };
	for (int form = 0; form < 4; form++)
	{
		// r0.x the shadow, r1 the sun light, r2 the albedo, r3 the ambient light (c24), c128 a material colour.
		std::vector<DWORD> b = TableOf(game);
		Emitter e{ b };
		e.I(OP_DCL, { 0x80000005u, Dst(REG_INPUT, 0, 0xF) });
		e.I(OP_DCL, { 0x80010005u, Dst(REG_INPUT, 1, 0xF) });
		for (int s : { 1, 15 })
			e.I(OP_DCL, { 0x90000000u, Dst(REG_SAMPLER, s, 0xF) });
		e.I(OP_TEXLD, { d(0, 0xF), Src(REG_INPUT, 0, kIdentity), Src(REG_SAMPLER, 15, kIdentity) });
		e.I(OP_TEXLD, { d(2, 0xF), Src(REG_INPUT, 0, kIdentity), Src(REG_SAMPLER, 1, kIdentity) });
		e.I(OP_DP3, { d(1, X) | 0x00100000u, Src(REG_INPUT, 1, kIdentity), k(52) });
		e.I(OP_MUL, { d(1), t(1, Rep(0)), k(53) });
		e.I(OP_MOV, { d(3), k(24) });
		if (form != 0)
		{
			e.I(OP_MUL, { d(1), t(1), form == 2 ? t(2) : k(128) });
			e.I(OP_MUL, { d(1), t(1), t(0, Rep(0)) });
		}
		if (form == 0)
		{
			e.I(OP_MUL, { d(1), t(1), t(0, Rep(0)) });
			e.I(OP_MAD, { d(0), t(1), k(128), t(3) });
		}
		else if (form == 1)
			e.I(OP_MAD, { d(0), t(3), k(128), t(1) });
		else if (form == 2)
			e.I(OP_MAD, { d(0), k(24), t(2), t(1) });
		else
			e.I(OP_ADD, { d(0), t(1), k(24) });
		// The fog, its factor a constant.
		e.I(OP_ADD, { d(5), t(0, kIdentity, true), k(16) });
		e.I(OP_MAD, { Dst(REG_COLOROUT, 0, X | Y | Z), k(17, Rep(0)), t(5), t(0) });
		e.I(OP_MOV, { Dst(REG_COLOROUT, 0, W), k(128) });
		e.I(OP_MOV, { Dst(REG_COLOROUT, 1, 0xF), Src(REG_INPUT, 0, Rep(2)) });
		b.push_back(0x0000FFFF);
		b.push_back(0);
		out.push_back({ what[form], b });
	}
	return out;
}

int main(int argc, char** argv)
{
	if (argc < 2)
	{
		printf("usage: validate_test.exe <shader folder>\n");
		return 2;
	}
	IDirect3DDevice9* dev = CreateDevice();
	if (!dev)
	{
		printf("FAIL  could not create a Direct3D 9 device (NULLREF or HAL)\n");
		return 1;
	}
	struct Mode
	{
		const char* name;
		LitParts parts;
		int soft; // 0 the game's shader, 1 soft shadows, 2 contact hardening
	};
	std::vector<Mode> modes;
	static std::string names[15];
	const char* bases[] = { "", "soft shadows + ", "contact hardening + " };
	for (int soft = 0; soft < 3; soft++)
	{
		LitParts gi, ao, both, aoZero, zeroOnly;
		gi.gi = true;
		ao.ao = true;
		both.ao = both.gi = true;
		aoZero.ao = aoZero.gi = aoZero.aoZero = true;
		zeroOnly.zeroOnly = true;
		const LitParts parts[] = { gi, ao, both, aoZero, zeroOnly };
		const char* what[] = { "SSGI", "AO", "AO + SSGI", "SSGI, AO outputs zero", "AO outputs zero only" };
		for (int k = 0; k < 5; k++)
		{
			names[soft * 5 + k] = std::string(bases[soft]) + what[k];
			modes.push_back({ names[soft * 5 + k].c_str(), parts[k], soft });
		}
	}

	const std::string dir = argv[1];
	WIN32_FIND_DATAA fd;
	HANDLE h = FindFirstFileA((dir + "/*.cso").c_str(), &fd);
	if (h == INVALID_HANDLE_VALUE)
	{
		printf("FAIL  no .cso files in %s\n", dir.c_str());
		return 1;
	}
	int longest = 0, longTried = 0, longBad = 0;
	std::vector<int> made(modes.size()), giMade(modes.size()), rejected(modes.size()), tooLong(modes.size()), lost(modes.size()),
		most(modes.size()), temps(modes.size());
	int shaders = 0, failures = 0;
	do
	{
		FILE* f = fopen((dir + "/" + fd.cFileName).c_str(), "rb");
		if (!f)
			continue;
		std::vector<DWORD> code(1 << 16);
		code.resize(fread(code.data(), 4, code.size(), f));
		fclose(f);
		shaders++;
		if (!Accepted(dev, code))
		{
			printf("FAIL  %s: the game's own shader is rejected (bad dump?)\n", fd.cFileName);
			failures++;
			continue;
		}
		std::vector<DWORD> bases[3] = { code };
		std::string why;
		if (!SoftShadows_Rewrite(code.data(), 3, bases[1], why) || !Accepted(dev, bases[1]))
			bases[1].clear();
		if (!SoftShadows_RewritePcss(code.data(), SoftShadowsPcss(), bases[2], why) || !Accepted(dev, bases[2]))
			bases[2].clear();
		LitRewriteResult plain[5];
		for (size_t m = 0; m < modes.size(); m++)
		{
			const std::vector<DWORD>& base = bases[modes[m].soft];
			if (base.empty())
				continue;
			std::vector<DWORD> out;
			LitRewriteResult r;
			const bool ok = Lit_RewritePS(base.data(), modes[m].parts, out, r);
			if (modes[m].soft == 0)
				plain[m] = r;
			else if (r.gi != plain[m % 5].gi || r.ao != plain[m % 5].ao || r.aoMatched != plain[m % 5].aoMatched)
			{
				lost[m]++;
				printf("      %s: %s: other parts than without the soft shadows\n", fd.cFileName, modes[m].name);
			}
			if (!ok)
				continue;
			made[m]++;
			if (r.gi)
				giMade[m]++;
			std::vector<Inst> insts;
			size_t end = 0;
			int maxTemp = -1;
			bool constUsed[256];
			Parse(out.data(), insts, end);
			RegisterUsage(out.data(), insts, core::ConstantTable(), maxTemp, constUsed);
			const int slots = SoftShadows_InstructionSlots(out);
			most[m] = slots > most[m] ? slots : most[m];
			temps[m] = maxTemp + 1 > temps[m] ? maxTemp + 1 : temps[m];
			if (slots > 512 || maxTemp > 31)
			{
				tooLong[m]++;
				printf("      %s: %s: %d slots, %d temps\n", fd.cFileName, modes[m].name, slots, maxTemp + 1);
			}
			if (!Accepted(dev, out))
			{
				rejected[m]++;
				if (rejected[m] <= 3)
					printf("      %s: %s rewrite rejected by the runtime\n", fd.cFileName, modes[m].name);
			}
		}
		// The same shader growing until contact hardening refuses it: as long as it is taken, both parts of
		// the lighting must still fit on top.
		if (!bases[2].empty())
			for (int n = 0; n <= 512; n += 3)
			{
				std::vector<DWORD> hard, out;
				LitRewriteResult r;
				if (!SoftShadows_RewritePcss(Longer(code, n).data(), SoftShadowsPcss(), hard, why))
					break;
				if (!Lit_RewritePS(hard.data(), modes[2].parts, out, r))
					continue;
				const int slots = SoftShadows_InstructionSlots(out);
				longest = slots > longest ? slots : longest;
				longTried++;
				longBad += slots > 512 || r.gi != plain[2].gi || r.aoMatched != plain[2].aoMatched;
			}
	} while (FindNextFileA(h, &fd));
	FindClose(h);
	{
		const bool ok = longTried && !longBad;
		printf("%s  contact hardening + AO + SSGI on longer shaders: %d tried, %d too long or without a part; at most %d slots\n", ok ? "PASS" : "FAIL",
			longTried, longBad, longest);
		failures += !ok;
	}

	for (size_t m = 0; m < modes.size(); m++)
	{
		const bool ok = rejected[m] == 0 && made[m] > 0 && !tooLong[m] && !lost[m];
		printf("%s  %s: %d of %d shaders rewritten (%d with bounce light), %d rejected by the runtime; at most %d slots, %d temps\n",
			ok ? "PASS" : "FAIL", modes[m].name, made[m], shaders, giMade[m], rejected[m], most[m], temps[m]);
		failures += !ok;
	}
	for (const Variant& v : Variants(dir))
	{
		int variantsMade = 0, bad = 0;
		const bool own = Accepted(dev, v.code);
		for (size_t m = 0; m < 5; m++)
		{
			std::vector<DWORD> out;
			LitRewriteResult r;
			if (!Lit_RewritePS(v.code.data(), modes[m].parts, out, r))
				continue;
			variantsMade++;
			bad += !Accepted(dev, out);
		}
		printf("%s  variant (%s): %s, %d rewrites, %d rejected by the runtime\n", own && !bad ? "PASS" : "FAIL", v.what,
			own ? "valid itself" : "REJECTED ITSELF", variantsMade, bad);
		failures += !own || bad;
	}
	for (const ConstantForm& c : ConstantForms(dir))
	{
		const bool own = Accepted(dev, c.code);
		int bad = 0, whole = 0;
		for (int m = 0; m < 5; m++)
		{
			std::vector<DWORD> out;
			LitRewriteResult r;
			const LitParts& p = modes[m].parts;
			if (!Lit_RewritePS(c.code.data(), p, out, r))
				continue;
			whole += r.gi == p.gi && r.aoMatched == (p.ao && !p.aoZero);
			bad += !Accepted(dev, out);
		}
		const bool ok = own && !bad && whole == 5;
		printf("%s  constants (%s): %s, %d of 5 rewrites with every part, %d rejected by the runtime\n", ok ? "PASS" : "FAIL", c.what,
			own ? "valid itself" : "REJECTED ITSELF", whole, bad);
		failures += !ok;
	}
	printf(failures ? "%d failure(s)\n" : "ALL PASSED: 0 failure(s)\n", failures);
	dev->Release();
	return failures ? 1 : 0;
}
