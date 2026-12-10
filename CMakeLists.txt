cmake_minimum_required(VERSION 3.16)
project(XGshellProduction LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(X11 REQUIRED)

add_library(xgshell_s02
    src/s01/session_supervisor.cpp
    src/s02/window_registry.cpp
    src/s02/x11_window_observer.cpp
)

target_include_directories(xgshell_s02
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/include
)

target_link_libraries(xgshell_s02 PUBLIC X11::X11)
target_compile_features(xgshell_s02 PUBLIC cxx_std_17)
target_compile_options(xgshell_s02 PRIVATE -Wall -Wextra -Wpedantic)

add_executable(xgshell-server src/server_main.cpp)
target_link_libraries(xgshell-server PRIVATE xgshell_s02)
target_compile_options(xgshell-server PRIVATE -Wall -Wextra -Wpedantic)

option(XGSHELL_BUILD_DIAGNOSTICS "Build standalone X11 diagnostic tools" ON)
if(XGSHELL_BUILD_DIAGNOSTICS)
    add_executable(xgshell-s02-observer src/main.cpp)
    target_link_libraries(xgshell-s02-observer PRIVATE xgshell_s02)
    target_compile_options(xgshell-s02-observer PRIVATE -Wall -Wextra -Wpedantic)
endif()

include(CTest)
if(BUILD_TESTING)
    add_executable(xgshell-window-registry-test tests/window_registry_test.cpp)
    target_link_libraries(xgshell-window-registry-test PRIVATE xgshell_s02)
    target_compile_options(xgshell-window-registry-test PRIVATE -Wall -Wextra -Wpedantic)
    add_test(NAME window_registry_owner_lifecycle COMMAND xgshell-window-registry-test)
endif()
