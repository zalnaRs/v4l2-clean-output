cmake_minimum_required(VERSION 3.16)
project(v4l2-clean-output VERSION 1.0.0 LANGUAGES C CXX)

if(WIN32)
    message(FATAL_ERROR "v4l2-clean-output requires Linux V4L2 and Wayland DRM leasing.")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(PkgConfig REQUIRED)
pkg_check_modules(WAYLAND REQUIRED IMPORTED_TARGET wayland-client)
pkg_check_modules(LIBDRM REQUIRED IMPORTED_TARGET libdrm)
pkg_check_modules(WAYLAND_PROTOCOLS REQUIRED wayland-protocols)
find_program(WAYLAND_SCANNER wayland-scanner REQUIRED)
find_package(Curses REQUIRED)
find_package(nlohmann_json REQUIRED)

pkg_get_variable(WAYLAND_PROTOCOLS_DATADIR wayland-protocols pkgdatadir)
set(DRM_LEASE_XML "${WAYLAND_PROTOCOLS_DATADIR}/staging/drm-lease/drm-lease-v1.xml")
if(NOT EXISTS "${DRM_LEASE_XML}")
    message(FATAL_ERROR "Could not find staging/drm-lease/drm-lease-v1.xml")
endif()

set(DRM_LEASE_GEN_DIR "${CMAKE_CURRENT_BINARY_DIR}/drm-lease")
file(MAKE_DIRECTORY "${DRM_LEASE_GEN_DIR}")
add_custom_command(
    OUTPUT "${DRM_LEASE_GEN_DIR}/drm-lease-v1-client-protocol.h"
           "${DRM_LEASE_GEN_DIR}/drm-lease-v1-protocol.c"
    COMMAND "${WAYLAND_SCANNER}" client-header "${DRM_LEASE_XML}"
            "${DRM_LEASE_GEN_DIR}/drm-lease-v1-client-protocol.h"
    COMMAND "${WAYLAND_SCANNER}" private-code "${DRM_LEASE_XML}"
            "${DRM_LEASE_GEN_DIR}/drm-lease-v1-protocol.c"
    DEPENDS "${DRM_LEASE_XML}"
    VERBATIM
)

add_executable(v4l2-clean-output
    src/main.cpp
    src/v4l2-capture.cpp
    src/drm-lease-output.cpp
    "${DRM_LEASE_GEN_DIR}/drm-lease-v1-protocol.c"
)
target_include_directories(v4l2-clean-output PRIVATE
    "${DRM_LEASE_GEN_DIR}"
)
target_link_libraries(v4l2-clean-output PRIVATE
    PkgConfig::WAYLAND
    PkgConfig::LIBDRM
)
target_compile_options(v4l2-clean-output PRIVATE
    -Wall -Wextra -Wpedantic
)

add_executable(v4l2-clean-output-tui src/tui.cpp)
target_include_directories(v4l2-clean-output-tui PRIVATE
    ${CURSES_INCLUDE_DIRS}
)
target_link_libraries(v4l2-clean-output-tui PRIVATE
    ${CURSES_LIBRARIES}
    nlohmann_json::nlohmann_json
)
target_compile_options(v4l2-clean-output-tui PRIVATE
    -Wall -Wextra -Wpedantic
)

include(GNUInstallDirs)
install(TARGETS v4l2-clean-output v4l2-clean-output-tui
    RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}"
)
