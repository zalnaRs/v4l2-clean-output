cmake_minimum_required(VERSION 3.16)
project(v4l2-clean-output LANGUAGES NONE)

if(WIN32)
    message(FATAL_ERROR "v4l2-clean-output requires Linux V4L2 and Wayland DRM leasing.")
endif()

find_program(CARGO_EXECUTABLE cargo REQUIRED)

set(CARGO_TARGET_DIR "${CMAKE_CURRENT_BINARY_DIR}/cargo-target")
set(CARGO_PROFILE debug)
set(CARGO_BUILD_ARGS)
if(CMAKE_BUILD_TYPE STREQUAL "Release")
    set(CARGO_PROFILE release)
    list(APPEND CARGO_BUILD_ARGS --release)
endif()

set(RUST_BINARIES
    "${CMAKE_CURRENT_BINARY_DIR}/v4l2-clean-output"
    "${CMAKE_CURRENT_BINARY_DIR}/v4l2-clean-output-tui"
)
add_custom_command(
    OUTPUT ${RUST_BINARIES}
    COMMAND "${CMAKE_COMMAND}" -E env "CARGO_TARGET_DIR=${CARGO_TARGET_DIR}"
            "${CARGO_EXECUTABLE}" build --manifest-path "${CMAKE_CURRENT_SOURCE_DIR}/Cargo.toml"
            --bins ${CARGO_BUILD_ARGS}
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different
            "${CARGO_TARGET_DIR}/${CARGO_PROFILE}/v4l2-clean-output"
            "${CMAKE_CURRENT_BINARY_DIR}/v4l2-clean-output"
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different
            "${CARGO_TARGET_DIR}/${CARGO_PROFILE}/v4l2-clean-output-tui"
            "${CMAKE_CURRENT_BINARY_DIR}/v4l2-clean-output-tui"
    DEPENDS
        Cargo.toml
        Cargo.lock
        src/main.rs
        src/capture.rs
        src/display.rs
        src/tui.rs
    WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
    VERBATIM
)
add_custom_target(rust-binaries ALL DEPENDS ${RUST_BINARIES})
install(FILES ${RUST_BINARIES} DESTINATION bin)

option(BUILD_RAYLIB_GUI "Build the unchanged Raylib GUI" OFF)
if(BUILD_RAYLIB_GUI)
    enable_language(CXX)
    set(CMAKE_CXX_STANDARD 20)
    set(CMAKE_CXX_STANDARD_REQUIRED ON)
    set(CMAKE_CXX_EXTENSIONS OFF)
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(RAYLIB REQUIRED IMPORTED_TARGET raylib)

    add_executable(v4l2-clean-output-raylib src/v4l2-clean-output-raylib.cpp)
    target_link_libraries(v4l2-clean-output-raylib PRIVATE PkgConfig::RAYLIB)
    target_compile_options(v4l2-clean-output-raylib PRIVATE -Wall -Wextra -Wpedantic)
    install(TARGETS v4l2-clean-output-raylib RUNTIME DESTINATION bin)
endif()
