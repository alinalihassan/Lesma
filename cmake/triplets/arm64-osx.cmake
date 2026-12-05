# vcpkg's arm64-osx triplet, built for the macOS the compiler supports
# (LESMA_MACOS_DEPLOYMENT_TARGET in tools/llvm/toolchain.env) rather than the build machine's.
set(VCPKG_TARGET_ARCHITECTURE arm64)
set(VCPKG_CRT_LINKAGE dynamic)
set(VCPKG_LIBRARY_LINKAGE static)
set(VCPKG_CMAKE_SYSTEM_NAME Darwin)
set(VCPKG_OSX_ARCHITECTURES arm64)
file(STRINGS "${CMAKE_CURRENT_LIST_DIR}/../../tools/llvm/toolchain.env" lesma_target
     REGEX "^LESMA_MACOS_DEPLOYMENT_TARGET=")
string(REPLACE "LESMA_MACOS_DEPLOYMENT_TARGET=" "" lesma_target "${lesma_target}")
set(VCPKG_OSX_DEPLOYMENT_TARGET "${lesma_target}")
