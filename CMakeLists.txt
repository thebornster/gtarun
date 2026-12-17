cmake_minimum_required(VERSION 3.24)
project(gta_sa_port LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_C_STANDARD 11)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()

# third_party/sdl3 is SDL built with libusb, which Xbox 360 pads such as the F710 in X mode need on macOS.
list(APPEND CMAKE_PREFIX_PATH /opt/homebrew/opt/llvm /opt/homebrew/opt/zydis /opt/homebrew/opt/zycore-c
  ${CMAKE_SOURCE_DIR}/third_party/sdl3 /opt/homebrew/opt/sdl3)
find_package(LLVM REQUIRED CONFIG)
find_package(zycore REQUIRED CONFIG)
find_package(zydis REQUIRED CONFIG)
find_package(SDL3 REQUIRED CONFIG)
find_package(PkgConfig REQUIRED)
pkg_check_modules(UNICORN REQUIRED IMPORTED_TARGET unicorn)

add_library(recomp_core STATIC
  recomp/pe.cpp
  recomp/lift.cpp
)
target_include_directories(recomp_core PUBLIC recomp)
target_include_directories(recomp_core SYSTEM PUBLIC ${LLVM_INCLUDE_DIRS})
target_compile_definitions(recomp_core PUBLIC ${LLVM_DEFINITIONS})
target_compile_options(recomp_core PRIVATE -Wall -Wextra)
# zydis-targets links plain "Zycore", so the linker needs its directory.
target_link_directories(recomp_core PUBLIC /opt/homebrew/opt/zycore-c/lib)
target_link_libraries(recomp_core PUBLIC LLVM Zydis::Zydis Zycore::Zycore)

add_executable(recomp
  recomp/main.cpp
  recomp/inspect.cpp
)
target_compile_options(recomp PRIVATE -Wall -Wextra)
target_link_libraries(recomp PRIVATE recomp_core)

add_library(runtime STATIC
  runtime/mem.cpp
  runtime/hle.cpp
  runtime/modules.cpp
  runtime/jit.cpp
  runtime/discover.cpp
  runtime/interp.cpp
  runtime/dispatch.cpp
  runtime/thread.cpp
  runtime/objects.cpp
  runtime/heap.cpp
  runtime/com.cpp
  win32/vfs.cpp
  win32/kernel32.cpp
  win32/user32.cpp
  win32/misc.cpp
  win32/ddraw.cpp
  win32/dsound.cpp
  win32/dinput8.cpp
  win32/xinput.cpp
  win32/d3d9.cpp
  win32/dshow.cpp
)
target_include_directories(runtime PUBLIC runtime win32)
# The d3d9 bridge compiles against DXVK's native Windows headers; the library itself is loaded at runtime.
set_source_files_properties(win32/d3d9.cpp PROPERTIES INCLUDE_DIRECTORIES
  "${CMAKE_SOURCE_DIR}/third_party/dxvk/include/native/directx;${CMAKE_SOURCE_DIR}/third_party/dxvk/include/native/windows")
target_compile_options(runtime PRIVATE -Wall -Wextra)
# The JIT's cache file stays valid until a file that shapes compiled code changes; editing one reconfigures.
set(JIT_CACHE_INPUTS recomp/cpu.h recomp/lift.h recomp/lift.cpp runtime/mem.h runtime/jit.cpp)
set(jit_cache_key "${LLVM_PACKAGE_VERSION} ${zydis_VERSION}")
foreach(f ${JIT_CACHE_INPUTS})
  file(SHA256 ${CMAKE_SOURCE_DIR}/${f} h)
  string(APPEND jit_cache_key " ${h}")
endforeach()
string(SHA256 jit_cache_key "${jit_cache_key}")
string(SUBSTRING ${jit_cache_key} 0 32 jit_cache_key)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${JIT_CACHE_INPUTS})
set_property(SOURCE runtime/jit.cpp APPEND PROPERTY COMPILE_DEFINITIONS JIT_CACHE_KEY="${jit_cache_key}")
target_link_libraries(runtime PUBLIC recomp_core PkgConfig::UNICORN SDL3::SDL3)

add_executable(gtarun tools/gtarun.cpp)
target_compile_options(gtarun PRIVATE -Wall -Wextra)
target_link_libraries(gtarun PRIVATE runtime)

add_executable(difftest tests/difftest.cpp)
target_compile_options(difftest PRIVATE -Wall -Wextra)
target_include_directories(difftest PRIVATE runtime)
target_link_libraries(difftest PRIVATE recomp_core PkgConfig::UNICORN)

# Test guest programs: freestanding i686 Windows PE images built with Homebrew LLVM/LLD.
set(GUEST_CLANG /opt/homebrew/opt/llvm/bin/clang)
set(GUEST_LINK /opt/homebrew/opt/lld/bin/lld-link)
file(GLOB GUEST_PROGS ${CMAKE_SOURCE_DIR}/tests/progs/*.c)
set(GUEST_EXES)
foreach(src ${GUEST_PROGS})
  get_filename_component(name ${src} NAME_WE)
  set(obj ${CMAKE_BINARY_DIR}/guest/${name}.obj)
  set(exe ${CMAKE_BINARY_DIR}/guest/${name}.exe)
  set(arch -march=pentiumpro)
  if(name STREQUAL "sse")
    set(arch -march=pentium4 -mfpmath=sse)
  endif()
  add_custom_command(
    OUTPUT ${exe}
    COMMAND ${CMAKE_COMMAND} -E make_directory ${CMAKE_BINARY_DIR}/guest
    COMMAND ${GUEST_CLANG} -target i686-pc-windows-msvc ${arch} -O2 -fno-math-errno -ffreestanding -fno-stack-protector
            -fno-builtin -c ${src} -o ${obj}
    COMMAND ${GUEST_LINK} /nologo /nodefaultlib /entry:entry /subsystem:console
            /base:0x400000 /fixed ${obj} /out:${exe}
    DEPENDS ${src}
  )
  list(APPEND GUEST_EXES ${exe})
endforeach()
add_custom_target(guest_progs ALL DEPENDS ${GUEST_EXES})

# Each guest program must produce the same result translated and fully interpreted.
enable_testing()
foreach(exe ${GUEST_EXES})
  get_filename_component(name ${exe} NAME_WE)
  add_test(NAME run_${name}
    COMMAND sh -c "a=$($<TARGET_FILE:gtarun> --interp ${exe}) && b=$($<TARGET_FILE:gtarun> ${exe}) && echo \"$a / $b\" && test \"$a\" = \"$b\"")
  add_test(NAME run_${name}_tier2
    COMMAND sh -c "a=$($<TARGET_FILE:gtarun> --interp ${exe}) && b=$(GTARUN_JIT_TIER=2 $<TARGET_FILE:gtarun> --no-cache ${exe}) && echo \"$a / $b\" && test \"$a\" = \"$b\"")
endforeach()
