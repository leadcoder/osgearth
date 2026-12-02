/* osgEarth
 * Copyright 2026 Pelican Mapping
 * MIT License
 */

// osgEarth Android viewer: a NativeActivity (no Java) that renders an earth file with OpenGL ES 3.
//
// Startup: extract the bundled assets (maps, data, PROJ and GDAL data) to internal storage, create an
// EGL ES 3 context on the activity window, then run a single-threaded osgViewer embedded in that context.
// The EGL context must be current before osgEarth initializes, because osgEarth::Capabilities queries
// the current context on Android (there is no OSG windowing system to create a probe context).
//
// Input: a one-finger drag is fed to the EarthManipulator as a left mouse drag.

#include <android_native_app_glue.h>
#include <android/asset_manager.h>
#include <android/log.h>
#include <EGL/egl.h>
#include <GLES3/gl32.h>

#include <osgViewer/Viewer>
#include <osgDB/Registry>
#include <osgEarth/MapNode>
#include <osgEarth/ExampleResources>
#include <osgEarth/EarthManipulator>

#include <sys/stat.h>
#include <unistd.h>
#include <cstdlib>
#include <fstream>
#include <string>
#include <vector>

#define LOG_TAG "osgEarthAndroid"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

// The earth file to load, relative to the extracted asset root.
#define EARTH_FILE "maps/simple.earth"

namespace
{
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

    //! EGL display/surface/context plus the viewer that renders into them. Owned by android_main;
    //! everything runs on the native activity's main thread.
    struct Engine
    {
        android_app* app = nullptr;
        std::string dataRoot;

        EGLDisplay display = EGL_NO_DISPLAY;
        EGLSurface surface = EGL_NO_SURFACE;
        EGLContext context = EGL_NO_CONTEXT;
        EGLint width = 0, height = 0;

        osg::ref_ptr<osgViewer::Viewer> viewer;
    };

    //! Creates an ES 3 context with a 24-bit depth buffer on the activity window and makes it current.
    bool initEGL(Engine& e)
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
        EGLConfig config;
        EGLint numConfigs = 0;
        if (!eglChooseConfig(e.display, configAttribs, &config, 1, &numConfigs) || numConfigs < 1)
        {
            LOGE("eglChooseConfig found no ES3 config with depth 24");
            return false;
        }

        e.surface = eglCreateWindowSurface(e.display, config, e.app->window, nullptr);
        const EGLint contextAttribs[] = { EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE };
        e.context = eglCreateContext(e.display, config, EGL_NO_CONTEXT, contextAttribs);
        if (e.surface == EGL_NO_SURFACE || e.context == EGL_NO_CONTEXT ||
            !eglMakeCurrent(e.display, e.surface, e.surface, e.context))
        {
            LOGE("EGL surface/context creation failed: 0x%x", eglGetError());
            return false;
        }

        eglQuerySurface(e.display, e.surface, EGL_WIDTH, &e.width);
        eglQuerySurface(e.display, e.surface, EGL_HEIGHT, &e.height);
        LOGI("EGL ready %dx%d: %s / %s / %s", e.width, e.height,
            (const char*)glGetString(GL_VERSION), (const char*)glGetString(GL_RENDERER),
            (const char*)glGetString(GL_SHADING_LANGUAGE_VERSION));
        return true;
    }

    //! Builds the viewer embedded in the current EGL context and loads the earth file through
    //! MapNodeHelper, exactly as osgearth_viewer does. Requires the EGL context to be current.
    bool initViewer(Engine& e)
    {
        osgEarth::initialize();

        e.viewer = new osgViewer::Viewer();
        e.viewer->setThreadingModel(osgViewer::ViewerBase::SingleThreaded);
        e.viewer->setUpViewerAsEmbeddedInWindow(0, 0, e.width, e.height);
        e.viewer->getEventQueue()->getCurrentEventState()->setMouseYOrientation(
            osgGA::GUIEventAdapter::Y_INCREASING_DOWNWARDS);
        e.viewer->setCameraManipulator(new osgEarth::Util::EarthManipulator());

        std::string earthFile = e.dataRoot + "/" + EARTH_FILE;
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
        e.viewer->realize();
        LOGI("Loaded %s", earthFile.c_str());
        return true;
    }

    //! Releases the viewer's GL objects (context still current) and destroys the EGL objects.
    void shutdown(Engine& e)
    {
        e.viewer = nullptr;
        if (e.display != EGL_NO_DISPLAY)
        {
            eglMakeCurrent(e.display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
            if (e.context != EGL_NO_CONTEXT) eglDestroyContext(e.display, e.context);
            if (e.surface != EGL_NO_SURFACE) eglDestroySurface(e.display, e.surface);
            eglTerminate(e.display);
        }
        e.display = EGL_NO_DISPLAY;
        e.surface = EGL_NO_SURFACE;
        e.context = EGL_NO_CONTEXT;
    }

    //! Handles activity lifecycle commands from native_app_glue.
    void onAppCmd(android_app* app, int32_t cmd)
    {
        Engine& e = *static_cast<Engine*>(app->userData);
        switch (cmd)
        {
        case APP_CMD_INIT_WINDOW:
            if (app->window && !e.viewer.valid())
            {
                if (!initEGL(e) || !initViewer(e))
                    ANativeActivity_finish(app->activity);
            }
            break;
        case APP_CMD_TERM_WINDOW:
            // Keep it simple for now: no surface recreation. Tear down and leave.
            shutdown(e);
            ANativeActivity_finish(app->activity);
            break;
        default:
            break;
        }
    }

    //! Feeds a single-finger drag to the viewer as a left mouse button drag.
    int32_t onInputEvent(android_app* app, AInputEvent* event)
    {
        Engine& e = *static_cast<Engine*>(app->userData);
        if (!e.viewer.valid() || AInputEvent_getType(event) != AINPUT_EVENT_TYPE_MOTION)
            return 0;

        osgGA::EventQueue* queue = e.viewer->getEventQueue();
        const float x = AMotionEvent_getX(event, 0);
        const float y = AMotionEvent_getY(event, 0);
        switch (AMotionEvent_getAction(event) & AMOTION_EVENT_ACTION_MASK)
        {
        case AMOTION_EVENT_ACTION_DOWN: queue->mouseButtonPress(x, y, 1); break;
        case AMOTION_EVENT_ACTION_MOVE: queue->mouseMotion(x, y); break;
        case AMOTION_EVENT_ACTION_UP:
        case AMOTION_EVENT_ACTION_CANCEL: queue->mouseButtonRelease(x, y, 1); break;
        default: return 0;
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
    app->userData = &engine;
    app->onAppCmd = onAppCmd;
    app->onInputEvent = onInputEvent;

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

    while (true)
    {
        int events = 0;
        android_poll_source* source = nullptr;
        // Block while there is nothing to render; otherwise drain events and draw a frame.
        const int timeout = engine.viewer.valid() ? 0 : -1;
        while (ALooper_pollOnce(timeout, nullptr, &events, reinterpret_cast<void**>(&source)) >= 0)
        {
            if (source)
                source->process(app, source);
            if (app->destroyRequested)
            {
                shutdown(engine);
                // Static singletons (osgDB/osgEarth registries) are not safe to tear down or re-use
                // across activity instances; end the process. TODO: proper lifecycle handling.
                _exit(0);
            }
            if (engine.viewer.valid())
                break;
        }

        if (engine.viewer.valid())
        {
            engine.viewer->frame();
            eglSwapBuffers(engine.display, engine.surface);
        }
    }
}
