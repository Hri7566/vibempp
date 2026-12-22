cmake_minimum_required(VERSION 3.24)
project(vibempp VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()

if(EMSCRIPTEN)  # the browser build (WebAssembly): see cmake/web.cmake
  include(cmake/web.cmake)
  return()
endif()

option(VIBEMPP_SANITIZE "address|undefined|thread (comma separated) or empty" "")
option(VIBEMPP_FUZZ "Build libFuzzer targets (clang only)" OFF)
option(VIBEMPP_NATIVE "Tune for the build machine (-march=native)" OFF)

find_package(SDL3 REQUIRED CONFIG)
find_package(SDL3_ttf REQUIRED CONFIG)
find_package(simdjson REQUIRED CONFIG)
find_package(OpenSSL REQUIRED)
find_package(Threads REQUIRED)
find_package(Catch2 3 CONFIG)
find_library(RTMIDI_LIB rtmidi)

add_compile_options(-Wall -Wextra -Wno-unused-parameter)
if(VIBEMPP_NATIVE)
  add_compile_options(-march=native)
endif()
if(VIBEMPP_SANITIZE)
  add_compile_options(-fsanitize=${VIBEMPP_SANITIZE} -fno-omit-frame-pointer)
  add_link_options(-fsanitize=${VIBEMPP_SANITIZE})
endif()

# ---- core library: everything that does not need a window ----------------
add_library(mppcore STATIC
  src/net/ws_frame.cpp
  src/net/ws_client.cpp
  src/net/url.cpp
  src/proto/parser.cpp
  src/proto/writer.cpp
  src/core/client.cpp
  src/audio/synth.cpp
  src/audio/sf2.cpp
  src/app/chat_format.cpp
  src/app/drawboard.cpp
  src/util/config.cpp
)
target_include_directories(mppcore PUBLIC src)
target_link_libraries(mppcore PUBLIC simdjson::simdjson OpenSSL::SSL OpenSSL::Crypto Threads::Threads)

# ---- the application ------------------------------------------------------
add_executable(vibempp
  src/main.cpp
  src/app/app.cpp
  src/app/text.cpp
  src/app/audio_out.cpp
  src/app/midi_in.cpp
  src/app/oauth_local.cpp
)
target_link_libraries(vibempp PRIVATE mppcore SDL3::SDL3 SDL3_ttf::SDL3_ttf)
target_compile_definitions(vibempp PRIVATE VIBEMPP_VERSION="${PROJECT_VERSION}")
# fontconfig (optional): finds a font for characters none of the bundled ones cover
find_package(PkgConfig QUIET)
if(PkgConfig_FOUND)
  pkg_check_modules(FONTCONFIG QUIET IMPORTED_TARGET fontconfig)
endif()
if(FONTCONFIG_FOUND)
  target_link_libraries(vibempp PRIVATE PkgConfig::FONTCONFIG)
  target_compile_definitions(vibempp PRIVATE VIBEMPP_HAVE_FONTCONFIG=1)
endif()
if(RTMIDI_LIB)
  target_link_libraries(vibempp PRIVATE ${RTMIDI_LIB})
  target_compile_definitions(vibempp PRIVATE VIBEMPP_HAVE_RTMIDI=1)
endif()

# ---- test tooling ---------------------------------------------------------
add_executable(mock_server tests/mock_server.cpp)
target_link_libraries(mock_server PRIVATE mppcore)

add_executable(mpp_bench tests/bench.cpp)
target_link_libraries(mpp_bench PRIVATE mppcore)

if(Catch2_FOUND)
  add_executable(unit_tests tests/unit_tests.cpp)
  target_link_libraries(unit_tests PRIVATE mppcore Catch2::Catch2WithMain)
  enable_testing()
  add_test(NAME unit_tests COMMAND unit_tests)
endif()

if(VIBEMPP_FUZZ)
  foreach(t parser ws_frame sf2)
    add_executable(fuzz_${t} tests/fuzz_${t}.cpp)
    target_compile_options(fuzz_${t} PRIVATE -fsanitize=fuzzer,address,undefined)
    target_link_options(fuzz_${t} PRIVATE -fsanitize=fuzzer,address,undefined)
    target_link_libraries(fuzz_${t} PRIVATE mppcore)
  endforeach()
endif()
