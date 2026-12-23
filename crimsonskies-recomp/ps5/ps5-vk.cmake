# Crimson Skies: High Road to Revenge -- PS5 build integration (Vulkan/RADV).
#
# This is the file build-ps5.sh passes as CMAKE_PROJECT_INCLUDE_BEFORE. CMake runs it
# inside project(), before any target exists, which is why the parts that need a target
# are deferred to the end of the root directory (ps5_vk_wire_target below).
#
# Adapted from ref-jsrf-ps5/ps5/ps5-vk.cmake (github.com/Marice/jsrf-ps5, MIT,
# Copyright (c) 2026 Marice Lamain). Kept as he has it: the PACBREW check, the
# pkg-config environment, SDL2 imported from PacBrew, the --wrap list carried in
# CMAKE_EXE_LINKER_FLAGS, the link handed to link-vk.sh, and the Threads stubs. Our
# differences are listed in README.md ("what changed from JSRF") and come down to three:
# nothing title-specific is added to the target here (our host entry is src/game/main.c,
# which is in the tree already), the support sources are attached by a deferred function
# instead of from the top-level CMakeLists, and there is no glslang (see README, "the
# renderer gap").
#
# UNVERIFIED: this file has never been run. There is no PS5 SDK on the machine it was
# written on. It is written against the integration jsrf-ps5 builds and ships.

if(NOT PS5_PACBREW)
    if(DEFINED ENV{PACBREW})
        set(PS5_PACBREW "$ENV{PACBREW}")
    else()
        message(FATAL_ERROR "Set PACBREW to the PacBrew sysroot's user/homebrew directory")
    endif()
endif()

# Where this file lives: the project's ps5/. CMAKE_CURRENT_LIST_DIR is the included
# file's own directory, not the build's, so this survives any CMAKE_PROJECT_INCLUDE.
# Both a normal and a cache variable: the cache keeps it visible from the deferred
# function below, whichever scope that ends up running in.
set(PS5_PORT_DIR "${CMAKE_CURRENT_LIST_DIR}")
set(PS5_PORT_DIR "${PS5_PORT_DIR}" CACHE INTERNAL "this project's ps5/ directory")
get_filename_component(PS5_PROJECT_DIR "${PS5_PORT_DIR}/.." ABSOLUTE)

# --- pkg-config -------------------------------------------------------------
# PacBrew's .pc files only. ps5-pkg-config (passed as PKG_CONFIG_EXECUTABLE) puts the
# sysroot on their paths; the SDK's own wrapper points PKG_CONFIG_LIBDIR at the SDK
# sysroot alone, where PacBrew's packages are not.
set(ENV{PKG_CONFIG_LIBDIR} "${PS5_PACBREW}/lib/pkgconfig")
set(ENV{PKG_CONFIG_PATH} "${PS5_PACBREW}/libdata/pkgconfig")
set(ENV{PKG_CONFIG_SYSROOT_DIR} "")
set(PKG_CONFIG_USE_CMAKE_PREFIX_PATH OFF)

# --- SDL2 -------------------------------------------------------------------
# The toolkit's xbox_d3d8 (POSIX branch) and xbox_input both find_package(SDL2).
# PacBrew's static build stands in, as for JSRF. NOTE: that D3D8 branch is OpenGL 3.3
# through SDL2 and libepoxy (see README); on the console SDL has no video driver to
# give it, so this satisfies the build and not the picture.
if(NOT TARGET SDL2::SDL2-static)
    add_library(SDL2::SDL2-static STATIC IMPORTED GLOBAL)
    set_target_properties(SDL2::SDL2-static PROPERTIES
        IMPORTED_LOCATION "${PS5_PACBREW}/lib/libSDL2.a"
        INTERFACE_INCLUDE_DIRECTORIES "${PS5_PACBREW}/include;${PS5_PACBREW}/include/SDL2"
        INTERFACE_LINK_LIBRARIES "${PS5_PACBREW}/lib/libiconv.a")
endif()
if(NOT TARGET SDL2::SDL2)
    add_library(SDL2::SDL2 ALIAS SDL2::SDL2-static)
endif()
link_directories("${PS5_PACBREW}/lib")

# libepoxy: xbox_d3d8 (the toolkit's OpenGL D3D8 layer) runs pkg_check_modules(EPOXY
# REQUIRED epoxy) on every non-Windows host. The console has no OpenGL and this title
# draws through the pushbuffer executor and renderer-vk, so the layer is not built
# (the toolkit's own switch). Its one symbol still reached, xbox_GetD3DDevice from
# nv2a_pgraph_d3d11.c, answers NULL in ps5-libc.c, which that file checks for.
set(XBOXRECOMP_BUILD_D3D8 OFF CACHE BOOL "PS5: no OpenGL, no xbox_d3d8" FORCE)

# --- what every source of the title is compiled with -------------------------
# A backtrace is a frame-pointer walk on the console, where the fault reporter has no
# symbols: keep the frame pointer. -march is left to the SDK's toolchain (the console
# is Zen 2 and prospero.cmake is expected to say so).
add_compile_options(-fno-omit-frame-pointer)

# THREAD-LOCALS, the first trap on the developer's list ("crash before main because emulated
# thread-locals allocate through malloc; use a pthread key"). This build leans on
# __thread harder than most: the whole guest register file is one thread-local block
# (src/platform/recomp_regfile.h, xboxrecomp's RECOMP_REGFILE), and main.c spells out
# the storage class for g_eax .. g_fs_base. If the SDK's toolchain emulates TLS through
# an allocating helper, the title dies before main and nothing in this directory can
# reach it. The first thing to try there is a static TLS model, which needs no
# allocation at run time:
#
#     add_compile_options(-ftls-model=initial-exec)
#
# Opt-in now: -DPS5_TLS_INITIAL_EXEC=ON (or env PS5_TLS_INITIAL_EXEC=1 to build-ps5.sh).
option(PS5_TLS_INITIAL_EXEC "PS5: static TLS model (-ftls-model=initial-exec)" OFF)
if(PS5_TLS_INITIAL_EXEC)
    add_compile_options(-ftls-model=initial-exec)
endif()
#
# It is left off by default because whether the console's loader reserves a static TLS block
# for a title is exactly the unknown that decides it, and enabling it unverified would
# turn a working build into a broken one. See README, "what will probably break first".
#
# The PS5 SDK's own toolchain may also want -mno-red-zone or emulated-TLS flags; those
# belong to prospero.cmake, not here.

# Declarations the console's headers do not carry but the toolkit calls (memfd_create
# today). Force-included rather than patched into the toolkit, so xboxrecomp stays a
# plain checkout.
add_compile_options("SHELL:-include ${PS5_PORT_DIR}/include/ps5-compat.h")
# Guest registers in one thread-local block (xboxrecomp src/platform/recomp_regfile.h,
# JSRF D46): emulated TLS costs a __emutls_get_address call per distinct thread-local a
# function touches, ~5 per lifted function (73,322 sites); one block makes it ~1.
# Default ON since the console A/B (2026-12-04, sh_tutorial mission, 380 s each): 1101 OFF
# 12.36 fps, 3027 ON 13.40 fps (+8.4%), both 0 crashes. -DPS5_REGFILE_OFF=ON for the old
# layout (an inverted option, since build-ps5's cache already holds PS5_REGFILE=OFF from
# the trial). A job line "build ps5 regfile" (the running jobs/done/<N>.job, no
# <N>.finished yet) still forces it on.
option(PS5_REGFILE_OFF "PS5: old layout, one thread-local per guest register (A/B)" OFF)
if(PS5_REGFILE_OFF)
    set(_ps5_regfile OFF)
else()
    set(_ps5_regfile ON)
endif()
file(GLOB _ps5_jobs "${CMAKE_CURRENT_LIST_DIR}/../../jobs/done/*.job")
foreach(_j IN LISTS _ps5_jobs)
    string(REGEX REPLACE "\\.job$" ".finished" _fin "${_j}")
    if(NOT EXISTS "${_fin}")
        file(STRINGS "${_j}" _line LIMIT_COUNT 1)
        if(_line MATCHES "^build ps5 .*regfile")
            set(_ps5_regfile ON)
        endif()
    endif()
endforeach()
message(STATUS "PS5_REGFILE (D46): ${_ps5_regfile}")
# __FILE__ (asserts) without the build machine's home folder in the title binary
get_filename_component(_ps5_ws "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)
add_compile_options("-ffile-prefix-map=${_ps5_ws}/=")
if(_ps5_regfile)
    # The header is empty unless RECOMP_REGFILE is defined, which only C sources get.
    add_compile_options("SHELL:-include ${CMAKE_CURRENT_LIST_DIR}/../../xboxrecomp/src/platform/recomp_regfile.h")
    add_compile_definitions("$<$<COMPILE_LANGUAGE:C>:RECOMP_REGFILE=1>")
endif()
# <alloca.h>: FreeBSD declares alloca in <stdlib.h>; the shim (from ref-ps5) maps it.
include_directories(SYSTEM "${PS5_PORT_DIR}/include")

# The platform layer of the SDK fork (RADV's link recipe) wraps pthread_create -- thread
# stacks out of direct memory -- and fflush, and a name is wrapped once. Ours therefore
# run first under their own names (ps5-posix.c): every source calls ps5_pthread_create
# and ps5_fflush, and those hand on to the platform's wraps. JSRF does the same.
add_compile_definitions(pthread_create=ps5_pthread_create fflush=ps5_fflush)

# --- POSIX calls a title does not survive -----------------------------------
# Wrapped at link time so the call reaches ps5-posix.c instead, including the calls made
# from inside the toolkit and the C++ runtime. Not pthread_create and not fflush: the
# platform layer wraps those (above). This is JSRF's list for its Vulkan build, minus
# the sockets, pipes and printf family (JSRF's curl and its chatty SDK needed those; our
# runtime opens no socket and its printf goes to the log through the dup2 in
# ps5-support.c), plus lstat and memfd_create (see README, "what changed from JSRF").
set(PS5_WRAPS
    "-Wl,--wrap=getenv" "-Wl,--wrap=setenv" "-Wl,--wrap=putenv"
    "-Wl,--wrap=unsetenv" "-Wl,--wrap=getcwd" "-Wl,--wrap=chdir"
    "-Wl,--wrap=access" "-Wl,--wrap=realpath" "-Wl,--wrap=readlink"
    "-Wl,--wrap=pathconf" "-Wl,--wrap=system"
    "-Wl,--wrap=opendir" "-Wl,--wrap=readdir" "-Wl,--wrap=closedir"
    "-Wl,--wrap=sceKernelDebugOutText" "-Wl,--wrap=_Exit"
    "-Wl,--wrap=abort" "-Wl,--wrap=clock_gettime" "-Wl,--wrap=__assert"
    "-Wl,--wrap=open" "-Wl,--wrap=_open" "-Wl,--wrap=ioctl"
    "-Wl,--wrap=lstat" "-Wl,--wrap=memfd_create"
    # ps5_update.c: the console refuses close-on-exec on a socket (curl gives up)
    "-Wl,--wrap=fcntl"
    # ps5-emutls.c: thread-locals without a libkernel call per access
    "-Wl,--wrap=__emutls_get_address"
    # ps5-shm.c: the guest RAM map and its mirrors on direct memory (flexible budget)
    "-Wl,--wrap=VirtualAlloc" "-Wl,--wrap=VirtualFree"
    "-Wl,--wrap=CreateFileMappingA" "-Wl,--wrap=CreateFileMappingW"
    "-Wl,--wrap=MapViewOfFileEx" "-Wl,--wrap=MapViewOfFile"
    "-Wl,--wrap=UnmapViewOfFile" "-Wl,--wrap=CloseHandle")
string(REPLACE ";" " " PS5_WRAPS_STR "${PS5_WRAPS}")
set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} ${PS5_WRAPS_STR}")

# --- the link ---------------------------------------------------------------
# CMake's own link command is replaced by RADV's recipe (ps5/link-vk.sh): the CRT, the
# platform layer, libc++ and the AGC stubs, which CMake knows nothing about.
set(CMAKE_C_LINK_EXECUTABLE "bash ${PS5_PORT_DIR}/link-vk.sh <TARGET> <LINK_FLAGS> <OBJECTS> <LINK_LIBRARIES>")
set(CMAKE_CXX_LINK_EXECUTABLE "${CMAKE_C_LINK_EXECUTABLE}")
set(PS5_FINAL_LINK_FLAGS "")

# --- threads ----------------------------------------------------------------
# Threads are in the console's libc and libkernel; FindThreads is told so rather than
# probing. The variable modern FindThreads actually reads is CMAKE_HAVE_LIBC_PTHREAD:
# when it is already set, check_c_source_compiles() skips its try_compile, which a cross
# build may not be able to run at all. (CMAKE_HAVE_THREADS_LIBRARY is the older spelling;
# kept for toolchains that still consult it.) Verified in a scratch project: with this
# set, `find_package(Threads REQUIRED)` succeeds even when every try_compile fails;
# without it, FindThreads reports "Could NOT find Threads".
set(CMAKE_THREAD_LIBS_INIT "")
set(CMAKE_HAVE_LIBC_PTHREAD TRUE)
set(CMAKE_HAVE_THREADS_LIBRARY 1)
set(CMAKE_USE_WIN32_THREADS_INIT 0)
set(CMAKE_USE_PTHREADS_INIT 1)
set(THREADS_PREFER_PTHREAD_FLAG ON)
if(NOT TARGET Threads::Threads)
    add_library(Threads::Threads INTERFACE IMPORTED GLOBAL)
endif()

# --- the platform layer's own sources ---------------------------------------
# ps5-posix.c: the wrapped calls, the log's flush policy, thread stacks, fault reports.
# ps5-support.c: the log file, the console's environment, the process's end.
# ps5-libc.c: the libc functions the console's C library lacks (fnmatch, timegm,
#             explicit_bzero) -- the toolkit calls all three.
# The console has no other renderer: build the Vulkan back end (src/game/CMakeLists.txt).
set(CS_RENDERER_VK ON CACHE BOOL "Build the Vulkan NV2A back end" FORCE)

set(PROSPERO_SUPPORT_SOURCES
    "${PS5_PORT_DIR}/ps5-posix.c"
    "${PS5_PORT_DIR}/ps5-support.c"
    "${PS5_PORT_DIR}/ps5-libc.c"
    "${PS5_PORT_DIR}/ps5-vk.c"
    "${PS5_PORT_DIR}/ps5-shm.c"
    "${PS5_PORT_DIR}/ps5-pad.c"
    "${PS5_PORT_DIR}/ps5-emutls.c"
    # ps5_update*.c: the signed GitHub updater (from the SMW PS5 port)
    "${PS5_PORT_DIR}/ps5_update.c"
    "${PS5_PORT_DIR}/ps5_update_sig.c")

# Attached at the end of the root directory, when the target exists. This keeps the
# project's own CMakeLists (and src/game/CMakeLists.txt) free of PS5 conditionals: the
# desktop and the console differ in this file alone.
function(ps5_vk_wire_target)
    if(NOT TARGET crimsonskies)
        message(FATAL_ERROR "ps5-vk.cmake: no crimsonskies target to attach the PS5 layer to")
    endif()
    target_sources(crimsonskies PRIVATE ${PROSPERO_SUPPORT_SOURCES})
    target_include_directories(crimsonskies PRIVATE "${PS5_PORT_DIR}")
    target_include_directories(crimsonskies PRIVATE "$ENV{PACBREW}/include")   # curl, minizip (ps5_update.c)
    # xbox_d3d8 is off (no OpenGL), but xboxrecomp.h still includes d3d8_xbox.h, which
    # that target used to put on the path. The header alone (types, no GL).
    target_include_directories(crimsonskies PRIVATE "${PS5_PROJECT_DIR}/../xboxrecomp/src/d3d")
    target_include_directories(crimsonskies PRIVATE "${PS5_PROJECT_DIR}/../xboxrecomp/src/input")   # ps5-pad.c
    # Vulkan headers: RADV's release tree, where Burnout 3's ps5-game.cmake takes
    # them (src/game/CMakeLists.txt adds $RADV_ROOT/include, which may not exist).
    target_include_directories(crimsonskies PRIVATE "$ENV{RADV_ROOT}/.deps/native/radv-release/include")
    # No Vulkan loader on the console: renderer-vk's vk* calls become the pointers
    # ps5-vk.c fills from RADV's vk_icdGetInstanceProcAddr. Its sources only.
    get_filename_component(cs_vk_dir "${PS5_PROJECT_DIR}/../renderer-vk" ABSOLUTE)
    set_source_files_properties(
        "${cs_vk_dir}/nv2a_backend_vk.c" "${cs_vk_dir}/nv2a_vk_device.c"
        "${cs_vk_dir}/nv2a_vk_present.c" "${cs_vk_dir}/integration/cs_vk.c"
        "${cs_vk_dir}/overlay/overlay_vk.c"
        DIRECTORY "${PS5_PROJECT_DIR}/src/game"
        PROPERTIES COMPILE_OPTIONS "-include;${PS5_PORT_DIR}/ps5-vk.h")
    # The wrap names again, at target scope. The copy in CMAKE_EXE_LINKER_FLAGS above is
    # set while project() is still running; if a toolchain file sets that variable
    # wholesale later, the wraps would vanish silently. ld accepts --wrap=symbol more
    # than once, so carrying both costs nothing.
    target_link_options(crimsonskies PRIVATE ${PS5_WRAPS})
    # One known output path for build-ps5.sh to convert and sign, in a single- and a
    # multi-config generator's layout alike (the latter otherwise adds <CONFIG>/).
    set_target_properties(crimsonskies PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
    foreach(config "" _DEBUG _RELEASE _RELWITHDEBINFO _MINSIZEREL)
        set_target_properties(crimsonskies PROPERTIES
            "RUNTIME_OUTPUT_DIRECTORY${config}" "${CMAKE_BINARY_DIR}")
    endforeach()
    message(STATUS "PS5: ${CMAKE_PROJECT_NAME} -> ${CMAKE_BINARY_DIR}/crimsonskies, support layer in ${PS5_PORT_DIR} "
                   "(project ${PS5_PROJECT_DIR})")
endfunction()
cmake_language(DEFER DIRECTORY "${CMAKE_SOURCE_DIR}" CALL ps5_vk_wire_target)
