set(VCPKG_TARGET_ARCHITECTURE x64)
set(VCPKG_CRT_LINKAGE dynamic)
set(VCPKG_LIBRARY_LINKAGE static)
set(VCPKG_CMAKE_SYSTEM_NAME Linux)
set(VCPKG_BUILD_TYPE release)

# Build OpenSceneGraph shared so its plugins (osgdb_*.so) load at runtime and the X11 windowing
# system registers itself. A static OSG requires USE_OSGPLUGIN/USE_GRAPHICSWINDOW in every app.
# All other dependencies stay static.
if(PORT STREQUAL "osg")
    set(VCPKG_LIBRARY_LINKAGE dynamic)
endif()
