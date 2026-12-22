// The merged effects behind the one Direct3D hook layer (framedump.cpp's hooks call these).
//
// AC2 Shadow Overhaul used to be four plugins (shadows + AO, SSGI, volumetrics, TAA), each with
// its own hooks chained in ASI load order. Now there is one set of hooks, and each device call is
// passed to the effects here in a fixed order:
//
//   end of the opaque pass:  the half-res normals + depth AO and SSGI share (core/geoprep.h, once),
//                            ambient occlusion + contact shadows, then SSGI (traces the AO'd image)
//   after the sky:           volumetric fog + sun shafts
//   at each water draw:      the water's wave tiles and scene copy, then its shader swapped in (and
//                            the swapped state put back after the draw)
//   first read of the scene: TAA resolve (so everything above is anti-aliased), then the camera
//                            motion blur on the anti-aliased image
//
// What they read from the game's frame (main pass, camera, sun, fog) comes from one tracker,
// core/scene.h, fed before any effect sees a call; the opaque shaders get AO's outputs and SSGI's
// bounce light from one rewrite (litshader.h). TAA reports its jitter and whether it runs this frame
// to the same tracker, before the other effects' passes: they reconstruct positions with the
// jittered projection and, while TAA averages the frames, lean on it (core/scene.h).
//
// Every effect draws its own passes through the original device functions, below the hooks, so no
// effect ever sees another's draws. Text overlays (the menus, the MSAA warning) go through the
// device's vtable, so the hooks pass straight through while Fx_Passthrough() holds.
#pragma once

#include <windows.h>
#include <d3d9.h>
#include <vector>
#include <string>
#include <stdint.h>

// Pass-through for the device calls of one thread: the render thread while an effect runs its
// passes or the overlays draw. Only that thread's calls may skip the hooks: the game creates its
// shaders on its loading threads as well (core/scene.cpp), and one created there while the render
// thread is inside an effect must still get the soft shadow, AO / SSGI and TAA jitter rewrites and
// be registered with the scene. The owner's thread id rather than a thread_local flag, so nothing
// depends on how the toolchain implements TLS in a DLL loaded with LoadLibrary; thread ids are never
// 0, so 0 means no owner. Only the render thread sets it (from Present and the hooks of its
// drawing calls), so one owner at a time is enough.
extern volatile DWORD g_fxPassthroughThread;
inline bool Fx_Passthrough() { return g_fxPassthroughThread == GetCurrentThreadId(); }

// Makes this thread's device calls pass straight through for the scope's lifetime; nests (restores
// what it found, so an inner scope doesn't end an outer one's pass-through early).
struct FxPassthroughScope
{
	DWORD was;
	FxPassthroughScope() : was(g_fxPassthroughThread) { g_fxPassthroughThread = GetCurrentThreadId(); }
	~FxPassthroughScope() { g_fxPassthroughThread = was; }
	FxPassthroughScope(const FxPassthroughScope&) = delete;
	FxPassthroughScope& operator=(const FxPassthroughScope&) = delete;
};

// The original (unhooked) device functions the effects draw through are core::Orig() (core/fxpass.h).

// Startup: reads the ini of every merged effect and their menus. Returns true if any of them
// needs the device hooks.
bool Fx_Init();
void Fx_Flush(); // at exit and before the all-effects key: saves pending menu changes

void Fx_OnDeviceCreated(IDirect3D9* d3d, UINT adapter, IDirect3DDevice9* dev, DWORD behaviourFlags, const D3DPRESENT_PARAMETERS* pp);
void Fx_OnLostDevice();                                   // before Reset
void Fx_OnDeviceDestroyed(); // the game made a new device: what the effects made on the old one goes (before Fx_OnDeviceCreated)
void Fx_OnResetDevice(IDirect3DDevice9* dev, const D3DPRESENT_PARAMETERS* pp); // after a successful Reset

// Device calls. Before* may run effect passes first.
void Fx_BeforePresent(IDirect3DDevice9* dev);
void Fx_DrawOverlays(IDirect3DDevice9* dev); // menus + warnings, just before Present
void Fx_BeforeCopyFrom(IDirect3DDevice9* dev, IDirect3DSurface9* src, bool stretchRect); // StretchRect / GetRenderTargetData
void Fx_BeforeOther(IDirect3DDevice9* dev);              // ColorFill, Clear, EndScene
void Fx_BeforeSetRenderTarget(IDirect3DDevice9* dev, DWORD index, IDirect3DSurface9* s);
void Fx_AfterSetRenderTarget(IDirect3DDevice9* dev, DWORD index, IDirect3DSurface9* s, IDirect3DSurface9* rt0);
void Fx_BeforeSetTexture(DWORD stage, IDirect3DBaseTexture9* tex);
void Fx_AfterSetTexture(DWORD stage, IDirect3DBaseTexture9* tex);
DWORD Fx_SamplerState(DWORD sampler, D3DSAMPLERSTATETYPE type, DWORD value); // value to pass on
void Fx_AfterVertexConstants(IDirect3DDevice9* dev, UINT start, UINT count);
void Fx_BeforeDraw(IDirect3DDevice9* dev);
// Whether the draw is made once more first (the water's caustics, into its scene copy); then AfterPrePass.
bool Fx_BeforePrePass(IDirect3DDevice9* dev);
void Fx_AfterPrePass(IDirect3DDevice9* dev);
void Fx_AfterDraw(IDirect3DDevice9* dev); // after the game's draw (the water puts back what it swapped)
void Fx_AfterSetVertexShader(IDirect3DVertexShader9* vs);
void Fx_AfterSetPixelShader(IDirect3DPixelShader9* ps);

// Shaders. RewriteVS returns true with `out` set when the vertex shader should be created from it
// (TAA jitter, and with `depth` the reversed depth buffer's part; `given` says what it got).
// OnCreateVertexShader gets the game's code either way.
struct VsGiven
{
	bool depth = false, world = false; // core/reversez.h
};
bool Fx_RewriteVS(const DWORD* code, std::vector<DWORD>& out, bool depth, VsGiven& given);
void Fx_OnCreateVertexShader(IDirect3DVertexShader9* vs, const DWORD* gameCode);
// The opaque shaders get the SSGI bounce light (litshader.h; framedump.cpp's CreatePs does the
// rewrite, AO's and SSGI's parts in one go). NoteGiRewrite logs how that went for one shader.
bool Fx_GiShaders();
void Fx_NoteGiRewrite(uint32_t hash, bool applied, const std::string& reason);
void Fx_OnCreatePixelShader(IDirect3DPixelShader9* ps, const DWORD* gameCode);
