cmake_minimum_required(VERSION 3.20)
project(XGshell VERSION 1.0.0 LANGUAGES CXX)

include(GNUInstallDirs)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
include(CheckCXXSourceCompiles)
check_cxx_source_compiles("#include <expected>
#include <bit>
int main() { std::expected<int,int> n{1}; return std::byteswap(*n); }" XGSHELL_CPP23)
if(NOT XGSHELL_CPP23)
    message(FATAL_ERROR "Use a C++23 compiler and standard library with expected and byteswap (GCC 12+).")
endif()
set(XGSHELL_REVISION "" CACHE STRING "Full source commit")
if(NOT XGSHELL_REVISION)
    if(EXISTS "${CMAKE_SOURCE_DIR}/REVISION")
        file(STRINGS "${CMAKE_SOURCE_DIR}/REVISION" XGSHELL_REVISION LIMIT_COUNT 1)
    elseif(EXISTS "${CMAKE_SOURCE_DIR}/.git")
        execute_process(COMMAND git rev-parse HEAD WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
                        OUTPUT_VARIABLE XGSHELL_REVISION OUTPUT_STRIP_TRAILING_WHITESPACE)
    endif()
endif()
if(NOT XGSHELL_REVISION MATCHES "^[0-9a-f]+$")
    set(XGSHELL_REVISION unknown)
endif()
add_compile_definitions(XGSHELL_BUILD="${PROJECT_VERSION}-rc1+${XGSHELL_REVISION}")
option(XGSHELL_PACKAGE "Require all release codecs" OFF)

macro(xgshell_option new_name legacy_name doc default_val)
    if(DEFINED ${legacy_name} AND NOT DEFINED ${new_name})
        set(${new_name} "${${legacy_name}}" CACHE BOOL "${doc}")
    else()
        option(${new_name} "${doc}" ${default_val})
    endif()
endmacro()

xgshell_option(XGSHELL_CLIENT XGSHELL_BUILD_CLIENT "Build the Qt6 desktop client binary" ON)
xgshell_option(XGSHELL_SERVER XGSHELL_BUILD_SERVER "Build the remote X11 server binary" ON)
xgshell_option(XGSHELL_LZ4 XGSHELL_ENABLE_LZ4 "Enable LZ4 compression when available" ON)
xgshell_option(XGSHELL_ZSTD XGSHELL_ENABLE_ZSTD "Enable Zstd compression when available" ON)
xgshell_option(XGSHELL_JPEG XGSHELL_ENABLE_JPEG "Enable libjpeg-turbo fast-motion video mode when available" ON)
xgshell_option(XGSHELL_STRICT_WARNINGS XGSHELL_WERROR "Treat compiler warnings as errors" ON)
option(XGSHELL_SANITIZERS "Enable AddressSanitizer and UndefinedBehaviorSanitizer" OFF)
xgshell_option(XGSHELL_CLANG_TIDY XGSHELL_ENABLE_CLANG_TIDY "Run clang-tidy during compilation" OFF)
xgshell_option(XGSHELL_BENCHMARKS XGSHELL_BUILD_BENCHMARKS "Build micro, e2e, and security benchmarks" OFF)

if(XGSHELL_CLANG_TIDY)
    find_program(XGSHELL_CLANG_TIDY_EXE NAMES clang-tidy)
    if(XGSHELL_CLANG_TIDY_EXE)
        set(CMAKE_CXX_CLANG_TIDY "${XGSHELL_CLANG_TIDY_EXE}")
    else()
        message(FATAL_ERROR "XGSHELL_CLANG_TIDY is ON but clang-tidy was not found")
    endif()
endif()

if(NOT XGSHELL_CLIENT AND NOT XGSHELL_SERVER)
    message(FATAL_ERROR "Enable at least one of XGSHELL_CLIENT or XGSHELL_SERVER")
endif()

find_package(Threads REQUIRED)
if(XGSHELL_SERVER)
    find_package(X11 REQUIRED COMPONENTS Xcomposite Xdamage Xfixes Xrender Xext Xtst)
endif()
if(XGSHELL_CLIENT)
    find_package(Qt6 REQUIRED COMPONENTS Core Gui Widgets OpenGL OpenGLWidgets)
endif()

add_library(xgshell_warnings INTERFACE)
target_compile_definitions(xgshell_warnings INTERFACE
    QT_NO_KEYWORDS
    $<$<CONFIG:Release>:_FORTIFY_SOURCE=3>
)
target_compile_options(xgshell_warnings INTERFACE
    -Wall -Wextra -Wpedantic -Wshadow -Wformat=2 -Wformat-security -Wundef -Wnull-dereference
    -Wdouble-promotion -Wimplicit-fallthrough -Wcast-align=strict -Wnon-virtual-dtor -Woverloaded-virtual
    -fPIC
    $<$<CXX_COMPILER_ID:GNU>:-Wlogical-op -Wduplicated-cond -Wduplicated-branches>
    $<$<BOOL:${XGSHELL_STRICT_WARNINGS}>:-Werror>
    $<$<CONFIG:Release>:-fstack-protector-strong -fstack-clash-protection -ftrivial-auto-var-init=pattern>
    $<$<BOOL:${XGSHELL_SANITIZERS}>:-fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=all>
)
target_link_options(xgshell_warnings INTERFACE
    $<$<CONFIG:Release>:-Wl,-z,relro -Wl,-z,now>
    $<$<AND:$<CONFIG:Release>,$<NOT:$<BOOL:${XGSHELL_SANITIZERS}>>,$<STREQUAL:$<TARGET_PROPERTY:TYPE>,EXECUTABLE>>:-pie>
    $<$<BOOL:${XGSHELL_SANITIZERS}>:-fsanitize=address,undefined>
)

# GCC 16 diagnoses compiler-generated branches of nothrow array new in these files.
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND CMAKE_CXX_COMPILER_VERSION VERSION_GREATER_EQUAL 16)
    set_property(SOURCE src/protocol/block_codec.cpp src/server/screen_capture.cpp
                 APPEND PROPERTY COMPILE_OPTIONS -Wno-error=duplicated-branches)
endif()

find_program(XGSHELL_CPPCHECK_EXE NAMES cppcheck)
if(XGSHELL_CPPCHECK_EXE)
    add_custom_target(xgshell-cppcheck
        COMMAND "${XGSHELL_CPPCHECK_EXE}" --enable=warning,performance,portability --std=c++23
                --inline-suppr --error-exitcode=1
                -I "${CMAKE_CURRENT_SOURCE_DIR}/include"
                -I "${CMAKE_CURRENT_SOURCE_DIR}/src"
                "${CMAKE_CURRENT_SOURCE_DIR}/src"
                "${CMAKE_CURRENT_SOURCE_DIR}/include"
        COMMENT "Running cppcheck static analysis"
        VERBATIM
    )
endif()

add_library(xgshell_common
    src/common/child_process.cpp
    src/common/host_quota.cpp
    src/common/terminal_ui.cpp
)
target_include_directories(xgshell_common PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include PRIVATE src)
target_compile_features(xgshell_common PUBLIC cxx_std_23)
target_link_libraries(xgshell_common PRIVATE xgshell_warnings)

add_library(xgshell_protocol
    src/protocol/block_codec.cpp
    src/protocol/jpeg_codec.cpp
    src/protocol/session_codec.cpp
    src/protocol/transfer.cpp
    src/protocol/wire.cpp
)
target_include_directories(xgshell_protocol PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include PRIVATE src)
target_compile_features(xgshell_protocol PUBLIC cxx_std_23)
target_link_libraries(xgshell_protocol PRIVATE xgshell_warnings Threads::Threads)

if(XGSHELL_LZ4)
    find_path(LZ4_INCLUDE_DIR NAMES lz4.h)
    find_library(LZ4_LIBRARY NAMES lz4)
    if(LZ4_INCLUDE_DIR AND LZ4_LIBRARY)
        target_include_directories(xgshell_protocol PRIVATE "${LZ4_INCLUDE_DIR}")
        target_link_libraries(xgshell_protocol PRIVATE "${LZ4_LIBRARY}")
        target_compile_definitions(xgshell_protocol PRIVATE XGSHELL_HAVE_LZ4)
    else()
        message(STATUS "LZ4 development files unavailable. Building without LZ4.")
    endif()
endif()

if(XGSHELL_ZSTD)
    find_path(ZSTD_INCLUDE_DIR NAMES zstd.h)
    find_library(ZSTD_LIBRARY NAMES zstd)
    if(ZSTD_INCLUDE_DIR AND ZSTD_LIBRARY)
        target_include_directories(xgshell_protocol PRIVATE "${ZSTD_INCLUDE_DIR}")
        target_link_libraries(xgshell_protocol PRIVATE "${ZSTD_LIBRARY}")
        target_compile_definitions(xgshell_protocol PRIVATE XGSHELL_HAVE_ZSTD)
    else()
        message(STATUS "Zstd development files unavailable. Building without Zstd.")
    endif()
endif()

if(XGSHELL_JPEG)
    find_path(JPEG_INCLUDE_DIR NAMES jpeglib.h)
    find_library(JPEG_LIBRARY NAMES jpeg)
    if(JPEG_INCLUDE_DIR AND JPEG_LIBRARY)
        target_include_directories(xgshell_protocol PRIVATE "${JPEG_INCLUDE_DIR}")
        target_link_libraries(xgshell_protocol PRIVATE "${JPEG_LIBRARY}")
        target_compile_definitions(xgshell_protocol PRIVATE XGSHELL_HAVE_JPEG)
    else()
        message(STATUS "JPEG development files unavailable. Building without fast-motion video codec.")
    endif()
endif()

if(XGSHELL_PACKAGE)
    foreach(codec LZ4 ZSTD JPEG)
        if(NOT XGSHELL_${codec} OR NOT ${codec}_INCLUDE_DIR OR NOT ${codec}_LIBRARY)
            message(FATAL_ERROR "Package requires ${codec} development files")
        endif()
    endforeach()
endif()

add_library(xgshell_audio
    src/audio/audio_codec.cpp
    src/audio/audio_device.cpp
)
target_include_directories(xgshell_audio PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include PRIVATE src)
target_compile_features(xgshell_audio PUBLIC cxx_std_23)
target_link_libraries(xgshell_audio PUBLIC xgshell_protocol PRIVATE xgshell_common Threads::Threads ${CMAKE_DL_LIBS} xgshell_warnings)
if(ZSTD_INCLUDE_DIR AND ZSTD_LIBRARY)
    target_include_directories(xgshell_audio PRIVATE "${ZSTD_INCLUDE_DIR}")
    target_link_libraries(xgshell_audio PRIVATE "${ZSTD_LIBRARY}")
    target_compile_definitions(xgshell_audio PRIVATE XGSHELL_HAVE_ZSTD)
endif()

add_library(xgshell_transport
    src/transport/bootstrap.cpp
    src/transport/session_controller.cpp
    src/transport/ssh_channel.cpp
)
target_include_directories(xgshell_transport PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include PRIVATE src)
target_compile_features(xgshell_transport PUBLIC cxx_std_23)
target_link_libraries(xgshell_transport PUBLIC xgshell_protocol PRIVATE xgshell_common xgshell_warnings)

if(XGSHELL_SERVER)
    add_library(xgshell_server_core
        src/server/session_runtime.cpp
        src/server/session_supervisor.cpp
        src/server/window_registry.cpp
        src/server/x11_observer.cpp
    )
    target_include_directories(xgshell_server_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include PRIVATE src)
    target_link_libraries(xgshell_server_core PUBLIC X11::X11 xgshell_transport PRIVATE xgshell_common xgshell_warnings)
    target_compile_features(xgshell_server_core PUBLIC cxx_std_23)

    add_library(xgshell_server_capture
        src/server/damage_planner.cpp
        src/server/screen_capture.cpp
        src/server/pixel_diff.cpp
    )
    target_include_directories(xgshell_server_capture PRIVATE src)
    target_link_libraries(xgshell_server_capture PUBLIC xgshell_server_core xgshell_protocol
        PRIVATE X11::Xcomposite X11::Xdamage X11::Xfixes X11::Xrender X11::Xext Threads::Threads xgshell_warnings)

    add_library(xgshell_server_session
        src/server/stdio_session.cpp
        src/server/capture_bridge.cpp
        src/server/display_input.cpp
        src/server/session_resume.cpp
    )
    target_include_directories(xgshell_server_session PRIVATE src)
    target_link_libraries(xgshell_server_session PRIVATE
        X11::Xtst xgshell_server_capture xgshell_audio xgshell_transport xgshell_common Threads::Threads xgshell_warnings)

    add_executable(xgshell-server src/server/main.cpp)
    target_include_directories(xgshell-server PRIVATE src)
    target_link_libraries(xgshell-server PRIVATE xgshell_audio xgshell_server_core xgshell_transport xgshell_server_session xgshell_warnings)
    install(TARGETS xgshell-server RUNTIME DESTINATION "${CMAKE_INSTALL_LIBEXECDIR}")
endif()

if(XGSHELL_CLIENT)
    add_library(xgshell_client_ui
        src/client/debug_hud.cpp
        src/client/gpu_canvas.cpp
        src/client/presentation.cpp
        src/client/tray_controller.cpp
    )
    target_include_directories(xgshell_client_ui PRIVATE src)
    target_link_libraries(xgshell_client_ui PUBLIC xgshell_protocol
        PRIVATE Qt6::Widgets Qt6::OpenGL Qt6::OpenGLWidgets xgshell_warnings)

    add_library(xgshell_client_session
        src/client/session_stats.cpp
        src/client/check.cpp
        src/client/monitor.cpp
        src/client/monitor_csv.cpp
        src/client/local_ipc.cpp
        src/client/local_worker.cpp
        src/client/session_worker.cpp
    )
    target_include_directories(xgshell_client_session PRIVATE src)
    target_link_libraries(xgshell_client_session PUBLIC xgshell_transport
        PRIVATE xgshell_client_ui xgshell_audio xgshell_common Qt6::Widgets Threads::Threads xgshell_warnings)

    add_executable(xgshell src/client/main.cpp)
    target_include_directories(xgshell PRIVATE src)
    target_link_libraries(xgshell PRIVATE xgshell_client_session xgshell_common xgshell_warnings)
    install(TARGETS xgshell RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")
endif()

include(CTest)
if(BUILD_TESTING)
    add_executable(xgshell-host-quota-test tests/host_quota_test.cpp)
    target_include_directories(xgshell-host-quota-test PRIVATE src)
    target_link_libraries(xgshell-host-quota-test PRIVATE xgshell_common xgshell_warnings)
    add_test(NAME host_quota_leases COMMAND xgshell-host-quota-test)
    set_tests_properties(host_quota_leases PROPERTIES TIMEOUT 15)

    add_executable(xgshell-block-codec-test tests/block_codec_test.cpp)
    target_link_libraries(xgshell-block-codec-test PRIVATE xgshell_protocol xgshell_warnings)
    add_test(NAME protocol_block_codec COMMAND xgshell-block-codec-test)

    add_executable(xgshell-audio-test tests/audio_test.cpp)
    target_link_libraries(xgshell-audio-test PRIVATE xgshell_audio xgshell_protocol xgshell_warnings)
    add_test(NAME audio_codec_and_jitter COMMAND xgshell-audio-test)

    add_executable(xgshell-video-codec-test tests/video_codec_test.cpp)
    target_link_libraries(xgshell-video-codec-test PRIVATE xgshell_protocol xgshell_warnings)
    add_test(NAME video_jpeg_hybrid_codec COMMAND xgshell-video-codec-test)

    add_executable(xgshell-wire-test tests/wire_test.cpp)
    target_link_libraries(xgshell-wire-test PRIVATE xgshell_protocol xgshell_warnings)
    add_test(NAME protocol_wire_v1 COMMAND xgshell-wire-test
             "${CMAKE_CURRENT_SOURCE_DIR}/tests/data/wire_v1_vectors.txt")
    set_tests_properties(protocol_wire_v1 PROPERTIES TIMEOUT 20)

    add_executable(xgshell-transfer-test tests/transfer_test.cpp)
    target_include_directories(xgshell-transfer-test PRIVATE src/protocol)
    target_link_libraries(xgshell-transfer-test PRIVATE xgshell_protocol xgshell_warnings)
    add_test(NAME protocol_transfer_v1 COMMAND xgshell-transfer-test)
    set_tests_properties(protocol_transfer_v1 PROPERTIES TIMEOUT 30)

    add_executable(xgshell-raw-deadline-test tests/raw_deadline_test.cpp)
    target_include_directories(xgshell-raw-deadline-test PRIVATE src)
    target_link_libraries(xgshell-raw-deadline-test PRIVATE xgshell_transport xgshell_warnings)
    add_test(NAME raw_transfer_safety COMMAND xgshell-raw-deadline-test)

    if(XGSHELL_SERVER)
        add_executable(xgshell-ssh-test tests/ssh_test.cpp)
        target_include_directories(xgshell-ssh-test PRIVATE src)
        target_link_libraries(xgshell-ssh-test PRIVATE xgshell_transport xgshell_common xgshell_warnings)
        add_test(NAME ssh_bootstrap COMMAND xgshell-ssh-test "$<TARGET_FILE:xgshell-server>")
        set_tests_properties(ssh_bootstrap PROPERTIES TIMEOUT 20)

        add_executable(xgshell-session-controller-test tests/session_controller_test.cpp)
        target_include_directories(xgshell-session-controller-test PRIVATE src)
        target_link_libraries(xgshell-session-controller-test PRIVATE
            xgshell_server_session xgshell_server_core xgshell_transport xgshell_common xgshell_warnings)
        add_test(NAME session_controller COMMAND xgshell-session-controller-test)
        add_test(NAME session_stalled_display COMMAND xgshell-session-controller-test
                 --live "$<TARGET_FILE:xgshell-server>" stall)
        set_tests_properties(session_controller session_stalled_display PROPERTIES TIMEOUT 20)

        add_executable(xgshell-window-registry-test tests/window_registry_test.cpp)
        target_link_libraries(xgshell-window-registry-test PRIVATE xgshell_server_core xgshell_warnings)
        add_test(NAME window_registry_owner_lifecycle COMMAND xgshell-window-registry-test)

        add_executable(xgshell-damage-planner-test tests/damage_planner_test.cpp)
        target_link_libraries(xgshell-damage-planner-test PRIVATE xgshell_server_capture xgshell_warnings)
        add_test(NAME capture_damage_planner COMMAND xgshell-damage-planner-test)

        add_executable(xgshell-session-runtime-test tests/session_runtime_test.cpp)
        target_link_libraries(xgshell-session-runtime-test PRIVATE xgshell_server_core xgshell_warnings)
        add_test(NAME session_runtime_paths COMMAND xgshell-session-runtime-test)

        add_executable(xgshell-child-process-test tests/child_process_test.cpp)
        target_include_directories(xgshell-child-process-test PRIVATE src)
        target_link_libraries(xgshell-child-process-test PRIVATE xgshell_common xgshell_warnings)
        add_test(NAME session_child_processes COMMAND xgshell-child-process-test)
        set_tests_properties(session_child_processes PROPERTIES
            TIMEOUT 20 FAIL_REGULAR_EXPRESSION "stdout marker|stderr marker")

        add_executable(xgshell-resume-test tests/resume_test.cpp)
        target_include_directories(xgshell-resume-test PRIVATE src)
        target_link_libraries(xgshell-resume-test PRIVATE xgshell_server_session xgshell_protocol xgshell_common xgshell_warnings)
        add_test(NAME session_resume_handover COMMAND xgshell-resume-test)
        set_tests_properties(session_resume_handover PROPERTIES TIMEOUT 15)
    endif()

    if(XGSHELL_CLIENT)
        add_executable(xgshell-local-ipc-test tests/local_ipc_test.cpp)
        target_include_directories(xgshell-local-ipc-test PRIVATE src)
        target_link_libraries(xgshell-local-ipc-test PRIVATE xgshell_client_session xgshell_common Qt6::Core xgshell_warnings)
        add_test(NAME local_ipc_worker COMMAND xgshell-local-ipc-test "$<TARGET_FILE:xgshell>")
        set_tests_properties(local_ipc_worker PROPERTIES TIMEOUT 25)
    endif()

    if(XGSHELL_CLIENT AND XGSHELL_SERVER)
        add_test(NAME installation_cli COMMAND bash "${CMAKE_SOURCE_DIR}/tests/m8.sh"
                 "$<TARGET_FILE:xgshell>" "$<TARGET_FILE:xgshell-server>")
        add_executable(xgshell-presentation-test tests/presentation_test.cpp)
        target_link_libraries(xgshell-presentation-test PRIVATE xgshell_client_ui xgshell_server_core Qt6::Widgets xgshell_warnings)
        add_test(NAME presentation_rejects_non_xcb COMMAND xgshell-presentation-test non-xcb)
        set_tests_properties(presentation_rejects_non_xcb PROPERTIES TIMEOUT 15)
    endif()

    xgshell_option(XGSHELL_PRIVATE_DISPLAY_TESTS XGSHELL_TEST_PRIVATE_DISPLAY "Run disposable Xvfb/Openbox integration tests" OFF)
    if(XGSHELL_PRIVATE_DISPLAY_TESTS AND XGSHELL_SERVER)
        if(XGSHELL_CLIENT)
            add_executable(xgshell-menu-fixture tests/menu_fixture.cpp)
            target_link_libraries(xgshell-menu-fixture PRIVATE Qt6::Widgets xgshell_warnings)
            configure_file(tests/menu_fixture.py menu_fixture.py COPYONLY)

            add_executable(xgshell-raw-slice-test tests/raw_slice_test.cpp)
            target_include_directories(xgshell-raw-slice-test PRIVATE src)
            target_link_libraries(xgshell-raw-slice-test PRIVATE
                xgshell_server_session xgshell_client_session xgshell_server_core xgshell_common
                X11::X11 X11::Xtst X11::Xfixes xgshell_warnings)

            add_test(NAME presentation_native_xcb COMMAND xgshell-presentation-test)
            set_tests_properties(presentation_native_xcb PROPERTIES TIMEOUT 25)
        endif()

        add_executable(xgshell-screen-capture-test tests/screen_capture_test.cpp)
        target_link_libraries(xgshell-screen-capture-test PRIVATE xgshell_server_capture X11::Xrender xgshell_warnings)
        target_link_options(xgshell-screen-capture-test PRIVATE -Wl,--wrap=XShmAttach)
        add_test(NAME capture_pixels COMMAND xgshell-screen-capture-test)
        add_test(NAME capture_pixels_without_shm COMMAND xgshell-screen-capture-test no-shm)
        add_test(NAME capture_pixels_shm_attach_failure COMMAND xgshell-screen-capture-test attach-failure)
        add_test(NAME capture_requires_composite COMMAND xgshell-screen-capture-test no-composite)
        set_tests_properties(capture_pixels capture_pixels_without_shm capture_pixels_shm_attach_failure
            capture_requires_composite PROPERTIES TIMEOUT 30)

        add_test(NAME session_private_display COMMAND xgshell-session-runtime-test --live)
        set_tests_properties(session_private_display PROPERTIES TIMEOUT 60)

        foreach(mode IN ITEMS normal stop silent blocked)
            add_test(NAME session_controller_private_${mode}
                COMMAND xgshell-session-controller-test --live "$<TARGET_FILE:xgshell-server>" ${mode})
            set_tests_properties(session_controller_private_${mode} PROPERTIES TIMEOUT 20)
        endforeach()
    endif()
endif()

if(XGSHELL_BENCHMARKS)
    if(NOT XGSHELL_CLIENT OR NOT XGSHELL_SERVER)
        message(FATAL_ERROR "XGSHELL_BENCHMARKS requires both XGSHELL_CLIENT and XGSHELL_SERVER")
    endif()

    add_library(xgshell_bench_common
        benchmarks/stats.cpp
        benchmarks/net_shaper.cpp
        benchmarks/proc_probe.cpp
    )
    target_include_directories(xgshell_bench_common PUBLIC benchmarks)
    target_link_libraries(xgshell_bench_common PRIVATE Threads::Threads xgshell_warnings)

    add_executable(xgshell-bench-micro benchmarks/micro_bench.cpp)
    target_include_directories(xgshell-bench-micro PRIVATE src)
    target_link_libraries(xgshell-bench-micro PRIVATE
        xgshell_bench_common xgshell_server_capture xgshell_audio xgshell_server_core xgshell_protocol X11::X11 xgshell_warnings)

    add_executable(xgshell-bench-security benchmarks/security_bench.cpp)
    target_include_directories(xgshell-bench-security PRIVATE src)
    target_link_libraries(xgshell-bench-security PRIVATE
        xgshell_bench_common xgshell_client_session xgshell_transport xgshell_common xgshell_protocol xgshell_warnings)

    add_executable(xgshell-bench-e2e benchmarks/e2e_bench.cpp)
    target_include_directories(xgshell-bench-e2e PRIVATE src)
    target_link_libraries(xgshell-bench-e2e PRIVATE
        xgshell_bench_common xgshell_client_session xgshell_server_core xgshell_common
        X11::X11 X11::Xtst X11::Xrender Threads::Threads xgshell_warnings)

    add_executable(xgshell-bench-compare benchmarks/compare_bench.cpp)
    target_link_libraries(xgshell-bench-compare PRIVATE xgshell_bench_common xgshell_warnings)

    if(BUILD_TESTING)
        add_executable(xgshell-bench-self-test benchmarks/bench_self_test.cpp)
        target_link_libraries(xgshell-bench-self-test PRIVATE xgshell_bench_common Threads::Threads xgshell_warnings)
        add_test(NAME bench_self_test COMMAND xgshell-bench-self-test)
        set_tests_properties(bench_self_test PROPERTIES TIMEOUT 20)
    endif()
endif()
