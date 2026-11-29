# Polyphonic audio -> MIDI: Spotify's basic-pitch model (Apache 2.0) run by ONNX Runtime (MIT).
#
# ONNX Runtime's prebuilt library for this platform is downloaded at configure time from its
# NuGet package, checksum-verified, linked as a shared library and copied next to the app. The model
# (230 KB) is compiled in. Where there's no prebuilt release (e.g. Intel Macs), Purrlude
# builds without it and polyphonic conversion isn't offered (PURRLUDE_HAS_ONNXRUNTIME=0).
#
# Uses purrlude_download from SoundFonts.cmake.

# From NuGet, not GitHub: Microsoft took github.com/microsoft/onnxruntime down, its release
# downloads included, around 2026-11-17 ("while we investigate malicious content"; no
# ONNX Runtime release was reported tampered with). The NuGet package holds the same release's
# libraries (signed by Microsoft on macOS, with the same install name and SONAME) and headers.
# Its SHA-256 is pinned like every other download.
set(ONNXRUNTIME_VERSION 1.30.0)
set(ONNXRUNTIME_NUGET_SHA256 30df119bd9164eaa187666d93147448fdd4a9a1a3caf83f1505daf7af2d1c5d2)

# On Windows x64, ONNX Runtime's DirectML build (MIT, from NuGet; it lags the plain releases)
# runs the separation model on the GPU. DirectML itself isn't bundled: it's proprietary, and
# Windows 10 1903 and later have it (System32\DirectML.dll). Where it's missing or too old,
# separation runs on the CPU.
option(PURRLUDE_DIRECTML "Use ONNX Runtime's DirectML build on Windows x64 (GPU)" ON)
set(ONNXRUNTIME_DML_VERSION 1.24.4)

if(CMAKE_OSX_ARCHITECTURES)
    set(purrlude_arch ${CMAKE_OSX_ARCHITECTURES})
elseif(CMAKE_GENERATOR_PLATFORM)
    set(purrlude_arch ${CMAKE_GENERATOR_PLATFORM})
else()
    set(purrlude_arch ${CMAKE_SYSTEM_PROCESSOR})
endif()

string(TOLOWER "${purrlude_arch}" purrlude_arch)
unset(ONNXRUNTIME_PACKAGE)

# ONNXRUNTIME_RID: the package's runtimes/<rid>/native folder. ONNXRUNTIME_LIBRARY_FILE is the
# library's file in it, ONNXRUNTIME_LIBRARY_NAME the name it's copied under (its install name or
# SONAME, which the app looks for).
set(ONNXRUNTIME_DIRECTML OFF)

if(APPLE AND purrlude_arch STREQUAL "arm64")
    set(ONNXRUNTIME_RID osx-arm64)
    set(ONNXRUNTIME_LIBRARY_FILE libonnxruntime.dylib)
    set(ONNXRUNTIME_LIBRARY_NAME libonnxruntime.1.dylib)   # its install name: @rpath/libonnxruntime.1.dylib
elseif(WIN32 AND purrlude_arch MATCHES "^(x64|amd64|x86_64)$" AND PURRLUDE_DIRECTML)
    set(ONNXRUNTIME_PACKAGE microsoft.ml.onnxruntime.directml.${ONNXRUNTIME_DML_VERSION}.zip)
    set(ONNXRUNTIME_PACKAGE_URL https://api.nuget.org/v3-flatcontainer/microsoft.ml.onnxruntime.directml/${ONNXRUNTIME_DML_VERSION}/microsoft.ml.onnxruntime.directml.${ONNXRUNTIME_DML_VERSION}.nupkg)
    set(ONNXRUNTIME_SHA256 57e9f11b73437bef7a309496135d4c1f96b1a8e9ddba60013fa27bfc1d788681)
    set(ONNXRUNTIME_RID win-x64)
    set(ONNXRUNTIME_LIBRARY_FILE onnxruntime.dll)
    set(ONNXRUNTIME_LIBRARY_NAME onnxruntime.dll)
    set(ONNXRUNTIME_DIRECTML ON)
elseif(WIN32 AND purrlude_arch MATCHES "^(x64|amd64|x86_64)$")
    set(ONNXRUNTIME_RID win-x64)
    set(ONNXRUNTIME_LIBRARY_FILE onnxruntime.dll)
    set(ONNXRUNTIME_LIBRARY_NAME onnxruntime.dll)
elseif(WIN32 AND purrlude_arch MATCHES "^(arm64|aarch64)$")
    set(ONNXRUNTIME_RID win-arm64)
    set(ONNXRUNTIME_LIBRARY_FILE onnxruntime.dll)
    set(ONNXRUNTIME_LIBRARY_NAME onnxruntime.dll)
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND purrlude_arch MATCHES "^(x86_64|amd64)$")
    set(ONNXRUNTIME_RID linux-x64)
    set(ONNXRUNTIME_LIBRARY_FILE libonnxruntime.so)
    set(ONNXRUNTIME_LIBRARY_NAME libonnxruntime.so.1)
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND purrlude_arch MATCHES "^(aarch64|arm64)$")
    set(ONNXRUNTIME_RID linux-arm64)
    set(ONNXRUNTIME_LIBRARY_FILE libonnxruntime.so)
    set(ONNXRUNTIME_LIBRARY_NAME libonnxruntime.so.1)
endif()

if(ONNXRUNTIME_RID AND NOT ONNXRUNTIME_PACKAGE)
    # Saved as .zip: a .nupkg is one, and file(ARCHIVE_EXTRACT) goes by the name.
    set(ONNXRUNTIME_PACKAGE microsoft.ml.onnxruntime.${ONNXRUNTIME_VERSION}.zip)
    set(ONNXRUNTIME_PACKAGE_URL https://api.nuget.org/v3-flatcontainer/microsoft.ml.onnxruntime/${ONNXRUNTIME_VERSION}/microsoft.ml.onnxruntime.${ONNXRUNTIME_VERSION}.nupkg)
    set(ONNXRUNTIME_SHA256 ${ONNXRUNTIME_NUGET_SHA256})
endif()

if(CPM_SOURCE_CACHE)
    set(purrlude_ml_cache ${CPM_SOURCE_CACHE})
else()
    set(purrlude_ml_cache ${CMAKE_BINARY_DIR}/_deps)
endif()

add_library(purrlude_onnxruntime INTERFACE)

if(ONNXRUNTIME_PACKAGE)
    set(ONNXRUNTIME_ARCHIVE ${purrlude_ml_cache}/onnxruntime/${ONNXRUNTIME_PACKAGE})
    purrlude_download(${ONNXRUNTIME_PACKAGE_URL} ${ONNXRUNTIME_ARCHIVE} ${ONNXRUNTIME_SHA256})

    # A NuGet package has no top folder. Only what's used is extracted (the whole package holds
    # every platform's libraries).
    string(REGEX REPLACE "\\.zip$" "" ONNXRUNTIME_DIR_NAME ${ONNXRUNTIME_PACKAGE})
    set(ONNXRUNTIME_DIR ${purrlude_ml_cache}/onnxruntime/${ONNXRUNTIME_DIR_NAME})
    set(ONNXRUNTIME_INCLUDE_DIR ${ONNXRUNTIME_DIR}/build/native/include)
    set(ONNXRUNTIME_LIB_DIR ${ONNXRUNTIME_DIR}/runtimes/${ONNXRUNTIME_RID}/native)
    set(ONNXRUNTIME_LIBRARY ${ONNXRUNTIME_LIB_DIR}/${ONNXRUNTIME_LIBRARY_FILE})

    if(NOT EXISTS ${ONNXRUNTIME_LIBRARY} OR NOT EXISTS ${ONNXRUNTIME_INCLUDE_DIR}/onnxruntime_cxx_api.h)
        file(ARCHIVE_EXTRACT INPUT ${ONNXRUNTIME_ARCHIVE} DESTINATION ${ONNXRUNTIME_DIR}
             PATTERNS build/native/include runtimes/${ONNXRUNTIME_RID}/native LICENSE ThirdPartyNotices.txt)
    endif()

    add_library(purrlude_onnxruntime_shared SHARED IMPORTED GLOBAL)
    set_target_properties(purrlude_onnxruntime_shared PROPERTIES
        IMPORTED_LOCATION ${ONNXRUNTIME_LIBRARY}
        INTERFACE_INCLUDE_DIRECTORIES ${ONNXRUNTIME_INCLUDE_DIR})

    if(WIN32)
        set_target_properties(purrlude_onnxruntime_shared PROPERTIES IMPORTED_IMPLIB ${ONNXRUNTIME_LIB_DIR}/onnxruntime.lib)
    elseif(NOT APPLE)
        set_target_properties(purrlude_onnxruntime_shared PROPERTIES IMPORTED_SONAME libonnxruntime.so.1)
    endif()

    target_link_libraries(purrlude_onnxruntime INTERFACE purrlude_onnxruntime_shared)
    target_compile_definitions(purrlude_onnxruntime INTERFACE PURRLUDE_HAS_ONNXRUNTIME=1
                               PURRLUDE_HAS_DIRECTML=$<BOOL:${ONNXRUNTIME_DIRECTML}>)
else()
    message(WARNING "No prebuilt ONNX Runtime for ${CMAKE_SYSTEM_NAME} ${purrlude_arch}: "
                    "building without polyphonic audio-to-MIDI conversion.")
    target_compile_definitions(purrlude_onnxruntime INTERFACE PURRLUDE_HAS_ONNXRUNTIME=0)
endif()

# Puts ONNX Runtime's shared library where an executable finds it: in a macOS app bundle's
# Frameworks folder, otherwise next to the executable.
function(purrlude_bundle_onnxruntime target)
    if(NOT ONNXRUNTIME_PACKAGE)
        return()
    endif()

    get_target_property(is_bundle ${target} MACOSX_BUNDLE)

    if(APPLE AND is_bundle)
        set(dest "$<TARGET_BUNDLE_CONTENT_DIR:${target}>/Frameworks")
        target_link_options(${target} PRIVATE "LINKER:-rpath,@executable_path/../Frameworks")
    else()
        set(dest "$<TARGET_FILE_DIR:${target}>")

        if(APPLE)
            target_link_options(${target} PRIVATE "LINKER:-rpath,@executable_path")
        elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
            target_link_options(${target} PRIVATE "LINKER:-rpath,$ORIGIN")
        endif()
    endif()

    add_custom_command(TARGET ${target} POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory "${dest}"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "${ONNXRUNTIME_LIBRARY}" "${dest}/${ONNXRUNTIME_LIBRARY_NAME}"
        COMMENT "Copying ONNX Runtime"
        VERBATIM)
endfunction()

# The basic-pitch model ("nmp", ICASSP 2022), its license and notice, at the v0.4.0 release.
set(BASIC_PITCH_COMMIT 9991303bba609a3b93089d13ec80d1d495083596)
set(BASIC_PITCH_URL https://raw.githubusercontent.com/spotify/basic-pitch/${BASIC_PITCH_COMMIT})
set(BASIC_PITCH_DIR ${purrlude_ml_cache}/basic-pitch/${BASIC_PITCH_COMMIT})

purrlude_download(${BASIC_PITCH_URL}/basic_pitch/saved_models/icassp_2022/nmp.onnx ${BASIC_PITCH_DIR}/nmp.onnx
                  2c3c1d144bfa61ad236e92e169c13535c880469a12a047d4e73451f2c059a0ec)
purrlude_download(${BASIC_PITCH_URL}/LICENSE ${BASIC_PITCH_DIR}/LICENSE
                  929c910bae2152fa87199a5d0660e09263419b7eee6d4b301d05ee2aaf211c37)
purrlude_download(${BASIC_PITCH_URL}/NOTICE ${BASIC_PITCH_DIR}/NOTICE
                  b810e55c0e3b520fabb45fc2ccc74880187bf84e309971968541cc812dcde905)

juce_add_binary_data(purrlude_models
    HEADER_NAME PurrludeModels.h
    NAMESPACE PurrludeModels
    SOURCES ${BASIC_PITCH_DIR}/nmp.onnx
)

# basic-pitch's license and notice (Apache 2.0 asks for both to travel with it) and ONNX
# Runtime's license and third-party notices, in the app's licenses folder.
function(purrlude_bundle_model_licenses target)
    if(APPLE)
        set(dest "$<TARGET_BUNDLE_CONTENT_DIR:${target}>/Resources/licenses")
    else()
        set(dest "$<TARGET_FILE_DIR:${target}>/licenses")
    endif()

    set(commands
        COMMAND ${CMAKE_COMMAND} -E make_directory "${dest}"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "${BASIC_PITCH_DIR}/LICENSE" "${dest}/LICENSE-basic-pitch.txt"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "${BASIC_PITCH_DIR}/NOTICE" "${dest}/NOTICE-basic-pitch.txt")

    if(ONNXRUNTIME_PACKAGE)
        list(APPEND commands
            COMMAND ${CMAKE_COMMAND} -E copy_if_different "${ONNXRUNTIME_DIR}/LICENSE" "${dest}/LICENSE-onnxruntime.txt"
            COMMAND ${CMAKE_COMMAND} -E copy_if_different "${ONNXRUNTIME_DIR}/ThirdPartyNotices.txt" "${dest}/ThirdPartyNotices-onnxruntime.txt")
    endif()

    add_custom_command(TARGET ${target} POST_BUILD ${commands} COMMENT "Copying model licenses" VERBATIM)
endfunction()

# The instrument separation model (Demucs v4 "htdemucs_6s", fine-tuned by tools/training;
# Demucs's code is MIT, its weights are for scientific use only: content/LICENSES.md),
# exported to ONNX by tools/models/export_demucs.py --weights, and published as the models-2
# release. At 115 MB it isn't compiled in: the app looks for it in the user's models folder, then
# beside the app, and offers to download it. Development builds that have it in the cache also
# find it there (PURRLUDE_DEMUCS_MODEL) and copy it into the app.
set(PURRLUDE_DEMUCS_MODEL ${purrlude_ml_cache}/demucs/htdemucs_6s-purrlude-1.onnx CACHE FILEPATH
    "The separation model (the models-2 release's htdemucs_6s-purrlude-1.onnx)")

if(EXISTS ${PURRLUDE_DEMUCS_MODEL})
    target_compile_definitions(purrlude_onnxruntime INTERFACE PURRLUDE_DEMUCS_MODEL="${PURRLUDE_DEMUCS_MODEL}")
else()
    message(STATUS "No separation model at ${PURRLUDE_DEMUCS_MODEL}: the app offers to download it "
                   "(the models-2 release)")
endif()

function(purrlude_bundle_demucs target)
    if(NOT EXISTS ${PURRLUDE_DEMUCS_MODEL} OR NOT ONNXRUNTIME_PACKAGE)
        return()
    endif()

    if(APPLE)
        set(dest "$<TARGET_BUNDLE_CONTENT_DIR:${target}>/Resources/models")
    else()
        set(dest "$<TARGET_FILE_DIR:${target}>/models")
    endif()

    add_custom_command(TARGET ${target} POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory "${dest}"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "${PURRLUDE_DEMUCS_MODEL}" "${dest}/htdemucs_6s-purrlude-1.onnx"
        COMMENT "Copying the instrument separation model"
        VERBATIM)
endfunction()
