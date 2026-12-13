cmake_minimum_required(VERSION 3.20)
project(ViceCrash VERSION 1.2.0 LANGUAGES CXX RC)

if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "ViceCrash is x64 only (configure with -A x64)")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
# Everything lands in bin/, so ViceCrashUI.exe sits next to ViceCrash.asi as it must when installed.
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "$<1:${CMAKE_BINARY_DIR}/bin>")
add_compile_definitions(UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX VICECRASH_VERSION="${PROJECT_VERSION}")
set(WARNINGS /W4 /WX /permissive- /EHsc /utf-8)

function(vc_version_resource target filename filetype description)
    set(VC_FILENAME "${filename}")
    set(VC_FILETYPE "${filetype}")
    set(VC_DESCRIPTION "${description}")
    set(VC_ICON "${CMAKE_CURRENT_SOURCE_DIR}/assets/app.ico")
    set(rc "${CMAKE_CURRENT_BINARY_DIR}/gen/${target}.rc")
    configure_file(src/common/version.rc.in "${rc}" @ONLY)
    target_sources(${target} PRIVATE "${rc}")
endfunction()

include(FetchContent)
FetchContent_Declare(imgui
    GIT_REPOSITORY https://github.com/ocornut/imgui.git
    GIT_TAG v1.91.9b-docking
    GIT_SHALLOW TRUE)
FetchContent_MakeAvailable(imgui)

add_library(imgui STATIC
    ${imgui_SOURCE_DIR}/imgui.cpp
    ${imgui_SOURCE_DIR}/imgui_draw.cpp
    ${imgui_SOURCE_DIR}/imgui_tables.cpp
    ${imgui_SOURCE_DIR}/imgui_widgets.cpp
    ${imgui_SOURCE_DIR}/backends/imgui_impl_win32.cpp
    ${imgui_SOURCE_DIR}/backends/imgui_impl_dx11.cpp)
target_include_directories(imgui SYSTEM PUBLIC ${imgui_SOURCE_DIR} ${imgui_SOURCE_DIR}/backends)

# ---------------------------------------------------------------- in-process catcher
add_library(vicecrash_asi SHARED
    src/asi/main.cpp src/asi/crash.cpp src/asi/report.cpp src/asi/d3d12_hook.cpp)
set_target_properties(vicecrash_asi PROPERTIES OUTPUT_NAME ViceCrash PREFIX "" SUFFIX ".asi")
target_include_directories(vicecrash_asi PRIVATE src/common)
target_compile_options(vicecrash_asi PRIVATE ${WARNINGS})
target_link_libraries(vicecrash_asi PRIVATE dbghelp dxgi dxguid advapi32 bcrypt)
target_link_options(vicecrash_asi PRIVATE /WX)
vc_version_resource(vicecrash_asi ViceCrash.asi VFT_DLL "ViceCrash crash catcher")

# ---------------------------------------------------------------- viewer
add_library(vccore STATIC src/ui/report.cpp src/ui/diagnosis_rules.cpp src/ui/preflight.cpp src/ui/load.cpp)
target_include_directories(vccore PUBLIC src/ui PRIVATE src/common)
target_compile_options(vccore PRIVATE ${WARNINGS})

add_executable(ViceCrashUI WIN32 src/ui/main.cpp)
target_include_directories(ViceCrashUI PRIVATE src/common)
target_compile_options(ViceCrashUI PRIVATE ${WARNINGS})
target_link_libraries(ViceCrashUI PRIVATE vccore imgui d3d11 d3dcompiler dwmapi shell32 ole32)
# 0x800: static imports load from System32 only, never from the (game) folder the exe sits in.
target_link_options(ViceCrashUI PRIVATE /WX /DEPENDENTLOADFLAG:0x800)
vc_version_resource(ViceCrashUI ViceCrashUI.exe VFT_APP "ViceCrash diagnostic viewer")

# ---------------------------------------------------------------- hardware fault test
# Removes the real GPU device on purpose, so it is run by hand and is not part of ctest.
add_executable(ViceCrashFaultTest tools/dred_fault_test.cpp)
target_compile_options(ViceCrashFaultTest PRIVATE ${WARNINGS})
target_link_libraries(ViceCrashFaultTest PRIVATE vccore d3d12 dxgi dxguid d3dcompiler dbghelp)
target_link_options(ViceCrashFaultTest PRIVATE /WX)
add_dependencies(ViceCrashFaultTest vicecrash_asi ViceCrashUI)

# ---------------------------------------------------------------- tests
enable_testing()

add_library(test_mod SHARED tests/test_mod.cpp)
set_target_properties(test_mod PROPERTIES PREFIX "" SUFFIX ".asi" MSVC_RUNTIME_LIBRARY "MultiThreadedDLL")
target_compile_options(test_mod PRIVATE ${WARNINGS} /Zi)
target_link_options(test_mod PRIVATE /DEBUG /PDBALTPATH:test_mod.pdb)

add_executable(crash_test tests/crash_test.cpp)
target_include_directories(crash_test PRIVATE src/common)
target_compile_options(crash_test PRIVATE ${WARNINGS})
target_link_libraries(crash_test PRIVATE vccore d3d12 dxgi dxguid bcrypt)

add_executable(preflight_scan tests/preflight_scan.cpp)
target_compile_options(preflight_scan PRIVATE ${WARNINGS})
target_link_libraries(preflight_scan PRIVATE vccore)

foreach(scenario rules av stack heap handled tdr plugin infoqueue)
    add_test(NAME crash_test_${scenario}
        COMMAND crash_test ${scenario} $<TARGET_FILE:vicecrash_asi> $<TARGET_FILE:test_mod>)
    set_tests_properties(crash_test_${scenario} PROPERTIES TIMEOUT 120)
endforeach()
add_test(NAME preflight_scan COMMAND preflight_scan $<TARGET_FILE:test_mod>)
set_tests_properties(preflight_scan PROPERTIES TIMEOUT 60)
