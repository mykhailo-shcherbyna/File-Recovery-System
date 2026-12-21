cmake_minimum_required(VERSION 3.16)
project(BasicFileRecoverySystem LANGUAGES CXX)

# C++17, no compiler extensions
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

option(FRS_BUILD_APP   "Build the file_recovery program (needs The Sleuth Kit on Linux/macOS)" ON)
option(FRS_BUILD_TESTS "Build the in-memory self-test (no TSK, no root needed)" ON)

if(CMAKE_SIZEOF_VOID_P LESS 8)
    message(FATAL_ERROR "Basic File Recovery System needs a 64-bit build (x64).")
endif()

find_package(Threads REQUIRED)

set(FRS_SRC_DIR ${CMAKE_CURRENT_SOURCE_DIR}/BasicFileRecoverySystem)

function(frs_warnings target)
    if(MSVC)
        target_compile_options(${target} PRIVATE /W3 /permissive-)
    else()
        target_compile_options(${target} PRIVATE -Wall -Wextra)
    endif()
endfunction()

if(FRS_BUILD_APP)
    add_executable(file_recovery ${FRS_SRC_DIR}/main.cpp)
    target_include_directories(file_recovery PRIVATE ${FRS_SRC_DIR})
    target_link_libraries(file_recovery PRIVATE Threads::Threads)
    frs_warnings(file_recovery)

    if(WIN32)
        # WinDiskReader only uses kernel32 (linked by default)
        target_compile_definitions(file_recovery PRIVATE NOMINMAX)
    else()
        # The Sleuth Kit: prefer pkg-config (tsk.pc), fall back to a plain search
        find_package(PkgConfig QUIET)
        if(PKG_CONFIG_FOUND)
            pkg_check_modules(TSK IMPORTED_TARGET tsk)
        endif()

        if(TSK_FOUND)
            target_link_libraries(file_recovery PRIVATE PkgConfig::TSK)
        else()
            find_path(TSK_INCLUDE_DIR tsk/libtsk.h)
            find_library(TSK_LIBRARY NAMES tsk)
            if(NOT TSK_INCLUDE_DIR OR NOT TSK_LIBRARY)
                message(FATAL_ERROR
                    "The Sleuth Kit (libtsk) was not found.\n"
                    "  Debian/Ubuntu: sudo apt install libtsk-dev\n"
                    "  Fedora:        sudo dnf install sleuthkit-devel\n"
                    "  macOS:         brew install sleuthkit\n"
                    "or pass -DCMAKE_PREFIX_PATH=<tsk install prefix>, "
                    "or -DFRS_BUILD_APP=OFF to build only the self-test.")
            endif()
            target_include_directories(file_recovery PRIVATE ${TSK_INCLUDE_DIR})
            target_link_libraries(file_recovery PRIVATE ${TSK_LIBRARY})
        endif()
    endif()
endif()

if(FRS_BUILD_TESTS)
    enable_testing()
    add_executable(carver_selftest tests/carver_selftest.cpp)
    target_include_directories(carver_selftest PRIVATE ${FRS_SRC_DIR})
    target_link_libraries(carver_selftest PRIVATE Threads::Threads)
    frs_warnings(carver_selftest)
    # the self-test writes into its own folder under the build tree
    add_test(NAME carver_selftest
             COMMAND carver_selftest ${CMAKE_CURRENT_BINARY_DIR}/selftest_output)
endif()
