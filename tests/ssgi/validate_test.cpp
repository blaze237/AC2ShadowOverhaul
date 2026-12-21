// The game's pixel shaders, rewritten every way the plugin may create them, given to the real
// Direct3D 9 runtime (d3d9.dll's shader validator, on a NULLREF device: no GPU needed). The mock
// d3d9 of the end-to-end tests and the interpreter accept any bytecode, so a rewrite the runtime
// refuses passes them all; in game the plugin then falls back to a smaller rewrite and the effect
// is silently gone (2026-12-17: an instruction reading two constant registers left every shader
// without bounce light).
//
// Usage: validate_test.exe <folder of exported .cso pixel shaders>
#include <windows.h>
#include <d3d9.h>
#include <cstdio>
#include <string>
#include <vector>
#include "litshader.h"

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
		bool soft;
	};
	std::vector<Mode> modes;
	for (int soft = 0; soft < 2; soft++)
	{
		LitParts gi, ao, both, aoZero, zeroOnly;
		gi.gi = true;
		ao.ao = true;
		both.ao = both.gi = true;
		aoZero.ao = aoZero.gi = aoZero.aoZero = true;
		zeroOnly.zeroOnly = true;
		modes.push_back({ soft ? "soft shadows + SSGI" : "SSGI", gi, !!soft });
		modes.push_back({ soft ? "soft shadows + AO" : "AO", ao, !!soft });
		modes.push_back({ soft ? "soft shadows + AO + SSGI" : "AO + SSGI", both, !!soft });
		modes.push_back({ soft ? "soft shadows + SSGI, AO outputs zero" : "SSGI, AO outputs zero", aoZero, !!soft });
		modes.push_back({ soft ? "soft shadows + AO outputs zero only" : "AO outputs zero only", zeroOnly, !!soft });
	}

	const std::string dir = argv[1];
	WIN32_FIND_DATAA fd;
	HANDLE h = FindFirstFileA((dir + "/*.cso").c_str(), &fd);
	if (h == INVALID_HANDLE_VALUE)
	{
		printf("FAIL  no .cso files in %s\n", dir.c_str());
		return 1;
	}
	std::vector<int> made(modes.size()), giMade(modes.size()), rejected(modes.size());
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
		std::vector<DWORD> soft;
		std::string why;
		const bool haveSoft = SoftShadows_Rewrite(code.data(), 3, soft, why) && Accepted(dev, soft);
		for (size_t m = 0; m < modes.size(); m++)
		{
			if (modes[m].soft && !haveSoft)
				continue;
			std::vector<DWORD> out;
			LitRewriteResult r;
			if (!Lit_RewritePS(modes[m].soft ? soft.data() : code.data(), modes[m].parts, out, r))
				continue;
			made[m]++;
			if (r.gi)
				giMade[m]++;
			if (!Accepted(dev, out))
			{
				rejected[m]++;
				if (rejected[m] <= 3)
					printf("      %s: %s rewrite rejected by the runtime\n", fd.cFileName, modes[m].name);
			}
		}
	} while (FindNextFileA(h, &fd));
	FindClose(h);

	for (size_t m = 0; m < modes.size(); m++)
	{
		const bool ok = rejected[m] == 0 && made[m] > 0;
		printf("%s  %s: %d of %d shaders rewritten (%d with bounce light), %d rejected by the runtime\n",
			ok ? "PASS" : "FAIL", modes[m].name, made[m], shaders, giMade[m], rejected[m]);
		failures += !ok;
	}
	printf(failures ? "%d failure(s)\n" : "ALL PASSED: 0 failure(s)\n", failures);
	dev->Release();
	return failures ? 1 : 0;
}
