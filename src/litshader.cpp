// The lit opaque shaders: one dataflow analysis, one rewrite for ambient occlusion and SSGI (see
// litshader.h). Ambient occlusion's and SSGI's shader rewrites used to be two plugins with an
// analysis each (the same one, copied); here both use this one, in one pass over the bytecode.
//
// AC2's lit shaders compute (with many compiled variations, see the F8 frame dump exports)
//     indirect = lerp(g_AmbientCube(normal) * albedo, lightmap.rgb * albedo, w)     (+ more terms)
//     lit      = sunDirect * (shadow * cloud) * albedo + indirect                   <- "combine"
//                (or the other way round: lit = ambient * albedo + shadowedSun, or an add)
//     lit      = lit + other unshadowed terms (rim / fill light)                    (optional)
//     oC0.xyz  = lit + fogFactor * (fogColour - lit)                                <- "final"
//     oC1      = z / w                                                              (opaque pass only)
//
// Analysis. Two taints are followed through the code (if / else merged at the endif, a rep loop's body
// gone through until its taints settle: any number of rounds may run, none included):
// AMB (read from g_AmbientCube or the world lightmap) and SH (read from the shadow or cloud shadow
// map). The combine is the first mad or add that adds a term carrying only AMB to a term carrying
// only SH: the AMB term is the complete indirect light, the SH term the shadowed sun light. From
// there the lit colour may only have terms added to it (mad with the lit colour as addend, add,
// mov) until the final mad into oC0, which gives the fog factor (none of these, the combine and
// final included, may saturate it for AO: AO's outputs are 0 there).
// The compiler may keep the lit colour in any three components (mad r0.yzw, r4.xxyz, r5.xxyz, r0),
// so each component carrying it is followed with the channel it holds and its sign, and the final has
// to read red, green and blue in that order. What the combine reads is kept as .xyz, whatever its own.
//
// Without the sun's shadow map (tombs and other interiors: ambient cube and lightmap, omni, spot and
// projector lights, at most an unshadowed sun) there is no SH term. The combine is then the first mad
// or add that adds anything without AMB to a term carrying only AMB; everything that builds the
// indirect light up has AMB on both sides. A shader with no other light at all has no combine: the
// indirect light goes straight into the final (its "fogColour - lit" is where our code goes in, and the
// bounce light is added to the indirect light's own register). No sun light is captured there: oC3 is 0,
// so contact shadows, which stand in for the sun's shadow, take nothing off the other lights.
//
// Albedo (for the bounce light): the plain colour both the sun and the ambient light are multiplied
// by. The game multiplies the sun's side together before the shadow,
//     direct = sat(N.L) * sunColour * albedo [+ specular] ; lit = direct * (shadow * cloud) + indirect
// so the combine's own factor without the shadow is not the albedo: it is 0 on every surface facing
// away from the sun, just where bounce light matters most, and carries the sun's colour and the
// specular. A third taint, DIR, marks what comes from a light's direction or colour, and nothing
// carrying any taint is taken as the albedo. The plain colour factors of the sun term are collected
// by following its products and sums back; of those (diffuse, specular colours) the albedo is the one
// that also multiplies the ambient light, there possibly with a scalar on top (the baked vertex AO).
// Where the sun's side can't be followed (built inside a branch or loop with omni lights), the ambient
// light's factor is used itself, with that scalar still in it.
//
// Shading normal. g_AmbientCube is evaluated with the per-pixel normal the shader lights with
// (normal map and two-sided flip applied; world space, like the sun direction it is dotted with):
//     cmp faceSel.xyz, N, 1, 0 / cmp ..., -N, ...     (which cube face per axis: the signs)
//     mul sq.xyz, N, N                                  (the weights: the squares)
//     mul t, sq.x, g_AmbientCube[0] ... sq.z, g_AmbientCube[5]
// N is taken to be the normal only when exactly one top-level "mul sq.xyz, N, N" before the
// combine has each of sq.x, sq.y, sq.z multiplying a g_AmbientCube register and N's own value is
// also sign-tested by a cmp; otherwise there is no normal (oC2.w = oC3.w = 0, as before).
//
// Inserted code. AO (fresh temps T, S, and N for the normal; constant Ka = (0, 1, 2, 2^-20)):
//     before the combine:   mov rT.xyz, <indirect term> ; mov rS.xyz, <sun term>
//                           (mul instead of mov for a term that is a mad's product)
//     before the square:    mov rN.xyz, N
//     before the final:     mad rT.xyz, rT, -fog, rT ; mad rS.xyz, rS, -fog, rS ;
//                           rT.w, rS.w = octahedral encoding of rN + 2 (Ka.x = 0 without a normal) ;
//                           mov oC2, rT ; mov oC3, rS
//   Shaders that write oC1 but don't match get "mov oC2, Ka.x ; mov oC3, Ka.x" at the top, so the
//   targets never keep a value from a surface hidden behind them. LitParts::zeroOnly asks for just
//   that (and Ka's def), skipping the analysis: what the plugin falls back to when the driver
//   rejects the full rewrite, rather than the game's shader writing nothing to those targets.
//   The encoding: p = N / (|N.x| + |N.y| + |N.z|); where N.z < 0, p.xy = (1 - |p.yx|) * sign(p.xy);
//   + 2 so that 0 (a target cleared, an unmatched shader) is never a normal (core/geoprep.hlsl).
// SSGI (fresh temps G, Q; constant Kg = (1, 0, 0, 0)), right before the combine:
//     Q.x  = z / w            (a copy of the instructions that compute oC1.x; 1 if they can't be copied)
//     Q.yz = vPos.xy, Q.w = 1
//     G.xyw = Q . c216, Q . c217, Q . c218     (reprojection into the GI texture of the last frame)
//     Q.y   = Q . c219                         (1 / view z now)
//     G.xy  = G.xy / G.w ; G.z = Q.y / G.w     (G.z: 1 / the view z the texel should hold)
//     Q     = tex2Dlod(s13, G.xy, 0)           (light, view z there)
//     Q.w   = |Q.w * G.z - 1| - tolerance      (>= 0: the texel shows another surface)
//   where it does, the texels at the two opposite corners of the filter footprint, each read alone
//   (at its centre) and checked the same way; the first that matches is used (issue #12: at a
//   silhouette the filtered z matches neither side, and a near object's edge took the background's
//   light from the last level). All of it in a branch (if Q.w >= 0): nearly every pixel does with the
//   one read above. Inside, each read is repeated where an earlier one matched, which then
//   returns the same, so the result stays in Q without another temp:
//     G.xy  = G.xy - frac(G.xy * c215.xy - 0.5) * c215.zw     (the lower corner's centre)
//     Q = tex2Dlod(s13, G.xy, 0) ; Q.w = the check as above
//     Q.xy  = G.xy + c215.zw                                  (the upper corner's)
//     G.xy  = Q.w >= 0 ? Q.xy : G.xy ; Q = tex2Dlod(s13, G.xy, 0) ; Q.w = the check
//   then, where neither matches, the still texel: the one under this very pixel, not reprojected.
//   The player moves with the camera, so he stays put on screen: the camera's reprojection sends his
//   pixels, and the background he has just uncovered beside him, to texels showing something else,
//   every frame while he moves. The last level there mixed his light into the background's, a dark
//   trail that followed him. Under the pixel itself, last frame showed the same (he barely moved on
//   screen); checked against the same expected z (camera motion between two frames changes it by far
//   less than the tolerance):
//     Q.xy  = (vPos / 2 + frac(vPos / 2 + 0.5)) * c215.zw     (= (floor(vPos / 2) + 0.5) / size)
//     G.xy  = Q.w >= 0 ? Q.xy : G.xy ; Q = tex2Dlod(s13, G.xy, 0) ; Q.w = the check
//     Q     = Q.w >= 0 ? tex2Dlod(s13, G.xy, last level) : Q
//   (end of the branch), G = Q,
//     indirect' = albedo * G + indirect
//   (Kg = (1, 0, tolerance, last level), Kh.xy = (-0.5, 0.5), c215 = the GI texture's (w, h, 1 / w, 1 / h).)
//   Without the z/w copy, the plain tex2D(s13, G.xy / G.w).
//   and the combine reads indirect' instead. Everything after it (other light, fog) is unchanged, so
//   the bounce light is fogged exactly like the game's ambient light. A shader with no GI texture
//   bound samples black and renders exactly as before.
// Both: the SSGI code first, then the AO capture of the game's own indirect term (still in its
//   register: SSGI's sum goes to G), then the combine reading G. So oC2 never holds the bounce
//   light. T reuses Q and S the albedo copy (both dead by then), so both parts need 3 fresh temps
//   (4 with the normal). Where the shader's highest temp leaves too few above it, temps it no longer
//   uses serve as well: the soft shadow filter's ten are dead by the combine.
// Nothing else in the shader changes.

#include "litshader.h"
#include "ao.h"
#include "ssgi/gi.h"
#include "sm3.h"
#include <stdio.h>

AoRewriteLayout g_aoLastLayout;
namespace ssgi
{
GiRewriteLayout g_giLastLayout;
}
using ssgi::GI_CONST;
using ssgi::GI_SAMPLER;

enum { T_AMB = 1, T_SH = 2, T_LIT = 4, T_DIR = 8 };
static const int REG_MISC = 17; // vPos (0), vFace (1)

namespace
{
struct Taint
{
	uint8_t r[32][4] = {};
	int ambLo = -1, ambHi = -1; // g_AmbientCube registers [lo, hi)
	int lmSampler = -1, shadowSampler = -1, cloudSampler = -1;
	struct
	{
		int lo = -1, hi = -1;
	} lights[5]; // registers holding a light's direction or colour, [lo, hi) each
	// Where T_LIT is set: which channel of the lit colour (0-2), + CH_NEG if negated.
	enum : uint8_t { CH_NEG = 4, CH_NONE = 0xFE, CH_MIXED = 0xFF };
	uint8_t ch[32][4];

	Taint() { memset(ch, CH_NONE, sizeof(ch)); }

	// The channel component k of a source reads, its modifier applied.
	uint8_t Channel(DWORD s, int k) const
	{
		if (!(Of(s, k) & T_LIT))
			return CH_NONE;
		const uint8_t c = ch[RegNum(s)][SwzComp(s, k)];
		return c == CH_MIXED || SrcMod(s) > 1 ? (uint8_t)CH_MIXED : SrcMod(s) ? (uint8_t)(c ^ CH_NEG) : c;
	}
	// A source reads the lit colour's red, green and blue as x, y, z (or minus the lit colour).
	bool ReadsLit(DWORD s, bool negated = false) const
	{
		for (int k = 0; k < 3; k++)
			if (Channel(s, k) != k + (negated ? CH_NEG : 0))
				return false;
		return true;
	}
	bool operator==(const Taint& o) const { return !memcmp(r, o.r, sizeof(r)) && !memcmp(ch, o.ch, sizeof(ch)); }

	// Either this or `o` holds, depending on a branch or a loop's rounds.
	void Merge(const Taint& o)
	{
		for (int n = 0; n < 32; n++)
			for (int k = 0; k < 4; k++)
			{
				r[n][k] |= o.r[n][k];
				if (ch[n][k] != o.ch[n][k])
					ch[n][k] = CH_MIXED;
			}
	}

	uint8_t Of(DWORD s, int k) const
	{
		int type = RegType(s), n = RegNum(s);
		if (type == REG_TEMP && n < 32)
			return r[n][SwzComp(s, k)];
		if (type == REG_CONST && n >= ambLo && n < ambHi)
			return T_AMB;
		if (type == REG_CONST)
			for (const auto& l : lights)
				if (n >= l.lo && n < l.hi)
					return T_DIR;
		return 0;
	}
	uint8_t Xyz(DWORD s) const { return Of(s, 0) | Of(s, 1) | Of(s, 2); }
	uint8_t All(DWORD s, int comps = 4) const
	{
		uint8_t t = 0;
		for (int k = 0; k < comps; k++)
			t |= Of(s, k);
		return t;
	}
};

// Taint of each destination component of an instruction.
void InstTaint(const Taint& t, const DWORD* code, const Inst& in, uint8_t res[4])
{
	const DWORD* p = &code[in.pos + 1];
	int nsrc = (int)in.len - 1;
	for (int k = 0; k < 4; k++)
		res[k] = 0;
	switch (in.op)
	{
	case OP_MOV: case OP_ADD: case OP_SUB: case OP_MAD: case OP_MUL: case OP_MIN: case OP_MAX: case OP_SLT: case OP_SGE:
	case OP_LRP: case OP_FRC: case OP_CMP: case OP_ABS: case OP_DSX: case OP_DSY:
		for (int k = 0; k < 4; k++)
			for (int s = 1; s <= nsrc; s++)
				res[k] |= t.Of(p[s], k);
		return;
	case OP_TEXLD: case OP_TEXLDL: case OP_TEXLDD:
	{
		// The fetched value doesn't scale with the coordinates, so they don't pass their taint on.
		uint8_t v = 0;
		int smp = nsrc >= 2 ? RegNum(p[2]) : -1;
		if (smp == t.lmSampler)
			v |= T_AMB;
		if (smp == t.shadowSampler || smp == t.cloudSampler)
			v |= T_SH;
		for (int k = 0; k < 4; k++)
			res[k] = v;
		return;
	}
	case OP_DP3: case OP_NRM: case OP_CRS:
	{
		uint8_t v = 0;
		for (int s = 1; s <= nsrc; s++)
			v |= t.All(p[s], 3);
		for (int k = 0; k < 4; k++)
			res[k] = v;
		return;
	}
	case OP_DP2ADD:
	{
		uint8_t v = t.All(p[1], 2) | t.All(p[2], 2) | t.Of(p[3], 0);
		for (int k = 0; k < 4; k++)
			res[k] = v;
		return;
	}
	default: // dp4, rcp, rsq, pow, exp, log, sincos, ...: every input feeds every output
	{
		uint8_t v = 0;
		for (int s = 1; s <= nsrc; s++)
			v |= t.All(p[s]);
		for (int k = 0; k < 4; k++)
			res[k] = v;
		return;
	}
	}
}

bool NegateSrc(DWORD s, DWORD& out)
{
	int mod = SrcMod(s), neg;
	switch (mod)
	{
	case 0x0: neg = 0x1; break;
	case 0x1: neg = 0x0; break;
	case 0xB: neg = 0xC; break; // abs -> -abs
	case 0xC: neg = 0xB; break;
	default: return false;
	}
	out = (s & ~0x0F000000u) | ((DWORD)neg << 24);
	return true;
}

// The three components a destination mask writes, in order (.yzw: 1, 2, 3); false for any other number.
bool Lanes(int mask, int lane[3])
{
	int n = 0;
	for (int k = 0; k < 4; k++)
		if (mask & (1 << k))
		{
			if (n == 3)
				return false;
			lane[n++] = k;
		}
	return n == 3;
}

// A source of an instruction writing those components, swizzled to read the same as x, y, z.
DWORD ToXyz(DWORD src, const int lane[3])
{
	if (lane[2] == 2)
		return src; // .xyz itself
	const int c = SwzComp(src, lane[2]);
	return (src & ~0x00FF0000u) | ((DWORD)Swz(SwzComp(src, lane[0]), SwzComp(src, lane[1]), c, c) << 16);
}

// And back: the swizzle that gives those components a register's x, y, z.
int FromXyz(const int lane[3])
{
	if (lane[2] == 2)
		return kIdentity;
	int c[4] = {};
	for (int k = 0; k < 3; k++)
		c[lane[k]] = k;
	return Swz(c[0], c[1], c[2], c[3]);
}

bool IdentityXyz(DWORD s) { return SwzComp(s, 0) == 0 && SwzComp(s, 1) == 1 && SwzComp(s, 2) == 2; }

// A source register still holds the value instruction `from` read from it when `to` runs. `from`
// itself counts: "mul r1, r1, r4" leaves neither factor's worth of r1 behind.
bool StillHolds(const DWORD* code, const std::vector<Inst>& insts, DWORD src, size_t from, size_t to)
{
	if (RegType(src) != REG_TEMP)
		return RegType(src) == REG_INPUT || RegType(src) == REG_CONST;
	int mask = 0;
	for (int k = 0; k < 3; k++)
		mask |= 1 << SwzComp(src, k);
	for (size_t k = from; k < to; k++)
		if (WritesTemp(code, insts[k], RegNum(src), mask))
			return false;
	return true;
}

// What the analysis found. The source tokens are as the instruction reads them, but swizzled so that
// x, y, z are red, green and blue whichever components the instruction writes (ToXyz).
struct Lighting
{
	size_t combI = 0, finalI = 0; // indices into insts
	int form = -1;                // ssgi::GI_FORM_*
	int lane[3] = { 0, 1, 2 };    // the components of its destination the combine writes the lit colour to
	int addSrc = 0;               // forms SUN_ALBEDO / ADD: the combine source (1..3) holding the indirect light
	DWORD indirect[2] = {};       // the indirect term: one source, or the two factors of a product
	DWORD ambSrc = 0;             // its source carrying the ambient light (zeroing it removes the indirect term)
	DWORD sun[2] = {};            // the shadowed sun term, likewise
	DWORD sunSrc = 0;             // its source carrying the shadow (zeroing it removes the sun term)
	DWORD fogSrc = 0;             // the fog factor at the final instruction (0: no fog)
	bool fogNegatable = true;     // it can be negated with a source modifier (AO needs -fog)
	bool noSun = false;           // no sun shadow in the shader: `sun` is the other light (for the albedo), not to be captured
	size_t writerI = 0;           // form AMB_ONLY: the instruction that finishes the indirect light
	bool litSaturated = false;    // _sat on the lit colour from the combine to the final (AO can't use it)
	bool albedoFound = false;
	std::string albedoWhy;
	DWORD albedo = 0;   // source token, as read by instruction albedoI
	size_t albedoI = 0; // the combine, or an earlier product the albedo is read from
	bool albedoCopy = false; // its register changes before the combine: copy it at albedoI
};

// Finds the albedo (see the top) once the combine is known.
struct AlbedoFinder
{
	const DWORD* code;
	const std::vector<Inst>& insts;
	const std::vector<Taint>& history; // taints before each instruction
	const std::vector<int>& depthAt;   // how many branches and loops it is in

	// A colour read by instruction `at` as source token `src`.
	struct Factor
	{
		DWORD src;
		size_t at;
	};

	static bool Scalar(DWORD s) { return SwzComp(s, 0) == SwzComp(s, 1) && SwzComp(s, 1) == SwzComp(s, 2); }

	// `src`, a source of the instruction that wrote the register `use` reads, swizzled as what reaches
	// x, y, z (w) of `use`.
	static DWORD Seen(DWORD src, DWORD use)
	{
		int c[4];
		for (int k = 0; k < 4; k++)
			c[k] = SwzComp(src, SwzComp(use, k));
		return (src & ~0x00FF0000u) | ((DWORD)Swz(c[0], c[1], c[2], c[3]) << 16);
	}

	// The instruction outside any branch or loop that wrote all of x, y, z that `use` reads at
	// instruction `at`, or -1: written in parts, in a branch or loop (it may not have run), or never.
	int Writer(DWORD use, size_t at) const
	{
		if (RegType(use) != REG_TEMP)
			return -1;
		int mask = 0;
		for (int k = 0; k < 3; k++)
			mask |= 1 << SwzComp(use, k);
		for (size_t j = at; j-- > 0;)
			if (WritesTemp(code, insts[j], RegNum(use), mask))
				return depthAt[j] == 0 && (DstMask(code[insts[j].pos + 1]) & mask) == mask ? (int)j : -1;
		return -1;
	}

	// Two sources read the same registers with nothing writing them in between: the same value.
	bool Same(const Factor& a, const Factor& b) const
	{
		if (RegType(a.src) != RegType(b.src) || RegNum(a.src) != RegNum(b.src) || SrcMod(a.src) != SrcMod(b.src))
			return false;
		for (int k = 0; k < 3; k++)
			if (SwzComp(a.src, k) != SwzComp(b.src, k))
				return false;
		return a.at <= b.at ? StillHolds(code, insts, a.src, a.at, b.at) : StillHolds(code, insts, b.src, b.at, a.at);
	}

	// `alb` is the colour the ambient light's factor `amb` is made of: the same value, or that value
	// times scalars (the vertex AO).
	bool MakesUp(const Factor& alb, Factor amb) const
	{
		for (int n = 0; n < 6; n++)
		{
			if (Same(alb, amb))
				return true;
			const int j = SrcMod(amb.src) ? -1 : Writer(amb.src, amb.at);
			if (j < 0)
				return false;
			const DWORD* q = &code[insts[j].pos + 1];
			DWORD next;
			if (insts[j].op == OP_MOV)
				next = Seen(q[1], amb.src);
			else if (insts[j].op == OP_MUL && Scalar(Seen(q[1], amb.src)) != Scalar(Seen(q[2], amb.src)))
				next = Seen(Scalar(Seen(q[1], amb.src)) ? q[2] : q[1], amb.src);
			else
				return false;
			amb = { next, (size_t)j };
		}
		return false;
	}

	// The plain colours multiplied into a * b, both read by instruction `at`.
	void ProductColours(DWORD a, DWORD b, size_t at, int depth, std::vector<Factor>& out) const
	{
		const bool plainA = history[at].Xyz(a) == 0, plainB = history[at].Xyz(b) == 0;
		if (plainA != plainB)
		{
			const DWORD s = plainA ? a : b;
			if (!Scalar(s) && SrcMod(s) == 0)
				out.push_back({ s, at });
		}
		if (!plainA)
			LightColours(a, at, depth, out);
		if (!plainB)
			LightColours(b, at, depth, out);
	}

	// The same for the products summed up in a light term, `use` as read by instruction `at`.
	void LightColours(DWORD use, size_t at, int depth, std::vector<Factor>& out) const
	{
		const int j = depth > 8 || SrcMod(use) || history[at].Xyz(use) == 0 ? -1 : Writer(use, at);
		if (j < 0)
			return;
		const DWORD* q = &code[insts[j].pos + 1];
		switch (insts[j].op)
		{
		case OP_MOV:
			LightColours(Seen(q[1], use), j, depth + 1, out);
			break;
		case OP_ADD:
			LightColours(Seen(q[1], use), j, depth + 1, out);
			LightColours(Seen(q[2], use), j, depth + 1, out);
			break;
		case OP_MAD:
			LightColours(Seen(q[3], use), j, depth + 1, out);
			ProductColours(Seen(q[1], use), Seen(q[2], use), j, depth + 1, out);
			break;
		case OP_MUL:
			ProductColours(Seen(q[1], use), Seen(q[2], use), j, depth + 1, out);
			break;
		}
	}

	// The top-level "ambient x plain colour" products before the combine, the last one first.
	void AmbientColours(size_t combI, std::vector<Factor>& out) const
	{
		for (size_t j = combI; j-- > 0;)
		{
			const Inst& in = insts[j];
			if (depthAt[j] != 0 || in.op != OP_MUL)
				continue;
			const DWORD d = code[in.pos + 1];
			int lane[3] = { 0, 1, 2 }; // (all four components: a colour and its alpha)
			if (RegType(d) != REG_TEMP || (DstMask(d) != 0xF && !Lanes(DstMask(d), lane)))
				continue;
			const DWORD a = ToXyz(code[in.pos + 2], lane), b = ToXyz(code[in.pos + 3], lane);
			const uint8_t t1 = history[j].Xyz(a), t2 = history[j].Xyz(b);
			DWORD alb;
			if ((t1 & ~T_DIR) == T_AMB && t2 == 0)
				alb = b;
			else if ((t2 & ~T_DIR) == T_AMB && t1 == 0)
				alb = a;
			else
				continue;
			if (Scalar(alb) || SrcMod(alb))
				continue; // a scalar (vertex AO, a blend weight): not the colour
			out.push_back({ alb, j });
		}
	}

	void Find(Lighting& f) const
	{
		std::vector<Factor> sun, amb;
		AmbientColours(f.combI, amb);
		f.albedoFound = false;
		auto take = [&](const Factor& a) {
			f.albedo = a.src;
			f.albedoI = a.at;
			f.albedoCopy = !StillHolds(code, insts, a.src, a.at, f.combI);
			f.albedoFound = true;
		};
		if (f.form == ssgi::GI_FORM_AMB_ONLY)
		{
			// No other light to compare with: the ambient light's own factor, best one that needs no copy.
			for (const Factor& a : amb)
				if (StillHolds(code, insts, a.src, a.at, f.combI))
					return take(a);
			if (!amb.empty())
				return take(amb[0]);
			f.albedoWhy = "albedo not traceable";
			return;
		}
		if (f.form == ssgi::GI_FORM_AMB_PRODUCT)
		{
			// mad lit, a, b, sun with a * b = the indirect light: the last ambient product there is.
			const bool a = history[f.combI].Xyz(f.indirect[0]) == 0;
			const DWORD plain = f.indirect[a ? 0 : 1];
			if (a != (history[f.combI].Xyz(f.indirect[1]) == 0) && !Scalar(plain))
				return take({ plain, f.combI });
		}
		else if (f.form == ssgi::GI_FORM_SUN_ALBEDO)
			ProductColours(f.sun[0], f.sun[1], f.combI, 0, sun);
		else
			LightColours(f.sun[0], f.combI, 0, sun);
		// The sun's colour factor that the ambient light has too, best one that needs no copy.
		const Factor* found = nullptr;
		for (const Factor& s : sun)
			for (const Factor& a : amb)
				if (MakesUp(s, a) && (!found || (!StillHolds(code, insts, found->src, found->at, f.combI) && StillHolds(code, insts, s.src, s.at, f.combI))))
					found = &s;
		if (found)
			return take(*found);
		// Else the ambient light's own factor: never tainted, at worst a little dark (vertex AO).
		if (!amb.empty())
			return take(amb[0]);
		// No ambient product here (its light may come from the vertex shader): the sun's colour, if
		// there is only one. With several, one is the specular colour, and no bounce beats a wrong one.
		if (sun.size() == 1)
			return take(sun[0]);
		f.albedoWhy = sun.empty() ? "albedo not traceable" : "albedo not separable from the specular colour";
	}
};

// The final instruction (`finalI`) of a shader whose only light is the indirect one (see the top):
//     mad oC0.xyz, fog, (fogColour - indirect), indirect      or      mov oC0.xyz, indirect
bool AmbientOnlyFinal(const DWORD* code, const std::vector<Inst>& insts, const std::vector<int>& depthAt, const Taint& t, size_t finalI,
	Lighting& f)
{
	const Inst& in = insts[finalI];
	const DWORD* p = &code[in.pos + 1];
	if ((DstMask(p[0]) & (X | Y | Z)) != (X | Y | Z) || (in.op != OP_MAD && in.op != OP_MOV))
		return false;
	const DWORD ind = in.op == OP_MAD ? p[3] : p[1];
	if (RegType(ind) != REG_TEMP || SrcMod(ind) || !IdentityXyz(ind) || t.Xyz(ind) != T_AMB)
		return false;
	// The last instruction outside branches and loops before `to` that writes these components, all at once.
	auto writer = [&](int reg, int mask, size_t to) {
		for (size_t j = to; j-- > 0;)
			if (WritesTemp(code, insts[j], reg, mask))
				return depthAt[j] == 0 && (DstMask(code[insts[j].pos + 1]) & mask) == mask ? (int)j : -1;
		return -1;
	};
	int reader = (int)finalI;
	f.fogSrc = 0;
	if (in.op == OP_MAD)
	{
		const DWORD diff = p[2];
		if (RegType(diff) != REG_TEMP || SrcMod(diff))
			return false;
		int mask = 0;
		for (int k = 0; k < 3; k++)
			mask |= 1 << SwzComp(diff, k);
		reader = writer(RegNum(diff), mask, finalI);
		if (reader < 0 || insts[reader].op != OP_ADD || !StillHolds(code, insts, ind, reader, finalI))
			return false;
		const DWORD* q = &code[insts[reader].pos + 1];
		bool isDiff = false;
		for (int s = 1; s <= 2; s++)
		{
			bool ok = RegType(q[s]) == REG_TEMP && RegNum(q[s]) == RegNum(ind) && SrcMod(q[s]) == 1 && RegType(q[3 - s]) == REG_CONST;
			for (int k = 0; k < 3; k++)
				ok = ok && SwzComp(q[s], SwzComp(diff, k)) == k;
			isDiff |= ok;
		}
		if (!isDiff)
			return false;
		DWORD neg;
		f.fogSrc = p[1];
		f.fogNegatable = NegateSrc(p[1], neg);
	}
	const int w = writer(RegNum(ind), X | Y | Z, reader);
	if (w < 0)
		return false;
	f.writerI = w;
	f.combI = reader;
	f.finalI = finalI;
	f.form = ssgi::GI_FORM_AMB_ONLY;
	f.addSrc = 0;
	f.indirect[0] = f.ambSrc = ind;
	f.indirect[1] = 0;
	f.litSaturated = (p[0] & 0x00100000u) != 0;
	return true;
}

// Finds the combine, the final instruction and the albedo. Returns false (with `why`) if the
// combine and final aren't there; the fog's and albedo's own problems are reported in `f`.
bool AnalyseLighting(const DWORD* code, const std::vector<Inst>& insts, const core::ConstantTable& vars, Lighting& f, std::string& why)
{
	Taint t;
	if (const core::ShaderConstant* v = vars.Find("g_AmbientCube", core::RS_FLOAT4))
	{
		t.ambLo = v->reg;
		t.ambHi = v->reg + v->count;
	}
	if (const core::ShaderConstant* v = vars.Find("g_WorldLightMapSampler", core::RS_SAMPLER))
		t.lmSampler = v->reg;
	if (const core::ShaderConstant* v = vars.Find("g_ShadowSampler", core::RS_SAMPLER))
		t.shadowSampler = v->reg;
	if (const core::ShaderConstant* v = vars.Find("g_CloudShadowSampler", core::RS_SAMPLER))
		t.cloudSampler = v->reg;
	int light = 0;
	for (const char* name : { "g_ShadowedDirect", "g_SunDirection", "g_SunColor", "g_OmniLights" })
	{
		if (const core::ShaderConstant* v = vars.Find(name, core::RS_FLOAT4))
		{
			t.lights[light].lo = v->reg;
			t.lights[light].hi = v->reg + v->count;
		}
		light++;
	}
	if (t.ambLo < 0 && t.lmSampler < 0)
	{
		why = "no ambient light inputs";
		return false;
	}
	f.noSun = t.shadowSampler < 0;
	if (f.noSun)
		if (const core::ShaderConstant* v = vars.Find("g_SpotLights", core::RS_FLOAT4))
		{
			t.lights[light].lo = v->reg;
			t.lights[light].hi = v->reg + v->count;
		}
	bool haveComb = false, haveFinal = false;
	// if / else / endif: either branch may run, so taints are merged at the endif. rep / endrep: what
	// a round leaves behind is what the next one starts with, so the body is gone through again until
	// that adds nothing (taints only ever grow), and the loop may not run at all. Our insertion points
	// must be outside both. Loops with a counter register (loop / aL), breaks, subroutines and
	// predication aren't handled (none in the game's lit shaders).
	struct Block
	{
		Taint before, thenEnd;
		bool inElse = false;
		bool loop = false;
		size_t start = 0; // the rep
	};
	std::vector<Block> blocks;
	// Taints of every instruction's sources at the point it runs, and how many blocks it is in, for
	// tracing the albedo back.
	std::vector<Taint> history(insts.size());
	std::vector<int> depthAt(insts.size());
	for (size_t i = 0; i < insts.size(); i++)
	{
		const Inst& in = insts[i];
		history[i] = t;
		depthAt[i] = (int)blocks.size();
		if (in.predicated)
		{
			why = "loop counter, break, subroutine or predication";
			return false;
		}
		if (in.op == OP_IF || in.op == OP_IFC || in.op == OP_REP)
		{
			blocks.push_back(Block());
			blocks.back().before = t;
			blocks.back().loop = in.op == OP_REP;
			blocks.back().start = i;
			continue;
		}
		if (in.op == OP_ELSE || in.op == OP_ENDIF || in.op == OP_ENDREP)
		{
			if (blocks.empty() || blocks.back().loop != (in.op == OP_ENDREP))
			{
				why = "unbalanced if or rep";
				return false;
			}
			Block& b = blocks.back();
			if (in.op == OP_ELSE)
			{
				b.thenEnd = t;
				b.inElse = true;
				t = b.before;
				continue;
			}
			if (in.op == OP_ENDREP)
			{
				t.Merge(b.before);
				if (!(t == b.before))
				{
					b.before = t;
					i = b.start; // once more from the instruction after the rep
					continue;
				}
			}
			else
				t.Merge(b.inElse ? b.thenEnd : b.before);
			blocks.pop_back();
			continue;
		}
		if (IsFlowControl(in.op))
		{
			why = "loop counter, break, subroutine or predication";
			return false;
		}
		if (!WritesDst(in))
			continue;
		const DWORD* p = &code[in.pos + 1];
		DWORD d = p[0];
		int nsrc = (int)in.len - 1;
		uint8_t res[4], ch[4];
		memset(ch, Taint::CH_NONE, sizeof(ch));
		InstTaint(t, code, in, res);
		int lane[3];

		if (!haveComb && blocks.empty() && (in.op == OP_MAD || in.op == OP_ADD) && RegType(d) == REG_TEMP &&
			Lanes(DstMask(d), lane))
		{
			// Taint of the components actually read for red, green and blue (sources may be swizzled).
			// mad lit, sun, shadow, indirect / mad lit, indirect, factor, shadowedSun /
			// add lit, shadowedSun, indirect (either order)
			const int nIn = in.op == OP_MAD ? 3 : 2;
			uint8_t st[3] = {};
			for (int s = 0; s < nIn; s++)
				for (int k = 0; k < 3; k++)
					st[s] |= t.Of(p[1 + s], lane[k]);
			// (without a sun shadow: any other light)
			auto sunOnly = [&](uint8_t v) { return ((v & T_SH) || f.noSun) && !(v & (T_AMB | T_LIT)); };
			auto ambOnly = [](uint8_t v) { return (v & T_AMB) && !(v & (T_SH | T_LIT)); };
			int form = -1;
			if (in.op == OP_MAD && sunOnly(st[0] | st[1]) && ambOnly(st[2]) && SrcMod(p[3]) == 0)
			{
				form = ssgi::GI_FORM_SUN_ALBEDO;
				f.addSrc = 3;
				f.indirect[0] = f.ambSrc = ToXyz(p[3], lane);
				f.indirect[1] = 0;
				f.sun[0] = ToXyz(p[1], lane);
				f.sun[1] = ToXyz(p[2], lane);
				f.sunSrc = f.sun[(st[0] & T_SH) ? 0 : 1];
			}
			else if (in.op == OP_MAD && ambOnly(st[0] | st[1]) && sunOnly(st[2]) && !SrcMod(p[1]) && !SrcMod(p[2]))
			{
				form = ssgi::GI_FORM_AMB_PRODUCT;
				f.addSrc = 0;
				f.indirect[0] = ToXyz(p[1], lane);
				f.indirect[1] = ToXyz(p[2], lane);
				f.ambSrc = f.indirect[(st[0] & T_AMB) ? 0 : 1];
				f.sun[0] = f.sunSrc = ToXyz(p[3], lane);
				f.sun[1] = 0;
			}
			else if (in.op == OP_ADD && ((sunOnly(st[0]) && ambOnly(st[1]) && SrcMod(p[2]) == 0) || (sunOnly(st[1]) && ambOnly(st[0]) && SrcMod(p[1]) == 0)))
			{
				form = ssgi::GI_FORM_ADD;
				f.addSrc = sunOnly(st[0]) ? 2 : 1;
				f.indirect[0] = f.ambSrc = ToXyz(p[f.addSrc], lane);
				f.indirect[1] = 0;
				f.sun[0] = f.sunSrc = ToXyz(p[3 - f.addSrc], lane);
				f.sun[1] = 0;
			}
			if (form >= 0)
			{
				haveComb = true;
				f.combI = i;
				f.form = form;
				if (f.noSun)
					f.sunSrc = 0;
				f.litSaturated = (d & 0x00100000u) != 0;
				for (int k = 0; k < 3; k++)
				{
					f.lane[k] = lane[k];
					res[lane[k]] |= T_LIT;
					ch[lane[k]] = (uint8_t)k;
				}
			}
		}
		else if (!haveComb && f.noSun && RegType(d) == REG_COLOROUT && RegNum(d) == 0 && (DstMask(d) & (X | Y | Z)))
		{
			if (!blocks.empty() || !AmbientOnlyFinal(code, insts, depthAt, t, i, f))
			{
				why = "indirect light not found (no sun shadow)";
				return false;
			}
			haveComb = haveFinal = true;
		}
		else if (haveComb)
		{
			// Which sources carry the lit colour?
			int litSrc = 0, litMask = 0;
			for (int s = 1; s <= nsrc; s++)
			{
				uint8_t v = 0;
				for (int k = 0; k < 4; k++)
					if (DstMask(d) & (1 << k))
					{
						v |= t.Of(p[s], k);
						const uint8_t c = t.Channel(p[s], k);
						if (c != Taint::CH_NONE)
							ch[k] = ch[k] == Taint::CH_NONE ? c : (uint8_t)Taint::CH_MIXED;
					}
				if (v & T_LIT)
				{
					litSrc++;
					litMask |= 1 << s;
				}
			}
			// A clamp on the way to the final colour (_sat) can leave less in the scene than the light
			// AO captured, and the composite would then take the scene colour below zero.
			if (litSrc && !haveFinal && (d & 0x00100000u))
				f.litSaturated = true;
			bool toColour0 = RegType(d) == REG_COLOROUT && RegNum(d) == 0 && (DstMask(d) & (X | Y | Z));
			if (toColour0)
			{
				if (!blocks.empty())
				{
					why = "final colour written inside a branch or loop";
					return false;
				}
				if (haveFinal)
				{
					why = "oC0 written twice";
					return false;
				}
				if (!litSrc)
				{
					why = "final colour doesn't use the lit colour";
					return false;
				}
				if ((DstMask(d) & (X | Y | Z)) != (X | Y | Z))
				{
					why = "final colour written in parts";
					return false;
				}
				if (in.op == OP_MAD && litMask == ((1 << 2) | (1 << 3)) && t.ReadsLit(p[3]) && t.ReadsLit(p[2], true))
				{
					DWORD neg;
					f.fogSrc = p[1]; // oC0 = lit + fog * (fogColour - lit)
					f.fogNegatable = NegateSrc(p[1], neg);
				}
				else if ((in.op == OP_MOV && litMask == 2 && t.ReadsLit(p[1])) || (in.op == OP_MAD && litMask == 8 && t.ReadsLit(p[3])) ||
						 (in.op == OP_ADD && litSrc == 1 && t.ReadsLit(p[litMask == 2 ? 1 : 2])))
					f.fogSrc = 0; // no fog: added terms only
				else
				{
					why = "final colour not recognised";
					return false;
				}
				haveFinal = true;
				f.finalI = i;
			}
			else if (litSrc)
			{
				// Between combine and final the lit colour may only have things added to it (so what
				// is captured or added at the combine reaches the final colour unscaled).
				bool ok = (in.op == OP_MOV && litSrc == 1) || (in.op == OP_ADD && litSrc == 1) || (in.op == OP_MAD && litMask == 8);
				if (!ok)
				{
					why = "lit colour is scaled after the indirect light is added";
					return false;
				}
			}
		}
		if (RegType(d) == REG_TEMP && RegNum(d) < 32)
			for (int k = 0; k < 4; k++)
				if (DstMask(d) & (1 << k))
				{
					t.r[RegNum(d)][k] = res[k];
					t.ch[RegNum(d)][k] = ch[k];
				}
	}
	if (!blocks.empty())
	{
		why = "unbalanced if or rep";
		return false;
	}
	if (!haveComb)
	{
		why = f.noSun ? "indirect light not found (no sun shadow)" : "sun + indirect light not found";
		return false;
	}
	if (!haveFinal)
	{
		why = "final colour not found";
		return false;
	}
	AlbedoFinder{ code, insts, history, depthAt }.Find(f);
	return true;
}

// The shading normal (see the top): the token index of "mul sq.xyz, N, N" and its source N.
bool FindNormal(const DWORD* code, const std::vector<Inst>& insts, const core::ConstantTable& vars, size_t combI, size_t& normalI,
	DWORD& normalSrc)
{
	const core::ShaderConstant* amb = vars.Find("g_AmbientCube", core::RS_FLOAT4);
	if (!amb)
		return false;
	const int lo = amb->reg, hi = amb->reg + amb->count;
	auto isCube = [&](DWORD t) { return RegType(t) == REG_CONST && !Relative(t) && RegNum(t) >= lo && RegNum(t) < hi; };
	// Straight-line neighbourhood of an instruction: no flow control or branch boundary in between.
	auto plain = [&](const Inst& in) {
		return !(IsFlowControl(in.op) || in.op == OP_IF || in.op == OP_IFC || in.op == OP_ELSE || in.op == OP_ENDIF || in.predicated);
	};
	int found = 0, depth = 0;
	for (size_t j = 0; j < combI; j++)
	{
		const Inst& in = insts[j];
		if (in.op == OP_IF || in.op == OP_IFC || in.op == OP_REP || in.op == OP_LOOP)
			depth++;
		else if (in.op == OP_ENDIF || in.op == OP_ENDREP || in.op == OP_ENDLOOP)
			depth--;
		if (depth != 0 || in.op != OP_MUL || in.predicated || in.len != 3)
			continue;
		const DWORD* p = &code[in.pos + 1];
		// The squares may be in any three components (mul sq.yzw, N.xxyz, N.xxyz).
		int lane[3] = { 0, 1, 2 };
		if ((DstMask(p[0]) & (X | Y | Z)) != (X | Y | Z) && !Lanes(DstMask(p[0]), lane))
			continue;
		const int sqMask = 1 << lane[0] | 1 << lane[1] | 1 << lane[2];
		const DWORD n = ToXyz(p[1], lane);
		if (RegType(p[0]) != REG_TEMP || p[2] != p[1] || RegType(n) != REG_TEMP ||
			Relative(n) || SrcMod(n) != 0 || !IdentityXyz(n) || (p[0] & 0x00F00000u))
			continue;
		const int sq = RegNum(p[0]), nReg = RegNum(n);
		// Every square weighs a g_AmbientCube face, read before the squares are overwritten.
		int weighed = 0;
		for (size_t k = j + 1; k < insts.size() && plain(insts[k]); k++)
		{
			const Inst& u = insts[k];
			const DWORD* q = &code[u.pos + 1];
			if ((u.op == OP_MUL || u.op == OP_MAD) && u.len >= 3)
				for (int s = 1; s <= 2; s++)
				{
					DWORD a = q[s], b = q[3 - s];
					if (RegType(a) == REG_TEMP && RegNum(a) == sq && !Relative(a) && SrcMod(a) == 0 && isCube(b) &&
						SwzComp(a, 0) == SwzComp(a, 1) && SwzComp(a, 1) == SwzComp(a, 2) && SwzComp(a, 2) == SwzComp(a, 3))
						for (int k = 0; k < 3; k++)
							if (SwzComp(a, 0) == lane[k])
								weighed |= 1 << k;
				}
			if (WritesTemp(code, u, sq, sqMask))
				break;
		}
		if (weighed != 7)
			continue;
		// The same value of N sign-tested by a cmp: back to the instruction that wrote it, and on to
		// the next that writes it (none after j if the square is done in place).
		bool signs = false;
		auto signTest = [&](const Inst& u) {
			const DWORD* q = &code[u.pos + 1];
			return u.op == OP_CMP && RegType(q[1]) == REG_TEMP && RegNum(q[1]) == nReg && !Relative(q[1]) && IdentityXyz(q[1]) &&
				(SrcMod(q[1]) == 0 || SrcMod(q[1]) == 1);
		};
		for (size_t k = j; k-- > 0 && !signs && plain(insts[k]);)
		{
			if (WritesTemp(code, insts[k], nReg, X | Y | Z))
				break;
			signs = signTest(insts[k]);
		}
		if (!WritesTemp(code, in, nReg, X | Y | Z))
			for (size_t k = j + 1; k < insts.size() && !signs && plain(insts[k]); k++)
			{
				signs = signTest(insts[k]);
				if (WritesTemp(code, insts[k], nReg, X | Y | Z))
					break;
			}
		if (!signs)
			continue;
		found++;
		normalI = j;
		normalSrc = n;
	}
	return found == 1;
}

// The instructions computing oC1.x (the z/w target): the write itself and at most one temp it reads,
// computed from inputs and constants only. Returns false if they're more involved.
bool FindDepthSlice(const DWORD* code, const std::vector<Inst>& insts, size_t& writeI, size_t& defI, bool& haveDef)
{
	haveDef = false;
	int depth = 0;
	bool found = false;
	for (size_t i = 0; i < insts.size(); i++)
	{
		const Inst& in = insts[i];
		if (in.op == OP_IF || in.op == OP_IFC || in.op == OP_REP || in.op == OP_LOOP)
			depth++;
		else if (in.op == OP_ENDIF || in.op == OP_ENDREP || in.op == OP_ENDLOOP)
			depth--;
		if (!WritesDst(in))
			continue;
		DWORD d = code[in.pos + 1];
		if (RegType(d) == REG_COLOROUT && RegNum(d) == 1 && (DstMask(d) & X))
		{
			if (depth != 0 || in.predicated)
				return false;
			writeI = i;
			found = true; // the last one counts
		}
	}
	if (!found)
		return false;
	const Inst& W = insts[writeI];
	if (W.op == OP_TEXLD || W.op == OP_TEXLDL || W.op == OP_TEXLDD)
		return false;
	int temps = 0, tempReg = -1, tempComp = -1;
	for (size_t s = 2; s <= W.len; s++)
	{
		DWORD t = code[W.pos + s];
		int type = RegType(t);
		if (Relative(t))
			return false;
		if (type == REG_TEMP)
		{
			if (temps++ && (RegNum(t) != tempReg || SwzComp(t, 0) != tempComp))
				return false;
			tempReg = RegNum(t);
			tempComp = SwzComp(t, 0);
		}
		else if (type != REG_INPUT && type != REG_CONST)
			return false;
	}
	if (!temps)
		return true;
	// The last writer of that temp component before the write, with nothing but straight-line code between.
	for (size_t j = writeI; j-- > 0;)
	{
		const Inst& in = insts[j];
		if (IsFlowControl(in.op) || in.op == OP_IF || in.op == OP_IFC || in.op == OP_ELSE || in.op == OP_ENDIF || in.predicated)
			return false;
		if (!WritesTemp(code, in, tempReg, 1 << tempComp))
			continue;
		if (in.op == OP_TEXLD || in.op == OP_TEXLDL || in.op == OP_TEXLDD)
			return false;
		for (size_t s = 2; s <= in.len; s++)
		{
			DWORD t = code[in.pos + s];
			if (Relative(t) || (RegType(t) != REG_INPUT && RegType(t) != REG_CONST))
				return false;
		}
		defI = j;
		haveDef = true;
		return true;
	}
	return false;
}

DWORD WithDst(DWORD orig, int type, int num, int mask)
{
	// Keeps the result modifier (_sat) and shift bits of the original destination.
	return (orig & 0x0FF00000u) | Dst(type, num, mask);
}

DWORD Renamed(DWORD src, int fromReg, int toReg)
{
	if (RegType(src) != REG_TEMP || RegNum(src) != fromReg)
		return src;
	return (src & ~0x7FFu) | (DWORD)toReg;
}

// The highest constant register at or below `top` that is free (not used, not reserved), or -1.
int FreeConst(const bool used[256], int top, int reserveLo = -1, int reserveHi = -1, int reserve2 = -1)
{
	for (int r = top; r >= 0; r--)
		if (!used[r] && !(r >= reserveLo && r <= reserveHi) && r != reserve2)
			return r;
	return -1;
}
} // namespace

bool Lit_RewritePS(const DWORD* code, LitParts parts, std::vector<DWORD>& result, LitRewriteResult& r)
{
	r = LitRewriteResult();
	// Zero outputs only: no analysis, no temps, no SSGI; the same path as an unmatched AO shader.
	// aoZero: the same AO outputs, with SSGI's part where it applies.
	const bool zeroOnly = parts.zeroOnly;
	const bool aoZero = zeroOnly || parts.aoZero;
	if (zeroOnly)
		parts.gi = false;
	if (aoZero)
		parts.ao = true;
	if (parts.gi)
		ssgi::g_giLastLayout = ssgi::GiRewriteLayout();
	bool ao = parts.ao, gi = parts.gi;
	auto failBoth = [&](const char* aoWhy, const char* giWhy) {
		r.aoWhy = aoWhy;
		r.giWhy = giWhy;
		return false;
	};
	std::vector<Inst> insts;
	size_t endPos = 0;
	if (!code || !Parse(code, insts, endPos))
		return failBoth("not ps_3_0", "not ps_3_0");
	bool writesOC1 = false, writesOC2 = false, hasVPos = false;
	for (const Inst& in : insts)
	{
		if (WritesDst(in) && RegType(code[in.pos + 1]) == REG_COLOROUT)
		{
			int n = RegNum(code[in.pos + 1]);
			writesOC1 |= n == 1;
			writesOC2 |= n >= 2;
		}
		if (in.op == OP_DCL && in.len == 2)
		{
			DWORD reg = code[in.pos + 2];
			if (RegType(reg) == REG_SAMPLER && RegNum(reg) == GI_SAMPLER && gi)
			{
				gi = false;
				r.giWhy = "sampler s13 already used";
			}
			if (RegType(reg) == REG_MISC && RegNum(reg) == 0)
			{
				if ((DstMask(reg) & (X | Y)) != (X | Y) && gi)
				{
					gi = false;
					r.giWhy = "vPos declared without .xy";
				}
				hasVPos = true;
			}
		}
	}
	if (!writesOC1)
		return failBoth("single render target", "not an opaque pass shader");
	if (writesOC2 && ao)
	{
		ao = false;
		r.aoWhy = "already writes oC2";
	}
	if (!ao && !gi)
		return false;
	core::ConstantTable vars;
	core::ReadConstantTable(code, vars);
	int maxTemp;
	bool constUsed[256];
	if (!RegisterUsage(code, insts, vars, maxTemp, constUsed))
		return failBoth("relative constant addressing", "relative constant addressing");
	for (int c = ssgi::GI_TEXEL_CONST; c < GI_CONST + ssgi::GI_CONSTS && gi; c++)
		if (constUsed[c])
		{
			gi = false;
			r.giWhy = "constants c215-c219 already used";
		}

	Lighting L;
	std::string why;
	const bool found = (gi || (ao && !aoZero)) && AnalyseLighting(code, insts, vars, L, why);
	bool aoMatched = ao && !aoZero && found && L.fogNegatable && !L.litSaturated;
	if (ao && !aoMatched)
		r.aoWhy = aoZero ? "zero outputs asked for" : !found ? why : !L.fogNegatable ? "unusual fog factor" : "lit colour saturated";
	if (gi && !(found && L.albedoFound))
	{
		gi = false;
		r.giWhy = !found ? why : L.albedoWhy;
	}

	// Constants: AO's highest free one at or below c223 (clear of SSGI's c215-c219), SSGI's below c215.
	const int Ka = ao ? FreeConst(constUsed, 223, gi ? ssgi::GI_TEXEL_CONST : -1, gi ? GI_CONST + ssgi::GI_CONSTS - 1 : -1) : -1;
	if (ao && Ka < 0)
	{
		ao = aoMatched = false;
		r.aoWhy = "no free constant register";
	}
	const int Kg = gi ? FreeConst(constUsed, ssgi::GI_TEXEL_CONST - 1, -1, -1, Ka) : -1;
	if (gi && Kg < 0)
	{
		gi = false;
		r.giWhy = "no free constant register";
	}

	// Temps. SSGI: G, Q, A (the albedo copy, if needed). AO alone: T, S. Both: T reuses Q (dead after
	// the reprojection) and S takes A's place (dead after the bounce light is added), so 3.
	// They come from above the shader's highest temp. With fewer than 4 there, temps the shader is done
	// with are taken first (dead at the combine, outside any loop, so nothing goes back to them), and
	// the ones above are left for what is needed early: the albedo copy and the normal.
	const bool tight = maxTemp + 4 > 31;
	int lastUse[32]; // the last instruction naming each temp
	for (int n = 0; n < 32; n++)
		lastUse[n] = -1;
	for (size_t i = 0; tight && i < insts.size(); i++)
		if (insts[i].op != OP_COMMENT && insts[i].op != OP_DCL && insts[i].op != OP_DEF && insts[i].op != OP_DEFI && insts[i].op != OP_DEFB)
			for (size_t p = 1; p <= insts[i].len; p++)
			{
				const DWORD t = code[insts[i].pos + p];
				if ((t & 0x80000000u) && RegType(t) == REG_TEMP && RegNum(t) < 32)
					lastUse[RegNum(t)] = (int)i;
			}
	if (tight && gi && !L.albedoCopy && RegType(L.albedo) == REG_TEMP)
		lastUse[RegNum(L.albedo)] = (int)insts.size(); // SSGI reads it at the combine
	int next = maxTemp + 1;
	auto freeTemp = [&](size_t from) { // free from instruction `from` to the end; -1: none
		for (int n = 0; tight && n <= maxTemp; n++)
			if (lastUse[n] < (int)from)
			{
				lastUse[n] = (int)insts.size();
				return n;
			}
		return next < 32 ? next++ : -1;
	};
	int G = -1, Q = -1, A = -1, T = -1, S = -1;
	if (gi)
	{
		G = freeTemp(L.combI);
		Q = freeTemp(L.combI);
		A = L.albedoCopy ? freeTemp(L.albedoI) : -1;
	}
	if (aoMatched) // the zero outputs need no temps (and the shader may have none left)
	{
		T = gi ? Q : freeTemp(L.combI);
		S = A >= 0 ? A : freeTemp(L.combI);
	}
	if (gi && (G < 0 || Q < 0 || (L.albedoCopy && A < 0) || (aoMatched && S < 0)))
	{
		gi = false; // keep AO, the shader's first job in this plugin, with the temps SSGI had
		r.giWhy = "no free temp register";
		if (aoMatched)
		{
			T = G;
			S = Q;
		}
	}
	if (aoMatched && (T < 0 || S < 0))
	{
		// Too few temps for the light: the outputs as zero instead (only Ka), never left unwritten.
		aoMatched = false;
		T = S = -1;
		r.aoWhy = "no free temp register";
	}
	if (!ao && !gi)
		return false;
	// The shading normal, with the AO outputs that carry it.
	size_t normalI = 0;
	DWORD normalSrc = 0;
	bool normal = aoMatched && FindNormal(code, insts, vars, L.combI, normalI, normalSrc);
	const int N = normal ? freeTemp(normalI) : -1;
	normal = N >= 0;
	r.normal = normal;

	size_t writeI = 0, defI = 0;
	bool haveDef = false;
	// Its sources are inputs and constants, so the copy can run before the combine.
	const bool depthExact = gi && FindDepthSlice(code, insts, writeI, defI, haveDef);
	// Kh = (-0.5, 0.5, 0, 0) for the edge texels and the still texel; without a free register, straight
	// to the last level.
	const int Kh = depthExact ? FreeConst(constUsed, Kg - 1, -1, -1, Ka) : -1;

	std::vector<DWORD> out;
	out.reserve(endPos + 96);
	Emitter e{ out };
	const size_t firstReal = FirstRealInstruction(insts, endPos);
	out.insert(out.end(), code, code + firstReal);
	size_t cursor = firstReal;
	bool normalDue = normal; // "mov rN.xyz, N" still to insert before the square
	auto copyTo = [&](size_t pos) {
		const size_t at = insts[normalI].pos;
		if (normalDue && at >= cursor && at <= pos)
		{
			out.insert(out.end(), code + cursor, code + at);
			cursor = at;
			e.I(OP_MOV, { Dst(REG_TEMP, N, X | Y | Z), normalSrc });
			normalDue = false;
		}
		out.insert(out.end(), code + cursor, code + pos);
		cursor = pos;
	};

	// Declarations: SSGI's vPos, GI sampler and Kg; AO's Ka.
	if (gi)
	{
		if (!hasVPos)
			e.I(OP_DCL, { 0x80000000u, Dst(REG_MISC, 0, X | Y) });
		e.I(OP_DCL, { 0x90000000u, Dst(REG_SAMPLER, GI_SAMPLER, 0xF) });
		e.I(OP_DEF, { Dst(REG_CONST, Kg, 0xF), FloatBits(1.0f), FloatBits(0.0f), FloatBits(ssgi::kGiDepthTolerance),
		                 FloatBits((float)(ssgi::GI_LEVELS - 1)) });
		if (Kh >= 0)
			e.I(OP_DEF, { Dst(REG_CONST, Kh, 0xF), FloatBits(-0.5f), FloatBits(0.5f), FloatBits(0.0f), FloatBits(0.0f) });
	}
	if (ao)
		e.I(OP_DEF, { Dst(REG_CONST, Ka, 0xF), FloatBits(0.0f), FloatBits(1.0f), FloatBits(2.0f), FloatBits(1.0f / 1048576.0f) });

	if (ao && !aoMatched)
	{
		// oC2 = oC3 = 0, after the declarations (they must come first).
		size_t at = firstReal;
		for (const Inst& in : insts)
		{
			if (in.pos < firstReal || in.op == OP_COMMENT || in.op == OP_DCL || in.op == OP_DEF || in.op == OP_DEFI || in.op == OP_DEFB)
				continue;
			at = in.pos;
			break;
		}
		copyTo(at);
		e.I(OP_MOV, { Dst(REG_COLOROUT, 2, 0xF), Src(REG_CONST, Ka, Rep(0)) });
		e.I(OP_MOV, { Dst(REG_COLOROUT, 3, 0xF), Src(REG_CONST, Ka, Rep(0)) });
	}

	// AO: the indirect and sun terms into T and S, read from the combine's sources.
	auto captureAo = [&](bool indirect, bool sun) {
		const DWORD* terms[2] = { L.indirect, L.sun };
		const int regs[2] = { T, S };
		for (int k = 0; k < 2; k++)
		{
			if (!(k == 0 ? indirect : sun))
				continue;
			if (k == 1 && L.noSun)
			{
				e.I(OP_MOV, { Dst(REG_TEMP, S, X | Y | Z), Src(REG_CONST, Ka, Rep(0)) });
				continue;
			}
			if (terms[k][1])
				e.I(OP_MUL, { Dst(REG_TEMP, regs[k], X | Y | Z), terms[k][0], terms[k][1] });
			else
				e.I(OP_MOV, { Dst(REG_TEMP, regs[k], X | Y | Z), terms[k][0] });
		}
	};

	if (aoMatched || gi)
	{
		const Inst& C = insts[L.combI];
		const DWORD* cp = &code[C.pos + 1];
		const size_t combLen = 1 + C.len;
		DWORD albedo = L.albedo;
		if (gi && L.albedoCopy)
		{
			// The albedo register changes before the combine: keep a copy from where it is read.
			copyTo(insts[L.albedoI].pos);
			e.I(OP_MOV, { Dst(REG_TEMP, A, X | Y | Z), L.albedo });
			albedo = Src(REG_TEMP, A, kIdentity);
		}
		copyTo(C.pos);
		if (!gi)
			captureAo(true, true); // the combine follows unchanged
		else
		{
			// Q.x = z / w
			if (depthExact)
			{
				const Inst& Wr = insts[writeI];
				int fromReg = -1;
				if (haveDef)
				{
					const Inst& D = insts[defI];
					fromReg = RegNum(code[D.pos + 1]);
					std::vector<DWORD> inst(code + D.pos, code + D.pos + 1 + D.len);
					inst[1] = WithDst(inst[1], REG_TEMP, G, DstMask(inst[1]));
					out.insert(out.end(), inst.begin(), inst.end());
				}
				std::vector<DWORD> inst(code + Wr.pos, code + Wr.pos + 1 + Wr.len);
				inst[1] = WithDst(inst[1], REG_TEMP, Q, X);
				for (size_t s = 2; s < inst.size(); s++)
					inst[s] = Renamed(inst[s], fromReg, G);
				out.insert(out.end(), inst.begin(), inst.end());
			}
			else
				e.I(OP_MOV, { Dst(REG_TEMP, Q, X), Src(REG_CONST, Kg, Rep(0)) }); // far away: rotation-only reprojection
			e.I(OP_MOV, { Dst(REG_TEMP, Q, Y | Z), Src(REG_MISC, 0, Swz(0, 0, 1, 1)) });
			e.I(OP_MOV, { Dst(REG_TEMP, Q, W), Src(REG_CONST, Kg, Rep(0)) });
			e.I(OP_DP4, { Dst(REG_TEMP, G, X), Src(REG_TEMP, Q, kIdentity), Src(REG_CONST, GI_CONST + 0, kIdentity) });
			e.I(OP_DP4, { Dst(REG_TEMP, G, Y), Src(REG_TEMP, Q, kIdentity), Src(REG_CONST, GI_CONST + 1, kIdentity) });
			e.I(OP_DP4, { Dst(REG_TEMP, G, W), Src(REG_TEMP, Q, kIdentity), Src(REG_CONST, GI_CONST + 2, kIdentity) });
			if (depthExact)
				e.I(OP_DP4, { Dst(REG_TEMP, Q, Y), Src(REG_TEMP, Q, kIdentity), Src(REG_CONST, GI_CONST + 3, kIdentity) });
			e.I(OP_RCP, { Dst(REG_TEMP, G, W), Src(REG_TEMP, G, Rep(3)) });
			e.I(OP_MUL, { Dst(REG_TEMP, G, X | Y), Src(REG_TEMP, G, kIdentity), Src(REG_TEMP, G, Rep(3)) });
			if (depthExact)
			{
				// The depth check (see the top): the texel, or the last level where it shows another surface.
				const DWORD qw = Src(REG_TEMP, Q, Rep(3));
				const DWORD gSrc = Src(REG_TEMP, G, kIdentity), qSrc = Src(REG_TEMP, Q, kIdentity);
				const DWORD gXy = Dst(REG_TEMP, G, X | Y), qXy = Dst(REG_TEMP, Q, X | Y);
				auto readChecked = [&]() {
					e.I(OP_TEXLDL, { Dst(REG_TEMP, Q, 0xF), gSrc, Src(REG_SAMPLER, GI_SAMPLER, kIdentity) });
					e.I(OP_MAD, { Dst(REG_TEMP, Q, W), qw, Src(REG_TEMP, G, Rep(2)), Src(REG_CONST, Kg, Rep(0), true) });
					e.I(OP_ADD, { Dst(REG_TEMP, Q, W), (qw & ~0x0F000000u) | (0xBu << 24), Src(REG_CONST, Kg, Rep(2), true) });
				};
				e.I(OP_MUL, { Dst(REG_TEMP, G, Z), Src(REG_TEMP, Q, Rep(1)), Src(REG_TEMP, G, Rep(3)) });
				e.I(OP_MOV, { Dst(REG_TEMP, G, W), Src(REG_CONST, Kg, Rep(1)) });
				readChecked();
				// Everything else only where that shows another surface (a real branch: hardly any pixel).
				e.I(OP_IFC | CMP_GE, { qw, Src(REG_CONST, Kg, Rep(1)) });
				if (Kh >= 0)
				{
					// The footprint's corner texels (see the top).
					const DWORD size = Src(REG_CONST, ssgi::GI_TEXEL_CONST, kIdentity);
					// Not one mad: D3D9's validator rejects an instruction reading two different
					// constant registers (c215 and Kh), and every rewritten shader with it.
					e.I(OP_MUL, { qXy, gSrc, size });
					e.I(OP_ADD, { qXy, qSrc, Src(REG_CONST, Kh, Rep(0)) });
					e.I(OP_FRC, { qXy, qSrc });
					e.I(OP_MAD, { gXy, qSrc, Src(REG_CONST, ssgi::GI_TEXEL_CONST, Swz(2, 3, 2, 3), true), gSrc });
					readChecked();
					e.I(OP_ADD, { qXy, gSrc, Src(REG_CONST, ssgi::GI_TEXEL_CONST, Swz(2, 3, 2, 3)) });
					e.I(OP_CMP, { gXy, qw, qSrc, gSrc });
					readChecked();
					// The still texel (see the top): the half-res texel under this pixel, at its centre,
					// (floor(vPos / 2) + 0.5) / size. vPos is a whole number, so floor(vPos / 2) + 0.5 =
					// vPos / 2 + frac(vPos / 2 + 0.5).
					const DWORD vpos = Src(REG_MISC, 0, Swz(0, 1, 0, 1));
					const DWORD half = Src(REG_CONST, Kh, Rep(1));
					e.I(OP_MAD, { qXy, vpos, half, half });
					e.I(OP_FRC, { qXy, qSrc });
					e.I(OP_MAD, { qXy, vpos, half, qSrc });
					e.I(OP_MUL, { qXy, qSrc, Src(REG_CONST, ssgi::GI_TEXEL_CONST, Swz(2, 3, 2, 3)) });
					e.I(OP_CMP, { gXy, qw, qSrc, gSrc });
					readChecked();
				}
				e.I(OP_MOV, { Dst(REG_TEMP, G, W), Src(REG_CONST, Kg, Rep(3)) });
				e.I(OP_TEXLDL, { Dst(REG_TEMP, G, 0xF), Src(REG_TEMP, G, kIdentity), Src(REG_SAMPLER, GI_SAMPLER, kIdentity) });
				e.I(OP_CMP, { Dst(REG_TEMP, Q, X | Y | Z), qw, Src(REG_TEMP, G, kIdentity), qSrc });
				e.I(OP_ENDIF, {});
				e.I(OP_MOV, { Dst(REG_TEMP, G, X | Y | Z), qSrc });
			}
			else
				e.I(OP_TEXLD, { Dst(REG_TEMP, G, 0xF), Src(REG_TEMP, G, kIdentity), Src(REG_SAMPLER, GI_SAMPLER, kIdentity) });
			if (L.form == ssgi::GI_FORM_AMB_PRODUCT)
			{
				// lit = a * b + sun  ->  P = a * b ; G = albedo * G + P ; lit = G + sun
				// (with AO, P is T, the baked indirect light AO keeps; else Q)
				const int P = aoMatched ? T : Q;
				e.I(OP_MUL, { Dst(REG_TEMP, P, X | Y | Z), L.indirect[0], L.indirect[1] });
				e.I(OP_MAD, { Dst(REG_TEMP, aoMatched ? G : Q, X | Y | Z), albedo, Src(REG_TEMP, G, kIdentity), Src(REG_TEMP, P, kIdentity) });
				if (aoMatched)
					captureAo(false, true);
				e.I(OP_ADD, { cp[0], Src(REG_TEMP, aoMatched ? G : Q, FromXyz(L.lane)), cp[3] });
			}
			else
			{
				// indirect' = albedo * G + indirect, read by the combine in place of indirect. AO's
				// capture comes after it: the game's indirect term is still in its own register.
				const DWORD ind = L.indirect[0];
				if (RegType(albedo) != REG_TEMP && RegType(ind) == RegType(albedo) && RegNum(ind) != RegNum(albedo))
				{
					// Not one mad: it would read two different constant registers (rejected, as above).
					e.I(OP_MUL, { Dst(REG_TEMP, G, X | Y | Z), albedo, Src(REG_TEMP, G, kIdentity) });
					e.I(OP_ADD, { Dst(REG_TEMP, G, X | Y | Z), Src(REG_TEMP, G, kIdentity), ind });
				}
				else
					e.I(OP_MAD, { Dst(REG_TEMP, G, X | Y | Z), albedo, Src(REG_TEMP, G, kIdentity), ind });
				if (aoMatched)
					captureAo(true, true);
				if (L.form == ssgi::GI_FORM_AMB_ONLY)
					// Nothing to add it in: into the indirect light's own register, which the final reads twice.
					e.I(OP_MOV, { Dst(REG_TEMP, RegNum(ind), X | Y | Z), Src(REG_TEMP, G, kIdentity) });
				else
				{
					std::vector<DWORD> inst(code + C.pos, code + C.pos + combLen);
					inst[1 + L.addSrc] = Src(REG_TEMP, G, FromXyz(L.lane));
					out.insert(out.end(), inst.begin(), inst.end());
				}
			}
			if (L.form != ssgi::GI_FORM_AMB_ONLY)
				cursor = C.pos + combLen;
		}
	}

	if (aoMatched)
	{
		copyTo(insts[L.finalI].pos);
		const int regs[2] = { T, S };
		for (int k = 0; k < 2; k++)
		{
			const int R = regs[k];
			if (L.fogSrc)
			{
				DWORD negFog = 0;
				NegateSrc(L.fogSrc, negFog);
				e.I(OP_MAD, { Dst(REG_TEMP, R, X | Y | Z), Src(REG_TEMP, R, kIdentity), negFog, Src(REG_TEMP, R, kIdentity) });
			}
			if (!normal)
				e.I(OP_MOV, { Dst(REG_TEMP, R, W), Src(REG_CONST, Ka, Rep(0)) });
		}
		if (normal)
		{
			// rT.w, rS.w = octahedral N + 2 (see the top); rN.w is scratch.
			auto mod = [](DWORD src, int m) { return (src & ~0x0F000000u) | ((DWORD)m << 24); };
			const DWORD nXyz = Src(REG_TEMP, N, kIdentity), one = Src(REG_CONST, Ka, Rep(1)), minusOne = Src(REG_CONST, Ka, Rep(1), true);
			auto n = [&](int c) { return Src(REG_TEMP, N, Rep(c)); };
			const DWORD tw = Dst(REG_TEMP, T, W), sw = Dst(REG_TEMP, S, W), nw = Dst(REG_TEMP, N, W);
			const DWORD tW = Src(REG_TEMP, T, Rep(3)), sW = Src(REG_TEMP, S, Rep(3)), nW = n(3);
			e.I(OP_DP3, { nw, mod(nXyz, 0xB), one });                             // |x| + |y| + |z|
			e.I(OP_MAX, { nw, nW, Src(REG_CONST, Ka, Rep(3)) });                  // (a zero normal stays finite)
			e.I(OP_RCP, { nw, nW });
			e.I(OP_MUL, { Dst(REG_TEMP, N, X | Y | Z), nXyz, nW });               // p
			e.I(OP_CMP, { tw, n(0), one, minusOne });                             // sign(p.x)
			e.I(OP_ADD, { sw, mod(n(1), 0xC), one });                             // 1 - |p.y|
			e.I(OP_MUL, { tw, tW, sW });
			e.I(OP_CMP, { sw, n(1), one, minusOne });                             // sign(p.y)
			e.I(OP_ADD, { nw, mod(n(0), 0xC), one });                             // 1 - |p.x|
			e.I(OP_MUL, { sw, sW, nW });
			e.I(OP_CMP, { tw, n(2), n(0), tW });                                  // upper half: p, lower: folded
			e.I(OP_CMP, { sw, n(2), n(1), sW });
			e.I(OP_ADD, { tw, tW, Src(REG_CONST, Ka, Rep(2)) });
			e.I(OP_ADD, { sw, sW, Src(REG_CONST, Ka, Rep(2)) });
		}
		e.I(OP_MOV, { Dst(REG_COLOROUT, 2, 0xF), Src(REG_TEMP, T, kIdentity) });
		e.I(OP_MOV, { Dst(REG_COLOROUT, 3, 0xF), Src(REG_TEMP, S, kIdentity) });
	}
	copyTo(endPos + 1);

	if (ao)
	{
		if (aoMatched)
		{
			g_aoLastLayout.combineAt = insts[L.combI].pos;
			g_aoLastLayout.addend = L.ambSrc;
			g_aoLastLayout.sunSrc = L.sunSrc;
			g_aoLastLayout.finalAt = insts[L.finalI].pos;
		}
		g_aoLastLayout.matched = aoMatched;
		g_aoLastLayout.normal = normal;
		g_aoLastLayout.normalTemp = normal ? N : -1;
		g_aoLastLayout.normalAt = normal ? insts[normalI].pos : 0;
		g_aoLastLayout.normalSrc = normal ? normalSrc : 0;
		g_aoLastLayout.temp = T;
		g_aoLastLayout.sunTemp = S;
		g_aoLastLayout.constReg = Ka;
	}
	if (gi)
	{
		ssgi::GiRewriteLayout& g = ssgi::g_giLastLayout;
		g.form = L.form;
		g.combineAt = insts[L.form == ssgi::GI_FORM_AMB_ONLY ? L.writerI : L.combI].pos;
		g.albedo = L.albedo;
		g.albedoAt = insts[L.albedoI].pos;
		g.albedoCopied = L.albedoCopy;
		g.depthExact = depthExact;
		g.edgeTexels = Kh >= 0;
		g.temp = G;
		g.temp2 = Q;
		g.constReg = Kg;
	}
	r.ao = ao;
	r.aoMatched = aoMatched;
	r.gi = gi;
	result.swap(out);
	return true;
}

// ---- The single-part entry points ---------------------------------------------------------------

bool AO_RewritePS(const DWORD* code, std::vector<DWORD>& out, bool& matched, std::string& reason)
{
	LitParts p;
	p.ao = true;
	LitRewriteResult r;
	bool ok = Lit_RewritePS(code, p, out, r) && r.ao;
	matched = r.aoMatched;
	reason = r.aoWhy;
	return ok;
}

namespace ssgi
{
bool GI_RewritePS(const DWORD* code, std::vector<DWORD>& out, std::string& reason)
{
	LitParts p;
	p.gi = true;
	LitRewriteResult r;
	bool ok = Lit_RewritePS(code, p, out, r) && r.gi;
	reason = r.giWhy;
	return ok;
}
} // namespace ssgi
