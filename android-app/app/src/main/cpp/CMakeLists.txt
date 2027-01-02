cmake_minimum_required(VERSION 3.22.1)
project(mate9vk C)

find_program(GLSLANG_VALIDATOR glslangValidator REQUIRED)
find_package(Python3 REQUIRED COMPONENTS Interpreter)

set(GENERATED_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated")
file(MAKE_DIRECTORY "${GENERATED_DIR}")


set(R12_VERT_SPV "${GENERATED_DIR}/r12_texture.vert.spv")
set(R12_VERT_HEADER "${GENERATED_DIR}/r12_texture_vert_spv.h")
set(R12_FRAG_SPV "${GENERATED_DIR}/r12_texture.frag.spv")
set(R12_FRAG_HEADER "${GENERATED_DIR}/r12_texture_frag_spv.h")

set(R14_FRAG_SPV "${GENERATED_DIR}/r14_blend.frag.spv")
set(R14_FRAG_HEADER "${GENERATED_DIR}/r14_blend_frag_spv.h")
add_custom_command(
    OUTPUT "${R14_FRAG_SPV}"
    COMMAND "${GLSLANG_VALIDATOR}" -V "${CMAKE_CURRENT_SOURCE_DIR}/shaders/r14_blend.frag" -o "${R14_FRAG_SPV}"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/shaders/r14_blend.frag"
    VERBATIM
)
add_custom_command(
    OUTPUT "${R14_FRAG_HEADER}"
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/embed_spirv.py"
            --input "${R14_FRAG_SPV}" --output "${R14_FRAG_HEADER}" --symbol mate9_r14_blend_frag_spv
    DEPENDS "${R14_FRAG_SPV}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/embed_spirv.py"
    VERBATIM
)


add_custom_command(
    OUTPUT "${R12_VERT_SPV}"
    COMMAND "${GLSLANG_VALIDATOR}" -V "${CMAKE_CURRENT_SOURCE_DIR}/shaders/r12_texture.vert" -o "${R12_VERT_SPV}"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/shaders/r12_texture.vert"
    VERBATIM
)
add_custom_command(
    OUTPUT "${R12_VERT_HEADER}"
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/embed_spirv.py"
            --input "${R12_VERT_SPV}" --output "${R12_VERT_HEADER}" --symbol mate9_r12_texture_vert_spv
    DEPENDS "${R12_VERT_SPV}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/embed_spirv.py"
    VERBATIM
)
add_custom_command(
    OUTPUT "${R12_FRAG_SPV}"
    COMMAND "${GLSLANG_VALIDATOR}" -V "${CMAKE_CURRENT_SOURCE_DIR}/shaders/r12_texture.frag" -o "${R12_FRAG_SPV}"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/shaders/r12_texture.frag"
    VERBATIM
)
add_custom_command(
    OUTPUT "${R12_FRAG_HEADER}"
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/embed_spirv.py"
            --input "${R12_FRAG_SPV}" --output "${R12_FRAG_HEADER}" --symbol mate9_r12_texture_frag_spv
    DEPENDS "${R12_FRAG_SPV}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/embed_spirv.py"
    VERBATIM
)

set(R15_DEPTH_VERT_SPV "${GENERATED_DIR}/r15_depth.vert.spv")
set(R15_DEPTH_VERT_HEADER "${GENERATED_DIR}/r15_depth_vert_spv.h")
set(R15_DEPTH_FRAG_SPV "${GENERATED_DIR}/r15_depth.frag.spv")
set(R15_DEPTH_FRAG_HEADER "${GENERATED_DIR}/r15_depth_frag_spv.h")
add_custom_command(
    OUTPUT "${R15_DEPTH_VERT_SPV}"
    COMMAND "${GLSLANG_VALIDATOR}" -V "${CMAKE_CURRENT_SOURCE_DIR}/shaders/r15_depth.vert" -o "${R15_DEPTH_VERT_SPV}"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/shaders/r15_depth.vert"
    VERBATIM
)
add_custom_command(
    OUTPUT "${R15_DEPTH_VERT_HEADER}"
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/embed_spirv.py"
            --input "${R15_DEPTH_VERT_SPV}" --output "${R15_DEPTH_VERT_HEADER}" --symbol mate9_r15_depth_vert_spv
    DEPENDS "${R15_DEPTH_VERT_SPV}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/embed_spirv.py"
    VERBATIM
)
add_custom_command(
    OUTPUT "${R15_DEPTH_FRAG_SPV}"
    COMMAND "${GLSLANG_VALIDATOR}" -V "${CMAKE_CURRENT_SOURCE_DIR}/shaders/r15_depth.frag" -o "${R15_DEPTH_FRAG_SPV}"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/shaders/r15_depth.frag"
    VERBATIM
)
add_custom_command(
    OUTPUT "${R15_DEPTH_FRAG_HEADER}"
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/embed_spirv.py"
            --input "${R15_DEPTH_FRAG_SPV}" --output "${R15_DEPTH_FRAG_HEADER}" --symbol mate9_r15_depth_frag_spv
    DEPENDS "${R15_DEPTH_FRAG_SPV}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/embed_spirv.py"
    VERBATIM
)

set(COMPUTE_SPV "${GENERATED_DIR}/compute_test.spv")
set(COMPUTE_HEADER "${GENERATED_DIR}/compute_test_spv.h")
set(OFFSCREEN_VERT_SPV "${GENERATED_DIR}/offscreen_vert.spv")
set(OFFSCREEN_VERT_HEADER "${GENERATED_DIR}/offscreen_vert_spv.h")
set(OFFSCREEN_FRAG_SPV "${GENERATED_DIR}/offscreen_frag.spv")
set(OFFSCREEN_FRAG_HEADER "${GENERATED_DIR}/offscreen_frag_spv.h")

add_custom_command(
    OUTPUT "${COMPUTE_SPV}"
    COMMAND "${GLSLANG_VALIDATOR}" -V "${CMAKE_CURRENT_SOURCE_DIR}/shaders/compute_test.comp" -o "${COMPUTE_SPV}"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/shaders/compute_test.comp"
    VERBATIM
)

add_custom_command(
    OUTPUT "${COMPUTE_HEADER}"
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/embed_spirv.py"
            --input "${COMPUTE_SPV}" --output "${COMPUTE_HEADER}" --symbol mate9_compute_spv
    DEPENDS "${COMPUTE_SPV}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/embed_spirv.py"
    VERBATIM
)

add_custom_command(
    OUTPUT "${OFFSCREEN_VERT_SPV}"
    COMMAND "${GLSLANG_VALIDATOR}" -V "${CMAKE_CURRENT_SOURCE_DIR}/shaders/offscreen.vert" -o "${OFFSCREEN_VERT_SPV}"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/shaders/offscreen.vert"
    VERBATIM
)

add_custom_command(
    OUTPUT "${OFFSCREEN_VERT_HEADER}"
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/embed_spirv.py"
            --input "${OFFSCREEN_VERT_SPV}" --output "${OFFSCREEN_VERT_HEADER}" --symbol mate9_offscreen_vert_spv
    DEPENDS "${OFFSCREEN_VERT_SPV}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/embed_spirv.py"
    VERBATIM
)

add_custom_command(
    OUTPUT "${OFFSCREEN_FRAG_SPV}"
    COMMAND "${GLSLANG_VALIDATOR}" -V "${CMAKE_CURRENT_SOURCE_DIR}/shaders/offscreen.frag" -o "${OFFSCREEN_FRAG_SPV}"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/shaders/offscreen.frag"
    VERBATIM
)

add_custom_command(
    OUTPUT "${OFFSCREEN_FRAG_HEADER}"
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/embed_spirv.py"
            --input "${OFFSCREEN_FRAG_SPV}" --output "${OFFSCREEN_FRAG_HEADER}" --symbol mate9_offscreen_frag_spv
    DEPENDS "${OFFSCREEN_FRAG_SPV}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/embed_spirv.py"
    VERBATIM
)

add_custom_target(mate9_shader_assets DEPENDS
    "${COMPUTE_HEADER}" "${OFFSCREEN_VERT_HEADER}" "${OFFSCREEN_FRAG_HEADER}"
    "${R12_VERT_HEADER}" "${R12_FRAG_HEADER}" "${R14_FRAG_HEADER}"
    "${R15_DEPTH_VERT_HEADER}" "${R15_DEPTH_FRAG_HEADER}")

add_library(mate9vk SHARED native_tests.c)
add_dependencies(mate9vk mate9_shader_assets)
target_include_directories(mate9vk PRIVATE "${GENERATED_DIR}")
target_compile_features(mate9vk PRIVATE c_std_11)
target_compile_options(mate9vk PRIVATE -Wall -Wextra -Werror=return-type -O2)
target_link_libraries(mate9vk PRIVATE android dl log m)
set_target_properties(mate9vk PROPERTIES
    C_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN YES
)
