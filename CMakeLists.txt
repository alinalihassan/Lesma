# Policies up to the newest CMake the build is tested with take their NEW behaviour, so newer
# CMakes (Homebrew's on the macOS runners) do not warn about each one.
cmake_minimum_required(VERSION 3.24...4.5)

# Export compile commands for LSP support (clangd)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Macro
macro(add_feature_option OPTION_NAME FEATURE_NAME DESCRIPTION DEFAULT_VALUE)
  option(${OPTION_NAME} ${DESCRIPTION} ${DEFAULT_VALUE})
  if (${OPTION_NAME})
    list(APPEND VCPKG_MANIFEST_FEATURES "${FEATURE_NAME}")
  endif ()
endmacro()

# Lesma features
add_feature_option(LESMA_BUILD_CLI "cli" "Build CLI" ON)
add_feature_option(LESMA_BUILD_TESTS "tests" "Build Tests" OFF)
add_feature_option(LESMA_BUILD_BENCHMARKS "benchmarks" "Build Benchmarks" OFF)
add_feature_option(LESMA_BUILD_DIST "dist" "Build Dist" OFF)
# Measured against a build without it: +1.7 MB and ~0.05 ms per launch (under 1%).
add_feature_option(LESMA_BUILD_LSP "lsp" "Build the language server into the CLI (lesma lsp)" ON)
option(LESMA_SANITIZE_ADDRESS "Build with AddressSanitizer and LeakSanitizer for memory error and leak detection (Debug builds, all platforms)" OFF)
# mimalloc is the compiler's allocator: over the test suite it was faster than glibc's malloc
# (release -8.3%) and macOS's (release -6.6%, debug -8.2%), and gperftools' tcmalloc was not
# (Linux debug +8.7%, macOS -2.3/-2.9%). Not under ASan, which must see every allocation.
if (LESMA_SANITIZE_ADDRESS)
  set(LESMA_USE_MIMALLOC_DEFAULT OFF)
else ()
  set(LESMA_USE_MIMALLOC_DEFAULT ON)
endif ()
add_feature_option(LESMA_USE_MIMALLOC "mimalloc" "Use mimalloc as the allocator of the lesma executable" ${LESMA_USE_MIMALLOC_DEFAULT})
option(LESMA_PREBUILD_STDLIB "Compile the stdlib's objects (debug and release) after linking the compiler" ON)

# The version `lesma --version` prints. Releases are git tags (vX.Y.Z) made by CI, which builds
# them with $LESMA_RELEASE_VERSION; any other build reports the nearest release tag, as
# `git describe` does (1.0.0, or 1.0.0-12-gabc1234 twelve commits later), or 0.0.0 without one.
if (NOT "$ENV{LESMA_RELEASE_VERSION}" STREQUAL "")
  set(LESMA_VERSION "$ENV{LESMA_RELEASE_VERSION}")
else ()
  execute_process(
    COMMAND git describe --tags --match "v[0-9]*.[0-9]*.[0-9]*"
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
    OUTPUT_VARIABLE LESMA_GIT_DESCRIBE
    RESULT_VARIABLE LESMA_GIT_DESCRIBE_RESULT
    OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
  if (LESMA_GIT_DESCRIBE_RESULT EQUAL 0)
    string(REGEX REPLACE "^v" "" LESMA_VERSION "${LESMA_GIT_DESCRIBE}")
  else ()
    set(LESMA_VERSION "0.0.0")
  endif ()
endif ()
string(REGEX MATCH "^[0-9]+\\.[0-9]+\\.[0-9]+" VERSION "${LESMA_VERSION}")
if (NOT VERSION)
  message(FATAL_ERROR "LESMA_RELEASE_VERSION '${LESMA_VERSION}' does not start with MAJOR.MINOR.PATCH")
endif ()
message(STATUS "Lesma version ${LESMA_VERSION}")

# The pinned, static LLVM and LLD (tools/llvm/toolchain.env, built by scripts/build-llvm.sh) are
# used when installed and no other LLVM was asked for: the compiler then depends on no LLVM, LLD,
# zstd or zlib libraries of the host. Found before project() so its macOS deployment target
# applies to the whole build.
file(STRINGS ${CMAKE_CURRENT_SOURCE_DIR}/tools/llvm/toolchain.env LESMA_TOOLCHAIN_LINES REGEX "^[A-Z_]+=")
foreach (line IN LISTS LESMA_TOOLCHAIN_LINES)
  string(REGEX REPLACE "^([A-Z_]+)=(.*)$" "\\1;\\2" kv "${line}")
  list(GET kv 0 key)
  list(GET kv 1 value)
  set(LESMA_TOOLCHAIN_${key} "${value}")
endforeach ()
if (DEFINED ENV{LESMA_TOOLCHAIN_DIR})
  set(LESMA_TOOLCHAIN_DIR "$ENV{LESMA_TOOLCHAIN_DIR}")
else ()
  set(LESMA_TOOLCHAIN_DIR "$ENV{HOME}/.lesma/toolchain")
endif ()
# The host is not known before project(): name it as scripts/build-llvm.sh does.
execute_process(COMMAND uname -s OUTPUT_VARIABLE LESMA_HOST_OS OUTPUT_STRIP_TRAILING_WHITESPACE)
execute_process(COMMAND uname -m OUTPUT_VARIABLE LESMA_HOST_ARCH OUTPUT_STRIP_TRAILING_WHITESPACE)
set(LESMA_LLVM_PREFIX "${LESMA_TOOLCHAIN_DIR}/llvm-${LESMA_TOOLCHAIN_LLVM_VERSION}-r${LESMA_TOOLCHAIN_LESMA_LLVM_REVISION}-${LESMA_HOST_OS}-${LESMA_HOST_ARCH}"
    CACHE PATH "Pinned LLVM/LLD install (scripts/build-llvm.sh --prefix)")
if (NOT LLVM_DIR AND NOT LLD_DIR AND EXISTS "${LESMA_LLVM_PREFIX}/lesma-toolchain.stamp")
  set(LLVM_DIR "${LESMA_LLVM_PREFIX}/lib/cmake/llvm" CACHE PATH "Path to LLVM CMake package")
  set(LLD_DIR "${LESMA_LLVM_PREFIX}/lib/cmake/lld" CACHE PATH "Path to LLD CMake package")
  set(LESMA_PINNED_LLVM ON)
  if (LESMA_HOST_OS STREQUAL "Darwin" AND NOT CMAKE_OSX_DEPLOYMENT_TARGET)
    set(CMAKE_OSX_DEPLOYMENT_TARGET "${LESMA_TOOLCHAIN_LESMA_MACOS_DEPLOYMENT_TARGET}" CACHE STRING
        "Oldest macOS the compiler runs on")
  endif ()
endif ()

# vcpkg's macOS triplets, built for the same deployment target (cmake/triplets).
set(VCPKG_OVERLAY_TRIPLETS "${CMAKE_CURRENT_SOURCE_DIR}/cmake/triplets" CACHE STRING "")

# Project
project(Lesma VERSION ${VERSION} DESCRIPTION "Lesma Compiler")
if (LESMA_PINNED_LLVM)
  message(STATUS "Using the pinned LLVM ${LESMA_TOOLCHAIN_LLVM_VERSION} in ${LESMA_LLVM_PREFIX}")
elseif (NOT LLVM_DIR)
  message(STATUS "Pinned LLVM not installed (scripts/build-llvm.sh): using the system's LLVM")
endif ()

# C++ Flags and settings
if (CMAKE_BUILD_TYPE MATCHES Debug)
  message(STATUS "Debug mode")
elseif (CMAKE_BUILD_TYPE MATCHES Release)
  message(STATUS "Release mode")
endif ()

set(CMAKE_CXX_STANDARD 23)
# Linux: the C++ runtime goes into the executables, which then need only glibc (on macOS,
# libc++ is part of the system).
if (CMAKE_SYSTEM_NAME STREQUAL "Linux")
  add_link_options(-static-libstdc++ -static-libgcc)
endif ()
add_compile_options(-Wall -Wextra -Wpedantic -frtti)
set(CMAKE_CXX_FLAGS_RELEASE "-O3")

# AddressSanitizer + LeakSanitizer (works on macOS Apple Silicon and Linux; use instead of Valgrind on macOS)
if (LESMA_SANITIZE_ADDRESS)
  if (NOT CMAKE_BUILD_TYPE STREQUAL "Debug")
    message(WARNING "LESMA_SANITIZE_ADDRESS is best used with CMAKE_BUILD_TYPE=Debug; current type is ${CMAKE_BUILD_TYPE}")
  endif ()
  set(SANITIZE_FLAGS "-fsanitize=address -fno-omit-frame-pointer")
  set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} ${SANITIZE_FLAGS}")
  set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} ${SANITIZE_FLAGS}")
  set(CMAKE_SHARED_LINKER_FLAGS "${CMAKE_SHARED_LINKER_FLAGS} ${SANITIZE_FLAGS}")
  message(STATUS "AddressSanitizer and LeakSanitizer enabled (memory and leak detection)")
endif ()

# Drop unreferenced code and dylibs from the compiler binaries: LLVM's static libraries list
# dependencies (e.g. libz3) that Lesma never calls, and every listed dylib costs dyld time on each
# `lesma` invocation. JIT-ed programs only resolve libc symbols from the process, never ours.
if (EMSCRIPTEN)
  # The compiler as WebAssembly (scripts/build-web.sh): it throws and catches C++ exceptions.
  add_compile_options(-fwasm-exceptions)
  add_link_options(-fwasm-exceptions)
  # The pinned SDK (EMSCRIPTEN_VERSION 7.0.3) ships binaryen 134 but checks for 133.
  add_link_options(-Wno-version-check)
elseif (APPLE)
  add_link_options(LINKER:-dead_strip LINKER:-dead_strip_dylibs)
elseif (UNIX)
  add_link_options(LINKER:--as-needed)
endif ()

# External dependencies
find_package(fmt CONFIG REQUIRED)
find_package(nameof CONFIG REQUIRED)
if (NOT EMSCRIPTEN)
  find_package(hwy CONFIG REQUIRED)
  find_package(FastFloat CONFIG REQUIRED)
endif ()
find_path(PLF_NANOTIMER_INCLUDE_DIRS "plf_nanotimer.h")

# Directories
get_filename_component(ROOT_DIR ${CMAKE_CURRENT_SOURCE_DIR} ABSOLUTE)
get_filename_component(SRC_DIR ${ROOT_DIR}/src ABSOLUTE)
get_filename_component(LIB_DIR ${ROOT_DIR}/lib ABSOLUTE)
get_filename_component(STDLIB_DIR ${SRC_DIR}/stdlib ABSOLUTE)
get_filename_component(BUILD_DIR ${CMAKE_BINARY_DIR} ABSOLUTE)

# Version configuration
configure_file(
  "${SRC_DIR}/liblesma/Common/LesmaVersion.h.in"
  "${SRC_DIR}/liblesma/Common/LesmaVersion.h"
  @ONLY
)

# Include directories
include_directories(${SRC_DIR})
include_directories(${LIB_DIR})

# LLVM configuration
set(LESMA_MIN_LLVM_VERSION_MAJOR 23)
find_package(LLVM CONFIG REQUIRED)
if (LLVM_VERSION_MAJOR LESS LESMA_MIN_LLVM_VERSION_MAJOR)
  message(FATAL_ERROR "Lesma requires LLVM ${LESMA_MIN_LLVM_VERSION_MAJOR} or newer, found ${LLVM_PACKAGE_VERSION} in ${LLVM_DIR}")
endif ()

message(STATUS "Found LLVM ${LLVM_PACKAGE_VERSION}")
message(STATUS "Using LLVMConfig.cmake from ${LLVM_DIR}")

list(APPEND CMAKE_MODULE_PATH "${LLVM_CMAKE_DIR}")
# LLVM's options file predates CMP0219 (macro arguments keep their backslashes): its -Wcomment
# check passes C source with escapes through a macro and needs the old behaviour.
cmake_policy(PUSH)
if (POLICY CMP0219)
  cmake_policy(SET CMP0219 OLD)
endif ()
include(HandleLLVMOptions)
cmake_policy(POP)
# One string of flags ("-D_GLIBCXX_USE_CXX11_ABI=1 -D__STDC_CONSTANT_MACROS ..." on Linux):
# passed whole, it became one definition whose value held the others.
separate_arguments(LLVM_DEFINITIONS_LIST NATIVE_COMMAND ${LLVM_DEFINITIONS})
add_definitions(${LLVM_DEFINITIONS_LIST})
llvm_map_components_to_libnames(LLVM_LIBS core support demangle native orcjit linker ipo passes bitreader bitwriter transformutils)
# `lesma compile --target wasm` needs LLVM's WebAssembly backend (the pinned toolchain has it).
if ("WebAssembly" IN_LIST LLVM_TARGETS_TO_BUILD)
  set(LESMA_WASM_TARGET ON)
  llvm_map_components_to_libnames(LLVM_WASM_LIBS webassemblycodegen webassemblyasmparser webassemblydesc webassemblyinfo)
  list(APPEND LLVM_LIBS ${LLVM_WASM_LIBS})
  list(REMOVE_DUPLICATES LLVM_LIBS)
else ()
  set(LESMA_WASM_TARGET OFF)
endif ()
message(STATUS "WebAssembly target: ${LESMA_WASM_TARGET}")

# LLD configuration
find_package(LLD CONFIG REQUIRED)
message(STATUS "Found LLDConfig.cmake in ${LLD_CMAKE_DIR}")
if (DEFINED LLD_VERSION AND NOT LLD_VERSION VERSION_EQUAL LLVM_PACKAGE_VERSION)
  message(WARNING "LLD ${LLD_VERSION} does not match LLVM ${LLVM_PACKAGE_VERSION}; use the same release for both")
endif ()
set(LLD_LIBS lldCommon lldELF lldCOFF lldMachO)
if (LESMA_WASM_TARGET AND TARGET lldWasm)
  list(APPEND LLD_LIBS lldWasm)
else ()
  set(LESMA_WASM_TARGET OFF)
endif ()

# When LLD is only available as shared libraries (Homebrew), those libraries load a second copy
# of LLVM (libLLVM.dylib). Keep them out of the compiler binary and put the linker behind a small
# module that `lesma compile` dlopens on demand, so `lesma run` does not pay for loading them.
get_target_property(LESMA_LLD_COMMON_KIND lldCommon TYPE)
if (LESMA_LLD_COMMON_KIND STREQUAL "SHARED_LIBRARY" AND NOT WIN32)
  set(LESMA_LLD_SHIM ON)
else ()
  set(LESMA_LLD_SHIM OFF)
endif ()
message(STATUS "LLD shim module: ${LESMA_LLD_SHIM}")

# Do not use -isystem for LLVM/LLD before the C++ standard library: with -isystem, Clang
# searches LLVM's tree before /usr/include, so <cxxabi.h> resolves to LLVM's header and
# conflicts with libstdc++ (e.g. via nameof). -idirafter searches these dirs after system.
foreach(_dir IN LISTS LLVM_INCLUDE_DIRS)
  add_compile_options("$<$<COMPILE_LANGUAGE:CXX>:SHELL:-idirafter ${_dir}>")
endforeach()
foreach(_dir IN LISTS LLD_INCLUDE_DIRS)
  add_compile_options("$<$<COMPILE_LANGUAGE:CXX>:SHELL:-idirafter ${_dir}>")
endforeach()

# Executable configuration
set(LIB_NAME lesma)

set(COMMON_SOURCES
  src/liblesma/Common/Utils.cpp
  src/liblesma/Common/Stdlib.cpp
  src/liblesma/Common/ExportDiscovery.cpp
  src/liblesma/Common/IntegerLiteralParse.cpp
  src/liblesma/AST/ASTPrint.cpp
  src/liblesma/Formatter/ParserTrivia.cpp
  src/liblesma/Formatter/PrettyDoc.cpp
  src/liblesma/Formatter/SourceFormatter.cpp
  src/liblesma/Frontend/Lexer.cpp
  src/liblesma/Frontend/Parser.cpp
  src/liblesma/Frontend/ParserDecorators.cpp
  src/liblesma/Token/Token.cpp
  src/liblesma/Typecheck/AnalysisIndex.cpp
  src/liblesma/Typecheck/DefiniteAssignment.cpp
  src/liblesma/Typecheck/Typechecker.cpp
  src/liblesma/Typecheck/TypecheckCalls.cpp
  src/liblesma/Typecheck/TypecheckClasses.cpp
  src/liblesma/Typecheck/TypecheckDiagnostics.cpp
  src/liblesma/Typecheck/TypecheckErrors.cpp
  src/liblesma/Typecheck/TypecheckImports.cpp
  src/liblesma/Typecheck/TypecheckNarrowing.cpp
  src/liblesma/Typecheck/TypecheckTypes.cpp
  src/liblesma/IR/ArcLower.cpp
  src/liblesma/IR/Effects.cpp
  src/liblesma/IR/Lower.cpp
  src/liblesma/IR/Validate.cpp
  src/liblesma/Backend/JitRunner.cpp
  src/liblesma/Backend/Linker.cpp
  src/liblesma/Backend/IrBackend.cpp
  src/liblesma/Backend/LlvmEmitter.cpp
  src/liblesma/Backend/ObjectCache.cpp
  src/liblesma/Backend/ShippedIr.cpp
  src/liblesma/Backend/LlvmTypeLayout.cpp
  src/liblesma/Backend/CodegenObjects.cpp
  src/liblesma/Backend/LesmaArcOptPass.cpp
  src/liblesma/Backend/LesmaLoopBoundsPass.cpp
  src/liblesma/Backend/MangleUtils.cpp
  src/liblesma/Symbol/SymbolTable.cpp
  src/liblesma/Symbol/TypeUtils.cpp
  src/liblesma/Driver/Driver.cpp
  src/liblesma/Driver/FormatCommand.cpp
  src/liblesma/Driver/ManifestEditor.cpp
  src/liblesma/Driver/PackageGraph.cpp
  src/liblesma/Driver/ProjectManifest.cpp
  src/liblesma/Driver/TestRunner.cpp
  )
# The package manager's library (src/liblesma/Package): versions, downloads, the store, resolution.
list(APPEND COMMON_SOURCES
  src/liblesma/Package/Archive.cpp
  src/liblesma/Package/ContentHash.cpp
  src/liblesma/Package/GitHubSource.cpp
  src/liblesma/Package/HttpClient.cpp
  src/liblesma/Package/Lockfile.cpp
  src/liblesma/Package/PackageId.cpp
  src/liblesma/Package/PackageResolver.cpp
  src/liblesma/Package/PackageStore.cpp
  src/liblesma/Package/ProjectPackages.cpp
  src/liblesma/Package/SemVer.cpp
  )


# Libraries required for the compiler itself
if (LESMA_LLD_SHIM)
  set(COMMON_LIBS ${LLVM_LIBS} fmt::fmt nameof::nameof ${CMAKE_DL_LIBS})
else ()
  set(COMMON_LIBS ${LLVM_LIBS} ${LLD_LIBS} fmt::fmt nameof::nameof)
endif ()
if (NOT EMSCRIPTEN)
  list(APPEND COMMON_LIBS hwy::hwy)
endif ()
set(COMMON_INCLUDE ${PLF_NANOTIMER_INCLUDE_DIRS})

# Lesma Library

# mimalloc replaces malloc/free for the whole process (LLVM included): its object is linked whole,
# since nothing references it and its initializer is what installs it.
if (LESMA_USE_MIMALLOC)
  find_package(mimalloc CONFIG REQUIRED)
endif ()
function(lesma_link_executable target)
  if (LESMA_USE_MIMALLOC)
    target_link_libraries(${target} PRIVATE "$<LINK_LIBRARY:WHOLE_ARCHIVE,mimalloc-static>")
  endif ()
  # The executables export nothing. Otherwise every weak C++ definition from the static LLVM
  # libraries (~19k exported symbols) is coalesced against libc++ and libSystem by dyld at each
  # launch, which was ~2/3 of `lesma --version`. JIT-ed programs resolve only libc symbols from the
  # process, and the LLD shim module carries its own LLVM.
  if (EMSCRIPTEN)
    # A module factory (tools/wasm/compiler.mjs makes one instance per compile and calls `main`
    # itself) for browsers, workers and Node, with its virtual file system exposed: the caller
    # writes the sources and the sysroot there and reads the result back.
    target_link_options(${target} PRIVATE
      -sMODULARIZE=1 -sEXPORT_ES6=1 -sEXPORT_NAME=createLesma -sENVIRONMENT=web,worker,node
      -sINVOKE_RUN=0 -sEXIT_RUNTIME=1 -sEXPORTED_RUNTIME_METHODS=FS,ENV,callMain,NODEFS,HEAPU8
      -sALLOW_MEMORY_GROWTH=1 -sINITIAL_MEMORY=67108864 -sSTACK_SIZE=8388608 -lnodefs.js)
  elseif (APPLE)
    target_link_options(${target} PRIVATE LINKER:-exported_symbols_list,/dev/null)
  elseif (UNIX)
    # Identifies the compiler build (compilerBuildIdentity), as LC_UUID does on macOS.
    target_link_options(${target} PRIVATE LINKER:--build-id=sha1)
  endif ()
endfunction()

## Create Library
# The compiler carries its own copy of the stdlib (Common/Stdlib.h), regenerated whenever a stdlib
# file changes.
file(GLOB STDLIB_SOURCES CONFIGURE_DEPENDS "${STDLIB_DIR}/*.les")
set(EMBEDDED_STDLIB_CPP "${CMAKE_CURRENT_BINARY_DIR}/generated/EmbeddedStdlib.cpp")
add_custom_command(
  OUTPUT "${EMBEDDED_STDLIB_CPP}"
  COMMAND ${CMAKE_COMMAND} -DSTDLIB_DIR=${STDLIB_DIR} -DOUTPUT=${EMBEDDED_STDLIB_CPP}
          -P ${ROOT_DIR}/cmake/EmbedStdlib.cmake
  DEPENDS ${STDLIB_SOURCES} ${ROOT_DIR}/cmake/EmbedStdlib.cmake
  COMMENT "Embedding the Lesma stdlib"
  VERBATIM)
if (NOT EMSCRIPTEN)
  # Highway-accelerated Lesma runtime library (pure C-ABI, no C++ exceptions/RTTI, linked into both
  # the JIT compiler process and AOT-compiled executables via lesma-runtime/liblesma_rt.a).
  add_library(lesma_rt STATIC src/runtime/LesmaRuntime.cpp src/runtime/LesmaRegex.cpp src/runtime/LesmaBigInt.cpp src/runtime/LesmaAlloc.cpp)
  target_link_libraries(lesma_rt PRIVATE hwy::hwy fmt::fmt-header-only FastFloat::fast_float)
  target_compile_options(lesma_rt PRIVATE -O3 -fno-exceptions -fno-rtti -fno-stack-protector -fno-sanitize=all)
  if (LESMA_SANITIZE_ADDRESS)
    # Every block is malloc's own, which AddressSanitizer watches.
    target_compile_definitions(lesma_rt PRIVATE LESMA_RT_PLAIN_MALLOC)
  endif ()
  set_target_properties(lesma_rt PROPERTIES ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lesma-runtime")
  # Programs link the runtime and the C library, nothing else: a C++ runtime symbol in it (a
  # static's guard, an exception, operator new) would only fail when a compiled program starts.
  add_custom_command(TARGET lesma_rt POST_BUILD
    COMMAND ${CMAKE_COMMAND} -DNM=${CMAKE_NM} -DARCHIVE=$<TARGET_FILE:lesma_rt>
            -P ${ROOT_DIR}/cmake/CheckRuntimeSymbols.cmake
    VERBATIM)
  if (LESMA_BUILD_DIST)
    install(TARGETS lesma_rt ARCHIVE DESTINATION lib/lesma/runtime)
  endif ()
endif ()

add_library(${LIB_NAME} ${COMMON_SOURCES} ${EMBEDDED_STDLIB_CPP})
target_link_libraries(${LIB_NAME} ${COMMON_LIBS})
if (NOT EMSCRIPTEN)
  target_link_libraries(${LIB_NAME} lesma_rt)
  target_compile_definitions(${LIB_NAME} PUBLIC LESMA_HAS_HIGHWAY=1)
endif ()
# Package archives are .tar.gz: zlib, static from vcpkg (libgit2 links it already). Not in the
# compiler for the web, which cannot download packages.
if (NOT EMSCRIPTEN)
  find_package(ZLIB REQUIRED)
  # The library files, not ZLIB::ZLIB: libgit2 names the same file, and the two spellings made
  # the linker warn about a duplicate library.
  target_link_libraries(${LIB_NAME} ${ZLIB_LIBRARIES})
  set_property(SOURCE ${SRC_DIR}/liblesma/Package/Archive.cpp APPEND PROPERTY
    COMPILE_DEFINITIONS "LESMA_HAS_ZLIB=1")
endif ()
# A compiler run from this build tree prefers this checkout's src/stdlib (see Stdlib::resolve):
# stdlib edits apply without a rebuild and worktrees stay separate.
set_property(SOURCE ${SRC_DIR}/liblesma/Common/Stdlib.cpp APPEND PROPERTY
  COMPILE_DEFINITIONS "LESMA_SOURCE_STDLIB_DIR=\"${STDLIB_DIR}\"")
# The oldest macOS that compiled Lesma programs run on, unless MACOSX_DEPLOYMENT_TARGET says.
set_property(SOURCE ${SRC_DIR}/liblesma/Backend/CodegenObjects.cpp APPEND PROPERTY
  COMPILE_DEFINITIONS "LESMA_MACOS_DEPLOYMENT_TARGET=\"${LESMA_TOOLCHAIN_LESMA_MACOS_DEPLOYMENT_TARGET}\"")
# Debug builds reject invalid generated IR outright (see IrBackend::emitVerified).
target_compile_definitions(${LIB_NAME} PUBLIC $<$<CONFIG:Debug>:LESMA_VERIFY_IR=1>)

# Linux executables link compiler-rt's builtins instead of libgcc (see elfStartupLinkArgs in Backend/Linker.cpp):
# shipped beside the compiler, from the pinned toolchain.
if (CMAKE_SYSTEM_NAME STREQUAL "Linux" AND EXISTS "${LESMA_LLVM_PREFIX}/lib/lesma-runtime")
  file(GLOB LESMA_RUNTIME_LIBS "${LESMA_LLVM_PREFIX}/lib/lesma-runtime/libclang_rt.builtins-*.a")
  file(COPY ${LESMA_RUNTIME_LIBS} DESTINATION "${CMAKE_BINARY_DIR}/lesma-runtime")
  install(FILES ${LESMA_RUNTIME_LIBS} DESTINATION lib/lesma/runtime)
endif ()

# WebAssembly programs link Emscripten's standalone libc (see linkWasmExecutable in Backend/Linker.cpp), built
# once by scripts/build-wasm-runtime.sh and shipped beside the compiler.
# Not cached: it follows tools/llvm/toolchain.env (pass -DLESMA_WASM_RUNTIME_DIR=... to override).
if (NOT DEFINED LESMA_WASM_RUNTIME_DIR)
  set(LESMA_WASM_RUNTIME_DIR
      "${LESMA_TOOLCHAIN_DIR}/wasm-runtime-${LESMA_TOOLCHAIN_EMSCRIPTEN_VERSION}-r${LESMA_TOOLCHAIN_LESMA_WASM_RUNTIME_REVISION}")
endif ()
if (LESMA_WASM_TARGET)
  target_compile_definitions(${LIB_NAME} PUBLIC LESMA_WASM_TARGET=1)
  if (EXISTS "${LESMA_WASM_RUNTIME_DIR}/wasm/crt1.o")
    file(GLOB LESMA_WASM_RUNTIME_LIBS "${LESMA_WASM_RUNTIME_DIR}/wasm/*")
    file(COPY ${LESMA_WASM_RUNTIME_LIBS} DESTINATION "${CMAKE_BINARY_DIR}/lesma-runtime/wasm")
    install(FILES ${LESMA_WASM_RUNTIME_LIBS} DESTINATION lib/lesma/runtime/wasm)
    # The host that runs such a program (node lib/lesma/wasm/run.mjs app.wasm), or embeds it in a page.
    install(FILES "${PROJECT_SOURCE_DIR}/tools/wasm/run.mjs" "${PROJECT_SOURCE_DIR}/tools/wasm/runtime.mjs"
            DESTINATION lib/lesma/wasm)
    set(LESMA_WASM_RUNTIME ON)
  else ()
    message(STATUS "No WebAssembly runtime in ${LESMA_WASM_RUNTIME_DIR}: `lesma compile --target wasm` cannot link (run scripts/build-wasm-runtime.sh)")
    set(LESMA_WASM_RUNTIME OFF)
  endif ()
endif ()

if (LESMA_LLD_SHIM)
  # Placed next to the compiler executables; loadLldShim looks there, then in ../lib.
  add_library(lesma_lld MODULE src/liblesma/Backend/LldShim.cpp)
  target_include_directories(lesma_lld PRIVATE ${LLD_INCLUDE_DIRS})
  if (APPLE)
    target_link_libraries(lesma_lld PRIVATE lldCommon lldMachO LLVM)
  else ()
    target_link_libraries(lesma_lld PRIVATE lldCommon lldELF LLVM)
  endif ()
  if (LESMA_WASM_TARGET)
    target_link_libraries(lesma_lld PRIVATE lldWasm)
    target_compile_definitions(lesma_lld PRIVATE LESMA_WASM_TARGET=1)
  endif ()
  set_target_properties(lesma_lld PROPERTIES
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}"
    CXX_VISIBILITY_PRESET hidden)
  target_compile_definitions(${LIB_NAME} PUBLIC LESMA_LLD_SHIM=1
    LESMA_LLD_SHIM_FILE="$<TARGET_FILE_NAME:lesma_lld>")
  add_dependencies(${LIB_NAME} lesma_lld)
endif ()

target_include_directories(${LIB_NAME} PUBLIC
  "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src>"
  ${COMMON_INCLUDE}
  ${LLD_INCLUDE_DIRS}
  "$<INSTALL_INTERFACE:$<INSTALL_PREFIX>/${CMAKE_INSTALL_INCLUDEDIR}>")

# CLI
if (LESMA_BUILD_CLI)
  message(STATUS "Building Lesma CLI")
  find_package(CLI11 CONFIG REQUIRED)

  set(CLI_NAME lesmac)
  set(CLI_SOURCES src/cli/main.cpp)

  add_executable(${CLI_NAME} ${CLI_SOURCES})
  target_link_libraries(${CLI_NAME} PRIVATE ${LIB_NAME} CLI11::CLI11)
  set_target_properties(${CLI_NAME} PROPERTIES OUTPUT_NAME ${LIB_NAME})
  lesma_link_executable(${CLI_NAME})
  # `lesma lsp`: the language server is part of the compiler executable, so an editor needs only
  # `lesma` and the server always matches the compiler it sits in.
  if (LESMA_BUILD_LSP)
    message(STATUS "Building Lesma LSP server (lesma lsp)")
    set(LSP_INSTALL OFF CACHE BOOL "Skip install for LSP when used as subproject")
    set(LSP_BUILD_EXAMPLES OFF CACHE BOOL "Skip LSP examples")
    include(FetchContent)
    FetchContent_Declare(
      lsp_framework
      GIT_REPOSITORY https://github.com/leon-bckl/lsp-framework.git
      GIT_TAG 1.3.1
    )
    FetchContent_MakeAvailable(lsp_framework)
    # Its code is not ours to fix: HandleLLVMOptions' warning flags apply to every target.
    target_compile_options(lsp PRIVATE -w)
    target_compile_options(lspgen PRIVATE -w)

    target_sources(${CLI_NAME} PRIVATE src/lsp/LspServer.cpp src/lsp/DocumentStore.cpp
        src/lsp/LspAnalysisGraph.cpp src/lsp/LspCompletion.cpp src/lsp/LspSourceHelpers.cpp
        src/lsp/LspTypeFormat.cpp src/lsp/WorkspaceLesFiles.cpp)
    target_link_libraries(${CLI_NAME} PRIVATE lsp)
    if (EMSCRIPTEN)
      # The page hands the server its messages (src/lsp/LspWeb.cpp); no Git work trees there, so
      # no libgit2. lsp-framework generates its protocol types with a program built for the
      # target: Node runs it (CMAKE_CROSSCOMPILING_EMULATOR), reading and writing the real disk.
      target_sources(${CLI_NAME} PRIVATE src/lsp/LspWeb.cpp)
      target_link_options(lspgen PRIVATE -sNODERAWFS=1 -sALLOW_MEMORY_GROWTH=1)
    else ()
      find_package(libgit2 CONFIG REQUIRED)
      target_link_libraries(${CLI_NAME} PRIVATE libgit2::libgit2package)
    endif ()
    target_include_directories(${CLI_NAME} PRIVATE ${lsp_framework_SOURCE_DIR})
    target_compile_definitions(${CLI_NAME} PRIVATE LESMA_HAS_LSP=1)
  endif ()
  # The stdlib's objects ship with the compiler (prebuiltStdlibObjectDir), as Rust's
  # and Swift's standard libraries do: built after every link, since they are only valid for the
  # compiler build that made them.
  if (LESMA_PREBUILD_STDLIB AND NOT CMAKE_CROSSCOMPILING)
    set(STDLIB_OBJECT_ENV "")
    if (LESMA_SANITIZE_ADDRESS)
      # As in CI: a false positive in LLVM's static initializers with the system LLVM.
      set(STDLIB_OBJECT_ENV ASAN_OPTIONS=detect_container_overflow=0)
    endif ()
    add_custom_command(TARGET ${CLI_NAME} POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E env ${STDLIB_OBJECT_ENV} $<TARGET_FILE:${CLI_NAME}>
              build-stdlib-objects $<TARGET_FILE_DIR:${CLI_NAME}>/stdlib-objects
      COMMENT "Compiling the stdlib's objects"
      VERBATIM)
    if (LESMA_WASM_TARGET AND LESMA_WASM_RUNTIME)
      # The same for WebAssembly programs, into the same directory (names carry the target).
      add_custom_command(TARGET ${CLI_NAME} POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E env ${STDLIB_OBJECT_ENV} $<TARGET_FILE:${CLI_NAME}>
                build-stdlib-objects --target wasm $<TARGET_FILE_DIR:${CLI_NAME}>/stdlib-objects
        COMMENT "Compiling the stdlib's objects for WebAssembly"
        VERBATIM)
    endif ()
  endif ()
endif ()

# Tests
if (LESMA_BUILD_TESTS)
  message(STATUS "Building Lesma Tests")

  enable_testing()

  find_package(GTest CONFIG REQUIRED)

  set(TESTS_NAME tests)
  set(TEST_SOURCES tests/test.cpp tests/package_tests.cpp tests/lockfile_tests.cpp)

  add_executable(${TESTS_NAME} ${TEST_SOURCES})
  target_link_libraries(${TESTS_NAME} PRIVATE ${LIB_NAME} GTest::gmock GTest::gtest_main)

  find_program(BASH_PROGRAM bash)
  if (BASH_PROGRAM)
    add_test(test_lesma_sources ${BASH_PROGRAM} ${CMAKE_CURRENT_SOURCE_DIR}/scripts/run_tests.sh ${CMAKE_CURRENT_BINARY_DIR}/lesma)
    # Lesma integration tests use paths relative to the repo root (e.g. tests/lesma/success/...).
    # ctest defaults the working directory to the build dir; run_tests must start from the source tree.
    # Debug builds (the default) through the JIT.
    set_tests_properties(test_lesma_sources PROPERTIES WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
    # --release, in the thorough mode: also compile each success test and run the executable.
    # Optimized compiles are the slowest step of the suite (up to ~0.3 s a program on an idle
    # machine), and a shared CI runner stalls now and then: the default 2 s limit failed runs
    # that were merely slow.
    add_test(test_lesma_sources_release ${BASH_PROGRAM} ${CMAKE_CURRENT_SOURCE_DIR}/scripts/run_tests.sh ${CMAKE_CURRENT_BINARY_DIR}/lesma)
    set_tests_properties(test_lesma_sources_release PROPERTIES WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
                         ENVIRONMENT "LESMA_TEST_RELEASE=1;LESMA_TEST_COMPILE=1;LESMA_TEST_TIMEOUT=10")
    # Reference counting: every success test runs with --arc-debug and must have freed every object
    # by exit.
    add_test(test_lesma_sources_arc ${BASH_PROGRAM} ${CMAKE_CURRENT_SOURCE_DIR}/scripts/run_tests.sh ${CMAKE_CURRENT_BINARY_DIR}/lesma)
    set_tests_properties(test_lesma_sources_arc PROPERTIES WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
                         ENVIRONMENT "LESMA_TEST_ARC=1;LESMA_TEST_TIMEOUT=10")
    # The stdlib built into the compiler (what a lone `lesma` binary uses) must behave the same.
    add_test(test_lesma_sources_embedded_stdlib ${BASH_PROGRAM} ${CMAKE_CURRENT_SOURCE_DIR}/scripts/run_tests.sh ${CMAKE_CURRENT_BINARY_DIR}/lesma)
    set_tests_properties(test_lesma_sources_embedded_stdlib PROPERTIES
                         WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}" ENVIRONMENT "LESMA_STDLIB=embedded")
    # The WebAssembly target: every test compiled with --target wasm and run in Node (20 or
    # newer).
    find_program(NODE_PROGRAM node)
    if (LESMA_WASM_TARGET AND LESMA_WASM_RUNTIME AND NODE_PROGRAM)
      execute_process(COMMAND ${NODE_PROGRAM} -p "process.versions.node.split('.')[0]"
                      OUTPUT_VARIABLE NODE_MAJOR OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
      if (NODE_MAJOR GREATER_EQUAL 20)
        add_test(test_lesma_sources_wasm ${BASH_PROGRAM} ${CMAKE_CURRENT_SOURCE_DIR}/scripts/run_tests.sh ${CMAKE_CURRENT_BINARY_DIR}/lesma)
        set_tests_properties(test_lesma_sources_wasm PROPERTIES WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
                             ENVIRONMENT "LESMA_TEST_WASM=1")
        # What the hosts give a program (tools/wasm/runtime.mjs): HTTP, files, commands, time zones.
        add_test(NAME test_lesma_wasm_host
                 COMMAND ${NODE_PROGRAM} ${CMAKE_CURRENT_SOURCE_DIR}/tools/wasm/test-host.mjs ${CMAKE_CURRENT_BINARY_DIR}/lesma
                 WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
      endif ()
    endif ()
    # `lesma run` / `lesma compile` on a project (les.jsonc).
    add_test(test_lesma_project ${BASH_PROGRAM} ${CMAKE_CURRENT_SOURCE_DIR}/scripts/test_project.sh ${CMAKE_CURRENT_BINARY_DIR}/lesma)
    # `lesma test`: finding @test functions, running them, and reporting failures and crashes.
    add_test(test_lesma_test_command ${BASH_PROGRAM} ${CMAKE_CURRENT_SOURCE_DIR}/scripts/test_test_command.sh ${CMAKE_CURRENT_BINARY_DIR}/lesma)
    # The CLI around a program: dependency warnings, colors, reports of programs that call exit.
    add_test(test_lesma_cli ${BASH_PROGRAM} ${CMAKE_CURRENT_SOURCE_DIR}/scripts/test_cli.sh ${CMAKE_CURRENT_BINARY_DIR}/lesma)
    # The package manager against a file:// mirror of tests/lesma/packages (no network).
    add_test(test_lesma_packages ${BASH_PROGRAM} ${CMAKE_CURRENT_SOURCE_DIR}/scripts/test_packages.sh ${CMAKE_CURRENT_BINARY_DIR}/lesma)
    # run_tests.sh's watchdog stops tests that hang (forked children included) and the suite ends.
    add_test(test_lesma_watchdog ${BASH_PROGRAM} ${CMAKE_CURRENT_SOURCE_DIR}/scripts/test_watchdog.sh ${CMAKE_CURRENT_BINARY_DIR}/lesma)
    if (LESMA_BUILD_LSP)
      # `lesma lsp` starts and answers `initialize`.
      add_test(test_lesma_lsp ${BASH_PROGRAM} ${CMAKE_CURRENT_SOURCE_DIR}/scripts/test_lsp.sh ${CMAKE_CURRENT_BINARY_DIR}/lesma)
    endif ()
  endif (BASH_PROGRAM)

  add_test(AllTestsInMain ${TESTS_NAME})
endif ()

# Benchmarks
if (LESMA_BUILD_BENCHMARKS)
  message(STATUS "Building Lesma Benchmarks")

  # Google Benchmark via FetchContent: the pinned vcpkg port passes `-Werror=old-style-cast` as a
  # CMake argument, which CMake 4 rejects as an unknown warning category.
  set(BENCHMARK_ENABLE_TESTING OFF CACHE BOOL "" FORCE)
  set(BENCHMARK_ENABLE_GTEST_TESTS OFF CACHE BOOL "" FORCE)
  set(BENCHMARK_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
  set(BENCHMARK_ENABLE_WERROR OFF CACHE BOOL "" FORCE)
  include(FetchContent)
  FetchContent_Declare(
    googlebenchmark
    GIT_REPOSITORY https://github.com/google/benchmark.git
    GIT_TAG v1.9.4
    GIT_SHALLOW TRUE
  )
  FetchContent_MakeAvailable(googlebenchmark)
  find_package(CLI11 CONFIG REQUIRED)

  set(BENCHMARKS_NAME lesma_benchmark)
  set(BENCHMARK_SOURCES benchmark/benchmark.cpp benchmark/benchmark_main.cpp
                          benchmark/SuiteWallClock.cpp)

  add_executable(${BENCHMARKS_NAME} ${BENCHMARK_SOURCES})
  target_include_directories(${BENCHMARKS_NAME} PRIVATE "${CMAKE_SOURCE_DIR}/benchmark")
  target_link_libraries(${BENCHMARKS_NAME} PRIVATE ${LIB_NAME} benchmark::benchmark CLI11::CLI11)
  # Target name differs from Google Benchmark's `benchmark` library; the binary keeps its name.
  set_target_properties(${BENCHMARKS_NAME} PROPERTIES OUTPUT_NAME benchmark)
endif ()

# CPack
if (LESMA_BUILD_DIST)
  include(InstallRequiredSystemLibraries)

  install(TARGETS ${CLI_NAME} RUNTIME DESTINATION bin)
  if (LESMA_LLD_SHIM)
    install(TARGETS lesma_lld LIBRARY DESTINATION lib)
  endif ()
  install(DIRECTORY ${SRC_DIR}/stdlib DESTINATION .)
  if (LESMA_PREBUILD_STDLIB AND NOT CMAKE_CROSSCOMPILING)
    install(DIRECTORY $<TARGET_FILE_DIR:${CLI_NAME}>/stdlib-objects DESTINATION lib/lesma)
  endif ()

  set(CPACK_GENERATOR "TGZ")
  set(CPACK_PACKAGE_VENDOR Lesma)
  set(CPACK_PACKAGE_VERSION_MAJOR ${PROJECT_VERSION_MAJOR})
  set(CPACK_PACKAGE_VERSION_MINOR ${PROJECT_VERSION_MINOR})
  set(CPACK_PACKAGE_VERSION_PATCH ${PROJECT_VERSION_PATCH})
  set(CPACK_PACKAGE_FILE_NAME "${PROJECT_NAME}-${CMAKE_SYSTEM_NAME}-${CMAKE_SYSTEM_PROCESSOR}")
  set(CPACK_PACKAGE_HOMEPAGE_URL "https://lesma.dev/")
  set(CPACK_PACKAGE_ICON "${CMAKE_CURRENT_SOURCE_DIR}/tools/docs/src/assets/logo.svg")
  set(CPACK_RESOURCE_FILE_LICENSE "${CMAKE_CURRENT_SOURCE_DIR}/LICENSE.txt")
  include(CPack)
endif ()