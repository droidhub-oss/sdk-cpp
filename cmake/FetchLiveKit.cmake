# Downloads LiveKit's prebuilt C++ SDK for this platform and points LiveKit_DIR at it.
# Prebuilt: macOS arm64/x64, Ubuntu 22.04/24.04 x64/arm64 (Raspberry Pi OS 64-bit and
# Jetson use the arm64 build), Windows x64.

function(droidhub_fetch_livekit version)
  string(TOLOWER "${CMAKE_SYSTEM_PROCESSOR}" arch)
  if(arch MATCHES "^(arm64|aarch64)$")
    set(arch "arm64")
  elseif(arch MATCHES "^(x86_64|amd64)$")
    set(arch "x64")
  else()
    message(FATAL_ERROR "LiveKit has no prebuilt C++ SDK for ${CMAKE_SYSTEM_PROCESSOR}. Build it from source and set CMAKE_PREFIX_PATH.")
  endif()

  set(ext "tar.gz")
  if(APPLE)
    set(platform "macos-${arch}")
  elseif(WIN32)
    set(platform "windows-${arch}")
    set(ext "zip")
  elseif(UNIX)
    # 22.04's build runs on newer glibc too (24.04, Debian 12, Raspberry Pi OS); 24.04 gets its own.
    set(ubuntu "22.04")
    if(EXISTS "/etc/os-release")
      file(STRINGS "/etc/os-release" version_line REGEX "^VERSION_ID=")
      if(version_line MATCHES "24\\.04")
        set(ubuntu "24.04")
      endif()
    endif()
    set(platform "ubuntu-${ubuntu}-${arch}")
  endif()

  set(url "https://github.com/livekit/client-sdk-cpp/releases/download/v${version}/livekit-sdk-${platform}-${version}.${ext}")
  message(STATUS "DroidHub: using LiveKit's C++ SDK ${version} for ${platform}")
  FetchContent_Declare(livekit_sdk URL "${url}" DOWNLOAD_EXTRACT_TIMESTAMP TRUE SOURCE_SUBDIR do-not-build)
  FetchContent_MakeAvailable(livekit_sdk)
  set(LiveKit_DIR "${livekit_sdk_SOURCE_DIR}/lib/cmake/LiveKit" CACHE PATH "LiveKit's CMake package" FORCE)
endfunction()
