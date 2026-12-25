cmake_minimum_required(VERSION 3.16)
project(littlefriend LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

find_package(PkgConfig REQUIRED)
find_package(Threads REQUIRED)
find_package(nlohmann_json 3.2 REQUIRED)

pkg_check_modules(SDL2 REQUIRED sdl2)
pkg_check_modules(MPV REQUIRED mpv)
pkg_check_modules(GLES2 REQUIRED glesv2)

set(IMGUI_DIR ${CMAKE_CURRENT_SOURCE_DIR}/third_party/imgui)

add_executable(littlefriend
    src/main.cpp
    ${IMGUI_DIR}/imgui.cpp
    ${IMGUI_DIR}/imgui_draw.cpp
    ${IMGUI_DIR}/imgui_tables.cpp
    ${IMGUI_DIR}/imgui_widgets.cpp
    ${IMGUI_DIR}/backends/imgui_impl_sdl2.cpp
    ${IMGUI_DIR}/backends/imgui_impl_opengl3.cpp
)

target_compile_definitions(littlefriend PRIVATE IMGUI_IMPL_OPENGL_ES2)

target_include_directories(littlefriend PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${IMGUI_DIR}
    ${IMGUI_DIR}/backends
    ${SDL2_INCLUDE_DIRS}
    ${MPV_INCLUDE_DIRS}
    ${GLES2_INCLUDE_DIRS}
)

target_link_directories(littlefriend PRIVATE
    ${SDL2_LIBRARY_DIRS}
    ${MPV_LIBRARY_DIRS}
    ${GLES2_LIBRARY_DIRS}
)

target_link_libraries(littlefriend PRIVATE
    nlohmann_json::nlohmann_json
    ${SDL2_LIBRARIES}
    ${MPV_LIBRARIES}
    ${GLES2_LIBRARIES}
    Threads::Threads
    ${CMAKE_DL_LIBS}
)

target_compile_options(littlefriend PRIVATE -O2 -Wall -Wextra)