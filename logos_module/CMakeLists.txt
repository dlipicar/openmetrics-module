cmake_minimum_required(VERSION 3.24)
project(logos_openmetrics_module LANGUAGES CXX)

find_package(LogosSdk REQUIRED)
find_package(nlohmann_json REQUIRED)

set(LOGOS_GENERATED_DIR "${CMAKE_CURRENT_SOURCE_DIR}/generated" CACHE PATH
    "Directory containing generated openmetrics_module and lcn_metrics_source bindings")
set(OPENMETRICS_UPSTREAM_DIR "${CMAKE_CURRENT_SOURCE_DIR}/.." CACHE PATH
    "Directory containing upstream openmetrics-module sources (src/openmetrics_format.{h,cpp})")
set(LOGOS_PLACEMENT "direct" CACHE STRING "Logos placement mode (direct or process)")
option(LOGOS_SHARED_RUNTIME "Link the shared C++ runtime (requires LOGOS_PLACEMENT=process)" OFF)
set(LOGOS_MHD_INCLUDE_DIR "" CACHE PATH "Optional explicit include directory for static libmicrohttpd")
set(LOGOS_MHD_STATIC_LIB "" CACHE FILEPATH "Optional explicit path to static PIC libmicrohttpd.a")

add_library(logos_openmetrics_module SHARED
    "${LOGOS_GENERATED_DIR}/openmetrics_module_module.cpp"
    src/openmetrics_logos.cpp
    "${OPENMETRICS_UPSTREAM_DIR}/src/openmetrics_format.cpp"
)

target_include_directories(logos_openmetrics_module PRIVATE
    "${LOGOS_GENERATED_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
    "${OPENMETRICS_UPSTREAM_DIR}/src"
)

target_link_libraries(logos_openmetrics_module PRIVATE nlohmann_json::nlohmann_json)

if(LOGOS_MHD_STATIC_LIB AND LOGOS_MHD_INCLUDE_DIR)
    target_include_directories(logos_openmetrics_module PRIVATE "${LOGOS_MHD_INCLUDE_DIR}")
    target_link_libraries(logos_openmetrics_module PRIVATE "${LOGOS_MHD_STATIC_LIB}")
else()
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(MHD REQUIRED IMPORTED_TARGET libmicrohttpd)
    target_link_libraries(logos_openmetrics_module PRIVATE PkgConfig::MHD)
endif()

# Strict warnings on our own C++20 module code (keep upstream openmetrics_format.cpp warning-tolerant).
set_source_files_properties(
    src/openmetrics_logos.cpp
    PROPERTIES COMPILE_OPTIONS "-Wall;-Wextra;-Wpedantic;-Werror"
)

set(_cfg_args
    TARGET logos_openmetrics_module
    EXPORTS_MAP "${LOGOS_GENERATED_DIR}/openmetrics_module.map"
    EXPORTS_EXP "${LOGOS_GENERATED_DIR}/openmetrics_module.exp"
    PLACEMENT "${LOGOS_PLACEMENT}"
)
if(LOGOS_SHARED_RUNTIME)
    list(APPEND _cfg_args SHARED_RUNTIME)
endif()

logos_configure_module_target(${_cfg_args})
