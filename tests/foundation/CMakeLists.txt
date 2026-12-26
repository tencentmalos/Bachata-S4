cmake_minimum_required(VERSION 3.24)
project(shadps4_foundation_smoke LANGUAGES C CXX)
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

# Use the same host dependencies and ImGui ABI as the emulator.
get_filename_component(root "../.." ABSOLUTE BASE_DIR "${CMAKE_CURRENT_LIST_DIR}")
foreach(dep fmt vulkan-headers vma)
    add_subdirectory("${root}/externals/${dep}" "${dep}" EXCLUDE_FROM_ALL)
endforeach()
set(imgui "${root}/foundation/third_party/imgui")
add_library(Dear_ImGui STATIC "${imgui}/imgui.cpp" "${imgui}/imgui_draw.cpp"
    "${imgui}/imgui_widgets.cpp" "${imgui}/imgui_tables.cpp")
target_include_directories(Dear_ImGui PUBLIC "${imgui}")
target_compile_definitions(Dear_ImGui PUBLIC IMGUI_USER_CONFIG="${root}/src/imgui/imgui_config.h")

if(ANDROID)
    include(../../cmake/HostPortableDependencies.cmake)
    shadps4_add_host_portable_dependency(glslang)
endif()

include(../../cmake/SpatialFoundation.cmake)
shadps4_add_foundation()

# A shared artifact also exercises PIC and Android's ELF load alignment.
add_library(shadps4_foundation_smoke SHARED smoke.cpp)
target_link_libraries(shadps4_foundation_smoke PRIVATE shadps4::foundation)

if(NOT ANDROID)
    enable_testing()
    add_executable(foundation_smoke main.cpp)
    target_link_libraries(foundation_smoke PRIVATE shadps4_foundation_smoke)
    add_test(NAME foundation_host_integration COMMAND foundation_smoke)
endif()
