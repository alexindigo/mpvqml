cmake_minimum_required(VERSION 3.16)
project(mpvqml VERSION 0.3.2 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Baseline dependencies
if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
    message(FATAL_ERROR "mpvqml requires Linux descriptor paths and ELF loader semantics")
endif()
find_package(Qt6 6.5 REQUIRED COMPONENTS Core Gui Qml Quick OpenGL)
qt_policy(SET QTP0001 NEW)

find_package(PkgConfig REQUIRED)
pkg_check_modules(MPVQML_MPV REQUIRED IMPORTED_TARGET mpv)

include(CheckCXXSourceCompiles)
include(CMakePushCheckState)
cmake_push_check_state(RESET)
set(CMAKE_REQUIRED_LIBRARIES PkgConfig::MPVQML_MPV)
check_cxx_source_compiles([=[
    #include <mpv/render.h>
    int main() {
        mpv_render_context *context = nullptr;
        char api[] = MPV_RENDER_API_TYPE_SW;
        mpv_render_param params[] = {{MPV_RENDER_PARAM_API_TYPE, api}, {MPV_RENDER_PARAM_SW_SIZE, nullptr},
            {MPV_RENDER_PARAM_SW_FORMAT, nullptr}, {MPV_RENDER_PARAM_SW_STRIDE, nullptr},
            {MPV_RENDER_PARAM_SW_POINTER, nullptr}, {MPV_RENDER_PARAM_INVALID, nullptr}};
        int result = mpv_render_context_create(&context, nullptr, params);
        return result < 0 ? result : mpv_render_context_render(context, params);
    }
]=] MPVQML_HAS_MPV_SOFTWARE_RENDER_API)
cmake_pop_check_state()
if(NOT MPVQML_HAS_MPV_SOFTWARE_RENDER_API)
    message(FATAL_ERROR "libmpv headers and library must provide the software-memory render API")
endif()

include(GNUInstallDirs)
include(CMakePackageConfigHelpers)
include(GenerateExportHeader)

set(capture_wire capture/wire.cpp capture/wire.h capture/capture-wire.cpp capture/capture-wire.h)
add_executable(mpvqml-capture capture/main.cpp ${capture_wire})
target_link_libraries(mpvqml-capture PRIVATE Qt6::Core Qt6::Gui PkgConfig::MPVQML_MPV)
file(RELATIVE_PATH capture_from_lib "${CMAKE_INSTALL_FULL_LIBDIR}" "${CMAKE_INSTALL_FULL_LIBEXECDIR}/mpvqml-capture")

function(add_mpvqml_module target import_root)
    qt_add_qml_module(${target}
        URI MpvQml
        VERSION 1.0
        OUTPUT_DIRECTORY ${import_root}/MpvQml
        SOURCES
            mpvplayer.cpp
            mpvplayer.h
            mpvcontroller_adapter.cpp
            mpvcontroller_adapter.h
            mpvcontroller_iface.h
            mpvlogclient.cpp
            mpvlogclient.h
            mpvhookmanager.cpp
            mpvhookmanager.h
            mpvcontroller.cpp
            mpvcontroller_p.h
            mpveventclient_p.h
            mpvmediaeffect_p.h
            mpvbackendcore.cpp
            mpvbackendcore_p.h
            mpvrenderbridge.cpp
            mpvrenderbridge_p.h
            mpvrenderer.cpp
            mpvrenderer_p.h
            mpvframecapture.cpp
            mpvframecapture.h
            capture/helper.cpp capture/helper.h capture/pool.cpp capture/pool.h ${capture_wire}
    )

    target_include_directories(${target} PUBLIC "$<BUILD_INTERFACE:${CMAKE_CURRENT_BINARY_DIR}>")
    target_compile_definitions(${target} PRIVATE
        MPV_CAPTURE_FROM_LIB="${capture_from_lib}"
        MPV_CAPTURE_BUILD_LIB="$<TARGET_FILE:${target}>"
        MPV_CAPTURE_BUILD_EXECUTABLE="$<TARGET_FILE:mpvqml-capture>")
    add_dependencies(${target} mpvqml-capture)

    target_link_libraries(${target} PUBLIC
        Qt6::Core
        Qt6::Quick
        Qt6::Gui
        PkgConfig::MPVQML_MPV
        PRIVATE
        Qt6::OpenGL
        ${CMAKE_DL_LIBS}
    )
endfunction()

# ==================== PRODUCTION QML MODULE ====================
add_mpvqml_module(mpvqml "${CMAKE_CURRENT_BINARY_DIR}")
set_target_properties(mpvqml PROPERTIES
    VERSION ${PROJECT_VERSION}
    SOVERSION 0.3
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN YES
)
generate_export_header(mpvqml STATIC_DEFINE MPVQML_WHITEBOX)
# Qt and libstdc++ can give their own template instantiations default
# visibility even under -fvisibility=hidden. Limit the final ELF export set.
set(mpvqml_export_map "${CMAKE_CURRENT_SOURCE_DIR}/cmake/mpvqml.map")
target_link_options(mpvqml PRIVATE "LINKER:--version-script=${mpvqml_export_map}")
set_property(TARGET mpvqml APPEND PROPERTY LINK_DEPENDS "${mpvqml_export_map}")

# ==================== INSTALL TARGETS ====================
install(TARGETS mpvqml
    EXPORT mpvqmlTargets
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
    INCLUDES DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
)
install(TARGETS mpvqml-capture RUNTIME DESTINATION ${CMAKE_INSTALL_LIBEXECDIR})

# The module plugin and backing library share the chosen prefix.
set_target_properties(mpvqmlplugin PROPERTIES INSTALL_RPATH "$ORIGIN/../../..")
install(TARGETS mpvqmlplugin
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}/qt6/qml/MpvQml
    RUNTIME DESTINATION ${CMAKE_INSTALL_LIBDIR}/qt6/qml/MpvQml
)
install(FILES
    ${CMAKE_CURRENT_BINARY_DIR}/MpvQml/qmldir
    ${CMAKE_CURRENT_BINARY_DIR}/MpvQml/mpvqml.qmltypes
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/qt6/qml/MpvQml
)

install(FILES
    mpvplayer.h
    mpvcontroller_iface.h
    ${CMAKE_CURRENT_BINARY_DIR}/mpvqml_export.h
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/mpvqml
)

set(mpvqml_cmake_dir ${CMAKE_INSTALL_LIBDIR}/cmake/mpvqml)
configure_package_config_file(cmake/mpvqmlConfig.cmake.in
    ${CMAKE_CURRENT_BINARY_DIR}/mpvqmlConfig.cmake INSTALL_DESTINATION ${mpvqml_cmake_dir})
write_basic_package_version_file(${CMAKE_CURRENT_BINARY_DIR}/mpvqmlConfigVersion.cmake
    VERSION ${PROJECT_VERSION} COMPATIBILITY SameMinorVersion)
install(EXPORT mpvqmlTargets NAMESPACE mpvqml:: DESTINATION ${mpvqml_cmake_dir})
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/mpvqmlConfig.cmake
              ${CMAKE_CURRENT_BINARY_DIR}/mpvqmlConfigVersion.cmake
        DESTINATION ${mpvqml_cmake_dir})

install(FILES UPSTREAM.md LICENSE LICENSES/LGPL-3.0-only.txt
    DESTINATION ${CMAKE_INSTALL_DATADIR}/mpvqml/licenses
)
install(FILES CMakeLists.txt README.md API.md Architecture.md FeatureMapping.md UPSTREAM.md LICENSE
    mpvplayer.cpp mpvplayer.h mpvcontroller_iface.h
    mpvcontroller_adapter.cpp mpvcontroller_adapter.h
    mpvlogclient.cpp mpvlogclient.h mpvhookmanager.cpp mpvhookmanager.h
    mpvcontroller.cpp mpvcontroller_p.h mpvrenderbridge.cpp mpvrenderbridge_p.h
    mpvmediaeffect_p.h mpveventclient_p.h
    mpvbackendcore.cpp mpvbackendcore_p.h
    mpvrenderer.cpp mpvrenderer_p.h
    mpvframecapture.cpp mpvframecapture.h
    DESTINATION ${CMAKE_INSTALL_DATADIR}/mpvqml/source
)
install(FILES cmake/mpvqmlConfig.cmake.in cmake/mpvqml.map DESTINATION ${CMAKE_INSTALL_DATADIR}/mpvqml/source/cmake)
install(FILES capture/main.cpp capture/helper.cpp capture/helper.h capture/pool.cpp capture/pool.h ${capture_wire}
    DESTINATION ${CMAKE_INSTALL_DATADIR}/mpvqml/source/capture)
install(FILES LICENSES/LGPL-3.0-only.txt
    DESTINATION ${CMAKE_INSTALL_DATADIR}/mpvqml/source/LICENSES
)

# ==================== AUTOMATED TESTING TARGETS ====================
option(BUILD_TEST_MODE "Build and register the native and QML regressions" OFF)

if(BUILD_TEST_MODE)
  find_package(Qt6 REQUIRED COMPONENTS Test Network QmlTools)
  find_package(Python3 REQUIRED COMPONENTS Interpreter)
  enable_language(C)

  # White-box tests need private symbols and a real DSO for module ownership.
  # Give them a separate, non-installed module from the same sources. Never
  # load it into a process using the production module.
  set(whitebox_root "${CMAKE_CURRENT_BINARY_DIR}/whitebox")
  add_mpvqml_module(mpvqml_whitebox "${whitebox_root}")
  set_target_properties(mpvqml_whitebox PROPERTIES
      CXX_VISIBILITY_PRESET default VISIBILITY_INLINES_HIDDEN NO)
  target_compile_definitions(mpvqml_whitebox PUBLIC MPVQML_WHITEBOX)

  # Filesystem ownership for the QML suite stays in a test-only module.
  qt_add_qml_module(mpvqml_test_support
      URI MpvQml.TestSupport
      VERSION 1.0
      OUTPUT_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/MpvQml/TestSupport
      SOURCES tests/temporary_directory.h tests/test_window.h
  )
  target_include_directories(mpvqml_test_support PRIVATE tests)
  target_link_libraries(mpvqml_test_support PRIVATE Qt6::Core Qt6::Qml Qt6::Quick)

  add_executable(mpvqml_cpp_tests
        tests/test_mpvplayer.cpp
        tests/mock_mpvcontroller.cpp
    )

  target_include_directories(mpvqml_cpp_tests PRIVATE .)
  target_link_libraries(mpvqml_cpp_tests PRIVATE
        mpvqml_whitebox
        Qt6::Core
        Qt6::Quick
        Qt6::Test
    )

  enable_testing()
  add_test(NAME mpvqml_cpp_tests COMMAND mpvqml_cpp_tests)

  add_executable(mpvqml_frame_tests tests/test_frame.cpp)
  target_link_libraries(mpvqml_frame_tests PRIVATE Qt6::Core Qt6::Gui Qt6::Qml Qt6::Test)
  target_compile_definitions(mpvqml_frame_tests PRIVATE
      TEST_IMPORT_PATH="${CMAKE_CURRENT_BINARY_DIR}"
      TEST_ASSET_PATH="${CMAKE_CURRENT_SOURCE_DIR}/tests/assets")
  add_dependencies(mpvqml_frame_tests mpvqmlplugin)
  add_test(NAME mpvqml_frame_tests COMMAND mpvqml_frame_tests)

  foreach(test_name IN ITEMS controller retirement renderer facade helpers)
    add_executable(mpvqml_${test_name}_tests tests/test_${test_name}.cpp)
    target_include_directories(mpvqml_${test_name}_tests PRIVATE .)
    target_link_libraries(mpvqml_${test_name}_tests PRIVATE mpvqml_whitebox Qt6::Core Qt6::Test)
    add_test(NAME mpvqml_${test_name}_tests COMMAND mpvqml_${test_name}_tests)
  endforeach()
  target_link_libraries(mpvqml_renderer_tests PRIVATE Qt6::Gui Qt6::Quick Qt6::OpenGL)
  target_link_libraries(mpvqml_facade_tests PRIVATE Qt6::Gui Qt6::Quick Qt6::Network)
  target_sources(mpvqml_facade_tests PRIVATE tests/mock_mpvcontroller.cpp tests/mock_mpvcontroller.h)
  target_compile_definitions(mpvqml_facade_tests PRIVATE
      MPVQML_EXAMPLES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/examples"
      MPVQML_WHITEBOX_IMPORT_PATH="${whitebox_root}")
  add_dependencies(mpvqml_facade_tests mpvqml_whiteboxplugin)
  target_link_libraries(mpvqml_helpers_tests PRIVATE Qt6::Gui Qt6::Quick)
  target_compile_definitions(mpvqml_helpers_tests PRIVATE
      MPVQML_HELPER_VIDEO="${CMAKE_CURRENT_SOURCE_DIR}/tests/assets/test_one_video.mp4"
      MPVQML_HELPER_AUDIO="${CMAKE_CURRENT_SOURCE_DIR}/tests/assets/test_audio1.mp3")
  target_compile_definitions(mpvqml_renderer_tests PRIVATE
      MPVQML_TEST_VIDEO="${CMAKE_CURRENT_SOURCE_DIR}/tests/assets/test_one_video.mp4"
      MPVQML_TEST_RED_VIDEO="${CMAKE_CURRENT_SOURCE_DIR}/tests/assets/test_two_video.mp4")

  add_library(mpvqml_test_faults SHARED tests/faults.c)
  set_target_properties(mpvqml_test_faults PROPERTIES AUTOMOC OFF C_STANDARD 11 C_STANDARD_REQUIRED ON)
  target_include_directories(mpvqml_test_faults PRIVATE ${MPVQML_MPV_INCLUDE_DIRS})
  target_link_libraries(mpvqml_test_faults PRIVATE ${CMAKE_DL_LIBS} pthread)
  add_executable(mpvqml_crash_tests tests/test_crash_lifecycle.cpp)
  target_include_directories(mpvqml_crash_tests PRIVATE .)
  target_link_libraries(mpvqml_crash_tests PRIVATE mpvqml_whitebox Qt6::Core Qt6::Test ${CMAKE_DL_LIBS})
  target_compile_definitions(mpvqml_crash_tests PRIVATE MPVQML_FAULT_LIBRARY="$<TARGET_FILE:mpvqml_test_faults>")
  target_compile_definitions(mpvqml_crash_tests PRIVATE
      MPVQML_CRASH_VIDEO="${CMAKE_CURRENT_SOURCE_DIR}/tests/assets/test_one_video.mp4"
      MPVQML_TEST_ASSETS="${CMAKE_CURRENT_SOURCE_DIR}/tests/assets"
      MPVQML_CRASH_SEEK_VIDEO="${CMAKE_CURRENT_SOURCE_DIR}/tests/assets/test_frame_seek.webm")
  add_library(mpvqml_test_unload_consumer SHARED tests/unload-consumer.cpp)
  set_target_properties(mpvqml_test_unload_consumer PROPERTIES AUTOMOC OFF)
  target_compile_options(mpvqml_test_unload_consumer PRIVATE -fno-gnu-unique)
  # This disposable consumer must not supply inline C++ helpers to the pinned
  # product DSO, or a reverse relocation dependency would keep it mapped.
  target_link_options(mpvqml_test_unload_consumer PRIVATE
      "LINKER:--version-script=${CMAKE_CURRENT_SOURCE_DIR}/tests/unload-consumer.map")
  set_property(TARGET mpvqml_test_unload_consumer APPEND PROPERTY LINK_DEPENDS
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/unload-consumer.map")
  target_include_directories(mpvqml_test_unload_consumer PRIVATE .)
  target_link_libraries(mpvqml_test_unload_consumer PRIVATE mpvqml_whitebox Qt6::Core)
  add_executable(mpvqml_unload_tests tests/test_unload.cpp)
  set_target_properties(mpvqml_unload_tests PROPERTIES AUTOMOC OFF)
  target_link_libraries(mpvqml_unload_tests PRIVATE Qt6::Core Qt6::Test ${CMAKE_DL_LIBS})
  target_compile_definitions(mpvqml_unload_tests PRIVATE MPVQML_UNLOAD_CONSUMER="$<TARGET_FILE:mpvqml_test_unload_consumer>")
  target_compile_definitions(mpvqml_crash_tests PRIVATE MPVQML_UNLOAD_EXECUTABLE="$<TARGET_FILE:mpvqml_unload_tests>")
  add_dependencies(mpvqml_unload_tests mpvqml_test_unload_consumer)
  add_dependencies(mpvqml_crash_tests mpvqml_test_faults mpvqml_unload_tests)
  add_test(NAME mpvqml_crash_tests COMMAND mpvqml_crash_tests)

  # libmpv scaler-LUT upload guard: GL unit checks plus an explicitly preloaded
  # child whose LUT padding is deterministically NaN (see tests/lutpoison.c).
  add_library(mpvqml_test_lutpoison SHARED tests/lutpoison.c)
  set_target_properties(mpvqml_test_lutpoison PROPERTIES AUTOMOC OFF C_STANDARD 11 C_STANDARD_REQUIRED ON)
  add_executable(mpvqml_lut_guard_tests tests/test_lut_guard.cpp)
  target_include_directories(mpvqml_lut_guard_tests PRIVATE .)
  target_link_libraries(mpvqml_lut_guard_tests PRIVATE mpvqml_whitebox Qt6::Core Qt6::Gui Qt6::Quick Qt6::OpenGL
      Qt6::Test ${CMAKE_DL_LIBS})
  target_compile_definitions(mpvqml_lut_guard_tests PRIVATE
      MPVQML_TEST_VIDEO="${CMAKE_CURRENT_SOURCE_DIR}/tests/assets/test_one_video.mp4"
      MPVQML_LUT_POISON_LIBRARY="$<TARGET_FILE:mpvqml_test_lutpoison>")
  add_dependencies(mpvqml_lut_guard_tests mpvqml_test_lutpoison)
  add_test(NAME mpvqml_lut_guard_tests COMMAND mpvqml_lut_guard_tests)

  add_test(NAME mpvqml_qml_tests COMMAND Qt6::qmltestrunner -import "${CMAKE_CURRENT_BINARY_DIR}"
      -input "${CMAKE_CURRENT_SOURCE_DIR}/tests/TestPlan.qml")
  add_test(NAME mpvqml_installed_tests COMMAND Python3::Interpreter -B
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/install-convergence.py" --build "${CMAKE_CURRENT_BINARY_DIR}" --config "$<CONFIG>")
  set_tests_properties(mpvqml_installed_tests PROPERTIES LABELS installed RUN_SERIAL TRUE)
  set_tests_properties(mpvqml_frame_tests mpvqml_controller_tests mpvqml_retirement_tests PROPERTIES LABELS headless)
  set_tests_properties(mpvqml_cpp_tests PROPERTIES LABELS "native;mock")
  set_tests_properties(mpvqml_renderer_tests mpvqml_crash_tests mpvqml_lut_guard_tests PROPERTIES LABELS "native;gl")
  set_tests_properties(mpvqml_facade_tests mpvqml_helpers_tests PROPERTIES LABELS native)
  set_tests_properties(mpvqml_qml_tests PROPERTIES LABELS "native;qml;gl")
  get_property(mpvqml_tests DIRECTORY PROPERTY TESTS)
  set_tests_properties(${mpvqml_tests} PROPERTIES FAIL_REGULAR_EXPRESSION "SKIP[ ]+:")
endif()

# ==================== THE INSTRUMENTATION MATRIX ====================
option(ENABLE_COVERAGE "Instrument targets for code coverage collection" OFF)

if(ENABLE_COVERAGE)
  message(STATUS "Enabling code coverage flags")

  # 1. Profile the QML module shared library
  target_compile_options(mpvqml PRIVATE --coverage -fprofile-abs-path)
  target_link_options(mpvqml PRIVATE --coverage -fprofile-abs-path)

  foreach(target IN ITEMS mpvqml_whitebox mpvqml_cpp_tests)
    if(TARGET ${target})
      target_compile_options(${target} PRIVATE --coverage -fprofile-abs-path)
      target_link_options(${target} PRIVATE --coverage -fprofile-abs-path)
    endif()
  endforeach()
endif()
