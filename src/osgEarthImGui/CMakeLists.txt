#
# osgEarth ImGui NodeKit
#

set(OSGEARTH_HAVE_IMGUI_NODEKIT ON PARENT_SCOPE) # for BuildConfig

set(LIB_NAME osgEarthImGui)

# This forces the export of all ImGui symbols on Windows
set(CMAKE_WINDOWS_EXPORT_ALL_SYMBOLS ON)

# embedded ImGui source code:
set(IMGUI_HEADERS imgui.h imgui_internal.h imgui_impl_opengl3.h imconfig.h imnodes.h)
set(IMGUI_SOURCES imgui.cpp imgui_demo.cpp imgui_draw.cpp imgui_tables.cpp imgui_widgets.cpp imgui_impl_opengl3.cpp imnodes.cpp)

set(STOCK_PANELS
    AnnotationsGUI
    CameraGUI
    ContentBrowserGUI
    DecalsGUI
    #DateTimeGUI
    EnvironmentGUI    
    ExternalAssetsGUI
    LayersGUI
    NetworkMonitorGUI
    NotifyGUI
    OpenEarthFileGUI
    LiveCamerasGUI
    NodeGraphGUI
    PickerGUI
    RenderingGUI
    ResourceLibraryGUI
    SceneGraphGUI
    SearchGUI
    ShaderGUI
    SystemGUI
    TerrainGUI
    TextureInspectorGUI
    ViewpointsGUI
    FeatureEditGUI
    
    # osgEarthProcedural
    LifeMapLayerGUI
    TerrainEditGUI
    TextureSplattingLayerGUI
    VegetationLayerGUI

    # osgEarthPrestige
    PrestigeLabelLayerGUI
    PrestigeVegetationLayerGUI
    PrestigeGrimeLayerGUI
    PrestigeAssetsGUI
    PrestigeClusterMeshLayerGUI
    FeatureOverlayGUI
    
    # osgEarthCesium
    CesiumIonGUI
)

# osgEarth source code:
set(LIB_HEADERS
    Common
    ImGuiEventHandler
    ImGuiApp
    ImGuiPanel
    OverdrawOverlay
    ScreenSpaceErrorControls )
    
set(LIB_SOURCES 
    ImGuiEventHandler.cpp )

add_osgearth_library(
    TARGET ${LIB_NAME}
    SOURCES ${LIB_SOURCES} ${IMGUI_SOURCES}
    PUBLIC_HEADERS ${LIB_HEADERS} ${IMGUI_HEADERS} ${STOCK_PANELS}
    LIBRARIES PUBLIC OpenGL::GL
    FOLDER "NodeKits")

# OpenGL ES (OSG built with OPENGL_PROFILE GLES3): ImGui's OpenGL3 backend uses the ES 3 headers and "#version 300 es".
if(OSGEARTH_OSG_IS_GLES)
    target_compile_definitions(${LIB_NAME} PRIVATE IMGUI_IMPL_OPENGL_ES3)
endif()
