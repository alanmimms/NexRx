cmake_minimum_required(VERSION 3.20)
project(NexRxApp)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

include(CheckCXXCompilerFlag)
check_cxx_compiler_flag(-Wno-template-body COMPILER_SUPPORTS_WNO_TEMPLATE_BODY)
if(COMPILER_SUPPORTS_WNO_TEMPLATE_BODY)
  add_compile_options($<$<COMPILE_LANGUAGE:CXX>:-Wno-template-body>)
endif()

include(FetchContent)

# tinycbor - lightweight CBOR encoder/decoder
if(NOT TARGET tinycbor)
  if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../test-app/build/_deps/tinycbor-src")
    set(tinycbor_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../test-app/build/_deps/tinycbor-src")
  elseif(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/build/_deps/tinycbor-src")
    set(tinycbor_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/build/_deps/tinycbor-src")
  elseif(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../build/_deps/tinycbor-src")
    set(tinycbor_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../build/_deps/tinycbor-src")
  else()
    FetchContent_Declare(
      tinycbor
      GIT_REPOSITORY https://github.com/intel/tinycbor.git
      GIT_TAG v0.6.0
    )
    FetchContent_GetProperties(tinycbor)
    if(NOT tinycbor_POPULATED)
      FetchContent_MakeAvailable(tinycbor)
    endif()
  endif()

  add_library(tinycbor STATIC
    ${tinycbor_SOURCE_DIR}/src/cborencoder.c
    ${tinycbor_SOURCE_DIR}/src/cborparser.c
    ${tinycbor_SOURCE_DIR}/src/cborerrorstrings.c
    ${tinycbor_SOURCE_DIR}/src/cborvalidation.c
  )
  target_include_directories(tinycbor PUBLIC ${tinycbor_SOURCE_DIR}/src)
endif()

# sol2 is header-only, for Lua bindings
if(NOT TARGET sol2)
  if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../uitest/build/_deps/sol2-src")
    add_library(sol2 INTERFACE)
    add_library(sol2::sol2 ALIAS sol2)
    target_include_directories(sol2 INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/../uitest/build/_deps/sol2-src/include")
  elseif(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/build/_deps/sol2-src")
    add_library(sol2 INTERFACE)
    add_library(sol2::sol2 ALIAS sol2)
    target_include_directories(sol2 INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/build/_deps/sol2-src/include")
  elseif(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../build/_deps/sol2-src")
    add_library(sol2 INTERFACE)
    add_library(sol2::sol2 ALIAS sol2)
    target_include_directories(sol2 INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/../build/_deps/sol2-src/include")
  else()
    FetchContent_Declare(
      sol2
      GIT_REPOSITORY https://github.com/ThePhD/sol2.git
      GIT_TAG v3.3.0
    )
    FetchContent_MakeAvailable(sol2)
  endif()
endif()

# raylib
if(NOT TARGET raylib)
  if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../uitest/build/_deps/raylib-src")
    set(BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
    add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/../uitest/build/_deps/raylib-src" "${CMAKE_CURRENT_BINARY_DIR}/_deps/raylib-build" EXCLUDE_FROM_ALL)
  elseif(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/build/_deps/raylib-src")
    set(BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
    add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/build/_deps/raylib-src" "${CMAKE_CURRENT_BINARY_DIR}/_deps/raylib-build" EXCLUDE_FROM_ALL)
  elseif(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../build/_deps/raylib-src")
    set(BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
    add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/../build/_deps/raylib-src" "${CMAKE_CURRENT_BINARY_DIR}/_deps/raylib-build" EXCLUDE_FROM_ALL)
  else()
    FetchContent_Declare(
      raylib
      GIT_REPOSITORY https://github.com/raysan5/raylib.git
      GIT_TAG 6.0
    )
    set(BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
    FetchContent_MakeAvailable(raylib)
  endif()
endif()

# Lua 5.4 - FetchContent pinned to v5.4.9
if(TARGET lua)
  # Target already defined
elseif(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../uitest/build/_deps/lua-src")
  set(lua_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../uitest/build/_deps/lua-src")
elseif(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../twin/build/_deps/lua-src")
  set(lua_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../twin/build/_deps/lua-src")
elseif(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/build/_deps/lua-src")
  set(lua_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/build/_deps/lua-src")
elseif(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../build/_deps/lua-src")
  set(lua_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../build/_deps/lua-src")
else()
  FetchContent_Declare(
    lua
    GIT_REPOSITORY https://github.com/lua/lua.git
    GIT_TAG v5.4.9
  )
  FetchContent_GetProperties(lua)
  if(NOT lua_POPULATED)
    FetchContent_MakeAvailable(lua)
  endif()
endif()

if(NOT TARGET lua)
  if(EXISTS "${lua_SOURCE_DIR}/onelua.c")
    add_library(lua STATIC ${lua_SOURCE_DIR}/onelua.c)
    target_compile_definitions(lua PRIVATE MAKE_LIB)
  else()
    file(GLOB LUA_SOURCES "${lua_SOURCE_DIR}/*.c")
    list(FILTER LUA_SOURCES EXCLUDE REGEX ".*(lua|luac|ltests)\\.c$")
    add_library(lua STATIC ${LUA_SOURCES})
  endif()
  add_library(lua::lua ALIAS lua)
  set_target_properties(lua PROPERTIES C_STANDARD 99)
  target_include_directories(lua PUBLIC ${lua_SOURCE_DIR})
  if(UNIX AND NOT APPLE)
    target_compile_definitions(lua PRIVATE LUA_USE_LINUX)
    target_link_libraries(lua PUBLIC m dl)
  elseif(APPLE)
    target_compile_definitions(lua PRIVATE LUA_USE_MACOSX)
    target_link_libraries(lua PUBLIC m)
  endif()
endif()

include_directories(src ../twin/src ../common extern)

add_executable(nexrx-app
  src/main.cpp
  src/DSPEngine.cpp
  src/GUIEngine.cpp
  src/AppLuaBridge.cpp
  src/TwinConn.cpp
  src/RawIQRecorder.cpp
  src/TCPControlClient.cpp
  src/UDPStreamClient.cpp
  src/USBDeviceHandle.cpp
  src/USBControlClient.cpp
  src/USBStreamClient.cpp
  src/Socket.cpp
  src/AudioEngine.cpp
  src/BasebandFilter.cpp
  src/FontRenderer.cpp
  src/RiverRenderer.cpp
)

# Find Dependencies
find_package(PkgConfig REQUIRED)
pkg_check_modules(SDL2 sdl2)
pkg_check_modules(LIBUSB REQUIRED libusb-1.0)

# Fallback for SDL2
if(NOT SDL2_FOUND)
  find_package(SDL2 CONFIG REQUIRED)
  set(SDL2_LIBRARIES SDL2::SDL2)
endif()

# OpenGL
find_package(OpenGL REQUIRED)
find_package(Threads REQUIRED)

target_include_directories(nexrx-app PRIVATE 
  ${SDL2_INCLUDE_DIRS}
  ${LIBUSB_INCLUDE_DIRS}
  ${OPENGL_INCLUDE_DIR}
)

target_link_libraries(nexrx-app PRIVATE 
  raylib
  tinycbor
  sol2::sol2
  lua
  ${SDL2_LIBRARIES}
  ${LIBUSB_LIBRARIES}
  ${OPENGL_LIBRARIES}
  Threads::Threads
  pthread
  m
)

# Platform-specific audio libraries for miniaudio
if(APPLE)
  find_library(COREAUDIO_LIBRARY CoreAudio)
  find_library(AUDIOUNIT_LIBRARY AudioUnit)
  find_library(COREFOUNDATION_LIBRARY CoreFoundation)
  target_link_libraries(nexrx-app PRIVATE ${COREAUDIO_LIBRARY} ${AUDIOUNIT_LIBRARY} ${COREFOUNDATION_LIBRARY})
elseif(WIN32)
  target_link_libraries(nexrx-app PRIVATE winmm ws2_32)
else()
  target_link_libraries(nexrx-app PRIVATE dl)
endif()
