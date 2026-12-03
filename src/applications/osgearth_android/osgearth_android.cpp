/* osgEarth
 * Copyright 2026 Pelican Mapping
 * MIT License
 */

// osgEarth Android viewer: a NativeActivity (no Java) that renders an earth file with OpenGL ES 3.
//
// Startup: extract the bundled assets (maps, data, PROJ and GDAL data) to internal storage, create an
// EGL ES 3 context, then run a single-threaded osgViewer embedded in that context. The EGL context must be
// current before osgEarth initializes, because osgEarth::Capabilities queries the current context on
// Android (there is no OSG windowing system to create a probe context).
//
// Lifecycle: the EGL context and the viewer live for the whole activity. Losing the window (home, app
// switch, screen off) only destroys the window surface and pauses rendering; a new window gets a new
// surface on the same context, so GL objects and the loaded map survive. Size changes are picked up every
// frame. Destroying the activity ends the process (see android_main).
//
// Layout: the globe is rendered between the system bars (status bar, navigation bar / taskbar), whose insets
// are read through JNI; the bars stay visible on black.
//
// Input: Android motion events become OSG multi-touch events, which EarthManipulator maps to pan (one
// finger), zoom (pinch), rotate (twist / two-finger drag) and zoom-in (double tap).
// Touch sensitivity is normalized to the viewport size, so a swipe moves the map like a mouse drag;
// per-gesture factors are the TOUCH_*_SCALE constants.
//
// GUI: osgEarth's ImGui app engine (as in osgearth_imgui) draws a menu bar with a map picker (File > Maps)
// and a selection of tool panels. Touches that land on the GUI go to ImGui (ImGuiEventHandler hit-tests
// them), all others to the globe. The GUI is sized for the screen density and stays between the system bars.

#include <android_native_app_glue.h>
#include <android/asset_manager.h>
#include <android/configuration.h>
#include <android/log.h>
#include <jni.h>
#include <EGL/egl.h>
#include <GLES3/gl32.h>

#include <osgViewer/Viewer>
#include <osg/Math>
#include <osg/Vec2f>
#include <osgDB/Registry>
#include <osgEarth/MapNode>
#include <osgEarth/ExampleResources>
#include <osgEarth/EarthManipulator>
#include <osgEarth/HTTPClient>
#include <osgEarth/Cache>
#include <osgEarth/Registry>
#include <osgEarth/Extension>
#include <osgText/Font>
#include <osgDB/ReadFile>
#include <osgEarthImGui/ImGuiApp>
#include <osgEarthImGui/LayersGUI>
#include <osgEarthImGui/ViewpointsGUI>
#include <osgEarthImGui/EnvironmentGUI>
#include <osgEarthImGui/CameraGUI>
#include <osgEarthImGui/TerrainGUI>
#include <osgEarthImGui/RenderingGUI>
#include <osgEarthImGui/AnnotationsGUI>
#include <osgEarthImGui/NetworkMonitorGUI>
#include <osgEarthImGui/SystemGUI>
#include <osgEarthImGui/imgui_internal.h>
#include <curl/curl.h>

#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <string>
#include <vector>

// Static OSG plugins: tiff decodes elevation tiles, jpeg/png imagery; osg2 (.osgb) plus the osg serializer
// wrappers are what osgEarth's filesystem tile cache writes and reads.
USE_OSGPLUGIN(tiff)
USE_OSGPLUGIN(png)
USE_OSGPLUGIN(jpeg)
USE_OSGPLUGIN(freetype) // label fonts
USE_OSGPLUGIN(osg2)
USE_SERIALIZER_WRAPPER_LIBRARY(osg)
USE_COMPRESSOR_WRAPPER(ZLibCompressor) // osgb compression used by the tile cache (lives in libosgDB)

#define LOG_TAG "osgEarthAndroid"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

// The bundled earth files (File > Maps lists all of them) live in this directory under the extracted asset
// root; DEFAULT_MAP loads at startup. features.earth adds country boundaries and city labels to the online
// ReadyMap imagery and elevation; readymap.earth (online, terrain only) and simple.earth (bundled, offline)
// are alternatives.
#define MAPS_DIR "maps"
#define DEFAULT_MAP "features.earth"

// GUI size at 160 dpi (Android's baseline density); scaled by the screen density.
const float GUI_FONT_SIZE = 14.0f;  // pixels

// Touch gesture speeds, relative to a mouse drag of the same fraction of the viewport (see applyLayout).
// Twist (two-finger rotate) works on the finger angle and is not scaled.
const double TOUCH_PAN_SCALE = 1.0;    // one-finger pan
const double TOUCH_PINCH_SCALE = 1.0;  // pinch zoom
const double TOUCH_TILT_SCALE = 2.5;   // two-finger vertical drag (tilt); averages both fingers, needs more

// Two-finger gesture locking (see TwoFingerGesture): movement before the gesture is decided, as a fraction of
// the shorter viewport side, and the twist angle needed before a pinch also rotates the view.
const float TOUCH_GESTURE_SLOP = 0.02f;
const float TOUCH_TWIST_UNLOCK_DEGREES = 10.0f;

namespace
{
    //! Turns TLS certificate verification back on for osgEarth's HTTP requests, using a PEM bundle built from
    //! the Android system CA store (see buildCertificateBundle). osgEarth's HTTPClient disables peer
    //! verification by default. Applied to every curl handle before each request (onGet runs after osgEarth's
    //! own options).
    struct AndroidTlsConfigHandler : public osgEarth::ConfigHandler
    {
        std::string bundle;

        explicit AndroidTlsConfigHandler(const std::string& bundleFile) : bundle(bundleFile) { }

        void onInitialize(void* handle) override { apply(handle); }
        void onGet(void* handle) override { apply(handle); }

        void apply(void* handle)
        {
            CURL* curl = static_cast<CURL*>(handle);
            curl_easy_setopt(curl, CURLOPT_CAINFO, bundle.c_str());
            curl_easy_setopt(curl, CURLOPT_CAPATH, nullptr);
            curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
            curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
        }
    };

    //! Concatenates the CA certificates in `certDir` into the PEM bundle `outFile`. Android names its cacerts
    //! files with OpenSSL's *old* subject hash, so OpenSSL 3 cannot use the directory as a CApath; a bundle
    //! works, and the PEM reader skips the descriptive text Android appends after each certificate.
    //! Returns the number of certificate files copied (0 on failure).
    int buildCertificateBundle(const std::string& certDir, const std::string& outFile)
    {
        DIR* dir = ::opendir(certDir.c_str());
        if (!dir)
            return 0;
        std::ofstream out(outFile, std::ios::binary | std::ios::trunc);
        int count = 0;
        while (dirent* entry = ::readdir(dir))
        {
            if (entry->d_name[0] == '.')
                continue;
            std::ifstream in(certDir + "/" + entry->d_name, std::ios::binary);
            if (!in)
                continue;
            out << in.rdbuf() << "\n";
            ++count;
        }
        ::closedir(dir);
        return out.good() ? count : 0;
    }

    //! Returns the system CA certificate directory: the updatable Conscrypt APEX copy (Android 14+) if present,
    //! otherwise the classic system location.
    std::string systemCertificateDirectory()
    {
        struct stat st;
        if (::stat("/apex/com.android.conscrypt/cacerts", &st) == 0 && S_ISDIR(st.st_mode))
            return "/apex/com.android.conscrypt/cacerts";
        return "/system/etc/security/cacerts";
    }

    //! Forwards OSG notifications to logcat (osgEarth's own messages go through its spdlog logcat sink).
    struct LogcatNotifyHandler : public osg::NotifyHandler
    {
        void notify(osg::NotifySeverity severity, const char* message) override
        {
            int prio = severity <= osg::WARN ? ANDROID_LOG_WARN : ANDROID_LOG_INFO;
            __android_log_write(prio, "OSG", message);
        }
    };

    //! Copies every file in the APK asset directory `dir` (flat; AAssetDir does not list subdirectories)
    //! to `<root>/<dir>/`. Returns false if a file cannot be written.
    bool extractAssetDir(AAssetManager* mgr, const std::string& dir, const std::string& root)
    {
        const std::string outDir = root + "/" + dir;
        ::mkdir(outDir.c_str(), 0755);

        AAssetDir* assetDir = AAssetManager_openDir(mgr, dir.c_str());
        if (!assetDir)
            return false;

        bool ok = true;
        while (const char* name = AAssetDir_getNextFileName(assetDir))
        {
            const std::string assetPath = dir + "/" + name;
            AAsset* asset = AAssetManager_open(mgr, assetPath.c_str(), AASSET_MODE_STREAMING);
            if (!asset)
            {
                ok = false;
                continue;
            }
            std::ofstream out(outDir + "/" + name, std::ios::binary | std::ios::trunc);
            char buf[64 * 1024];
            int n;
            while ((n = AAsset_read(asset, buf, sizeof(buf))) > 0)
                out.write(buf, n);
            AAsset_close(asset);
            ok = ok && out.good();
        }
        AAssetDir_close(assetDir);
        return ok;
    }

    //! Locks a two-finger touch sequence to one gesture. EarthManipulator re-classifies every event pair with
    //! a 1-pixel threshold (drag vs pinch/twist) and maps two-finger drags to heading *and* tilt, so finger
    //! jitter on high-resolution screens makes a tilt also zoom and rotate. Here the gesture is decided once,
    //! after the fingers moved TOUCH_GESTURE_SLOP, and the reported points are conditioned for that mode:
    //! DRAG keeps the second finger at a fixed offset (a clean two-finger drag, used for tilt), PINCH keeps the
    //! finger angle fixed until a deliberate twist of TOUCH_TWIST_UNLOCK_DEGREES, then rotates continuously.
    struct TwoFingerGesture
    {
        enum Mode { NONE, UNDECIDED, DRAG, PINCH } mode = NONE;
        unsigned idA = 0, idB = 0;   // pointer ids, in the order first seen
        osg::Vec2f startA, startB;   // positions when the second finger went down (Y-up surface coordinates);
                                     // reported unchanged until the gesture is decided
        osg::Vec2f decA, decB;       // actual positions when the gesture was decided
        bool twistUnlocked = false;
        float twistOffset = 0.0f;    // radians of twist consumed by the unlock threshold

        //! Adjusts the reported positions `a`, `b` of pointers idA, idB for the locked mode; `slop` is in pixels.
        //! Reported positions continue smoothly from the start positions, so deciding causes no jump.
        void condition(osg::Vec2f& a, osg::Vec2f& b, float slop)
        {
            if (mode == UNDECIDED)
            {
                const osg::Vec2f translation = ((a - startA) + (b - startB)) * 0.5f;
                const osg::Vec2f separationChange = (b - a) - (startB - startA);
                if (translation.length() < slop && separationChange.length() < slop)
                {
                    a = startA; // not decided yet: report no movement
                    b = startB;
                    return;
                }
                mode = translation.length() >= separationChange.length() ? DRAG : PINCH;
                decA = a;
                decB = b;
            }

            const osg::Vec2f reportedA = startA + (a - decA);
            if (mode == DRAG)
            {
                b = reportedA + (startB - startA);
            }
            else // PINCH
            {
                const osg::Vec2f startSep = startB - startA, decSep = decB - decA, sep = b - a;
                // Separation changes by the same pixel amounts as the real fingers (zoom speed unchanged).
                const float length = std::max(1.0f, startSep.length() + (sep.length() - decSep.length()));
                float twist = std::atan2(sep.y(), sep.x()) - std::atan2(decSep.y(), decSep.x());
                twist = std::atan2(std::sin(twist), std::cos(twist)); // wrap to [-pi, pi]
                if (!twistUnlocked && std::fabs(twist) >= osg::DegreesToRadians(TOUCH_TWIST_UNLOCK_DEGREES))
                {
                    twistUnlocked = true;
                    twistOffset = twist; // rotation starts from here, without a jump
                }
                const float direction = std::atan2(startSep.y(), startSep.x()) +
                    (twistUnlocked ? twist - twistOffset : 0.0f);
                b = reportedA + osg::Vec2f(std::cos(direction), std::sin(direction)) * length;
            }
            a = reportedA;
        }
    };

    //! Lists the *.earth files in `dir`, sorted by name. Returns an empty list if the directory is unreadable.
    std::vector<std::string> listEarthFiles(const std::string& dir)
    {
        std::vector<std::string> files;
        if (DIR* d = ::opendir(dir.c_str()))
        {
            while (dirent* entry = ::readdir(d))
            {
                const std::string name = entry->d_name;
                if (name.size() > 6 && name.compare(name.size() - 6, 6, ".earth") == 0)
                    files.push_back(name);
            }
            ::closedir(d);
        }
        std::sort(files.begin(), files.end());
        return files;
    }

    //! "Maps" panel: lists the bundled earth files; tapping one requests a switch to it. The switch itself
    //! happens in the main loop between frames (see switchMap), never inside ImGui's draw callback.
    class MapPickerGUI : public osgEarth::ImGuiPanel
    {
    public:
        explicit MapPickerGUI(const std::string& dir) : ImGuiPanel("Maps"), _dir(dir) { }

        std::string current;   // file name of the loaded map
        std::string requested; // file name to switch to; consumed (cleared) by the main loop

        void draw(osg::RenderInfo&) override
        {
            if (!isVisible())
                return;
            if (_files.empty())
                _files = listEarthFiles(_dir);

            ImGui::Begin(name(), visible(), ImGuiWindowFlags_AlwaysAutoResize);
            for (const auto& file : _files)
            {
                if (ImGui::Selectable(file.c_str(), file == current) && file != current)
                    requested = file;
            }
            if (_files.empty())
                ImGui::TextUnformatted("No maps found");
            ImGui::End();
        }

    private:
        std::string _dir;
        std::vector<std::string> _files;
    };

    //! ImGuiAppEngine that keeps the GUI between the system bars. The insets (pixels, set by applyLayout) are
    //! added to the main viewport's work area, where the menu bar and the dock space are placed; the dock
    //! space's central node, which ImGuiEventHandler applies as the camera viewport, then excludes the bars.
    class AndroidGUI : public osgEarth::ImGuiAppEngine
    {
    public:
        int insetLeft = 0, insetTop = 0, insetRight = 0, insetBottom = 0;

        void draw(osg::RenderInfo& ri) override
        {
            // NewFrame() reset the build work offsets; BeginMainMenuBar() (in ImGuiAppEngine::draw) and the
            // next frame's dock space use them.
            auto* viewport = static_cast<ImGuiViewportP*>(ImGui::GetMainViewport());
            viewport->BuildWorkOffsetMin.x += (float)insetLeft;
            viewport->BuildWorkOffsetMin.y += (float)insetTop;
            viewport->BuildWorkOffsetMax.x -= (float)insetRight;
            viewport->BuildWorkOffsetMax.y -= (float)insetBottom;
            ImGuiAppEngine::draw(ri);
        }
    };

    //! EGL objects, the viewer and lifecycle state. Owned by android_main; everything runs on the native
    //! activity's thread. The display, config, context and viewer persist across window loss; the surface
    //! exists only while the activity has a window.
    struct Engine
    {
        android_app* app = nullptr;
        std::string dataRoot;
        std::string cacheDir;      // tile cache directory (filesystem cache driver)

        EGLDisplay display = EGL_NO_DISPLAY;
        EGLConfig config = nullptr;
        EGLContext context = EGL_NO_CONTEXT;
        EGLSurface surface = EGL_NO_SURFACE;
        EGLint width = 0, height = 0;

        osg::ref_ptr<osgViewer::Viewer> viewer;
        osg::observer_ptr<osgViewer::GraphicsWindow> window;

        osg::ref_ptr<AndroidGUI> gui;          // also one of the viewer's event handlers
        MapPickerGUI* mapPicker = nullptr;     // owned by gui
        float density = 1.0f;                  // screen density relative to 160 dpi
        std::string imguiIni;                  // ImGui settings file; ImGui keeps a pointer to the string

        JNIEnv* jni = nullptr;     // android_main's thread, attached to the Java VM

        // System bar insets (status bar, navigation bar / Samsung taskbar) in pixels; the globe is rendered
        // between them and the bars stay visible on a black background.
        int insetLeft = 0, insetTop = 0, insetRight = 0, insetBottom = 0;
        bool insetsDirty = true;   // re-query on the next applyLayout()
        unsigned framesSinceInsets = 0;

        // Content viewport (GL coordinates, origin bottom-left) currently applied to the camera and event queue.
        int vpX = -1, vpY = -1, vpW = -1, vpH = -1;

        bool resumed = false;      // between APP_CMD_RESUME and APP_CMD_PAUSE

        TwoFingerGesture gesture;

        // double-tap detection for touch release events
        std::chrono::steady_clock::time_point lastTapTime;
        float lastTapX = 0.0f, lastTapY = 0.0f;

        //! Rendering needs a surface, a viewer and a resumed activity.
        bool canRender() const { return surface != EGL_NO_SURFACE && viewer.valid() && resumed; }
    };

    //! Initializes the EGL display and creates an ES 3 context (8-bit RGBA, 24-bit depth, 8-bit stencil).
    //! Called once; the context outlives window surfaces.
    bool initEGLContext(Engine& e)
    {
        e.display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
        if (e.display == EGL_NO_DISPLAY || !eglInitialize(e.display, nullptr, nullptr))
        {
            LOGE("eglInitialize failed");
            return false;
        }

        const EGLint configAttribs[] = {
            EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
            EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
            EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
            EGL_DEPTH_SIZE, 24,
            EGL_STENCIL_SIZE, 8,
            EGL_NONE
        };
        EGLint numConfigs = 0;
        if (!eglChooseConfig(e.display, configAttribs, &e.config, 1, &numConfigs) || numConfigs < 1)
        {
            LOGE("eglChooseConfig found no ES3 config with depth 24");
            return false;
        }

        const EGLint contextAttribs[] = { EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE };
        e.context = eglCreateContext(e.display, e.config, EGL_NO_CONTEXT, contextAttribs);
        if (e.context == EGL_NO_CONTEXT)
        {
            LOGE("eglCreateContext failed: 0x%x", eglGetError());
            return false;
        }
        return true;
    }

    //! Creates a window surface for the current activity window and makes the context current on it.
    bool createSurface(Engine& e)
    {
        e.surface = eglCreateWindowSurface(e.display, e.config, e.app->window, nullptr);
        if (e.surface == EGL_NO_SURFACE)
        {
            LOGE("eglCreateWindowSurface failed: 0x%x", eglGetError());
            return false;
        }
        if (!eglMakeCurrent(e.display, e.surface, e.surface, e.context))
        {
            LOGE("eglMakeCurrent failed: 0x%x", eglGetError());
            return false;
        }
        eglQuerySurface(e.display, e.surface, EGL_WIDTH, &e.width);
        eglQuerySurface(e.display, e.surface, EGL_HEIGHT, &e.height);
        LOGI("Surface %dx%d: %s / %s / %s", e.width, e.height,
            (const char*)glGetString(GL_VERSION), (const char*)glGetString(GL_RENDERER),
            (const char*)glGetString(GL_SHADING_LANGUAGE_VERSION));
        return true;
    }

    //! Releases the context from the surface and destroys the surface; the context and viewer remain.
    void destroySurface(Engine& e)
    {
        if (e.surface == EGL_NO_SURFACE)
            return;
        eglMakeCurrent(e.display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        eglDestroySurface(e.display, e.surface);
        e.surface = EGL_NO_SURFACE;
    }

    //! Adds the ImGui menu bar and panels to the viewer (in front of the other event handlers, so touches on
    //! the GUI do not reach the manipulator). The font is rasterized at the physical size (GUI_FONT_SIZE
    //! scaled by the screen density) instead of being magnified, so text stays sharp; the device pixel ratio
    //! osgEarth uses for labels stays 1. Settings (open panels) persist in e.imguiIni.
    void installGUI(Engine& e)
    {
        osg::ref_ptr<AndroidGUI> gui = new AndroidGUI();

        auto* picker = new MapPickerGUI(e.dataRoot + "/" MAPS_DIR);
        gui->add("File", picker);
        gui->add("Tools", new osgEarth::LayersGUI());
        gui->add("Tools", new osgEarth::ViewpointsGUI());
        gui->add("Tools", new osgEarth::EnvironmentGUI("Sky", false, true));
        gui->add("Tools", new osgEarth::CameraGUI());
        gui->add("Tools", new osgEarth::TerrainGUI());
        gui->add("Tools", new osgEarth::RenderingGUI());
        gui->add("Tools", new osgEarth::AnnotationsGUI());
        gui->add("Tools", new osgEarth::NetworkMonitorGUI());
        gui->add("Tools", new osgEarth::SystemGUI());

        const float scale = e.density;
        const std::string* iniPath = &e.imguiIni;
        gui->onStartup = [scale, iniPath]()
        {
            ImGuiIO& io = ImGui::GetIO();
            io.IniFilename = iniPath->c_str();
            io.ConfigFlags |= ImGuiConfigFlags_IsTouchScreen;
            // Dragging inside a window scrolls or edits widgets instead of moving the window.
            io.ConfigWindowsMoveFromTitleBarOnly = true;

            bool haveFont = false;
            for (const char* path : { "/system/fonts/RobotoStatic-Regular.ttf", "/system/fonts/Roboto-Regular.ttf",
                                      "/system/fonts/DroidSans.ttf" })
            {
                if (::access(path, R_OK) == 0 && io.Fonts->AddFontFromFileTTF(path, GUI_FONT_SIZE * scale))
                {
                    haveFont = true;
                    break;
                }
            }
            if (!haveFont)
            {
                ImFontConfig config;
                config.SizePixels = 13.0f * scale;
                io.Fonts->AddFontDefault(&config);
            }

            ImGuiStyle& style = ImGui::GetStyle();
            style.TouchExtraPadding = ImVec2(2.0f, 2.0f); // fingers are less precise than a mouse
            style.ScaleAllSizes(scale);
        };

        e.mapPicker = picker;
        e.gui = gui;
        e.viewer->getEventHandlers().push_front(gui.get());
    }

    //! Replaces the current map with the earth file `fileName` (in the maps directory), keeping the camera
    //! viewpoint. Like MapNodeHelper::load, the map gets a root group before it is opened, because extensions
    //! such as the sky insert themselves as the MapNode's parent when it opens; view extensions are then
    //! disconnected from the old map and connected for the new one, and the manipulator is re-attached.
    //! Runs between frames on the render thread. Keeps the current map and returns false if the file does
    //! not load.
    bool switchMap(Engine& e, const std::string& fileName)
    {
        const std::string path = e.dataRoot + "/" MAPS_DIR "/" + fileName;
        osgViewer::View& view = *e.viewer;
        osgEarth::MapNode* previous = osgEarth::MapNode::get(view.getSceneData());

        osg::ref_ptr<osg::Node> node = osgDB::readRefNodeFile(path);
        osgEarth::MapNode* mapNode = osgEarth::MapNode::get(node.get());
        osg::ref_ptr<osg::Group> root = new osg::Group();
        if (node.valid())
            root->addChild(node.get());
        if (!mapNode || !mapNode->open())
        {
            LOGE("Failed to load %s; keeping the current map", path.c_str());
            return false;
        }

        using EM = osgEarth::Util::EarthManipulator;
        auto* manip = dynamic_cast<EM*>(view.getCameraManipulator());
        osgEarth::Viewpoint viewpoint;
        if (manip)
        {
            viewpoint = manip->getViewpoint();
            viewpoint.setNode(nullptr);
        }

        if (previous)
        {
            for (auto& extension : previous->getExtensions())
                if (auto* viewIF = osgEarth::ExtensionInterface<osg::View>::get(extension.get()))
                    viewIF->disconnect(&view);
        }

        if (manip)
            manip->setNode(nullptr);
        view.setSceneData(root.get());
        if (manip)
            manip->setViewpoint(viewpoint, 0.0);

        for (auto& extension : mapNode->getExtensions())
            if (auto* viewIF = osgEarth::ExtensionInterface<osg::View>::get(extension.get()))
                viewIF->connect(&view);

        LOGI("Loaded %s", path.c_str());
        return true;
    }

    //! Builds the viewer embedded in the current EGL context and loads the earth file through
    //! MapNodeHelper, exactly as osgearth_viewer does. Requires the EGL context to be current.
    bool initViewer(Engine& e)
    {
        osgEarth::initialize();

        // Tile cache. Set through the API: osgEarth reads some environment variables (e.g.
        // OSGEARTH_NOTIFY_LEVEL) during static initialization, which on Android runs when the library is
        // loaded, before android_main could set them.
        osgEarth::Config cacheConf("cache");
        cacheConf.set("driver", "filesystem");
        cacheConf.set("path", e.cacheDir);
        osg::ref_ptr<osgEarth::Cache> cache = osgEarth::Util::CacheFactory::create(
            osgEarth::CacheOptions(osgEarth::ConfigOptions(cacheConf)));
        if (cache.valid() && !cache->getStatus().isError())
            osgEarth::Registry::instance()->setDefaultCache(cache.get());
        else
            LOGE("Tile cache unavailable at %s", e.cacheDir.c_str());

        // Label font: osgEarth looks for arial.ttf (or OSGEARTH_DEFAULT_FONT, read too early on Android);
        // use a system font instead.
        for (const char* path : { "/system/fonts/RobotoStatic-Regular.ttf", "/system/fonts/Roboto-Regular.ttf",
                                  "/system/fonts/DroidSans.ttf" })
        {
            osg::ref_ptr<osgText::Font> font = osgText::readRefFontFile(path);
            if (font.valid())
            {
                osgEarth::Registry::instance()->setDefaultFont(font.get());
                LOGI("Label font %s", path);
                break;
            }
        }

        e.viewer = new osgViewer::Viewer();
        e.viewer->setThreadingModel(osgViewer::ViewerBase::SingleThreaded);
        e.window = e.viewer->setUpViewerAsEmbeddedInWindow(0, 0, e.width, e.height);
        // Touch points are passed with Y flipped to grow upwards (see onInputEvent): EarthManipulator's touch
        // gestures use raw point deltas and expect Y up, and picking (double-tap goto) must agree with that.
        e.viewer->getEventQueue()->getCurrentEventState()->setMouseYOrientation(
            osgGA::GUIEventAdapter::Y_INCREASING_UPWARDS);
        {
            // Same touch bindings as EarthManipulator's defaults, with per-gesture speed factors.
            using EM = osgEarth::Util::EarthManipulator;
            osg::ref_ptr<EM> manip = new EM();
            auto scaled = [](double factor) {
                EM::ActionOptions options;
                options.add(EM::OPTION_SCALE_X, factor);
                options.add(EM::OPTION_SCALE_Y, factor);
                return options;
            };
            manip->getSettings()->bindTouchDrag(EM::ACTION_PAN, scaled(TOUCH_PAN_SCALE));
            manip->getSettings()->bindPinch(EM::ACTION_ZOOM, scaled(TOUCH_PINCH_SCALE));
            // Two-finger drag tilts only; heading comes from the twist gesture.
            EM::ActionOptions tilt;
            tilt.add(EM::OPTION_SCALE_X, 0.0);
            tilt.add(EM::OPTION_SCALE_Y, TOUCH_TILT_SCALE);
            manip->getSettings()->bindMultiDrag(EM::ACTION_ROTATE, tilt);
            e.viewer->setCameraManipulator(manip.get());
        }

        std::string earthFile = e.dataRoot + "/" MAPS_DIR "/" DEFAULT_MAP;
        std::vector<std::string> argStrings = { "osgearth_android", earthFile };
        std::vector<char*> argv;
        for (auto& s : argStrings)
            argv.push_back(&s[0]);
        int argc = (int)argv.size();
        osg::ArgumentParser arguments(&argc, argv.data());

        osg::ref_ptr<osg::Node> node = osgEarth::Util::MapNodeHelper().load(arguments, e.viewer.get());
        if (!node.valid() || !osgEarth::MapNode::get(node.get()))
        {
            LOGE("Failed to load %s", earthFile.c_str());
            e.viewer = nullptr;
            return false;
        }
        e.viewer->setSceneData(node.get());
        installGUI(e);
        e.mapPicker->current = DEFAULT_MAP;
        e.viewer->realize();
        LOGI("Loaded %s", earthFile.c_str());
        return true;
    }

    //! Reads the system bar insets (pixels) of the activity window through JNI:
    //! Activity.getWindow().getDecorView().getRootWindowInsets().getSystemWindowInset*(). Must run on the
    //! thread `e.jni` belongs to. Leaves the insets unchanged (and returns false) if anything is unavailable.
    bool querySystemBarInsets(Engine& e)
    {
        JNIEnv* env = e.jni;
        if (!env)
            return false;

        auto failed = [env]() {
            if (env->ExceptionCheck()) { env->ExceptionClear(); return true; }
            return false;
        };

        bool ok = false;
        jobject activity = e.app->activity->clazz;
        jclass activityClass = env->GetObjectClass(activity);
        jmethodID getWindow = env->GetMethodID(activityClass, "getWindow", "()Landroid/view/Window;");
        jobject window = (!failed() && getWindow) ? env->CallObjectMethod(activity, getWindow) : nullptr;
        if (!failed() && window)
        {
            jclass windowClass = env->GetObjectClass(window);
            jmethodID getDecorView = env->GetMethodID(windowClass, "getDecorView", "()Landroid/view/View;");
            jobject decor = (!failed() && getDecorView) ? env->CallObjectMethod(window, getDecorView) : nullptr;
            if (!failed() && decor)
            {
                jclass viewClass = env->FindClass("android/view/View");
                jmethodID getInsets = viewClass ?
                    env->GetMethodID(viewClass, "getRootWindowInsets", "()Landroid/view/WindowInsets;") : nullptr;
                jobject insets = (!failed() && getInsets) ? env->CallObjectMethod(decor, getInsets) : nullptr;
                if (!failed() && insets)
                {
                    jclass insetsClass = env->FindClass("android/view/WindowInsets");
                    jmethodID l = env->GetMethodID(insetsClass, "getSystemWindowInsetLeft", "()I");
                    jmethodID t = env->GetMethodID(insetsClass, "getSystemWindowInsetTop", "()I");
                    jmethodID r = env->GetMethodID(insetsClass, "getSystemWindowInsetRight", "()I");
                    jmethodID b = env->GetMethodID(insetsClass, "getSystemWindowInsetBottom", "()I");
                    if (!failed() && l && t && r && b)
                    {
                        int il = env->CallIntMethod(insets, l), it = env->CallIntMethod(insets, t);
                        int ir = env->CallIntMethod(insets, r), ib = env->CallIntMethod(insets, b);
                        if (!failed())
                        {
                            e.insetLeft = il; e.insetTop = it; e.insetRight = ir; e.insetBottom = ib;
                            ok = true;
                        }
                    }
                    env->DeleteLocalRef(insetsClass);
                    env->DeleteLocalRef(insets);
                }
                if (viewClass) env->DeleteLocalRef(viewClass);
                env->DeleteLocalRef(decor);
            }
            env->DeleteLocalRef(windowClass);
            env->DeleteLocalRef(window);
        }
        env->DeleteLocalRef(activityClass);
        return ok;
    }

    //! Keeps the viewer's layout in sync with the surface size and the system bar insets: the camera viewport
    //! and projection aspect cover only the area between the bars, the event queue's window rectangle matches
    //! it (touch points are in Y-up surface coordinates, see onInputEvent), and the touch sensitivity is set
    //! so a swipe across the viewport moves the map like a mouse drag across the window, whatever the screen
    //! size or density. Cheap when nothing changed; call before every frame.
    void applyLayout(Engine& e)
    {
        EGLint w = 0, h = 0;
        eglQuerySurface(e.display, e.surface, EGL_WIDTH, &w);
        eglQuerySurface(e.display, e.surface, EGL_HEIGHT, &h);
        if (w <= 0 || h <= 0 || !e.window.valid())
            return;
        if (w != e.width || h != e.height)
        {
            e.width = w;
            e.height = h;
            e.window->resized(0, 0, w, h);
            e.insetsDirty = true;
            LOGI("Surface resized to %dx%d", w, h);
        }

        // Insets change with rotation and when the taskbar is shown or stashed; re-query on lifecycle
        // signals and about once a second as a fallback.
        if (e.insetsDirty || ++e.framesSinceInsets >= 60)
        {
            querySystemBarInsets(e);
            e.insetsDirty = false;
            e.framesSinceInsets = 0;
        }

        if (e.gui.valid())
        {
            e.gui->insetLeft = e.insetLeft;
            e.gui->insetTop = e.insetTop;
            e.gui->insetRight = e.insetRight;
            e.gui->insetBottom = e.insetBottom;
        }

        const int x = e.insetLeft;
        const int y = e.insetBottom;
        const int vw = std::max(1, w - e.insetLeft - e.insetRight);
        const int vh = std::max(1, h - e.insetTop - e.insetBottom);
        if (x == e.vpX && y == e.vpY && vw == e.vpW && vh == e.vpH)
            return;
        e.vpX = x; e.vpY = y; e.vpW = vw; e.vpH = vh;

        osg::Camera* camera = e.viewer->getCamera();
        camera->setViewport(x, y, vw, vh);
        double fovy = 30.0, aspect = 1.0, zNear = 1.0, zFar = 1e7;
        if (camera->getProjectionMatrixAsPerspective(fovy, aspect, zNear, zFar))
            camera->setProjectionMatrixAsPerspective(fovy, (double)vw / (double)vh, zNear, zFar);
        e.viewer->getEventQueue()->windowResize(x, y, vw, vh);

        // Raw touch deltas are pixels; normalize them by the shorter viewport side, as a mouse's vertical
        // movement is, so the same fraction of the screen moves the map the same amount on any device.
        if (auto* manip = dynamic_cast<osgEarth::Util::EarthManipulator*>(e.viewer->getCameraManipulator()))
            manip->getSettings()->setTouchSensitivity(2.0 / (double)std::min(vw, vh));

        LOGI("Viewport %d,%d %dx%d (insets l=%d t=%d r=%d b=%d)", x, y, vw, vh,
            e.insetLeft, e.insetTop, e.insetRight, e.insetBottom);
    }

    //! Clears the whole surface (system bar areas included) to black, then restores the camera viewport;
    //! OSG only clears inside the camera viewport and skips re-issuing a viewport it believes is applied.
    //! The camera viewport is the GUI's central area when the GUI is shown, otherwise the content viewport.
    void clearOutsideViewport(const Engine& e)
    {
        const osg::Viewport* vp = e.viewer->getCamera()->getViewport();
        if (!vp || ((int)vp->width() == e.width && (int)vp->height() == e.height))
            return;
        glDisable(GL_SCISSOR_TEST);
        glViewport(0, 0, e.width, e.height);
        glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        glViewport((GLint)vp->x(), (GLint)vp->y(), (GLsizei)vp->width(), (GLsizei)vp->height());
    }

    //! Releases the viewer's GL objects (with the context current) and destroys all EGL objects.
    void shutdown(Engine& e)
    {
        if (e.display != EGL_NO_DISPLAY && e.context != EGL_NO_CONTEXT && e.surface == EGL_NO_SURFACE)
        {
            // GL objects can only be released with the context current; it has no surface right now.
            eglMakeCurrent(e.display, EGL_NO_SURFACE, EGL_NO_SURFACE, e.context);
        }
        e.viewer = nullptr;
        destroySurface(e);
        if (e.display != EGL_NO_DISPLAY)
        {
            eglMakeCurrent(e.display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
            if (e.context != EGL_NO_CONTEXT) eglDestroyContext(e.display, e.context);
            eglTerminate(e.display);
        }
        e.display = EGL_NO_DISPLAY;
        e.context = EGL_NO_CONTEXT;
    }

    //! Handles activity lifecycle commands from native_app_glue.
    void onAppCmd(android_app* app, int32_t cmd)
    {
        Engine& e = *static_cast<Engine*>(app->userData);
        switch (cmd)
        {
        case APP_CMD_INIT_WINDOW:
            if (!app->window)
                break;
            if (e.context == EGL_NO_CONTEXT && !initEGLContext(e))
            {
                ANativeActivity_finish(app->activity);
                break;
            }
            if (!createSurface(e))
            {
                ANativeActivity_finish(app->activity);
                break;
            }
            if (!e.viewer.valid())
            {
                if (!initViewer(e))
                    ANativeActivity_finish(app->activity);
            }
            else
            {
                // Same context, new window: keep everything, just adopt the (possibly new) layout.
                e.window->resized(0, 0, e.width, e.height);
                e.vpW = -1;
                e.insetsDirty = true;
                LOGI("Resumed rendering on a new surface");
            }
            break;

        case APP_CMD_TERM_WINDOW:
            destroySurface(e);
            LOGI("Window lost; rendering paused");
            break;

        case APP_CMD_RESUME:
            e.resumed = true;
            e.insetsDirty = true;
            break;

        case APP_CMD_CONFIG_CHANGED:
        case APP_CMD_CONTENT_RECT_CHANGED:
        case APP_CMD_WINDOW_RESIZED:
            e.insetsDirty = true;
            break;

        case APP_CMD_PAUSE:
            e.resumed = false;
            break;

        default:
            break;
        }
    }

    //! Converts an Android motion event (all active pointers) into one OSG multi-touch event.
    //! The pointer that triggered the action gets BEGAN/ENDED; the others MOVED or STATIONARY.
    int32_t onInputEvent(android_app* app, AInputEvent* event)
    {
        Engine& e = *static_cast<Engine*>(app->userData);
        if (!e.viewer.valid() || AInputEvent_getType(event) != AINPUT_EVENT_TYPE_MOTION)
            return 0;

        const int32_t action = AMotionEvent_getAction(event);
        const int32_t actionMasked = action & AMOTION_EVENT_ACTION_MASK;
        const size_t actionIndex =
            (action & AMOTION_EVENT_ACTION_POINTER_INDEX_MASK) >> AMOTION_EVENT_ACTION_POINTER_INDEX_SHIFT;

        using GEA = osgGA::GUIEventAdapter;
        GEA::TouchPhase actionPhase, otherPhase;
        switch (actionMasked)
        {
        case AMOTION_EVENT_ACTION_DOWN:
        case AMOTION_EVENT_ACTION_POINTER_DOWN:
            actionPhase = GEA::TOUCH_BEGAN; otherPhase = GEA::TOUCH_STATIONERY; break;
        case AMOTION_EVENT_ACTION_MOVE:
            actionPhase = GEA::TOUCH_MOVED; otherPhase = GEA::TOUCH_MOVED; break;
        case AMOTION_EVENT_ACTION_POINTER_UP:
        case AMOTION_EVENT_ACTION_UP:
        case AMOTION_EVENT_ACTION_CANCEL:
            actionPhase = GEA::TOUCH_ENDED; otherPhase = GEA::TOUCH_STATIONERY; break;
        default:
            return 0;
        }

        // Double tap: a final release close in time and space to the previous one.
        unsigned tapCount = 1;
        const bool lastUp = actionMasked == AMOTION_EVENT_ACTION_UP;
        if (lastUp)
        {
            auto now = std::chrono::steady_clock::now();
            const float x = AMotionEvent_getX(event, 0), y = AMotionEvent_getY(event, 0);
            const float slop = 0.05f * (float)std::max(e.width, e.height);
            if (now - e.lastTapTime < std::chrono::milliseconds(300) &&
                std::hypot(x - e.lastTapX, y - e.lastTapY) < slop)
            {
                tapCount = 2;
            }
            e.lastTapTime = now;
            e.lastTapX = x;
            e.lastTapY = y;
        }

        // Collect the pointers; Android Y grows downwards, flip to the Y-up convention set up in initViewer.
        const size_t count = AMotionEvent_getPointerCount(event);
        std::vector<unsigned> ids(count);
        std::vector<osg::Vec2f> points(count);
        for (size_t i = 0; i < count; ++i)
        {
            ids[i] = (unsigned)AMotionEvent_getPointerId(event, i);
            points[i].set(AMotionEvent_getX(event, i), (float)e.height - AMotionEvent_getY(event, i));
        }

        // Two-finger gesture locking: start when the second finger goes down, condition moves, stop otherwise.
        TwoFingerGesture& g = e.gesture;
        if (actionMasked == AMOTION_EVENT_ACTION_POINTER_DOWN && count == 2)
        {
            g = TwoFingerGesture();
            g.mode = TwoFingerGesture::UNDECIDED;
            g.idA = ids[0]; g.idB = ids[1];
            g.startA = points[0]; g.startB = points[1];
        }
        else if (actionMasked == AMOTION_EVENT_ACTION_MOVE && count == 2 && g.mode != TwoFingerGesture::NONE)
        {
            const size_t ia = ids[0] == g.idA ? 0 : 1, ib = 1 - ia;
            if (ids[ia] == g.idA && ids[ib] == g.idB)
                g.condition(points[ia], points[ib], TOUCH_GESTURE_SLOP * (float)std::min(e.vpW, e.vpH));
        }
        else if (actionMasked != AMOTION_EVENT_ACTION_MOVE)
        {
            g.mode = TwoFingerGesture::NONE; // a finger lifted or a third went down; report actual positions
        }

        osgGA::EventQueue* queue = e.viewer->getEventQueue();
        GEA* ea = nullptr;
        for (size_t i = 0; i < count; ++i)
        {
            const unsigned id = ids[i];
            const float x = points[i].x(), y = points[i].y();
            const GEA::TouchPhase phase = (i == actionIndex) ? actionPhase : otherPhase;
            if (ea)
                ea->addTouchPoint(id, phase, x, y, tapCount);
            else if (actionPhase == GEA::TOUCH_BEGAN)
                ea = queue->touchBegan(id, phase, x, y);
            else if (lastUp || actionMasked == AMOTION_EVENT_ACTION_CANCEL)
                ea = queue->touchEnded(id, phase, x, y, tapCount);
            else
                ea = queue->touchMoved(id, phase, x, y);
        }
        return 1;
    }
}

//! Entry point called by native_app_glue on the activity's native thread.
void android_main(android_app* app)
{
    osg::setNotifyHandler(new LogcatNotifyHandler());

    Engine engine;
    engine.app = app;
    engine.dataRoot = app->activity->internalDataPath;
    engine.imguiIni = engine.dataRoot + "/imgui.ini";
    const int32_t dpi = AConfiguration_getDensity(app->config);
    if (dpi > 0 && dpi != ACONFIGURATION_DENSITY_ANY && dpi != ACONFIGURATION_DENSITY_NONE)
        engine.density = (float)dpi / (float)ACONFIGURATION_DENSITY_MEDIUM;
    LOGI("Screen density %d dpi (GUI scale %.2f)", dpi, engine.density);
    app->userData = &engine;
    app->onAppCmd = onAppCmd;
    app->onInputEvent = onInputEvent;
    app->activity->vm->AttachCurrentThread(&engine.jni, nullptr); // for querySystemBarInsets

    // Extract bundled data and point GDAL/PROJ at it before osgEarth (and GDAL) initialize.
    AAssetManager* mgr = app->activity->assetManager;
    for (const char* dir : { "maps", "data", "proj", "gdal" })
    {
        if (!extractAssetDir(mgr, dir, engine.dataRoot))
            LOGE("Failed to extract asset directory '%s'", dir);
    }
    ::setenv("PROJ_DATA", (engine.dataRoot + "/proj").c_str(), 1);
    ::setenv("GDAL_DATA", (engine.dataRoot + "/gdal").c_str(), 1);
    LOGI("Assets extracted to %s", engine.dataRoot.c_str());

    // Tile cache in the app's cache directory (the "cache" sibling of internalDataPath, which ends in
    // "/files"); Android may clear it under storage pressure, which is fine for downloaded tiles.
    std::string cacheDir = engine.dataRoot.substr(0, engine.dataRoot.rfind('/')) + "/cache/osgearth";
    ::mkdir(cacheDir.substr(0, cacheDir.rfind('/')).c_str(), 0755);
    ::mkdir(cacheDir.c_str(), 0755);
    engine.cacheDir = cacheDir;

    // Verified HTTPS against the Android system CA store.
    const std::string caDir = systemCertificateDirectory();
    const std::string caBundle = engine.dataRoot + "/cacerts.pem";
    const int numCerts = buildCertificateBundle(caDir, caBundle);
    if (numCerts > 0)
        osgEarth::HTTPClient::setConfigHandler(new AndroidTlsConfigHandler(caBundle));
    else
        LOGE("No CA certificates found in %s; HTTPS servers will not be verified", caDir.c_str());
    LOGI("Tile cache %s, %d CA certificates from %s", cacheDir.c_str(), numCerts, caDir.c_str());

    while (true)
    {
        int events = 0;
        android_poll_source* source = nullptr;
        // Block while there is nothing to render; otherwise process pending events and draw a frame.
        while (ALooper_pollOnce(engine.canRender() ? 0 : -1, nullptr, &events,
            reinterpret_cast<void**>(&source)) >= 0)
        {
            if (source)
                source->process(app, source);
            if (app->destroyRequested)
            {
                shutdown(engine);
                // osgDB/osgEarth static registries are not safe to tear down or reuse if Android starts a new
                // activity instance in this process, so end the process with the activity.
                _exit(0);
            }
            if (engine.canRender())
                break;
        }

        if (engine.canRender())
        {
            applyLayout(engine);
            clearOutsideViewport(engine);
            engine.viewer->frame();
            if (engine.mapPicker && !engine.mapPicker->requested.empty())
            {
                const std::string requested = engine.mapPicker->requested;
                engine.mapPicker->requested.clear();
                if (switchMap(engine, requested))
                    engine.mapPicker->current = requested;
            }
            if (!eglSwapBuffers(engine.display, engine.surface))
            {
                const EGLint err = eglGetError();
                if (err == EGL_CONTEXT_LOST)
                {
                    // The driver dropped the context and every GL object with it. osgEarth cannot rebuild
                    // its GL state in place, so close the activity cleanly instead of rendering garbage.
                    LOGE("EGL context lost; closing");
                    ANativeActivity_finish(app->activity);
                }
                else if (err != EGL_BAD_SURFACE)
                {
                    LOGE("eglSwapBuffers failed: 0x%x", err);
                }
            }
        }
    }
}
