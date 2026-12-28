// A reversed depth buffer for the game's main scene, against z-fighting far away.
//
// The game's projection has its near plane at 0.1 m and its far plane near 1800 m, in a D24S8 depth
// buffer: at 200 m two surfaces must be some 10 cm apart to sort reliably, at 500 m over half a
// metre. The game hides that by not drawing small detail beyond 50-70 m; with [Shadows]
// DetailDrawDistanceScale it is drawn much further out, and flat things on walls (flags, signs,
// shutters) flicker. Two things lose the precision: the buffer (z/w is squeezed against 1), and the
// vertex shader (clip z and w are nearly equal and each is rounded).
//
// So the main scene is drawn into a depth buffer of ours instead, near = 1 and far = 0, in a
// floating point format (D24FS8) where the GPU has it: floats are densest at 0, which is where the
// distance now goes. The vertex shaders work the depth out from w alone (taa/vsjitter.h, c254):
//
//     z' = w - z = (1 - A) w - B       (A, B: the projection's terms, z/w = A + B / w, core/camera.h)
//
// which has no such rounding. Then surfaces a millimetre apart sort at any distance. Without D24FS8
// the same goes into a D24S8 buffer, about 4 times better than the game's.
//
// Nothing else changes: the game's z/w target (what every effect reads) comes from an interpolator
// of its own, the shadow atlas, the reflection and the other passes keep their depth buffers. At each
// draw into ours the depth test is turned round, the depth bias goes into z', and the sky's viewport
// (1..1) becomes 0..0; all of it is put back after the draw, so the game's state (and the state
// blocks it applies, which no hook sees) is never ours outside a draw.
#pragma once

#include <windows.h>
#include <d3d9.h>
#include <vector>

namespace core
{

bool ReverseZ_Init();       // reads [DepthBuffer]; true if the vertex shaders need the rewrite
bool ReverseZ_Configured(); // [DepthBuffer] Enabled
bool ReverseZ_On();         // the menu's switch
void ReverseZ_SetOn(bool on); // from the next frame
const char* ReverseZ_Status(); // for the menu

// The swap chain's own surfaces, after creation and Reset (not referenced).
void ReverseZ_OnDeviceReady(IDirect3DSurface9* backBuffer, IDirect3DSurface9* autoDepth);
// `blocked`: why it can't run on this device (null if it can).
void ReverseZ_OnDeviceCreated(IDirect3D9* d3d, UINT adapter, IDirect3DDevice9* dev, const D3DPRESENT_PARAMETERS* pp, const char* blocked);
void ReverseZ_OnLostDevice();
void ReverseZ_OnDeviceDestroyed(); // the game is making a new device: releases ours, unbound

// Every vertex shader the game creates: what the rewrite gave it.
void ReverseZ_OnCreateVertexShader(IDirect3DVertexShader9* vs, const DWORD* gameCode, bool hasDepthPart, bool world);
void ReverseZ_AfterSetVertexShader(IDirect3DVertexShader9* vs);
void ReverseZ_AfterVertexConstants(UINT start, UINT count); // the game wrote these

// The surface to bind when the game binds `s`: ours in place of the main scene's.
IDirect3DSurface9* ReverseZ_DepthFor(IDirect3DSurface9* s);
// The game asked which depth buffer is bound and got `*s`: its own in place of ours. It binds the
// answer again later (each of its batches holds one), so ours must never get into its hands.
void ReverseZ_HideOurs(IDirect3DSurface9** s);
void ReverseZ_AfterSetRenderTarget(DWORD index); // after the scene tracker saw it
float ReverseZ_ClearDepth(DWORD flags, float z);  // the value to clear with
void ReverseZ_BeforeDraw(IDirect3DDevice9* dev);  // last before the game's draw
void ReverseZ_AfterDraw(IDirect3DDevice9* dev);   // first after it
void ReverseZ_BeforePresent(IDirect3DDevice9* dev); // while this frame's camera is still there

} // namespace core
