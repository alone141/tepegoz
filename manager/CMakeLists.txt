cmake_minimum_required(VERSION 3.20)
project(tepegoz VERSION 0.3.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(ENABLE_TEST "Build the GoogleTest suites, the keepalive test service and the TestServices programs" ON)

# Before the rename to Tepegoz these cache variables were PM_*. One still given, on the command line or in the cache
# of an older build folder, would be ignored without a word and the default path used instead.
foreach(renamed IN ITEMS CONFIG_DIR LOG_DIR SHARE_DIR BIN_INSTALL_DIR CONFIG_SOURCE SYSTEMD_UNIT_DIR INSTALL_GUI
                         ENABLE_SERVICE)
    if(DEFINED PM_${renamed})
        message(FATAL_ERROR "PM_${renamed} is now TEPEGOZ_${renamed}: set that instead. To use this build folder "
                            "again, remove the old variables from its cache with: cmake -U 'PM_*' <build folder>")
    endif()
endforeach()

# Built into the manager. Directories end with a slash. With -DCMAKE_INSTALL_PREFIX=/usr the config is read
# from /etc/tepegoz/ and the logs go under /var/log/tepegoz/.
include(GNUInstallDirs)
set(TEPEGOZ_CONFIG_DIR "${CMAKE_INSTALL_FULL_SYSCONFDIR}/tepegoz/" CACHE STRING "Directory of tepegoz.yaml")
set(TEPEGOZ_LOG_DIR "${CMAKE_INSTALL_FULL_LOCALSTATEDIR}/log/tepegoz/" CACHE STRING "Directory that holds TepegozLog")
set(TEPEGOZ_SHARE_DIR "${CMAKE_INSTALL_FULL_DATADIR}/tepegoz/" CACHE STRING "Directory of the fallback tepegoz.yaml")
set(TEPEGOZ_BIN_INSTALL_DIR "${CMAKE_INSTALL_BINDIR}" CACHE STRING "Install directory of the programs")

# Dependencies: libzmq 4.3.5, cppzmq 4.10.0, cxxopts 3.3.1, fkYAML 0.4.4, cpp-httplib 0.67.0 and, for the tests,
# GoogleTest 1.18.0 are vendored in third_party and built here (see third_party/README.md): the build needs no
# installed package and downloads nothing. The vendored directories other than fkYAML are EXCLUDE_FROM_ALL: only what our targets link is
# built, and nothing of theirs is installed.

# libzmq builds only its static library, without tests, tools, docs or optional system libraries, so the programs
# need no libzmq at run time. CMP0077 lets its options take these variables. CMake 4 refuses its
# cmake_minimum_required(VERSION 2.8.12) unless CMAKE_POLICY_VERSION_MINIMUM raises it; CMake 3.27 to 3.31 only warn
# that it is deprecated.
set(CMAKE_POLICY_DEFAULT_CMP0077 NEW)
set(CMAKE_POLICY_VERSION_MINIMUM 3.10)
set(BUILD_SHARED OFF)
set(BUILD_STATIC ON)
set(BUILD_TESTS OFF)
set(WITH_PERF_TOOL OFF)
set(WITH_DOCS OFF)
set(WITH_LIBBSD OFF)
set(ENABLE_DRAFTS OFF)
set(ENABLE_CPACK OFF)
set(build_type_before_libzmq "${CMAKE_BUILD_TYPE}")
add_subdirectory(third_party/libzmq EXCLUDE_FROM_ALL)
# libzmq makes Release the default build type of the whole build; the project keeps CMake's, which is none.
if(NOT build_type_before_libzmq AND NOT CMAKE_CONFIGURATION_TYPES)
    set_property(CACHE CMAKE_BUILD_TYPE PROPERTY VALUE "")
endif()
unset(CMAKE_POLICY_VERSION_MINIMUM)

# Its cppzmq-static target is the two headers with libzmq-static. Its tests would download Catch2.
set(CPPZMQ_BUILD_TESTS OFF)
add_subdirectory(third_party/cppzmq EXCLUDE_FROM_ALL)

# As a subproject, cxxopts builds no tests or examples and installs nothing; the manager links cxxopts::cxxopts.
add_subdirectory(third_party/cxxopts EXCLUDE_FROM_ALL)

if(ENABLE_TEST)
    # Only gtest and gtest_main, which the suites link as GTest::gtest_main.
    set(BUILD_GMOCK OFF)
    set(INSTALL_GTEST OFF)
    add_subdirectory(third_party/googletest EXCLUDE_FROM_ALL)
    enable_testing()
endif()

set(FK_YAML_USE_SINGLE_HEADER ON)
add_subdirectory(third_party/fkYAML)

# The vendored headers count as system headers, so their warnings stay out of ours. Set as a property because
# add_subdirectory(... SYSTEM) needs CMake 3.25, and older versions take SYSTEM for a build directory name.
foreach(vendored IN ITEMS libzmq-static cppzmq-static cxxopts fkYAML)
    get_target_property(vendored_include_dirs ${vendored} INTERFACE_INCLUDE_DIRECTORIES)
    set_target_properties(${vendored} PROPERTIES INTERFACE_SYSTEM_INCLUDE_DIRECTORIES "${vendored_include_dirs}")
endforeach()

# cpp-httplib is one header with no build file of its own, so its target is made here. It needs threads. As a
# system include directory, like the others. Only WebGateway includes it.
find_package(Threads REQUIRED)
add_library(cpp_httplib INTERFACE)
target_include_directories(cpp_httplib SYSTEM INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/third_party/cpp-httplib)
target_link_libraries(cpp_httplib INTERFACE Threads::Threads)

add_subdirectory(ConfigSection)
add_subdirectory(ConfigSource)
add_subdirectory(ServiceRegistry)
add_subdirectory(ReloadPlan)
add_subdirectory(Logger)
add_subdirectory(NetworkManager)
add_subdirectory(GpuMonitor)
add_subdirectory(JournalServer)
add_subdirectory(WebChild)
add_subdirectory(Tepegoz)
add_subdirectory(Process)
add_subdirectory(StatusTable)
add_subdirectory(CommandWatch)
add_subdirectory(StatusClient)
add_subdirectory(RegistryClient)
add_subdirectory(JournalClient)
add_subdirectory(BrokerStatus)
add_subdirectory(WebGateway)
add_subdirectory(TepegozApp)

if(ENABLE_TEST)
    add_subdirectory(TestServices)
endif()

# Last, since its install step enables the service once everything else is installed.
add_subdirectory(packaging)
