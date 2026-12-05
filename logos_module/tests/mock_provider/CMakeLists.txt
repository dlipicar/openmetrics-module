cmake_minimum_required(VERSION 3.24)
project(logos_openmetrics_mock LANGUAGES CXX)

find_package(LogosSdk REQUIRED)

set(MOCK_MODULE_NAME "" CACHE STRING "Mock module name")
set(MOCK_SOURCE_FILE "" CACHE FILEPATH "Mock provider C++ source")
set(LOGOS_GENERATED_DIR "" CACHE PATH "Generated bindings directory")
set(LOGOS_PLACEMENT "direct" CACHE STRING "Logos placement mode (direct or process)")
option(LOGOS_SHARED_RUNTIME "Link the shared C++ runtime (requires LOGOS_PLACEMENT=process)" OFF)

add_library(${MOCK_MODULE_NAME} SHARED
    "${LOGOS_GENERATED_DIR}/${MOCK_MODULE_NAME}_module.cpp"
    "${MOCK_SOURCE_FILE}"
)

target_include_directories(${MOCK_MODULE_NAME} PRIVATE "${LOGOS_GENERATED_DIR}")

set_source_files_properties(
    "${MOCK_SOURCE_FILE}"
    PROPERTIES COMPILE_OPTIONS "-Wall;-Wextra;-Wpedantic;-Werror"
)

set(_cfg_args
    TARGET ${MOCK_MODULE_NAME}
    EXPORTS_MAP "${LOGOS_GENERATED_DIR}/${MOCK_MODULE_NAME}.map"
    EXPORTS_EXP "${LOGOS_GENERATED_DIR}/${MOCK_MODULE_NAME}.exp"
    PLACEMENT "${LOGOS_PLACEMENT}"
)
if(LOGOS_SHARED_RUNTIME)
    list(APPEND _cfg_args SHARED_RUNTIME)
endif()

logos_configure_module_target(${_cfg_args})
