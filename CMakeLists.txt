cmake_minimum_required(VERSION 3.24)
project(lzma_cpp LANGUAGES C CXX)

include(FetchContent)
# Never v5.6.0 or v5.6.1: those releases carry a backdoor (CVE-2024-3094).
FetchContent_Declare(xz
    GIT_REPOSITORY https://github.com/tukaani-project/xz.git
    GIT_TAG        v5.8.5 # .github/upstream-check.sh reads and bumps this line
    GIT_SHALLOW    TRUE
    SOURCE_SUBDIR  none # only download it here: add_subdirectory below can leave out its install rules
)

# C++17 stand-ins for std::expected and std::span (header-only; the header picks std:: when it can).
# SOURCE_SUBDIR points nowhere on purpose: we only need their headers, not their CMake projects.
FetchContent_Declare(tl_expected
    GIT_REPOSITORY https://github.com/TartanLlama/expected.git
    GIT_TAG        v1.3.1
    GIT_SHALLOW    TRUE
    SOURCE_SUBDIR  none)
FetchContent_Declare(span_lite
    GIT_REPOSITORY https://github.com/martinmoene/span-lite.git
    GIT_TAG        v0.11.0
    GIT_SHALLOW    TRUE
    SOURCE_SUBDIR  none)
FetchContent_MakeAvailable(xz tl_expected span_lite)

# Only the static liblzma: no command line tools, translations, docs or tests. Plain variables, not
# cache ones, so a parent project keeps its own BUILD_SHARED_LIBS and BUILD_TESTING.
# No threads: only the multithreaded coders, which lzma.hpp does not wrap, need them (and pthreads).
# liblzma stays safe to call from many threads (its INSTALL, --disable-threads).
set(BUILD_SHARED_LIBS OFF)
set(BUILD_TESTING OFF)
set(XZ_THREADS no)
set(XZ_SANDBOX no) # only for the xz tools, and it refuses to configure with -fsanitize
set(XZ_NLS OFF)
set(XZ_DOC OFF)
foreach(tool IN ITEMS XZ XZDEC LZMADEC LZMAINFO SCRIPTS)
    set(XZ_TOOL_${tool} OFF)
endforeach()
add_subdirectory(${xz_SOURCE_DIR} ${xz_BINARY_DIR} EXCLUDE_FROM_ALL) # also leaves out its install rules

include(GNUInstallDirs)
add_library(lzma_cpp INTERFACE)
add_library(lzma_cpp::lzma_cpp ALIAS lzma_cpp) # same name as after find_package
target_include_directories(lzma_cpp INTERFACE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<BUILD_INTERFACE:${xz_SOURCE_DIR}/src/liblzma/api>
    $<BUILD_INTERFACE:${tl_expected_SOURCE_DIR}/include>
    $<BUILD_INTERFACE:${span_lite_SOURCE_DIR}/include>
    # lzma_cpp/ first: our lzma.h and stand-ins win over other copies in the same prefix
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}/lzma_cpp>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
target_link_libraries(lzma_cpp INTERFACE liblzma) # on Windows it also passes on LZMA_API_STATIC
target_compile_features(lzma_cpp INTERFACE cxx_std_17)

# cmake --install, then find_package(lzma_cpp CONFIG) + lzma_cpp::lzma_cpp.
install(FILES include/lzma.hpp DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
# lzma.h, liblzma and the stand-ins in subdirectories, so they never overwrite another package's
# copy of the same files (a system liblzma installs lzma.h and liblzma too).
install(DIRECTORY ${xz_SOURCE_DIR}/src/liblzma/api/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/lzma_cpp
        FILES_MATCHING PATTERN "*.h")
install(FILES ${tl_expected_SOURCE_DIR}/include/tl/expected.hpp DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/lzma_cpp/tl)
install(FILES ${span_lite_SOURCE_DIR}/include/nonstd/span.hpp DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/lzma_cpp/nonstd)
install(TARGETS lzma_cpp liblzma EXPORT lzma_cpp-targets ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}/lzma_cpp)
install(EXPORT lzma_cpp-targets NAMESPACE lzma_cpp:: DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/lzma_cpp)
install(FILES cmake/lzma_cpp-config.cmake DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/lzma_cpp)

enable_testing()
add_executable(lzma_test test/lzma_test.cpp)
target_link_libraries(lzma_test PRIVATE lzma_cpp)
target_compile_definitions(lzma_test PRIVATE XZ_TEST_FILES="${xz_SOURCE_DIR}/tests/files") # upstream's good and bad .xz files
add_test(NAME lzma_test COMMAND lzma_test)
