# SPDX-License-Identifier: GPL-3.0-or-later

cmake_minimum_required(VERSION 3.22)
project(idroid LANGUAGES CXX ASM)

# Android arm64 only: configure with the NDK toolchain (scripts/build.sh).
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

add_compile_options(-Wall -Wextra -Wno-unused-parameter -fno-exceptions -fno-rtti
                    -fno-stack-protector -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=0)

# Guest callbacks execute host text with the guest's TLS and reserved x18.
# Atomic operations must not call host runtime dispatch helpers either.
if(NOT CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64|i[3-6]86)$")
  set_source_files_properties(kernel/avc.cpp PROPERTIES COMPILE_OPTIONS "-ffixed-x18;-mno-outline-atomics")
endif()

set(IDROID_SOURCES
  kernel/main.cpp
  kernel/avc.cpp
  kernel/log.cpp
  kernel/darwin.cpp
  kernel/cred.cpp
  kernel/vm.cpp
  kernel/loader.cpp
  kernel/pacga.cpp
  kernel/commpage.cpp
  kernel/counter.cpp
  kernel/path.cpp
  kernel/identity.cpp
  kernel/signals.cpp
  kernel/isa_compat.cpp
  kernel/entry.S
  kernel/trap.cpp
  kernel/bsd.cpp
  kernel/bsd_aio.cpp
  kernel/bsd_lock.cpp
  kernel/bsd_fd.cpp
  kernel/bsd_sysctl.cpp
  kernel/bsd_proc.cpp
  kernel/bsd_fs.cpp
  kernel/bsd_net.cpp
  kernel/bsd_if.cpp
  kernel/bsd_misc.cpp
  kernel/fileport.cpp
  kernel/codesign.cpp
  kernel/mach.cpp
  kernel/mig.cpp
  kernel/ipc.cpp
  kernel/iosurface.cpp
  kernel/scaler.cpp
  kernel/gpu.cpp
  kernel/shm.cpp
  kernel/sem.cpp
  kernel/proc.cpp
  kernel/memobj.cpp
  kernel/iokit.cpp
  kernel/battery.cpp
  kernel/sensors.cpp
  kernel/torch.cpp
  kernel/wifi.cpp
  kernel/hostlink.cpp
  kernel/threads.cpp
  kernel/kevent.cpp
)
if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64|i[3-6]86)$")
  list(REMOVE_ITEM IDROID_SOURCES
    kernel/avc.cpp
    kernel/signals.cpp
    kernel/isa_compat.cpp
    kernel/entry.S
    kernel/trap.cpp)
endif()
if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64)$")
  option(IDROID_X86_TRANSLATOR "Link the Stela ARM64-to-x86_64 translator into ikernel" OFF)
  set(IDROID_EXEC_CRATE_DIR_DEFAULT "${CMAKE_CURRENT_SOURCE_DIR}/x86/idroid-exec")
  set(IDROID_EXEC_CRATE_DIR "${IDROID_EXEC_CRATE_DIR_DEFAULT}"
      CACHE PATH "Path to the idroid-exec Rust crate (C shim around a Stela-Mods checkout at ../stela-mods)")
  list(APPEND IDROID_SOURCES kernel/exec_stub_x86_64.cpp)
  if(IDROID_X86_TRANSLATOR)
    list(APPEND IDROID_SOURCES
      kernel/exec_translated_x86_64.cpp
      kernel/exec_translated_ctx_x86_64.cpp
      kernel/signals_state_x86_64.cpp
      kernel/trap.cpp)
  endif()
endif()
add_executable(ikernel ${IDROID_SOURCES})
target_include_directories(ikernel PRIVATE kernel)
target_link_options(ikernel PRIVATE -static)

if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64)$" AND IDROID_X86_TRANSLATOR)
  target_compile_definitions(ikernel PRIVATE IDROID_X86_TRANSLATOR=1)
  find_program(IDROID_CARGO cargo HINTS "$ENV{HOME}/.cargo/bin" REQUIRED)
  set(IDROID_EXEC_TARGET_DIR "${CMAKE_BINARY_DIR}/idroid-exec-target")
  set(IDROID_EXEC_LIB "${IDROID_EXEC_TARGET_DIR}/release/libidroid_exec.a")
  set(IDROID_EXEC_LIBS_FILE "${CMAKE_BINARY_DIR}/idroid_exec_native_libs.rsp")
  set(IDROID_EXEC_LOG "${CMAKE_BINARY_DIR}/idroid_exec_cargo.log")
  file(WRITE "${CMAKE_BINARY_DIR}/idroid_exec_cargo.cmake" [=[
if(NOT DEFINED CARGO OR NOT DEFINED CRATE_DIR OR NOT DEFINED TARGET_DIR OR
   NOT DEFINED LOG OR NOT DEFINED LIBS_FILE)
  message(FATAL_ERROR "idroid_exec_cargo.cmake: missing argument")
endif()
execute_process(
  COMMAND "${CARGO}" +1.99.1 rustc
          --manifest-path "${CRATE_DIR}/Cargo.toml"
          --release --offline -j2 --lib
          --target-dir "${TARGET_DIR}"
          -- --print native-static-libs
  OUTPUT_VARIABLE cargo_stdout
  ERROR_VARIABLE cargo_stderr
  RESULT_VARIABLE cargo_rc)
file(WRITE "${LOG}" "${cargo_stdout}${cargo_stderr}")
if(NOT cargo_rc EQUAL 0)
  message(FATAL_ERROR "cargo rustc failed (${cargo_rc}); see ${LOG}")
endif()
if(NOT cargo_stderr MATCHES "native-static-libs: ([^\n]+)")
  message(FATAL_ERROR "cargo did not report native-static-libs; see ${LOG}")
endif()
separate_arguments(native_libs UNIX_COMMAND "${CMAKE_MATCH_1}")
set(link_libs "")
foreach(lib IN LISTS native_libs)
  if(lib STREQUAL "-lgcc_s")
    # Static glibc has no libgcc_s.so; the g++ driver links libgcc_eh.a instead.
    list(APPEND link_libs "-lgcc_eh")
  else()
    list(APPEND link_libs "${lib}")
  endif()
endforeach()
string(JOIN " " link_line ${link_libs})
file(WRITE "${LIBS_FILE}" "${link_line}\n")
message(STATUS "idroid-exec native static libs: ${link_line}")
]=])
  file(GLOB_RECURSE IDROID_EXEC_DEPENDS
    "${IDROID_EXEC_CRATE_DIR}/Cargo.toml"
    "${IDROID_EXEC_CRATE_DIR}/Cargo.lock"
    "${IDROID_EXEC_CRATE_DIR}/src/*.rs"
    "${IDROID_EXEC_CRATE_DIR}/../*/Cargo.toml"
    "${IDROID_EXEC_CRATE_DIR}/../*/build.rs"
    "${IDROID_EXEC_CRATE_DIR}/../*/src/*.rs")
  add_custom_command(
    OUTPUT "${IDROID_EXEC_LIB}" "${IDROID_EXEC_LIBS_FILE}"
    COMMAND ${CMAKE_COMMAND} -E env "PATH=$ENV{HOME}/.cargo/bin:$ENV{PATH}"
            ${CMAKE_COMMAND}
            "-DCARGO=${IDROID_CARGO}"
            "-DCRATE_DIR=${IDROID_EXEC_CRATE_DIR}"
            "-DTARGET_DIR=${IDROID_EXEC_TARGET_DIR}"
            "-DLOG=${IDROID_EXEC_LOG}"
            "-DLIBS_FILE=${IDROID_EXEC_LIBS_FILE}"
            -P "${CMAKE_BINARY_DIR}/idroid_exec_cargo.cmake"
    DEPENDS ${IDROID_EXEC_DEPENDS}
    COMMENT "Building idroid-exec Rust staticlib with Stela translator"
    VERBATIM)
  add_custom_target(idroid_exec_build DEPENDS "${IDROID_EXEC_LIB}" "${IDROID_EXEC_LIBS_FILE}")
  add_dependencies(ikernel idroid_exec_build)
  target_link_libraries(ikernel PRIVATE "${IDROID_EXEC_LIB}")
  target_link_options(ikernel PRIVATE "@${IDROID_EXEC_LIBS_FILE}")
endif()
