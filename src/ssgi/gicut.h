// When SSGI starts again from nothing (no GI from the last frame, history cleared): plain maths on
// two frames' cameras, so tests check it directly.
//
// Not core::IsCameraCut (4 m or about 32 degrees, which TAA and others use): a turn alone doesn't
// need a reset here. The game's shaders reproject last frame's GI (c216-c218) and check its depth
// (c219), falling back to the coarse level where it shows another surface or lies off screen, and
// the temporal pass keeps history only where last frame's depth matches, texel by texel. A reset
// throws all of that away and shows one frame without bounce light, then a noisy fade-in: at
// intensity 2 a visible flash on every fast camera swing. So only a real jump resets: the camera
// moved more than 4 m, or turned so far that last frame's view covers little of this frame's screen.
#pragma once

#include "core/camera.h"

namespace ssgi
{

static const double kGiResetDistance = 4.0;  // metres in one frame
static const double kGiResetOverlap = 0.25;  // share of this frame's screen last frame's view still covers

// Share (0..1) of this frame's screen that last frame's camera also saw, by view direction alone
// (the move itself is left to the distance test). A grid of rays through this frame's screen, each
// counted when it lands inside last frame's screen. A pure turn of a 90 degree wide view: 50 % at 45 degrees,
// about 25 % at 70.
inline double GiScreenOverlap(const core::Camera& cur, const core::Camera& prev)
{
	const int N = 16;
	int in = 0;
	for (int y = 0; y < N; y++)
		for (int x = 0; x < N; x++)
		{
			const double nx = (2.0 * x + 1.0) / N - 1.0, ny = (2.0 * y + 1.0) / N - 1.0;
			const double a = (nx - cur.P02) / cur.P00, b = (ny - cur.P12) / cur.P11;
			double d[3];
			for (int k = 0; k < 3; k++)
				d[k] = cur.right[k] * a + cur.up[k] * b + cur.forward[k];
			const double z = d[0] * prev.forward[0] + d[1] * prev.forward[1] + d[2] * prev.forward[2];
			if (!(z > 1e-6))
				continue; // behind last frame's camera
			const double px = prev.P00 * (d[0] * prev.right[0] + d[1] * prev.right[1] + d[2] * prev.right[2]) / z + prev.P02;
			const double py = prev.P11 * (d[0] * prev.up[0] + d[1] * prev.up[1] + d[2] * prev.up[2]) / z + prev.P12;
			if (px >= -1.0 && px <= 1.0 && py >= -1.0 && py <= 1.0)
				in++;
		}
	return (double)in / (N * N);
}

// True: last frame's GI and history are no use for this frame (see the top).
inline bool GiNeedsReset(const core::Camera& cur, const core::Camera& prev)
{
	double d2 = 0;
	for (int k = 0; k < 3; k++)
	{
		const double e = cur.eye[k] - prev.eye[k];
		d2 += e * e;
	}
	if (!(d2 <= kGiResetDistance * kGiResetDistance))
		return true; // NaN included
	return GiScreenOverlap(cur, prev) < kGiResetOverlap;
}

} // namespace ssgi
