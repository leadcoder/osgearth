# osgEarth on OpenGL ES / Android — plan

Goal: get osgEarth running on Android using OpenGL ES. First milestone is an **unlit globe**
(one imagery layer, no elevation, no sky, no lighting). Full shader coverage comes later.

## What already exists

- **vcpkg osg port supports GLES profiles.** `ports/osg/portfile.cmake` reads `osg_OPENGL_PROFILE`
  (`GL2`, `GL3`, `GLCORE`, `GLES2`, `GLES3`, `GLES2+GLES3`), settable from a custom triplet.
- **Leftover GLES code in osgEarth** (from the old iOS build) guarded by `OSG_GLES*_AVAILABLE` in
  `Capabilities.cpp`, `ShaderFactory.cpp` and `VirtualProgram.cpp` (merges all shader sources into one).
  It has bit-rotted: `ShaderFactory::getGLSLHeader()` emits `precision highp float` without a
  semicolon, and would produce `#version 320` without `es`.
- **Rex has a non-GL4 path.** The `.GL4.glsl` shaders, SSBOs and `glMultiDrawElementsIndirectBindlessNV`
  are only used when `GLUtils::useNVGL()` is true. Non-NVIDIA drivers already use the plain
  uniform/sampler shaders (`RexEngine.vert.glsl`, `RexEngine.ImageLayer.glsl`, ...). That is the path to port.
- `GLUtils.cpp` already enables `setUseModelViewAndProjectionUniforms(true)` and
  `setUseVertexAttributeAliasing(true)`, which GLES requires.
- No hard "requires GL 4.x" check at startup.

## OSG override (overlay port)

On X11, OSG 3.6.5 only uses EGL for GLES1/GLES2:

- `include/osgViewer/api/X11/GraphicsHandleX11` defines `OSG_USE_EGL` only for
  `OSG_GLES1_AVAILABLE || OSG_GLES2_AVAILABLE`. A pure `GLES3` build would try GLX.
- `src/osgViewer/GraphicsWindowX11.cpp` hard-codes `EGL_CONTEXT_CLIENT_VERSION = 2`.

The `GLES2+GLES3` profile avoids the first issue but also defines `OSG_GLES2_AVAILABLE`, which pushes
osgEarth into GLES2-only fallbacks (e.g. no `gl_FragDepth`). Instead, add an overlay port
`cmake/ports/osg` (copy of upstream + one patch) that:

1. Defines `OSG_USE_EGL` for GLES3 as well.
2. Requests client version 3.
3. Sets `OPENGL_HEADER1` to `#include <GLES3/gl32.h>` (instead of `gl3.h`) so ES 3.2 symbols
   (SSBO, texture buffers, geometry/tessellation enums) are declared.

**Target: OpenGL ES 3.2 (`#version 320 es`).** Has SSBOs, compute, geometry/tessellation shaders;
supported by most Android devices from ~2018 on.

## Testing without Android

Cheapest to most realistic:

1. **Desktop Linux with an EGL GLES 3.2 context.** New triplet `cmake/triplets/x64-linux-gles.cmake`:
   ```cmake
   # (plus the usual x64-linux settings)
   if(PORT STREQUAL "osg")
       set(osg_OPENGL_PROFILE GLES3)
   endif()
   ```
   Use a separate build directory. Mesa and the NVIDIA driver both expose GLES 3.2 via EGL. Same
   compile-time `#if`s, shader headers and context type as Android, with the normal debugger,
   RenderDoc and apitrace available.
2. **Offline shader validation.** Run with `OSGEARTH_DUMP_SHADERS=1` and validate the dumped shaders with
   `glslangValidator` (ES profile). Catches things lenient desktop drivers accept, e.g. uniform
   initializers such as `uniform bool oe_layer_morphImagery = true;` in `RexEngine.ImageLayer.glsl`,
   which are illegal in GLSL ES (~10 shader files in core + rex have this).
3. **ANGLE** (optional): point `LD_LIBRARY_PATH` at ANGLE's `libEGL`/`libGLESv2`. That is the GLES
   implementation on many newer Android devices, and stricter than Mesa.
4. **Headless CI:** Mesa llvmpipe + EGL pbuffer/surfaceless to run `osgearth_tests` or screenshot comparisons.
5. Only then: Android emulator (`x86_64-android`), then a real device.

## Phases

### Phase 0 — OSG on GLES, no osgEarth
- Add the osg overlay port and the `x64-linux-gles` triplet.
- Trim heavy deps for the experiment (aws-sdk, benchmark, GDAL tools) via a manifest feature;
  a new triplet rebuilds all deps, and these also hurt on Android later.
- **Done when:** a GLSL ES scene renders through EGL on X11.
- **Status: done (2026-12-01).**
  - Overlay port `cmake/ports/osg` (upstream port-version 29 + `gles3-egl.patch`, bumped to 30): `OSG_USE_EGL`
    for GLES3 on X11, EGL client version 3, Android `dlopen("libGLESv3.so")` for GLES3. Portfile: GLES3 uses
    `<GLES3/gl32.h>`; on Linux `OPENGL_gl_LIBRARY` = full path of `libGLESv2` (OSG treats it as a file dependency).
  - Triplet `cmake/triplets/x64-linux-gles.cmake` (osg shared + GLES3, other deps static, release only).
  - Built standalone: `vcpkg install "osg[core,tools,plugins,freetype,fontconfig]:x64-linux-gles" --classic
    --overlay-ports=cmake/ports --overlay-triplets=cmake/triplets --x-install-root=build/gles-osg/installed`.
  - Result: `OpenGL ES 3.2 Mesa 26.0.8`, `GLSL ES 3.20` on Intel UHD (TGL). A `#version 320 es` shader using
    OSG aliased built-ins renders correctly; `cessna.osgb` loads and renders via `ShaderGenVisitor`.
  - Note: plain `osgviewer cow.osgt` draws nothing on GLES3 (fixed function; `View.cpp` only runs
    `ShaderGenVisitor` for GLES2). Deliberately not patched, it would attach programs to osgEarth state sets.
  - Open: one `invalid enumerant` after the first `Texture2D` apply (state set in a render leaf, not from the
    scene's own geometry). Harmless so far.
  - Note: no `osgdb_png` in the classic install (nothing pulled in libpng); the osgEarth manifest will (gdal).

### Phase 1 — osgEarth compiles against GLES
- CMake: detect GLES from `osg/GL`; skip GL4-only modules (Prestige, Cesium, ClusterMesh/Chonk;
  ImGui for now — its GL3 backend supports ES3 so it can come back).
- Fix compile errors in core. Most GL4 calls go through extension function pointers, so they compile
  and are checked at runtime. Guard the rest (`glPolygonMode`, `GL_CLAMP_TO_BORDER`, `glGetTexImage`,
  `GL_DOUBLE`, ...) with `#if` or `Capabilities` checks.
- ~12 core files use SSBO/compute/bindless; most can be skipped in this phase.
- **Status: done (2026-12-01).** `build/gles` (triplet `x64-linux-gles`; examples, ImGui, Prestige, tests,
  docs OFF) compiles and links. Only 8 compile errors in core plus the sky_simple driver:
  - `CMakeLists.txt`: `OSGEARTH_OSG_IS_GLES` detected from `osg/GL`; `sky_simple` skipped on GLES
    (1D textures, `glDrawBuffer` in the Bruneton precompute `eb_ogl.cpp`).
  - `ShaderGenerator.cpp`: missing `#include <osg/Point>` in the existing GLES3 branch.
  - `DepthPyramid.cpp`: `glGetFloatv(GL_DEPTH_RANGE)` instead of `glGetDoublev` on GLES.
  - `GLUtils.cpp`: fallback `GL_TEXTURE_1D` define; `ComputeImageSession` readback stubbed on GLES (TODO).
  - `TileRasterizer.cpp`: readback stubbed on GLES, reports no samples (TODO: `glReadPixels` from the RTT FBO).
  - First run of `osgearth_viewer simple.earth`: EGL ES 3.2 context, terrain and image layer programs fail to
    compile because of the missing `;` after `precision highp float` in `ShaderFactory::getGLSLHeader()`.

### Phase 2 — unlit globe
- `ShaderFactory.cpp`: emit `#version 320 es` plus default precision for `float`, `int`,
  `sampler2D`, `sampler2DArray`.
- `ShaderLoader.cpp`: shaders hard-coding `#version 430/460` get rewritten or excluded on GLES.
- Rex: force the non-NVGL path, disable GPU tessellation and the geometry shader, fix legacy
  shaders (uniform initializers, `gl_MultiTexCoord0` -> OSG aliased attribute).
- Test map: one GDAL imagery layer, no elevation, no sky, no lighting.
- Loop: `OSGEARTH_DUMP_SHADERS` -> `glslangValidator` -> fix.
- Watch depth precision: `glClipControl` (reversed depth) is not core in GLES; check autoclip / log depth.
- **Status: unlit globe done (2026-12-01).** `osgearth_viewer simple.earth --window 100 100 800 600` renders the
  GeoTIFF globe on GLES 3.2 (Mesa Intel) with zero GL errors (`MESA_DEBUG=1`, `OSG_GL_ERROR_CHECKING=ON`).
  - `ShaderFactory::getGLSLHeader()`: `#version NNN es` + `highp` default precision for float/int and all
    sampler types without a default.
  - `ShaderMerger.cpp`: no longer forces `#version 300 es`/`310 es`; `GL_EXT_shader_io_blocks` only for 3.10.
  - osg overlay patch: `highp` on the `osg_*` declarations OSG injects (it converts *all* stages and inserts them
    above our precision statements); no `GL_TEXTURE_LOD_BIAS` texture parameter under GLES.
  - GLSL made strictly typed (valid on desktop too): `HexTiling.glsl` (loaded into every program by MapNode),
    `RexEngine.Morphing.glsl`/`RexEngine.vert.GL4.glsl` (`float(OE_TILE_SIZE)`), `LogDepthBuffer.VertOnly.glsl`.
  - Uniform initializers removed (illegal in GLSL ES): `oe_hex_tiler_gradient_bias`, `oe_VisibleLayer_depthOffset`
    (both 0 = unset default), `oe_layer_morphImagery` (default `true` now set on the rex terrain state set).
  - `Capabilities.cpp`: GLES treated as core profile (no `GL_CONTEXT_PROFILE_MASK` query, no point-sprite enable);
    `GL_MAX_VERTEX_OUTPUT_COMPONENTS` instead of `GL_MAX_VERTEX_VARYING_COMPONENTS`.
  - Debug aids: `OSGEARTH_DUMP_SHADERS=1` (merged sources), `MESA_DEBUG=1` (names the failing GL call).
  - Desktop verified (`build/desktop`, since replaced by `build/linux-dynamic`): `osgearth_tests` unchanged (181/187, same 6 failures + exit segfault);
    `simple.earth` and `composite_elevation.earth` frames are pixel-identical to the pre-change build; no shader errors.
- **Status: elevation (2026-12-02).** `composite_elevation.earth` (ContourMap over GDAL elevation) renders on GLES
  and matches the desktop frame (max 3/255 difference); `simple.earth` is pixel-identical to desktop.
  - Root cause of an all-blank GLES view with `osgearth_viewer`: `GL3RealizeOperation` switches OSG to NVIDIA-style
    attribute aliasing, but in OSG builds without legacy vertex array functions (GLES, GL3 core)
    `VertexArrayState::correctArrayDispatchAssigned()` only checks that a dispatcher exists, so the global
    VertexArrayState kept the compact slots (normal 1, texcoord0 3) while programs bound NVIDIA slots (2, 8).
    osg patch: `State::resetVertexAttributeAlias()` rebuilds the global VertexArrayState.
  - `uint64_t` shim (`#define uint64_t uvec2`) in the GLES shader header and right after the merged directives:
    the varying scanner ignores `#ifdef OE_USE_GL4` and declares bindless-handle varyings (ContourMap, Slug).
  - `ContourMap.glsl`: float literals.
  - Earlier GLES checks used a minimal viewer setup without `GL3RealizeOperation`; always verify through
    `MapNodeHelper` (what `osgearth_viewer` uses).
- **Status: close-up and lighting (2026-12-02), no code changes needed.** Mt Rainier (90 m DEM) side view at
  pitch -3, 40 km: relief and silhouette render on GLES; with `<sky_gl hours="16" ambient="0.2"/>` the terrain is
  Phong-lit (normals OK). GLES frames are pixel-identical to desktop (ContourMap variant within 3/255).
  Log depth (on by default in `MapNodeHelper`) works.
  - `--sky` always picks `sky_simple` for geographic maps, which is not built on GLES; use `<sky_gl/>` for now.
  - Not yet verified on GLES: `sky_simple` (atmosphere), features/annotations, text, models.

### Phase 3 — Android
- `arm64-android` (+ `x86_64-android` for the emulator) triplets with the NDK.
- Thin app shell: GLSurfaceView or NativeActivity + JNI into `osgViewer::Viewer`, wrapping the existing
  EGL context with `GraphicsWindowEmbedded`.
- Static plugin registration (earth plugin, rex driver, gdal).
- Ship GDAL/PROJ data and test data as APK assets.
- **Step 1 status: dependencies done (2026-12-02).** Toolchain on this machine: SDK `~/Android/Sdk` (platform 37,
  build-tools 36), NDK 30.0.16248370, emulator AVD `Medium_Phone` (x86_64, host GPU), JDK in `~/android-studio/jbr`.
  - `vcpkg.json`: aws-sdk (`s3`), `benchmarks`, gdal `tools` and `slughorn` (+harfbuzz) moved into default features
    (desktop unchanged); `basisu` (unsupported on Android) and `opengl` are `!android`.
  - Triplet `cmake/triplets/x64-android-gles.cmake` (stock x64-android, API 28, static, release, osg GLES3).
  - `ANDROID_NDK_HOME=~/Android/Sdk/ndk/30.0.16248370 vcpkg install --triplet x64-android-gles --x-no-default-features
    --overlay-triplets=cmake/triplets --x-install-root=build/android-x64/vcpkg_installed`: all ports including gdal,
    proj, geos, protobuf and osg (GLES3, `<GLES3/gl32.h>`, 81 static plugins) built in 11 min, no failures.
- **Step 2 status: osgEarth builds for Android (2026-12-02).** `build/android-x64` (Ninja; vcpkg toolchain chain-loading
  the NDK toolchain, `ANDROID_ABI=x86_64`, `ANDROID_PLATFORM=28`, `VCPKG_MANIFEST_NO_DEFAULT_FEATURES=ON`, static;
  tools, examples, ImGui, Prestige, tests, docs OFF): `libosgEarth.a` + 24 static driver plugins.
  - `CMakeLists.txt`: with a GLES OSG, `find_package(OpenGL COMPONENTS GLES3 EGL)`; where no desktop GL exists
    (Android) `OpenGL::GL` becomes an interface target forwarding to `OpenGL::GLES3` + `OpenGL::EGL`.
  - `Notify.cpp`: no `backtrace()` before Android API 33 (call stack left empty).
  - `libosgEarth.a` is ~410 MB because the NDK toolchain adds `-g`; stripped when packaged.
- **Step 3 status: osgEarth runs on Android (2026-12-02).** The emulator (`Medium_Phone_API_37.0`, x86_64, guest
  OpenGL ES 3.0 translated to Mesa Intel) shows the `simple.earth` globe full screen; one-finger drag rotates it.
  - App: `src/applications/osgearth_android` (NativeActivity, no Java). Extracts assets (`maps`, `data`, `proj`,
    `gdal`) to internal storage, creates an EGL ES 3 context, runs a single-threaded `osgViewer` embedded in it
    and loads the map through `MapNodeHelper`. osgEarth + drivers linked as whole archives (static registration).
  - APK without Gradle: target `osgearth_android_apk` runs `PackageApk.cmake` (aapt2, aapt, zipalign, apksigner
    with Android Studio's JBR and `~/.android/debug.keystore`). Output
    `build/android-x64/src/applications/osgearth_android/osgearth-x86_64.apk` (~37 MB).
  - Run: `emulator -avd Medium_Phone_API_37.0 -gpu host`, `adb -s emulator-5554 install -r <apk>`,
    `adb -s emulator-5554 shell am start -n org.osgearth.viewer/android.app.NativeActivity`,
    logs `adb logcat -s osgEarthAndroid osgEarth OSG`, screenshot `adb exec-out screencap -p`.
  - `Capabilities.cpp`: on Android, query the application's current EGL context (no OSG windowing system).
  - `Notify.cpp`: spdlog logs to logcat (tag `osgEarth`) on Android.
  - `ShaderFactory.cpp`: GLSL ES < 3.20 has no in/out interface blocks; with only vertex+fragment stages the
    `VP_PerVertex` block becomes individual `vp_PerVertex_*` varyings.
  - `VCPKG_OVERLAY_TRIPLETS` must be an absolute path in the CMake cache (Ninja/Make re-run CMake from the
    build directory).
- **Device status (2026-12-02):** arm64 build (`build/android-arm64`, triplet `arm64-android-gles`, no code changes)
  runs on a Galaxy Tab S10 (SM-X730, Android 17): OpenGL ES 3.2 on Mali-G925-Immortalis MC12, GLSL ES 3.20,
  2560x1600. `simple.earth` globe renders, no shader or GL errors. The tablet can appear twice in `adb devices`
  (two USB transports); address it with `adb -t <transport_id>`.
- **Touch and lifecycle (2026-12-02):** Android motion events become OSG multi-touch events (all pointers, with
  BEGAN/MOVED/STATIONARY/ENDED phases and double-tap detection), so EarthManipulator's built-in gestures apply:
  one-finger pan, pinch zoom, twist / two-finger drag rotate, double-tap goto. Touch Y is flipped to grow upwards
  (EarthManipulator's touch deltas expect Y up). The EGL context and viewer persist across window loss; only the
  surface is destroyed/recreated (verified with Home + relaunch on emulator and tablet: same process, map intact).
  Pan verified with `adb shell input swipe`; pinch/twist need a real two-finger test (SELinux blocks `sendevent`
  on the emulator image). Pan feels sensitive at 2400+ px; may need touch sensitivity scaled by density.
- **Crash when zooming (2026-12-02), fixed in `LayerDrawable.cpp` (upstream bug, also on desktop master):**
  REX tiles draw through OSG's shared `VertexArrayState`, which caches the last `osg::Array*` per attribute
  and skips re-specifying it when the pointer and modified count match. After a tile is retired its arrays
  and VBOs are freed; a new tile array at the same address was treated as already set up while its attribute
  binding pointed at a deleted buffer, so `glDrawElements` read a buffer offset as client memory.
  `LayerDrawableGL3::drawImplementation` now clears the cached arrays once per draw. Reproduced with a
  close-range fly-to stress test (crash within 9-56 s on master); 5 runs / ~1000 s clean with the fix.
- **Android-only crashes in tile creation workers (2026-12-03), fixed in the osg overlay portfile:** OpenThreads
  detects its atomics backend with `try_run`, which cannot run when cross-compiling, so the Android osg had none:
  `OpenThreads::Atomic` (and with it `osg::Referenced` ref counting) fell back to plain non-atomic `++/--`.
  osgEarth's worker threads then corrupted reference counts (heap errors, null derefs in
  `TileDrawable::setElevationRaster` / `TerrainTileModelFactory`). The portfile now passes
  `_OPENTHREADS_ATOMIC_USE_GCC_BUILTINS=1` for Android (port-version 34).
  - Every Android build step, including Ninja re-running CMake, needs `ANDROID_NDK_HOME` in the environment
    (vcpkg's compiler detection); otherwise it fails with "unable to detect the active compiler's information".
- **Online map (2026-12-03):** the app loads `maps/readymap.earth` (ReadyMap imagery + elevation over HTTPS, egm96
  vdatum) and caches tiles; `maps/simple.earth` stays bundled as an offline map. Verified on the emulator: globe
  loads with TLS verification on; a relaunch with the network off renders from the cache.
  Also verified on the Galaxy Tab S10 (2026-12-03): online imagery and elevation, zoom and relief look good.
- **Layout and touch sensitivity (2026-12-03):** the globe renders between the system bars (insets via JNI:
  `getRootWindowInsets().getSystemWindowInset*()`; tablet: status bar 64 px, taskbar 102 px), which stay visible
  on black. Touch sensitivity = 2 / viewport size, so a swipe across the screen moves the map like a mouse drag
  across the window (EarthManipulator's default 0.005 per raw pixel was ~6x too fast at 2560 px).
- **Touch tuning (2026-12-03, tested on the tablet):** sensitivity normalized by the shorter viewport side; per-gesture
  factors `TOUCH_PAN_SCALE` / `TOUCH_PINCH_SCALE` / `TOUCH_TILT_SCALE` (1.0 / 1.0 / 2.5). Two-finger gestures are
  locked by the app (`TwoFingerGesture`): EarthManipulator re-classifies drag vs pinch/twist per event pair with a
  1-pixel threshold and maps two-finger drag to heading and tilt, so tilting was shaky (also zoomed/rotated).
  Now the gesture is decided once after `TOUCH_GESTURE_SLOP` (2% of the viewport): DRAG tilts only, PINCH zooms
  and rotates only after a deliberate `TOUCH_TWIST_UNLOCK_DEGREES` (10 deg) twist, continuing without a jump.
  - osg port: `OSG_CPP_EXCEPTIONS_AVAILABLE=ON` for GLES3. OSG defaults it OFF for GLES, which silently dropped
    the png/tiff/exr plugins: readymap elevation tiles (TIFF) were never decoded, so terrain was flat on GLES.
  - TLS: osgEarth's HTTPClient disables peer verification; the app re-enables it through a
    `HTTPClient::ConfigHandler`. Android names `cacerts` files with OpenSSL's *old* subject hash, so OpenSSL 3
    cannot use the directory as CApath; the app concatenates them into `files/cacerts.pem` (CAINFO) at startup.
  - Cache: `filesystem` driver installed with `Registry::setDefaultCache` in `cache/osgearth`. Environment
    variables do not work for this on Android: osgEarth reads some (e.g. `OSGEARTH_NOTIFY_LEVEL`) during static
    initialization, which runs at library load before `android_main`.
  - Static plugins the app now links: tiff, png, jpeg, osg2 + osg serializers (cache `.osgb`), ZLib compressor
    (`USE_COMPRESSOR_WRAPPER`), stbdxt, vdatum_egm96.
  - `TextureBuffer.cpp`: osgEarth's wrapper reused OSG's wrapper symbol name (`wrapper_serializer_TextureBuffer`),
    a duplicate-symbol link error in any static build that links OSG's serializers.
- **More osgEarth features on GLES (2026-12-03), verified on the desktop GLES test bed against desktop GL:**
  features (lines, polygons, extrusion, draping, rasterized), labels/text, annotations, feature models and the
  `sky_simple` sky render without GL or shader errors; feature frames are pixel-identical to desktop.
  - `ShaderUtils.cpp`: under GLES the shader preprocessor strips uniform initializers (`uniform T x = v;`), which
    GLSL ES forbids (LineDrawable, PointDrawable, ...). Values come from the state; `GLUtils::setGlobalDefaults`
    now also sets `oe_dpr = 1` for nodes outside the MapNode (sky stars had point size 0 without it).
  - `HorizonClipPlane`: GLSL ES has `gl_ClipDistance` only via an optional extension; on GLES the vertex stage
    passes the plane distance and a fragment function discards below it where `OE_CLIPPLANE_ENABLED_DEFINE` is
    set (RenderSymbol, FeatureModelSource and UTMGraticule set it instead of `GL_CLIP_DISTANCE0`).
  - `ClampingTechnique`: GLES depth RTT texture `GL_DEPTH_COMPONENT24` / `GL_UNSIGNED_INT` (an unsized
    `GL_DEPTH_COMPONENT` left the FBO incomplete; OSG fell back to framebuffer copies with GL errors).
  - `PointDrawable`: no `GL_PROGRAM_POINT_SIZE` enable on GLES.
  - `sky_simple` builds on GLES again: the Bruneton precompute code reuses its WebGL2 code paths (`EB_GLES`) and
    is never run there (needs GLSL 4.3, SimpleSkyNode falls back to O'Neil); O'Neil shaders made strictly typed.
  - osg overlay patch: `osg::PolygonOffset` and point-sprite mode support also exclude GLES3 (invalid enums).
  - Fixed upstream OSG bug (not GLES-specific): `annotation.earth` crashed on *desktop* GL (also untouched master,
    unpatched OSG) in `VertexArrayState::setArray(nullptr)`. `getOrCreateVertexAttributeDispatch` did
    `list.resize(slot + 1)`, which *shrank* the generic attribute dispatcher list while the alias dispatchers were
    assigned; with NVIDIA-style aliasing (`resetVertexAttributeAlias(false)`) slots 1, 6 and 7 stayed null, and
    clamped annotations use slot 6 (`Clamping::AnchorAttrLocation`). The osg overlay patch now only grows the
    list (port version 38). Compact aliasing (core profile, GLES) fills slots 0-12, which hid the bug there.
    Rebuilt arm64 app with port 38 confirmed on the Galaxy Tab S10 (2026-12-04): renders as before, no crashes.
  - Missing sample data (not GLES): `cow.osg`, `red_flag.osg`, `moon_1024x512.jpg`.
- **Features and labels in the Android app (2026-12-03, Galaxy Tab S10):** default map
  `src/applications/osgearth_android/maps/features.earth` = ReadyMap imagery/elevation + country boundaries
  (`world.shp`, horizon-clipped) + rank/zoom-dependent city labels (`cities.gpkg`). The app links the QuickJS
  script engine (style expressions such as `feature.properties.name` and `select:` need it) and OSG's freetype
  plugin, and sets a system font (`/system/fonts/RobotoStatic-Regular.ttf`, fallbacks) with
  `Registry::setDefaultFont`.
  Confirmed on the tablet: smaller city labels appear when zooming in; navigation stays smooth.
- **Sky in the app (2026-12-03, tablet):** `features.earth` has `<sky_simple>` (O'Neil atmosphere, sun, moon,
  stars) with the bundled `moon_1024x512.jpg`; the app links `osgdb_osgearth_sky_simple`. `Texture::bind_image`
  in the Bruneton code is now excluded only for WebGL (GLES 3.1+ has `glBindImageTexture`), which the static
  Android link needs.
  - Open: one GL `invalid operation` after the first `compileGLObjects` on the emulator; `javascript_qjs`
    script engine not linked.
- **ImGui GUI and map picker (2026-12-04, tablet):** the app adds osgEarth's ImGui app engine (as osgearth_imgui):
  File > Maps lists the bundled `*.earth` files and switches maps between frames (root group before
  `MapNode::open()`, so the sky can insert itself as a parent; view extensions reconnected, viewpoint kept); Tools
  has Map, Viewpoints, Sky, Camera, Terrain, Rendering, Annotations, Network Monitor and System. Font rasterized at
  14 px x density (Roboto), style scaled; the GUI work area is inset by the system bars, so the dock space's central
  node (the camera viewport) stays between them. Settings in `<files>/imgui.ini`.
  - Nodekit: ImGui's OpenGL3 backend built with `IMGUI_IMPL_OPENGL_ES3` on GLES; no `GL_MULTISAMPLE` toggle on GLES;
    touch events are hit-tested against the last frame's windows and routed as a whole sequence to ImGui or the
    scene (`_touchCaptured` replaces the unused `_dragging`, no ABI change); `ImGuiLTable::Text` without
    arguments uses `TextUnformatted` (NDK `-Werror=format-security`). Android build needs
    `-DOSGEARTH_BUILD_IMGUI_NODEKIT=ON`.
  - Open: no soft keyboard (text fields); osgearth_imgui's desktop reload probably opens the MapNode without a
    parent too (unverified).
  - Fixed (2026-12-13): sky_simple no longer logs PolygonMode/PointSprite "not supported" every frame on GLES (the
    attributes are only set on non-GLES builds; on GLES they were no-ops). Confirmed on the tablet.
- **Open: one unnamed shader program with `#version 330` (2026-12-13, tablet).** Seen once, ~5 s after the first
  start following an APK install: vertex and fragment shader (both unnamed, program unnamed) failed with "Language
  version '330' unknown". Not reproduced on restart, while zooming, or on the desktop GLES build (osgearth_imgui
  with the same map, data and imgui.ini). Not from the master merge (no new `#version` lines) and not OSG's text
  shaders (`$OSG_GLSL_VERSION` is `#version 300 es` in GLES3 builds). Hardcoded `#version 330` raw programs in
  the app's libraries: `OverdrawOverlay` (named "Overdraw composite", so unlikely). Next: a debug build that logs
  the source of failed shaders.
- **Models (2026-12-13, desktop GLES test bed and tablet):** model layer (`<Model>` at a location), point-model
  substitution (`model:` per feature) and instanced, alpha-tested trees (`model-placement: random`) render as on
  desktop GL; so do textured building extrusions and draped streets (`boston.earth`, desktop GLES). The app has
  `maps/models.earth` (Cessna over Boston Common, Cessnas on the Florida sample points, Boston park trees) and
  links `osgdb_osgearth_viewpoints`: `<viewpoints>` is an extension, silently dropped without the plugin.
  `ViewpointsGUI` re-reads the viewpoints when the map changes (it read them once, from the first map).
  - Fixed: desktop GL2 drew the trees solid black (upstream bug, also on plain master). osgEarth forces vertex
    attribute aliasing and OSG's alias dispatchers only send float overall arrays, so the tree's overall `Vec4ub`
    color was dropped. `ShaderGenerator` now converts overall non-float colors to `Vec4Array`
    (branch `gl2-overall-color`, PR upstream).
  - Fixed: GL `invalid enumerant` "Before Renderer::compile" after every map switch on the tablet. Not the
    switch: every REX normal map was CPU-compressed to RGTC2 (BC5), which Mali cannot decode, so each upload
    failed (found with a `KHR_debug` callback). The errors came after OSG's per-frame check, so only the compile
    after `setSceneData` reported them. Normal maps are now compressed only when `Capabilities` reports RGTC
    (also detected as core on desktop GL >= 3.0); on Mali they stay RG8, so terrain normal maps work there for
    the first time. Possible later: `GL_COMPRESSED_RG11_EAC` (needs an encoder) to halve their memory.

## Risks
- Phase 1 size is unknown until a first compile against the GLES headers.
- Precision: GLES has no doubles; geocentric coordinates must stay relative-to-eye / tile-local.

## Baseline: vanilla master on Linux (2026-12-01)

- The vcpkg `x64-linux` triplet builds OSG **static**: plugins are `.a` and the X11 windowing system is never
  registered, so `osgearth_viewer` cannot open a window. The desktop GL reference build is
  `build/linux-dynamic/` with vcpkg's stock `x64-linux-dynamic` triplet (all dependencies shared, still using the
  osg overlay port), installed to `build/install/`. Android (static OSG) needs
  `USE_GRAPHICSWINDOW`/`USE_OSGPLUGIN` in the app shell.
- Not on this branch: building `osgearth_tests` with GCC needs the fixes on the `linux-gcc-fixes` branch
  (two-phase lookup of `evaluateExpression`, null `VirtualProgram` in `PBRMaterialTests.cpp`); apply them
  temporarily (`git cherry-pick -n linux-gcc-fixes`, build, restore). The earlier `x64-linux-osg-dynamic`
  triplet (OSG shared, other deps static) and its fontconfig link fix are on `linux-static-deps`.
- Runtime environment: `LD_LIBRARY_PATH=<install>/lib:<vcpkg_installed>/lib`,
  `OSG_LIBRARY_PATH=<install>/lib:<vcpkg_installed>/plugins`, `GDAL_DATA=<vcpkg_installed>/share/gdal`.
- `osgearth_tests`: 181/187 pass. Remaining: PathTests (Windows drive paths on Linux), FeatureTests:300
  (polygon crop vertex order), PBRMaterialTests (DRAM channel / render comparison mismatches), and a segfault
  in `osgDB::Registry` static destructor at process exit.
- GPU here: Mesa Intel UHD (TGL), GL 4.6 compatibility; Mesa also provides GLES 3.2 via EGL.
