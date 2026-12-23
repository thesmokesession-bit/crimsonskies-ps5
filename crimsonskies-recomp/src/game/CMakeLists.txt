# Crimson Skies: High Road to Revenge - recompiled game executable
#
# The generated code under recomp/gen/ is produced by ../regen.sh and is not
# committed. This target wires it to the xboxrecomp runtime.

set(CS_GAME_SOURCES
    main.c
    recomp_manual.c
    cs_widescreen.c
    cs_hle_hooks.c  # HLE L0: D3D8 _gen wrappers (RECOMP_HLE, default off)
    cs_qol.c        # settings.ini, intro skip, Discord status
)
# Online layer (phase5-online/README.md): System Link + room-code internet play.
set(CS_ONLINE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../../phase5-online")
# cs_xnet.c builds from here too (not a copy in src/game) so a stale copy can't be built
list(APPEND CS_GAME_SOURCES ${CS_ONLINE_DIR}/cs_xnet.c ${CS_ONLINE_DIR}/xnet_host.c ${CS_ONLINE_DIR}/netlink.c)

file(GLOB CS_RECOMP_SOURCES CONFIGURE_DEPENDS
     "${CMAKE_CURRENT_SOURCE_DIR}/recomp/gen/*.c")

add_executable(crimsonskies ${CS_GAME_SOURCES} ${CS_RECOMP_SOURCES})

target_link_libraries(crimsonskies PRIVATE xboxrecomp)

# Vulkan NV2A back end (renderer-vk), used at run time with RECOMP_RENDERER=vk.
option(CS_RENDERER_VK "Build the Vulkan NV2A back end (RECOMP_RENDERER=vk)" OFF)
if(CS_RENDERER_VK)
    set(CS_VK_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../../renderer-vk")
    target_sources(crimsonskies PRIVATE
        ${CS_VK_DIR}/integration/cs_vk.c
        ${CS_VK_DIR}/nv2a_backend_vk.c
        ${CS_VK_DIR}/nv2a_vk_device.c
        ${CS_VK_DIR}/nv2a_vk_present.c
        # the remaster settings menu (renderer-vk/overlay, F1 / touchpad in game)
        ${CS_VK_DIR}/overlay/overlay_ui.c
        ${CS_VK_DIR}/overlay/overlay_draw.c
        ${CS_VK_DIR}/overlay/overlay_vk.c
        ${CS_VK_DIR}/overlay/overlay_game.c
        ${CS_VK_DIR}/overlay/overlay_codex.c)   # Codex tab, read from the player's data.zip
    target_include_directories(crimsonskies PRIVATE
        ${CS_VK_DIR} ${CS_VK_DIR}/shaders ${CS_VK_DIR}/integration
        ${XBOXRECOMP_DIR}/src/kernel ${XBOXRECOMP_DIR}/src/apu ${XBOXRECOMP_DIR}/src/input)
    target_compile_definitions(crimsonskies PRIVATE CS_RENDERER_VK CS_OVERLAY)
    if(PS5_PORT_DIR)
        # ps5/ps5-vk.cmake: Vulkan is RADV, linked whole by ps5/link-vk.sh.
        target_include_directories(crimsonskies PRIVATE "$ENV{RADV_ROOT}/include")
    else()
        find_package(Vulkan REQUIRED)
        target_link_libraries(crimsonskies PRIVATE Vulkan::Vulkan)
    endif()
endif()

# Release package (phase7-pc): first-run "locate your disc" picker, defaults
# for a double-clicked app, log in the user folder; no console on Windows.
option(CS_RELEASE "Release build: first-run disc picker and release defaults" OFF)
if(CS_RELEASE)
    target_sources(crimsonskies PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/../../../phase7-pc/cs_firstrun.c)
    target_compile_definitions(crimsonskies PRIVATE CS_RELEASE)
    if(WIN32)
        set_target_properties(crimsonskies PROPERTIES WIN32_EXECUTABLE ON)
        target_link_libraries(crimsonskies PRIVATE comdlg32)
    endif()
endif()

target_include_directories(crimsonskies PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CS_ONLINE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/recomp/gen
    ${XBOXRECOMP_DIR}/include
)

if(WIN32)
    target_link_libraries(crimsonskies PRIVATE d3d11 dxgi dxguid winmm dbghelp ws2_32)
    if(MINGW)
        target_link_libraries(crimsonskies PRIVATE xinput1_4)
    else()
        target_link_libraries(crimsonskies PRIVATE xinput)
    endif()
    if(MSVC)
        target_link_options(crimsonskies PRIVATE /LARGEADDRESSAWARE)
        # the generated translation units are ~5 MB each
        target_compile_options(crimsonskies PRIVATE /bigobj)
    endif()
endif()

if(NOT WIN32)
    target_link_libraries(crimsonskies PRIVATE pthread)   # xnet_host.c rendezvous thread
endif()

if(APPLE)
    # Non-PIE: the crash reporter prints host addresses, and an absolute
    # address is what `atos -o crimsonskies <addr>` resolves without a slide.
    target_link_options(crimsonskies PRIVATE -Wl,-no_pie)
endif()

if(NOT MSVC)
    target_compile_options(crimsonskies PRIVATE
        -Wno-unused-variable -Wno-unused-label -Wno-unused-but-set-variable
        -Wno-unused-function -Wno-parentheses -Wno-pointer-sign)
endif()
