cmake_minimum_required(VERSION 3.20)
project(crimsonskies_recomp C)

# Crimson Skies: High Road to Revenge - Static Recompilation
# Builds all compatibility layers and the recompiled game executable

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

# Common definitions
add_compile_definitions(
    WIN32_LEAN_AND_MEAN
    NOMINMAX
)

# Record every indirect-branch target the game reaches, so the next codegen
# pass can seed function detection with measurements instead of inference.
# Costs one byte store per indirect call; off by default.
# See xboxrecomp docs/technical/indirect-calls.md ("Target Feedback").
option(CS_ICALL_FEEDBACK "Record indirect-branch targets for codegen feedback" OFF)
if(CS_ICALL_FEEDBACK)
    add_compile_definitions(RECOMP_ICALL_FEEDBACK)
    message(STATUS "ICALL target feedback: ON")
endif()

# ── xboxrecomp runtime libraries ──────────────────────────
# Point this to your xboxrecomp checkout
# Where the first thread's TIB is built. The toolkit defaults to 0x4000, which
# is inside the 64 MB the NV2A aperture at 0x80000000 aliases: this title's own
# D3D8 fills a surface at 0x8000400C, the alias reaches the TIB, fs:[4] goes to
# zero, and the CRT faults in set_errno thousands of calls later. This has to be
# set before the toolkit is added so its own translation unit sees it.
if(NOT DEFINED RECOMP_TIB_MAIN_VA)
    set(RECOMP_TIB_MAIN_VA 0x03F00000u)
endif()
add_compile_definitions(RECOMP_TIB_MAIN_VA=${RECOMP_TIB_MAIN_VA})

set(XBOXRECOMP_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../xboxrecomp" CACHE PATH "Path to xboxrecomp toolkit")
add_subdirectory(${XBOXRECOMP_DIR} ${CMAKE_BINARY_DIR}/xboxrecomp)

# ── Recompiled game executable ─────────────────────────────
add_subdirectory(src/game)
