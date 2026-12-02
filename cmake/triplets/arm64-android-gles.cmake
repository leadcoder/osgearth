set(VCPKG_TARGET_ARCHITECTURE arm64)
set(VCPKG_CRT_LINKAGE dynamic)
set(VCPKG_LIBRARY_LINKAGE static)
set(VCPKG_CMAKE_SYSTEM_NAME Android)
set(VCPKG_CMAKE_SYSTEM_VERSION 28)
set(VCPKG_MAKE_BUILD_TRIPLET "--host=aarch64-linux-android")
set(VCPKG_CMAKE_CONFIGURE_OPTIONS -DANDROID_ABI=arm64-v8a)
set(VCPKG_BUILD_TYPE release)

# Android arm64 (devices) for the OpenGL ES port (see opengles-android.md): everything static,
# OSG with the GLES3 profile. Requires ANDROID_NDK_HOME.
if(PORT STREQUAL "osg")
    set(osg_OPENGL_PROFILE GLES3)
endif()
