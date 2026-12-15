cmake_minimum_required(VERSION 3.24)
project(divisi_view_bench LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_AUTOMOC ON)

find_package(Qt6 6.6 REQUIRED COMPONENTS Core Gui Quick)
find_package(nlohmann_json 3.11 CONFIG REQUIRED)
get_filename_component(DIVISI_ROOT "${CMAKE_CURRENT_LIST_DIR}/../../.." REALPATH)

# Reuse the production model target so the benchmark gets the model's complete
# implementation and link dependencies (including external binding codecs).
# This remains an isolated benchmark build; no tests or unrelated targets are
# built by the runner.
set(BUILD_TESTING OFF)
add_subdirectory("${DIVISI_ROOT}" "${CMAKE_CURRENT_BINARY_DIR}/divisi-root" EXCLUDE_FROM_ALL)

# Explicit P2b-only target: this directory is configured separately and the
# benchmark is excluded from its default build; it never enters P2a/all builds.
add_executable(divisi_view_bench EXCLUDE_FROM_ALL
    benchmark.cpp
    "${DIVISI_ROOT}/app/desktop/timeline/timeline_canvas.cpp"
    "${DIVISI_ROOT}/app/desktop/timeline/timeline_canvas.hpp"
    "${DIVISI_ROOT}/app/desktop/timeline/project_clock.cpp"
    "${DIVISI_ROOT}/app/desktop/timeline/project_clock.hpp"
)
target_include_directories(divisi_view_bench PRIVATE
    "${DIVISI_ROOT}/app/desktop/timeline"
    "${DIVISI_ROOT}/include"
)
target_link_libraries(divisi_view_bench PRIVATE
    Qt6::Core Qt6::Gui Qt6::Quick nlohmann_json::nlohmann_json divisi::model)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(divisi_view_bench PRIVATE -Wall -Wextra -Wpedantic)
endif()
