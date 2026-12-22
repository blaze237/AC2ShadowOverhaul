// AC2 water: replaces the game's water pixel shader (PS 93A7C4A2 in the 2026-12-10 dump) at its
// draws with one that refracts the scene under the surface, absorbs light with the depth of water it
// passes through, reflects the game's own planar reflection through animated wave normals, and
// lights the surface with the game's sun, shadows, ambient and fog (water.cpp).
//
// Compiled by tools/gen_shaders.c into src/water/shaders_gen.h - run it after editing this file.
//
// PS_Water runs with the game's water vertex shader (VS 98842530) and reads the game's constants
// where the game's water shader has them (the registers below are its constant table's; water.cpp
// copies them into these when a variant keeps them elsewhere). Ours are c200-c212. Samplers: the
// game's s7 (planar reflection, half resolution, screen space), s8 (z/w of the opaque scene), s12
// (world lightmap), s14 (cloud shadows), s15 (sun shadow atlas); ours s1 (a copy of the scene
// colour taken just before the first water draw of the frame), s2 / s3 (wave tiles, see PS_Waves).
// PS_WaterSSR is PS_Water with screen-space reflections over the planar one (TraceSsr). The other
// entry points are the same for the game's other water input layouts (WaterInNS, below).
//
// World space: z is up, metres. View space (g_WorldToView): z is negative in front of the camera.

// The constant registers (D3D9). tests/water/warp_test.cpp compiles this for D3D11, where every
// constant is in one buffer: there the waves pass's and the water pass's would collide, so they get
// no registers (the test sets them by name).
#ifdef WATER_D3D11
#define REG(r)
#else
#define REG(r) : register(r)
#endif

// ---- The game's constants (the water shader's registers) ---------------------------------------

float4 g_ReverseProjectionParams REG(c0);   // -1/P00, -1/P11, z/w -> view z: z = w / (zw + z)
float4 g_WorldToView[3] REG(c6);   // rows
float4 g_EyePosition REG(c12);
float4 g_FogColor REG(c16);
float4 g_FogParams REG(c17);  // start, 1/range, max amount
float4 g_AmbientCube[6] REG(c24);  // +x -x +y -y +z -z
float4 g_SunDir REG(c52);  // g_ShadowedDirect.m_Direction (towards the sun)
float4 g_SunColour REG(c53);  // g_ShadowedDirect.m_Color
float4 g_ShadowCascadesRangesMin REG(c64);
float4 g_ShadowCascadesRangesMax REG(c65);
float4 g_NormalShadowBias REG(c71);
float4 g_LightDirShadowBias REG(c72);
float4 g_ShadowFadeParams REG(c74);
float4 g_ShadowNearFar REG(c75);
float4 g_ShadowScalesX REG(c82);
float4 g_ShadowScalesY REG(c83);
float4 g_ShadowOffsetsX REG(c84);
float4 g_ShadowOffsetsY REG(c85);
float4 g_ShadowMapSize REG(c86);
float4 g_WorldLightmapParameters REG(c87);
float4 g_WorldLightmapUVParameters REG(c88);
float4 g_WorldLightmapZOffsetParameters REG(c89);
float4 g_VPosToUV REG(c100); // 1/width, 1/height
float4 g_CloudUVScaleOffset REG(c115);
float4 WaterColor REG(c138); // the material's colour of the water body
float4 DiffuseLightingColor REG(c144);
float4 SpecularColor REG(c145);
float4 ReflectionColor REG(c148);

// ---- Ours ----------------------------------------------------------------------------------------

float4 c_Tiles REG(c200); // 1 / tile A size, 1 / tile A2 size, 1 / tile B size, detail weight
float4 c_Rot REG(c201); // tile A2's rotation: cos, sin; swell weight; wave strength
float4 c_Optics REG(c202); // 1 / clarity (m), refraction, reflection distortion, sun glints
float4 c_Shore REG(c203); // edge softness (m), foam width (m), foam amount, debug view
float4 c_Rough REG(c204); // base roughness^2, sun disc^2, max specular, 1 / distance the waves' bend has faded out by (m; 0: never fades)
float4 c_Absorb REG(c205); // extinction per metre per channel at clarity 1 (relative, follows the tint), wave Fresnel (0-1)
float4 c_Tint REG(c206); // the water body's colour multipliers (1 = the game's; tint, saturation, brightness: water.cpp), the world's sea level (m; -1e5: unknown)
float4 c_Night REG(c207); // night: the water's own light x, the reflection x, how much it's night (0-1); reflection strength
float4 c_Ssr REG(c208); // screen-space reflections: strength, farthest (m), thickness (m), thickness per metre of depth
// The far reflection colour (the lagoon material's ReflectionColor2: the game blends to it with
// distance), w: 1 / the distance it's reached at (0: none, the material has one colour).
float4 c_Refl2 REG(c209);
// x: the screen-space reflections' per-frame noise offset (0..1: core::Scene_NoiseOffset, 0 without TAA).
// y: how strong the caustics are out of the sun (0-1); z: 1 when c_WorldToLight is known.
float4 c_Frame REG(c210);
// The wave Fresnel (c_Absorb.w at 0 m) with distance: x the far value minus the near one (0: the same
// everywhere), y 1 / the distance the far value is reached at (m), z the ramp's curve (1: linear;
// more: stays near the near value longer, rising late towards the far distance; less: early).
float4 c_Fresnel REG(c211);
// Caustics (PS_BedCaustics): strength, 1 / the pattern's tile size (m), how fast the pattern washes out
// with depth (1/m), 1 / the first of the pattern's depths (m).
float4 c_Caustics REG(c212);
// World to shadow space (the water vertex shader's g_WorldToLightProjVS: water.cpp), for the shade on what's
// under the water.
float4 c_WorldToLight[3] REG(c213);

sampler2D s_Reflection : register(s7);
sampler2D s_Depth      : register(s8);
sampler2D s_Lightmap   : register(s12);
sampler2D s_Cloud      : register(s14);
sampler2D s_Shadow     : register(s15);
sampler2D s_Scene      : register(s1);
sampler2D s_WaveA      : register(s2);
sampler2D s_WaveB      : register(s3);

// tests/water/warp_test.cpp runs PS_Water on D3D11 (WARP), where the pixel position is the pixel
// centre.
#ifdef WATER_D3D11
#define VPOS_T float4
#define PIXEL(v) ((v).xy - 0.5)
#else
#define VPOS_T float2
#define PIXEL(v) (v)
#endif

// The game's water vertex shader outputs (VS 98842530): see water.cpp.
struct WaterIn
{
	float4 world  : TEXCOORD2; // world position; w: distance above the clip plane (killed below 0)
	float4 tanX   : TEXCOORD3; // tangent; w: the normal in shadow space, x
	float4 tanY   : TEXCOORD4; // bitangent; w: ... y
	float4 normal : TEXCOORD5; // the mesh normal; w: ... z
	float3 toEye  : TEXCOORD6; // eye - position
	float3 shadow : TEXCOORD7; // position in shadow space
	VPOS_T vpos   : VPOS;
};

// The game's 726 water shader variants (forge archives, 2026-12-14) come in four input layouts: with
// the sun shadow (texcoord 7: the shadow-space position; the tangent frame's w: the normal in shadow
// space) or without it (out of the shadow range, or shadows off: no texcoord 7, and the sun is the
// first of g_DirectLights, which water.cpp copies to c52-53); and the layout above, or the same one
// texcoord lower (the materials with two normal maps and a sediment noise, which also use texcoord 0).
// Their entry points (PS_Water<layout>[SSR]) take their own struct and pass it on as a WaterIn.
struct WaterInNS // no shadow
{
	float4 world  : TEXCOORD2;
	float3 tanX   : TEXCOORD3;
	float3 tanY   : TEXCOORD4;
	float3 normal : TEXCOORD5;
	float3 toEye  : TEXCOORD6;
	VPOS_T vpos   : VPOS;
};
struct WaterInT1 // one texcoord lower
{
	float4 world  : TEXCOORD1;
	float4 tanX   : TEXCOORD2;
	float4 tanY   : TEXCOORD3;
	float4 normal : TEXCOORD4;
	float3 toEye  : TEXCOORD5;
	float3 shadow : TEXCOORD6;
	VPOS_T vpos   : VPOS;
};
struct WaterInT1NS
{
	float4 world  : TEXCOORD1;
	float3 tanX   : TEXCOORD2;
	float3 tanY   : TEXCOORD3;
	float3 normal : TEXCOORD4;
	float3 toEye  : TEXCOORD5;
	VPOS_T vpos   : VPOS;
};

// ---- The game's lighting, as its water shader does it --------------------------------------------

// Sun shadow: the cascade whose range holds the point, a normal offset, and a 2x2 bilinear compare
// (lit where the stored depth >= the point's), faded out past the last cascade.
float SunShadow(float3 ls, float3 lsNormal)
{
	float m = max(abs(ls.x), abs(ls.y));
	float4 inMax = (g_ShadowCascadesRangesMax - m >= 0) ? 1.0 : 0.0;
	float4 sel = (m - g_ShadowCascadesRangesMin >= 0) ? inMax : 0.0;
	float fade = saturate((m + g_ShadowFadeParams.x) * g_ShadowFadeParams.y);
	float3 p = ls + normalize(lsNormal) * dot(g_NormalShadowBias, sel);
	float depth = p.z * g_ShadowNearFar.x + g_ShadowNearFar.y + dot(g_LightDirShadowBias, sel);
	float2 uv = p.xy * float2(dot(sel, g_ShadowScalesX), dot(sel, g_ShadowScalesY)) + float2(dot(sel, g_ShadowOffsetsX), dot(sel, g_ShadowOffsetsY));
	float2 t = 1.0 / g_ShadowMapSize.xy;
	float s00 = tex2Dlod(s_Shadow, float4(uv, 0, 0)).x >= depth ? 1.0 : 0.0;
	float s10 = tex2Dlod(s_Shadow, float4(uv + float2(t.x, 0), 0, 0)).x >= depth ? 1.0 : 0.0;
	float s01 = tex2Dlod(s_Shadow, float4(uv + float2(0, t.y), 0, 0)).x >= depth ? 1.0 : 0.0;
	float s11 = tex2Dlod(s_Shadow, float4(uv + t, 0, 0)).x >= depth ? 1.0 : 0.0;
	float2 f = frac(uv * g_ShadowMapSize.xy);
	float pcf = lerp(lerp(s00, s10, f.x), lerp(s01, s11, f.x), f.y);
	return lerp(pcf, 1.0, fade);
}

// How much sun gets to a point under the water (its normal n), as the game lights it there: the shade on
// the thing itself. The water's surface in front of it is somewhere else to the sun: a wall in the shade
// of a bridge can be seen through sunlit water, and a sunlit one through shaded water. (Without the
// matrix, the surface's own shadow position is all there is.)
float3 SunUnder(WaterIn i, float3 bed, float3 n)
{
	float3 ls = i.shadow, lsN = float3(i.tanX.w, i.tanY.w, i.normal.w);
	if (c_Frame.z > 0.0)
	{
		ls = float3(dot(c_WorldToLight[0], float4(bed, 1)), dot(c_WorldToLight[1], float4(bed, 1)), dot(c_WorldToLight[2], float4(bed, 1)));
		lsN = float3(dot(c_WorldToLight[0].xyz, n), dot(c_WorldToLight[1].xyz, n), dot(c_WorldToLight[2].xyz, n));
	}
	return SunShadow(ls, lsN) * tex2D(s_Cloud, bed.xy * g_CloudUVScaleOffset.xy + g_CloudUVScaleOffset.zw).rgb;
}

float3 AmbientCube(float3 n)
{
	float3 n2 = n * n;
	float4 c = n2.x * (n.x >= 0 ? g_AmbientCube[0] : g_AmbientCube[1]) + n2.y * (n.y >= 0 ? g_AmbientCube[2] : g_AmbientCube[3]) +
		n2.z * (n.z >= 0 ? g_AmbientCube[4] : g_AmbientCube[5]);
	return c.rgb * c.a;
}

// The ambient light on the water body: the ambient cube, blended towards the world lightmap where it
// covers the point (it holds the sky occlusion of bridges, arches and narrow canals), as the game's
// shader blends them.
float3 Ambient(float3 world, float3 n, float dist, float3 albedo)
{
	float3 ambient = AmbientCube(n) * albedo;
	float2 uv = (world.xy + n.xy * g_WorldLightmapParameters.x) * g_WorldLightmapUVParameters.zw + 0.5;
	float lod = saturate((dist - g_WorldLightmapZOffsetParameters.x) / g_WorldLightmapZOffsetParameters.y);
	float4 lm = tex2Dlod(s_Lightmap, float4(uv, 0, lod));
	float h = lm.a * g_WorldLightmapParameters.w + g_WorldLightmapParameters.y;
	float w = saturate(1.0 - abs(h - world.z) * g_WorldLightmapParameters.z);
	float3 lit = lm.rgb * g_WorldLightmapUVParameters.x * w * albedo;
	return lerp(ambient, lit, saturate(dot(lit, g_WorldLightmapUVParameters.y)));
}

// ---- Waves -----------------------------------------------------------------------------------------

// A wave tile: (dh/dx, dh/dy, h, (dh/dx)^2 + (dh/dy)^2), slopes in world units; its mipmaps average
// them, so where a texel covers many waves the slope's variance (E[s^2] - E[s]^2) tells how rough
// the surface is that the pixel can't show (it widens the sun's highlight instead of aliasing).
struct Slope
{
	float2 s;   // mean slope
	float var;  // variance of the slope (both axes together)
	float h;    // height (for the foam)
};

void AddTile(inout Slope o, float4 t, float2x2 back, float w)
{
	float2 s = mul(back, t.xy);
	o.s += s * w;
	o.var += max(t.w - dot(t.xy, t.xy), 0.0) * w * w;
	o.h += t.z * w;
}

Slope Waves(float2 xy)
{
	Slope o;
	o.s = 0;
	o.var = 0;
	o.h = 0;
	float2x2 id = float2x2(1, 0, 0, 1);
	// Tile A, the main waves.
	AddTile(o, tex2D(s_WaveA, xy * c_Tiles.x), id, 1.0);
	// Tile A again, rotated and bigger: a slower swell under it that hides the tiling. Its slopes are
	// in its own rotated frame; R^T turns them back (scaling a wave up keeps its slope).
	float2x2 r = float2x2(c_Rot.x, -c_Rot.y, c_Rot.y, c_Rot.x);
	AddTile(o, tex2D(s_WaveA, mul(r, xy) * c_Tiles.y), transpose(r), c_Rot.z);
	// Tile B, the ripples.
	AddTile(o, tex2D(s_WaveB, xy * c_Tiles.z), id, c_Tiles.w);
	o.s *= c_Rot.w;
	o.var *= c_Rot.w * c_Rot.w;
	o.h *= c_Rot.w;
	return o;
}

// ---- PS_Water --------------------------------------------------------------------------------------

float ViewZ(float zw) // positive metres in front of the camera
{
	return -g_ReverseProjectionParams.w / (zw + g_ReverseProjectionParams.z);
}

float3 ToView(float3 v)
{
	return float3(dot(g_WorldToView[0].xyz, v), dot(g_WorldToView[1].xyz, v), dot(g_WorldToView[2].xyz, v));
}

// Night: the game's water is physically dark at night (its colour lit by a dim moon and sky), which
// reads as black against the art style's lit facades, and its reflections of shadowed walls darker
// still. water.cpp works out how much it's night from the game's clock and multiplies the water's
// scattered light and foam (c_Night.x) and its reflection (c_Night.y) by 1 + the settings times that:
// the day is untouched at any setting. What's seen through the water isn't lifted (it's the scene's
// own light, and lifting it would show the canal bed brighter than the ground beside it).
float NightLift()
{
	return c_Night.x;
}

// ---- Screen-space reflections (PS_WaterSSR) ---------------------------------------------------------
//
// The game's planar reflection is half resolution and leaves out much of the scene (it's drawn with
// fewer objects and less detail), so PS_WaterSSR traces the reflected view ray through the scene's
// own depth (s8) and takes the colour where it meets something from the scene copy (s1: the opaque
// scene and the sky, no water), over the planar reflection by how sure the hit is.
//
// The ray is marched in even steps across the screen, not along the ray: from the water to where
// the ray leaves the screen (or passes the camera's near plane, or c_Ssr.y metres), so a jetty post
// a metre away and a hillside a kilometre away get the same share of the steps. Along the screen
// line, uv moves linearly and so does 1 / view depth (perspective), which gives the ray's depth at
// each step. A hit is the ray passing behind the scene's surface by less than a thickness (the
// depth the ray covers in the step, plus a little: the depth buffer has no back faces), then halved
// down to the surface. The steps start a fraction of a step along, different for each pixel (jit:
// interleaved gradient noise): with the same steps for every pixel, something thinner than a step (a
// railing, a ledge, a bridge deck) was found by some rows of water and stepped over by the next, in
// bands that moved with the camera. While TAA runs the fraction also changes every frame (c_Frame.x)
// for it to average; without TAA it's the same every frame (no flicker). The last step always lands
// on the far end (the steps are a 23rd of the way, the last one held there): distant scenery near
// the end of the ray is found as with even steps. Misses leave the planar one (the sky, distant
// scenery without depth); hits fade near the screen's edges and for rays turned back towards the
// camera (what they'd show is mostly off screen).

#define SSR_STEPS 24
#define SSR_REFINE 5

float SceneViewZ(float2 uv)
{
	float zw = tex2Dlod(s_Depth, float4(uv, 0, 0)).x;
	return zw >= 0.99999 ? 1e6 : ViewZ(zw); // the sky: never hit
}

// rgb: the scene where the reflected ray meets it; a: how sure (0 = a miss).
float4 TraceSsr(float3 Pv, float3 Rv, float2 Ph, float jit)
{
	// The far end: c_Ssr.y metres, or before the near plane for a ray coming back at the camera.
	float tEnd = c_Ssr.y;
	if (Rv.z > 1e-4)
		tEnd = min(tEnd, (-0.2 - Pv.z) / Rv.z);
	float3 Q = Pv + Rv * tEnd;
	float iz0 = 1.0 / -Pv.z, iz1 = 1.0 / -Q.z;
	float2 uv0 = Pv.xy * Ph * iz0 + 0.5, uv1 = Q.xy * Ph * iz1 + 0.5; // Ph: see Water()
	// Clipped where the line leaves the screen: the way to the edge it heads for over its speed that
	// way. Both are positive, so a line that hardly moves along an axis (calm water, a level camera)
	// never leaves that way, whichever sign the rounding gives it.
	float2 d = uv1 - uv0;
	float2 sExit = (d >= 0 ? 1.0 - uv0 : uv0) / max(abs(d), 1e-6);
	float sEnd = saturate(min(sExit.x, sExit.y));
	float sPrev = 0.0, sHit = -1.0, zPrev = -Pv.z;
	[loop] for (int k = 1; k <= SSR_STEPS; k++)
	{
#ifdef WATER_SSR_EVEN
		float sk = sEnd * k * (1.0 / SSR_STEPS); // tests/water/warp_test.cpp: the even steps, to compare
#else
		float sk = sEnd * saturate((k - jit) * (1.0 / (SSR_STEPS - 1)));
#endif
		float zr = 1.0 / lerp(iz0, iz1, sk);
		float zs = SceneViewZ(lerp(uv0, uv1, sk));
		// The step's depths, zPrev to zr, reach into the surface's zs to zs + thickness. (For a ray
		// coming back towards the camera zr is the nearer end.)
		if (zr > zs && min(zr, zPrev) - zs < c_Ssr.z + c_Ssr.w * zr)
		{
			sHit = sk;
			break;
		}
		sPrev = sk;
		zPrev = zr;
	}
	// Nothing met: no reflection from here, the game's planar one shows (as without these). Not what
	// the screen shows at the ray's far end: near the horizon that's empty (the cleared target, the sky
	// dome's bottom, no lagoon bed) more often than the sky, a lavender band across the distant water.
	if (sHit < 0.0)
		return 0;
	float hi = sHit;
	{
		// Halve the last step down to the surface.
		float lo = sPrev;
		[loop] for (int r = 0; r < SSR_REFINE; r++)
		{
			float mid = 0.5 * (lo + hi);
			if (1.0 / lerp(iz0, iz1, mid) > SceneViewZ(lerp(uv0, uv1, mid)))
				hi = mid;
			else
				lo = mid;
		}
	}
	float2 uvHit = lerp(uv0, uv1, hi);
	float2 edge = min(uvHit, 1.0 - uvHit);
	float conf = saturate(min(edge.x, edge.y) * 10.0); // the screen's edges
	conf *= saturate(1.0 - Rv.z * 2.5);                 // back towards the camera
	return float4(tex2Dlod(s_Scene, float4(uvHit, 0, 0)).rgb, conf);
}

// ---- PS_Water --------------------------------------------------------------------------------------

float4 Water(WaterIn i, bool ssr, bool shadowed)
{
	clip(i.world.w);
	float3 world = i.world.xyz;
	float dist = length(i.toEye);
	float3 V = i.toEye / dist;
	// The mesh's normal (turned up if it points down), for the depth under the surface; the surface
	// is shaded as flat (straight up) unless the mesh is deliberately sloped (over ~15 degrees). Big
	// lagoons are two meshes, a far plane rising a little towards the horizon crossing the detailed
	// near pieces at a slight angle: shaded by their own normals they'd differ where they meet.
	float3 Nm = normalize(i.normal.xyz);
	Nm = Nm.z < 0.0 ? -Nm : Nm;
	float3 Ng = Nm.z > 0.966 ? float3(0, 0, 1) : Nm;

	// The surface: wave slopes in world x / y. Big lagoons are two meshes that meet at a slight angle
	// (the far plane crosses the near pieces and rises above them towards the horizon), and a grazing
	// view ray meets two surfaces a few centimetres apart metres apart: waves placed on each mesh would
	// differ where they meet. So water near the world's sea level (c_Tint.w) takes its waves where the
	// view ray meets that level, not on the mesh, by at most a quarter of its distance nearer or
	// further. The allowance shrinks to none as the mesh gets 1 to 2 m off the level, so the rising far
	// plane and water at other heights (rivers) keep their own positions, with no line between. (Never
	// a switch: one shows as a line, and the sea level itself is unreachable near the horizon.)
	// seaScale: that point's distance along the view ray over the mesh's (the screen-space reflection
	// starts there too, if it's not under the mesh).
	float seaA = 0.25 * saturate(2.0 - abs(world.z - c_Tint.w));
	float seaScale = clamp((world.z + i.toEye.z - c_Tint.w) / max(i.toEye.z, 1e-3), 1.0 - seaA, 1.0 + seaA);
	float2 wxy = world.xy + i.toEye.xy * (1.0 - seaScale);
	Slope w = Waves(wxy);
	// Far out the lagoon's far plane rises above the eye and is seen from below (V.z <= 0): its
	// reflected ray would go down into the water, and the screen-space reflection would find nothing
	// across all of the distant water. Shaded as seen at a grazing angle from just above instead (as the
	// sea at the horizon is). Barely changes V's length, so it's left as it is.
	V.z = max(V.z, 0.01);
	float3 N = normalize(Ng + float3(-w.s, 0));
	float NdotV = saturate(dot(N, V));

	// Screen, depths.
	float2 px = PIXEL(i.vpos);
	float2 uv = (px + 0.5) * g_VPosToUV.xy;
	float zWater = -dot(g_WorldToView[2], float4(world, 1.0));
	// (The sky's z/w is as far as can be: without it, water near the far plane would be as shallow as
	// its depth to the far plane, with a soft edge and foam: a white line along the horizon.)
	float zBottom = SceneViewZ(uv);
	// The scene nearer than the water where the water is drawn (and so passed the depth test): the
	// depth target holds something the depth buffer doesn't, or can't tell them apart so far away.
	// The game's shader takes the size of the difference either way, never no depth; here it's deep.
	zBottom = zBottom < zWater - 0.5 ? 1e6 : zBottom;
	float2 Ph = float2(0.5, -0.5) / abs(g_ReverseProjectionParams.xy); // view -> uv: xy * Ph / -z + 0.5
	// The wave normal's tilt from the mesh, in view space: which way the waves bend things on screen.
	float3 tilt = ToView(N - Ng);
	float2 tiltScreen = tilt.xy * Ph;

	// Refraction: what lies under the surface is seen shifted by the waves, more through deeper water
	// (a few metres at most; the bend is about a quarter of the slope). Where the shifted pixel shows
	// something that isn't under the water (a boat, a post, Ezio's legs, a wall above the waterline),
	// the straight view is used: the shifted pixel's depth must lie beyond the water surface there,
	// whose depth is this pixel's carried along the surface's screen-space gradient.
	float2 zWaterGrad = float2(ddx(zWater), ddy(zWater));
	// The water's depth under this pixel: how far the straight view ray runs under the surface before
	// it meets the bottom, times how steeply it descends.
	float toRay = dist / max(zWater, 1e-3); // view depth -> distance along the ray
	float cosV = max(dot(Ng, V), 1e-3);
	// The depth under the surface: the view ray's length under it times the cosine of its angle to
	// the surface. Big lagoons are two meshes: a large far plane that rises towards the horizon
	// (above the eye far out: seen from below by "straight down") crossing the detailed near pieces
	// at a slight angle (where the mesh's normal turns away from the eye). Either cosine alone goes
	// to 0 somewhere, and with it the depth: a see-through, undimmed surface (a white line, a bright
	// horizon). So the larger of the two, and never under 0.02: deep water is never no depth (the
	// game's shader takes the size of the depth difference, never 0 either).
	float cosD = max(max(saturate(dot(Nm, V)), V.z), 0.02);
	float depthV = max(zBottom - zWater, 0.0) * toRay * cosD;
	// The waves' bend fades smoothly to none by the fade distance: far away a pixel covers many waves,
	// and the few slopes it lands on change every frame, so the bend flickers. Off (c_Rough.w 0): no fade.
	float bendFade = saturate(1.0 - dist * c_Rough.w);
	bendFade *= bendFade;
	float2 refrOffset = tiltScreen * c_Optics.y * bendFade * min(depthV, 3.0) / max(zWater, 0.5);
	float2 uvR = uv + clamp(refrOffset, -0.08, 0.08);
	float zR = SceneViewZ(uvR);
	float zWaterR = zWater + dot((uvR - uv) / g_VPosToUV.xy, zWaterGrad);
	// The two views' colours are blended where the test is in between, not their positions: a
	// position in between is one nothing tested, and could land on the very post it had to avoid.
	float useR = saturate((zR - zWaterR) * 10.0 - 0.5);
	float3 refr = lerp(tex2Dlod(s_Scene, float4(uv, 0, 0)).rgb, tex2Dlod(s_Scene, float4(uvR, 0, 0)).rgb, useR);
	// How far light from what's seen there travels under water: its depth there over the cosine of the
	// refracted ray (Snell, water 1.333: light enters steeper than the view grazes the surface, so at
	// most 1.5 x the depth, never the metres the straight view ray runs at a grazing angle). The depth
	// is blended like the colours: where the shifted view is rejected, it's the depth straight down
	// here (bottom and water surface both at this pixel, not the water extrapolated to the other).
	float depthR = max(lerp(zBottom - zWater, zR - zWaterR, useR), 0.0) * toRay * cosD;
	float sinI2 = 1.0 - NdotV * NdotV;
	float path = depthR / sqrt(1.0 - sinI2 / 1.777);

	// Lighting: the game's sun with its shadow map and cloud shadows, its ambient and lightmap.
	// (The variants without the sun shadow have no cloud shadows either.)
	float shadow = 1.0;
	float3 cloud = 1.0;
	if (shadowed)
	{
		shadow = SunShadow(i.shadow, float3(i.tanX.w, i.tanY.w, i.normal.w));
		cloud = tex2D(s_Cloud, world.xy * g_CloudUVScaleOffset.xy + g_CloudUVScaleOffset.zw).rgb;
	}
	float3 sun = g_SunColour.rgb * shadow * cloud;
	float3 L = g_SunDir.xyz;
	float aboveHorizon = saturate((dot(Ng, L) + 0.05) * 50.0);

	// The water body: light scattered back up out of the water (the material's colour lit by the sky
	// and the sun) where the view ray doesn't reach the bottom; the bottom, seen through it, dimmed by
	// absorption along the ray (red first: green-blue water). Clarity is how far one sees through it.
	float3 albedo = WaterColor.rgb * c_Tint.rgb;
	float lift = NightLift();
	float3 body = (Ambient(world, Ng, dist, albedo) + albedo * DiffuseLightingColor.rgb * sun * saturate(dot(Ng, L))) * lift;
	float3 T = exp(-c_Absorb.rgb * c_Optics.x * path);
	float3 under = refr * T + body * (1.0 - T);

	// Reflection: the game's planar reflection, bent by the waves; tinted by the material.
	// The waves' bend fades out far away (from about 100 m, half by 200 m): there a pixel covers many
	// waves, and the few slopes it lands on change every frame, so the bend flickers.
	float2 uvRefl = uv + clamp(tiltScreen * c_Optics.z * bendFade / max(zWater * 0.25, 1.0), -0.06, 0.06);
	float3 refl = tex2D(s_Reflection, uvRefl).rgb;
	float4 hit = 0;
	if (ssr)
	{
		// The reflected view ray through the waves (as bent as the planar reflection's distortion
		// setting bends that one), in world space then view space. Rays turned down into the water by
		// steep waves at grazing angles fade out: they'd find the bottom, not a reflection.
		float3 Ns = normalize(Ng + float3(-w.s * (c_Optics.z * bendFade), 0));
		float3 R = reflect(-V, Ns);
		// From where the view ray meets the sea level, like the waves: the same on both meshes. But
		// never further than the mesh: water above the sea level (a canal a metre up) would start the
		// ray under its surface, where the bed at shallow edges and steps counts as a hit at once.
		float3 Pv = float3(dot(g_WorldToView[0], float4(world, 1.0)), dot(g_WorldToView[1], float4(world, 1.0)), -zWater) * min(seaScale, 1.0);
		float jit = frac(52.9829189 * frac(dot(px, float2(0.06711056, 0.00583715))) + c_Frame.x);
		hit = TraceSsr(Pv, normalize(ToView(R)), Ph, jit);
		hit.a *= saturate(dot(R, Ng) / cosV * 4.0); // relative to the unbent reflection: grazing views keep theirs
		refl = lerp(refl, hit.rgb, hit.a * c_Ssr.x);
	}
	refl *= lerp(ReflectionColor.rgb, c_Refl2.rgb, pow(saturate(dist * c_Refl2.w), 0.9));
	// Fresnel (Schlick, water's 2%): the calm surface's, moved towards the wave normal's by the wave
	// Fresnel setting (c_Absorb.w; at grazing angles the slopes turned towards the eye show what's
	// under the water through most of the reflection, in patches where the waves are strong), times
	// the reflection strength setting (c_Night.w), at most 1. The wave Fresnel setting changes with
	// distance from its near value to its far one (c_Fresnel).
	float Fcalm = 0.02 + 0.98 * pow(1.0 - cosV, 5.0);
	float waveF = saturate(c_Absorb.w + c_Fresnel.x * pow(saturate(dist * c_Fresnel.y), c_Fresnel.z));
	float F = saturate(lerp(Fcalm, 0.02 + 0.98 * pow(1.0 - NdotV, 5.0), waveF) * c_Night.w);
	// The night lift on the reflection.
	float Fl = F * c_Night.y;

	// Sun glints: Beckmann highlight over the wave normal, as wide as the slopes the pixel averages
	// (their variance), the sun's disc and a little base roughness.
	float3 H = normalize(L + V);
	float NdotH = saturate(dot(N, H));
	float NdotL = saturate(dot(N, L));
	float m2 = c_Rough.x + c_Rough.y + w.var;
	float c2 = max(NdotH * NdotH, 1e-4);
	float FH = 0.02 + 0.98 * pow(1.0 - saturate(dot(H, V)), 5.0);
	// Cook-Torrance, D F / (4 NdotL NdotV) times NdotL (its NdotLs cancelled), with Beckmann's
	// D = exp((c2 - 1) / (c2 m2)) / (pi m2 c2^2): one division for both.
	float spec = FH * NdotL * exp((c2 - 1.0) / (c2 * m2)) / (4.0 * 3.14159265 * m2 * c2 * c2 * max(NdotV, 0.05));
	float3 glint = min(spec * c_Optics.w, c_Rough.z) * sun * SpecularColor.rgb * aboveHorizon;

	// Foam where the water meets walls and steps: a thin band broken up by the wave height.
	float edge = depthV;
	float foamBand = saturate(1.0 - edge / max(c_Shore.y, 1e-3));
	float foam = saturate(foamBand * foamBand * (0.6 + 3.0 * w.h) * c_Shore.z);
	float3 foamColour = (AmbientCube(Ng) + sun * saturate(dot(Ng, L))) * 0.6 * lift;

	// Together, then the game's fog. The scene copy under the water is already fogged to its own
	// depth, so fog only goes over what the water adds (and the share of the view it hides).
	float tw = (1.0 - F) * (1.0 - foam);
	float3 Tw = T * tw;
	float3 rest = body * (1.0 - T) * tw + refl * Fl * (1.0 - foam) + glint + foamColour * foam;
	float fog = saturate((dist - g_FogParams.x) * g_FogParams.y) * g_FogParams.z;
	float3 colour = refr * Tw + lerp(rest, g_FogColor.rgb * (1.0 - Tw), fog);

	// Soft where the water meets what's under it, so the edge never shows a line.
	float alpha = saturate(edge / max(c_Shore.x, 1e-3));

	int view = (int)c_Shore.w;
	// The caustics alone (0.5: no change), or what's under the water with its marks: PS_BedCaustics has put
	// them in the scene copy.
	if (!ssr && (view == 7 || view == 8))
		return float4(tex2Dlod(s_Scene, float4(uv, 0, 0)).rgb, 1);
	if (!ssr && view == 1)
		return float4(N * 0.5 + 0.5, 1);
	if (!ssr && view == 2)
		return float4(saturate(path / 4.0), saturate(depthV / 4.0), foam, 1);
	if (!ssr && view == 3)
		return float4(under, 1);
	if (!ssr && view == 4)
		return float4(refl * Fl + glint, 1);
	if (view == 5) // what the screen-space reflections found, at full strength; magenta: no hit (or off)
		return float4(lerp(float3(0.6, 0, 0.6), hit.rgb, hit.a), 1);
	return float4(colour, alpha);
}

WaterIn FromNS(float4 world, float3 tanX, float3 tanY, float3 normal, float3 toEye, VPOS_T vpos)
{
	WaterIn o;
	o.world = world;
	o.tanX = float4(tanX, 0);
	o.tanY = float4(tanY, 0);
	o.normal = float4(normal, 0);
	o.toEye = toEye;
	o.shadow = 0;
	o.vpos = vpos;
	return o;
}

WaterIn FromT1(WaterInT1 i)
{
	WaterIn o;
	o.world = i.world;
	o.tanX = i.tanX;
	o.tanY = i.tanY;
	o.normal = i.normal;
	o.toEye = i.toEye;
	o.shadow = i.shadow;
	o.vpos = i.vpos;
	return o;
}

// The water's outputs: its colour, and its mark in TAA's water mask (core/scene.h SceneState::waterMask;
// water.cpp binds the mask as render target 1 while TAA runs, and nothing there otherwise): coverage
// and coverage times the surface's view depth, blended with the colour's alpha like the colour.
struct WaterOut
{
	float4 colour : COLOR0;
	float4 mask : COLOR1;
};

WaterOut Out(float4 c, float3 world)
{
	WaterOut o;
	o.colour = c;
	o.mask = float4(1, -dot(g_WorldToView[2], float4(world, 1.0)), 0, c.a);
	return o;
}

WaterOut PS_Water(WaterIn i)
{
	return Out(Water(i, false, true), i.world.xyz);
}

// The same with screen-space reflections over the planar one (water.cpp picks it while they're on).
WaterOut PS_WaterSSR(WaterIn i)
{
	return Out(Water(i, true, true), i.world.xyz);
}

WaterOut PS_WaterNS(WaterInNS i)
{
	return Out(Water(FromNS(i.world, i.tanX, i.tanY, i.normal, i.toEye, i.vpos), false, false), i.world.xyz);
}

WaterOut PS_WaterNSSSR(WaterInNS i)
{
	return Out(Water(FromNS(i.world, i.tanX, i.tanY, i.normal, i.toEye, i.vpos), true, false), i.world.xyz);
}

WaterOut PS_WaterT1(WaterInT1 i)
{
	return Out(Water(FromT1(i), false, true), i.world.xyz);
}

WaterOut PS_WaterT1SSR(WaterInT1 i)
{
	return Out(Water(FromT1(i), true, true), i.world.xyz);
}

WaterOut PS_WaterT1NS(WaterInT1NS i)
{
	return Out(Water(FromNS(i.world, i.tanX, i.tanY, i.normal, i.toEye, i.vpos), false, false), i.world.xyz);
}

WaterOut PS_WaterT1NSSSR(WaterInT1NS i)
{
	return Out(Water(FromNS(i.world, i.tanX, i.tanY, i.normal, i.toEye, i.vpos), true, false), i.world.xyz);
}

// ---- Caustics --------------------------------------------------------------------------------------
//
// The sun's light, bent by the waves, gathers into a net of bright lines on what's under the water.
// The pattern: a grid of points over a wave tile (the surface), each carried to where the light
// entering there lands at some depth below, drawn with additive blending; a triangle of light that
// lands squeezed to half its area is twice as bright (VS_CausticsSplat / PS_CausticsSplat). Folded
// parts of the grid land over each other and add up, which gives the sharp lines and cusps. No light is
// gained or lost: the pattern's mean is 1. One texture holds it at four depths (a channel each,
// CAUSTIC_RATIO apart), wrapped, with mipmaps (PS_CausticsFilter).
//
// PS_BedCaustics lays it on the scene copy under the water: each water mesh is drawn once more, into
// the copy, before its own draw (water.cpp: the pre-pass), multiplying what's there. PS_Water then
// refracts and absorbs it with the rest of what's under the surface.

#define CAUSTIC_RATIO 2.5 // waves.h kCausticRatio

float4 c_Splat REG(c0); // the chunk's first cell x, y; 1 / cells across the tile; landing shift (tiles) per slope
float4 c_SplatSize REG(c1); // the pattern's pixels across
float4 c_CausticsFilter REG(c0); // 1 / pixels across, the taps' offset (uv), the source's mip level, the sun's blur (uv; 0: none)
sampler2D s_CausticWaves : register(s0); // vertex sampler 0: the slopes of the waves
sampler2D s_CausticSource : register(s0);
sampler2D s_Caustics : register(s1); // the pattern, in place of the scene copy (the pre-pass's target)

#ifdef WATER_D3D11
#define POSITION_T SV_Position
#else
#define POSITION_T POSITION
#endif
struct SplatOut
{
	float2 surface : TEXCOORD0; // where on the surface the light entered (tiles)
	float4 pos : POSITION_T;
};

SplatOut VS_CausticsSplat(float2 cell : POSITION)
{
	SplatOut o;
	// The slope tile has a texel per cell: read at its centre.
	o.surface = (cell + c_Splat.xy + 0.5) * c_Splat.z;
	float2 slope = tex2Dlod(s_CausticWaves, float4(o.surface, 0, 0)).xy;
	// Light bends towards the crests (the surface is a lens there). The grid reaches an eighth of a tile
	// past the edges, for what lands across them.
	float2 p = o.surface + clamp(slope * c_Splat.w, -0.12, 0.12);
	o.pos = float4(p.x * 2.0 - 1.0, 1.0 - p.y * 2.0, 0, 1);
#ifndef WATER_D3D11
	o.pos.xy += float2(-1.0, 1.0) / c_SplatSize.x; // D3D9's pixel centres
#endif
	return o;
}

// The surface's area over the area it lights here (both constant over a triangle).
float4 PS_CausticsSplat(float2 surface : TEXCOORD0) : COLOR0
{
	float2 dx = ddx(surface), dy = ddy(surface);
	return min(abs(dx.x * dy.y - dx.y * dy.x) * c_SplatSize.x * c_SplatSize.x, 50.0);
}

// Each mip level from the one above; level 0 from the light as it landed, the two deeper patterns blurred
// by the sun's disc (1-2 cm: it isn't a point), which also evens out the thinnest slivers of the grid.
float4 PS_CausticsFilter(VPOS_T vpos : VPOS) : COLOR0
{
	float2 uv = (PIXEL(vpos) + 0.5) * c_CausticsFilter.x;
	float o = c_CausticsFilter.y, l = c_CausticsFilter.z;
	float4 c = 0.25 * (tex2Dlod(s_CausticSource, float4(uv + float2(o, o), 0, l)) + tex2Dlod(s_CausticSource, float4(uv + float2(-o, o), 0, l)) +
		tex2Dlod(s_CausticSource, float4(uv + float2(o, -o), 0, l)) + tex2Dlod(s_CausticSource, float4(uv + float2(-o, -o), 0, l)));
	float4 ring = 0;
	[unroll] for (int k = 0; k < 8; k++)
	{
		float2 d;
		sincos(k * 0.785398, d.y, d.x);
		// The third depth's disc is 2 / 5 of the deepest's.
		ring.a += tex2Dlod(s_CausticSource, float4(uv + d * c_CausticsFilter.w, 0, l)).a;
		ring.b += tex2Dlod(s_CausticSource, float4(uv + d * c_CausticsFilter.w * 0.4, 0, l)).b;
	}
	c.ba = c_CausticsFilter.w > 0.0 ? lerp(c.ba, ring.ba / 8.0, 0.7) : c.ba;
	return c;
}

// The pattern `depth` below the surface (in the pattern's scale): between the two nearest of its
// depths; at less than the first it fades to none (light can't have gathered yet).
float CausticAt(float4 c, float depth)
{
	float x = depth * c_Caustics.w;
	float k = clamp(log2(max(x, 1e-4)) / log2(CAUSTIC_RATIO), 0.0, 3.0);
	float4 w = saturate(1.0 - abs(k - float4(0, 1, 2, 3)));
	return lerp(1.0, dot(c, w), saturate(x));
}

// Half of what the scene under the water is multiplied by (the blend doubles it: 2 x source x target).
float4 BedCaustics(WaterIn i, bool shadowed)
{
	clip(i.world.w);
	float2 uv = (PIXEL(i.vpos) + 0.5) * g_VPosToUV.xy;
	float zWater = -dot(g_WorldToView[2], float4(i.world.xyz, 1.0));
	float zBottom = SceneViewZ(uv);
	float3 bed = i.world.xyz - i.toEye * (zBottom / max(zWater, 1e-3) - 1.0);
	float depth = i.world.z - bed.z;
	// Which way what's there faces (the scene's own normals aren't kept), towards the eye.
	float3 n = cross(ddx(bed), ddy(bed));
	n = dot(n, i.toEye) < 0.0 ? -n : n;
	n /= max(length(n), 1e-9);
	// The way to the sun under water (Snell): steeper than above it.
	float3 L = g_SunDir.xyz;
	float2 h = L.xy / 1.333;
	float3 Lw = float3(h, sqrt(1.0 - min(dot(h, h), 0.9)));
	// Where this point's light would have come in through calm water, and the pattern there. Red is bent a
	// little less than blue (exaggerated: really 2% between them), which edges the lines with colour.
	float2 shift = Lw.xy / Lw.z * depth;
	float2 at = (bed.xy + shift) * c_Caustics.y;
	float2 split = (shift * 0.012 + 0.004 * depth) * c_Caustics.y;
	float3 pattern;
	pattern.r = CausticAt(tex2D(s_Caustics, at - split), depth * 0.94);
	pattern.g = CausticAt(tex2D(s_Caustics, at), depth);
	pattern.b = CausticAt(tex2D(s_Caustics, at + split), depth * 1.06);
	// Only the sun's share of the light there gathers, not the sky's.
	float3 there = g_SunColour.rgb * saturate(L.z * 8.0);
	if (shadowed)
		there *= SunUnder(i, bed, n);
	float3 sun = there * saturate(dot(n, Lw));
	const float3 lum = float3(0.2126, 0.7152, 0.0722);
	float s = dot(sun, lum);
	float ambient = dot(AmbientCube(n), lum) + 1e-4;
	float share = s / (s + ambient);
	// In the shade, and on the sides turned away from the sun, light scattered about in the water still
	// ripples: c_Frame.y of what a level sunlit bed gets (a setting; 0: the sun's own light only).
	float open = dot(g_SunColour.rgb, lum) * Lw.z * saturate(L.z * 8.0);
	share = max(share, c_Frame.y * open / (open + ambient));
	float fog = saturate((length(i.toEye) - g_FogParams.x) * g_FogParams.y) * g_FogParams.z;
	float amount = zBottom < 1e5 && depth > 0.0 ? c_Caustics.x * share * exp(-depth * c_Caustics.z) * (1.0 - fog) : 0.0;
	// Debug view 8: what the game drew under the water, undimmed, striped (blended by alpha) by why it gets
	// no caustics: magenta, nothing in the depth target there (over the cleared target's plain colour:
	// nothing was drawn); green, facing away from the sun, and red, in shade: only c_Frame.y; blue, over
	// 10 m deep.
	float4 mark = depth > 10.0 ? float4(0, 0.2, 1, 1) : 0;
	mark = dot(there, lum) < 0.05 ? float4(1, 0, 0, 1) : mark;
	mark = dot(n, Lw) < 0.02 ? float4(0, 1, 0, 1) : mark;
	mark = zBottom >= 1e5 ? float4(1, 0, 1, 1) : mark;
	mark.a *= frac((PIXEL(i.vpos).x + PIXEL(i.vpos).y) / 48.0) < 0.12 ? 1.0 : 0.0;
	return c_Shore.w == 8.0 ? mark : float4(0.5 * max(1.0 + amount * (pattern - 1.0), 0.0), 1.0);
}

float4 PS_BedCaustics(WaterIn i) : COLOR0
{
	return BedCaustics(i, true);
}

float4 PS_BedCausticsNS(WaterInNS i) : COLOR0
{
	return BedCaustics(FromNS(i.world, i.tanX, i.tanY, i.normal, i.toEye, i.vpos), false);
}

float4 PS_BedCausticsT1(WaterInT1 i) : COLOR0
{
	return BedCaustics(FromT1(i), true);
}

float4 PS_BedCausticsT1NS(WaterInT1NS i) : COLOR0
{
	return BedCaustics(FromNS(i.world, i.tanX, i.tanY, i.normal, i.toEye, i.vpos), false);
}

// ---- PS_WaterDraw: the "which water draw" debug view -----------------------------------------------
// Each water draw in one flat colour (c_Tint here: water.cpp sets it by the draw's number).
float4 PS_WaterDraw() : COLOR0
{
	return float4(c_Tint.rgb, 1);
}

// ---- PS_Waves: one wave tile -----------------------------------------------------------------------
//
// A sum of directional waves whose wave vectors are whole numbers of cycles across the tile, so it
// tiles. water.cpp chooses them (lengths, directions round the wind, amplitudes) and moves each one's
// phase every frame by its own speed (deep water: shorter waves slower, ripples faster again).
// c0: the slope variance the level's filter took away (0 at level 0), 1 / tile size (m), 1 / the
// level's pixels. c8 on: per wave (cycles across x * 2 pi, cycles across y * 2 pi, amplitude (m),
// phase). Always WATER_WAVES of them (unrolled; water.cpp gives unused ones amplitude 0). Each mip
// level is drawn by it too, the amplitudes filtered for the level (waves.h LevelConstants).

#define WATER_WAVES 28
float4 c_WaveParams REG(c0);
float4 c_Waves[WATER_WAVES] REG(c8);

float4 VS_Fullscreen(float4 p : POSITION) : POSITION
{
	return p;
}

float4 PS_Waves(VPOS_T vpos : VPOS) : COLOR0
{
	float2 uv = (PIXEL(vpos) + 0.5) * c_WaveParams.z;
	float3 hs = 0;
	[unroll] for (int k = 0; k < WATER_WAVES; k++)
	{
		float4 wv = c_Waves[k];
		float s, c;
		sincos(dot(wv.xy, uv) + wv.w, s, c);
		hs.z += wv.z * s;
		hs.xy += wv.z * c * wv.xy;
	}
	hs.xy *= c_WaveParams.y; // d/d(uv) -> d/d(metres)
	return float4(hs, dot(hs.xy, hs.xy) + c_WaveParams.x);
}
