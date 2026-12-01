set(VCPKG_TARGET_ARCHITECTURE x64)
set(VCPKG_CRT_LINKAGE dynamic)
set(VCPKG_LIBRARY_LINKAGE static)
set(VCPKG_CMAKE_SYSTEM_NAME Linux)
set(VCPKG_BUILD_TYPE release)

# Desktop Linux test bed for the OpenGL ES / Android port (see opengles-android.md).
# OSG is built shared with the GLES3 profile: EGL context on X11, ES 3.2 headers, linked to libGLESv2.
# All other dependencies stay static.
if(PORT STREQUAL "osg")
    set(VCPKG_LIBRARY_LINKAGE dynamic)
    set(osg_OPENGL_PROFILE GLES3)
endif()
