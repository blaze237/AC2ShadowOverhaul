// ps_3_0 interpreter for the shader rewrite tests (adapted from AC2ShadowOverhaul tests/aoshader_test.cpp).
// Runs straight-line code, if / else and rep loops (Inputs::i rounds); textures return a hash of (sampler, coordinates), except the
// GI sampler, which returns Inputs::gi at level 0 (alpha per giDepth, or per texel with giTexels) and
// Inputs::giCoarse at its last level, and records where level 0 was first read.
#pragma once
#include "sm3.h"
#include "ssgi/gi.h"
using namespace ssgi;
#include <stdio.h>
#include <math.h>
#include <string>
#include <vector>

struct Inputs
{
	float v[16][4];
	float c[256][4];
	float misc[2][4]; // vPos, vFace
	bool b[16];
	int i[16] = {}; // the .x of i0-i15: how many rounds a rep loop runs
	uint32_t texSeed;
	int lmSampler = -1, cloudSampler = -1;
	bool noLightmapColour = false, noCloud = false;
	size_t zeroAt = 0;   // before the instruction at this token index, zero the components that
	DWORD zeroSrc = 0;   // this source token reads for x, y, z (a temp or constant register)
	float gi[4] = {};    // what the GI sampler returns at level 0
	float giCoarse[4] = {}; // ... and at its last level (texldl with lod > 0)
	int giDepth = 0;     // level 0's alpha: 0 = gi[3]; 1 = the view z the shader expects there (1 / coord.z,
	                     // the depth check passes); 2 = three times that (it fails)
	float giTexels[2] = {}; // if set, level 0 is that many texels across and holds a silhouette: a read at
	int giNearLo = 0, giNearHi = -1; // the centre of a texel in columns giNearLo..giNearHi returns gi (z as
	                     // expected), at another texel's centre giFar with three times the z, anywhere else
	float giFar[4] = {}; // (a blend of texels) giFar with twice the z
	bool giStillMatch = false; // without giTexels, a level 0 read at the still texel ((floor(vPos / 2)
	float giStill[4] = {};     // + 0.5) * c215.zw) returns giStill with the z expected if set, else
	                           // giFar with three times it (with giTexels it is a texel like the others)
	size_t injectAt = 0; // after the instruction at this token index, add the value of source token
	DWORD injectAlb = 0; // injectAlb (as read by the instruction at captureAt) x gi to its result
	size_t captureAt = 0; // (before _sat)
	bool injectGiven = false; // ... or injectValue x gi, a colour the test knows from elsewhere
	float injectValue[3] = {};
	int observeBefore = -1; // before the instruction with this number (from 0, comments not counted),
	int observeReg = 0;     // record this temp register
};

struct Outputs
{
	float oC[4][4];
	bool written[4];
	bool killed;
	int giReads;
	float giUv[2]; // coordinates of the first GI read (level 0)
	float giZ;     // its coord.z (the depth-checked rewrite: 1 / the view z the texel should hold)
	int giCoarseReads;
	float captured[4]; // what injectAlb read at captureAt
	float observed[4]; // register observeReg before instruction observeBefore
};

static float TexValue(uint32_t seed, int sampler, float u, float v, int comp)
{
	uint32_t a, b;
	memcpy(&a, &u, 4);
	memcpy(&b, &v, 4);
	uint32_t h = seed ^ (a * 2654435761u) ^ (b * 2246822519u) ^ ((uint32_t)sampler * 3266489917u) ^ ((uint32_t)comp * 668265263u);
	h ^= h >> 15;
	h *= 2246822519u;
	h ^= h >> 13;
	h *= 3266489917u;
	h ^= h >> 16;
	return (h & 0xFFFFFF) / 16777216.0f;
}

static bool Run(const std::vector<DWORD>& code, Inputs in, Outputs& o, std::string& err)
{
	float r[32][4] = {};
	struct Loop
	{
		size_t body;
		int left;
	};
	std::vector<Loop> loops;
	memset(&o, 0, sizeof(o));
	// Instruction numbers, as a disassembly counts them (a loop's body doesn't count again).
	std::vector<int> number;
	if (in.observeBefore >= 0)
	{
		number.assign(code.size(), -1);
		int n = 0;
		for (size_t i = 1; i < code.size() && code[i] != 0x0000FFFF;)
		{
			const bool comment = (code[i] & 0xFFFF) == OP_COMMENT;
			if (!comment)
				number[i] = n++;
			i += 1 + (comment ? ((code[i] >> 16) & 0x7FFF) : ((code[i] >> 24) & 0xF));
		}
	}
	auto read = [&](DWORD t, float out[4]) {
		int type = RegType(t), n = RegNum(t);
		const float* src = nullptr;
		static const float zero[4] = {};
		if (type == REG_TEMP)
			src = r[n];
		else if (type == REG_INPUT)
			src = in.v[n & 15];
		else if (type == REG_CONST)
			src = in.c[n & 255];
		else if (type == 17) // vPos / vFace
			src = in.misc[n & 1];
		else
			src = zero;
		for (int k = 0; k < 4; k++)
			out[k] = src[SwzComp(t, k)];
		int mod = SrcMod(t);
		for (int k = 0; k < 4; k++)
		{
			if (mod == 0xB || mod == 0xC)
				out[k] = fabsf(out[k]);
			if (mod == 1 || mod == 0xC)
				out[k] = -out[k];
		}
	};
	for (size_t i = 1; i < code.size();)
	{
		DWORD tok = code[i];
		if (tok == 0x0000FFFF)
			return true;
		int op = (int)(tok & 0xFFFF);
		size_t len = op == OP_COMMENT ? ((tok >> 16) & 0x7FFF) : ((tok >> 24) & 0xF);
		const DWORD* p = &code[i + 1];
		if (in.observeBefore >= 0 && number[i] == in.observeBefore)
			memcpy(o.observed, r[in.observeReg], sizeof(o.observed));
		i += 1 + len;
		if (op == OP_COMMENT || op == OP_DCL || op == OP_NOP || op == OP_DEFB)
			continue;
		if (op == OP_DEFI)
		{
			in.i[RegNum(p[0]) & 15] = (int)p[1];
			continue;
		}
		if (op == OP_DEF)
		{
			memcpy(in.c[RegNum(p[0])], &p[1], 16);
			continue;
		}
		if (op == OP_IF || op == OP_IFC)
		{
			float x[4], y[4];
			bool cond;
			if (op == OP_IF)
				cond = RegType(p[0]) == 14 ? in.b[RegNum(p[0]) & 15] : (read(p[0], x), x[0] != 0);
			else
			{
				read(p[0], x);
				read(p[1], y);
				switch ((tok >> 16) & 7)
				{
				case 1: cond = x[0] > y[0]; break;
				case 2: cond = x[0] == y[0]; break;
				case 3: cond = x[0] >= y[0]; break;
				case 4: cond = x[0] < y[0]; break;
				case 5: cond = x[0] != y[0]; break;
				default: cond = x[0] <= y[0]; break;
				}
			}
			if (!cond)
			{
				// Skip to the matching else (run it) or endif.
				int depth = 0;
				while (i < code.size())
				{
					int o2 = (int)(code[i] & 0xFFFF);
					size_t l2 = o2 == OP_COMMENT ? ((code[i] >> 16) & 0x7FFF) : ((code[i] >> 24) & 0xF);
					i += 1 + l2;
					if (o2 == OP_IF || o2 == OP_IFC)
						depth++;
					else if ((o2 == OP_ENDIF || o2 == OP_ELSE) && depth == 0)
						break;
					else if (o2 == OP_ENDIF)
						depth--;
				}
			}
			continue;
		}
		if (op == OP_ELSE)
		{
			// Reached from a taken branch: skip the else part.
			int depth = 0;
			while (i < code.size())
			{
				int o2 = (int)(code[i] & 0xFFFF);
				size_t l2 = o2 == OP_COMMENT ? ((code[i] >> 16) & 0x7FFF) : ((code[i] >> 24) & 0xF);
				i += 1 + l2;
				if (o2 == OP_IF || o2 == OP_IFC)
					depth++;
				else if (o2 == OP_ENDIF && depth-- == 0)
					break;
			}
			continue;
		}
		if (op == OP_ENDIF)
			continue;
		if (op == OP_REP)
		{
			// Skips to the matching endrep for no rounds at all.
			const int rounds = in.i[RegNum(p[0]) & 15];
			if (rounds > 0)
				loops.push_back({ i, rounds });
			else
				for (int depth = 1; depth && i < code.size();)
				{
					int o2 = (int)(code[i] & 0xFFFF);
					size_t l2 = o2 == OP_COMMENT ? ((code[i] >> 16) & 0x7FFF) : ((code[i] >> 24) & 0xF);
					i += 1 + l2;
					depth += o2 == OP_REP ? 1 : o2 == OP_ENDREP ? -1 : 0;
				}
			continue;
		}
		if (op == OP_ENDREP && !loops.empty())
		{
			if (--loops.back().left > 0)
				i = loops.back().body;
			else
				loops.pop_back();
			continue;
		}
		if (IsFlowControl(op))
		{
			err = "flow control";
			return false;
		}
		const size_t instPos = i - 1 - len;
		if (in.captureAt && instPos == in.captureAt)
			read(in.injectAlb, o.captured);
		if (in.zeroAt && instPos == in.zeroAt && (RegType(in.zeroSrc) == REG_TEMP || RegType(in.zeroSrc) == REG_CONST))
			for (int k = 0; k < 3; k++)
				(RegType(in.zeroSrc) == REG_TEMP ? r : in.c)[RegNum(in.zeroSrc)][SwzComp(in.zeroSrc, k)] = 0;
		float a[4] = {}, b[4] = {}, c[4] = {}, res[4] = {};
		if (len >= 2)
			read(p[1], a);
		if (len >= 3)
			read(p[2], b);
		if (len >= 4)
			read(p[3], c);
		switch (op)
		{
		case OP_MOV: for (int k = 0; k < 4; k++) res[k] = a[k]; break;
		case OP_ADD: for (int k = 0; k < 4; k++) res[k] = a[k] + b[k]; break;
		case OP_SUB: for (int k = 0; k < 4; k++) res[k] = a[k] - b[k]; break;
		case OP_MUL: for (int k = 0; k < 4; k++) res[k] = a[k] * b[k]; break;
		case OP_MAD: for (int k = 0; k < 4; k++) res[k] = a[k] * b[k] + c[k]; break;
		case OP_MIN: for (int k = 0; k < 4; k++) res[k] = a[k] < b[k] ? a[k] : b[k]; break;
		case OP_MAX: for (int k = 0; k < 4; k++) res[k] = a[k] > b[k] ? a[k] : b[k]; break;
		case OP_SLT: for (int k = 0; k < 4; k++) res[k] = a[k] < b[k] ? 1.0f : 0.0f; break;
		case OP_SGE: for (int k = 0; k < 4; k++) res[k] = a[k] >= b[k] ? 1.0f : 0.0f; break;
		case OP_FRC: for (int k = 0; k < 4; k++) res[k] = a[k] - floorf(a[k]); break;
		case OP_ABS: for (int k = 0; k < 4; k++) res[k] = fabsf(a[k]); break;
		case OP_CMP: for (int k = 0; k < 4; k++) res[k] = a[k] >= 0 ? b[k] : c[k]; break;
		case OP_LRP: for (int k = 0; k < 4; k++) res[k] = a[k] * (b[k] - c[k]) + c[k]; break;
		case OP_DSX: case OP_DSY: break;
		case OP_RCP: for (int k = 0; k < 4; k++) res[k] = 1.0f / a[0]; break;
		case OP_RSQ: for (int k = 0; k < 4; k++) res[k] = 1.0f / sqrtf(fabsf(a[0])); break;
		case OP_EXP: for (int k = 0; k < 4; k++) res[k] = exp2f(a[0]); break;
		case OP_LOG: for (int k = 0; k < 4; k++) res[k] = a[0] == 0 ? -INFINITY : log2f(fabsf(a[0])); break;
		case OP_POW: for (int k = 0; k < 4; k++) res[k] = powf(fabsf(a[0]), b[0]); break;
		case OP_DP3: res[0] = res[1] = res[2] = res[3] = a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; break;
		case OP_DP4: res[0] = res[1] = res[2] = res[3] = a[0] * b[0] + a[1] * b[1] + a[2] * b[2] + a[3] * b[3]; break;
		case OP_DP2ADD: res[0] = res[1] = res[2] = res[3] = a[0] * b[0] + a[1] * b[1] + c[0]; break;
		case OP_CRS:
			res[0] = a[1] * b[2] - a[2] * b[1];
			res[1] = a[2] * b[0] - a[0] * b[2];
			res[2] = a[0] * b[1] - a[1] * b[0];
			break;
		case OP_NRM:
		{
			float l = sqrtf(a[0] * a[0] + a[1] * a[1] + a[2] * a[2]);
			float s = l > 0 ? 1.0f / l : 0.0f;
			for (int k = 0; k < 4; k++)
				res[k] = a[k] * s;
			break;
		}
		case OP_SINCOS: res[0] = cosf(a[0]); res[1] = sinf(a[0]); break;
		case OP_TEXKILL:
		{
			float t[4];
			read(Src(RegType(p[0]), RegNum(p[0]), kIdentity), t);
			for (int k = 0; k < 4; k++)
				if ((DstMask(p[0]) & (1 << k)) && t[k] < 0)
					o.killed = true;
			continue;
		}
		case OP_TEXLD: case OP_TEXLDL: case OP_TEXLDD:
		{
			int smp = RegNum(p[2]);
			const bool coarse = smp == GI_SAMPLER && op == OP_TEXLDL && a[3] > 0.5f;
			for (int k = 0; k < 4; k++)
				res[k] = smp == GI_SAMPLER ? (coarse ? in.giCoarse[k] : in.gi[k]) : TexValue(in.texSeed, smp, a[0], a[1], k);
			if (smp == GI_SAMPLER && coarse)
				o.giCoarseReads++;
			else if (smp == GI_SAMPLER)
			{
				if (o.giReads++ == 0)
				{
					o.giUv[0] = a[0];
					o.giUv[1] = a[1];
					o.giZ = a[2];
				}
				const float su = (floorf(in.misc[0][0] * 0.5f) + 0.5f) * in.c[GI_TEXEL_CONST][2];
				const float sv = (floorf(in.misc[0][1] * 0.5f) + 0.5f) * in.c[GI_TEXEL_CONST][3];
				const bool still = in.giTexels[0] <= 0 && fabsf(a[0] - su) <= 1e-5f * (1.0f + fabsf(su)) && fabsf(a[1] - sv) <= 1e-5f * (1.0f + fabsf(sv));
				if (still)
				{
					for (int k = 0; k < 3; k++)
						res[k] = in.giStillMatch ? in.giStill[k] : in.giFar[k];
					res[3] = (in.giStillMatch ? 1.0f : 3.0f) / a[2];
				}
				else if (in.giTexels[0] > 0)
				{
					// Texel centres where a * size - 0.5 is a whole number (as D3D9 maps them).
					float tx = a[0] * in.giTexels[0] - 0.5f, ty = a[1] * in.giTexels[1] - 0.5f;
					bool centre = fabsf(tx - roundf(tx)) < 1e-3f && fabsf(ty - roundf(ty)) < 1e-3f;
					bool nearTexel = centre && roundf(tx) >= in.giNearLo && roundf(tx) <= in.giNearHi;
					for (int k = 0; k < 3; k++)
						res[k] = nearTexel ? in.gi[k] : in.giFar[k];
					res[3] = (nearTexel ? 1.0f : centre ? 3.0f : 2.0f) / a[2];
				}
				else if (in.giDepth)
					res[3] = (in.giDepth == 1 ? 1.0f : 3.0f) / a[2];
			}
			if (smp == in.lmSampler && in.noLightmapColour)
				res[0] = res[1] = res[2] = 0;
			if (smp == in.cloudSampler && in.noCloud)
				res[0] = res[1] = res[2] = res[3] = 0;
			// The texture's swizzle applies to the fetched value.
			float t[4];
			for (int k = 0; k < 4; k++)
				t[k] = res[SwzComp(p[2], k)];
			memcpy(res, t, sizeof(t));
			break;
		}
		default:
		{
			char buf[48];
			snprintf(buf, sizeof(buf), "unsupported opcode 0x%X", op);
			err = buf;
			return false;
		}
		}
		if (in.injectAt && instPos == in.injectAt)
			for (int k = 0, d = 0; k < 3; k++, d++) // red, green, blue: the components written, in order
			{
				while (d < 3 && !(DstMask(p[0]) & (1 << d)))
					d++;
				res[d] += (in.injectGiven ? in.injectValue[k] : o.captured[k]) * in.gi[k];
			}
		DWORD d = p[0];
		bool sat = ((d >> 20) & 1) != 0;
		float* dst = nullptr;
		if (RegType(d) == REG_TEMP)
			dst = r[RegNum(d)];
		else if (RegType(d) == REG_COLOROUT && RegNum(d) < 4)
		{
			dst = o.oC[RegNum(d)];
			o.written[RegNum(d)] = true;
		}
		else
		{
			err = "unsupported destination";
			return false;
		}
		for (int k = 0; k < 4; k++)
			if (DstMask(d) & (1 << k))
				dst[k] = sat ? (res[k] < 0 ? 0 : res[k] > 1 ? 1 : res[k]) : res[k];
	}
	err = "no end token";
	return false;
}

// ---- Variants of the game's shaders --------------------------------------------------------------
// Code the dump has no example of, made from its shaders by changing instructions, or (from "ours") a
// few instructions of our own under a game shader's constant table: for the interpreter tests and the
// real runtime's validator alike.

struct Variant
{
	const char* what;
	std::vector<DWORD> code;
	int before, reg; // where its albedo is (as KnownAlbedo in gishader_test.cpp); before < 0: refused,
	bool ao;
	const char* why; // ... the reason containing this
};

// The token index of instruction `n` (from 0, comments not counted).
static size_t InstAt(const std::vector<DWORD>& code, int n)
{
	std::vector<Inst> insts;
	size_t end = 0;
	Parse(code.data(), insts, end);
	for (const Inst& in : insts)
		if (in.op != OP_COMMENT && n-- == 0)
			return in.pos;
	return 0;
}

static bool LoadShader(const std::string& dir, const char* name, std::vector<DWORD>& code)
{
	FILE* f = fopen((dir + "/" + name + ".cso").c_str(), "rb");
	if (!f)
		return false;
	code.resize(1 << 16);
	code.resize(fread(code.data(), 4, code.size(), f));
	fclose(f);
	return true;
}

// The version token and constant table of `code`, for a body of our own.
static std::vector<DWORD> TableOf(const std::vector<DWORD>& code)
{
	const size_t len = (code[1] >> 16) & 0x7FFF;
	return std::vector<DWORD>(code.begin(), code.begin() + 2 + len);
}

static std::vector<Variant> Variants(const std::string& dir)
{
	std::vector<Variant> out;
	std::vector<DWORD> c;
	if (LoadShader(dir, "EF96BECF", c))
	{
		// 126: mul r4 (the albedo) ; 127: mul r5.xyz, r4, v1.x ; 133: mul r1.xyz, r1, r4 ;
		// 134: mad r0.xyz, r1, r0, r2 (the combine)
		const size_t mul = InstAt(c, 133);
		Variant v = { "the sun product saturated", c, 127, 4, false, nullptr };
		v.code[mul + 1] |= 0x00100000u;
		out.push_back(v);
		v = { "the sun product in partial precision", c, 127, 4, false, nullptr };
		v.code[mul + 1] |= 0x00200000u;
		out.push_back(v);
		v = { "the albedo negated in the sun product (the ambient light's is used)", c, 127, 4, true, nullptr };
		v.code[mul + 3] |= 0x01000000u;
		out.push_back(v);
		v = { "another colour in the sun product (the ambient light's is used)", c, 127, 4, true, nullptr };
		v.code[mul + 3] = Src(REG_CONST, 128, kIdentity);
		out.push_back(v);
		v = { "the albedo swizzled in the sun product (the ambient light's is used)", c, 127, 4, true, nullptr };
		v.code[mul + 3] = Src(REG_TEMP, 4, Swz(2, 0, 1, 3));
		out.push_back(v);

		// Our own bodies: r0.x the shadow, r1 the sun light, c128 a material colour, c24 the ambient
		// light as it is.
		auto body = [&](bool specular) {
			std::vector<DWORD> b = TableOf(c);
			Emitter e{ b };
			auto t = [](int r, int swz = kIdentity) { return Src(REG_TEMP, r, swz); };
			auto k = [](int r, int swz = kIdentity) { return Src(REG_CONST, r, swz); };
			auto d = [](int r, int mask = X | Y | Z) { return Dst(REG_TEMP, r, mask); };
			e.I(OP_DCL, { 0x80000005u, Dst(REG_INPUT, 0, 0xF) });
			e.I(OP_DCL, { 0x80010005u, Dst(REG_INPUT, 1, 0xF) });
			for (int s : { 1, 15 })
				e.I(OP_DCL, { 0x90000000u, Dst(REG_SAMPLER, s, 0xF) });
			e.I(OP_TEXLD, { d(0, 0xF), Src(REG_INPUT, 0, kIdentity), Src(REG_SAMPLER, 15, kIdentity) });
			e.I(OP_DP3, { d(1, X) | 0x00100000u, Src(REG_INPUT, 1, kIdentity), k(52) });
			e.I(OP_MUL, { d(1), t(1, Rep(0)), k(53) });
			if (specular)
			{
				e.I(OP_TEXLD, { d(3, 0xF), Src(REG_INPUT, 0, kIdentity), Src(REG_SAMPLER, 1, kIdentity) });
				e.I(OP_MOV, { d(2), k(128) });
				e.I(OP_MUL, { d(2), t(2), k(53) });
				e.I(OP_MAD, { d(1), t(3), t(1), t(2) });
			}
			else
				e.I(OP_MUL, { d(1), t(1), k(128) });
			e.I(OP_MAD, { d(0), t(1), t(0, Rep(0)), k(24) });
			e.I(OP_MOV, { Dst(REG_COLOROUT, 0, 0xF), t(0) });
			e.I(OP_MOV, { Dst(REG_COLOROUT, 1, 0xF), Src(REG_INPUT, 0, Rep(2)) });
			b.push_back(0x0000FFFF);
			b.push_back(0);
			return b;
		};
		// (Its albedo is c128, in no temp register: the rewriter's own word is taken.)
		out.push_back({ "ours: albedo and indirect light two constants", body(false), 0, -1, false, nullptr });
		out.push_back({ "ours: diffuse and specular colour, no ambient product", body(true), -1, 0, false, "specular colour" });

		// lit = ambient * albedo + shadowed sun, in .yzw, then moved to .xzw and more light added.
		{
			std::vector<DWORD> b = TableOf(c);
			Emitter e{ b };
			auto t = [](int r, int swz = kIdentity) { return Src(REG_TEMP, r, swz); };
			auto k = [](int r, int swz = kIdentity) { return Src(REG_CONST, r, swz); };
			auto d = [](int r, int mask = X | Y | Z) { return Dst(REG_TEMP, r, mask); };
			const int toYzw = Swz(0, 0, 1, 2);
			e.I(OP_DCL, { 0x80000005u, Dst(REG_INPUT, 0, 0xF) });
			e.I(OP_DCL, { 0x80010005u, Dst(REG_INPUT, 1, 0xF) });
			for (int s : { 1, 15 })
				e.I(OP_DCL, { 0x90000000u, Dst(REG_SAMPLER, s, 0xF) });
			e.I(OP_TEXLD, { d(2, 0xF), Src(REG_INPUT, 0, kIdentity), Src(REG_SAMPLER, 1, kIdentity) }); // 4: albedo
			e.I(OP_TEXLD, { d(0, 0xF), Src(REG_INPUT, 0, kIdentity), Src(REG_SAMPLER, 15, kIdentity) });
			e.I(OP_DP3, { d(1, X) | 0x00100000u, Src(REG_INPUT, 1, kIdentity), k(52) });
			e.I(OP_MUL, { d(1), t(1, Rep(0)), k(53) });
			e.I(OP_MUL, { d(1), t(1), t(2) });
			e.I(OP_MUL, { d(1), t(1), t(0, Rep(0)) });
			e.I(OP_MOV, { d(3), k(24) });
			e.I(OP_MAD, { d(0, Y | Z | W), t(3, toYzw), t(2, toYzw), t(1, toYzw) });
			e.I(OP_MOV, { d(4, X | Z | W), t(0, Swz(1, 1, 2, 3)) });
			e.I(OP_ADD, { d(4, X | Z | W), t(4), k(128, Swz(0, 0, 1, 2)) });
			e.I(OP_MOV, { Dst(REG_COLOROUT, 0, X | Y | Z), t(4, Swz(0, 2, 3, 3)) });
			e.I(OP_MOV, { Dst(REG_COLOROUT, 0, W), k(128) });
			e.I(OP_MOV, { Dst(REG_COLOROUT, 1, 0xF), Src(REG_INPUT, 0, Rep(2)) });
			b.push_back(0x0000FFFF);
			b.push_back(0);
			out.push_back({ "ours: ambient product in .yzw, moved to .xzw", b, 5, 2, false, nullptr });
		}
	}
	if (LoadShader(dir, "22AC61C7", c))
	{
		// 204: mad oC0.xyz, r0.x, r1, r0.yzww (the final)
		const size_t fin = InstAt(c, 204);
		Variant v = { "red and green swapped in the final", c, -1, 0, false, "final colour not recognised" };
		v.code[fin + 4] = Src(REG_TEMP, 0, Swz(2, 1, 3, 3));
		out.push_back(v);
		v.what = "the lit colour negated in the final";
		v.code[fin + 4] = c[fin + 4] | 0x01000000u;
		out.push_back(v);
	}
	if (LoadShader(dir, "9F334CD4", c))
	{
		// The omni lights' loop, before the combine:
		// 38: mul r0, r2, r0 (the albedo) ; 97: mov r1.w, r0.z ; 98: mov r2.w, c0.z ; 99: rep i0 ; ... ;
		// 110: if_lt ... ; 118: mad r5.xyz, r7, r6, r5 (the sum of lights) ; 119: endif ;
		// 120: mov r2.w, c0.y ; 121: endrep ; 122: mul r0.xyz, r0, v1.x ; 156: mul r3.xyz, r0, r1
		auto insert = [&](std::vector<std::pair<int, std::vector<DWORD>>> what) { // the last one first
			std::vector<DWORD> v = c;
			for (auto& w : what)
				v.insert(v.begin() + InstAt(c, w.first), w.second.begin(), w.second.end());
			return v;
		};
		auto one = [](int op, std::initializer_list<DWORD> params) {
			std::vector<DWORD> v;
			Emitter{ v }.I(op, params);
			return v;
		};
		const DWORD x0 = Src(REG_TEMP, 5, Rep(3)), x1 = Src(REG_TEMP, 2, Rep(3));
		const char* refused = "loop counter, break";
		std::vector<DWORD> brk = one(OP_BREAKC, { x0, x1 });
		brk[0] |= 1 << 16; // break_gt
		out.push_back({ "a break in the loop", insert({ { 121, brk } }), -1, 0, false, refused });
		out.push_back({ "a break in the loop's if", insert({ { 119, one(OP_BREAK, {}) } }), -1, 0, false, refused });
		// The light of the ambient cube reaches the sum of lights after three rounds only: no round
		// adds it to what the round before left, so one pass over the body would miss it.
		std::vector<DWORD> chain;
		Emitter e{ chain };
		const int all = X | Y | Z;
		e.I(OP_ADD, { Dst(REG_TEMP, 5, all), Src(REG_TEMP, 5, kIdentity), Src(REG_TEMP, 12, kIdentity) });
		e.I(OP_MOV, { Dst(REG_TEMP, 12, all), Src(REG_TEMP, 13, kIdentity) });
		e.I(OP_MOV, { Dst(REG_TEMP, 13, all), Src(REG_TEMP, 14, kIdentity) });
		e.I(OP_MOV, { Dst(REG_TEMP, 14, all), Src(REG_CONST, 24, kIdentity) });
		std::vector<DWORD> zero;
		for (int n = 12; n < 15; n++)
		{
			auto z = one(OP_MOV, { Dst(REG_TEMP, n, all), Src(REG_CONST, 0, Rep(2)) });
			zero.insert(zero.end(), z.begin(), z.end());
		}
		out.push_back({ "ambient light mixed into the sun's by the loop's third round", insert({ { 121, chain }, { 99, zero } }), -1, 0, false,
			"sun + indirect light not found" });
		// A second loop inside the first one's if.
		auto inner = one(OP_REP, { 0xF0E40000u });
		auto more = one(OP_MOV, { Dst(REG_TEMP, 6, W), Src(REG_TEMP, 6, Rep(3)) }), end = one(OP_ENDREP, {});
		inner.insert(inner.end(), more.begin(), more.end());
		inner.insert(inner.end(), end.begin(), end.end());
		out.push_back({ "a loop in the loop's if", insert({ { 119, inner } }), 39, 0, true, nullptr });
		// Light added to the lit colour by a loop after the combine (161: add r0.xyz, r0, r5 is it).
		std::vector<DWORD> glow = one(OP_REP, { 0xF0E40000u });
		auto sum = one(OP_ADD, { Dst(REG_TEMP, 0, all), Src(REG_TEMP, 0, kIdentity), Src(REG_CONST, 128, kIdentity) });
		glow.insert(glow.end(), sum.begin(), sum.end());
		glow.insert(glow.end(), end.begin(), end.end());
		out.push_back({ "light added in a loop after the combine", insert({ { 161, glow } }), 39, 0, true, nullptr });
		// ... and one that scales it, where the bounce light and AO's share would no longer fit.
		std::vector<DWORD> scale = one(OP_REP, { 0xF0E40000u });
		auto mul = one(OP_MUL, { Dst(REG_TEMP, 0, all), Src(REG_TEMP, 0, kIdentity), Src(REG_CONST, 128, kIdentity) });
		scale.insert(scale.end(), mul.begin(), mul.end());
		scale.insert(scale.end(), end.begin(), end.end());
		out.push_back({ "the lit colour scaled in a loop", insert({ { 161, scale } }), -1, 0, false, "lit colour is scaled" });
	}
	if (LoadShader(dir, "A5EF44E5", c))
	{
		// 49: r2 = the albedo ; 129: mul r1.xyz, r2, v1.x ; 164: mul r3.xyz, r1, r0 (the ambient product) ;
		// 168: add r0.xyz, r0, r5 (the combine). Between those two, a loop changes r1: a copy is needed.
		std::vector<DWORD> loop;
		Emitter e{ loop };
		e.I(OP_REP, { 0xF0E40000u });
		e.I(OP_MUL, { Dst(REG_TEMP, 1, X | Y | Z), Src(REG_TEMP, 1, kIdentity), Src(REG_CONST, 128, kIdentity) });
		e.I(OP_ENDREP, {});
		c.insert(c.begin() + InstAt(c, 168), loop.begin(), loop.end());
		out.push_back({ "a loop changes the albedo's register before the combine", c, 49, 2, true, nullptr });
	}
	return out;
}
