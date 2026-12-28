// See waves.h.
#include "waves.h"
#include <math.h>

namespace water
{

static const double kTwoPi = 6.283185307179586;

static unsigned g_rng;
static float Rand() // 0..1
{
	g_rng = g_rng * 1664525u + 1013904223u;
	return (float)((g_rng >> 8) & 0xFFFFFF) / 16777216.0f;
}

void BuildTile(Tile& t, const Spectrum& sp, float s, float windDeg)
{
	g_rng = sp.seed;
	const float size = sp.size * s, shortest = sp.shortest * s, longest = sp.longest * s;
	t.size = size;
	const float wind = (windDeg + sp.windOffset) * 3.14159265f / 180.0f;
	const float spread = sp.spread * 3.14159265f / 180.0f;
	float weights[kWaves], kWorld[kWaves], sumW2 = 0;
	int used[kWaves][2], usedCount = 0; // the directions taken (reduced lattice steps)
	for (int i = 0; i < kWaves; i++)
	{
		// Wavelength: stratified in log.
		float f = ((float)i + Rand()) / kWaves;
		float lambda = shortest * powf(longest / shortest, f);
		// Direction: within the spread either side of the wind, some of them the other way.
		float d = (Rand() - 0.5f) * 2.0f * spread;
		bool back = Rand() < sp.backShare;
		float angle = wind + d + (back ? 3.14159265f : 0.0f);
		float k = (float)(kTwoPi / lambda);
		// Whole cycles across the tile: the lattice point nearest the wave's own, but never on the
		// tile's axes and never in a direction another wave already has. Every tile is the same, so a
		// wave's crests run in straight lines across the whole lagoon; where several waves share a
		// direction (rounding put a quarter of the slope on the axes: the long waves have few cycles
		// to choose from) their lines add up, and far away, where a pixel averages a long strip of
		// water along the view, they don't average out: a grid of lines and bands in perspective,
		// pulsing as the waves run.
		const float mr = k * cosf(angle) * size / (float)kTwoPi, nr = k * sinf(angle) * size / (float)kTwoPi;
		float m = 0, n = 0, best = 1e30f;
		for (int dm = -2; dm <= 2; dm++)
			for (int dn = -2; dn <= 2; dn++)
			{
				const int cm = (int)roundf(mr) + dm, cn = (int)roundf(nr) + dn;
				if (cm == 0 || cn == 0)
					continue;
				// Its direction (either way along it), reduced: (cm, cn) over their gcd, first non-zero positive.
				int a = cm < 0 ? -cm : cm, b = cn < 0 ? -cn : cn;
				while (b)
				{
					const int r = a % b;
					a = b;
					b = r;
				}
				int rm = cm / a, rn = cn / a;
				if (rm < 0)
					rm = -rm, rn = -rn;
				bool taken = false;
				for (int j = 0; j < usedCount; j++)
					taken |= used[j][0] == rm && used[j][1] == rn;
				const float e = ((float)cm - mr) * ((float)cm - mr) + ((float)cn - nr) * ((float)cn - nr);
				if (!taken && e < best)
				{
					best = e;
					m = (float)cm;
					n = (float)cn;
				}
			}
		if (best < 1e30f)
		{
			int a = (int)fabsf(m), b = (int)fabsf(n);
			while (b)
			{
				const int r = a % b;
				a = b;
				b = r;
			}
			int rm = (int)m / a, rn = (int)n / a;
			if (rm < 0)
				rm = -rm, rn = -rn;
			used[usedCount][0] = rm;
			used[usedCount][1] = rn;
			usedCount++;
		}
		else // every nearby lattice point taken (not with these spectra)
		{
			m = mr >= 0 ? 1.0f : -1.0f;
			n = nr >= 0 ? 1.0f : -1.0f;
		}
		Wave& w = t.waves[i];
		w.kx = (float)(kTwoPi * m);
		w.ky = (float)(kTwoPi * n);
		const double kw = kTwoPi * sqrt((double)m * m + (double)n * n) / size; // rad/m
		kWorld[i] = (float)kw;
		w.omega = sqrt(9.81 * kw + 0.074 / 1000.0 * kw * kw * kw);
		w.phase0 = Rand() * kTwoPi;
		// Weight: towards the wind (cos^2), never quite nothing; a little random; less for the short
		// end where the spectrum tilts.
		float c = cosf(d);
		weights[i] = (0.2f + 0.8f * c * c) * (back ? 0.6f : 1.0f) * (0.6f + 0.4f * Rand());
		if (sp.shortTilt > 0)
			weights[i] *= powf((float)(kTwoPi / kw) / longest, sp.shortTilt);
		sumW2 += weights[i] * weights[i];
	}
	// RMS slope (both axes together) = sqrt(sum s_i^2 / 2) for slope amplitudes s_i = amp_i * k_i.
	const float norm = sp.rmsSlope * sqrtf(2.0f / (sumW2 > 0 ? sumW2 : 1.0f));
	for (int i = 0; i < kWaves; i++)
		t.waves[i].amp = norm * weights[i] / kWorld[i];
}

void BuildTiles(float s, float windDeg, Tile& a, Tile& b)
{
	BuildTile(a, kSpectrumA, s, windDeg);
	BuildTile(b, kSpectrumB, s, windDeg);
}

void OnTiles(const Tile& a, float x[4], float y[4])
{
	const float turn = kSwellAngle * 3.14159265f / 180.0f, one = 1.0f / a.size, swell = one / kSwellScale;
	x[0] = one;
	x[1] = 0;
	x[2] = cosf(turn) * swell;
	x[3] = sinf(turn) * swell;
	y[0] = 0;
	y[1] = one;
	y[2] = -x[3];
	y[3] = x[2];
}

static double HeightVariance(const Tile& t)
{
	double var = 0;
	for (const Wave& w : t.waves)
		var += 0.5 * w.amp * w.amp;
	return var;
}

Relief MakeRelief(const Tile& a, const Tile& b, float scale, float ripples)
{
	Relief r = {};
	const float swell = kSwellScale * kSwellWeight;
	const float sd = scale * sqrtf((float)(HeightVariance(a) * (1 + swell * swell) + HeightVariance(b) * ripples * ripples)), low = kReliefLow * (scale > 1 ? scale : 1);
	const float top = (kReliefReach - 1) * sd, furthest = (top > low ? top : low) / kReliefShift;
	r.low = 1 / low;
	r.grazing = kReliefMinCos * kReliefMinCos + furthest * furthest;
	if (sd < 1e-4f)
		return r; // flat
	r.tileA = scale;
	r.swell = scale * swell;
	r.sd = sd;
	r.top = top;
	r.eye = 0.5f / top;
	r.ripples = scale * ripples;
	r.reach = kReliefReach * r.ripples * sqrtf((float)HeightVariance(b));
	// Slopes add up like heights: their squares.
	const float a2 = kSpectrumA.rmsSlope * kSpectrumA.rmsSlope * (1 + kSwellWeight * kSwellWeight), rb = kSpectrumB.rmsSlope * ripples;
	r.slope = kReliefSlope * scale * sqrtf(1 + rb * rb / a2);
	r.step = 0.084f * top;
	return r;
}

static void Constants(const Tile& t, float texels, bool filter, double time, float c0[4], float waves[kWaves][4])
{
	float lost = 0; // mean squared slope the filter takes away
	for (int i = 0; i < kWaves; i++)
	{
		const Wave& w = t.waves[i];
		float keep = 1.0f;
		if (filter)
		{
			const double cx = w.kx / kTwoPi / texels, cy = w.ky / kTwoPi / texels; // cycles per texel
			keep = (float)exp(-2.0 * 9.8696044 * kMipSigma * kMipSigma * (cx * cx + cy * cy));
		}
		const float slope = w.amp * sqrtf(w.kx * w.kx + w.ky * w.ky) / t.size; // the wave's slope amplitude
		lost += 0.5f * slope * slope * (1.0f - keep * keep);
		waves[i][0] = w.kx;
		waves[i][1] = w.ky;
		waves[i][2] = w.amp * keep;
		waves[i][3] = WavePhase(w, time);
	}
	c0[0] = lost;
	c0[1] = 1.0f / t.size;
	c0[2] = 1.0f / texels;
	c0[3] = 0;
}

void LevelConstants(const Tile& t, int level, double time, float c0[4], float waves[kWaves][4])
{
	// Level 0 is the waves as they are (point samples at its texels).
	Constants(t, (float)(kTileSize >> level), level > 0, time, c0, waves);
}

void CausticWaveConstants(const Tile& t, double time, float c0[4], float waves[kWaves][4], int divisor)
{
	Constants(t, (float)(kCausticGrid / divisor), true, time, c0, waves);
}

void BuildCausticTile(const Tile& a, const Tile& b, Tile& fitted)
{
	fitted = b;
	fitted.size = a.size;
	for (Wave& w : fitted.waves)
	{
		const float k = sqrtf(w.kx * w.kx + w.ky * w.ky) / b.size; // rad/m
		auto fit = [&](float c) {
			const float n = roundf(c / (float)kTwoPi * a.size / b.size);
			return (float)kTwoPi * (n != 0 ? n : c < 0 ? -1.0f : 1.0f);
		};
		w.kx = fit(w.kx);
		w.ky = fit(w.ky);
		w.amp *= k * a.size / sqrtf(w.kx * w.kx + w.ky * w.ky); // the same slope
	}
}

float WavePhase(const Wave& w, double time)
{
	double p = fmod(w.phase0 - w.omega * time, kTwoPi);
	return (float)(p < 0 ? p + kTwoPi : p);
}

} // namespace water
