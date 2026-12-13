# osgEarth Android viewer: NativeActivity shared library + APK packaging (Android builds only).
# Build the APK with: cmake --build <builddir> --target osgearth_android_apk

set(ANDROID_SDK_ROOT "$ENV{ANDROID_HOME}" CACHE PATH "Android SDK root (build-tools, platforms)")
set(OSGEARTH_ANDROID_BUILD_TOOLS_VERSION "36.0.0" CACHE STRING "Android SDK build-tools version for packaging")
set(OSGEARTH_ANDROID_PLATFORM_JAR "${ANDROID_SDK_ROOT}/platforms/android-37.0/android.jar" CACHE FILEPATH
    "android.jar used to link the APK manifest")
set(OSGEARTH_ANDROID_JAVA_HOME "$ENV{HOME}/android-studio/jbr" CACHE PATH "JDK for apksigner")
set(OSGEARTH_ANDROID_KEYSTORE "$ENV{HOME}/.android/debug.keystore" CACHE FILEPATH "Debug keystore for signing")

set(NATIVE_APP_GLUE_DIR "${ANDROID_NDK}/sources/android/native_app_glue")

# The GUI (menu bar, map picker, tool panels) comes from the osgEarth ImGui nodekit.
if(NOT TARGET osgEarthImGui)
    message(FATAL_ERROR "osgearth_android needs the ImGui nodekit: configure with -DOSGEARTH_BUILD_IMGUI_NODEKIT=ON")
endif()

# vcpkg exports the static OSG plugins as unofficial::osg::osgdb_* targets.
find_package(unofficial-osg CONFIG REQUIRED COMPONENTS plugins)

add_library(osgearth_android SHARED
    osgearth_android.cpp
    ${NATIVE_APP_GLUE_DIR}/android_native_app_glue.c)

target_include_directories(osgearth_android PRIVATE ${NATIVE_APP_GLUE_DIR})

# osgEarth layers, drivers and extensions register themselves from static initializers, which a
# static link would drop as unreferenced: link them as whole archives.
target_link_libraries(osgearth_android PRIVATE
    "$<LINK_LIBRARY:WHOLE_ARCHIVE,osgEarth>"
    "$<LINK_LIBRARY:WHOLE_ARCHIVE,osgdb_earth>"
    "$<LINK_LIBRARY:WHOLE_ARCHIVE,osgdb_osgearth_engine_rex>"
    "$<LINK_LIBRARY:WHOLE_ARCHIVE,osgdb_osgearth_sky_gl>"
    "$<LINK_LIBRARY:WHOLE_ARCHIVE,osgdb_osgearth_sky_simple>"
    "$<LINK_LIBRARY:WHOLE_ARCHIVE,osgdb_osgearth_cache_filesystem>"
    "$<LINK_LIBRARY:WHOLE_ARCHIVE,osgdb_osgearth_vdatum_egm96>"
    "$<LINK_LIBRARY:WHOLE_ARCHIVE,osgdb_stbdxt>"
    "$<LINK_LIBRARY:WHOLE_ARCHIVE,osgdb_osgearth_scriptengine_javascript_qjs>"
    "$<LINK_LIBRARY:WHOLE_ARCHIVE,osgdb_osgearth_viewpoints>" # <viewpoints> in earth files (Viewpoints panel)
    osgEarthImGui
    unofficial::osg::osgdb_tiff
    unofficial::osg::osgdb_png
    unofficial::osg::osgdb_jpeg
    unofficial::osg::osgdb_freetype
    unofficial::osg::osgdb_osg
    unofficial::osg::osgdb_serializers_osg
    ${OPENSCENEGRAPH_LIBRARIES}
    OpenGL::GL
    android
    log)

# native_app_glue's entry point is only referenced by the platform; keep it.
target_link_options(osgearth_android PRIVATE "-u" "ANativeActivity_onCreate")

# APK: manifest, assets (test map, its imagery, PROJ and GDAL data) and the stripped native library.
set(APK_OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/osgearth-${ANDROID_ABI}.apk")
set(VCPKG_SHARE "${VCPKG_INSTALLED_DIR}/${VCPKG_TARGET_TRIPLET}/share")
set(APK_ASSETS
    "maps=${CMAKE_CURRENT_SOURCE_DIR}/maps/features.earth"
    "maps=${CMAKE_CURRENT_SOURCE_DIR}/maps/models.earth"
    "maps=${PROJECT_SOURCE_DIR}/tests/simple.earth"
    "maps=${PROJECT_SOURCE_DIR}/tests/readymap.earth"
    "maps=${PROJECT_SOURCE_DIR}/tests/viewpoints.xml"
    "data=${PROJECT_SOURCE_DIR}/data/world.tif"
    "data=${PROJECT_SOURCE_DIR}/data/world.shp"
    "data=${PROJECT_SOURCE_DIR}/data/world.shx"
    "data=${PROJECT_SOURCE_DIR}/data/world.dbf"
    "data=${PROJECT_SOURCE_DIR}/data/world.prj"
    "data=${PROJECT_SOURCE_DIR}/data/cities.gpkg"
    "data=${PROJECT_SOURCE_DIR}/data/moon_1024x512.jpg"
    "data=${PROJECT_SOURCE_DIR}/data/cessna.osgb"
    "data=${PROJECT_SOURCE_DIR}/data/loopix/tree4.osgb"
    "data=${PROJECT_SOURCE_DIR}/data/points.shp"
    "data=${PROJECT_SOURCE_DIR}/data/points.shx"
    "data=${PROJECT_SOURCE_DIR}/data/points.dbf"
    "data=${PROJECT_SOURCE_DIR}/data/points.prj"
    "data=${PROJECT_SOURCE_DIR}/data/boston-parks.shp"
    "data=${PROJECT_SOURCE_DIR}/data/boston-parks.shx"
    "data=${PROJECT_SOURCE_DIR}/data/boston-parks.dbf"
    "data=${PROJECT_SOURCE_DIR}/data/boston-parks.prj"
    "proj=${VCPKG_SHARE}/proj"
    "gdal=${VCPKG_SHARE}/gdal")
list(JOIN APK_ASSETS "|" APK_ASSETS_ARG)

add_custom_command(
    OUTPUT "${APK_OUTPUT}"
    COMMAND ${CMAKE_COMMAND}
        -DBUILD_TOOLS=${ANDROID_SDK_ROOT}/build-tools/${OSGEARTH_ANDROID_BUILD_TOOLS_VERSION}
        -DANDROID_JAR=${OSGEARTH_ANDROID_PLATFORM_JAR}
        -DJAVA_HOME=${OSGEARTH_ANDROID_JAVA_HOME}
        -DMANIFEST=${CMAKE_CURRENT_SOURCE_DIR}/AndroidManifest.xml
        -DNATIVE_LIB=$<TARGET_FILE:osgearth_android>
        -DSTRIP=${CMAKE_STRIP}
        -DABI=${ANDROID_ABI}
        "-DASSET_DIRS=${APK_ASSETS_ARG}"
        -DKEYSTORE=${OSGEARTH_ANDROID_KEYSTORE}
        -DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/apk
        -DOUTPUT=${APK_OUTPUT}
        -P ${CMAKE_CURRENT_SOURCE_DIR}/PackageApk.cmake
    DEPENDS osgearth_android
        ${CMAKE_CURRENT_SOURCE_DIR}/AndroidManifest.xml
        ${CMAKE_CURRENT_SOURCE_DIR}/PackageApk.cmake
    COMMENT "Packaging ${APK_OUTPUT}"
    VERBATIM)

add_custom_target(osgearth_android_apk DEPENDS "${APK_OUTPUT}")
