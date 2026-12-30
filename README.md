# AC2 Shadow Overhaul

A graphics overhaul for **Assassin's Creed II** (the UPlay / Ubisoft Connect `AssassinsCreedIIGame.exe`):
longer and softer sun shadows, ambient occlusion and contact shadows, bounce light (SSGI),
volumetric fog with god rays and sun shafts, realistic water, temporal anti-aliasing and camera
motion blur. All of it is one plugin, `AC2ShadowOverhaul.asi`, and every effect works inside the game's own renderer
rather than as a post-process filter on top of it.

Assassin's Creed II cuts its shadows off a short distance from the camera. Parts of buildings only
start casting shadows once you get close, which shows up as a line sweeping across the city as
shadows pop in. Push the shadows out to fix that and you hit two more problems: the shadows turn
blocky, and past a point the game crashes. AC2 Shadow Overhaul fixes all three, then adds the
lighting effects the 2009 renderer never had.

## Features

### Shadows

- **No more shadow pop-in line.** Pushes out the distance at which buildings and smaller objects
  cast shadows, along with the sun shadow cascades and their fade-out. Every part has its own
  multiplier.
- **Shadows out to the horizon.** The sun cascades can reach up to 20x the vanilla distance.
- **Soft shadows.** The game blends shadow edges across a single shadow-map texel, which looks
  blocky once the shadows are stretched. This widens that blend to 2-4 texels (up to 25 samples)
  by rewriting the game's shadow shaders as they load. The cascades stay seam-free.
  Optional contact hardening (`[SoftShadows] ContactHardening`, off by default) varies that width
  with the distance to each shadow's caster: sharp where an object meets the ground, softer
  further away. The width is worked out in metres, so it matches across cascade boundaries.
- **Less z-fighting on far detail.** Drawn that far out, flat things on walls (flags, signs, shutters)
  can flicker, because the game's depth buffer can't tell them from the wall. "Precise far depth" in
  the Shadows & AO menu (`[DepthBuffer]`) draws the scene into a reversed, floating point depth
  buffer instead. On a GPU without that format it is a reversed 24-bit one, which helps less.
- **Crash fix.** The game keeps shadow casters in fixed-size lists with no bounds check, so long
  shadow distances crashed it. The lists are enlarged, and anything that still doesn't fit is
  skipped instead of corrupting memory.

### Lighting

- **Ambient occlusion.** Darkens the game's ambient light in corners, creases, under ledges and
  around characters, worked out from the scene depth every frame (GTAO, at half resolution). It is
  applied inside the game's own lighting, so sunlight, fog, the sky and transparent effects are left
  alone - unlike a post-process AO, which darkens all of them.
- **Contact shadows.** Short shadows traced through the scene depth towards the sun, for the small
  detail the shadow map is too coarse for: where feet, crates and ledges meet the ground, folds in
  clothing, window frames. Only sunlight is darkened; `Strength` (0-1) sets how much of it.
- **Surface normals.** Ambient occlusion, contact shadows and SSGI read each surface's own normal
  as the game lights it, normal map detail included, which the game's shaders now pass along with
  their lighting; where a shader doesn't, or the normal doesn't fit the surface the depth shows, the
  normal worked out from the depth is used, as before. `ShadingNormals` in the Shadows & AO menu switches it
  for comparison.
- **Works in tombs too.** Ambient occlusion and SSGI also cover tombs and other interiors that the sun
  never reaches. Soft and contact shadows do nothing there: they belong to the sun.
- **Bounce light (SSGI).** Light bounces off lit surfaces onto nearby ones: a sunlit wall brightens
  the street in front of it, red cloth tints the floor next to it, and courtyards fill with reflected
  sunlight. The bounce is added to the game's own ambient term before fog, so it is fogged like the
  rest of the scene. Ambient occlusion darkens only the game's baked ambient, not the bounce, which
  already carries its own occlusion; and the bounce is traced from the image after ambient occlusion
  and contact shadows, so it comes from the occluded light. Light keeps bouncing over successive
  frames (each frame's bounce lights the next), held in check so it can't build up without end even
  at the highest intensity; where the light changes (someone walks past a sunlit wall) the old bounce
  goes at once instead of trailing behind.

### Atmosphere

- **Volumetric fog.** Height fog lit by the sun through the game's own shadow map, so wherever
  sunlight gets between buildings, through arches or past towers you see shafts of light in the air.
  It follows the stretched shadow cascades, and is drawn before smoke, glass and other transparent
  effects. The fog veils the sky towards the horizon (`SkyFog`; 0 = the sky is never dimmed), but not around
  the sun, so the sun and the game's bloom around it are unchanged.
  Cover overhead (roofs, vaults, arcades, tombs, narrow alleys) holds back the sky light the fog
  scatters, so enclosed spaces don't glow with haze, and slowly drifting 3D noise breaks the fog
  into wisps.
- **Sun shafts.** Light streaks from the bright sky around the sun when it is partly hidden behind
  buildings, trees or clouds.

### Water

- **Realistic water.** The canals, rivers and lagoon get a new water shader in place of the game's
  flat tinted plane:
  - **Refraction.** What's under the surface (canal walls, steps, the bottom, the legs of a jetty) is
    seen through the water and bent by the waves, more through deep water than shallow. Nothing
    above the water is ever pulled into it.
  - **Depth and colour.** Light is absorbed along its path through the water, red first, so shallow
    water near the walls stays clear and deep water fades to murky green-blue. `Clarity` sets how
    many metres you can see into it, and the water's own colour comes from the game's material for
    each place.
  - **Waves.** Animated waves, from ripples of a few centimetres to waves several metres long, each
    moving at the real speed for its size. They run mostly with the wind, and some bounce back off
    the canal walls. Their size, strength, speed and direction are settings.
  - **Waves in 3D.** The game's water is a flat sheet. Here the view is traced through the heights of
    the waves, so near waves stand in front of the ones behind them and slide over each other as you
    move, and the waterline climbs and falls on walls, posts and steps (`WaveDepth`; 0 turns it off). The small ripples can have relief of their own too
    (`RippleDepth`, off by default).
  - **Reflections and glints.** The game's own mirror reflection of the buildings is bent by the
    waves and blended in by viewing angle (Fresnel). Sun glints sparkle up close and spread into a
    soft glare on distant water instead of flickering. Both use the game's sun, shadows and cloud
    shadows.
  - **The finishing touches.** A thin line of foam where the water meets walls and steps, the edges
    blended softly into what's under them, and the game's fog over it all.
  - **Caustics.** The waves gather the sunlight into a moving net of bright lines on whatever is under
    the water: the bottom, steps, walls, a boat's hull. It is worked out from the same waves, sharpens
    and blurs with depth, is weaker in shade (how much is a setting) and fades at night and in murky
    water. Needs something to land on, and the game leaves out the bottom of much of its deep water:
    the open Venetian lagoon has none.
  - **Screen-space reflections.** On top of the game's mirror reflection, which leaves out a lot of
    detail, what is on screen (posts, boats, people, the fronts of buildings) is reflected too.
    Where the screen has nothing to reflect, the game's reflection shows.
  - **Night brightness and tint.** At night (by the game's clock) the water's own light and its
    reflections can be lifted separately (realistic water is nearly black at night) without changing
    it by day, and red, green and blue controls shift its hue.
- **Settings per location.** Florence, Tuscany, Monteriggioni, Romagna, Venice, the Apennines and
  Rome can each have their own water settings, and Florence, Romagna, Venice and Rome have some
  built in. The Water menu shows and changes the settings of the location you are in (its status
  line says which), and saves them in that location's section of the ini (`[Water.Venice]` and so
  on). A setting you change in `[Water]` itself applies to every location that doesn't have it in
  its own section. Anywhere else ("Other") keeps the game's water unless you set `[Water]
  ApplyToOther=1` ("Water in other places" in the menu's advanced mode); `[Water.Other]` holds the
  settings used there. If the location can't be detected in your game build, the new water is used
  everywhere.

### Anti-aliasing

- **Temporal anti-aliasing (TAA).** Smooths jagged edges and shimmer by blending each frame with
  the previous ones, at engine level: the game's geometry is jittered by a fraction of a pixel each
  frame and the result is resolved before bloom and tone mapping, so the HUD stays sharp.
- **Crisp, not blurry.** While the camera moves, TAA lets each new frame count more the more its
  re-fetch of the history would soften it (`[TAA] MotionSharpness`), so the softening doesn't pile
  up over frames. A contrast-adaptive sharpen (`[TAA] Sharpness`) brings back texture detail;
  `SharpenOvershoot` limits its halos (0 = none at all, but a much subtler sharpen). `MotionPixels`, `Feedback` and `MotionFeedback` fine-tune the trade-off between
  sharpness and shimmer, and `SharpEdgeHistory` (on by default) sharpens the history beside the
  edges of nearer things. All of these are in the TAA menu.
- **The other effects work with it, but don't need it.** Every effect accounts for TAA's jitter when
  it reconstructs positions from depth, and while TAA runs the volumetric fog varies its sampling
  noise every frame for TAA to average out (`[TAA] AssistEffects`). Ambient occlusion, contact
  shadows and SSGI keep the same noise as without TAA: TAA can't follow moving characters (the game
  has no motion vectors), so per-frame noise on them would show through as noise and swimming. With
  TAA off each effect behaves exactly as it does on its own.
- **Water stays lively under TAA.** The water marks where it is drawn, and TAA gives each new frame
  more weight there (`[TAA] WaterResponse`), so moving waves and their bends of the reflection
  aren't averaged flat. On water the reflection's sampling noise stays the same every frame.

### Motion

- **Camera motion blur.** Turning and running blur the view along its motion, before bloom and tone
  mapping so the HUD stays sharp. Each pixel's motion comes from the game's depth and the camera's
  movement since the last frame, so near things streak more than far ones, and a depth-aware filter
  keeps the edges of things in front correct. Ezio moves with the camera, so the blur fades out over
  the first few metres (`NearFadeStart` / `NearFadeEnd`, 3 and 7 m) and he stays sharp while the
  street behind him streaks. On horseback the camera sits further back and the horse fills the near
  metres, so riding has its own pair (`HorseNearFadeStart` / `HorseNearFadeEnd`, 7 and 10 m); the
  plugin reads from the game whether Ezio is riding and eases between the two over half a second.
  Nothing runs while the camera stands still.

### Everything

- **Live tuning.** Six in-game menus (see below) change the settings on the fly, in a simple mode with the
  main ones or an advanced mode with all of them; changes are saved to the ini.
- **MSAA warning.** The screen-space effects can't work while the game's own anti-aliasing (MSAA) is
  on. If it is, a red warning on screen names the effects that are switched off because of it.
- **Safe by design.** Every patch is found by byte signature and is skipped if the exe doesn't
  match. Shaders it doesn't recognise are left untouched. If the game crashes,
  `AC2ShadowOverhaul.log` records where (logging is off by default: set `[Debug] EnableLogging=1`
  when reporting a problem).

## Install

1. You need an ASI loader (Ultimate ASI Loader as `dinput8.dll` in the game folder, as used by
   EaglePatch+). It has to load plugins when the game starts, before the game sets up Direct3D: a
   loader or injector that loads them later leaves only the longer shadow distances working (blocky
   shadows, no menus). AC2 Shadow Overhaul notices that and says so in a message box.
2. Copy `scripts\AC2ShadowOverhaul.asi` and `scripts\AC2ShadowOverhaul.ini` into the game's
   `scripts` folder. If you're updating and want to keep your settings, see
   [Updating](#updating-from-an-older-version) first: don't replace your ini.
3. **Delete the separate plugins this one now includes**, with their `.ini` files: `AC2SSGI.asi`,
   `AC2Volumetrics.asi`, `AC2TAA.asi`, and the old names of this mod, `AC2Graphics.asi` and
   `AC2Shadows.asi`. While any of them is installed AC2 Shadow Overhaul does nothing at all (to avoid
   patching the game twice) and shows a message box listing them at startup.
4. In the game's graphics options, **switch anti-aliasing off**: ambient occlusion, contact shadows,
   SSGI, the volumetrics, TAA, motion blur and the water all need it off (TAA replaces it).
5. **Apply a 4GB patch** (large address aware) to `AssassinsCreedIIGame.exe` if you haven't already.
   Without it the game only gets 2 GB of memory to address, and the game, ReShade and the effects
   together can run out of it. The game doesn't catch that, so it shows as a white or garbled sky,
   missing textures or a black screen. With logging on, `AC2ShadowOverhaul.log` says whether the patch
   is applied.
6. It works alongside EaglePatch+ but doesn't depend on it. EaglePatch+ is strongly recommended
   for the shadow resolution boost below.

Every effect is on by default. Each has `Enabled` in its ini section (`0` leaves the game
completely untouched by it; needs a restart) and an on/off switch in its menu.

## Updating from an older version

Replace `AC2ShadowOverhaul.asi` and keep your own `AC2ShadowOverhaul.ini`: your settings still work, and
settings it doesn't have yet use their defaults, the new water for each location included (the menus add
them to it when you change them). The new ini has a comment for every setting, so it's worth keeping a copy
elsewhere to look things up. To start fresh instead, replace the ini too.

Coming from a version where each effect had its own menu key (F9, F3, F11, F1, F6):

- **All menus are now under F1.** `MenuKey`, `SSGIMenuKey`, `TAAMenuKey`, `VolumetricsMenuKey` and
  `MotionBlurMenuKey` no longer do anything. To use another key, or none (`0`), add `MainMenuKey` to
  `[Menu]`, for example `MainMenuKey=0x78` for F9. Do that too if you gave F1 to `AllEffectsKey` or
  `FrameTimesKey`. `StartVisible=1` now shows the main menu at start.
- **Some defaults changed**, and your ini still has the old ones. For the new look, set `[SoftShadows]
  MinWidth=2.0`, `[SSGI] Intensity=1.0` and `Slices=2`, `[VolumetricFog] HeightFalloff=0.0225` and `Steps=24`,
  and `[TAA] Sharpness=0.50` (TAA sharpening was reworked, so adjust it again if you had changed it).
- **The new water starts switched on.** To leave it off, add `Enabled=0` under a `[Water]` section.

## Recommended: raise the shadow resolution with EaglePatch+

Stretching the shadows over a longer distance spreads the same shadow map over a larger area, so
they get blurrier and blockier. The vanilla shadow map is only 1024x1024, which isn't enough for
the larger distances. EaglePatch+ can raise it to 4096x4096, which is 4x the detail in each
direction and makes the longer distances look right.

In EaglePatch+'s ini (`EaglePatchAC2.ini`), set:

```
ImproveShadowMapResolution=1
```

This mod doesn't change the shadow map size itself; it leaves that to EaglePatch+ so the two don't
fight over the same setting. Without it, the shipped settings still work, but shadows look
softer and blurrier.

The shipped shadow settings are `ShadowDistanceScale=1.0`, `ShadowCascadeSplitScale=6.0`,
`ShadowCasterDistanceScale=10.0`, `DetailDrawDistanceScale=20.0` and `[SoftShadows] FilterWidth=4`.
Each setting in `AC2ShadowOverhaul.ini` has a comment with its range (the water's look is under
[Water settings](#water-settings)), and the ones with a big effect on
the picture or on performance say so. If the log shows "Render lists full", some distant shadows
are being skipped; lower `ShadowCasterDistanceScale` / `DetailDrawDistanceScale` a little.

## In-game menus

**F1** (`[Menu] MainMenuKey`, rebindable; 0 = no menus) opens the main menu in the top-right corner,
a list of the feature menus. Select one and press Enter to open it; 0 (Back) goes back to the list,
and on the list itself closes it. `[Menu] StartVisible=1` shows the list at start. F1 closes everything from anywhere.

| Main menu entry | Settings |
|---|---|
| Shadows & AO settings | shadow distances, soft shadows, ambient occlusion, contact shadows |
| SSGI settings | SSGI (with a status line saying whether it is working) |
| Volumetrics settings | fog and sun shafts |
| TAA settings | TAA (with a status line saying whether it is working) |
| Motion blur settings | motion blur (with a status line) |
| Water settings | water (with a status line, which also says whose location settings are in use) |

**Del** switches every menu between two modes while
one is open. The title says which is on, the last line of every list what Del switches to, and it is saved (`[Menu] AdvancedMode`, 0 = simple by default):

- **Simple** lists only the settings most worth changing, below.
- **Advanced** lists every setting the menus have. A few are in the ini only, and marked so there.

| Menu | Settings in simple mode |
|---|---|
| Shadows & AO | Shadow distance, Cascade splits, Caster distance, Detail draw distance, Soft shadow width, Ambient occlusion, AO strength, Contact shadows, Contact hardening, Precise far depth, All shadow effects |
| SSGI | on/off, Intensity, Slices, Steps, Trace resolution |
| Volumetrics | Volumetric fog, Fog density, Sun scattering (god rays), Sun focus, Sky light scattering, Fog over the sky (horizon blend), Sun shafts, Shaft intensity, All volumetric effects |
| TAA | on/off, Sharpness, Texture mip bias, Average the fog's noise, Water response |
| Motion blur | on/off, Strength, Shutter (blur length), the near fade and horseback fade distances, Debug view |
| Water | on/off, Wave strength, Wave depth (3D), Wave size, Wave speed, Wind direction, Clarity, Refraction, Reflection distortion, Sun glints, Shore foam, Caustics, Night brightness, Night reflections, Tint red / green / blue, Saturation, Brightness, Screen-space reflections, Reflection resolution, Reflection strength, Wave Fresnel (near) |

The mode only changes what is listed: a setting simple mode leaves out keeps its value and its effect. The other
debug views are advanced, but a separate "Debug view" setting left on stays listed in simple mode until it is
switched off.

A menu with more than 20 settings listed (Water, in both modes) is split into pages, with the page
number below the list. **+** goes to the next page and **-** to the previous one (the main keyboard's or
the numpad's); Up and Down also carry on from one page to the next.

**F5** (`[Menu] AllEffectsKey`) switches every effect off and back on at once, for a quick comparison
with the vanilla game: shadows, AO, contact shadows, SSGI, the volumetrics, TAA, motion blur and the water. Turning them back on
restores whatever was on before, and it isn't saved. While everything is off a small note says so in
the top-left corner.

**#** (`[Menu] FrameTimesKey`, 0xDE: the `#` key on a UK keyboard, `'` on a US one) shows or hides a
list in the top-left corner of the GPU time each running effect takes (AO + contact shadows, SSGI,
volumetrics, TAA, motion blur, the water's wave textures and scene copy), their total, and the whole frame's time for scale. Whether it is
shown is saved (`[Debug] ShowFrameTimes`, off by default), and the GPU times are measured only while
it is shown. It measures the passes the effects add, not the extra work inside the game's own shaders
(soft shadow filtering, the bigger shadow maps, the water shader itself).

F1, F5 and # are the only keys the mod uses while every menu is hidden.

| Key | Action (while a menu is shown) |
|---|---|
| Up / Down | select a feature or setting |
| 1-9 | jump to the first nine listed (on the page shown) |
| Enter (or Right) | main menu: open the selected feature's menu |
| Left / Right | feature menu: change the selected setting (hold to repeat) |
| Del | switch between simple and advanced mode |
| + / - | feature menu with more than one page: next / previous page |
| 0 | back to the main menu / close the main menu |
| F1 | close |

While a menu is open all these keys but F1 go to the menu only; the game doesn't see them.

Every change applies at once and is saved to the ini a second later. The exceptions are the two
comparison switches, which aren't saved: "All shadow effects" in the Shadows & AO menu switches the shadow
tweaks, soft shadows, ambient occlusion and contact shadows off and back on for a quick comparison
with vanilla, and "All volumetric effects" in the Volumetrics menu does the same for the fog and shafts.
Soft shadow width 0 is the game's own filter; contact hardening only applies while soft shadows are
on, and a change to its penumbra or widths rebuilds the shadow shaders a moment after the last key
press (a short hitch). With `[Debug] FrameDump=1` the last entry of the Shadows & AO
menu in advanced mode, "Frame dump", writes a frame dump (diagnostic); `[Debug] FrameDumpKey` can also give it a
hotkey for debugging (off by default).

`[Debug] TimeOfDay=1` turns on a time of day control for debugging (off by default): F8 switches
between a forced day (12:00) and a forced night (00:00), and holding `[` or `]` moves the hour back or
forward (2 hours a second), with the hour shown in the bottom-left corner. The forced hour is kept
until the game is restarted. With it off the keys do nothing and nothing is shown.

### Water settings

How the water looks is built into the mod, so these aren't in the shipped ini. The Water menu saves what you
change in the section of the location you are in (`[Water.Venice]` and so on; `[Water.Other]` for places
outside the seven main ones). Delete that section to go back to the defaults. To set something for every
location at once, add it to `[Water]` by hand; a location's own section
still goes before that, and a value equal to the default below counts as not set.

The resolution of the caustics and of the reflections is the same everywhere: `CausticsResolution` and
`ReflectionResolution` in `[Water]`, also in the menu.

The defaults below are those of Tuscany, Monteriggioni and the Apennines; the other locations have some of their own.

| Setting | Range | Default | What it does |
|---|---|---|---|
| `WaveStrength` | 0-3 | 1 | Slope of the waves (0 = flat mirror) |
| `WaveDepth` | 0-10 | 1 | 3D relief of the waves (0 = off, 1 = their real height) |
| `RippleDepth` | 0-10 | 0 | 3D relief of the small ripples; needs `WaveDepth` |
| `WaveSize` | 0.25-4 | 1 | Size of the waves |
| `WaveSpeed` | 0-3 | 1 | Speed of the waves |
| `WindDirection` | degrees | 45 | Direction the waves run towards (0 = east) |
| `Clarity` | 0.25-20 | 2.5 | How far you can see into the water, in metres |
| `Refraction` | 0-3 | 1 | How strongly the waves bend what is under the surface |
| `ReflectionDistortion` | 0-3 | 1 | How strongly the waves bend the reflection |
| `SunGlints` | 0-3 | 1 | Brightness of the sun's glints |
| `ShoreFoam` | 0-1 | 0.3 | Foam where the water meets walls and steps |
| `Caustics` | 0-3 | 1 | The net of light the waves cast on what's under the water (0 = off) |
| `CausticsInShade` | 0-1 | 0.5 | Strength of the caustics out of the sun |
| `CausticsSize` | 0.25-4 | 1 | Size of the caustics' pattern |
| `NightBrightness` | 0-4 | 1 | At night, the water's own light x (1 + this) |
| `NightReflections` | 0-4 | 1 | At night, the reflection x (1 + this) |
| `TintRed`, `TintGreen`, `TintBlue` | 0-2 | 1 | Multipliers of the water's colour |
| `Saturation` | 0-4 | 1 | Of the water's colour (0 = grey) |
| `Brightness` | 0.01-4 | 1 | Of the water's colour |
| `ScreenSpaceReflections` | 0-1 | 1 | Strength of the reflections of what's on screen (0 = off) |
| `ReflectionStrength` | 0-10 | 1 | How much the surface reflects (1 = physical) |
| `WaveFresnel` | 0-1 | 0.3 | How much each wave's slope changes the reflection (1 = physical, with dark patches at low angles) |
| `WaveFresnelFar` | 0-1 | 0.3 | The same at `WaveFresnelDistance` and beyond, with `WaveFresnelCurve` on |
| `WaveFresnelDistance` | 10-3000 | 200 | In metres |
| `WaveFresnelCurve` | 0-8 | 0 | How it changes with distance: 0 = off, 1 = linear, higher = later, lower = earlier |

## Troubleshooting

**The menus don't open, F5 does nothing and shadows are longer but blocky.** The plugin is loaded
but couldn't attach to the game's Direct3D device, so only the shadow distance patches run: soft
shadows, the effects and the menus all need the device. A message box at startup says so (turn it
off with `[Debug] HookWarning=0`). Usually the ASI loader loads plugins too late: use Ultimate ASI
Loader as `dinput8.dll` next to `AssassinsCreedIIGame.exe`. If that doesn't fix it, set
`[Debug] EnableLogging=1` and include `AC2ShadowOverhaul.log` with your report; it lists every mod
and loader DLL in the game at startup.

Another overlay can also take the plugin's Direct3D hooks away after it set them (seen with the Steam
overlay): the plugin notices, logs what replaced them ("Device hooks lost") and puts them back, in
front of the overlay's own hooks so the overlay keeps working. If something keeps taking them, it gives
up after a few tries and says so in the log; then try the game with the Steam or Ubisoft overlay
switched off. `[Debug] HookRepair=0` turns the repair off (the log still says what happened).

## Building

A 32-bit build is needed. The project uses [llvm-mingw](https://github.com/mstorsjo/llvm-mingw)
(any release with an `i686-w64-mingw32` target):

```sh
./build.sh /path/to/llvm-mingw/bin     # or set LLVM_MINGW, or put the toolchain on PATH
```

This writes `dist/scripts/AC2ShadowOverhaul.asi` (+ ini).

## Tests

`tests/run_tests.sh [--full] [path-to-llvm-mingw/bin] [suite...]` builds the mod once and runs the offline
tests (all of them, or only the suites named: `core shadows hooks ssgi vol taa mb water combined`; `--full`
adds the slow comparisons behind the effects' noise settings),
which need neither the game nor a GPU, and exits non-zero if any check fails: end-to-end tests that
load the built .asi into a fake `AssassinsCreedIIGame.exe` over a mock `d3d9.dll` (`tests/mockd3d`)
for the shadows and AO, SSGI (`tests/ssgi`), the volumetrics (`tests/vol`), TAA (`tests/taa`),
motion blur (`tests/mb`) and the water (`tests/water`, with the game's water shader from a frame dump
in `re/shaders/water`),
each alone and with every effect on, plus a combined test (`tests/combined_test.cpp`: the frame order
of all effects, one menu at a time, MSAA, refusal next to an old plugin); the effects' shaders run on
Windows' software renderer (WARP) over synthetic scenes; unit tests of the shared core (`tests/core`:
camera maths, shader constant tables, the menu engine) and of the vertex shader jitter; and, if you
have exported shaders (`re/shaders/dump`, `re/shaders/vs`), tests that run the soft shadow, AO, SSGI,
and TAA rewriters over real game shaders. After editing an effect's HLSL (`src/shaders/ao.hlsl`,
`src/ssgi/shaders/ssgi.hlsl`, `src/vol/shaders/volumetrics.hlsl`, `src/taa/shaders/taa.hlsl`,
`src/mb/shaders/motionblur.hlsl`, `src/water/shaders/water.hlsl`),
regenerate its `shaders_gen.h` with `tools/gen_shaders.c` (instructions at its top); `build.sh` stops if
one is out of date. See the comments
at the top of each file in `tests/` for the others. `tests/perf/gpu_bench.cpp` (not part of the suite)
times two versions of the shaders against each other on the real GPU and compares their pictures; run it
two or three times and take the last, as drivers keep optimising a new shader in the background.

`re/` holds the small scripts used to find the hook sites in the exe. They work on a disassembly you
generate yourself from your own copy of the game; none of the game's code or data is in this repo.

## How it works

- Shadow settings are applied with signature-scanned hooks on the cascade builder and the
  visibility-distance setter; the render list capacity patch and its guards are in `src/shadows.cpp`.
- Soft shadows (`src/softshadows.cpp`) rewrite the SM3 pixel shaders that sample the shadow atlas,
  replacing the game's 4-tap bilinear filter with an N x N box filter clamped to each cascade's tile.
  Contact hardening is a variant of its own: one read of the 5 x 5 texels around the sample finds
  the blockers and their mean distance above the receiver (via `g_ShadowNearFar`), the penumbra in
  metres becomes texels through the cascade's `g_ShadowScalesX`, and a box of that continuous
  width is filtered over the same texels.
- Ambient occlusion and contact shadows (`src/ao.cpp`, `src/shaders/ao.hlsl`) and SSGI (`src/ssgi`)
  share one shader rewrite (`src/litshader.cpp`): one dataflow analysis traces each opaque shader's
  baked indirect light and shadowed sun light from the ambient cube / world lightmap and the shadow
  map to where they are added together. AO gets them as two extra outputs; SSGI adds its bounce
  light to the indirect term after AO's copy is taken, so AO darkens only the game's baked light.
  After the opaque pass, GTAO and a short ray march towards the sun are computed from the game's own
  z/w target, blurred, and the occluded share of each light is subtracted from the scene, before
  SSGI traces the result and before the sky and transparents are drawn.
- `src/framedump.cpp` hooks D3D9 (through `Direct3DCreate9`, so it works under ReShade) to rewrite
  shaders as they are created and to produce the frame dump. It feeds every device call to the
  effects through `src/features.cpp` (SSGI in `src/ssgi`, volumetrics in `src/vol`, TAA in `src/taa`,
  motion blur in `src/mb`, water in `src/water`).
- `src/core` is what the effects share: shader constant tables (`shaderinfo`), the camera and its
  reprojection maths (`camera`), the main-pass and per-frame camera tracker (`scene`), the menu
  engine behind all six menus (`menu`), the fullscreen-pass plumbing (`fxpass`), and the half-res
  normals and depth that AO and SSGI both read, made once per frame (`geoprep`).
- Volumetrics (`src/vol`) read the camera, the sun shadow atlas's light-space matrix and cascade
  layout, the sun and the fog colour from the opaque draws' shader constants. After the sky they ray
  march the height fog at half resolution, looking each step up in the shadow atlas exactly as the
  game's shaders do, blur it, add quarter-resolution radial sun shafts, and composite as
  `scene x transmittance + scattered light + shafts`; the sky is dimmed only by `SkyFog`'s share, and not
  around the sun.
- TAA (`src/taa`) appends a sub-pixel jitter (`c255`) to every geometry vertex shader, resolves the
  scene against its reprojected history at the game's first read of the scene colour (after every
  other effect), and reports the jitter and history state to `src/core/scene`, which the other
  effects use for jitter-correct reconstruction and per-frame noise.
- Motion blur (`src/mb`) runs at the first read of the scene colour, after TAA's resolve: every
  pixel's motion is reprojected from the z/w target with last frame's camera (and faded out over
  the first metres of depth, where the followed figure is), then a tile-max / neighbour-max
  reconstruction filter (with jittered tile lookups and split sampling) blurs the scene colour.
- Water (`src/water`) recognises the game's water pixel shader by its constant table when it is
  created. At each of its draws it swaps in `PS_Water` (`src/water/shaders/water.hlsl`), which takes
  the same vertex shader outputs and reads the game's own constants and textures: the planar
  reflection, the z/w target, the shadow atlas, cloud shadows and the world lightmap. Before the first
  water draw of a frame it copies the scene colour (for the refraction) and draws two 256 x 256
  wave tiles. Each tile is a sum of 28 directional waves whose wave vectors are whole numbers of
  cycles across it, so it tiles, with their phases of the frame, and it is mipmapped so the slope
  variance widens the sun's highlight in the distance. Everything the swap changes is put back after
  the draw through a recorded state block. The caustics' pattern is made each frame by sending a
  512 x 512 grid of light through the waves and adding up where it lands at four depths. Each water
  mesh is drawn once more just before its own draw (`Fx_BeforePrePass`): this pre-pass marches the
  view ray through the wave tiles' heights to the point of the surface it really meets, works out how
  much the pattern lights what's under the water, and traces the screen-space reflections through the
  z/w target, into two FP16 targets that `PS_Water` then reads. What is off is left out, and with
  all three off the pre-pass is skipped.
- `src/crashlog.cpp` logs the faulting address, stack and address-space use when the game crashes.

## Disclaimer

Not affiliated with or endorsed by Ubisoft. Assassin's Creed is a trademark of Ubisoft. This
repository contains no game code or assets; you need your own copy of the game.
