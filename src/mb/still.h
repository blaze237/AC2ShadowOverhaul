// Motion blur's test for a camera standing still: so little motion that the blur would change no
// pixel, so none of its passes need to run.
//
// Header only, so the WARP test can check it against the shaders without the plugin.
#pragma once
#include "core/camera.h"
#include <math.h>

namespace mb
{

// The reconstruction (shaders/motionblur.hlsl) returns a pixel unchanged when the longest half-streak
// around it is under half a pixel (lenMax < 0.5); frames whose LongestHalfStreak is under this skip.
// A hair under half a pixel: the shader's velocities are rounded to 16 bits, and the screen between
// LongestHalfStreak's points isn't looked at.
static const float kStillHalfStreak = 0.49f;

// The longest half-streak (pixels) the prep pass could give anywhere on screen: its sums (shaders/
// motionblur.hlsl, CameraVelocity x the settings x NearFade) at a grid of screen points, over every
// depth. The camera in AC2 never quite stands still (it sways a little, and its matrix is rebuilt
// each frame), so an exact match of the matrices almost never happens.
// Depths aren't sampled but bounded: along one pixel's ray the previous frame's position runs along
// a straight line as the depth goes (the reprojection is projective, and in front of the previous
// camera all the way), so its distance from the pixel is longest at one end of any range of depths.
// Past the near fade (fade 1) the two ends are the answer; through the fade's ramp, cut in short
// pieces, each piece is at most its far end's fade (the fade only grows) times its longer end. So
// this never says less than the shader would give at a grid point, only a little more (a few per
// cent) in the ramp.
// rc: the raster camera; reproj: this frame's view space -> the previous frame's clip space; W, H:
// the screen (pixels); jx, jy: this frame's jitter (NDC); then the settings (MbSettings).
inline float LongestHalfStreak(const core::Camera& rc, const float reproj[4][4], unsigned W, unsigned H, float jx, float jy, float strength,
	float shutter, float nearStart, float nearEnd)
{
	const float scale = 0.5f * strength * shutter;
	const float s = nearStart, e = nearEnd > nearStart ? nearEnd : nearStart;
	const float zNear = (float)rc.nearZ > 0.01f ? (float)rc.nearZ : 0.01f;
	const float kFar = 1e4f; // the shader's far depth (the sky)
	// Fade 1 from here on (an end at the start is a step there: counted as full from the start).
	float zFull = e > zNear ? e : zNear;
	zFull = zFull < kFar ? zFull : kFar;
	// The ramp's stretch beyond the camera's near plane (empty if it's all nearer).
	const float rampLo = s > zNear ? s : zNear, rampHi = e < kFar ? e : kFar;
	const int kGrid = 17, kRamp = 16;
	float worst = 0;
	for (int gy = 0; gy < kGrid; gy++)
		for (int gx = 0; gx < kGrid; gx++)
		{
			const float ndcX = -1 + 2.0f * gx / (kGrid - 1), ndcY = 1 - 2.0f * gy / (kGrid - 1);
			const float ux = (ndcX - rc.f.P02) / rc.f.P00, uy = (ndcY - rc.f.P12) / rc.f.P11;
			// The half-streak at depth z before the fade (pixels); -1 behind the previous camera.
			auto at = [&](float z) -> float {
				const float v[4] = { ux * z, uy * z, z, 1 };
				float c[4];
				for (int r = 0; r < 4; r++)
					c[r] = reproj[r][0] * v[0] + reproj[r][1] * v[1] + reproj[r][2] * v[2] + reproj[r][3] * v[3];
				if (c[3] < 1e-3f)
					return -1;
				const float dx = (ndcX - jx - c[0] / c[3]) * 0.5f * W, dy = (ndcY - jy - c[1] / c[3]) * 0.5f * H;
				return sqrtf(dx * dx + dy * dy) * scale;
			};
			const float full = at(zFull), sky = at(kFar);
			if (full < 0 || sky < 0)
				return 1e9f; // behind the previous camera: assume it blurs
			worst = full > worst ? full : worst;
			worst = sky > worst ? sky : worst;
			if (rampHi <= rampLo)
				continue;
			float prev = at(rampLo);
			if (prev < 0)
				return 1e9f;
			for (int i = 1; i <= kRamp; i++)
			{
				const float z = rampLo + (rampHi - rampLo) * i / kRamp, l = at(z);
				if (l < 0)
					return 1e9f;
				float t = (z - s) / (e - s);
				t = t < 0 ? 0 : t > 1 ? 1 : t;
				const float len = (prev > l ? prev : l) * t * t * (3 - 2 * t);
				worst = len > worst ? len : worst;
				prev = l;
			}
		}
	return worst;
}

} // namespace mb
