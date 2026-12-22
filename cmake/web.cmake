# Browser build (WebAssembly), included by CMakeLists.txt under Emscripten:
#
#   source ~/emsdk/emsdk_env.sh
#   emcmake cmake -S . -B build-web -DCMAKE_BUILD_TYPE=Release
#   cmake --build build-web
#   python3 web/serve.py build-web        # then open http://localhost:8000/
#
# No threads, so it can be hosted on any static file server.
# Optional files bundled into the page (re-run cmake after changing them):
#   VIBEMPP_WEB_FONTS       Noto Sans .ttf folder (default /usr/share/fonts/noto)
#   VIBEMPP_WEB_LAZY_FONTS  big fonts downloaded after startup (CJK, emoji)
#   VIBEMPP_WEB_SITE_ASSETS the site's client/ folder: crown, cursor... (GPL-3.0)
#   VIBEMPP_WEB_ICONS       mpp-icons folder
#   VIBEMPP_WEB_HATS        hats repo (hats.yml + assets/)
#   VIBEMPP_WEB_SOUNDFONT   an .sf2 to offer (default ~/Documents/MPPClassic.sf2)

include(FetchContent)
FetchContent_Declare(simdjson
  URL https://github.com/simdjson/simdjson/archive/refs/tags/v5.4.1.tar.gz  # same version as the native build
  DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
set(SIMDJSON_DEVELOPER_MODE OFF CACHE BOOL "" FORCE)
set(BUILD_SHARED_LIBS OFF)
FetchContent_MakeAvailable(simdjson)

set(HOME "$ENV{HOME}")
set(VIBEMPP_WEB_FONTS "/usr/share/fonts/noto" CACHE PATH "Noto Sans fonts")
set(VIBEMPP_WEB_LAZY_FONTS "/usr/share/fonts/noto-cjk/NotoSansCJK-Regular.ttc;/usr/share/fonts/noto/NotoColorEmoji.ttf"
    CACHE STRING "fonts the page downloads after startup")
set(VIBEMPP_WEB_SITE_ASSETS "${HOME}/source/repos/frontend/client" CACHE PATH "the site's client/ folder")
set(VIBEMPP_WEB_ICONS "${HOME}/Documents/mpp-icons" CACHE PATH "mpp-icons")
set(VIBEMPP_WEB_HATS "${HOME}/source/repos/hats" CACHE PATH "hats repo")
set(VIBEMPP_WEB_SOUNDFONT "${HOME}/Documents/MPPClassic.sf2" CACHE FILEPATH "SoundFont to bundle")

set(EM_PORTS -sUSE_SDL=3 -sUSE_SDL_TTF=3 -fwasm-exceptions)
add_compile_options(-Wall -Wextra -Wno-unused-parameter ${EM_PORTS})

add_library(mppcore STATIC
  src/net/ws_frame.cpp
  src/net/ws_client_web.cpp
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
target_link_libraries(mppcore PUBLIC simdjson::simdjson)

add_executable(vibempp
  src/main.cpp
  src/app/app.cpp
  src/app/text.cpp
  src/app/audio_out.cpp
  src/app/midi_in.cpp
  src/app/oauth_local.cpp
)
target_link_libraries(vibempp PRIVATE mppcore)
target_compile_definitions(vibempp PRIVATE VIBEMPP_VERSION="${PROJECT_VERSION}")
set_target_properties(vibempp PROPERTIES OUTPUT_NAME index SUFFIX ".html")

# ---- the page's virtual file system ---------------------------------------
set(FS "${CMAKE_BINARY_DIR}/web_fs")
file(REMOVE_RECURSE "${FS}")
file(MAKE_DIRECTORY "${FS}/usr/share/fonts/noto")
foreach(f NotoSans-Regular NotoSans-Bold NotoSans-Italic NotoSans-BoldItalic NotoSansMono-Regular
          NotoSansSymbols-Regular NotoSansSymbols2-Regular NotoSansMath-Regular NotoSansArabic-Regular
          NotoSansHebrew-Regular NotoSansThai-Regular NotoSansDevanagari-Regular NotoSansArmenian-Regular
          NotoSansGeorgian-Regular NotoSansLao-Regular NotoSansEthiopic-Regular NotoSansKhmer-Regular
          NotoSansBengali-Regular NotoSansTamil-Regular NotoSansJavanese-Regular NotoSansRunic-Regular)
  if(EXISTS "${VIBEMPP_WEB_FONTS}/${f}.ttf")
    file(COPY "${VIBEMPP_WEB_FONTS}/${f}.ttf" DESTINATION "${FS}/usr/share/fonts/noto")
  endif()
endforeach()
if(NOT EXISTS "${FS}/usr/share/fonts/noto/NotoSans-Regular.ttf")
  message(FATAL_ERROR "vibempp web: NotoSans-Regular.ttf not found in VIBEMPP_WEB_FONTS=${VIBEMPP_WEB_FONTS}")
endif()
foreach(f crown cursor arrow volume2 no-chat crownsolo 512-piano)
  if(EXISTS "${VIBEMPP_WEB_SITE_ASSETS}/${f}.png")
    file(COPY "${VIBEMPP_WEB_SITE_ASSETS}/${f}.png" DESTINATION "${FS}/assets/site")
  endif()
endforeach()
if(IS_DIRECTORY "${VIBEMPP_WEB_ICONS}")
  file(GLOB icons "${VIBEMPP_WEB_ICONS}/*.png")
  if(icons)
    file(COPY ${icons} DESTINATION "${FS}/assets/icons")
  endif()
endif()
if(EXISTS "${VIBEMPP_WEB_HATS}/hats.yml")
  file(COPY "${VIBEMPP_WEB_HATS}/hats.yml" DESTINATION "${FS}/assets/hats")
  file(GLOB hats "${VIBEMPP_WEB_HATS}/assets/*.png")
  if(hats)
    file(COPY ${hats} DESTINATION "${FS}/assets/hats/assets")
  endif()
endif()
if(VIBEMPP_WEB_SOUNDFONT AND EXISTS "${VIBEMPP_WEB_SOUNDFONT}")
  file(COPY "${VIBEMPP_WEB_SOUNDFONT}" DESTINATION "${FS}/soundfonts")
endif()
# Optional assets are skipped when missing; say so, so a build on another
# machine (a server, CI) doesn't silently lose them.
function(vibempp_web_missing what var hint)
  message(WARNING "vibempp web: no ${what} bundled: ${var}=${${var}} not found. ${hint}")
endfunction()
if(NOT EXISTS "${VIBEMPP_WEB_SITE_ASSETS}/cursor.png")
  vibempp_web_missing("site images (cursor, crown...)" VIBEMPP_WEB_SITE_ASSETS "Point it at the frontend repo's client/ folder.")
endif()
if(NOT icons)
  vibempp_web_missing("icons" VIBEMPP_WEB_ICONS "Point it at an mpp-icons folder.")
endif()
if(NOT EXISTS "${VIBEMPP_WEB_HATS}/hats.yml")
  vibempp_web_missing("hats" VIBEMPP_WEB_HATS "Point it at the hats repo.")
endif()
if(NOT VIBEMPP_WEB_SOUNDFONT OR NOT EXISTS "${VIBEMPP_WEB_SOUNDFONT}")
  vibempp_web_missing("SoundFont (built-in piano only)" VIBEMPP_WEB_SOUNDFONT "Point it at an .sf2 file.")
endif()
# big fonts: served next to the page, fetched after startup (shell.html)
file(REMOVE_RECURSE "${CMAKE_BINARY_DIR}/fonts")
set(lazy_names "")
foreach(f ${VIBEMPP_WEB_LAZY_FONTS})
  if(EXISTS "${f}")
    file(COPY "${f}" DESTINATION "${CMAKE_BINARY_DIR}/fonts")
    get_filename_component(n "${f}" NAME)
    list(APPEND lazy_names "\"${n}\"")
  else()
    message(WARNING "vibempp web: lazy font not found, skipped: ${f} (CJK text or emoji will show as boxes)")
  endif()
endforeach()
list(JOIN lazy_names "," VIBEMPP_LAZY_FONTS_JS)
configure_file(web/shell.html "${CMAKE_BINARY_DIR}/shell.html" @ONLY)
# favicon next to the page (shell.html links it before the app has loaded)
if(EXISTS "${VIBEMPP_WEB_SITE_ASSETS}/512-piano.png")
  configure_file("${VIBEMPP_WEB_SITE_ASSETS}/512-piano.png" "${CMAKE_BINARY_DIR}/512-piano.png" COPYONLY)
endif()
configure_file(web/serve.py "${CMAKE_BINARY_DIR}/serve.py" COPYONLY)

target_link_options(vibempp PRIVATE ${EM_PORTS}
  -sALLOW_MEMORY_GROWTH=1
  -sINITIAL_MEMORY=64MB
  -sSTACK_SIZE=4MB
  -sENVIRONMENT=web
  -sEXPORTED_RUNTIME_METHODS=FS,ccall,addRunDependency,removeRunDependency
  -lwebsocket.js
  -lidbfs.js
  "--preload-file=${FS}@/"
  "--shell-file=${CMAKE_BINARY_DIR}/shell.html")
set_property(TARGET vibempp APPEND PROPERTY LINK_DEPENDS "${CMAKE_BINARY_DIR}/shell.html")
