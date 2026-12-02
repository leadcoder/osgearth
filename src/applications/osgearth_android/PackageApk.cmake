# Packages the osgEarth Android viewer APK with the SDK build-tools (no Gradle).
# Run with: cmake -D<var>=<value> ... -P PackageApk.cmake
#
# Inputs:
#   BUILD_TOOLS    Android SDK build-tools directory (aapt, aapt2, zipalign, apksigner)
#   ANDROID_JAR    platforms/android-NN/android.jar
#   JAVA_HOME      JDK for apksigner (e.g. Android Studio's jbr)
#   MANIFEST       AndroidManifest.xml
#   NATIVE_LIB     the built libosgearth_android.so
#   STRIP          llvm-strip used to drop debug info from the packaged library
#   ABI            ABI directory name inside the APK (e.g. x86_64)
#   ASSET_DIRS     '|'-separated list of "<apk asset dir>=<source dir or file>" entries
#   KEYSTORE       debug keystore (alias androiddebugkey, password "android")
#   WORK_DIR       scratch directory for staging
#   OUTPUT         final signed APK path
#
# Fails with a fatal error if any tool step fails.

foreach(var BUILD_TOOLS ANDROID_JAR JAVA_HOME MANIFEST NATIVE_LIB STRIP ABI KEYSTORE WORK_DIR OUTPUT)
    if(NOT DEFINED ${var})
        message(FATAL_ERROR "PackageApk: ${var} is not set")
    endif()
endforeach()

# Runs a tool and stops packaging if it fails.
function(run_step)
    execute_process(COMMAND ${ARGN} RESULT_VARIABLE rc WORKING_DIRECTORY "${WORK_DIR}")
    if(NOT rc EQUAL 0)
        message(FATAL_ERROR "PackageApk: step failed (${rc}): ${ARGN}")
    endif()
endfunction()

file(REMOVE_RECURSE "${WORK_DIR}")
file(MAKE_DIRECTORY "${WORK_DIR}/assets" "${WORK_DIR}/lib/${ABI}")

# Stage assets. Each entry maps an APK asset directory to a source directory (copied flat) or a file.
string(REPLACE "|" ";" asset_entries "${ASSET_DIRS}")
foreach(entry IN LISTS asset_entries)
    string(REPLACE "=" ";" parts "${entry}")
    list(GET parts 0 dest)
    list(GET parts 1 src)
    file(MAKE_DIRECTORY "${WORK_DIR}/assets/${dest}")
    if(IS_DIRECTORY "${src}")
        file(GLOB files LIST_DIRECTORIES false "${src}/*")
        file(COPY ${files} DESTINATION "${WORK_DIR}/assets/${dest}")
    else()
        file(COPY "${src}" DESTINATION "${WORK_DIR}/assets/${dest}")
    endif()
endforeach()

# Native library without debug info (the NDK toolchain builds with -g even in Release).
get_filename_component(lib_name "${NATIVE_LIB}" NAME)
run_step("${STRIP}" --strip-debug -o "${WORK_DIR}/lib/${ABI}/${lib_name}" "${NATIVE_LIB}")

# Manifest + assets, then add the native library (aapt2 link does not take native libraries).
run_step("${BUILD_TOOLS}/aapt2" link -o "${WORK_DIR}/unsigned.apk" -I "${ANDROID_JAR}"
    --manifest "${MANIFEST}" -A "${WORK_DIR}/assets")
run_step("${BUILD_TOOLS}/aapt" add "unsigned.apk" "lib/${ABI}/${lib_name}")

run_step("${BUILD_TOOLS}/zipalign" -f -p 4 "${WORK_DIR}/unsigned.apk" "${WORK_DIR}/aligned.apk")
run_step("${CMAKE_COMMAND}" -E env "JAVA_HOME=${JAVA_HOME}" "PATH=${JAVA_HOME}/bin:$ENV{PATH}"
    "${BUILD_TOOLS}/apksigner" sign --ks "${KEYSTORE}" --ks-pass pass:android --key-pass pass:android
    --ks-key-alias androiddebugkey --out "${OUTPUT}" "${WORK_DIR}/aligned.apk")

message(STATUS "PackageApk: wrote ${OUTPUT}")
