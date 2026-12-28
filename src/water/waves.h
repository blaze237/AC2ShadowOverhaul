// The water's wave tiles: which waves each holds (no Direct3D here, so the tests can use it).
//
// Each tile is a sum of kWaves directional waves with whole numbers of cycles across it (so it
// tiles), drawn by shaders/water.hlsl PS_Waves with their phases of the frame (WavePhase). Wavelengths
// are spread evenly in log between the tile's shortest and longest; directions round the wind (some
// of them the other way: waves bounce off the canal walls), weighted towards it. Each wave's share of
// the tile's slope (its amplitude is that over its wave number) is equal in tile A: the eye reads
// water from its slopes, and an equal share keeps both long and short waves visible. Speeds are the
// dispersion of water waves: omega^2 = g k + (surface tension / density) k^3.
//
// Tile B, the ripples, is gentler at its short end. Close up (4K, a metre or two from the water) an
// equal share made the shortest ripples (3 cm then, only 4.5 texels each on a 256 px tile) carry most
// of the surface's curvature, which is what bends reflections and refractions: crossing in every
// direction, a quarter of them running back, they made an egg-crate of standing dimples, and the
// tile's bilinear filtering put a texel-sized facet pattern on top (the curvature 16% off the waves'
// own). So its shortest ripples are 5 cm, the tiles 512 px (15 texels across them, the curvature
// within 5%), their slope share falls towards the short end (shortTilt), and they keep closer to
// the wind and seldom run back.
#pragma once

namespace water
{

enum
{
	kWaves = 28, // shaders/water.hlsl WATER_WAVES
	kTileSize = 512,
	kTileLevels = 10,
};

struct Wave
{
	float kx, ky;  // 2 pi x cycles across the tile, along x and y
	float amp;     // metres
	double omega;  // rad/s
	double phase0;
};

struct Tile
{
	float size = 1; // metres
	Wave waves[kWaves] = {};
};

// What a tile holds (lengths in metres at wave size 1).
struct Spectrum
{
	float size;      // the tile
	float shortest, longest;
	float rmsSlope;  // both axes together
	float spread;    // degrees either side of the wind
	float backShare; // the share of waves running against the wind
	float shortTilt; // a wave's slope share goes as (length / longest)^shortTilt (0 = equal shares)
	float windOffset; // degrees, added to the wind direction
	unsigned seed;
};

// Where the tiles sit (at wave size 1): tile A 10 m with waves 0.25-6 m long; tile B (the ripples)
// 1.7 m, 5-80 cm. PS_Water also samples tile A 2.63 times bigger, turned 37 degrees, at 0.7 (the
// swell).
constexpr float kTileA = 10.0f, kTileB = 1.7f;
constexpr Spectrum kSpectrumA = { kTileA, 0.25f, 6.0f, 0.07f, 100.3f, 0.25f, 0.0f, 0.0f, 0x5EA1u };
constexpr Spectrum kSpectrumB = { kTileB, 0.05f, 0.8f, 0.06f, 65.0f, 0.1f, 0.5f, 20.0f, 0xC0A57u };
constexpr float kSwellScale = 2.63f, kSwellAngle = 37.0f, kSwellWeight = 0.7f;

void BuildTile(Tile& t, const Spectrum& sp, float waveSize, float windDeg);
// Both tiles for a wave size and wind direction (degrees).
void BuildTiles(float waveSize, float windDeg, Tile& a, Tile& b);
// A wave's phase at `time` (seconds of wave time), in [0, 2 pi).
float WavePhase(const Wave& w, double time);

// A metre along world x and y in the coordinates of tile A (xy) and of the swell (zw): shaders/water.hlsl OnTiles.
void OnTiles(const Tile& a, float x[4], float y[4]);

// The relief (shaders/water.hlsl Relief): the heights of tile A and the swell. A wave scaled up keeps its
// slope, so the swell's are kSwellScale times the tile's (and kSwellWeight). They grow with the wave size by
// themselves (the tile's do), and with `scale` (wave strength times wave depth). `ripples`: tile B's heights,
// times this on top (0: left out: they ride on the waves as a flat picture; they're half a centimetre high).
struct Relief
{
	float tileA, swell; // what their heights in the tile are multiplied by
	float sd;           // the standard deviation of the two together (m)
	float top;          // how far over the mesh they go (m): the mean level is sd under it, and the march looks for
	                    // them kReliefReach standard deviations over that (one place in 5000 is higher, and is cut off)
	float grazing;      // the squared cosine the ray's length is held under, so that it shifts by at most kReliefShift m
	float eye;          // half of 1 / top, for an eye close to the water (1/m; 0: no relief)
	float ripples;      // what tile B's heights are multiplied by (0: not looked at)
	float reach;        // how far from the level without them they go (m): kReliefReach standard deviations
	float slope;        // the steepness the march's steps allow for: a little over the waves' (RMS)
	float step;         // the march's shortest step (m)
	float low;          // 1 / how far under the mesh they can go (1/m): kReliefLow, more only for waves made higher.
	                    // (As shipped the deepest trough is 9 cm under it: a step 10 cm down never falls dry.)
};
constexpr float kReliefReach = 3.5f, kReliefShift = 3.0f, kReliefMinCos = 0.08f, kReliefLow = 0.15f;
constexpr float kReliefSlope = 0.1f; // the steepness of tile A and the swell together is 0.085
Relief MakeRelief(const Tile& a, const Tile& b, float scale, float ripples);

// The waves' time: real time times the wave speed, added up from frame to frame, so a new speed (the
// menu, another location's) only changes how fast the waves run from here on. Real time since the
// start times the speed would move every wave to another phase at each change. A long gap (a pause,
// a load, no water in view, the water switched off) counts as kMaxStep: the waves go on from where
// they were.
struct WaveClock
{
	static constexpr double kMaxStep = 0.25; // seconds
	double time = 0;  // seconds of wave time
	double last = -1; // `now` at the last call (-1: none yet)
	double Advance(double now, double speed)
	{
		const double dt = last < 0 ? 0.0 : now - last;
		last = now;
		time += (dt < 0 ? 0.0 : dt > kMaxStep ? kMaxStep : dt) * speed;
		return time;
	}
};

// What PS_Waves draws into mip level `level` of a tile at `time`: its c0 (c_WaveParams) and per wave
// (kx, ky, amplitude, phase). The levels aren't made by shrinking the one above (StretchRect): each is
// drawn from the waves themselves, every wave's amplitude times how much of it a Gaussian over the
// level's texels (sigma kMipSigma texels) keeps, so a level holds only the waves it can show; what
// the filter takes away goes into the level's mean squared slope (c0.x, added to every texel's: the
// slope variance PS_Water widens the sun's highlight by). A wave a level can't hold is gone from it,
// never folded into a pattern its few texels can show: the coarsest levels, used along the far
// edges of the water at grazing views, are flat there (the mean of whole-cycle waves).
constexpr float kMipSigma = 0.8f;
void LevelConstants(const Tile& t, int level, double time, float c0[4], float waves[kWaves][4]);

// ---- Caustics --------------------------------------------------------------------------------------
//
// The caustics' pattern (shaders/water.hlsl VS_CausticsSplat) is made from the slopes of the waves over
// one tile the size of tile A: tile A's own waves, and tile B's fitted to that size (whole cycles
// across it: each a few percent longer or shorter, its slope and speed kept). So the light dances with
// the waves above it, without tile B's short repeat. The swell is left out (its curvature is a
// quarter of tile A's: it hardly gathers light at these depths).
enum
{
	kCausticGrid = 512,   // cells of light across the tile, and the slope tile's texels
	kCausticMargin = 64,  // cells past each edge, for light that lands across it
	kCausticChunk = 160,  // cells across one draw (16-bit indices)
	kCausticSize = 1024,  // the pattern's pixels
	kCausticLevels = 11,
	kCausticDepths = 4,   // a channel each
};
static_assert((kCausticGrid + 2 * kCausticMargin) % kCausticChunk == 0, "the chunks must cover the grid");
// The depths the pattern is made at, metres at wave size 1 (bigger waves gather light further down):
// 0.35, 0.88, 2.2 and 5.5 m.
constexpr float kCausticDepth0 = 0.35f, kCausticRatio = 2.5f;
// How far light lands to the side per metre of depth and unit of slope: 1 - 1 / 1.333 (small angles).
constexpr float kCausticBend = 0.25f;

// The blur of the sun's disc at the deepest of them, in the pattern's pixels: its radius, 0.0047 / 1.333
// per metre of depth (at wave size 1).
constexpr float kCausticSunBlur = 0.0035f * kCausticDepth0 * kCausticRatio * kCausticRatio * kCausticRatio * kCausticSize / kTileA;

void BuildCausticTile(const Tile& a, const Tile& b, Tile& fitted); // tile B's waves on tile A's size
// As LevelConstants, for the slope tile (kCausticGrid texels, both tiles' waves added into it):
// waves too short for the grid filtered out.
// `divisor`: the pattern at a lower resolution (CausticPatternDivisor): the grid, its margin and the pattern's
// pixels are all divided by it, and the chunks still fit.
void CausticWaveConstants(const Tile& t, double time, float c0[4], float waves[kWaves][4], int divisor = 1);
constexpr int CausticLevels(int divisor) { return kCausticLevels - (divisor == 2 ? 1 : 0); }
// The pattern's divisor for CausticsResolution (1, 2 or 4), a step behind the screen's: a coarser grid loses
// the small waves, and with them the thin bright lines, far more than fewer pixels on the screen do
// (warp_test lowssr, of what the caustics change: half the screen 17% off, with half the pattern too 44%).
constexpr int CausticPatternDivisor(int resolution) { return resolution == 4 ? 2 : 1; }
static_assert((kCausticGrid + 2 * kCausticMargin) / 2 % kCausticChunk == 0, "the chunks must cover the grid at half too");

} // namespace water
