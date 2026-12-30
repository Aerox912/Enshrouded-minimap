cmake_minimum_required(VERSION 3.25)
project(enshrouded_minimap LANGUAGES CXX)
set(SF "" CACHE PATH "ShroudForge checkout with native map and overlay support")
set(native "${SF}/modules/game-runtime/native")
set(bridge "${SF}/modules/mod-runtime/native_bridge")
if(NOT MSVC OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8 OR NOT EXISTS "${bridge}/shroudforge_mod_native.h")
    message(FATAL_ERROR "Use MSVC x64 and set SF to the ShroudForge source directory")
endif()
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_MSVC_RUNTIME_LIBRARY MultiThreaded)
add_library(minimap_mod SHARED src/shroudforge_backend.cpp src/minimap_core.cpp
    src/minimap_assets.cpp src/minimap_activation_guard.cpp)
target_include_directories(minimap_mod PRIVATE src ../src "${bridge}" "${native}/abi")
target_link_libraries(minimap_mod PRIVATE bcrypt advapi32)

set(package "${CMAKE_BINARY_DIR}/mods/minimap_mod")
set_target_properties(minimap_mod PROPERTIES RUNTIME_OUTPUT_DIRECTORY_RELEASE "${package}")
foreach(file mod.json extended.mod.json native-plugin.ini CREDITS.md README.md LICENSE-ShroudForge.txt
             realmap-provenance.json src/mod.lua)
    configure_file("package/${file}" "${package}/${file}" COPYONLY)
endforeach()
configure_file(../LICENSE "${package}/LICENSE" COPYONLY)
foreach(file embervale_fowr.bin embervale_minimap_frame.rgba embervale_minimap_icons.bin
             embervale_minimap_square_frame.rgba embervale_player_arrow.rgba embervale_pois.bin
             embervale_realmap_1280.rgba embervale_realmap_default_2048.rgba)
    configure_file("../assets/${file}" "${package}/${file}" COPYONLY)
endforeach()
foreach(program minimap_effects minimap_terrain)
    configure_file("shaders/${program}.frag.spv" "${package}/shroudforge/${program}.frag.spv" COPYONLY)
endforeach()

option(BUILD_TESTING "Build the host integration fixture against a built ShroudForge tree" OFF)
if(BUILD_TESTING)
    enable_testing()
    set(SF_BUILD "${SF}/build/native-runtime" CACHE PATH "ShroudForge native build directory")
    add_executable(overlay_check tests/overlay.cpp
        "${native}/map/read_map_frame.cpp" "${native}/graphics/render_overlay.cpp"
        "${native}/graphics/notification_overlay.cpp" "${native}/engine-hooks/owned_executable_span.cpp"
        "${native}/host/executable_span_validation.cpp" "${native}/engine-hooks/owned_span_proof.cpp")
    target_compile_definitions(overlay_check PRIVATE KFC_RUNTIME_BUILD NOMINMAX WIN32_LEAN_AND_MEAN)
    target_include_directories(overlay_check PRIVATE "${native}" "${native}/json/include"
        "${SF}/modules" "${bridge}" "${native}/json/single_include")
    target_link_libraries(overlay_check PRIVATE
        "${SF_BUILD}/modules/game-runtime/native/Release/shroudforge-overlay-shader.lib"
        "${SF_BUILD}/_deps/sf_spirv_tools-build/source/Release/SPIRV-Tools.lib")
    add_dependencies(overlay_check minimap_mod)
    foreach(mode candidate missing3 missing6 missing7)
        add_test(NAME "overlay_${mode}" COMMAND overlay_check "${package}" "$<TARGET_FILE:minimap_mod>" ${mode})
    endforeach()
endif()
