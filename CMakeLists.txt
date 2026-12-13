cmake_minimum_required(VERSION 3.16)
project(XGshellProduction LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(X11 REQUIRED COMPONENTS Xcomposite Xdamage Xfixes Xrender Xext Xtst)
find_package(Threads REQUIRED)
find_package(Qt6 REQUIRED COMPONENTS Core Gui Widgets)

add_library(xgshell_protocol
    src/protocol/lz4_blocks.cpp
    src/protocol/session_codec.cpp
    src/protocol/transfer.cpp
    src/protocol/wire.cpp
)
target_include_directories(xgshell_protocol PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_features(xgshell_protocol PUBLIC cxx_std_17)
target_compile_options(xgshell_protocol PRIVATE -Wall -Wextra -Wpedantic)

option(XGSHELL_ENABLE_LZ4 "Enable LZ4 graphics when development files are available" ON)
if(XGSHELL_ENABLE_LZ4)
    find_path(LZ4_INCLUDE_DIR NAMES lz4.h)
    find_library(LZ4_LIBRARY NAMES lz4)
    if(LZ4_INCLUDE_DIR AND LZ4_LIBRARY)
        target_include_directories(xgshell_protocol PRIVATE "${LZ4_INCLUDE_DIR}")
        target_link_libraries(xgshell_protocol PRIVATE "${LZ4_LIBRARY}")
        target_compile_definitions(xgshell_protocol PRIVATE XGSHELL_HAVE_LZ4)
    else()
        message(STATUS "LZ4 development files unavailable. Building raw graphics support.")
    endif()
endif()

add_library(xgshell_process
    src/s01/child_process.cpp
    src/s01/host_quota.cpp
)
target_include_directories(xgshell_process PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include PRIVATE src)
target_compile_options(xgshell_process PRIVATE -Wall -Wextra -Wpedantic)

add_library(xgshell_ssh
    src/s01/bootstrap.cpp
    src/s01/session_controller.cpp
    src/s01/ssh_transport.cpp
)
target_include_directories(xgshell_ssh PRIVATE src)
target_link_libraries(xgshell_ssh PUBLIC xgshell_protocol PRIVATE xgshell_process)
target_compile_options(xgshell_ssh PRIVATE -Wall -Wextra -Wpedantic)

add_library(xgshell_s02
    src/s01/session_runtime.cpp
    src/s01/session_supervisor.cpp
    src/s02/window_registry.cpp
    src/s02/x11_window_observer.cpp
)

target_include_directories(xgshell_s02
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/include
)

target_link_libraries(xgshell_s02 PUBLIC X11::X11 PRIVATE xgshell_process)
target_compile_features(xgshell_s02 PUBLIC cxx_std_17)
target_compile_options(xgshell_s02 PRIVATE -Wall -Wextra -Wpedantic)

add_library(xgshell_capture src/s03/full_capture.cpp)
target_link_libraries(xgshell_capture PUBLIC xgshell_s02 xgshell_protocol
    PRIVATE X11::Xcomposite X11::Xdamage X11::Xfixes X11::Xrender X11::Xext)
target_compile_options(xgshell_capture PRIVATE -Wall -Wextra -Wpedantic)

add_library(xgshell_presentation src/s04/presentation.cpp)
target_link_libraries(xgshell_presentation PUBLIC xgshell_protocol PRIVATE Qt6::Widgets)
target_compile_options(xgshell_presentation PRIVATE -Wall -Wextra -Wpedantic)

add_library(xgshell_remote_session src/s01/controlled_stdio.cpp src/s01/capture_bridge.cpp src/s01/display_input.cpp)
target_include_directories(xgshell_remote_session PRIVATE src)
target_link_libraries(xgshell_remote_session PRIVATE X11::Xtst xgshell_capture xgshell_ssh xgshell_process Threads::Threads)
target_compile_options(xgshell_remote_session PRIVATE -Wall -Wextra -Wpedantic)

add_executable(xgshell-server src/server_main.cpp)
target_link_libraries(xgshell-server PRIVATE xgshell_s02 xgshell_ssh xgshell_remote_session)
target_compile_options(xgshell-server PRIVATE -Wall -Wextra -Wpedantic)

add_library(xgshell_local src/s01/session_stats.cpp src/s01/local_ipc.cpp src/s01/local_worker.cpp src/s01/graphical_worker.cpp)
target_include_directories(xgshell_local PRIVATE src)
target_link_libraries(xgshell_local PUBLIC xgshell_ssh PRIVATE xgshell_presentation Qt6::Widgets Threads::Threads)
target_compile_options(xgshell_local PRIVATE -Wall -Wextra -Wpedantic)

add_executable(xgshell src/client_main.cpp)
target_include_directories(xgshell PRIVATE src)
target_link_libraries(xgshell PRIVATE xgshell_local xgshell_process)
target_compile_options(xgshell PRIVATE -Wall -Wextra -Wpedantic)

option(XGSHELL_BUILD_DIAGNOSTICS "Build standalone X11 diagnostic tools" ON)
if(XGSHELL_BUILD_DIAGNOSTICS)
    add_executable(xgshell-s02-observer src/main.cpp)
    target_link_libraries(xgshell-s02-observer PRIVATE xgshell_s02)
    target_compile_options(xgshell-s02-observer PRIVATE -Wall -Wextra -Wpedantic)
endif()

include(CTest)
if(BUILD_TESTING)
    add_executable(xgshell-host-quota-test tests/host_quota_test.cpp)
    target_include_directories(xgshell-host-quota-test PRIVATE src)
    target_link_libraries(xgshell-host-quota-test PRIVATE xgshell_process)
    target_compile_options(xgshell-host-quota-test PRIVATE -Wall -Wextra -Wpedantic)
    add_test(NAME host_quota_leases COMMAND xgshell-host-quota-test)
    set_tests_properties(host_quota_leases PROPERTIES TIMEOUT 15)

    add_executable(xgshell-lz4-blocks-test tests/lz4_blocks_test.cpp)
    target_link_libraries(xgshell-lz4-blocks-test PRIVATE xgshell_protocol)
    target_compile_options(xgshell-lz4-blocks-test PRIVATE -Wall -Wextra -Wpedantic)
    add_test(NAME protocol_lz4_blocks COMMAND xgshell-lz4-blocks-test)

    add_executable(xgshell-wire-test tests/wire_test.cpp)
    target_link_libraries(xgshell-wire-test PRIVATE xgshell_protocol)
    target_compile_options(xgshell-wire-test PRIVATE -Wall -Wextra -Wpedantic)
    add_test(NAME protocol_wire_v1 COMMAND xgshell-wire-test
             "${CMAKE_CURRENT_SOURCE_DIR}/tests/data/wire_v1_vectors.txt")
    set_tests_properties(protocol_wire_v1 PROPERTIES TIMEOUT 20)

    add_executable(xgshell-transfer-test tests/transfer_test.cpp)
    target_include_directories(xgshell-transfer-test PRIVATE src/protocol)
    target_link_libraries(xgshell-transfer-test PRIVATE xgshell_protocol)
    target_compile_options(xgshell-transfer-test PRIVATE -Wall -Wextra -Wpedantic)
    add_test(NAME protocol_transfer_v1 COMMAND xgshell-transfer-test)
    set_tests_properties(protocol_transfer_v1 PROPERTIES TIMEOUT 30)

    add_executable(xgshell-ssh-test tests/ssh_test.cpp)
    target_include_directories(xgshell-ssh-test PRIVATE src)
    target_link_libraries(xgshell-ssh-test PRIVATE xgshell_ssh xgshell_process)
    target_compile_options(xgshell-ssh-test PRIVATE -Wall -Wextra -Wpedantic)
    add_test(NAME ssh_bootstrap COMMAND xgshell-ssh-test "$<TARGET_FILE:xgshell-server>")
    set_tests_properties(ssh_bootstrap PROPERTIES TIMEOUT 20)

    add_executable(xgshell-session-controller-test tests/session_controller_test.cpp)
    target_include_directories(xgshell-session-controller-test PRIVATE src)
    target_link_libraries(xgshell-session-controller-test PRIVATE
        xgshell_remote_session xgshell_s02 xgshell_ssh xgshell_process)
    target_compile_options(xgshell-session-controller-test PRIVATE -Wall -Wextra -Wpedantic)
    add_test(NAME session_controller COMMAND xgshell-session-controller-test)
    add_test(NAME session_stalled_display COMMAND xgshell-session-controller-test
             --live "$<TARGET_FILE:xgshell-server>" stall)
    set_tests_properties(session_controller session_stalled_display PROPERTIES TIMEOUT 20)

    add_executable(xgshell-local-ipc-test tests/local_ipc_test.cpp)
    target_include_directories(xgshell-local-ipc-test PRIVATE src)
    target_link_libraries(xgshell-local-ipc-test PRIVATE xgshell_local xgshell_process Qt6::Core)
    target_compile_options(xgshell-local-ipc-test PRIVATE -Wall -Wextra -Wpedantic)
    add_test(NAME local_ipc_worker COMMAND xgshell-local-ipc-test "$<TARGET_FILE:xgshell>")
    set_tests_properties(local_ipc_worker PROPERTIES TIMEOUT 25)

    add_executable(xgshell-raw-deadline-test tests/raw_deadline_test.cpp)
    target_include_directories(xgshell-raw-deadline-test PRIVATE src)
    target_link_libraries(xgshell-raw-deadline-test PRIVATE xgshell_ssh)
    target_compile_options(xgshell-raw-deadline-test PRIVATE -Wall -Wextra -Wpedantic)
    add_test(NAME raw_transfer_safety COMMAND xgshell-raw-deadline-test)

    add_executable(xgshell-presentation-test tests/presentation_test.cpp)
    target_link_libraries(xgshell-presentation-test PRIVATE xgshell_presentation xgshell_s02 Qt6::Widgets)
    target_compile_options(xgshell-presentation-test PRIVATE -Wall -Wextra -Wpedantic)
    add_test(NAME presentation_rejects_non_xcb COMMAND xgshell-presentation-test non-xcb)
    set_tests_properties(presentation_rejects_non_xcb PROPERTIES TIMEOUT 15)

    add_executable(xgshell-window-registry-test tests/window_registry_test.cpp)
    target_link_libraries(xgshell-window-registry-test PRIVATE xgshell_s02)
    target_compile_options(xgshell-window-registry-test PRIVATE -Wall -Wextra -Wpedantic)
    add_test(NAME window_registry_owner_lifecycle COMMAND xgshell-window-registry-test)

    add_executable(xgshell-session-runtime-test tests/session_runtime_test.cpp)
    target_link_libraries(xgshell-session-runtime-test PRIVATE xgshell_s02)
    target_compile_options(xgshell-session-runtime-test PRIVATE -Wall -Wextra -Wpedantic)
    add_test(NAME session_runtime_paths COMMAND xgshell-session-runtime-test)

    add_executable(xgshell-child-process-test tests/child_process_test.cpp)
    target_include_directories(xgshell-child-process-test PRIVATE src/s01)
    target_link_libraries(xgshell-child-process-test PRIVATE xgshell_s02)
    target_compile_options(xgshell-child-process-test PRIVATE -Wall -Wextra -Wpedantic)
    add_test(NAME session_child_processes COMMAND xgshell-child-process-test)
    set_tests_properties(session_child_processes PROPERTIES
        TIMEOUT 20 FAIL_REGULAR_EXPRESSION "stdout marker|stderr marker")

    option(XGSHELL_TEST_PRIVATE_DISPLAY "Run a disposable Xvfb/Openbox integration test" OFF)
    if(XGSHELL_TEST_PRIVATE_DISPLAY)
        add_executable(xgshell-menu-fixture tests/menu_fixture.cpp)
        target_link_libraries(xgshell-menu-fixture PRIVATE Qt6::Widgets)
        configure_file(tests/menu_fixture.py menu_fixture.py COPYONLY)
        add_executable(xgshell-raw-slice-test tests/raw_slice_test.cpp)
        target_include_directories(xgshell-raw-slice-test PRIVATE src)
        target_link_libraries(xgshell-raw-slice-test PRIVATE
            xgshell_remote_session xgshell_local xgshell_s02 xgshell_process X11::X11 X11::Xtst X11::Xfixes)
        target_compile_options(xgshell-raw-slice-test PRIVATE -Wall -Wextra -Wpedantic)
        add_test(NAME presentation_native_xcb COMMAND xgshell-presentation-test)
        set_tests_properties(presentation_native_xcb PROPERTIES TIMEOUT 25)
        add_executable(xgshell-full-capture-test tests/full_capture_test.cpp)
        target_link_libraries(xgshell-full-capture-test PRIVATE xgshell_capture X11::Xrender)
        target_link_options(xgshell-full-capture-test PRIVATE -Wl,--wrap=XShmAttach)
        target_compile_options(xgshell-full-capture-test PRIVATE -Wall -Wextra -Wpedantic)
        add_test(NAME capture_pixels COMMAND xgshell-full-capture-test)
        add_test(NAME capture_pixels_without_shm COMMAND xgshell-full-capture-test no-shm)
        add_test(NAME capture_pixels_shm_attach_failure COMMAND xgshell-full-capture-test attach-failure)
        add_test(NAME capture_requires_composite COMMAND xgshell-full-capture-test no-composite)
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
