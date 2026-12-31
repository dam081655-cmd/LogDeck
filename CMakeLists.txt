cmake_minimum_required(VERSION 3.22)
project(logdeck LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# NDK baru: fmt 11.2.0 butuh malloc/free dari stdlib.h
add_compile_options("$<$<COMPILE_LANGUAGE:CXX>:SHELL:-include stdlib.h>")

include(FetchContent)
FetchContent_Declare(
  preloader
  GIT_REPOSITORY https://github.com/LiteLDev/preloader-android.git
  GIT_TAG cc08b40a31471d3e2dedb267f5f17b28da2b0604)
FetchContent_MakeAvailable(preloader)

FetchContent_Declare(
  lua
  GIT_REPOSITORY https://github.com/lua/lua.git
  GIT_TAG v5.4.8)
FetchContent_MakeAvailable(lua)
FetchContent_Declare(
  imgui
  GIT_REPOSITORY https://github.com/ocornut/imgui.git
  GIT_TAG v1.91.9b)
FetchContent_MakeAvailable(imgui)
set(IMGUI_SOURCES
  ${imgui_SOURCE_DIR}/imgui.cpp ${imgui_SOURCE_DIR}/imgui_draw.cpp
  ${imgui_SOURCE_DIR}/imgui_tables.cpp ${imgui_SOURCE_DIR}/imgui_widgets.cpp
  ${imgui_SOURCE_DIR}/backends/imgui_impl_opengl3.cpp)
file(GLOB LUA_SOURCES ${lua_SOURCE_DIR}/*.c)
list(FILTER LUA_SOURCES EXCLUDE REGEX "/(lua|luac|onelua|ltests)\\.c$")

add_library(logdeck SHARED src/LogDeckMod.cpp ${LUA_SOURCES} ${IMGUI_SOURCES})
target_include_directories(logdeck PRIVATE ${lua_SOURCE_DIR}
  ${imgui_SOURCE_DIR} ${imgui_SOURCE_DIR}/backends)
target_link_libraries(logdeck PRIVATE EGL GLESv3 dl)
target_link_libraries(logdeck PRIVATE preloader log)
target_link_options(logdeck PRIVATE -Wl,-z,max-page-size=16384)

# .levipack = zip berisi folder logdeck/{manifest.json, liblogdeck.so}
set(PACK ${CMAKE_BINARY_DIR}/pack)
add_custom_command(TARGET logdeck POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E make_directory ${PACK}/logdeck
  COMMAND ${CMAKE_COMMAND} -E copy $<TARGET_FILE:logdeck> ${CMAKE_SOURCE_DIR}/manifest.json ${PACK}/logdeck
  COMMAND ${CMAKE_COMMAND} -E chdir ${PACK} ${CMAKE_COMMAND} -E tar cf ${CMAKE_BINARY_DIR}/logdeck.levipack --format=zip logdeck)
