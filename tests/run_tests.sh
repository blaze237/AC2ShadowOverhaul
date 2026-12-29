#!/bin/sh
# All offline tests (no game or Direct3D 9 GPU needed).
# Usage: tests/run_tests.sh [--full] [path-to-llvm-mingw/bin] [suite...]
#   suites: core shadows hooks ssgi vol taa mb water combined (default: all of them)
#   --full: also the slow comparisons behind the effects' noise settings (AO, fog, SSGI, TAA); worth it after
#           changing an effect's noise, blur or temporal blend
# Builds dist/scripts/AC2ShadowOverhaul.asi once (build.sh), then runs every suite and exits non-zero
# if any check failed:
#
#  Shared core (tests/core/)
#   - the camera maths (bit for bit what the effects computed before they shared it) and the
#     reprojection helpers; the constant table reader on our shaders and the game's (*); the menu
#     engine's keys, exclusive opening, saving, simple and advanced mode, pages
#   - the menus' keys kept from the game (core/inputblock_test.cpp): while a menu is open and until
#     released, on fake DirectInput devices; other tools hooking the same vtables
#   - the reversed depth buffer end to end (core/reversez_test.cpp): the depths, tests and clears the
#     device gets, worked out into what is in front of what; off, F5, a Reset
#   - the on-screen text (core/text_test.cpp) on the real d3d9.dll and D3DX (NULLREF device): the same
#     quads as D3DX's own DrawText in a few draws, the game's vertex input put back, and what a frame of it costs
#  Shadows, soft shadows, ambient occlusion, contact shadows, frame dump (tests/)
#   - end to end (fdtest/): the .asi in a fake AssassinsCreedIIGame.exe over the mock d3d9.dll; the
#     shader rewrite, the shadow menu (frame dump, on/off switches, soft shadow width), ini saving
#   - attaching to Direct3D (hookwatch/): through the game's import, with the import bypassed by
#     another hook (the fallback vtable hook), and loaded too late (the warning); an overlay taking
#     the device hooks away afterwards (restoring the vtable, swapping it, calling back through it,
#     and taking them back every frame): the watchdog's repairs and its limit
#   - the AO shaders on WARP (D3D11's software renderer, part of Windows) over a synthetic scene
#   - soft shadow and AO output rewrites on the game's real pixel shaders (*)
#   - the shadow distance hooks on the game's own code (shadow_harness.cpp: the real
#     AssassinsCreedIIGame.exe, UPlay, mapped without running; skipped if ../AssassinsCreedIIGame.exe
#     is absent): cascades, fade, detail distances, render list guards, the cascade hook's EFLAGS
#   - horseback detection on the same exe (core/riding_test.cpp): the player state and mount events
#  SSGI (tests/ssgi/)
#   - every SSGI / AO rewrite of the game's shaders (*), alone and on the soft shadow rewrite, given
#     to the real d3d9.dll (NULLREF device): its validator must accept them, the mock doesn't check
#   - the SSGI passes on WARP; the rewrite on the game's shaders (*), also stacked on the soft
#     shadow and AO rewrites, and merged with the AO outputs as the plugin does it (oC2 = the baked
#     indirect light only, the bounce light still in the colour)
#   - end to end: SSGI alone, then with every effect on
#  Volumetric fog and sun shafts (tests/vol/)
#   - end to end: placement 0, placement 1 and fog off alone, then placement 0 and 1 with every
#     effect on; the shaders on WARP against a CPU reference
#  TAA (tests/taa/)
#   - the vertex shader jitter rewrite (synthetic shaders, and the game's own (*)); the TAA shaders on
#     WARP
#   - end to end: TAA alone, then with every effect on
#  Motion blur (tests/mb/)
#   - the passes on WARP (a still camera, a sideways move, near and far, the length limit)
#   - end to end: alone, with TAA, and switched off; a still camera, a cut, a Reset, the F5 key
#   - end to end: its render targets failing for a while (the retry every effect shares), and every
#     effect on a pure device (none of them runs)
#  Water (tests/water/)
#   - the wave tile and water shaders on WARP: the tile against its sum of waves; a synthetic canal
#     against a CPU reference (flat), deeper water bending more, nothing above the water refracted
#     into it, glints on the sun's path, murky water hiding the floor, the debug views; the wave
#     depth's march against a fine one on the CPU, its waterline on walls and steps, its fades
#   - the caustics: their pattern against light traced through the waves on the CPU; where it lands
#     on the canal's floor; none in shadow
#   - the pre-pass (caustics and screen-space reflections into two targets) against one pass, and
#     each effect alone, both and neither
#   - end to end with the game's water shader (**): recognised, swapped at its draws and the game's
#     state put back; off; through its menu; with every effect on; the pre-pass with one of its
#     effects off, all off, the wave depth (relief) alone and with either, one render target, a target failing, a Reset and a new device
#  Everything at once (combined_test.cpp, combined/)
#   - the frame order of all effects, one menu open at a time, MSAA, refusal next to an old plugin
#   - the game making its device again: the last one can go first (fullscreen), a CreateDevice that
#     fails, effects that couldn't run on the last device; another overlay drawing inside Present and
#     EndScene; the on-screen text's font and the frame times' queries failing for a while
#   - the effects with TAA: the jitter they get is the game's c255, their noise offsets move only while
#     TAA runs (on, switched off and on in the menu, disabled in the ini, AssistEffects=0)
#   - a device Reset in the middle of a frame; the game's scissor rectangle after every effect's passes
#
# (**) needs the game's water pixel shader ps_93A7C4A2.cso from a frame dump's _allshaders folder in
#     ../re/shaders/water (or set WATER_SHADERS=dir). Skipped if absent.
# (*) needs the game's shaders exported by the F8 frame dump: pixel shaders (*.cso) in
#     ../re/shaders/dump (or set SHADERS=dir), vertex shaders (vs_*.cso) in ../re/shaders/vs (or set
#     VS_SHADERS=dir). Skipped if absent.
#
# The end-to-end tests share one mock d3d9.dll (mockd3d/), each in a folder of its own with the
# built .asi in scripts\ and an ini the test writes. A freshly linked AssassinsCreedIIGame.exe can
# crash once in Windows' app-compat shim (apphelp) on its first run: a test that crashes is run once
# more before it counts as failed.
cd "$(dirname "$0")" || exit 1
ALL_SUITES="core shadows hooks ssgi vol taa mb water combined"
SUITES=""
TC="$LLVM_MINGW"
unset TEST_FULL
for arg in "$@"; do
	case " $ALL_SUITES " in
	*" $arg "*) SUITES="$SUITES $arg"; continue ;;
	esac
	if [ "$arg" = "--full" ]; then
		export TEST_FULL=1
	elif [ -d "$arg" ]; then
		TC="$arg"
	else
		echo "unknown argument: $arg (suites: $ALL_SUITES; or --full, or the path to llvm-mingw/bin)" >&2
		exit 2
	fi
done
[ -z "$SUITES" ] && SUITES="$ALL_SUITES"
[ -z "$TC" ] && [ -d ../re/tools/llvm-mingw-20261104-msvcrt-x86_64/bin ] && TC=../re/tools/llvm-mingw-20261104-msvcrt-x86_64/bin
[ -n "$TC" ] && TC="$(cd "$TC" && pwd)"
TCARG="$TC"
[ -n "$TC" ] && TC="$TC/"
CXX="${TC}i686-w64-mingw32-clang++"
OLDFLAGS="-O2 -I../src -fuse-ld=lld -static"
FLAGS="-O2 -std=c++17 -Wall -Wno-unused-function -DNOMINMAX -DWIN32_LEAN_AND_MEAN -D_CRT_SECURE_NO_WARNINGS -fms-extensions -fasm-blocks -I. -I../src -fuse-ld=lld -static"
# The feature suites build from their own folders.
SUB="-O2 -std=c++17 -Wall -Wno-unused-function -DNOMINMAX -DWIN32_LEAN_AND_MEAN -D_CRT_SECURE_NO_WARNINGS -fms-extensions -fasm-blocks -I.. -I../../src -fuse-ld=lld -static"
# The shader tests on WARP spend their time in CPU references: without these, 32-bit code does its maths on the x87.
SSE="-msse4.1 -mfpmath=sse"
TESTS="$(pwd)"
# The shared core, for tests that link an effect's code (paths from a suite's folder).
CORE="../../src/core/shaderinfo.cpp ../../src/core/camera.cpp ../../src/core/scene.cpp ../../src/core/menu.cpp ../../src/core/fxpass.cpp ../../src/core/geoprep.cpp ../../src/core/gputimer.cpp"
OUT="$TESTS/run_tests.out"

# A Windows path for a folder (the tests are Windows programs), or "" if it doesn't exist.
winpath() { (cd "$1" 2>/dev/null && (pwd -W 2>/dev/null || pwd)) ; }
SHADERS="$(winpath "${SHADERS:-../re/shaders/dump}")"
VS_SHADERS="$(winpath "${VS_SHADERS:-../re/shaders/vs}")"
WATER_SHADERS="$(winpath "${WATER_SHADERS:-../re/shaders/water}")"
# Every water pixel shader of the game's forge archives (re/forge/shaders.py + classify.py).
WATER_ALL_DIR="${WATER_ALL:-../re/shaders/water_all}"
WATER_ALL="$(winpath "$WATER_ALL_DIR")"

FAILED=""
PASSED=0
fail() {
	FAILED="$FAILED
  - $1"
}

# run NAME DIR [FILTER] -- COMMAND...: runs COMMAND in DIR, shows its output (through the sed script
# FILTER if given), and records a failure for a non-zero exit. Crashes (exit >= 128) are rerun once.
run() {
	name="$1"
	dir="$2"
	shift 2
	filter=""
	if [ "$1" != "--" ]; then
		filter="$1"
		shift
	fi
	shift
	echo "== $name"
	(cd "$dir" && "$@") >"$OUT" 2>&1
	st=$?
	if [ $st -ge 128 ]; then
		echo "   (crashed with status $st; running it once more)"
		(cd "$dir" && "$@") >"$OUT" 2>&1
		st=$?
	fi
	if [ -n "$filter" ]; then sed -n "$filter" "$OUT"; else cat "$OUT"; fi
	if [ $st -ne 0 ]; then
		fail "$name (exit status $st)"
	else
		PASSED=$((PASSED + 1))
	fi
	return $st
}

# build NAME COMMAND...: a compile step; a failure is recorded like a failed test.
build() {
	name="$1"
	shift
	if ! "$@"; then
		fail "$name: build failed"
		return 1
	fi
}

# e2e_dir DIR: a fresh end-to-end folder with the mock d3d9.dll and the built .asi.
e2e_dir() {
	rm -rf "$1"
	mkdir -p "$1/scripts"
	cp mockd3d/d3d9.dll "$1/"
	cp ../dist/scripts/AC2ShadowOverhaul.asi "$1/scripts/"
}

echo "== building dist/scripts/AC2ShadowOverhaul.asi"
if ! (cd .. && sh build.sh "$TCARG" >/dev/null); then
	echo "build.sh failed"
	exit 1
fi
# build.sh has checked the headers; here that the check fails when it should (tools/gen_shaders.c).
shader_check() {
	../tools/check_shaders.exe --check watr >/dev/null && echo "a mistyped effect name passes" && return 1
	mkdir -p stale/src/mb/shaders || return 1
	cp ../src/mb/shaders_gen.h stale/src/mb/ && tr -d '\r' <../src/mb/shaders/motionblur.hlsl >stale/src/mb/shaders/motionblur.hlsl || return 1
	(cd stale && ../../tools/check_shaders.exe --check mb) || { echo "an up to date header fails"; return 1; }
	echo "// changed" >>stale/src/mb/shaders/motionblur.hlsl
	(cd stale && ../../tools/check_shaders.exe --check mb >/dev/null) && echo "an out of date header passes" && return 1
	rm -f stale/src/mb/shaders_gen.h
	(cd stale && ../../tools/check_shaders.exe --check mb >/dev/null) && echo "a missing header passes" && return 1
	echo "ok"
}
build "mock d3d9.dll" $CXX -O2 -w -fuse-ld=lld -static -shared -Wl,--kill-at -o mockd3d/d3d9.dll mockd3d/mock_d3d9.cpp || exit 1

# ---- Shared core -----------------------------------------------------------------------------------

suite_core() {
	rm -rf stale
	run "tools: out of date shaders are noticed" . -- shader_check
	rm -rf stale

	cd core
	build "camera test" $CXX $SUB -o camera_test.exe camera_test.cpp ../../src/core/camera.cpp &&
		run "core: camera / reprojection maths" . -- ./camera_test.exe
	build "constant table test" $CXX $SUB -o shaderinfo_test.exe shaderinfo_test.cpp ../../src/core/shaderinfo.cpp &&
		run "core: constant tables (our shaders and the game's)" . -- ./shaderinfo_test.exe "$SHADERS" "$VS_SHADERS"
	build "menu engine test" $CXX $SUB -o menu_test.exe menu_test.cpp $CORE ../../src/common.cpp ../../src/crashlog.cpp -lgdi32 &&
		run "core: menu engine (keys, exclusive opening, saving)" . -- ./menu_test.exe
	build "input blocking test" $CXX $SUB -o inputblock_test.exe inputblock_test.cpp $CORE ../../src/crashlog.cpp -lgdi32 &&
		run "core: the menus' keys kept from the game (fake DirectInput)" . -- ./inputblock_test.exe
	build "on-screen text test" $CXX $SUB -o text_test.exe text_test.cpp $CORE ../../src/common.cpp ../../src/crashlog.cpp -ld3d9 -lgdi32 &&
		run "core: on-screen text: the quads D3DX's DrawText makes, in a few draws (real Direct3D 9 runtime)" . -- ./text_test.exe
	build "state block test" $CXX $SUB -o stateblock_test.exe stateblock_test.cpp $CORE ../../src/common.cpp ../../src/crashlog.cpp -ld3d9 -lgdi32 &&
		run "core: recording state blocks keeps the hooks and gets everything (real Direct3D 9 runtime)" . -- ./stateblock_test.exe
	cd ..
	if build "reversed depth end to end" $CXX $FLAGS -o reversez_test.exe core/reversez_test.cpp -ld3d9; then
		e2e_dir reversez
		mv reversez_test.exe reversez/AssassinsCreedIIGame.exe
		for mode in alone all off; do
			run "core: reversed depth buffer, end to end: $mode" reversez -- ./AssassinsCreedIIGame.exe $mode
		done
	fi
}

# ---- Shadows, soft shadows, AO, contact shadows, frame dump ---------------------------------------

suite_shadows() {
	mkdir -p fdtest/scripts
	rm -rf fdtest/scripts/*.log fdtest/scripts/AC2ShadowOverhaul_FrameDump_*
	cp ../dist/scripts/AC2ShadowOverhaul.asi fdtest/scripts/
	cp mockd3d/d3d9.dll fdtest/
	if build "shadow end to end" $CXX $OLDFLAGS -o fdtest/AssassinsCreedIIGame.exe framedump_test.cpp -ld3d9; then
		# It prints yes / NO per check and always exits 0.
		if run "shadows: end to end (mock d3d9)" fdtest -- ./AssassinsCreedIIGame.exe && grep -qwE "NO|NOT" "$OUT"; then
			PASSED=$((PASSED - 1))
			fail "shadows: end to end (a check printed NO)"
		fi
	fi
	if build "AO WARP test" $CXX $OLDFLAGS $SSE -o ao_warp_test.exe ao_warp_test.cpp -ld3d11; then
		run "shadows: AO shaders on WARP" . -- ./ao_warp_test.exe
		run "shadows: AO shaders on WARP (pitched camera)" . -- ./ao_warp_test.exe pitched
	fi
	if [ -f ../AssassinsCreedIIGame.exe ]; then
		build "shadow harness" $CXX $FLAGS -o shadow_harness.exe shadow_harness.cpp &&
			run "shadows: distance hooks on the game's code" . -- ./shadow_harness.exe ../AssassinsCreedIIGame.exe
		# Linked away from 0x400000, where the test maps the game.
		build "horseback detection test" $CXX $FLAGS -Wl,--image-base,0x60000000 -Wl,--disable-dynamicbase -o core/riding_test.exe core/riding_test.cpp &&
			run "core: horseback detection on the game's code" . -- ./core/riding_test.exe ../AssassinsCreedIIGame.exe
	else
		echo "== shadows: distance hook harness and horseback detection skipped (no ../AssassinsCreedIIGame.exe)"
	fi
	if [ -n "$SHADERS" ]; then
		build "soft shadow shader test" $CXX $OLDFLAGS -o softshadow_test.exe softshadow_test.cpp &&
			run "shadows: soft shadow rewrite on the game's shaders" . '$p' -- ./softshadow_test.exe "$SHADERS"
		build "AO output shader test" $CXX $OLDFLAGS -o aoshader_test.exe aoshader_test.cpp &&
			run "shadows: AO output rewrite on the game's shaders" . '$p' -- ./aoshader_test.exe "$SHADERS"
	else
		echo "== shadows: soft shadow / AO output shader tests skipped (no exported shaders in ../re/shaders/dump)"
	fi
}

# ---- Attaching to Direct3D -------------------------------------------------------------------------

suite_hooks() {
	if build "hook watch end to end" $CXX $FLAGS -o hookwatch_test.exe hookwatch_test.cpp -ld3d9; then
		e2e_dir hookwatch
		mv hookwatch_test.exe hookwatch/AssassinsCreedIIGame.exe
		for mode in normal bypass late restore swap loop war direct dummy; do
			run "Direct3D hooks: $mode" hookwatch -- ./AssassinsCreedIIGame.exe $mode
		done
	fi
}

# ---- SSGI ------------------------------------------------------------------------------------------

suite_ssgi() {
	cd ssgi
	build "SSGI WARP test" $CXX $SUB $SSE -o ssgi_warp_test.exe ssgi_warp_test.cpp ../../src/core/camera.cpp -ld3d11 &&
		run "SSGI: passes on WARP" . -- ./ssgi_warp_test.exe
	if [ -n "$SHADERS" ]; then
		build "gishader test" $CXX $SUB -Wno-unused -DWITH_OVERHAUL -o gishader_test.exe gishader_test.cpp ../../src/litshader.cpp \
			../../src/softshadows.cpp ../../src/common.cpp ../../src/core/shaderinfo.cpp &&
			run "SSGI: rewrite on the game's shaders (alone, stacked, and merged with the AO outputs)" . '$p' -- ./gishader_test.exe "$SHADERS"
		build "shader validation test" $CXX $SUB -Wno-unused -o validate_test.exe validate_test.cpp ../../src/litshader.cpp \
			../../src/softshadows.cpp ../../src/common.cpp ../../src/core/shaderinfo.cpp -ld3d9 -lversion &&
			run "SSGI / AO: every rewrite accepted by the real Direct3D 9 runtime" . -- ./validate_test.exe "$SHADERS"
	else
		echo "== SSGI: shader rewrite test skipped (no exported shaders in ../re/shaders/dump)"
	fi
	if build "SSGI end to end" $CXX $SUB -o e2e_test.exe e2e_test.cpp ../../src/core/camera.cpp -ld3d9; then
		(cd .. && e2e_dir ssgi/e2e)
		mv e2e_test.exe e2e/AssassinsCreedIIGame.exe
		run "SSGI: end to end, alone" e2e -- ./AssassinsCreedIIGame.exe
		run "SSGI: end to end, every effect on" e2e -- ./AssassinsCreedIIGame.exe all
	fi
	cd ..
}

# ---- Volumetric fog and sun shafts -----------------------------------------------------------------

suite_vol() {
	cd vol
	if build "volumetrics end to end" $CXX $SUB -o e2e_test.exe e2e_test.cpp -ld3d9; then
		(cd .. && e2e_dir vol/e2e)
		mv e2e_test.exe e2e/AssassinsCreedIIGame.exe
		run "volumetrics: end to end, placement 0, alone" e2e -- ./AssassinsCreedIIGame.exe
		run "volumetrics: end to end, placement 1, alone" e2e -- ./AssassinsCreedIIGame.exe placement1
		run "volumetrics: end to end, fog off, alone" e2e -- ./AssassinsCreedIIGame.exe fogoff
		run "volumetrics: end to end, placement 0, every effect on" e2e -- ./AssassinsCreedIIGame.exe all
		run "volumetrics: end to end, placement 1, every effect on" e2e -- ./AssassinsCreedIIGame.exe all placement1
	fi
	build "volumetrics WARP test" $CXX $SUB $SSE -o warp_test.exe warp_test.cpp -ld3d11 &&
		run "volumetrics: shaders on WARP" . -- ./warp_test.exe
	cd ..
}

# ---- TAA -------------------------------------------------------------------------------------------

suite_taa() {
	cd taa
	if build "vsjitter test" $CXX $SUB -o vsjitter_test.exe vsjitter_test.cpp ../../src/taa/vsjitter.cpp ../../src/core/shaderinfo.cpp -ld3d9; then
		if [ -n "$VS_SHADERS" ]; then
			run "TAA: vertex shader jitter rewrite (synthetic and the game's shaders)" . '/^    \|rewritten$/!p' -- ./vsjitter_test.exe "$VS_SHADERS"
		else
			run "TAA: vertex shader jitter rewrite (synthetic shaders; no exported vertex shaders in ../re/shaders/vs)" . \
				'/^    \|rewritten$/!p' -- ./vsjitter_test.exe ./no-shaders
		fi
	fi
	build "TAA WARP test" $CXX $SUB $SSE -o taa_warp_test.exe taa_warp_test.cpp ../../src/core/camera.cpp -ld3d11 &&
		run "TAA: shaders on WARP" . -- ./taa_warp_test.exe
	if build "TAA end to end" $CXX $SUB -o e2e_test.exe e2e_test.cpp -ld3d9; then
		(cd .. && e2e_dir taa/e2e)
		mv e2e_test.exe e2e/AssassinsCreedIIGame.exe
		run "TAA: end to end, alone" e2e -- ./AssassinsCreedIIGame.exe
		run "TAA: end to end, every effect on" e2e -- ./AssassinsCreedIIGame.exe all
	fi
	cd ..
}

# ---- Motion blur -----------------------------------------------------------------------------------

suite_mb() {
	cd mb
	build "motion blur WARP test" $CXX $SUB $SSE -o warp_test.exe warp_test.cpp ../../src/core/camera.cpp -ld3d11 &&
		run "motion blur: shaders on WARP" . -- ./warp_test.exe
	if build "motion blur end to end" $CXX $SUB -o e2e_test.exe e2e_test.cpp -ld3d9; then
		(cd .. && e2e_dir mb/e2e)
		mv e2e_test.exe e2e/AssassinsCreedIIGame.exe
		run "motion blur: end to end, alone" e2e -- ./AssassinsCreedIIGame.exe
		run "motion blur: end to end, with TAA" e2e -- ./AssassinsCreedIIGame.exe taa
		run "motion blur: end to end, switched off" e2e -- ./AssassinsCreedIIGame.exe off
		run "motion blur: end to end, its targets failing for a while (retried, as every effect does)" e2e -- ./AssassinsCreedIIGame.exe retry
		run "every effect on a pure device: all stand down" e2e -- ./AssassinsCreedIIGame.exe pure
	fi
	cd ..
}

# ---- Water -----------------------------------------------------------------------------------------

suite_water() {
	cd water
	build "water WARP test" $CXX $SUB $SSE -o warp_test.exe warp_test.cpp ../../src/water/waves.cpp -ld3d11 &&
		run "water: shaders on WARP" . -- ./warp_test.exe
	build "water shader validation test" $CXX $SUB -o validate_test.exe validate_test.cpp -ld3d9 &&
		run "water: every shader accepted by the real Direct3D 9 runtime" . -- ./validate_test.exe
	if [ -n "$WATER_SHADERS" ]; then
		if build "water end to end" $CXX $SUB -o e2e_test.exe e2e_test.cpp -ld3d9; then
			(cd .. && e2e_dir water/e2e)
			mv e2e_test.exe e2e/AssassinsCreedIIGame.exe
			run "water: end to end, alone" e2e -- ./AssassinsCreedIIGame.exe "$WATER_SHADERS"
			run "water: end to end, switched off" e2e -- ./AssassinsCreedIIGame.exe "$WATER_SHADERS" off
			run "water: end to end, without caustics" e2e -- ./AssassinsCreedIIGame.exe "$WATER_SHADERS" nocaustics
			run "water: end to end, without screen-space reflections" e2e -- ./AssassinsCreedIIGame.exe "$WATER_SHADERS" nossr
			run "water: end to end, without either or the wave depth" e2e -- ./AssassinsCreedIIGame.exe "$WATER_SHADERS" neither
			run "water: end to end, without the wave depth" e2e -- ./AssassinsCreedIIGame.exe "$WATER_SHADERS" flat
			run "water: end to end, the wave depth alone" e2e -- ./AssassinsCreedIIGame.exe "$WATER_SHADERS" onlydepth
			run "water: end to end, the wave depth and the reflections" e2e -- ./AssassinsCreedIIGame.exe "$WATER_SHADERS" depthssr
			run "water: end to end, reflections at half resolution" e2e -- ./AssassinsCreedIIGame.exe "$WATER_SHADERS" half
			run "water: end to end, caustics at half resolution" e2e -- ./AssassinsCreedIIGame.exe "$WATER_SHADERS" halfcaustics
			run "water: end to end, caustics at a quarter, reflections at half" e2e -- ./AssassinsCreedIIGame.exe "$WATER_SHADERS" lowboth
			run "water: end to end, caustics alone at half resolution" e2e -- ./AssassinsCreedIIGame.exe "$WATER_SHADERS" onlyhalfcaustics
			run "water: end to end, reflections alone at a quarter" e2e -- ./AssassinsCreedIIGame.exe "$WATER_SHADERS" quarter
			run "water: end to end, reflections at half resolution with one render target" e2e -- ./AssassinsCreedIIGame.exe "$WATER_SHADERS" halfonetarget
			run "water: end to end, the \"which water draw\" view" e2e -- ./AssassinsCreedIIGame.exe "$WATER_SHADERS" draws
			run "water: end to end, a GPU with one render target" e2e -- ./AssassinsCreedIIGame.exe "$WATER_SHADERS" onetarget
			run "water: end to end, the wave depth's and caustics' target failing" e2e -- ./AssassinsCreedIIGame.exe "$WATER_SHADERS" nolight
			run "water: end to end, the caustics' pattern failing" e2e -- ./AssassinsCreedIIGame.exe "$WATER_SHADERS" nopattern
			run "water: end to end, the reflections' target failing" e2e -- ./AssassinsCreedIIGame.exe "$WATER_SHADERS" nohits
			run "water: end to end, through the menu" e2e -- ./AssassinsCreedIIGame.exe "$WATER_SHADERS" menu
			run "water: end to end, every effect on" e2e -- ./AssassinsCreedIIGame.exe "$WATER_SHADERS" all
			if [ -n "$WATER_ALL" ]; then
				run "water: every water shader in the game is recognised" e2e -- ./AssassinsCreedIIGame.exe "$WATER_SHADERS" every "$WATER_ALL"
			fi
		fi
	else
		echo "== water: end to end skipped (no game water shader in ../re/shaders/water)"
	fi
	cd ..
}

# ---- Everything at once ----------------------------------------------------------------------------

suite_combined() {
	if build "combined end to end" $CXX $FLAGS -o combined_test.exe combined_test.cpp -ld3d9; then
		e2e_dir combined
		mv combined_test.exe combined/AssassinsCreedIIGame.exe
		for mode in order menus msaa taa taaoff noassist reset scissor refusal newdevice failed overlay retry; do
			run "combined: $mode" combined -- ./AssassinsCreedIIGame.exe $mode
		done
	fi
}

for suite in $SUITES; do
	suite_$suite
done

rm -f "$OUT"
echo
if [ -n "$FAILED" ]; then
	echo "FAILED:$FAILED"
	echo "($PASSED test runs passed)"
	exit 1
fi
echo "ALL TESTS PASSED ($PASSED test runs)"
exit 0
