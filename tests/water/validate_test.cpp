// The water's shaders given to the real Direct3D 9 runtime (d3d9.dll's validator, on a NULLREF
// device: no GPU needed), as tests/ssgi/validate_test.cpp does for the rewritten ones: the mock d3d9
// of the end-to-end tests accepts any bytecode.
#include <windows.h>
#include <d3d9.h>
#include <stdio.h>
#include <string.h>
#include <initializer_list>
#include "water/shaders_gen.h"

int main()
{
	IDirect3D9* d3d = Direct3DCreate9(D3D_SDK_VERSION);
	HWND wnd = CreateWindowA("STATIC", "validate", WS_OVERLAPPEDWINDOW, 0, 0, 64, 64, 0, 0, 0, 0);
	D3DPRESENT_PARAMETERS pp = {};
	pp.Windowed = TRUE;
	pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
	pp.hDeviceWindow = wnd;
	pp.BackBufferWidth = pp.BackBufferHeight = 64;
	IDirect3DDevice9* dev = nullptr;
	for (D3DDEVTYPE t : { D3DDEVTYPE_NULLREF, D3DDEVTYPE_HAL })
		if (!dev && d3d)
			d3d->CreateDevice(0, t, wnd, D3DCREATE_SOFTWARE_VERTEXPROCESSING, &pp, &dev);
	if (!dev)
		return printf("FAIL  could not create a Direct3D 9 device (NULLREF or HAL)\n"), 1;
	int failures = 0;
	const auto check = [&](const char* name, const DWORD* code) {
		HRESULT hr;
		if ((code[0] >> 16) == 0xFFFE)
		{
			IDirect3DVertexShader9* s = nullptr;
			hr = dev->CreateVertexShader(code, &s);
		}
		else
		{
			IDirect3DPixelShader9* s = nullptr;
			hr = dev->CreatePixelShader(code, &s);
		}
		printf("%s  %s\n", SUCCEEDED(hr) ? "PASS" : "FAIL", name);
		failures += FAILED(hr);
	};
	using namespace water;
#define S(x) check(#x, x)
	S(kWaterFullscreenVs), S(kWaterWavesPs), S(kWaterPs), S(kWaterNsPs), S(kWaterT1Ps), S(kWaterT1NsPs), S(kWaterDrawPs);
	S(kCausticsSplatVs), S(kCausticsSplatPs), S(kCausticsFilterPs), S(kPreCausticsPs), S(kPreCausticsNsPs), S(kPreCausticsT1Ps), S(kPreCausticsT1NsPs);
	S(kPreSsrPs), S(kPreSsrT1Ps), S(kPreSsrLowPs), S(kPreSsrLowT1Ps), S(kPreReliefPs), S(kPreReliefT1Ps), S(kPreReliefSsrPs), S(kPreReliefSsrT1Ps),
	S(kPreCausticsLowPs), S(kPreCausticsLowNsPs), S(kPreCausticsLowT1Ps), S(kPreCausticsLowT1NsPs), S(kPrePassPs), S(kPrePassNsPs), S(kPrePassT1Ps), S(kPrePassT1NsPs);
	// The check itself: a broken shader must be refused.
	DWORD bad[sizeof(kWaterDrawPs) / 4];
	memcpy(bad, kWaterDrawPs, sizeof(bad));
	for (DWORD& t : bad)
		if ((t & 0xF0000000u) == 0xA0000000u) // a constant: far past the last register
			t = (t & ~0x7FFu) | 0x7FF;
	IDirect3DPixelShader9* s = nullptr;
	const bool refused = FAILED(dev->CreatePixelShader(bad, &s));
	printf("%s  a broken shader is refused\n", refused ? "PASS" : "FAIL");
	failures += !refused;
	printf(failures ? "%d failure(s)\n" : "ALL PASSED: 0 failure(s)\n", failures);
	return failures ? 1 : 0;
}
