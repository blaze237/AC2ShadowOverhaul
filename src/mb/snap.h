// Motion blur's own test for a camera snap: a jump of the camera that isn't motion the eye could
// follow (pushing off a wall, a cutscene cut between nearby angles, a recentre), too small for the
// shared camera cut (core::IsCameraCut: 4 m or about 32 degrees, tuned for SSGI). Blurring such a
// jump gives a frame of full-screen streaks at the longest length, so that frame isn't blurred.
// The next frame reprojects against the snapped camera as usual (the scene's previous camera is
// updated every frame) and blurs normally.
//
// Header only, so the WARP test can check the thresholds without the plugin.
#pragma once
#include "still.h"

namespace mb
{

// How much larger than last frame's motion this frame's must be to count as a jump. A steady pan
// changes little from frame to frame, a camera starting or stopping a few times at most over a
// frame; a hitch (a frame taking several times as long) can pass it, and then that one frame isn't
// blurred, which is hard to see.
static const float kSnapRatio = 4.0f;
// ... and it must blur noticeably: at least half the longest streak (MaxBlur). Smaller jumps blur
// short enough to pass as motion.
static const float kSnapFloorOfCap = 0.5f;
// Translation alone: more than this in one frame isn't the camera following Ezio. His fastest is a
// fall (a leap of faith: about 25 m/s at the bottom) or a gallop (well under that), so the limit is
// that speed with room to spare over the last frame's time, and at least a metre (at 60 fps 40 m/s is
// only 0.67 m). From 10 fps on (0.1 s) it reaches the shared cut's 4 m.
static const double kSnapSpeed = 40.0;   // metres per second
static const double kSnapMinMove = 1.0;  // metres
static const double kSnapMaxFrame = 0.1; // seconds: longer frames count as this long

// The half-streak of a frame's motion to compare with another frame's: the longest one, if both are
// known. Otherwise the sky's in both: a camera backing away with things right in front of it (no near
// fade) has an unknown longest streak, which is no jump, while a sudden turn still shows in the sky.
inline float ComparedMotion(const CameraMotion& m, const CameraMotion& other) { return m.known && other.known ? m.longest : m.sky; }

// motion / prevMotion: the longest half-streak (pixels) this frame and last frame would blur
// (ComparedMotion), prevKnown false if there is none for last frame (no camera then, a cut, blur off).
// halfCap: the longest half-streak the blur draws (pixels, at this resolution). moved: how far the
// camera's eye moved since last frame (metres); frameSeconds: last frame's duration (0 if unknown).
inline bool IsSnap(float motion, float prevMotion, bool prevKnown, float halfCap, double moved, double frameSeconds)
{
	double t = frameSeconds > 0 ? frameSeconds : 0;
	if (t > kSnapMaxFrame)
		t = kSnapMaxFrame;
	const double moveLimit = kSnapSpeed * t > kSnapMinMove ? kSnapSpeed * t : kSnapMinMove;
	if (moved > moveLimit)
		return true;
	return prevKnown && motion >= kSnapFloorOfCap * halfCap && motion > kSnapRatio * prevMotion;
}

} // namespace mb
