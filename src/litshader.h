// The game's lit opaque pixel shaders: one lighting dataflow analysis, and one rewrite that adds
// what ambient occlusion and SSGI need to them in a single pass (litshader.cpp).
//
//   AO   oC2 = the game's baked indirect light x (1 - fog), oC3 = shadowed sun light x (1 - fog),
//        their alpha the shading normal (octahedral + 2; 0 where it isn't found)
//        (oC3 is 0 in shaders without the sun's shadow map, those of tombs and other interiors)
//        (the AO composite removes (1 - AO) x oC2 + (1 - contact shadow) x oC3 from the scene)
//   SSGI the indirect term gets albedo x tex2D(s13, reprojected position) added before the combine
//
// With both, oC2 is captured from the game's own indirect term, before the bounce light is added
// to it: SSGI's trace already accounts for what occludes the bounce within its radius, so AO must
// not darken it a second time. Each part is added on its own wherever the other doesn't apply.
#pragma once

#include <windows.h>
#include <string>
#include <vector>

struct LitParts
{
	bool ao = false; // AO / contact shadow outputs oC2, oC3
	bool gi = false; // SSGI bounce light
	// The AO outputs as zero only ("def Ka ; mov oC2, Ka.x ; mov oC3, Ka.x", nothing else; implies
	// ao, excludes gi): the last resort when the driver rejected the full rewrite. The main pass has
	// AO's targets bound as RT2 / RT3, so a shader that writes nothing there would leave them holding
	// a hidden surface's light, which the AO composite would then take away from this one.
	bool zeroOnly = false;
	// The AO outputs as zero, with SSGI's part still added where it applies: what the plugin tries
	// when the driver rejected the rewrites carrying AO's light, so the bounce light isn't given up
	// for AO and the AO targets still get written.
	bool aoZero = false;
};

struct LitRewriteResult
{
	bool ao = false;        // the AO outputs were added (with the light, or 0 where it wasn't found)
	bool aoMatched = false; // ... and carry the light
	bool normal = false;    // ... and the shading normal (oC2.w, oC3.w; else 0 there)
	bool gi = false;        // the bounce light was added
	std::string aoWhy;      // why AO was not added or not matched
	std::string giWhy;      // why the bounce light was not added
};

// Rewrites `code` (the game's shader, possibly already rewritten for soft shadows) with the parts
// asked for that apply to it. Returns false (out untouched) if none does. Shaders that don't write
// the z/w target (oC1) are never changed, nor (for the AO part, zeroOnly included) ones that
// already write oC2 or above. Where AO's light can't be carried (not found, no free temp register),
// the AO outputs are still written, as zero.
bool Lit_RewritePS(const DWORD* code, LitParts parts, std::vector<DWORD>& out, LitRewriteResult& r);
