// Vertex shader rewrite that lets us move the whole rendered image by a fraction of a pixel.
//
// Every game vertex shader whose position output depends on a shader constant (that is, it
// transforms geometry with the game's matrices) gets two instructions appended at the end of main:
//
//     mad rT.xy, c255.xy, rT.w, rT.xy     // clip.xy += jitter * clip.w  (= NDC offset of jitter)
//     mov oPos, rT
//
// where every write to the position output is redirected into the free temp rT. With c255 = 0 the
// result is bit-identical to the original. c255 is unused by all 106 vertex shaders in AC2's frame
// dump (the highest constant used is c245, the end of g_BoneMatrixArray); shaders that do use it,
// that address constants relatively without a constant table, that have no free temp, or whose
// position doesn't depend on a constant (full-screen passes) are left alone. The game's shaders that
// read c255 get the game's own value in it at their draws (taa.cpp, "c255: the game's or ours").
#pragma once

#include <windows.h>
#include <string>
#include <vector>

namespace taa
{

enum { kJitterReg = 255 };

// The reversed depth buffer (core/reversez.h) uses the same rewrite: after the jitter, z becomes a
// mix of the clip-space w and z that c254 chooses,
//
//     mad rT.z, c254.y, rT.z, rT.z
//     mad rT.z, c254.x, rT.w, rT.z
//     add rT.z, rT.z, c254.z          // z' = z (1 + c254.y) + w c254.x + c254.z
//
// so c254 = 0 leaves z as it is. Full-screen shaders get this part too (their depth has to be
// reversed like any other), without the jitter. The z/w the game writes to its z/w target is an
// interpolator of its own, which keeps the game's z.
enum { kDepthReg = 254 };

enum VsParts
{
	VS_JITTER = 1,
	VS_DEPTH = 2,
};

struct VsJitterInfo
{
	int posType = -1;   // register type of the position output (6 = o#, 4 = oPos)
	int posReg = -1;    // its number
	int temp = -1;      // temp register the position goes through
	size_t insertAt = 0; // token index (original code) where the instructions are inserted
	bool jitter = false; // the jitter was added
	bool depth = false;  // the depth mix was added
	bool world = false;  // the position goes through a matrix of the game's (not a full-screen pass)
};

// Returns true and fills `out` when the shader was rewritten with any of the wanted `parts`
// (VsParts; info.jitter / info.depth say which). `reason` says why the jitter, or else the depth
// mix, was left out; empty if nothing was. `info` is filled as far as the analysis got.
bool VsJitter_Rewrite(const DWORD* code, std::vector<DWORD>& out, VsJitterInfo& info, std::string& reason, unsigned parts = VS_JITTER);

// Does this vertex shader read c255 from the device (so needs the game's value there, not the
// jitter)? True also when it can't tell (vs_1_x, unparsable, relative addressing without a constant
// table); false for a c255 the shader defines itself.
bool VsJitter_ReadsJitterReg(const DWORD* code, int reg = kJitterReg); // or another register of ours

} // namespace taa
