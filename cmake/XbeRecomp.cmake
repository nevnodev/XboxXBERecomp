# Original Xbox static recompilation: xbe_recomp, the host runtime and add_xbe_image()
include_guard(GLOBAL)
if(APPLE)
    enable_language(OBJCXX)  # the SDL host's speech (runtime/platform/sdl/speech_mac.mm)
endif()

get_filename_component(XBE_SDK_DIR ${CMAKE_CURRENT_LIST_DIR}/.. ABSOLUTE)
# build scripts find the SDK's xdk folder and THIRD_PARTY.txt through this
file(TO_NATIVE_PATH "${XBE_SDK_DIR}" XBE_SDK_DIR_NATIVE)
file(WRITE ${CMAKE_BINARY_DIR}/sdk_dir.txt "${XBE_SDK_DIR_NATIVE}\n")

include(FetchContent)
set(ZYDIS_BUILD_TOOLS OFF CACHE BOOL "" FORCE)
set(ZYDIS_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(ZYDIS_BUILD_DOXYGEN OFF CACHE BOOL "" FORCE)
FetchContent_Declare(zydis GIT_REPOSITORY https://github.com/zyantific/zydis.git GIT_TAG v4.1.1 GIT_SHALLOW TRUE)
FetchContent_Declare(tomlplusplus GIT_REPOSITORY https://github.com/marzer/tomlplusplus.git GIT_TAG v3.4.0 GIT_SHALLOW TRUE)
FetchContent_Declare(imgui GIT_REPOSITORY https://github.com/ocornut/imgui.git GIT_TAG v1.91.0 GIT_SHALLOW TRUE)
# SDL3 for controllers, static so it links into the exe
set(SDL_SHARED OFF CACHE BOOL "" FORCE)
set(SDL_STATIC ON CACHE BOOL "" FORCE)
set(SDL_TEST_LIBRARY OFF CACHE BOOL "" FORCE)
set(SDL_RENDER OFF CACHE BOOL "" FORCE)
set(SDL_GPU OFF CACHE BOOL "" FORCE)
set(SDL_CAMERA OFF CACHE BOOL "" FORCE)
FetchContent_Declare(SDL3 GIT_REPOSITORY https://github.com/libsdl-org/SDL.git GIT_TAG release-3.4.16 GIT_SHALLOW TRUE)
FetchContent_MakeAvailable(zydis tomlplusplus imgui SDL3)

# XBE_GAME_DLL, set by a game before including this: a release holds the runtime and the compiler, and the game's code
# is built on the player's PC into <exe>.dll (runtime/app/game_code.cpp, from TGP482's XboxXBE-Recomp, MIT). Without it
# the game's code links into its executable, as the launcher's whole build and the harness do.
if(XBE_GAME_DLL)
    # What the game needs to build its code on the player's PC (runtime/app/game_code.cpp), beside the executables: the
    # recompiler, clang and lld from the toolchain building this, the game's configs, the XDK layouts they include and the
    # headers the generated code includes
    set(XBE_COMPILER_DIR ${CMAKE_BINARY_DIR}/compiler)
    get_filename_component(XBE_LLVM_BIN ${CMAKE_CXX_COMPILER} DIRECTORY)
    # a game with a build per disc sets XBE_GAME_CONFIGS to this disc's (the hand-kept ones and what they include)
    if(NOT XBE_GAME_CONFIGS)
        file(GLOB XBE_GAME_CONFIGS CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/config/*.toml)
    endif()
    set(XBE_COMPILER_HEADERS ${XBE_SDK_DIR}/runtime/cpu/x86_ops.h ${XBE_SDK_DIR}/runtime/cpu/x86_context.h)
    file(GLOB XBE_FREESTANDING_HEADERS CONFIGURE_DEPENDS ${XBE_SDK_DIR}/runtime/cpu/freestanding/*)
    file(GLOB XBE_LAYOUTS CONFIGURE_DEPENDS ${XBE_SDK_DIR}/xdk/*/layout.toml)
    set(XBE_COPY_LAYOUTS)
    foreach(layout ${XBE_LAYOUTS})
        get_filename_component(build_dir ${layout} DIRECTORY)
        get_filename_component(build ${build_dir} NAME)
        list(APPEND XBE_COPY_LAYOUTS COMMAND ${CMAKE_COMMAND} -E make_directory ${XBE_COMPILER_DIR}/xdk/${build}
             COMMAND ${CMAKE_COMMAND} -E copy_if_different ${layout} ${XBE_COMPILER_DIR}/xdk/${build})
    endforeach()
    add_custom_target(compiler_files ALL
        COMMAND ${CMAKE_COMMAND} -E make_directory ${XBE_COMPILER_DIR}/config ${XBE_COMPILER_DIR}/include/cpu
                ${XBE_COMPILER_DIR}/include/freestanding
        COMMAND ${CMAKE_COMMAND} -E copy_if_different ${XBE_LLVM_BIN}/clang.exe ${XBE_LLVM_BIN}/lld-link.exe
                ${XBE_SDK_DIR}/tools/LLVM-LICENSE.txt ${XBE_COMPILER_DIR}
        COMMAND ${CMAKE_COMMAND} -E copy_if_different ${XBE_GAME_CONFIGS} ${XBE_COMPILER_DIR}/config
        COMMAND ${CMAKE_COMMAND} -E copy_if_different ${XBE_COMPILER_HEADERS} ${XBE_COMPILER_DIR}/include/cpu
        COMMAND ${CMAKE_COMMAND} -E copy_if_different ${XBE_FREESTANDING_HEADERS} ${XBE_COMPILER_DIR}/include/freestanding
        ${XBE_COPY_LAYOUTS}
        VERBATIM)
endif()

# x86 to C++ recompiler
file(GLOB XBE_RECOMP_SOURCES CONFIGURE_DEPENDS ${XBE_SDK_DIR}/tools/recomp/*.cpp)
add_executable(xbe_recomp ${XBE_RECOMP_SOURCES})
if(XBE_GAME_DLL)
    set_target_properties(xbe_recomp PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${XBE_COMPILER_DIR})
endif()
target_include_directories(xbe_recomp PRIVATE ${XBE_SDK_DIR}/runtime ${XBE_SDK_DIR}/tools/recomp)
target_compile_definitions(xbe_recomp PRIVATE _CRT_SECURE_NO_WARNINGS)
target_link_libraries(xbe_recomp PRIVATE Zydis tomlplusplus::tomlplusplus)

# XDK signature scanner that writes a new title's config
add_executable(xbe_symbols ${XBE_SDK_DIR}/tools/symbols/main.cpp)
target_include_directories(xbe_symbols PRIVATE ${XBE_SDK_DIR}/runtime)
target_compile_definitions(xbe_symbols PRIVATE _CRT_SECURE_NO_WARNINGS)
target_link_libraries(xbe_symbols PRIVATE Zydis tomlplusplus::tomlplusplus)

# XBE_SDL_HOST (macOS by default): a window, sound and controllers through SDL (runtime/platform/sdl), the GPU still
# the headless harness's renderer until a native backend exists; off, macOS and Linux build the headless harness's host
if(APPLE)
    option(XBE_SDL_HOST "macOS and Linux: the SDL window host instead of the headless one" ON)
    # the game's code built on the player's Mac at the first start, so a shared app holds none of it; off, it is linked in
    option(XBE_MAC_GAME_DYLIB "macOS: the game code a dylib the first start builds" ON)
else()
    option(XBE_SDL_HOST "macOS and Linux: the SDL window host instead of the headless one" OFF)
endif()

if(WIN32)
set(XBE_IMGUI_SOURCES
    ${imgui_SOURCE_DIR}/imgui.cpp
    ${imgui_SOURCE_DIR}/imgui_draw.cpp
    ${imgui_SOURCE_DIR}/imgui_tables.cpp
    ${imgui_SOURCE_DIR}/imgui_widgets.cpp
    ${imgui_SOURCE_DIR}/backends/imgui_impl_win32.cpp
    ${imgui_SOURCE_DIR}/backends/imgui_impl_dx12.cpp
    ${imgui_SOURCE_DIR}/backends/imgui_impl_dx11.cpp)
elseif(XBE_SDL_HOST)
    # the settings window: drawn by the Vulkan renderer, fed SDL's events by the host
    set(XBE_IMGUI_SOURCES ${imgui_SOURCE_DIR}/imgui.cpp ${imgui_SOURCE_DIR}/imgui_draw.cpp ${imgui_SOURCE_DIR}/imgui_tables.cpp
        ${imgui_SOURCE_DIR}/imgui_widgets.cpp ${imgui_SOURCE_DIR}/backends/imgui_impl_sdl3.cpp
        ${imgui_SOURCE_DIR}/backends/imgui_impl_vulkan.cpp)
    # ImGui 1.91.0's SDL3 backend predates SDL 3.2's renames (SDL_TRUE and the like)
    set_source_files_properties(${imgui_SOURCE_DIR}/backends/imgui_impl_sdl3.cpp PROPERTIES
        COMPILE_DEFINITIONS SDL_ENABLE_OLD_NAMES INCLUDE_DIRECTORIES "${sdl3_SOURCE_DIR}/include")
else()
    set(XBE_IMGUI_SOURCES)
endif()

# the settings window reads controllers from the runtime's SDL input (app::FeedPad), not XInput
set_source_files_properties(${imgui_SOURCE_DIR}/backends/imgui_impl_win32.cpp PROPERTIES
    COMPILE_DEFINITIONS IMGUI_IMPL_WIN32_DISABLE_GAMEPAD)

file(GLOB XBE_RUNTIME_SOURCES CONFIGURE_DEPENDS ${XBE_SDK_DIR}/runtime/*/*.cpp)
if(WIN32)
    list(FILTER XBE_RUNTIME_SOURCES EXCLUDE REGEX "/gpu/vulkan\\.cpp$")  # the SDL host's renderer, for now
endif()
# macOS and Linux, for now: the headless harness's host (no window, GPU, audio device or pad; sdk/harness/README.md)
# in place of the Windows-only parts, as harness/build.sh builds it. A native window, audio and GPU backend replace
# these stand ins one at a time.
if(NOT WIN32 AND XBE_SDL_HOST)
    # Windows-only parts out, the SDL host's in (platform/sdl: the window and its loop, sound, the Win32 names the
    # shared files use); the GPU is the headless null renderer (harness/null_backend.cpp) for now
    list(FILTER XBE_RUNTIME_SOURCES EXCLUDE REGEX
        "/app/main\\.cpp$|/app/splash\\.cpp$|/app/handover\\.cpp$|/app/system_info\\.cpp$|/app/screenshot\\.cpp$|/app/game_code\\.cpp$|/core/wheel\\.cpp$|/gpu/d3d12\\.cpp$|/gpu/d3d11\\.cpp$|/audio/xaudio2\\.cpp$")
    file(GLOB XBE_PLATFORM_SOURCES CONFIGURE_DEPENDS ${XBE_SDK_DIR}/runtime/platform/sdl/*.cpp)
    if(APPLE)  # VoiceOver and the system voice (speech_mac.mm)
        file(GLOB XBE_PLATFORM_MM CONFIGURE_DEPENDS ${XBE_SDK_DIR}/runtime/platform/sdl/*.mm)
        list(APPEND XBE_PLATFORM_SOURCES ${XBE_PLATFORM_MM})
    endif()
    list(APPEND XBE_RUNTIME_SOURCES ${XBE_PLATFORM_SOURCES})
    find_package(Threads REQUIRED)
    # the Vulkan renderer (gpu/vulkan.cpp): the Vulkan SDK's loader, headers, VMA and DXC (HLSL to SPIR-V). VULKAN_SDK
    # names it, else the newest under ~/VulkanSDK (LunarG's installer puts it there on a Mac)
    if(NOT DEFINED ENV{VULKAN_SDK} AND APPLE)
        file(GLOB XBE_VULKAN_SDKS $ENV{HOME}/VulkanSDK/*/macOS)
        list(SORT XBE_VULKAN_SDKS COMPARE NATURAL ORDER DESCENDING)
        list(GET XBE_VULKAN_SDKS 0 XBE_VULKAN_SDK)
        set(ENV{VULKAN_SDK} ${XBE_VULKAN_SDK})
    endif()
    find_package(Vulkan REQUIRED)
    get_filename_component(XBE_VULKAN_LIB_DIR ${Vulkan_LIBRARY} DIRECTORY)
    find_library(XBE_DXCOMPILER dxcompiler HINTS ${XBE_VULKAN_LIB_DIR} REQUIRED)
    message(STATUS "Vulkan: ${Vulkan_LIBRARY}, DXC: ${XBE_DXCOMPILER}")
elseif(NOT WIN32)
    list(FILTER XBE_RUNTIME_SOURCES EXCLUDE REGEX "/gpu/vulkan\\.cpp$")
    list(FILTER XBE_RUNTIME_SOURCES EXCLUDE REGEX
        "/runtime/app/|/core/input\\.cpp$|/core/wheel\\.cpp$|/gpu/d3d12\\.cpp$|/gpu/d3d11\\.cpp$|/gpu/d3d_common\\.cpp$|/audio/xaudio2\\.cpp$")
    file(GLOB XBE_HARNESS_SOURCES CONFIGURE_DEPENDS ${XBE_SDK_DIR}/harness/*.cpp)
    list(APPEND XBE_RUNTIME_SOURCES ${XBE_HARNESS_SOURCES})
    find_package(Threads REQUIRED)
endif()
# SDL's headers go to the input code alone (it is linked LINK_ONLY), so the generated sources' compile line stays the same
set_source_files_properties(${XBE_SDK_DIR}/runtime/core/input.cpp PROPERTIES INCLUDE_DIRECTORIES "${sdl3_SOURCE_DIR}/include")

# macOS: the SDL host as <target>.app, carrying what it needs to run on a Mac without the Vulkan SDK: the Vulkan loader,
# KosmicKrisp (Apple silicon) and MoltenVK (the x86_64 slice, and a fallback) as its drivers, found by the loader in
# Contents/Resources/vulkan/icd.d, and DXC for the shaders. launcher/icon.ico, when the game has one, is its icon.
function(xbe_mac_bundle target)
    set(info ${CMAKE_CURRENT_BINARY_DIR}/${target}-Info.plist)
    file(WRITE ${info} "<?xml version=\"1.0\" encoding=\"UTF-8\"?>
<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">
<plist version=\"1.0\"><dict>
<key>CFBundleExecutable</key><string>${target}</string>
<key>CFBundleIdentifier</key><string>io.github.xbe-recomp.${target}</string>
<key>CFBundleName</key><string>${target}</string>
<key>CFBundlePackageType</key><string>APPL</string>
<key>CFBundleShortVersionString</key><string>1.0</string>
<key>CFBundleVersion</key><string>1</string>
<key>CFBundleIconFile</key><string>${target}</string>
<key>LSMinimumSystemVersion</key><string>13.0</string>
<key>NSHighResolutionCapable</key><true/>
<key>GCSupportsControllerUserInteraction</key><true/>
</dict></plist>
")
    set_target_properties(${target} PROPERTIES MACOSX_BUNDLE ON MACOSX_BUNDLE_INFO_PLIST ${info}
        BUILD_RPATH "@executable_path/../Frameworks" INSTALL_RPATH "@executable_path/../Frameworks")
    set(lib ${XBE_VULKAN_LIB_DIR})
    set(app $<TARGET_BUNDLE_CONTENT_DIR:${target}>)
    set(icd ${CMAKE_CURRENT_BINARY_DIR}/${target}-icd)
    file(WRITE ${icd}/KosmicKrisp_icd.json "{\"file_format_version\": \"1.0.0\", \"ICD\": {\"library_path\": \"../../../Frameworks/libvulkan_kosmickrisp.dylib\", \"api_version\": \"1.4.0\"}}\n")
    file(WRITE ${icd}/MoltenVK_icd.json "{\"file_format_version\": \"1.0.0\", \"ICD\": {\"library_path\": \"../../../Frameworks/libMoltenVK.dylib\", \"api_version\": \"1.4.0\", \"is_portability_driver\": true}}\n")
    set(icon_cmd)
    if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/launcher/icon.ico)
        set(icon_cmd COMMAND sips -s format icns ${CMAKE_CURRENT_SOURCE_DIR}/launcher/icon.ico --out ${app}/Resources/${target}.icns)
    endif()
    add_custom_command(TARGET ${target} POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory ${app}/Frameworks ${app}/Resources/vulkan/icd.d
        COMMAND ${CMAKE_COMMAND} -E copy_if_different ${lib}/libvulkan.1.dylib ${lib}/libdxcompiler.dylib
                ${lib}/libvulkan_kosmickrisp.dylib ${lib}/libMoltenVK.dylib ${app}/Frameworks
        COMMAND ${CMAKE_COMMAND} -E copy_if_different ${icd}/KosmicKrisp_icd.json ${icd}/MoltenVK_icd.json
                ${app}/Resources/vulkan/icd.d
        ${icon_cmd}
        COMMAND codesign --force --sign - ${app}/..
        VERBATIM)
endfunction()

# XBE_MAC_GAME_DYLIB: the recompiled code left out of the executable, which exports the runtime and its overrides
# (weak, cpu/x86_ops.h) to the dylib the first start builds; the app carries what that build needs in
# Contents/Resources/compiler: xbe_recomp, the game's configs, the XDK layouts and the headers the code includes
function(xbe_mac_game_dylib target config gen_sources)
    get_target_property(sources ${target} SOURCES)
    list(REMOVE_ITEM sources ${gen_sources})
    set_target_properties(${target} PROPERTIES SOURCES "${sources}")
    target_compile_definitions(${target} PRIVATE XBE_GAME_DYLIB)
    target_link_options(${target} PRIVATE -Wl,-export_dynamic)
    set(app $<TARGET_BUNDLE_CONTENT_DIR:${target}>/Resources/compiler)
    file(GLOB configs CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/config/*.toml)
    file(GLOB layouts CONFIGURE_DEPENDS ${XBE_SDK_DIR}/xdk/*/layout.toml)
    set(copy_layouts)
    foreach(layout ${layouts})
        get_filename_component(dir ${layout} DIRECTORY)
        get_filename_component(build ${dir} NAME)
        list(APPEND copy_layouts COMMAND ${CMAKE_COMMAND} -E make_directory ${app}/xdk/${build}
             COMMAND ${CMAKE_COMMAND} -E copy_if_different ${layout} ${app}/xdk/${build})
    endforeach()
    add_dependencies(${target} xbe_recomp)
    add_custom_command(TARGET ${target} PRE_LINK
        COMMAND ${CMAKE_COMMAND} -E make_directory ${app}/config ${app}/include/cpu
        COMMAND ${CMAKE_COMMAND} -E copy_if_different $<TARGET_FILE:xbe_recomp> ${app}
        COMMAND ${CMAKE_COMMAND} -E copy_if_different ${configs} ${app}/config
        COMMAND ${CMAKE_COMMAND} -E copy_if_different ${XBE_SDK_DIR}/runtime/cpu/x86_ops.h ${XBE_SDK_DIR}/runtime/cpu/x86_context.h
                ${app}/include/cpu
        ${copy_layouts}
        VERBATIM)
endfunction()

# One executable per recompiled image: its code from config/<config> (partitions as that config sets them),
# the SDK runtime, XBE_HOST_SOURCES shared by every image of the game, and src/<game_dir> hooks only this image has.
function(add_xbe_image_dll target xbe config partitions game_dir)
    set(GEN ${CMAKE_CURRENT_SOURCE_DIR}/generated/${game_dir})
    set(GEN_SOURCES ${GEN}/x86_func_mapping.cpp)
    math(EXPR last "${partitions} - 1")
    foreach(i RANGE ${last})
        list(APPEND GEN_SOURCES ${GEN}/x86_recomp.${i}.cpp)
    endforeach()
    file(GLOB configs CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/config/*.toml ${XBE_SDK_DIR}/xdk/*/*.toml)
    add_custom_command(
        OUTPUT ${GEN}/codegen.stamp
        BYPRODUCTS ${GEN_SOURCES} ${GEN}/x86_recomp_shared.h ${GEN}/image_symbols.h ${GEN}/hook_exports.h
                   ${GEN}/exports.def ${GEN}/imports.def ${GEN}/code.lib
        COMMAND xbe_recomp config/${config} --xdk ${XBE_SDK_DIR}/xdk
        COMMAND ${XBE_LLVM_BIN}/lld-link.exe /lib /machine:x64 /def:${GEN}/imports.def /out:${GEN}/code.lib
        COMMAND ${CMAKE_COMMAND} -E touch ${GEN}/codegen.stamp
        DEPENDS xbe_recomp ${configs} ${CMAKE_CURRENT_SOURCE_DIR}/assets/${xbe}
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
        COMMENT "Recompiling ${xbe}"
        VERBATIM)
    add_custom_target(recompile_${target} DEPENDS ${GEN}/codegen.stamp)
    file(GLOB GAME_SOURCES CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/src/${game_dir}/*.cpp)
    # the xbe's SHA-1: the executable checks the game it finds is the release it was made from
    set(xbe_file ${CMAKE_CURRENT_SOURCE_DIR}/assets/${xbe})
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${xbe_file})
    file(SHA1 ${xbe_file} xbe_sha1)
    set(XBE_HASH ${CMAKE_CURRENT_BINARY_DIR}/${target}_xbe.cpp)
    file(CONFIGURE OUTPUT ${XBE_HASH} CONTENT "extern const char kImageSha1[] = \"${xbe_sha1}\";\n")
    add_executable(${target} WIN32 ${XBE_RUNTIME_SOURCES} ${XBE_HOST_SOURCES} ${GAME_SOURCES} ${XBE_IMGUI_SOURCES} ${XBE_HASH})
    add_dependencies(${target} recompile_${target} compiler_files)
    # the import library of what the executable exports to its DLL goes to the compiler folder
    set_target_properties(${target} PROPERTIES ENABLE_EXPORTS ON ARCHIVE_OUTPUT_DIRECTORY ${XBE_COMPILER_DIR})
    target_include_directories(${target} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src ${XBE_SDK_DIR}/runtime ${GEN})
    target_include_directories(${target} SYSTEM PRIVATE ${imgui_SOURCE_DIR})
    target_compile_options(${target} PRIVATE -fno-strict-aliasing)
    target_compile_definitions(${target} PRIVATE XBE_GAME_DLL UNICODE _UNICODE _CRT_SECURE_NO_WARNINGS)
    target_link_libraries(${target} PRIVATE tomlplusplus::tomlplusplus $<LINK_ONLY:SDL3::SDL3-static> d3d12 d3d11 dinput8 dxgi dxguid d3dcompiler xaudio2 ole32 windowscodecs dbghelp winmm dwmapi ws2_32)
    target_link_libraries(${target} PRIVATE ${GEN}/code.lib delayimp)
    target_link_options(${target} PRIVATE -fuse-ld=lld -g -Wl,/delayload:${target}.dll)

    # without a C runtime: the executable passes on what the code calls
    add_library(${target}_code SHARED ${GEN_SOURCES})
    set_target_properties(${target}_code PROPERTIES OUTPUT_NAME ${target} CXX_EXTENSIONS OFF)
    set_source_files_properties(${GEN_SOURCES} PROPERTIES GENERATED TRUE)
    add_dependencies(${target}_code recompile_${target})
    target_include_directories(${target}_code PRIVATE ${XBE_SDK_DIR}/runtime ${GEN})
    target_include_directories(${target}_code SYSTEM PRIVATE ${XBE_SDK_DIR}/runtime/cpu/freestanding)
    target_compile_definitions(${target}_code PRIVATE X86_GAME_CODE)
    target_compile_options(${target}_code PRIVATE -fms-compatibility-version=19.40 -O2 -fno-strict-aliasing -nostdinc
        -nostdinc++ -w)
    target_link_libraries(${target}_code PRIVATE ${target})
    target_link_options(${target}_code PRIVATE -fuse-ld=lld -Wl,/noentry,/nodefaultlib,/opt:noicf
        -Wl,/def:${GEN}/exports.def)
    # a stamp from an earlier build on the executable's first start would outrank this DLL
    add_custom_command(TARGET ${target}_code POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E rm -f ${XBE_COMPILER_DIR}/work/${target}/built.txt)
endfunction()

# Expects assets/<xbe> and the config's out = "generated/<game_dir>". At run time the game may be a disc image instead.
function(add_xbe_image target xbe config partitions game_dir)
    if(XBE_GAME_DLL)
        add_xbe_image_dll(${target} ${xbe} ${config} ${partitions} ${game_dir})
        return()
    endif()
    set(GEN ${CMAKE_CURRENT_SOURCE_DIR}/generated/${game_dir})
    set(GEN_SOURCES ${GEN}/x86_func_mapping.cpp)
    math(EXPR last "${partitions} - 1")
    foreach(i RANGE ${last})
        list(APPEND GEN_SOURCES ${GEN}/x86_recomp.${i}.cpp)
    endforeach()
    file(GLOB configs CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/config/*.toml ${XBE_SDK_DIR}/xdk/*/*.toml)
    add_custom_command(
        OUTPUT ${GEN}/codegen.stamp
        BYPRODUCTS ${GEN_SOURCES} ${GEN}/x86_recomp_shared.h ${GEN}/image_symbols.h
        COMMAND xbe_recomp config/${config} --xdk ${XBE_SDK_DIR}/xdk
        COMMAND ${CMAKE_COMMAND} -E touch ${GEN}/codegen.stamp
        DEPENDS xbe_recomp ${configs} ${CMAKE_CURRENT_SOURCE_DIR}/assets/${xbe}
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
        COMMENT "Recompiling ${xbe}"
        VERBATIM)
    add_custom_target(recompile_${target} DEPENDS ${GEN}/codegen.stamp)
    set_source_files_properties(${GEN_SOURCES} PROPERTIES GENERATED TRUE
        COMPILE_OPTIONS "-O2;-fno-strict-aliasing;-Wno-unused-label;-Wno-parentheses-equality;-Wno-unused-variable")
    file(GLOB GAME_SOURCES CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/src/${game_dir}/*.cpp)
    # the xbe's SHA-1: the executable checks the game it finds is the release it was made from
    set(xbe_file ${CMAKE_CURRENT_SOURCE_DIR}/assets/${xbe})
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${xbe_file})
    file(SHA1 ${xbe_file} xbe_sha1)
    set(XBE_HASH ${CMAKE_CURRENT_BINARY_DIR}/${target}_xbe.cpp)
    file(CONFIGURE OUTPUT ${XBE_HASH} CONTENT "extern const char kImageSha1[] = \"${xbe_sha1}\";\n")
    add_executable(${target} WIN32 ${XBE_RUNTIME_SOURCES} ${XBE_HOST_SOURCES} ${GAME_SOURCES} ${GEN_SOURCES} ${XBE_IMGUI_SOURCES} ${XBE_HASH})
    add_dependencies(${target} recompile_${target})
    target_include_directories(${target} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src ${XBE_SDK_DIR}/runtime ${GEN})
    target_include_directories(${target} SYSTEM PRIVATE ${imgui_SOURCE_DIR})
    target_compile_options(${target} PRIVATE -fno-strict-aliasing)
    if(NOT WIN32 AND XBE_SDL_HOST)
        # the SDL host (above): its Win32 names first, then the harness's for the rest (winsock2.h, dxgiformat.h)
        target_include_directories(${target} BEFORE PRIVATE ${XBE_SDK_DIR}/runtime/platform/sdl)
        target_include_directories(${target} PRIVATE ${XBE_SDK_DIR}/harness ${XBE_SDK_DIR}/harness/compat)
        target_compile_definitions(${target} PRIVATE XBE_SDL_HOST XBE_RAW_VERTICES=0 XBE_RENDER_THREAD=0)
        if(APPLE AND XBE_MAC_GAME_DYLIB)
            xbe_mac_game_dylib(${target} ${config} "${GEN_SOURCES}")
        endif()
        target_link_libraries(${target} PRIVATE tomlplusplus::tomlplusplus SDL3::SDL3-static Threads::Threads
            Vulkan::Vulkan ${XBE_DXCOMPILER})
        target_include_directories(${target} SYSTEM PRIVATE ${Vulkan_INCLUDE_DIRS})
        set_target_properties(${target} PROPERTIES WIN32_EXECUTABLE OFF)
        if(APPLE)
            xbe_mac_bundle(${target})
            target_link_libraries(${target} PRIVATE "-framework AppKit" "-framework AVFoundation")
        else()
            set_target_properties(${target} PROPERTIES BUILD_RPATH ${XBE_VULKAN_LIB_DIR})
        endif()
        return()
    elseif(NOT WIN32)
        # the harness host (above): its stand ins for the Win32 names, the defaults harness/build.sh builds with
        target_include_directories(${target} PRIVATE ${XBE_SDK_DIR}/harness ${XBE_SDK_DIR}/harness/compat)
        target_compile_definitions(${target} PRIVATE XBE_RAW_VERTICES=0 XBE_RENDER_THREAD=0)
        target_link_libraries(${target} PRIVATE tomlplusplus::tomlplusplus Threads::Threads)
        return()
    endif()
    target_compile_definitions(${target} PRIVATE UNICODE _UNICODE _CRT_SECURE_NO_WARNINGS)
    target_link_libraries(${target} PRIVATE tomlplusplus::tomlplusplus $<LINK_ONLY:SDL3::SDL3-static> d3d12 d3d11 dinput8 dxgi dxguid d3dcompiler xaudio2 ole32 windowscodecs dbghelp winmm dwmapi ws2_32)
    # lld keeps the recompiled weak functions overridable by the host ones
    target_link_options(${target} PRIVATE -fuse-ld=lld -g)
endfunction()
