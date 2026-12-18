cmake_minimum_required(VERSION 3.22)
project(playbook LANGUAGES C CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

include(FetchContent)
FetchContent_Declare(and64
  GIT_REPOSITORY https://github.com/Rprop/And64InlineHook.git
  GIT_TAG master
  GIT_SHALLOW TRUE
  SOURCE_SUBDIR _none)      # fetch sources only, do not add_subdirectory
FetchContent_Declare(imgui
  GIT_REPOSITORY https://github.com/ocornut/imgui.git
  GIT_TAG v1.91.5
  GIT_SHALLOW TRUE)
FetchContent_MakeAvailable(and64 imgui)

add_library(playbook SHARED
  src/main.cpp
  src/playbook.cpp
  ${and64_SOURCE_DIR}/And64InlineHook.cpp
  ${imgui_SOURCE_DIR}/imgui.cpp
  ${imgui_SOURCE_DIR}/imgui_draw.cpp
  ${imgui_SOURCE_DIR}/imgui_tables.cpp
  ${imgui_SOURCE_DIR}/imgui_widgets.cpp
  ${imgui_SOURCE_DIR}/backends/imgui_impl_opengl3.cpp)
target_include_directories(playbook PRIVATE ${imgui_SOURCE_DIR} ${imgui_SOURCE_DIR}/backends ${and64_SOURCE_DIR})
target_compile_definitions(playbook PRIVATE IMGUI_IMPL_OPENGL_ES3 IMGUI_DISABLE_DEMO_WINDOWS IMGUI_DISABLE_DEBUG_TOOLS)
target_compile_options(playbook PRIVATE -O2 -Wall -fvisibility=hidden)
target_link_libraries(playbook PRIVATE GLESv3 EGL android log dl z)
target_link_options(playbook PRIVATE -Wl,--gc-sections -Wl,-soname,libplaybook.so)
