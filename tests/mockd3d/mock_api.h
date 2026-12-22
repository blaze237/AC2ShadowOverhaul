// What the mock d3d9.dll (mock_d3d9.cpp) records, shared with the test programs. Each record is
// read through an export of the mock: GetProcAddress(GetModuleHandleA("d3d9.dll"), name).
//   MockGetStats   - MockAoStats: counters the shadow / AO test reads (framedump_test.cpp)
//   MockGetGiStats - MockGiStats: the game draw state the SSGI test reads
//   MockGetLog     - MockLog: every draw with its state, every vertex shader created, Presents and
//                    Resets (volumetrics, TAA and combined tests)
//   MockPsRef      - the references a pixel shader the mock created still has (they are never freed)
//   MockFailRenderTargets - (int n) the next n CreateTexture calls for render targets fail with
//                    D3DERR_OUTOFVIDEOMEMORY, like a passing shortage of video memory
// A device created with D3DCREATE_PUREDEVICE can't read its shader constants back (Get*ShaderConstantF
// fail), like the real runtime's.
#pragma once
#include <d3d9.h>
#include <vector>

struct MockAoStats
{
	int draws;                  // DrawPrimitive(UP) / DrawIndexedPrimitive calls
	int colorFills;
	int stateCaptures, stateApplies; // of the last state block created
	IDirect3DSurface9* lastRt0; // target of the last draw
	DWORD lastBlendOp, lastAlphaBlend;
	IDirect3DPixelShader9* lastPs;
	int instancedUpDraws;       // DrawPrimitiveUP with a stream frequency set (invalid in D3D9)
};

struct MockGiStats
{
	int gameDraws;                // DrawIndexedPrimitive / DrawPrimitive (the "game")
	int upDraws;                  // DrawPrimitiveUP (mods' fullscreen passes)
	int psCreated, psWithS13, psWithOC2;
	IDirect3DBaseTexture9* tex13; // stage 13 at the last game draw
	float c216[4][4];             // c216-c219 at the last game draw
	IDirect3DSurface9* rt[4];     // targets at the last game draw
	IDirect3DSurface9* upRt0;     // target of the last DrawPrimitiveUP
	int instancedUpDraws;         // DrawPrimitiveUP with a stream frequency set (invalid)
	UINT freq1;                   // stream 1 frequency at the last game draw
	IDirect3DPixelShader9* ps;    // pixel shader at the last game draw
	int psLive;                   // pixel shaders with references left
	int psOverReleased;           // Release calls on a pixel shader with none left
};

struct MockDraw
{
	IDirect3DSurface9* rt[4];
	IDirect3DPixelShader9* ps;
	const DWORD* psCode; // bytecode the pixel shader was created from (the mock's copy)
	IDirect3DVertexShader9* vs;
	D3DVIEWPORT9 vp;
	DWORD alphaBlend, srcBlend, destBlend, blendOp, colorWrite, zWrite;
	IDirect3DBaseTexture9* tex[16];
	float psConst[32][4];
	float c255[4]; // vertex shader constant 255 (the TAA jitter)
	float c213[3][4]; // pixel shader constants 213-215 (the water's shadow matrix)
	DWORD lodBias0; // sampler 0's mip bias
	bool up;       // DrawPrimitiveUP
	IDirect3DVertexBuffer9* vb0; // stream 0
	IDirect3DIndexBuffer9* ib;
	DWORD vsSampler0; // vertex sampler 0's address mode
	// Depth (core/reversez_test.cpp).
	IDirect3DSurface9* ds;
	DWORD zEnable, zFunc, depthBias, slopeBias;
	float c254[4]; // vertex shader constant 254 (the reversed depth's mix)
	float vsConst[4][4]; // c0-c3
};

struct MockLog
{
	std::vector<MockDraw> draws;
	std::vector<std::vector<DWORD>> vsCode; // every vertex shader created, as the mock received it
	int presents = 0;
	int resets = 0;
	// Calls on the mock's surfaces (all of them): how often the plugin inspects a binding.
	int surfaceGetDescs = 0;
	int surfaceGetContainers = 0;
	float lastClearZ = -1; // of the last Clear of a depth buffer
	IDirect3DSurface9* lastClearDs = nullptr;
};

typedef MockAoStats*(WINAPI* PFN_MockGetStats)();
typedef MockGiStats*(WINAPI* PFN_MockGetGiStats)();
typedef MockLog*(WINAPI* PFN_MockGetLog)();
typedef LONG(WINAPI* PFN_MockPsRef)(IDirect3DPixelShader9*);
typedef void(WINAPI* PFN_MockFailRenderTargets)(int n);

// The mock's exports, looked up in the loaded d3d9.dll (nullptr if it isn't the mock).
template <class T> static T MockExport(const char* name)
{
	HMODULE m = GetModuleHandleA("d3d9.dll");
	return m ? (T)(void*)GetProcAddress(m, name) : nullptr;
}
