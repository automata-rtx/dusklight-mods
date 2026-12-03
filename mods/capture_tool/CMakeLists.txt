# Capture Tool: development-only. Freezes the game and exports colour, depth, normals and a
# supersampled ground truth for antialiasing tests. Game-linked (it calls aurora_set_timescale and
# VISetFrameBufferScale) + webgpu. Built only with -DDUSK_BUILD_CAPTURE_TOOL=ON, so it never ships
# by accident. The mod SDK is configured once by the top-level CMakeLists.
add_mod(capture_tool
    FEATURES game webgpu
    SOURCES  src/mod.cpp src/png_writer.cpp
    MOD_JSON mod.json
)

target_include_directories(capture_tool PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/common)
