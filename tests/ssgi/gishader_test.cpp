// Offline test for the SSGI shader rewrite, run against the game's real pixel shaders (.cso files
// exported by AC2ShadowOverhaul's F8 frame dump; default ../../re/shaders/dump):
//  1. D3DCompiler's disassembler accepts the rewritten bytecode;
//  2. with the GI texture black, every output is bit-identical to the original's;
//  3. with the GI texture = g, every output equals the original's with albedo x g added to the lit
//     colour at the combine (the interpreter injects it there), so fog etc. apply to it unchanged;
//  4. the GI texture is read once, at (Q . c216, Q . c217) / (Q . c218) with Q = (oC1.x, vPos, 1);
//     with the z/w copy, with coord.z = (Q . c219) / (Q . c218) (1 / the view z the texel should
//     hold), and its last level is read too and used instead when the texel's alpha isn't that z;
//     The albedo expected in all of this is not the rewriter's own choice (that would hide a wrong
//     one, as it did until 2026-12-22, when most shaders took N.L x sun colour x albedo): it is read
//     from the game's shader, at the instruction found by hand in its disassembly (kAlbedos);
//  3b. the bounce light must not depend on the sun: with the sun behind the surface (N.L = 0), black,
//     or changed, the albedo the rewrite reads is the same to the bit and 3. still holds;
//  3c. for any shader, known or not: the bounce light has the same colour as the shader's own response
//     to white ambient light (both are albedo x a grey factor);
//  5. at a silhouette (the filtered z matches neither side, issue #12): with the z/w copy, the texel
//     at either corner of the filter footprint whose z matches (read at its centre, from the GI
//     texture's size in c215), the last level only where neither does.
// Built with WITH_OVERHAUL (tests/run_tests.sh does, with src/softshadows.cpp and src/litshader.cpp):
//  - the same checks on the soft shadow + AO rewritten shaders (the AO outputs and the bounce light
//    as two separate rewrites, one on top of the other). The plugin never makes them that way: a
//    shader without the temp registers for two sets of ours on the soft shadows' may refuse the
//    second, counted at the end, but must take the merged rewrite below;
//  - the reverse order: the AO output must still be found on our code (and then includes the bounce);
//  - merged, as the plugin does it (Lit_RewritePS with both parts, on the soft shadow rewrite):
//    oC0 / oC1 bit-identical to the original with the GI texture black; oC2 = exactly the game's
//    baked indirect light x (1 - fog) (removing the ambient term at the combine removes exactly oC2
//    from the colour) and bit-identical whatever the GI texture holds; oC0 with GI = g equals the
//    original with albedo x g injected at the combine (the bounce light reaches the colour, fogged).
#include "interp.h"
#include <windows.h>

struct Blob
{
	struct
	{
		void* q;
		void* a;
		ULONG(__stdcall* Release)(void*);
		void*(__stdcall* Ptr)(void*);
		SIZE_T(__stdcall* Size)(void*);
	}* vt;
};
typedef HRESULT(WINAPI* PFN_Disasm)(const void*, SIZE_T, UINT, const char*, Blob**);
static PFN_Disasm g_disasm;

static bool Disassemble(const std::vector<DWORD>& code, std::string& text)
{
	Blob* b = nullptr;
	if (FAILED(g_disasm(code.data(), code.size() * 4, 0, nullptr, &b)) || !b)
		return false;
	text.assign((const char*)b->vt->Ptr(b), b->vt->Size(b));
	b->vt->Release(b);
	return true;
}

#ifdef WITH_OVERHAUL
#include "ao.h"
#include "litshader.h"
#include "softshadows.h"
bool SoftShadows_Rewrite(const DWORD* code, int width, std::vector<DWORD>& out, std::string& reason);
#endif

static uint32_t g_rng = 12345;
static float Rand() { return (g_rng = g_rng * 1664525u + 1013904223u) / 4294967296.0f; }
static bool Bad(float f) { return f != f || fabsf(f) > 1e30f; }

static Inputs RandomInputs()
{
	Inputs in;
	for (auto& v : in.v)
		for (float& f : v)
			f = Rand() * 2 - 1;
	for (auto& c : in.c)
		for (float& f : c)
			f = Rand() < 0.1f ? Rand() * 2 - 1 : Rand(); // some near zero, so branches go both ways
	for (auto& m : in.misc)
		for (float& f : m)
			f = floorf(Rand() * 100);
	for (bool& bb : in.b)
		bb = Rand() < 0.5f;
	for (int& rounds : in.i)
		rounds = (int)(Rand() * 5); // 0-4: the game's omni light loops
	in.texSeed = (uint32_t)(Rand() * 4e9);
	return in;
}

static bool Same(const Outputs& a, const Outputs& b, bool exact, float& worst)
{
	for (int t = 0; t < 4; t++)
	{
		if (a.written[t] != b.written[t])
			return false;
		if (!a.written[t])
			continue;
		for (int k = 0; k < 4; k++)
		{
			float x = a.oC[t][k], y = b.oC[t][k];
			if (exact ? memcmp(&x, &y, 4) != 0 : !(fabsf(x - y) <= 2e-5f * (1.0f + fabsf(x) + fabsf(y))))
			{
				worst = fmaxf(worst, fabsf(x - y));
				return false;
			}
		}
	}
	return true;
}

// The game's diffuse albedo in each shader of the dump, read from the disassemblies by hand: the temp
// register holding it (.xyz) before the instruction with this number (from 0, the "ps_3_0" line and
// comments not counted). `ao`: the bounce light also carries the baked vertex AO, v1.x, as those
// shaders' ambient light does: the sun's side is built in a branch there and can't be followed, so the
// ambient light's own factor is used.
struct KnownAlbedo
{
	const char* shader;
	int before, reg;
	bool ao;
};
static const KnownAlbedo kAlbedos[] = {
	{ "0EA4A4F6", 73, 2, false }, { "17FB9606", 140, 6, false }, { "204AE44E", 63, 0, true }, { "21CFAAA7", 121, 5, false },
	{ "22AC61C7", 57, 4, true }, { "34164E06", 63, 4, true }, { "35B955F2", 75, 3, true },
	{ "2EB40375", 131, 4, false }, { "43916A94", 46, 2, true }, { "44484DF3", 124, 5, false }, { "4F9556FA", 78, 2, false },
	{ "53C1FB49", 117, 3, false }, { "57893359", 139, 7, false }, { "664C4F0A", 136, 7, false }, { "66BAD1F5", 52, 2, true },
	{ "81DFCBE3", 103, 3, false }, { "95F1E246", 118, 4, false }, { "97FBB7F1", 47, 2, true }, { "A4B1E625", 119, 4, false },
	{ "A5192FCE", 60, 5, true }, { "A9938F1E", 139, 4, false }, { "B2D4230C", 58, 4, true }, { "B999F94F", 89, 3, false },
	{ "BBC28052", 116, 4, false }, { "C8879615", 96, 2, false }, { "C88DDBC9", 82, 3, false }, { "CB9D6368", 120, 2, false },
	{ "326EA771", 44, 2, true }, { "9F334CD4", 39, 0, true }, { "A5EF44E5", 49, 2, true }, { "F2C860BE", 50, 0, true },
	{ "D0590CEB", 122, 5, false }, { "D130E315", 131, 4, false }, { "E60CE93A", 117, 6, false }, { "EF96BECF", 127, 4, false },
};

// The shader as the game made it, for what must not come from the rewriter.
struct Game
{
	std::vector<DWORD> code;
	const KnownAlbedo* known = nullptr;
	int sunReg = -1, sunCount = 0, cubeReg = -1, cubeCount = 0, lmSampler = -1;

	Game(const std::vector<DWORD>& c, const char* name, const KnownAlbedo* given = nullptr) : code(c), known(given)
	{
		for (const KnownAlbedo& k : kAlbedos)
			if (name && !strncmp(k.shader, name, 8))
				known = &k;
		core::ConstantTable vars;
		core::ReadConstantTable(code.data(), vars);
		if (const core::ShaderConstant* v = vars.Find("g_ShadowedDirect", core::RS_FLOAT4))
			sunReg = v->reg, sunCount = v->count;
		if (const core::ShaderConstant* v = vars.Find("g_AmbientCube", core::RS_FLOAT4))
			cubeReg = v->reg, cubeCount = v->count;
		if (const core::ShaderConstant* v = vars.Find("g_WorldLightMapSampler", core::RS_SAMPLER))
			lmSampler = v->reg;
	}

	// Sets inj up to add the true albedo x gi at the combine. Without a known one, the rewriter's.
	bool InjectAlbedo(Inputs& inj, DWORD chosen, size_t chosenAt, std::string& err) const
	{
		if (!known)
		{
			inj.injectAlb = chosen;
			inj.captureAt = chosenAt;
			return true;
		}
		Inputs in = inj;
		in.injectAt = in.captureAt = 0;
		in.observeBefore = known->before;
		in.observeReg = known->reg;
		Outputs o;
		if (!Run(code, in, o, err))
			return false;
		inj.injectGiven = true;
		for (int k = 0; k < 3; k++)
			inj.injectValue[k] = o.observed[k] * (known->ao ? in.v[1][0] : 1.0f);
		return true;
	}

	// The same inputs under another sun: 0 behind the surface (N.L = 0), 1 black, 2 any other.
	void ChangeSun(Inputs& in, int how) const
	{
		for (int r = sunReg; r >= 0 && r < sunReg + sunCount; r++)
			for (int k = 0; k < 3; k++)
				if (how == 2)
					in.c[r][k] = Rand() * 3 - (r == sunReg + 1 ? 0 : 1.5f);
				else if (r == sunReg + how)
					in.c[r][k] = 0;
	}
};

struct Result
{
	bool rewritten = false, failed = false;
	int form = -1;
	bool depthExact = false;
	std::string text;
};

// Checks the GI rewrite of `code` (the game's shader, possibly rewritten by AC2ShadowOverhaul first).
static Result Check(const std::vector<DWORD>& code, const Game& game, std::vector<DWORD>* outCode = nullptr)
{
	Result R;
	std::vector<DWORD> out;
	std::string reason;
	if (!GI_RewritePS(code.data(), out, reason))
	{
		R.text = "unchanged (" + reason + ")";
		return R;
	}
	R.rewritten = true;
	GiRewriteLayout L = g_giLastLayout;
	R.form = L.form;
	R.depthExact = L.depthExact;
	if (outCode)
		*outCode = out;
	std::string text;
	if (!Disassemble(out, text) || text.find("error") != std::string::npos)
	{
		R.failed = true;
		R.text = "DISASSEMBLY FAILED";
		return R;
	}
	int trials = 0, blackBad = 0, giBad = 0, uvBad = 0, readsBad = 0, fallbackBad = 0, edgeTrials = 0, edgeBad = 0, stillBad = 0;
	int sunMoves = 0, sunBad = 0, darkTrials = 0, tintBad = 0, tintTrials = 0;
	float worst = 0;
	std::string err;
	for (int n = 0; n < 400 && trials < 150; n++)
	{
		Inputs in = RandomInputs();
		Outputs a, b;
		if (!Run(code, in, a, err))
		{
			R.failed = true;
			R.text = "interpreter: " + err;
			return R;
		}
		bool bad = a.killed;
		for (int t = 0; t < 4; t++)
			for (int k = 0; k < 4; k++)
				bad |= a.written[t] && Bad(a.oC[t][k]);
		if (bad)
			continue;
		trials++;
		// 2. black GI: nothing changes.
		if (!Run(out, in, b, err))
		{
			R.failed = true;
			R.text = "interpreter (rewritten): " + err;
			return R;
		}
		if (!Same(a, b, true, worst))
			blackBad++;
		if (b.giReads != (L.edgeTexels ? 4 : 1) || b.giCoarseReads != (L.depthExact ? 1 : 0))
			readsBad++;
		// 4. where the GI texture was read
		float q[4] = { L.depthExact ? a.oC[1][0] : 1.0f, in.misc[0][0], in.misc[0][1], 1.0f };
		float h[3];
		for (int r = 0; r < 3; r++)
			h[r] = q[0] * in.c[GI_CONST + r][0] + q[1] * in.c[GI_CONST + r][1] + q[2] * in.c[GI_CONST + r][2] + q[3] * in.c[GI_CONST + r][3];
		if (fabsf(h[2]) > 1e-2f)
			for (int k = 0; k < 2; k++)
			{
				float expect = h[k] / h[2], got = b.giUv[k];
				if (!(fabsf(expect - got) <= 1e-4f * (1.0f + fabsf(expect))))
					uvBad++;
			}
		if (L.depthExact && fabsf(h[2]) > 1e-2f)
		{
			const float* zr = in.c[GI_CONST + 3];
			float expect = (q[0] * zr[0] + q[1] * zr[1] + q[2] * zr[2] + q[3] * zr[3]) / h[2];
			if (!(fabsf(expect - b.giZ) <= 1e-4f * (1.0f + fabsf(expect))))
				uvBad++;
		}
		// 3. GI = g: the original with albedo x g added at the combine.
		Inputs g = in;
		for (int k = 0; k < 3; k++)
		{
			g.gi[k] = Rand() * 2;
			g.giCoarse[k] = Rand() * 2;
		}
		g.gi[3] = 1;
		g.giDepth = 1;
		Outputs gotG, expG;
		Inputs inj = g;
		inj.injectAt = L.combineAt;
		if (!game.InjectAlbedo(inj, L.albedo, L.albedoAt, err) || !Run(out, g, gotG, err) || !Run(code, inj, expG, err))
		{
			R.failed = true;
			R.text = "interpreter (GI): " + err;
			return R;
		}
		if (!Same(expG, gotG, false, worst))
			giBad++;
		// 3b. another sun: the same albedo, the same bounce light added.
		Inputs seen = in;
		seen.injectAlb = L.albedo;
		seen.captureAt = L.albedoAt;
		Outputs before, after;
		if (!Run(code, seen, before, err))
			return R.failed = true, R.text = "interpreter (albedo): " + err, R;
		for (int how = 0; how < 3 && game.sunReg >= 0; how++)
		{
			Inputs s = seen, sg = g, si = inj;
			game.ChangeSun(s, how);
			memcpy(sg.c, s.c, sizeof(s.c));
			memcpy(si.c, s.c, sizeof(s.c));
			Outputs none;
			if (!Run(code, s, after, err) || !Run(out, sg, gotG, err) || !Run(code, si, expG, err) || !Run(code, s, none, err))
				return R.failed = true, R.text = "interpreter (another sun): " + err, R;
			sunMoves += memcmp(before.captured, after.captured, 12) != 0;
			if (Bad(none.oC[0][0]) || Bad(none.oC[0][1]) || Bad(none.oC[0][2]))
				continue; // (a power of 0)
			sunBad += !Same(expG, gotG, false, worst);
			if (how == 0)
				for (int k = 0; k < 3; k++)
					if (fabsf(gotG.oC[0][k] - none.oC[0][k]) > 1e-3f)
					{
						darkTrials++; // bounce light seen on a surface facing away from the sun
						break;
					}
		}
		// 3c. the colour of the bounce light against the shader's own answer to ambient light.
		if (game.cubeReg >= 0)
		{
			Inputs lit = in, bounce = in;
			lit.lmSampler = game.lmSampler;
			lit.noLightmapColour = true;
			for (int r = game.cubeReg; r < game.cubeReg + game.cubeCount; r++)
				for (int k = 0; k < 4; k++)
					lit.c[r][k] = k < 3 ? 4.0f : 1.0f;
			Inputs dark = lit;
			for (int r = game.cubeReg; r < game.cubeReg + game.cubeCount; r++)
				memset(dark.c[r], 0, sizeof(dark.c[r]));
			for (int k = 0; k < 3; k++)
				bounce.gi[k] = bounce.giCoarse[k] = 4.0f;
			Outputs ol, od, ob;
			if (!Run(code, lit, ol, err) || !Run(code, dark, od, err) || !Run(out, bounce, ob, err))
				return R.failed = true, R.text = "interpreter (ambient): " + err, R;
			float x[3], y[3], lx = 0, ly = 0; // lx, ly: the largest, with its sign (the random vertex AO's)
			for (int k = 0; k < 3; k++)
			{
				x[k] = ol.oC[0][k] - od.oC[0][k];
				y[k] = ob.oC[0][k] - b.oC[0][k];
				lx = fabsf(x[k]) > fabsf(lx) ? x[k] : lx;
				ly = fabsf(y[k]) > fabsf(ly) ? y[k] : ly;
			}
			if (fabsf(lx) > 0.05f && fabsf(ly) > 0.05f) // (not all fog, not a black albedo)
			{
				tintTrials++;
				for (int k = 0; k < 3; k++)
					if (!(fabsf(x[k] / lx - y[k] / ly) < 2e-3f))
					{
						tintBad++;
						break;
					}
			}
		}
		// 5. the texel shows another surface: the last level's light instead (with the z/w copy).
		g.giDepth = 2;
		if (L.depthExact)
			memcpy(inj.gi, g.giCoarse, sizeof(inj.gi));
		if (!Run(out, g, gotG, err) || !Run(code, inj, expG, err))
		{
			R.failed = true;
			R.text = "interpreter (GI fallback): " + err;
			return R;
		}
		if (!Same(expG, gotG, false, worst))
			fallbackBad++;
		// 6. the reprojected texels show another surface, the still one (under the pixel) this one:
		// its light (the player moving with the camera, and what he just uncovered).
		if (L.edgeTexels)
		{
			Inputs st = g;
			st.giStillMatch = true;
			for (int k = 0; k < 3; k++)
				st.giStill[k] = Rand() * 2;
			Inputs ie = inj;
			memcpy(ie.gi, st.giStill, sizeof(ie.gi));
			if (!Run(out, st, gotG, err) || !Run(code, ie, expG, err))
			{
				R.failed = true;
				R.text = "interpreter (still texel): " + err;
				return R;
			}
			if (!Same(expG, gotG, false, worst))
				stillBad++;
		}
		// 5. a silhouette: near texels in some columns, far ones in the others, a blend between.
		if (L.edgeTexels)
		{
			Inputs e = g;
			const float size[4] = { 8, 4, 0.125f, 0.25f };
			memcpy(e.c[GI_TEXEL_CONST], size, sizeof(size));
			e.giTexels[0] = size[0];
			e.giTexels[1] = size[1];
			for (int k = 0; k < 3; k++)
				e.giFar[k] = Rand() * 2;
			Outputs first;
			if (!Run(out, e, first, err))
			{
				R.failed = true;
				R.text = "interpreter (silhouette): " + err;
				return R;
			}
			// The footprint: columns lx (its lower corner) and lx + 1. Not too close to a texel centre,
			// where float rounding may pick either.
			const float tx = first.giUv[0] * size[0] - 0.5f, ty = first.giUv[1] * size[1] - 0.5f;
			const float fx = tx - floorf(tx), fy = ty - floorf(ty);
			if (fabsf(tx) < 1000 && fabsf(ty) < 1000 && fx > 0.01f && fx < 0.99f && fy > 0.01f && fy < 0.99f)
			{
				edgeTrials++;
				const int lx = (int)floorf(tx);
				// near on the upper corner's side, on the lower's, on neither
				const int lo[3] = { lx + 1, lx - 100, lx + 2 }, hi[3] = { lx + 100, lx, lx + 100 };
				for (int s = 0; s < 3; s++)
				{
					e.giNearLo = lo[s];
					e.giNearHi = hi[s];
					// Neither corner near: the still texel (under the pixel, column floor(vPos.x / 2)) if
					// it is, else the last level.
					const int stillCol = (int)floorf(e.misc[0][0] * 0.5f);
					const bool stillNear = stillCol >= lo[s] && stillCol <= hi[s];
					Inputs ie = inj;
					memcpy(ie.gi, s < 2 || stillNear ? e.gi : e.giCoarse, sizeof(ie.gi));
					if (!Run(out, e, gotG, err) || !Run(code, ie, expG, err))
					{
						R.failed = true;
						R.text = "interpreter (silhouette): " + err;
						return R;
					}
					if (!Same(expG, gotG, false, worst))
						edgeBad++;
				}
			}
		}
	}
	if (L.edgeTexels && !edgeTrials)
		edgeBad++;
	const bool sunUntested = game.sunReg >= 0 && !darkTrials, tintUntested = game.cubeReg >= 0 && !tintTrials;
	char buf[512];
	static const char* forms[] = { "sun*albedo + indirect", "ambient*albedo + sun", "sun + indirect", "indirect only" };
	if (blackBad || giBad || uvBad || readsBad || fallbackBad || edgeBad || stillBad || sunMoves || sunBad || tintBad || sunUntested || tintUntested || !trials)
	{
		R.failed = true;
		snprintf(buf, sizeof(buf), "FAILED (%d trials: %d changed with black GI, %d wrong with GI (worst %g), %d wrong with the fallback, %d wrong uv, %d bad read counts, %d of %d wrong at a silhouette, %d wrong with the still texel; "
			"ALBEDO r%d: moved with the sun %d times, %d wrong under another sun, %d of %d of another colour than the ambient light's%s%s)",
			trials, blackBad, giBad, worst, fallbackBad, uvBad, readsBad, edgeBad, edgeTrials, stillBad, RegNum(L.albedo), sunMoves, sunBad, tintBad,
			tintTrials, sunUntested ? ", no bounce at N.L = 0" : "", game.known ? "" : ", NOT KNOWN BY HAND");
	}
	else
		snprintf(buf, sizeof(buf), "bounce light added (%s, albedo r%d%s%s, z/w %s), %d trials ok (%d at a silhouette, %d lit at N.L = 0, %d colours)",
			forms[L.form], RegNum(L.albedo), L.albedoCopied ? " copied early" : "", game.known ? "" : " NOT KNOWN BY HAND", L.depthExact ? (L.edgeTexels ? "copied, edge texels" : "copied") : "NOT FOUND (rotation-only reprojection)", trials,
			edgeTrials, darkTrials, tintTrials);
	R.text = buf;
	return R;
}

#ifdef WITH_OVERHAUL
static const char* const kNoTemps = "no free temp register";

// Their AO output on top of our code: must still be found, and oC2 (the indirect light AO darkens)
// must carry the bounce light: its change with GI = g must equal the colour's change.
static std::string CheckReverse(const std::vector<DWORD>& giCode, bool expectAo, bool& failed)
{
	failed = false;
	std::vector<DWORD> soft, ao;
	std::string why;
	const std::vector<DWORD>* base = &giCode;
	if (SoftShadows_Rewrite(giCode.data(), 3, soft, why))
	{
		soft.push_back(0);
		base = &soft;
	}
	bool matched = false;
	if (!AO_RewritePS(base->data(), ao, matched, why))
	{
		failed = expectAo;
		return "their AO rewrite refused: " + why;
	}
	if (matched != expectAo && why == kNoTemps)
		return "their AO has no temps left on ours (separate rewrites only)";
	if (matched != expectAo)
	{
		failed = true;
		return std::string("their AO match changed (") + (matched ? "now matched" : why) + ")";
	}
	if (!matched)
		return "their AO not matched (as without SSGI)";
	int trials = 0, bad = 0;
	std::string err;
	for (int n = 0; n < 300 && trials < 100; n++)
	{
		Inputs in = RandomInputs();
		Outputs z, g;
		if (!Run(ao, in, z, err))
		{
			failed = true;
			return "interpreter: " + err;
		}
		if (z.killed || Bad(z.oC[0][0]) || Bad(z.oC[2][0]))
			continue;
		Inputs ig = in;
		for (int k = 0; k < 3; k++)
			ig.gi[k] = Rand() * 2;
		ig.giDepth = 1;
		if (!Run(ao, ig, g, err))
		{
			failed = true;
			return "interpreter: " + err;
		}
		trials++;
		for (int k = 0; k < 3; k++)
		{
			float d0 = g.oC[0][k] - z.oC[0][k], d2 = g.oC[2][k] - z.oC[2][k];
			if (!(fabsf(d0 - d2) <= 2e-4f * (1.0f + fabsf(g.oC[0][k]) + fabsf(g.oC[2][k]))))
				bad++;
		}
	}
	if (bad || !trials)
	{
		failed = true;
		char buf[96];
		snprintf(buf, sizeof(buf), "their oC2 misses the bounce light in %d of %d trials", bad, trials);
		return buf;
	}
	return "their AO includes the bounce light";
}

// Merged, as the plugin creates the shaders: see the top.
static std::string CheckMerged(const std::vector<DWORD>& code, const Game& game, bool expectAo, bool& failed)
{
	failed = false;
	std::vector<DWORD> both;
	LitParts parts;
	parts.ao = parts.gi = true;
	LitRewriteResult res;
	if (!Lit_RewritePS(code.data(), parts, both, res) || !res.gi || res.ao != true || res.aoMatched != expectAo)
	{
		failed = true;
		return "merged: PARTS DIFFER (ao " + std::to_string(res.ao) + ", matched " + std::to_string(res.aoMatched) + ", gi " +
			std::to_string(res.gi) + ": " + res.aoWhy + " / " + res.giWhy + ")";
	}
	if (!expectAo)
		return "merged: bounce light, oC2 = 0 (as AO alone)";
	AoRewriteLayout LA = g_aoLastLayout;
	GiRewriteLayout LG = g_giLastLayout;
	std::string text;
	if (!Disassemble(both, text) || text.find("error") != std::string::npos)
	{
		failed = true;
		return "merged: DISASSEMBLY FAILED";
	}
	int trials = 0, baseBad = 0, termBad = 0, giMoves = 0, bounceBad = 0;
	float worst = 0;
	std::string err;
	for (int n = 0; n < 400 && trials < 120; n++)
	{
		Inputs in = RandomInputs();
		Outputs a, b;
		if (!Run(code, in, a, err) || !Run(both, in, b, err))
		{
			failed = true;
			return "merged: interpreter: " + err;
		}
		bool bad = a.killed;
		for (int t = 0; t < 2; t++)
			for (int k = 0; k < 4; k++)
				bad |= Bad(a.oC[t][k]);
		if (bad)
			continue;
		trials++;
		baseBad += memcmp(a.oC[0], b.oC[0], 16) != 0 || memcmp(a.oC[1], b.oC[1], 16) != 0 || !b.written[2] || !b.written[3];
		// oC2 = the baked indirect term's share of the colour
		Inputs cut = in;
		cut.zeroAt = LA.combineAt;
		cut.zeroSrc = LA.addend;
		Outputs zc;
		if (!Run(code, cut, zc, err))
		{
			failed = true;
			return "merged: interpreter: " + err;
		}
		for (int k = 0; k < 3; k++)
		{
			float expect = a.oC[0][k] - zc.oC[0][k], got = b.oC[2][k];
			if (!(fabsf(expect - got) <= 2e-4f * (1.0f + fabsf(a.oC[0][k]) + fabsf(got))))
			{
				termBad++;
				worst = fmaxf(worst, fabsf(expect - got));
			}
		}
		// with GI = g: oC2 unchanged, oC0 = the original with albedo x g injected at the combine
		Inputs g = in;
		for (int k = 0; k < 3; k++)
			g.gi[k] = Rand() * 2;
		g.gi[3] = 1;
		g.giDepth = 1;
		Inputs inj = g;
		inj.injectAt = LG.combineAt;
		if (n & 1)
		{
			// Half the time with the sun behind the surface, where only the bounce and ambient light it.
			game.ChangeSun(g, 0);
			game.ChangeSun(inj, 0);
			Inputs g0 = g; // (GI black: what oC2 and oC3 are under this sun)
			memset(g0.gi, 0, sizeof(g0.gi));
			g0.giDepth = 0;
			if (!Run(both, g0, b, err))
				return failed = true, "merged: interpreter: " + err;
		}
		Outputs bg, eg;
		if (!game.InjectAlbedo(inj, LG.albedo, LG.albedoAt, err) || !Run(both, g, bg, err) || !Run(code, inj, eg, err))
		{
			failed = true;
			return "merged: interpreter: " + err;
		}
		giMoves += memcmp(b.oC[2], bg.oC[2], 16) != 0 || memcmp(b.oC[3], bg.oC[3], 16) != 0;
		for (int k = 0; k < 3; k++)
			if (!(fabsf(eg.oC[0][k] - bg.oC[0][k]) <= 2e-5f * (1.0f + fabsf(eg.oC[0][k]) + fabsf(bg.oC[0][k]))))
			{
				bounceBad++;
				worst = fmaxf(worst, fabsf(eg.oC[0][k] - bg.oC[0][k]));
				break;
			}
	}
	char buf[200];
	if (baseBad || termBad || giMoves || bounceBad || !trials)
	{
		failed = true;
		snprintf(buf, sizeof(buf),
			"merged: FAILED (%d trials: %d changed oC0/oC1, %d oC2 not the baked indirect, %d oC2/oC3 moved with GI, %d bounce wrong; worst %g)",
			trials, baseBad, termBad, giMoves, bounceBad, worst);
		return buf;
	}
	snprintf(buf, sizeof(buf), "merged: oC2 = baked indirect only, bounce in oC0, temps r%d-r%d, %d trials ok", LG.temp,
		LA.sunTemp > LG.temp2 ? LA.sunTemp : LG.temp2, trials);
	return buf;
}
#endif

#ifdef WITH_OVERHAUL
// The shader with r0-r19 all in use from its start to its end: the soft shadow filters take r20-r29
// and leave the lighting rewrite two temps above them.
static std::vector<DWORD> Crowded(const std::vector<DWORD>& code)
{
	std::vector<Inst> insts;
	size_t end = 0;
	int maxTemp;
	bool constUsed[256];
	Parse(code.data(), insts, end);
	RegisterUsage(code.data(), insts, core::ConstantTable(), maxTemp, constUsed);
	std::vector<DWORD> first, last;
	for (int n = maxTemp + 1; n < 20; n++)
	{
		Emitter{ first }.I(OP_MOV, { Dst(REG_TEMP, n, 0xF), Src(REG_CONST, 128, kIdentity) });
		Emitter{ last }.I(OP_ADD, { Dst(REG_TEMP, 19, 0xF), Src(REG_TEMP, 19, kIdentity), Src(REG_TEMP, n, kIdentity) });
	}
	std::vector<DWORD> v = code;
	v.insert(v.begin() + end, last.begin(), last.end());
	for (const Inst& in : insts)
		if (in.op != OP_COMMENT && in.op != OP_DCL && in.op != OP_DEF && in.op != OP_DEFI && in.op != OP_DEFB)
		{
			v.insert(v.begin() + in.pos, first.begin(), first.end());
			break;
		}
	return v;
}
#endif

int main(int argc, char** argv)
{
	const char* dir = argc > 1 ? argv[1] : "../../re/shaders/dump";
	for (const char* dll : { "D3DCompiler_47.dll", "D3DCompiler_43.dll" })
		if (HMODULE m = LoadLibraryA(dll))
			if ((g_disasm = (PFN_Disasm)GetProcAddress(m, "D3DDisassemble")) != nullptr)
				break;
	if (!g_disasm)
	{
		printf("no D3DCompiler available\n");
		return 1;
	}
	char pattern[MAX_PATH];
	snprintf(pattern, sizeof(pattern), "%s\\*.cso", dir);
	WIN32_FIND_DATAA fd;
	HANDLE h = FindFirstFileA(pattern, &fd);
	if (h == INVALID_HANDLE_VALUE)
	{
		printf("no .cso files in %s\n", dir);
		return 1;
	}
	int shaders = 0, rewritten = 0, exact = 0, failures = 0, handChecked = 0, variants = 0, noRooms = 0, crowded = 0;
	do
	{
		char path[MAX_PATH];
		snprintf(path, sizeof(path), "%s\\%s", dir, fd.cFileName);
		FILE* f = fopen(path, "rb");
		std::vector<DWORD> code(fd.nFileSizeLow / 4 + 1, 0);
		fread(code.data(), 1, fd.nFileSizeLow, f);
		fclose(f);
		shaders++;
		std::vector<DWORD> giCode;
		const Game game(code, fd.cFileName);
		handChecked += game.known != nullptr;
		Result r = Check(code, game, &giCode);
		rewritten += r.rewritten;
		exact += r.rewritten && r.depthExact;
		bool fail = r.failed;
		std::string line = r.text;
#ifdef WITH_OVERHAUL
		// Their rewrites first (soft shadows width 3, then the AO output), then ours.
		std::vector<DWORD> soft, ao;
		std::string why;
		const std::vector<DWORD>* base = &code;
		if (SoftShadows_Rewrite(code.data(), 3, soft, why))
		{
			soft.push_back(0);
			base = &soft;
		}
		bool aoMatched = false;
		if (AO_RewritePS(base->data(), ao, aoMatched, why))
		{
			ao.push_back(0);
			base = &ao;
		}
		Result r2 = Check(*base, game);
		const bool noRoom = r.rewritten && !r2.rewritten && r2.text.find(kNoTemps) != std::string::npos;
		noRooms += noRoom;
		if ((r2.rewritten != r.rewritten && !noRoom) || r2.failed)
			fail = true;
		line += " | after theirs: " + (r2.rewritten == r.rewritten || noRoom ? r2.text : "MATCH DIFFERS: " + r2.text);
		if (r.rewritten)
		{
			// (Not without a sun shadow: AO alone would take the bounce light for one of the other lights
			// there. The plugin always makes both in one rewrite.)
			core::ConstantTable vars;
			core::ReadConstantTable(code.data(), vars);
			bool f3 = false;
			std::string rev = vars.Find("g_ShadowSampler", core::RS_SAMPLER) ? CheckReverse(giCode, aoMatched, f3) : "not checked (no sun shadow)";
			fail |= f3;
			line += " | theirs after ours: " + rev;
			bool fm;
			line += " | " + CheckMerged(soft.empty() ? code : soft, game, aoMatched, fm);
			fail |= fm;
			// ... and on the contact hardening shadows, which use the most temp registers.
			std::vector<DWORD> pcss;
			if (SoftShadows_RewritePcss(code.data(), SoftShadowsPcss(), pcss, why))
			{
				pcss.push_back(0);
				line += " | contact hardening, " + CheckMerged(pcss, game, aoMatched, fm);
				fail |= fm;
			}
			// ... and with few temps left above the shadow filter's: its own, dead by then, are reused.
			const std::vector<DWORD> full = Crowded(code);
			for (int hard = 0; hard < 2; hard++)
				if (hard ? SoftShadows_RewritePcss(full.data(), SoftShadowsPcss(), pcss, why) : SoftShadows_Rewrite(full.data(), 3, pcss, why))
				{
					pcss.push_back(0);
					line += std::string(" | crowded, ") + (hard ? "contact hardening, " : "") + CheckMerged(pcss, game, aoMatched, fm);
					LitParts both;
					both.ao = both.gi = true;
					LitRewriteResult now, before;
					std::vector<DWORD> lit;
					Lit_RewritePS(code.data(), both, lit, before);
					Lit_RewritePS(pcss.data(), both, lit, now);
					if (now.normal != before.normal)
						fm = true, line += " NORMAL LOST";
					fail |= fm;
					crowded++;
				}
		}
#endif
		failures += fail;
		printf("%.8s %s%s\n", fd.cFileName, fail ? "** " : "", line.c_str());
	} while (FindNextFileA(h, &fd));
	FindClose(h);
	printf("\n");
	for (const Variant& v : Variants(dir))
	{
		const KnownAlbedo known = { "", v.before, v.reg, v.ao };
		Game game(v.code, nullptr, v.reg >= 0 ? &known : nullptr);
		if (v.reg < 0)
			game.cubeReg = -1; // its ambient light isn't multiplied by the albedo
		Result r = Check(v.code, game);
		bool fail = v.why ? r.rewritten || r.text.find(v.why) == std::string::npos : !r.rewritten || r.failed;
#ifdef WITH_OVERHAUL
		if (r.rewritten)
		{
			bool fm;
			r.text += " | " + CheckMerged(v.code, game, true, fm);
			fail |= fm;
		}
#endif
		failures += fail;
		variants++;
		printf("variant (%s) %s%s\n", v.what, fail ? "** " : "", r.text.c_str());
	}
#ifdef WITH_OVERHAUL
	printf("\n%d rewrites with few temps left checked", crowded);
	failures += crowded == 0;
#endif
	if (noRooms)
		printf("\n(%d too short of temp registers for separate AO and SSGI rewrites on soft shadows; the merged one fits)", noRooms);
	printf("\n%d shaders: %d given bounce light (%d with exact depth reprojection), %d with the albedo known by hand; %d variants; %d with failures\n", shaders,
		rewritten, exact, handChecked, variants, failures);
	return failures ? 3 : 0;
}
