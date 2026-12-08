# Cutscene - a video player for the PS Vita, built on Astro.
#
#   Vita:     cmake -S . -B build-vita && cmake --build build-vita -j        (needs $VITASDK)
#   Desktop:  cmake -S . -B build -DASTRO_DESKTOP=ON && cmake --build build -j
#             (iteration + screenshots; the player shows a test pattern)
cmake_minimum_required(VERSION 3.16)
option(ASTRO_DESKTOP "Desktop build (SDL2) instead of the Vita" OFF)
if(NOT ASTRO_DESKTOP AND NOT DEFINED CMAKE_TOOLCHAIN_FILE)
  if(DEFINED ENV{VITASDK})
    set(CMAKE_TOOLCHAIN_FILE "$ENV{VITASDK}/share/vita.toolchain.cmake" CACHE PATH "toolchain file")
  else()
    message(FATAL_ERROR "Set VITASDK, or configure with -DASTRO_DESKTOP=ON.")
  endif()
endif()

project(Cutscene C)
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_EXTENSIONS ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()
set(CMAKE_C_FLAGS_RELEASE "-O2")

set(VITA_APP_NAME "Cutscene")
set(VITA_TITLEID  "REEL00001")
# One version for the whole app: the About screen, the log and the Vita's param.sfo (##.##).
set(APP_VERSION 0.9.3)
set(VITA_VERSION  "00.93")
add_compile_definitions(CUTSCENE_VERSION="${APP_VERSION}")

# ---- Astro + the shared media code
set(ASTRO_GALLERY OFF CACHE BOOL "" FORCE)
set(ASTRO_DIR ${CMAKE_SOURCE_DIR}/../astro CACHE PATH "Astro checkout")
add_subdirectory(${ASTRO_DIR} astro)
include(${CMAKE_SOURCE_DIR}/../media-common/media_common.cmake)

file(GLOB CUTSCENE_SRC CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/src/*.c)
add_executable(cutscene ${CUTSCENE_SRC})
target_include_directories(cutscene PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_compile_options(cutscene PRIVATE -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers
  -Wno-format-truncation -fsigned-char)
target_link_libraries(cutscene media_common astro)

if(ASTRO_DESKTOP)
  target_link_libraries(cutscene m)
  return()
endif()

include("$ENV{VITASDK}/share/vita.cmake" REQUIRED)
set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -ffunction-sections -fdata-sections")
set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} -Wl,--defsym,__sce_headroom=0x2000 -Wl,--gc-sections -Wl,--undefined=sceLibcHeapSize")
target_link_libraries(cutscene SceAvPlayer_stub SceKernelDmacMgr_stub SceVideodec_stub SceAudio_stub SceGxm_stub ${ASTRO_VITA_LIBS})
# UNSAFE: full access to the memory card. A "safe" homebrew is walled off from ux0:music and
# ux0:video, and on some boots the Vita enforces that (the songs fail with errno 1, EPERM).
vita_create_self(eboot.bin cutscene UNSAFE)
set(VPK_FILES
  ${CMAKE_SOURCE_DIR}/sce_sys/icon0.png sce_sys/icon0.png
  ${CMAKE_SOURCE_DIR}/sce_sys/livearea/contents/bg.png sce_sys/livearea/contents/bg.png
  ${CMAKE_SOURCE_DIR}/sce_sys/livearea/contents/startup.png sce_sys/livearea/contents/startup.png
  ${CMAKE_SOURCE_DIR}/sce_sys/livearea/contents/template.xml sce_sys/livearea/contents/template.xml)
astro_add_assets(VPK_FILES)
astro_add_cjk_fonts(VPK_FILES)   # titles, artists and file names in any language
list(APPEND VPK_FILES ${CMAKE_SOURCE_DIR}/LICENSE LICENSE.txt
  ${CMAKE_SOURCE_DIR}/THIRD_PARTY_NOTICES.md THIRD_PARTY_NOTICES.md)
astro_create_vpk(Cutscene.vpk ${VITA_TITLEID} "${VITA_APP_NAME}" ${VITA_VERSION} eboot.bin ${VPK_FILES})
