cmake_minimum_required(VERSION 3.20)
project(DroidHub VERSION 0.2.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(CMAKE_SOURCE_DIR STREQUAL PROJECT_SOURCE_DIR)
  set(DROIDHUB_TOP_LEVEL ON)
else()
  set(DROIDHUB_TOP_LEVEL OFF)
endif()

option(DROIDHUB_BUILD_TESTS "Build the unit tests" ${DROIDHUB_TOP_LEVEL})
option(DROIDHUB_BUILD_EXAMPLES "Build the examples" ${DROIDHUB_TOP_LEVEL})
option(DROIDHUB_FETCH_LIVEKIT "Download LiveKit's prebuilt C++ SDK when find_package(LiveKit) doesn't find one" ON)
set(DROIDHUB_LIVEKIT_VERSION "1.15.0" CACHE STRING "LiveKit C++ SDK version to download")

# What FetchContent unpacks is dated when it's unpacked. (DOWNLOAD_EXTRACT_TIMESTAMP
# says the same per download, but CMake before 3.24 refuses it.)
if(POLICY CMP0135)
  cmake_policy(SET CMP0135 NEW)
endif()
include(FetchContent)

# ---------------------------------------------------------------- dependencies

find_package(nlohmann_json 3.11 QUIET)
if(NOT nlohmann_json_FOUND)
  FetchContent_Declare(nlohmann_json
    URL https://github.com/nlohmann/json/releases/download/v3.12.0/json.tar.xz)
  set(JSON_Install ON CACHE BOOL "" FORCE)
  FetchContent_MakeAvailable(nlohmann_json)
endif()

find_package(CURL 7.68 REQUIRED)

find_package(LiveKit CONFIG QUIET)
if(NOT LiveKit_FOUND)
  if(NOT DROIDHUB_FETCH_LIVEKIT)
    message(FATAL_ERROR "LiveKit's C++ SDK wasn't found. Point CMAKE_PREFIX_PATH at it, or turn DROIDHUB_FETCH_LIVEKIT on.")
  endif()
  include(cmake/FetchLiveKit.cmake)
  droidhub_fetch_livekit(${DROIDHUB_LIVEKIT_VERSION})
  find_package(LiveKit CONFIG REQUIRED)
endif()
# A LiveKit this build downloaded (now or on an earlier configure) is installed along with DroidHub.
get_filename_component(_livekit_root "${LiveKit_DIR}/../../.." ABSOLUTE)
string(FIND "${_livekit_root}" "${CMAKE_BINARY_DIR}/" _in_build)
if(_in_build EQUAL 0)
  set(DROIDHUB_LIVEKIT_ROOT "${_livekit_root}")
endif()

# --------------------------------------------------------------------- library

# Everything but video and audio: no LiveKit, so the unit tests build without it.
set(DROIDHUB_BASE_SOURCES
  src/client.cpp
  src/connection.cpp
  src/core.cpp
  src/encoding.cpp
  src/failsafe.cpp
  src/http.cpp
  src/link.cpp
  src/media_plan.cpp
  src/room.cpp
  src/types.cpp
  src/websocket.cpp)

add_library(droidhub ${DROIDHUB_BASE_SOURCES} src/livekit_transport.cpp)
add_library(DroidHub::droidhub ALIAS droidhub)
target_compile_features(droidhub PUBLIC cxx_std_17)  # the headers need it, so apps get it too
target_include_directories(droidhub
  PUBLIC $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include> $<INSTALL_INTERFACE:include>
  PRIVATE src)
target_link_libraries(droidhub
  PUBLIC nlohmann_json::nlohmann_json
  PRIVATE CURL::libcurl LiveKit::livekit)
find_package(Threads REQUIRED)
target_link_libraries(droidhub PUBLIC Threads::Threads)
set_target_properties(droidhub PROPERTIES VERSION ${PROJECT_VERSION} SOVERSION 0)
# A shared libdroidhub finds LiveKit's libraries beside it once installed.
if(APPLE)
  set_target_properties(droidhub PROPERTIES INSTALL_RPATH "@loader_path")
else()
  set_target_properties(droidhub PROPERTIES INSTALL_RPATH "$ORIGIN")
endif()

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(droidhub PRIVATE -Wall -Wextra)
endif()

# ------------------------------------------------------------------ examples

if(DROIDHUB_BUILD_EXAMPLES)
  foreach(example rover camera)
    add_executable(${example} examples/${example}.cpp)
    target_link_libraries(${example} PRIVATE DroidHub::droidhub)
  endforeach()
endif()

# --------------------------------------------------------------------- tests

if(DROIDHUB_BUILD_TESTS)
  enable_testing()
  FetchContent_Declare(doctest
    URL https://github.com/doctest/doctest/archive/refs/tags/v2.4.12.tar.gz
    SOURCE_SUBDIR do-not-build)
  FetchContent_MakeAvailable(doctest)
  add_executable(droidhub_tests tests/test_main.cpp tests/link_test.cpp ${DROIDHUB_BASE_SOURCES})
  target_include_directories(droidhub_tests PRIVATE include src tests ${doctest_SOURCE_DIR})
  target_link_libraries(droidhub_tests PRIVATE nlohmann_json::nlohmann_json CURL::libcurl Threads::Threads)
  add_test(NAME droidhub_tests COMMAND droidhub_tests)
  # The device side of the end-to-end test against a real server (tests/e2e.py).
  add_executable(droidhub_e2e_device tests/e2e_device.cpp)
  target_link_libraries(droidhub_e2e_device PRIVATE DroidHub::droidhub)
  # Encoded video and sound through a local media server (tests/media.py).
  add_executable(droidhub_media_test tests/media_test.cpp)
  target_include_directories(droidhub_media_test PRIVATE src)  # media_probe.h
  target_link_libraries(droidhub_media_test PRIVATE DroidHub::droidhub LiveKit::livekit)
endif()

# ------------------------------------------------------------------- install

include(GNUInstallDirs)
include(CMakePackageConfigHelpers)
install(TARGETS droidhub EXPORT DroidHubTargets
  LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
  ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
  RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(DIRECTORY include/droidhub DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
if(DROIDHUB_LIVEKIT_ROOT)
  # The LiveKit SDK this build downloaded: its libraries, headers and CMake package.
  install(DIRECTORY ${DROIDHUB_LIVEKIT_ROOT}/lib/ DESTINATION ${CMAKE_INSTALL_LIBDIR} USE_SOURCE_PERMISSIONS)
  install(DIRECTORY ${DROIDHUB_LIVEKIT_ROOT}/include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
endif()
install(EXPORT DroidHubTargets NAMESPACE DroidHub:: DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/DroidHub)
configure_package_config_file(cmake/DroidHubConfig.cmake.in
  ${CMAKE_CURRENT_BINARY_DIR}/DroidHubConfig.cmake
  INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/DroidHub)
write_basic_package_version_file(${CMAKE_CURRENT_BINARY_DIR}/DroidHubConfigVersion.cmake
  COMPATIBILITY SameMinorVersion)
install(FILES
  ${CMAKE_CURRENT_BINARY_DIR}/DroidHubConfig.cmake
  ${CMAKE_CURRENT_BINARY_DIR}/DroidHubConfigVersion.cmake
  DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/DroidHub)
