/* Compiles every effect's HLSL with the system d3dcompiler_47.dll and writes its shaders_gen.h
   (bytecode arrays plus their disassembly):
       src/core/shaders/geoprep.hlsl       -> src/core/shaders_gen.h  (namespace core: the shared geometry prep)
       src/shaders/ao.hlsl                 -> src/shaders_gen.h       (ambient occlusion, contact shadows)
       src/ssgi/shaders/ssgi.hlsl          -> src/ssgi/shaders_gen.h  (namespace ssgi)
       src/vol/shaders/volumetrics.hlsl    -> src/vol/shaders_gen.h   (namespace vol)
       src/taa/shaders/taa.hlsl            -> src/taa/shaders_gen.h   (namespace taa)
       src/mb/shaders/motionblur.hlsl      -> src/mb/shaders_gen.h    (namespace mb)
       src/water/shaders/water.hlsl        -> src/water/shaders_gen.h (namespace water)
   Run from the repo root after editing an HLSL file; name effects (core, ao, ssgi, vol, taa, mb, water) to do only those:
       x86_64-w64-mingw32-clang -O1 -o tools/gen_shaders.exe tools/gen_shaders.c && tools/gen_shaders.exe [core ao ssgi vol taa mb water]
   A header whose HLSL doesn't compile is deleted (restore it with git). The same compiler gives the
   same bytecode, so an unchanged HLSL file regenerates the same arrays.
       tools/gen_shaders.exe --check [core ao ssgi vol taa mb water]
   writes nothing: it fails if a header wasn't made from its HLSL file as it is now (build.sh runs it).
   Each header has a hash of what it was made from for this, rather than the bytecode being compared:
   another version of d3dcompiler_47.dll can give other bytecode for the same source. */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct Blob Blob;
typedef struct
{
	HRESULT(WINAPI* QueryInterface)(Blob*, const void*, void**);
	ULONG(WINAPI* AddRef)(Blob*);
	ULONG(WINAPI* Release)(Blob*);
	void*(WINAPI* GetBufferPointer)(Blob*);
	SIZE_T(WINAPI* GetBufferSize)(Blob*);
} BlobVtbl;
struct Blob
{
	const BlobVtbl* v;
};

typedef HRESULT(WINAPI* PFN_Compile)(const void*, SIZE_T, const char*, const void*, void*, const char*, const char*, UINT, UINT, Blob**, Blob**);
typedef HRESULT(WINAPI* PFN_Disasm)(const void*, SIZE_T, UINT, const char*, Blob**);

typedef struct
{
	const char *entry, *profile, *name;
} Shader;

typedef struct
{
	const char* id;        /* command line name */
	const char* hlsl;      /* source, from the repo root */
	const char* header;    /* output */
	const char* ns;        /* C++ namespace around the arrays, or NULL */
	const Shader* shaders;
	size_t count;
} Effect;

static const Shader kCore[] = {
	{ "PS_GeoPrep", "ps_3_0", "kGeoPrepPs" }, /* runs inside AO's / SSGI's passes, with their vertex shader */
	{ "PS_GeoPrepNormals", "ps_3_0", "kGeoPrepNormalsPs" }, /* the same with the shading normals (core/geoprep.h) */
};
static const Shader kAo[] = {
	{ "VS_Fullscreen", "vs_3_0", "kAoFullscreenVs" },
	{ "PS_GTAO", "ps_3_0", "kAoGtaoPs" },
	{ "PS_Blur", "ps_3_0", "kAoBlurPs" },
	{ "PS_BlurNarrow", "ps_3_0", "kAoBlurNarrowPs" }, /* while TAA averages the frames */
	{ "PS_Composite", "ps_3_0", "kAoCompositePs" },
	{ "PS_DepthCopy", "ps_2_0", "kDepthToColourPs" },
};
static const Shader kSsgi[] = {
	{ "VS_Fullscreen", "vs_3_0", "kGiFullscreenVs" },
	{ "PS_Radiance", "ps_3_0", "kGiRadiancePs" },
	{ "PS_Trace", "ps_3_0", "kGiTracePs" },
	{ "PS_TraceQuarter", "ps_3_0", "kGiTraceQuarterPs" },
	{ "PS_Upsample", "ps_3_0", "kGiUpsamplePs" },
	{ "PS_Temporal", "ps_3_0", "kGiTemporalPs" },
	{ "PS_Blur", "ps_3_0", "kGiBlurPs" },
	{ "PS_Coarse", "ps_3_0", "kGiCoarsePs" },
	{ "PS_Debug", "ps_3_0", "kGiDebugPs" },
};
static const Shader kVol[] = {
	{ "VS_Fullscreen", "vs_3_0", "kVolFullscreenVs" },
	{ "PS_FogMarch", "ps_3_0", "kVolFogMarchPs" },
	{ "PS_FogBlur", "ps_3_0", "kVolFogBlurPs" },
	{ "PS_ShaftsMask", "ps_3_0", "kVolShaftsMaskPs" },
	{ "PS_ShaftsBlur", "ps_3_0", "kVolShaftsBlurPs" },
	{ "PS_Composite", "ps_3_0", "kVolCompositePs" },
};
static const Shader kTaa[] = {
	{ "VS_Fullscreen", "vs_3_0", "kTaaFullscreenVs" },
	{ "PS_Resolve", "ps_3_0", "kTaaResolvePs" },
	{ "PS_Output", "ps_3_0", "kTaaOutputPs" },
};
static const Shader kMb[] = {
	{ "VS_Fullscreen", "vs_3_0", "kMbFullscreenVs" },
	{ "PS_Prep", "ps_3_0", "kMbPrepPs" },
	{ "PS_TileMax", "ps_3_0", "kMbTileMaxPs" },
	{ "PS_NeighborMax", "ps_3_0", "kMbNeighborMaxPs" },
	{ "PS_Reconstruct", "ps_3_0", "kMbReconstructPs" },
};
static const Shader kWater[] = {
	{ "VS_Fullscreen", "vs_3_0", "kWaterFullscreenVs" },
	{ "PS_Waves", "ps_3_0", "kWaterWavesPs" },
	{ "PS_Water", "ps_3_0", "kWaterPs" }, /* drawn with the game's water vertex shader */
	{ "PS_WaterNS", "ps_3_0", "kWaterNsPs" }, /* the game's layouts without the sun shadow */
	{ "PS_WaterT1", "ps_3_0", "kWaterT1Ps" }, /* one texcoord lower */
	{ "PS_WaterT1NS", "ps_3_0", "kWaterT1NsPs" },
	{ "VS_CausticsSplat", "vs_3_0", "kCausticsSplatVs" }, /* the caustics' pattern */
	{ "PS_CausticsSplat", "ps_3_0", "kCausticsSplatPs" },
	{ "PS_CausticsFilter", "ps_3_0", "kCausticsFilterPs" },
	{ "PS_PreCaustics", "ps_3_0", "kPreCausticsPs" }, /* the pre-pass, with the game's water vertex shader (4 layouts): caustics */
	{ "PS_PreCausticsNS", "ps_3_0", "kPreCausticsNsPs" },
	{ "PS_PreCausticsT1", "ps_3_0", "kPreCausticsT1Ps" },
	{ "PS_PreCausticsT1NS", "ps_3_0", "kPreCausticsT1NsPs" },
	{ "PS_PreSsr", "ps_3_0", "kPreSsrPs" }, /* screen-space reflections (the same with and without the sun shadow) */
	{ "PS_PreSsrT1", "ps_3_0", "kPreSsrT1Ps" },
	{ "PS_PreSsrLow", "ps_3_0", "kPreSsrLowPs" }, /* the same into a smaller target */
	{ "PS_PreSsrLowT1", "ps_3_0", "kPreSsrLowT1Ps" },
	{ "PS_PreRelief", "ps_3_0", "kPreReliefPs" }, /* the relief without caustics, alone and with the reflections */
	{ "PS_PreReliefT1", "ps_3_0", "kPreReliefT1Ps" },
	{ "PS_PreReliefSsr", "ps_3_0", "kPreReliefSsrPs" },
	{ "PS_PreReliefSsrT1", "ps_3_0", "kPreReliefSsrT1Ps" },
	{ "PS_PreCausticsLow", "ps_3_0", "kPreCausticsLowPs" }, /* the caustics into a smaller target */
	{ "PS_PreCausticsLowNS", "ps_3_0", "kPreCausticsLowNsPs" },
	{ "PS_PreCausticsLowT1", "ps_3_0", "kPreCausticsLowT1Ps" },
	{ "PS_PreCausticsLowT1NS", "ps_3_0", "kPreCausticsLowT1NsPs" },
	{ "PS_PrePass", "ps_3_0", "kPrePassPs" }, /* both */
	{ "PS_PrePassNS", "ps_3_0", "kPrePassNsPs" },
	{ "PS_PrePassT1", "ps_3_0", "kPrePassT1Ps" },
	{ "PS_PrePassT1NS", "ps_3_0", "kPrePassT1NsPs" },
	{ "PS_WaterDraw", "ps_3_0", "kWaterDrawPs" }, /* the "which water draw" debug view */
};
#define N(a) (sizeof(a) / sizeof((a)[0]))
static const Effect kEffects[] = {
	{ "core", "src/core/shaders/geoprep.hlsl", "src/core/shaders_gen.h", "core", kCore, N(kCore) },
	{ "ao", "src/shaders/ao.hlsl", "src/shaders_gen.h", NULL, kAo, N(kAo) },
	{ "ssgi", "src/ssgi/shaders/ssgi.hlsl", "src/ssgi/shaders_gen.h", "ssgi", kSsgi, N(kSsgi) },
	{ "vol", "src/vol/shaders/volumetrics.hlsl", "src/vol/shaders_gen.h", "vol", kVol, N(kVol) },
	{ "taa", "src/taa/shaders/taa.hlsl", "src/taa/shaders_gen.h", "taa", kTaa, N(kTaa) },
	{ "mb", "src/mb/shaders/motionblur.hlsl", "src/mb/shaders_gen.h", "mb", kMb, N(kMb) },
	{ "water", "src/water/shaders/water.hlsl", "src/water/shaders_gen.h", "water", kWater, N(kWater) },
};

static PFN_Compile g_compile;
static PFN_Disasm g_disasm;

#define COMPILE_FLAGS (1u << 15) /* D3DCOMPILE_OPTIMIZATION_LEVEL3 */

/* The effect's HLSL, zero terminated (to be freed), or NULL. */
static char* ReadSource(const Effect* e, long* size)
{
	FILE* in = fopen(e->hlsl, "rb");
	if (!in)
		return printf("cannot read %s (run from the repo root)\n", e->hlsl), NULL;
	fseek(in, 0, SEEK_END);
	*size = ftell(in);
	fseek(in, 0, SEEK_SET);
	char* src = (char*)malloc(*size + 1);
	if (!src || fread(src, 1, *size, in) != (size_t)*size)
		return fclose(in), free(src), printf("cannot read %s\n", e->hlsl), NULL;
	src[*size] = 0;
	fclose(in);
	return src;
}

/* FNV-1a, 64 bits. Without the carriage returns: git may check the same file out with or without. */
static unsigned long long Hash(unsigned long long h, const char* s)
{
	for (; *s; s++)
		if (*s != '\r')
			h = (h ^ (unsigned char)*s) * 0x100000001B3ull;
	return (h ^ 0xFF) * 0x100000001B3ull; /* where one string ends and the next begins */
}

/* The header's line with the hash of all it is made from: the source, and the table and flags above. */
static void HashLine(const Effect* e, const char* src, char* line, size_t n)
{
	char flags[16];
	snprintf(flags, sizeof(flags), "%u", COMPILE_FLAGS);
	unsigned long long h = Hash(Hash(0xCBF29CE484222325ull, src), flags);
	for (size_t s = 0; s < e->count; s++)
		h = Hash(Hash(Hash(h, e->shaders[s].entry), e->shaders[s].profile), e->shaders[s].name);
	snprintf(line, n, "// Source hash: %08lX%08lX (checked by build.sh)", (unsigned long)(h >> 32), (unsigned long)(h & 0xFFFFFFFFu));
}

/* Returns 0 if the header was made from the HLSL file as it is now. */
static int Check(const Effect* e)
{
	long size;
	char* src = ReadSource(e, &size);
	if (!src)
		return 1;
	char want[96], line[256];
	HashLine(e, src, want, sizeof(want));
	free(src);
	FILE* f = fopen(e->header, "r");
	if (!f)
		return printf("%s is missing: run tools/gen_shaders.exe %s\n", e->header, e->id), 1;
	int same = 0;
	for (int i = 0; i < 5 && !same && fgets(line, sizeof(line), f); i++) /* it is near the top */
	{
		line[strcspn(line, "\r\n")] = 0;
		same = strcmp(line, want) == 0;
	}
	fclose(f);
	if (!same)
		printf("%s is out of date: %s (or its list in tools/gen_shaders.c) has changed since; run tools/gen_shaders.exe %s\n", e->header, e->hlsl,
			e->id);
	return !same;
}

/* Returns 0 on success; on a compile error the header is deleted. */
static int Generate(const Effect* e)
{
	long size;
	char* src = ReadSource(e, &size);
	if (!src)
		return 1;
	char hash[96];
	HashLine(e, src, hash, sizeof(hash));

	FILE* f = fopen(e->header, "w");
	if (!f)
		return free(src), printf("cannot write %s\n", e->header), 1;
	printf("== %s -> %s\n", e->hlsl, e->header);
	fprintf(f, "// Generated from %s by tools/gen_shaders.c - do not edit.\n%s\n#pragma once\n#include <windows.h>\n", e->hlsl, hash);
	if (e->ns)
		fprintf(f, "\nnamespace %s\n{\n", e->ns);
	for (size_t s = 0; s < e->count; s++)
	{
		const Shader* sh = &e->shaders[s];
		Blob *code = NULL, *err = NULL, *dis = NULL;
		HRESULT hr = g_compile(src, size, e->hlsl, NULL, NULL, sh->entry, sh->profile, COMPILE_FLAGS, 0, &code, &err);
		if (FAILED(hr))
		{
			printf("%s: compile failed:\n%s\n", sh->entry, err ? (const char*)err->v->GetBufferPointer(err) : "?");
			fclose(f);
			remove(e->header);
			free(src);
			return 1;
		}
		if (err)
			printf("%s: %s\n", sh->entry, (const char*)err->v->GetBufferPointer(err));
		const unsigned int* p = (const unsigned int*)code->v->GetBufferPointer(code);
		size_t n = code->v->GetBufferSize(code) / 4;
		g_disasm(p, n * 4, 0, NULL, &dis);
		const char* text = (const char*)dis->v->GetBufferPointer(dis);
		const char* slots = strstr(text, "// approximately");
		printf("%-16s %s  %s", sh->entry, sh->profile, slots ? slots : "\n");
		fprintf(f, "\n/* %s (%s)\n%s*/\n", sh->entry, sh->profile, text);
		fprintf(f, "static const DWORD %s[] = {", sh->name);
		for (size_t i = 0; i < n; i++)
			fprintf(f, "%s0x%08X,", i % 8 ? " " : "\n\t", p[i]);
		fprintf(f, "\n};\n");
	}
	if (e->ns)
		fprintf(f, "\n} // namespace %s\n", e->ns);
	fclose(f);
	free(src);
	return 0;
}

/* Whether effect e was asked for: named in the arguments from `first` on, or none was. */
static int Wanted(const Effect* e, int argc, char** argv, int first)
{
	for (int a = first; a < argc; a++)
		if (strcmp(argv[a], e->id) == 0)
			return 1;
	return first >= argc;
}

int main(int argc, char** argv)
{
	const int check = argc > 1 && strcmp(argv[1], "--check") == 0;
	const int first = check ? 2 : 1;
	/* A mistyped name must not pass for a header that was written. */
	for (int a = first; a < argc; a++)
	{
		int known = 0;
		for (size_t k = 0; k < N(kEffects); k++)
			known |= strcmp(argv[a], kEffects[k].id) == 0;
		if (known)
			continue;
		printf("no effect is called \"%s\"; there are:", argv[a]);
		for (size_t k = 0; k < N(kEffects); k++)
			printf(" %s", kEffects[k].id);
		printf("\nnothing was done\n");
		return 2;
	}
	int failed = 0;
	if (check)
	{
		for (size_t k = 0; k < N(kEffects); k++)
			if (Wanted(&kEffects[k], argc, argv, first))
				failed += Check(&kEffects[k]);
		return failed ? 1 : 0;
	}
	HMODULE m = LoadLibraryA("d3dcompiler_47.dll");
	if (!m)
		return printf("d3dcompiler_47.dll not found\n"), 1;
	g_compile = (PFN_Compile)GetProcAddress(m, "D3DCompile");
	g_disasm = (PFN_Disasm)GetProcAddress(m, "D3DDisassemble");
	if (!g_compile || !g_disasm)
		return printf("d3dcompiler_47.dll has no D3DCompile / D3DDisassemble\n"), 1;
	for (size_t k = 0; k < N(kEffects); k++)
		if (Wanted(&kEffects[k], argc, argv, first))
			failed += Generate(&kEffects[k]);
	if (failed)
		printf("%d header(s) not written\n", failed);
	return failed ? 1 : 0;
}
