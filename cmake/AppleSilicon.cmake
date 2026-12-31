# Initial cache shared by the native importer and the game. Load with -C before
# project() so CMake's compiler probes use the same architecture and SDK.
if(NOT "$ENV{CXX}" STREQUAL "")
    set(compiler "$ENV{CXX}")
else()
    execute_process(COMMAND brew --prefix llvm@21
        OUTPUT_VARIABLE llvm_root OUTPUT_STRIP_TRAILING_WHITESPACE
        COMMAND_ERROR_IS_FATAL ANY)
    set(compiler "${llvm_root}/bin/clang++")
endif()
execute_process(COMMAND "${compiler}" --version OUTPUT_VARIABLE version RESULT_VARIABLE result)
if(NOT result EQUAL 0 OR NOT version MATCHES "^(Homebrew )?clang version 21\\.")
    message(FATAL_ERROR
        "Apple Silicon requires LLVM Clang 21. Install llvm@21 with Homebrew "
        "or set CXX to its clang++ executable. Selected: ${compiler}")
endif()

execute_process(COMMAND xcrun --sdk macosx --show-sdk-path
    OUTPUT_VARIABLE sdk OUTPUT_STRIP_TRAILING_WHITESPACE
    COMMAND_ERROR_IS_FATAL ANY)
if(NOT EXISTS "${sdk}/usr/include/c++/v1/version")
    message(FATAL_ERROR "Missing libc++ headers in macOS SDK '${sdk}'. Check xcode-select and xcrun.")
endif()
set(CMAKE_CXX_COMPILER "${compiler}" CACHE STRING "LLVM Clang 21" FORCE)
set(CMAKE_OSX_ARCHITECTURES arm64 CACHE STRING "Apple Silicon" FORCE)
set(CMAKE_OSX_SYSROOT "${sdk}" CACHE PATH "macOS SDK" FORCE)
set(CMAKE_CXX_FLAGS "$ENV{CXXFLAGS} -nostdinc++ -isystem \"${sdk}/usr/include/c++/v1\""
    CACHE STRING "Use the SDK's libc++ with LLVM Clang" FORCE)
