cmake_minimum_required(VERSION 3.25)
project(PURE_PIANO VERSION 1.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

include(CTest)

if(WIN32)
  enable_language(C)
  include(FetchContent)
  find_package(Git REQUIRED)

  # Keep dependency-specific CMake options local to this function so they do
  # not leak into PortAudio, the VST3 SDK, or the application targets.
  function(fmvst_configure_native_measurement_audio)
    # libsndfile 1.2.2 declares CMake 3.5 without a policy upper bound.
    # CMake 4 removed that legacy compatibility mode, so select its 3.5
    # policy baseline locally while configuring this third-party subproject.
    set(CMAKE_POLICY_VERSION_MINIMUM 3.13)
    # libsndfile invokes option(BUILD_TESTING); CMP0077 NEW prevents its
    # subproject from writing the function-local OFF value into the parent
    # cache, where it would silently disable this project's CTest targets.
    cmake_policy(SET CMP0077 NEW)
    set(BUILD_TESTING OFF)
    set(BUILD_SHARED_LIBS OFF)
    set(BUILD_PROGRAMS OFF)
    set(BUILD_EXAMPLES OFF)
    set(BUILD_REGTEST OFF)
    set(ENABLE_CPACK OFF)
    set(INSTALL_PKGCONFIG_MODULE OFF)
    set(ENABLE_EXTERNAL_LIBS OFF)
    set(ENABLE_MPEG OFF)

    FetchContent_Declare(libsndfile
      GIT_REPOSITORY https://github.com/libsndfile/libsndfile.git
      GIT_TAG 1.2.2
      GIT_SHALLOW TRUE
    )
    FetchContent_MakeAvailable(libsndfile)

    # Build the native FLAC decoder only. Ogg FLAC and the optional command
    # line tools/C++ wrappers/docs are not needed by the measurement reader.
    function(fmvst_configure_native_flac)
      set(CMAKE_POLICY_VERSION_MINIMUM 3.13)
      # libFLAC uses option() for feature toggles. CMP0077 NEW keeps the
      # normal variables below authoritative so WITH_OGG=OFF does not fall
      # back to FindOgg merely because CMake's legacy policy default is used.
      cmake_policy(SET CMP0077 NEW)
      set(BUILD_CXXLIBS OFF)
      set(BUILD_PROGRAMS OFF)
      set(BUILD_EXAMPLES OFF)
      set(BUILD_TESTING OFF)
      set(BUILD_DOCS OFF)
      set(BUILD_UTILS OFF)
      set(WITH_OGG OFF)
      set(BUILD_SHARED_LIBS OFF)
      set(WITH_FORTIFY_SOURCE OFF)
      set(WITH_STACK_PROTECTOR OFF)
      set(INSTALL_MANPAGES OFF)
      set(INSTALL_PKGCONFIG_MODULES OFF)
      set(INSTALL_CMAKE_CONFIG_MODULE OFF)

      # Keep these settings function-local. CMP0077 NEW makes the FLAC
      # subproject's option() declarations honor the normal variables without
      # writing over this repository's top-level BUILD_TESTING or
      # BUILD_SHARED_LIBS cache entries.
      FetchContent_Declare(flac
        GIT_REPOSITORY https://github.com/xiph/flac.git
        # GIT_SHALLOW only accepts named branches/tags; retain the exact
        # audited commit SHA instead of allowing a floating release tag.
        GIT_TAG 28e4f0528c76b296c561e922ba67d43751990599
      )
      FetchContent_MakeAvailable(flac)
    endfunction()
    fmvst_configure_native_flac()

    add_library(fmvst_measurement_audio STATIC
      "${CMAKE_CURRENT_SOURCE_DIR}/src/measurement/AudioFile.cpp"
      "${CMAKE_CURRENT_SOURCE_DIR}/src/measurement/AcousticAnalysis.cpp"
      "${CMAKE_CURRENT_SOURCE_DIR}/src/measurement/LibraryManifest.cpp"
      "${CMAKE_CURRENT_SOURCE_DIR}/src/measurement/Profiles.cpp"
      "${CMAKE_CURRENT_SOURCE_DIR}/src/measurement/SignalAnalysis.cpp"
      "${CMAKE_CURRENT_SOURCE_DIR}/src/measurement/SpectralAnalysis.cpp"
      "${CMAKE_CURRENT_SOURCE_DIR}/src/measurement/NoteAnalysis.cpp"
      "${CMAKE_CURRENT_SOURCE_DIR}/src/measurement/PresetWriter.cpp"
      "${CMAKE_CURRENT_SOURCE_DIR}/src/measurement/Sfz.cpp"
      "${CMAKE_CURRENT_SOURCE_DIR}/src/measurement/KontaktMap.cpp"
    )
    target_compile_features(fmvst_measurement_audio PUBLIC cxx_std_17)
    target_include_directories(fmvst_measurement_audio PUBLIC
      "${CMAKE_CURRENT_SOURCE_DIR}"
    )
    target_link_libraries(fmvst_measurement_audio PUBLIC
      SndFile::sndfile
      FLAC::FLAC
    )
  endfunction()

  fmvst_configure_native_measurement_audio()

  add_executable(pure_piano_measurement_cli
    "${CMAKE_CURRENT_SOURCE_DIR}/src/measurement/MeasurementCli.cpp"
  )
  target_compile_features(pure_piano_measurement_cli PRIVATE cxx_std_17)
  target_include_directories(pure_piano_measurement_cli PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
  )
  target_link_libraries(pure_piano_measurement_cli PRIVATE
    fmvst_measurement_audio
  )
  if(MSVC)
    # Native analysis keeps several fixed-size partial-trajectory work arrays
    # on the worker's main thread stack. Reserve the same 8 MiB used by the
    # large-model engine tests so a real library measurement cannot overflow
    # the Windows executable's 1 MiB default stack.
    target_link_options(pure_piano_measurement_cli PRIVATE "/STACK:8388608")
  endif()
endif()


option(FMVST_BUILD_STANDALONE "Build the native Windows standalone piano app" ON)
option(FMVST_ENABLE_ASIO "Build standalone with the Steinberg ASIO host API (requires ASIO SDK licensing)" OFF)

if(WIN32 AND FMVST_BUILD_STANDALONE)
  set(PA_BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
  set(PA_BUILD_TESTS OFF CACHE BOOL "" FORCE)
  set(PA_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
  set(PA_USE_WASAPI ON CACHE BOOL "" FORCE)
  set(PA_USE_WMME ON CACHE BOOL "" FORCE)
  set(PA_USE_DS OFF CACHE BOOL "" FORCE)
  set(PA_USE_WDMKS OFF CACHE BOOL "" FORCE)
  set(PA_USE_WDMKS_DEVICE_INFO OFF CACHE BOOL "" FORCE)
  set(PA_USE_ASIO ${FMVST_ENABLE_ASIO} CACHE BOOL "" FORCE)

  FetchContent_Declare(portaudio
    GIT_REPOSITORY https://github.com/PortAudio/portaudio.git
    GIT_TAG 628552cae0e9fefc3d035cc86ad93fa7574928cf
    GIT_SHALLOW FALSE
    PATCH_COMMAND ${GIT_EXECUTABLE} apply --whitespace=nowarn
      "${CMAKE_CURRENT_SOURCE_DIR}/cmake/patches/portaudio-wasapi-audioclient3.patch"
  )
  FetchContent_MakeAvailable(portaudio)
  if(MSVC)
    set_property(TARGET portaudio PROPERTY
      MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
    )
  endif()
  if(FMVST_ENABLE_ASIO)
    message(STATUS "ASIO enabled: ensure the Steinberg ASIO SDK licensing terms are satisfied before external distribution.")
  endif()
endif()

set(FMVST_GENERATED_DATA_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated-data")
file(MAKE_DIRECTORY "${FMVST_GENERATED_DATA_DIR}")
set(FMVST_META_PIANO_HEADER "${FMVST_GENERATED_DATA_DIR}/MetaPianoData.h")
if(NOT EXISTS "${FMVST_META_PIANO_HEADER}")
  # A build with a restored generated-data artifact does not need Python at
  # configure or build time. Python is only a developer fallback for producing
  # the pinned factory-data header after a cache/artifact miss.
  find_package(Python3 3.8 REQUIRED COMPONENTS Interpreter)
  execute_process(
    COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tools/generate_meta_piano_data.py"
            --download
            --cache "${CMAKE_CURRENT_BINARY_DIR}/downloads/meta-open-sound-meta-piano-wav.zip"
            --output "${FMVST_META_PIANO_HEADER}"
            --report "${FMVST_GENERATED_DATA_DIR}/MetaPianoData.provenance.json"
            --measurements "${FMVST_GENERATED_DATA_DIR}/MetaPianoMeasurements.json"
    RESULT_VARIABLE FMVST_META_PIANO_RESULT
  )
  if(NOT FMVST_META_PIANO_RESULT EQUAL 0 OR
     NOT EXISTS "${FMVST_META_PIANO_HEADER}")
    message(FATAL_ERROR
      "Meta Piano data generation failed. Restore the measured parameter-bank artifact "
      "or install Python 3.8+ with numpy and soundfile for the developer fallback.")
  endif()
endif()

add_library(fmvst_simd STATIC
  "${CMAKE_CURRENT_SOURCE_DIR}/src/dsp/SimdDispatch.cpp"
)
target_compile_features(fmvst_simd PUBLIC cxx_std_17)

set(FMVST_X86_TARGET OFF)
if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64|i[3-6]86)$" OR
   MSVC_CXX_ARCHITECTURE_ID MATCHES "^(X64|X86)$")
  set(FMVST_X86_TARGET ON)
endif()

if(FMVST_X86_TARGET)
  target_sources(fmvst_simd PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src/dsp/SimdAVX2.cpp"
  )
  target_compile_definitions(fmvst_simd PRIVATE FMVST_HAS_AVX2_OBJECT=1)
  if(MSVC)
    set_source_files_properties(
      src/dsp/SimdAVX2.cpp
      PROPERTIES COMPILE_OPTIONS "/O2;/arch:AVX2;/fp:fast"
    )
    target_compile_options(fmvst_simd PRIVATE /O2)
  else()
    set_source_files_properties(
      src/dsp/SimdAVX2.cpp
      PROPERTIES COMPILE_OPTIONS "-O3;-mavx2;-mfma"
    )
    target_compile_options(fmvst_simd PRIVATE -O3)
  endif()
endif()

# The VST3/demo use the default dynamic MSVC CRT. The standalone deliberately
# keeps its self-contained static CRT, so it links an identically optimized
# SIMD library built with the matching runtime.
set(FMVST_STANDALONE_SIMD_TARGET fmvst_simd)
if(WIN32 AND MSVC AND FMVST_BUILD_STANDALONE)
  add_library(fmvst_simd_standalone STATIC
    "${CMAKE_CURRENT_SOURCE_DIR}/src/dsp/SimdDispatch.cpp"
  )
  target_compile_features(fmvst_simd_standalone PUBLIC cxx_std_17)
  target_compile_options(fmvst_simd_standalone PRIVATE /O2)
  if(FMVST_X86_TARGET)
    target_sources(fmvst_simd_standalone PRIVATE
      "${CMAKE_CURRENT_SOURCE_DIR}/src/dsp/SimdAVX2.cpp"
    )
    target_compile_definitions(fmvst_simd_standalone PRIVATE FMVST_HAS_AVX2_OBJECT=1)
  endif()
  set_property(TARGET fmvst_simd_standalone PROPERTY
    MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
  )
  set(FMVST_STANDALONE_SIMD_TARGET fmvst_simd_standalone)
endif()

add_executable(piano_demo demo.cpp)
target_link_libraries(piano_demo PRIVATE fmvst_simd)
target_include_directories(piano_demo PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}"
  "${FMVST_GENERATED_DATA_DIR}"
)

if(WIN32 AND FMVST_BUILD_STANDALONE)
  add_executable(pure_piano_standalone WIN32 standalone/windows_app.cpp)
  target_include_directories(pure_piano_standalone PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${FMVST_GENERATED_DATA_DIR}"
  )
  set_target_properties(pure_piano_standalone PROPERTIES OUTPUT_NAME "PURE PIANO")
  target_compile_features(pure_piano_standalone PRIVATE cxx_std_17)
  target_compile_definitions(pure_piano_standalone PRIVATE
    UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN
  )
  target_link_libraries(pure_piano_standalone PRIVATE
    winmm comctl32 comdlg32 shell32 ole32 uuid user32 gdi32 avrt
    ${FMVST_STANDALONE_SIMD_TARGET}
    portaudio
  )
  if(MSVC)
    target_compile_options(pure_piano_standalone PRIVATE /O2)
    set_property(TARGET pure_piano_standalone PROPERTY
      MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
    )
  endif()
endif()

if(CMAKE_BUILD_TYPE STREQUAL "Release" OR NOT CMAKE_BUILD_TYPE)
  if(MSVC)
    target_compile_options(piano_demo PRIVATE /O2 /fp:fast)
  else()
    target_compile_options(piano_demo PRIVATE -O3 -ffast-math)
  endif()
endif()

option(FMVST_BUILD_VST3 "Build the Windows VST 3 instrument" ON)
if(FMVST_BUILD_VST3)
  if(NOT WIN32)
    message(FATAL_ERROR "FMVST_BUILD_VST3 is supported on Windows only.")
  endif()

  include(FetchContent)
  set(SMTG_ENABLE_VST3_PLUGIN_EXAMPLES OFF CACHE BOOL "" FORCE)
  set(SMTG_ENABLE_VST3_HOSTING_EXAMPLES OFF CACHE BOOL "" FORCE)
  set(SMTG_ENABLE_VSTGUI_SUPPORT OFF CACHE BOOL "" FORCE)
  set(SMTG_CREATE_PLUGIN_LINK OFF CACHE BOOL "" FORCE)
  set(SMTG_RUN_VST_VALIDATOR OFF CACHE BOOL "" FORCE)
  set(SMTG_CREATE_MODULE_INFO OFF CACHE BOOL "" FORCE)

  FetchContent_Declare(vst3sdk
    GIT_REPOSITORY https://github.com/steinbergmedia/vst3sdk.git
    GIT_TAG 3cdf9ca5d1f5b1b21e0a86832aa4abe55607bd96
    GIT_SUBMODULES base cmake pluginterfaces public.sdk
    GIT_SUBMODULES_RECURSE TRUE
    GIT_PROGRESS TRUE
  )
  FetchContent_MakeAvailable(vst3sdk)

  smtg_add_vst3plugin(pure_piano
    PACKAGE_NAME "PURE PIANO"
    SOURCES_LIST
      "${vst3sdk_SOURCE_DIR}/public.sdk/source/vst/vstsinglecomponenteffect.cpp"
      "${CMAKE_CURRENT_SOURCE_DIR}/vst3/pure_piano.cpp"
  )
  target_include_directories(pure_piano PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${FMVST_GENERATED_DATA_DIR}"
  )
  target_compile_features(pure_piano PRIVATE cxx_std_17)
  target_compile_definitions(pure_piano PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
  target_link_libraries(pure_piano PRIVATE sdk fmvst_simd comctl32 comdlg32 shell32 ole32 uuid user32 gdi32)
  if(MSVC)
    target_compile_options(pure_piano PRIVATE /O2)
  endif()
endif()

if(BUILD_TESTING)
  add_executable(piano_engine_tests tests/engine_smoke.cpp)
  target_include_directories(piano_engine_tests PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${FMVST_GENERATED_DATA_DIR}"
  )
  target_compile_definitions(piano_engine_tests PRIVATE FMVST_ENABLE_TEST_HOOKS=1)
  target_link_libraries(piano_engine_tests PRIVATE fmvst_simd)
  if(MSVC)
    # Engine regression tests keep several large measured-model snapshots and
    # voice instances alive in one test scope. Reserve sufficient stack for the
    # Windows test harness; production plug-in/audio-thread stack is unchanged.
    target_link_options(piano_engine_tests PRIVATE "/STACK:8388608")
  endif()
  add_test(NAME piano_engine_smoke COMMAND piano_engine_tests)

  add_executable(piano_preset_tests tests/preset_smoke.cpp)
  target_include_directories(piano_preset_tests PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${FMVST_GENERATED_DATA_DIR}"
  )
  target_link_libraries(piano_preset_tests PRIVATE fmvst_simd)
  add_test(NAME piano_preset_smoke COMMAND piano_preset_tests)

  add_executable(piano_simd_tests tests/simd_smoke.cpp)
  target_include_directories(piano_simd_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
  target_link_libraries(piano_simd_tests PRIVATE fmvst_simd)
  add_test(NAME piano_simd_smoke COMMAND piano_simd_tests)

  add_executable(piano_dsp_benchmark tests/dsp_benchmark.cpp)
  target_include_directories(piano_dsp_benchmark PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${FMVST_GENERATED_DATA_DIR}"
  )
  target_link_libraries(piano_dsp_benchmark PRIVATE fmvst_simd)

  add_executable(piano_effects_tests tests/effects_smoke.cpp)
  target_include_directories(piano_effects_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
  add_test(NAME piano_effects_smoke COMMAND piano_effects_tests)

  if(WIN32)
    add_executable(piano_measurement_audio_tests
      tests/measurement_audio_file_smoke.cpp
    )
    target_include_directories(piano_measurement_audio_tests PRIVATE
      "${FMVST_GENERATED_DATA_DIR}"
    )
    target_link_libraries(piano_measurement_audio_tests PRIVATE
      fmvst_measurement_audio
    )
    if(MSVC)
      # The acoustic-analysis smoke path exercises the same large partial
      # trajectory work arrays as the native measurement worker.
      target_link_options(piano_measurement_audio_tests PRIVATE "/STACK:8388608")
    endif()
    add_test(NAME piano_measurement_audio_smoke
      COMMAND piano_measurement_audio_tests
    )

    add_executable(piano_measurement_profiles_tests
      tests/measurement_profiles_smoke.cpp
    )
    target_link_libraries(piano_measurement_profiles_tests PRIVATE
      fmvst_measurement_audio
    )
    add_test(NAME piano_measurement_profiles_smoke
      COMMAND piano_measurement_profiles_tests
    )

    add_executable(piano_measurement_acoustic_tests
      tests/measurement_acoustic_smoke.cpp
    )
    target_link_libraries(piano_measurement_acoustic_tests PRIVATE
      fmvst_measurement_audio
    )
    add_test(NAME piano_measurement_acoustic_smoke
      COMMAND piano_measurement_acoustic_tests
    )

    add_executable(piano_measurement_manifest_tests
      tests/measurement_manifest_smoke.cpp
    )
    target_link_libraries(piano_measurement_manifest_tests PRIVATE
      fmvst_measurement_audio
    )
    add_test(NAME piano_measurement_manifest_smoke
      COMMAND piano_measurement_manifest_tests
    )

    add_executable(piano_measurement_sfz_tests
      tests/measurement_sfz_smoke.cpp
    )
    target_link_libraries(piano_measurement_sfz_tests PRIVATE
      fmvst_measurement_audio
    )
    add_test(NAME piano_measurement_sfz_smoke
      COMMAND piano_measurement_sfz_tests
    )

    add_executable(piano_measurement_kontakt_tests
      tests/measurement_kontakt_smoke.cpp
    )
    target_include_directories(piano_measurement_kontakt_tests PRIVATE
      "${CMAKE_CURRENT_SOURCE_DIR}"
    )
    target_link_libraries(piano_measurement_kontakt_tests PRIVATE
      fmvst_measurement_audio
    )
    add_test(NAME piano_measurement_kontakt_smoke
      COMMAND piano_measurement_kontakt_tests
    )

    add_executable(piano_measurement_cli_e2e
      tests/measurement_cli_e2e.cpp
    )
    target_include_directories(piano_measurement_cli_e2e PRIVATE
      "${CMAKE_CURRENT_SOURCE_DIR}"
      "${FMVST_GENERATED_DATA_DIR}"
    )
    add_dependencies(piano_measurement_cli_e2e pure_piano_measurement_cli)
    if(MSVC)
      # The E2E verifier reads the large native preset and playback-bank
      # structures on its own stack, independently of the CLI worker process.
      target_link_options(piano_measurement_cli_e2e PRIVATE "/STACK:8388608")
    endif()
    add_test(NAME piano_measurement_cli_e2e
      COMMAND piano_measurement_cli_e2e
        "$<TARGET_FILE:pure_piano_measurement_cli>"
    )
    set_tests_properties(piano_measurement_cli_e2e PROPERTIES TIMEOUT 150)

  endif()

  add_executable(piano_parametric_acoustics_tests tests/parametric_acoustics_smoke.cpp)
  target_include_directories(piano_parametric_acoustics_tests PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${FMVST_GENERATED_DATA_DIR}"
  )
  add_test(NAME piano_parametric_acoustics_smoke COMMAND piano_parametric_acoustics_tests)

  add_executable(piano_kontakt_playback_tests tests/kontakt_playback_smoke.cpp)
  target_include_directories(piano_kontakt_playback_tests PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}")
  add_test(NAME piano_kontakt_playback_smoke COMMAND piano_kontakt_playback_tests)

  # Compile the same dispatcher without AVX2 objects to exercise the portable
  # SSE2/NEON fallback even on CI hosts that support AVX2/FMA3.
  add_library(fmvst_simd_fallback STATIC
    "${CMAKE_CURRENT_SOURCE_DIR}/src/dsp/SimdDispatch.cpp"
  )
  target_compile_features(fmvst_simd_fallback PUBLIC cxx_std_17)
  add_executable(piano_simd_fallback_tests tests/simd_smoke.cpp)
  target_include_directories(piano_simd_fallback_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
  target_compile_definitions(piano_simd_fallback_tests PRIVATE FMVST_EXPECT_SIMD_FALLBACK=1)
  target_link_libraries(piano_simd_fallback_tests PRIVATE fmvst_simd_fallback)
  add_test(NAME piano_simd_fallback_smoke COMMAND piano_simd_fallback_tests)

  add_executable(piano_engine_fallback_tests tests/engine_smoke.cpp)
  target_include_directories(piano_engine_fallback_tests PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${FMVST_GENERATED_DATA_DIR}"
  )
  target_compile_definitions(piano_engine_fallback_tests PRIVATE FMVST_ENABLE_TEST_HOOKS=1)
  target_link_libraries(piano_engine_fallback_tests PRIVATE fmvst_simd_fallback)
  if(MSVC)
    target_link_options(piano_engine_fallback_tests PRIVATE "/STACK:8388608")
  endif()
  add_test(NAME piano_engine_fallback COMMAND piano_engine_fallback_tests)
endif()
