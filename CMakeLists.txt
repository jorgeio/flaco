# flaco: FLAC encoder (flaco) and decoder (flacod). Copyright (c) 2026 Jorge Jimenez Ibarra. MIT licence: see LICENSE.
#
#   cmake -S . -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build && ctest --test-dir build
#   cmake --install build --prefix /usr/local
#
# Options: FLACO_BUILD_SHARED (shared libraries as well as static), FLACO_BUILD_PROGRAMS (flaco, flacod),
# FLACO_BUILD_THREADS (libflaco_mt: the encoder on several threads, and -j in the flaco program;
# needs the system's threads, the other libraries need nothing), FLACO_BUILD_TESTS,
# FLACO_BUILD_EXAMPLES, FLACO_BUILD_FUZZ (libFuzzer target, clang only).
# The libraries are built with every switch at its default. Switches that change the size of a
# Flacod or Flaco (FLACOD_MAX_CHANNELS, FLACOD_READ_BUF, FLACOD_CHECKS, FLACOD_CACHE_BITS,
# FLACO_LPC_ORDER, FLACO_CHUNK, FLACO_BUF, FLACO_NARROW) must be the same in the library and in
# the program that uses it: to change them, compile src/*.c into your program instead.
cmake_minimum_required(VERSION 3.13)
project(flaco VERSION 0.1.1 LANGUAGES C)

option(FLACO_BUILD_SHARED "Build shared libraries as well" OFF)
option(FLACO_BUILD_PROGRAMS "Build the flaco program" ON)
option(FLACO_BUILD_THREADS "Build libflaco_mt (the encoder on several threads) and -j in the flaco program" ON)
option(FLACO_BUILD_TESTS "Build the tests" ON)
option(FLACO_BUILD_EXAMPLES "Build the examples" ON)
option(FLACO_BUILD_FUZZ "Build the libFuzzer target (clang)" OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "" FORCE)
endif()
set(CMAKE_C_STANDARD 99)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)
if(MSVC)
  add_compile_options(/W3)
  add_compile_definitions(_CRT_SECURE_NO_WARNINGS)
else()
  add_compile_options(-Wall -Wextra)
endif()
include(GNUInstallDirs)

# libraries: static always, shared on request (one object set each)
set(_libs flaco flacod)
set(flaco_SRC src/flaco.c)
set(flacod_SRC src/flacod.c)
set(flaco_HDR src/flaco.h)
set(flacod_HDR src/flacod.h)
set(_targets)
foreach(l ${_libs})
  add_library(${l}_static STATIC ${${l}_SRC})
  set_target_properties(${l}_static PROPERTIES OUTPUT_NAME ${l} EXPORT_NAME ${l} PUBLIC_HEADER ${${l}_HDR})
  target_include_directories(${l}_static PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src> $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
  add_library(flaco::${l} ALIAS ${l}_static)
  list(APPEND _targets ${l}_static)
  if(FLACO_BUILD_SHARED)
    add_library(${l}_shared SHARED ${${l}_SRC})
    set_target_properties(${l}_shared PROPERTIES OUTPUT_NAME ${l} EXPORT_NAME ${l}_shared PUBLIC_HEADER ${${l}_HDR}
      VERSION ${PROJECT_VERSION} SOVERSION ${PROJECT_VERSION_MAJOR}.${PROJECT_VERSION_MINOR}
      WINDOWS_EXPORT_ALL_SYMBOLS ON)
    if(WIN32)
      set_target_properties(${l}_shared PROPERTIES ARCHIVE_OUTPUT_NAME ${l}_dll)   # (not to clash with the static .lib)
    endif()
    target_include_directories(${l}_shared PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src> $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
    list(APPEND _targets ${l}_shared)
  endif()
endforeach()

# the encoder on several threads: a library of its own on top of flaco, which stays free of threads
if(FLACO_BUILD_THREADS)
  set(THREADS_PREFER_PTHREAD_FLAG ON)
  find_package(Threads REQUIRED)
  add_library(flaco_mt_static STATIC src/flaco_mt.c)
  set_target_properties(flaco_mt_static PROPERTIES OUTPUT_NAME flaco_mt EXPORT_NAME flaco_mt PUBLIC_HEADER src/flaco_mt.h)
  target_link_libraries(flaco_mt_static PUBLIC flaco_static Threads::Threads)
  add_library(flaco::flaco_mt ALIAS flaco_mt_static)
  list(APPEND _targets flaco_mt_static)
  if(FLACO_BUILD_SHARED)
    add_library(flaco_mt_shared SHARED src/flaco_mt.c)
    set_target_properties(flaco_mt_shared PROPERTIES OUTPUT_NAME flaco_mt EXPORT_NAME flaco_mt_shared PUBLIC_HEADER src/flaco_mt.h
      VERSION ${PROJECT_VERSION} SOVERSION ${PROJECT_VERSION_MAJOR}.${PROJECT_VERSION_MINOR}
      WINDOWS_EXPORT_ALL_SYMBOLS ON)
    if(WIN32)
      set_target_properties(flaco_mt_shared PROPERTIES ARCHIVE_OUTPUT_NAME flaco_mt_dll)
    endif()
    target_link_libraries(flaco_mt_shared PUBLIC flaco_shared Threads::Threads)
    list(APPEND _targets flaco_mt_shared)
  endif()
endif()

if(FLACO_BUILD_PROGRAMS)
  add_executable(flaco_prog tools/flaco_cli.c)
  set_target_properties(flaco_prog PROPERTIES OUTPUT_NAME flaco)
  target_link_libraries(flaco_prog PRIVATE flaco_static flacod_static)
  if(FLACO_BUILD_THREADS)
    target_compile_definitions(flaco_prog PRIVATE FLACO_THREADS)
    target_link_libraries(flaco_prog PRIVATE flaco_mt_static)
  endif()
  list(APPEND _targets flaco_prog)
endif()

if(FLACO_BUILD_EXAMPLES)
  foreach(e decode_simple decode_small encode_simple)
    add_executable(example_${e} examples/${e}.c)
  endforeach()
  target_link_libraries(example_decode_simple PRIVATE flacod_static)
  target_link_libraries(example_encode_simple PRIVATE flaco_static)
  if(NOT MSVC)
    target_link_libraries(example_encode_simple PRIVATE m)
  endif()
  # the small build compiles the decoder in, with its own switches (see the example)
  target_sources(example_decode_small PRIVATE src/flacod.c)
  target_include_directories(example_decode_small PRIVATE src)
  target_compile_definitions(example_decode_small PRIVATE FLACOD_MAX_CHANNELS=2 FLACOD_READ_BUF=512 FLACOD_CHECKS=0 FLACOD_SEEK=0)
endif()

if(FLACO_BUILD_TESTS)
  enable_testing()
  add_executable(flacod_test tests/flacod_test.c)
  target_link_libraries(flacod_test PRIVATE flacod_static)
  add_executable(flaco_test tests/flaco_test.c)
  target_link_libraries(flaco_test PRIVATE flaco_static)
  add_test(NAME flaco_test COMMAND flaco_test)
  set_tests_properties(flaco_test PROPERTIES PASS_REGULAR_EXPRESSION "all passed")
  if(FLACO_BUILD_THREADS)            # on several threads: the bytes of one thread
    add_executable(flaco_mt_test tests/flaco_mt_test.c)
    target_link_libraries(flaco_mt_test PRIVATE flaco_mt_static)
    add_test(NAME flaco_mt_test COMMAND flaco_mt_test)
    set_tests_properties(flaco_mt_test PROPERTIES PASS_REGULAR_EXPRESSION "all passed")
  endif()
  # round trip: encode test signals at several levels with flaco, decode with flaco -d, compare
  # with the source; then the decoder's interface test on the same files (cmake/roundtrip.cmake)
  find_package(Python3 COMPONENTS Interpreter)
  if(Python3_FOUND AND FLACO_BUILD_PROGRAMS)
    foreach(spec "44100 2 16" "48000 1 24" "96000 6 24" "44100 2 8" "48000 2 32" "44100 8 16")
      string(REPLACE " " "_" name "${spec}")
      add_test(NAME roundtrip_${name}
        COMMAND ${CMAKE_COMMAND} -DPY=${Python3_EXECUTABLE} -DSRC=${CMAKE_CURRENT_SOURCE_DIR}
                -DENC=$<TARGET_FILE:flaco_prog> -DTEST=$<TARGET_FILE:flacod_test>
                -DSPEC=${spec} -DDIR=${CMAKE_CURRENT_BINARY_DIR}/rt_${name}
                -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/roundtrip.cmake)
    endforeach()
    # file names, tags and paths outside ASCII (on Windows: the wide-character file functions),
    # and the vendor string (cmake/unicode.cmake)
    add_test(NAME unicode_names
      COMMAND ${CMAKE_COMMAND} -DPY=${Python3_EXECUTABLE} -DSRC=${CMAKE_CURRENT_SOURCE_DIR}
              -DENC=$<TARGET_FILE:flaco_prog> -DVERSION=${PROJECT_VERSION}
              -DDIR=${CMAKE_CURRENT_BINARY_DIR}/unicode
              -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/unicode.cmake)
  endif()
endif()

if(FLACO_BUILD_FUZZ)
  add_executable(flacod_fuzz fuzz/flacod_fuzz.c src/flacod.c)
  target_include_directories(flacod_fuzz PRIVATE src)
  target_compile_options(flacod_fuzz PRIVATE -fsanitize=fuzzer,address,undefined -g)
  target_link_options(flacod_fuzz PRIVATE -fsanitize=fuzzer,address,undefined)
endif()

# install: libraries, headers, programs, pkg-config files, CMake package
set(_install_targets ${_targets})
list(FILTER _install_targets EXCLUDE REGEX "^example_")
install(TARGETS ${_install_targets} EXPORT flacoTargets
  ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
  LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
  RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
  PUBLIC_HEADER DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
set(_pcs ${_libs})
if(FLACO_BUILD_THREADS)
  list(APPEND _pcs flaco_mt)
endif()
foreach(l ${_pcs})
  configure_file(cmake/${l}.pc.in ${CMAKE_CURRENT_BINARY_DIR}/${l}.pc @ONLY)
  install(FILES ${CMAKE_CURRENT_BINARY_DIR}/${l}.pc DESTINATION ${CMAKE_INSTALL_LIBDIR}/pkgconfig)
endforeach()
install(EXPORT flacoTargets NAMESPACE flaco:: DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/flaco)
include(CMakePackageConfigHelpers)
if(FLACO_BUILD_THREADS)
  file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/flacoConfig.cmake "include(CMakeFindDependencyMacro)\nset(THREADS_PREFER_PTHREAD_FLAG ON)\nfind_dependency(Threads)\ninclude(\"\${CMAKE_CURRENT_LIST_DIR}/flacoTargets.cmake\")\n")
else()
  file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/flacoConfig.cmake "include(\"\${CMAKE_CURRENT_LIST_DIR}/flacoTargets.cmake\")\n")
endif()
write_basic_package_version_file(${CMAKE_CURRENT_BINARY_DIR}/flacoConfigVersion.cmake COMPATIBILITY SameMinorVersion)
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/flacoConfig.cmake ${CMAKE_CURRENT_BINARY_DIR}/flacoConfigVersion.cmake
  DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/flaco)
