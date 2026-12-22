// AC2 motion blur: every pixel's motion from the camera's, then a reconstruction filter (McGuire et
// al. 2012, "A Reconstruction Filter for Plausible Motion Blur", with Jimenez 2014's tile jitter and
// split sampling) on the HDR scene colour, before bloom and tone mapping (motionblur.cpp).
//
// Compiled by tools/gen_shaders.c into src/mb/shaders_gen.h - run it after editing this file.
//
// Units: velocities are what a pixel moved over the last frame, now minus then, in pixels (x right,
// y down). The prep pass scales them by the settings, halves them and clamps them to the tile size
// K: from there on a velocity v means "blurred from -v to +v" (the streak is centred on the pixel and
// 2|v| long), as in McGuire et al.'s filter. Pixel p (integer in D3D9, the pixel centre) samples at
// uv = (p + 0.5) / size and has NDC (2p / size - 1, 1 - 2p / size).
//
// Pass order:
//   PS_Prep            per pixel: the camera's motion (reprojection from the z/w target), as the
//                      final half-velocity in pixels (faded out near the camera, see NearFade), and
//                      the linear depth
//   PS_TileMax         the longest velocity in each K x K tile (twice: across K pixels, then down K rows)
//   PS_NeighborMax     ... and in its 3 x 3 tile neighbourhood (how far blur can reach into a pixel)
//   PS_Reconstruct     samples along the neighbourhood's velocity, weighted by depth and by each
//                      sample's own velocity, into the scene colour

float4 c_Size   : register(c0); // width, height, 1/width, 1/height (of the full-res targets)
float4 c_Proj   : register(c1); // A, B (z/w = A + B / z), P00, P11 (of the jittered raster camera)
float4 c_Proj2  : register(c2); // P02, P12 (raster camera), this frame's jitter in NDC
float4 c_Reproj0 : register(c3); // rows: this frame's view space -> the previous frame's clip space (unjittered)
float4 c_Reproj1 : register(c4);
float4 c_Reproj2 : register(c5);
float4 c_Reproj3 : register(c6);
float4 c_Blur   : register(c7); // strength, shutter, 0, K (tile size = longest half-streak, pixels)
float4 c_Params : register(c8); // samples, soft depth extent (relative), debug view, 0
float4 c_Tiles  : register(c9); // tiles across, tiles down, 1 / tiles across, 1 / tiles down
float4 c_Near   : register(c10); // near fade: no blur nearer than x (m), 1 / (full blur depth - x), 0, 0
float4 c_TileDir : register(c11); // tile max: direction (1, 0 across; 0, 1 down), 1 / its source's size

sampler2D s_0 : register(s0);
sampler2D s_1 : register(s1);
sampler2D s_2 : register(s2);

// tests/mb/warp_test.cpp runs these on D3D11 (WARP), where the pixel position is the pixel centre.
#ifdef MB_D3D11
#define VPOS_T float4
#define PIXEL(v) ((v).xy - 0.5)
#else
#define VPOS_T float2
#define PIXEL(v) (v)
#endif

float2 PixUV(float2 px) { return (px + 0.5) * c_Size.zw; }
float4 Fetch(sampler2D s, float2 uv) { return tex2Dlod(s, float4(uv, 0, 0)); }

// Linear view depth (metres) from z/w; the sky and anything at or past the far plane count as far.
float LinearZ(float d)
{
	float z = c_Proj.y / (d - c_Proj.x);
	return (z > 0.0 && d < 0.99999) ? min(z, 1e4) : 1e4;
}

float4 VS_Fullscreen(float4 p : POSITION) : POSITION
{
	return p;
}

// ---- Prep: the velocity of every pixel -----------------------------------------------------------
// s_0 = z/w (point). Out: (half-velocity px, linear depth, 0).

float2 CameraVelocity(float2 p, float z)
{
	float2 ndc = float2(p.x * 2.0 * c_Size.z - 1.0, 1.0 - p.y * 2.0 * c_Size.w);
	float4 v = float4((ndc - c_Proj2.xy) / c_Proj.zw * z, z, 1.0);
	float4 clipPrev = float4(dot(c_Reproj0, v), dot(c_Reproj1, v), dot(c_Reproj2, v), dot(c_Reproj3, v));
	if (clipPrev.w < 1e-3)
		return 0;
	float2 ndcNow = ndc - c_Proj2.zw; // without the jitter, like the previous position
	return (ndcNow - clipPrev.xy / clipPrev.w) * float2(0.5, -0.5) * c_Size.xy;
}

// The reprojection takes everything on screen to stand still in the world, but the camera follows
// Ezio a few metres behind him: he (and what he rides or carries, and whoever walks beside him) keeps
// roughly his place on screen while the reprojection says he moved like the world behind him at his
// depth, and a short depth means a long streak. With no motion vectors to tell him apart, the blur
// fades out with depth instead: none nearer than c_Near.x, all of it from c_Near.x + 1 / c_Near.y on,
// a smooth step between (no visible edge where the ground passes through it). Done here, so the tile
// max, the neighbour max and the gather all see the faded velocity: a still near pixel's own blur
// is nil, and the depth weights of the gather keep the moving background behind it from smearing
// over it (a farther sample only counts within the near pixel's own, now nil, motion).
float NearFade(float z)
{
	float t = saturate((z - c_Near.x) * c_Near.y);
	return t * t * (3.0 - 2.0 * t);
}

float4 PS_Prep(VPOS_T vpos : VPOS) : COLOR0
{
	float2 p = PIXEL(vpos);
	float2 uv = PixUV(p);
	float z = LinearZ(Fetch(s_0, uv).x);
	float2 v = CameraVelocity(p, z) * (0.5 * c_Blur.x * c_Blur.y * NearFade(z)); // half: the streak runs from -v to +v
	float len = length(v);
	if (len > c_Blur.w)
		v *= c_Blur.w / len;
	return float4(v, z, 0);
}

// ---- Tiles ---------------------------------------------------------------------------------------
// The longest velocity in each K x K tile (K = c_Blur.w, at most 64), in two runs of the same shader:
// across (c_TileDir = (1, 0, 1 / width, 1 / height)): s_0 = prep, out (tiles across) x height, the
//   longest of the K pixels in each tile's stretch of the row;
// then down (c_TileDir = (0, 1, 1 / tiles across, 1 / height)): s_0 = the first run, out tiles across
//   x tiles down, the longest of the K rows in each tile.
// 2K reads per tile instead of K x K (at 4K with the longest blur, 4096 one after the other: near
// shader model 3's limit of executed instructions). Pixels past the screen's edge read the last
// row or column, as one pass would; equal lengths keep the first found (rows top to bottom, each
// left to right), so it's the same velocity.
//
// z = the spread: no velocity in the tile (then, after PS_NeighborMax, in its neighbourhood) differs
// from the longest by more than this. Kept as a running bound (Longest): when a longer one takes over,
// everything seen so far is at most the old spread + the step to the new one away from it. A camera
// turning gives nearly the same velocity everywhere, and there the gather can do with half the reads.

// Takes v (longest velocity + spread) into best.
void Longest(inout float3 best, inout float bestLen, float3 v)
{
	float l = dot(v.xy, v.xy), step = length(v.xy - best.xy);
	bool longer = l > bestLen;
	best = longer ? float3(v.xy, max(best.z + step, v.z)) : float3(best.xy, max(best.z, v.z + step));
	bestLen = longer ? l : bestLen;
}

float4 PS_TileMax(VPOS_T vpos : VPOS) : COLOR0
{
	float2 t = PIXEL(vpos);
	float K = c_Blur.w;
	float2 dir = c_TileDir.xy;
	float2 base = t * (1.0 + dir * (K - 1.0)); // the tile's first pixel along dir, t across it
	float3 best = Fetch(s_0, (min(base, c_Size.xy - 1.0) + 0.5) * c_TileDir.zw).xyz;
	float bestLen = dot(best.xy, best.xy);
	best.z *= dir.y; // the first run reads the prep, whose z is a depth
	[loop] for (int i = 1; i < 64; i++)
	{
		if (i >= K)
			break;
		float2 px = min(base + dir * i, c_Size.xy - 1.0);
		float3 v = Fetch(s_0, (px + 0.5) * c_TileDir.zw).xyz;
		v.z *= dir.y;
		Longest(best, bestLen, v);
	}
	return float4(best, 0);
}

// s_0 = tile max (point).
float4 PS_NeighborMax(VPOS_T vpos : VPOS) : COLOR0
{
	float2 t = PIXEL(vpos);
	float3 best = Fetch(s_0, (t + 0.5) * c_Tiles.zw).xyz;
	float bestLen = dot(best.xy, best.xy);
	[unroll] for (int k = 0; k < 9; k++)
	{
		float2 n = clamp(t + float2(k % 3 - 1, k / 3 - 1), 0.0, c_Tiles.xy - 1.0);
		if (k != 4)
			Longest(best, bestLen, Fetch(s_0, (n + 0.5) * c_Tiles.zw).xyz);
	}
	return float4(best, 0);
}

// ---- Reconstruction ------------------------------------------------------------------------------
// s_0 = scene colour copy (linear), s_1 = prep (point), s_2 = neighbour max (point).
// c_Params.x = samples (at most 32), .y = soft depth extent (relative), .z = debug view.

// How much of a blur reaches a distance of r times its length, all along it (soft-edged); the gather
// also uses a cone, 1 - r.
float Cylinder(float r)
{
	float t = saturate(r * 10.0 - 9.5); // 0 at 0.95, 1 at 1.05
	return 1.0 - t * t * (3.0 - 2.0 * t);
}

// Velocity: hue = direction, brightness = length (K = full).
float4 DebugView(float4 colour, float4 prep)
{
	float2 d = prep.xy / max(c_Blur.w, 1.0);
	float3 c = float3(0.5 + 0.5 * d.x, 0.5 + 0.5 * d.y, 0.5) * saturate(length(d) * 2.0 + 0.15);
	return float4(c, colour.a);
}

// Two independent values in [0, 1) per pixel (interleaved gradient noise).
float2 Noise2(float2 p)
{
	return frac(52.9829189 * frac(float2(dot(p, float2(0.06711056, 0.00583715)), dot(p + 17.0, float2(0.00583715, 0.06711056)))));
}

float4 PS_Reconstruct(VPOS_T vpos : VPOS) : COLOR0
{
	float2 p = PIXEL(vpos);
	float2 uv = PixUV(p);
	float4 cX = Fetch(s_0, uv);
	float2 n = Noise2(p);
	// The neighbourhood's velocity, from a tile picked up to a quarter tile away at random: tile
	// edges, where the neighbourhood's velocity jumps, become a fine dither instead of hard box
	// outlines (Jimenez 2014).
	float2 tile = clamp(floor((p + (n - 0.5) * 0.5 * c_Blur.w) / c_Blur.w), 0.0, c_Tiles.xy - 1.0);
	float3 nmax = Fetch(s_2, (tile + 0.5) * c_Tiles.zw).xyz;
	float2 vMax = nmax.xy;
	float4 prep = Fetch(s_1, uv);
	if (c_Params.z > 0.5)
		return DebugView(cX, prep);
	float lenMax = length(vMax);
	if (lenMax < 0.5)
		return cX;

	float2 vX = prep.xy;
	float zX = prep.z;
	float lenX = max(length(vX), 0.5);
	float ext = max(c_Params.y * zX, 0.05);
	// Shifts the sample positions per pixel so the steps don't band.
	float j = n.x - 0.5;
	// No more samples than the streak has pixels to read: each of the two directions gets every other
	// sample, over 2 x lenMax pixels, and more would only read the same pixels again. The pixel's own
	// colour keeps its share of the total.
	float S = min(c_Params.x, 2.0 * ceil(2.0 * lenMax) + 2.0);
	// Every other sample follows the pixel's own motion instead of the neighbourhood's (where it has
	// one): near things and far things streak by their own amounts, and the tiles don't all smear
	// the same way (Jimenez 2014).
	float2 vOwn = length(vX) > 0.5 ? vX : vMax;

	// Per pixel rather than per sample: 1 / the lengths and the depth extent the weights divide by, and
	// the steps along the two directions.
	float rLenX = 1.0 / lenX, rExt = 1.0 / ext;
	float tStep = 2.0 / (S + 1.0), t = (j + 1.0) * tStep - 1.0;
	float wX = rLenX * (S / c_Params.x);
	// Everything around moves alike (by the spread of the neighbourhood, see Longest): no sample's own
	// velocity or depth would change its weight visibly, so they aren't read (half of the reads).
	bool alike = nmax.z < 0.5 + 0.15 * lenMax;
	float3 sum = cX.rgb * wX;
	float total = wX;
	[loop] for (int i = 0; i < 32; i++)
	{
		if (i >= S)
			break;
		float2 dir = frac(i * 0.5) > 0.25 ? vOwn : vMax; // odd samples
		float2 pxY = clamp(floor(p + dir * t + 0.5), 0.0, c_Size.xy - 1.0);
		t += tStep;
		float2 uvY = PixUV(pxY);
		float dist = length(pxY - p); // to the pixel read (a sample rounded onto the next pixel is a pixel away)
		float rX = dist * rLenX, coneX = saturate(1.0 - rX), cylX = Cylinder(rX);
		float w = 2.0 * (coneX + cylX * cylX);
		[branch] if (!alike)
		{
			float4 pY = Fetch(s_1, uvY);
			// At least half a pixel, like lenX: the near fade leaves velocities of exactly 0, and the sample
			// on the pixel itself (dist 0) would make this 0 / 0. Below half a pixel the weights are the
			// same either way (dist is 0 or at least 1).
			float rY = dist / max(length(pY.xy), 0.5);
			float dz = (pY.z - zX) * rExt;
			float f = saturate(1.0 - dz); // Y in front of X: Y's blur reaches X if X is within Y's own motion
			float b = saturate(1.0 + dz); // Y behind X: X's blur shows Y if Y is within X's motion
			w = f * saturate(1.0 - rY) + b * coneX + Cylinder(rY) * cylX * 2.0;
		}
		sum += Fetch(s_0, uvY).rgb * w;
		total += w;
	}
	return float4(sum / total, cX.a);
}
