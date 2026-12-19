###############################################################################
# Copyright (C) 2025 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################

cmake_minimum_required(VERSION 3.5)
project(aiehlc)



# Set the C++ standard to C++17
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)


set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
# Default to Release, but let the user override on the command line
# (e.g. -DCMAKE_BUILD_TYPE=Debug / RelWithDebInfo) to get a debuggable aiehlc.
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

# ---- Size reduction flags ----
# -ffunction-sections/-fdata-sections: put each function/data in its own ELF section
# -Wl,--gc-sections: linker discards unreferenced sections (removes unused LLVM code)
# -Wl,--icf=all: Identical Code Folding via gold linker (merges duplicate functions)
# -fvisibility=hidden/-fvisibility-inlines-hidden: hide symbols to enable more ICF
set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -ffunction-sections -fdata-sections -fvisibility=hidden -fvisibility-inlines-hidden")
set(CMAKE_C_FLAGS   "${CMAKE_C_FLAGS}   -ffunction-sections -fdata-sections -fvisibility=hidden")
set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} -Wl,--gc-sections -Wl,--icf=all -fuse-ld=gold")

set(AIEHLC_LLVM_MIN_MAJOR 24)
option(AIEHLC_AUTO_BUILD_LLVM "Build LLVM with script/llvm/build.sh when none is found" ON)
# Main checkout of this repo: the parent of `git rev-parse --git-common-dir`
# (the same .git for every worktree). Not a git checkout -> this source tree.
set(_aiehlc_main_dir "${CMAKE_CURRENT_SOURCE_DIR}")
execute_process(COMMAND git -C "${CMAKE_CURRENT_SOURCE_DIR}" rev-parse --git-common-dir
                OUTPUT_VARIABLE _git_common_dir OUTPUT_STRIP_TRAILING_WHITESPACE
                RESULT_VARIABLE _git_common_rc ERROR_QUIET)
if(_git_common_rc EQUAL 0 AND NOT "${_git_common_dir}" STREQUAL "")
  get_filename_component(_git_common_dir "${_git_common_dir}" ABSOLUTE BASE_DIR "${CMAKE_CURRENT_SOURCE_DIR}")
  get_filename_component(_git_common_name "${_git_common_dir}" NAME)
  if("${_git_common_name}" STREQUAL ".git")
    get_filename_component(_aiehlc_main_dir "${_git_common_dir}" DIRECTORY)
  endif()
endif()
set(_llvm_src_default "${_aiehlc_main_dir}/thirdparty/llvm-project-24")
if(DEFINED ENV{AIEHLC_LLVM_SRC_DIR} AND NOT "$ENV{AIEHLC_LLVM_SRC_DIR}" STREQUAL "")
  set(_llvm_src_default "$ENV{AIEHLC_LLVM_SRC_DIR}")
endif()
set(_llvm_src_own "${CMAKE_CURRENT_SOURCE_DIR}/thirdparty/llvm-project-24")
set(_llvm_src_main19 "${_aiehlc_main_dir}/thirdparty/llvm-project")
get_filename_component(_llvm_src_sibling "${CMAKE_CURRENT_SOURCE_DIR}/../llvm-project" ABSOLUTE)
set(AIEHLC_LLVM_SRC_DIR "${_llvm_src_default}" CACHE PATH "llvm-project checkout used by the LLVM auto-build")
# A build dir configured by an older CMakeLists caches an old default (the
# sibling ../llvm-project, or a worktree's own thirdparty/llvm-project); follow
# the new shared default. An LLVM already built at either place is still found
# through the candidate list below.
if("${AIEHLC_LLVM_SRC_DIR}" STREQUAL "${_llvm_src_sibling}"
   OR "${AIEHLC_LLVM_SRC_DIR}" STREQUAL "${_llvm_src_own}"
   OR "${AIEHLC_LLVM_SRC_DIR}" STREQUAL "${_llvm_src_main19}")
  set(AIEHLC_LLVM_SRC_DIR "${_llvm_src_default}" CACHE PATH "llvm-project checkout used by the LLVM auto-build" FORCE)
endif()

function(aiehlc_llvm_usable dir out)
  if(EXISTS "${dir}/bin/llvm-config"
     AND EXISTS "${dir}/lib/cmake/clang/ClangConfig.cmake"
     AND EXISTS "${dir}/lib/cmake/mlir/MLIRConfig.cmake")
    execute_process(COMMAND "${dir}/bin/llvm-config" --version OUTPUT_VARIABLE _ver
                    OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
    string(REGEX MATCH "^[0-9]+" _major "${_ver}")
    if(_major AND NOT _major LESS AIEHLC_LLVM_MIN_MAJOR)
      set(${out} TRUE PARENT_SCOPE)
    else()
      message(STATUS "Skipping LLVM ${dir} (${_ver}): aiehlc needs ${AIEHLC_LLVM_MIN_MAJOR}+")
      set(${out} FALSE PARENT_SCOPE)
    endif()
  else()
    set(${out} FALSE PARENT_SCOPE)
  endif()
endfunction()

set(_llvm_explicit FALSE)
if(DEFINED LLVM_INSTALL_DIR AND NOT "${LLVM_INSTALL_DIR}" STREQUAL "")
  set(_llvm_explicit TRUE)
  set(_llvm_dir "${LLVM_INSTALL_DIR}")
elseif(DEFINED ENV{LLVM_INSTALL_DIR} AND NOT "$ENV{LLVM_INSTALL_DIR}" STREQUAL "")
  set(_llvm_explicit TRUE)
  set(_llvm_dir "$ENV{LLVM_INSTALL_DIR}")
endif()
# A stale LLVM_INSTALL_DIR (missing, another machine's path, or older than the minimum)
# must not block the build: warn, then search / auto-build as if it were unset.
if(_llvm_explicit)
  aiehlc_llvm_usable("${_llvm_dir}" _ok)
  if(NOT _ok)
    message(WARNING "LLVM_INSTALL_DIR=${_llvm_dir} has no llvm-config + Clang/MLIR "
                    "${AIEHLC_LLVM_MIN_MAJOR}+ cmake packages; ignoring it and searching for another")
    set(_llvm_explicit FALSE)
  endif()
endif()
if(NOT _llvm_explicit)
  set(_llvm_dir "")
  foreach(_cand "${AIEHLC_LLVM_SRC_DIR}/build" "$ENV{AIEHLC_LLVM_BUILD}"
                "${_llvm_src_own}/build" "${_llvm_src_main19}/build" "${_llvm_src_sibling}/build" "/usr/local")
    if("${_cand}" STREQUAL "")
      continue()
    endif()
    aiehlc_llvm_usable("${_cand}" _ok)
    if(_ok)
      set(_llvm_dir "${_cand}")
      break()
    endif()
  endforeach()
endif()

if(NOT _llvm_explicit AND "${_llvm_dir}" STREQUAL "")
  if(NOT AIEHLC_AUTO_BUILD_LLVM)
    message(FATAL_ERROR "No LLVM/Clang/MLIR 24+ found. Run: bash script/llvm/build.sh, "
                        "or pass -DLLVM_INSTALL_DIR=<llvm build>.")
  endif()
  # Fail before the (long) build if the LLVM location cannot be written:
  # check the deepest existing directory of AIEHLC_LLVM_SRC_DIR (and its build/).
  foreach(_want "${AIEHLC_LLVM_SRC_DIR}" "${AIEHLC_LLVM_SRC_DIR}/build")
    set(_probe "${_want}")
    while(NOT EXISTS "${_probe}")
      get_filename_component(_probe "${_probe}" DIRECTORY)
    endwhile()
    execute_process(COMMAND test -w "${_probe}" RESULT_VARIABLE _not_writable)
    if(NOT _not_writable EQUAL 0)
      message(FATAL_ERROR
        "No LLVM found, and cannot build it into ${AIEHLC_LLVM_SRC_DIR}: "
        "no write permission on ${_probe}.\n"
        "Choose a writable location:   cmake .. -DAIEHLC_LLVM_SRC_DIR=<writable dir>\n"
        "or use an existing LLVM build: cmake .. -DLLVM_INSTALL_DIR=<llvm build dir>")
    endif()
  endforeach()
  message(STATUS "No LLVM 24+ found: building LLVM with script/llvm/build.sh into "
                 "${AIEHLC_LLVM_SRC_DIR}/build (this takes a while)")
  execute_process(
    COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/script/llvm/build.sh" "${AIEHLC_LLVM_SRC_DIR}"
    RESULT_VARIABLE _llvm_build_rc)
  set(_llvm_dir "${AIEHLC_LLVM_SRC_DIR}/build")
  aiehlc_llvm_usable("${_llvm_dir}" _ok)
  if(NOT _llvm_build_rc EQUAL 0 OR NOT _ok)
    message(FATAL_ERROR "script/llvm/build.sh failed (rc=${_llvm_build_rc}); see the output above.")
  endif()
endif()
set(LLVM_INSTALL_DIR "${_llvm_dir}" CACHE PATH "Root of an LLVM/Clang/MLIR install" FORCE)
unset(LLVM_CONFIG CACHE)
message(STATUS "Found LLVM ${LLVM_INSTALL_DIR}/bin/")

set(CMAKE_PREFIX_PATH "${LLVM_INSTALL_DIR}/bin/" ${CMAKE_PREFIX_PATH})
find_program(LLVM_CONFIG llvm-config PATHS "${LLVM_INSTALL_DIR}/bin" NO_DEFAULT_PATH REQUIRED)
#find_package(LLVM REQUIRED CONFIG)

message(STATUS "Found LLVM ${LLVM_CONFIG}")

#message(STATUS "Found LLVM ${LLVM_PACKAGE_VERSION}")
#message(STATUS "Using LLVMConfig.cmake in: ${LLVM_DIR}")

execute_process(
  COMMAND ${LLVM_CONFIG} --includedir
  OUTPUT_VARIABLE LLVM_INCLUDE_DIRS
  OUTPUT_STRIP_TRAILING_WHITESPACE
)

execute_process(
  COMMAND ${LLVM_CONFIG} --cxxflags
  OUTPUT_VARIABLE LLVM_DEFINITIONS
  OUTPUT_STRIP_TRAILING_WHITESPACE
)


include_directories(${LLVM_INCLUDE_DIRS})
include_directories(${LLVM_INSTALL_DIR}/include/)

message(STATUS "LLVM_INCLUDE_DIRS is: ${LLVM_INCLUDE_DIRS}")

#LLVM_DEFINITIONS will cause a conflict with boost::btree, and complain undefined reference to `boost::throw_exception(
# the reason why that happen is because in LLVM_DEFINITIONS there is a -fno-exceptions ,that will cause the said issue
#add_definitions(${LLVM_DEFINITIONS})

#set(CMAKE_PREFIX_PATH "${LLVM_INSTALL_DIR}/lib/cmake/clang" ${CMAKE_PREFIX_PATH})
#find_package(Clang REQUIRED CONFIG)
set(CMAKE_PREFIX_PATH "${LLVM_INSTALL_DIR}/lib/cmake/clang" ${CMAKE_PREFIX_PATH})
find_package(Clang REQUIRED CONFIG)

message(STATUS "Found Clang ${Clang_PACKAGE_VERSION}")
message(STATUS "Using ClangConfig.cmake in: ${Clang_DIR}")

message(STATUS "Clang_INCLUDE_DIRS is: ${Clang_INCLUDE_DIRS}")
message(STATUS "CLANG_INCLUDE_DIRS is: ${CLANG_INCLUDE_DIRS}")

include_directories(${Clang_INCLUDE_DIRS})
include_directories(${CLANG_INCLUDE_DIRS})
include_directories("./src/mlir/mlirfront/")
include_directories("./src/mlir/mlirfront/tilinglinalg/pass/")
# routingmanager.h (routing dialect attrs/ops: aiehlc.cc records the kernel
# tiling and halo slab size on routing IR ops) and its generated .inc files.
include_directories("./src/mlir/mlirfront/tilinglinalg/routing/")
include_directories("./src/mlir/mlirfront/tilinglinalg/routing/inc/")


#fiind antlr include
#find_path(ANTLR4_INCLUDE_DIR antlr4-runtime/antlr4-runtime.h PATH_SUFFIXES include)
#if(ANTLR4_INCLUDE_DIR)
#    message("ANTLR4 Include Directory: ${ANTLR4_INCLUDE_DIR}")
#    include_directories(${ANTLR4_INCLUDE_DIR}/antlr4-runtime/)
#else()
#    message(FATAL_ERROR "ANTLR4 runtime header not found.")
#endif()
#find antlr lib
#execute_process(COMMAND dpkg-query -L libantlr4-runtime-dev
#                OUTPUT_VARIABLE ANTLR4_PACKAGE_FILES
#                RESULT_VARIABLE DPkg_RESULT)

#string(STRIP ${ANTLR4_PACKAGE_FILES} ANTLR4_PACKAGE_FILES)

#string(REPLACE "\n" ";" ANTLR4_PACKAGE_FILES_LIST ${ANTLR4_PACKAGE_FILES})

#foreach(FILE_PATH IN LISTS ANTLR4_PACKAGE_FILES_LIST)
#    if(FILE_PATH MATCHES "\\.so$")
#        list(APPEND ANTLR4_LIBRARY_PATHS_LIST ${FILE_PATH})
#    endif()
#endforeach()

#message("ANTLR4 Library Paths: ${ANTLR4_LIBRARY_PATHS_LIST}")
#####
find_package(Boost REQUIRED CONFIG)
#find_package(Boost 1.89.0 REQUIRED)
# MLIR
# zstd fallback (GAP-aiehlc-build-0a0b74/14b6ad): LLVM built with LLVM_ENABLE_ZSTD
# exports zstd::libzstd_shared in its link interface, but Findzstd needs zstd.h and
# libzstd.so (the -dev package). Hosts with only the runtime libzstd.so.1 then fail at
# generate time with "zstd::libzstd_shared not found". aiehlc only links zstd, so if
# the regular lookup fails create the IMPORTED target from the runtime library.
set(CMAKE_PREFIX_PATH "${LLVM_INSTALL_DIR}/lib/cmake/mlir" ${CMAKE_PREFIX_PATH})
list(APPEND CMAKE_MODULE_PATH "${LLVM_INSTALL_DIR}/lib/cmake/llvm")
find_package(zstd QUIET)
if(NOT TARGET zstd::libzstd_shared)
  find_library(AIEHLC_ZSTD_RUNTIME_LIB NAMES zstd libzstd.so.1)
  if(AIEHLC_ZSTD_RUNTIME_LIB)
    add_library(zstd::libzstd_shared SHARED IMPORTED GLOBAL)
    set_target_properties(zstd::libzstd_shared PROPERTIES
        IMPORTED_LOCATION "${AIEHLC_ZSTD_RUNTIME_LIB}")
    message(STATUS "zstd fallback: ${AIEHLC_ZSTD_RUNTIME_LIB}")
  else()
    message(WARNING "zstd fallback: no libzstd found; LLVM link interface may fail")
  endif()
else()
  message(STATUS "zstd: using zstd::libzstd_shared from Findzstd (${zstd_LIBRARY})")
endif()
find_package(MLIR REQUIRED CONFIG PATHS ${MLIR_DIR})

include_directories(${MLIR_INCLUDE_DIRS})

set(SOURCE_FILES ./src/llvm/aiehlc.cc
    ./src/llvm/convautotile/conv_autotile.cpp
    ./src/llvm/convautotile/conv_desugar.cpp
    ./src/llvm/convautotile/kernel_trace.cpp
    ./src/llvm/convautotile/kernel_static.cpp
    ./src/llvm/convautotile/kernel_front.cpp
    ./src/llvm/convautotile/trace_routing.cpp
    ./src/llvm/convautotile/kernel_template.cpp
    ./src/llvm/convautotile/kernel_fuse.cpp
    ./src/llvm/convautotile/kernel_autotune.cpp
    ./src/llvm/convautotile/gemm_autotile.cpp
    ./src/llvm/convautotile/text_cond.cpp)
set(mlirfrontend src/mlir/mlirfront/)

add_executable(aiehlc ${SOURCE_FILES})
target_include_directories(aiehlc PRIVATE ./src/llvm)
# trace_routing.cpp uses ResourceMgr (linked through mlirtestlib)
target_include_directories(aiehlc PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/mlir/mlirfront/tilinglinalg/pass/routingimplement/include
    ${CMAKE_CURRENT_SOURCE_DIR}/src/mlir/mlirfront/tilinglinalg/pass/routingimplement/include/hw
    ${CMAKE_CURRENT_SOURCE_DIR}/src/mlir/runtime)
target_compile_definitions(aiehlc PRIVATE AIEHLC_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")

# Conv2d auto-tiling model CLI (backend of script/convtune, the AutoTVM tuner).
add_executable(aiehlc-convtile ./src/llvm/convautotile/convtile_cli.cpp
    ./src/llvm/convautotile/conv_autotile.cpp ./src/llvm/convautotile/conv_desugar.cpp
    ./src/llvm/convautotile/kernel_trace.cpp
    ./src/llvm/convautotile/kernel_static.cpp
    ./src/llvm/convautotile/kernel_front.cpp ./src/llvm/convautotile/trace_routing.cpp
    ./src/llvm/convautotile/kernel_template.cpp
    ./src/llvm/convautotile/kernel_fuse.cpp
    ./src/llvm/convautotile/kernel_autotune.cpp
    ./src/llvm/convautotile/fe_text.cpp
    ./src/llvm/convautotile/text_cond.cpp
    # ResourceMgr (stream-switch rules + router) for the trace's MemTile routing check
    ./src/mlir/mlirfront/tilinglinalg/pass/routingimplement/hw/ResourceManager.cpp
    ./src/mlir/mlirfront/tilinglinalg/pass/routingimplement/hw/hwresource.cpp
    ./src/mlir/runtime/aie_runtime_resource.c)

target_compile_definitions(aiehlc-convtile PRIVATE AIEHLC_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
target_include_directories(aiehlc-convtile PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/mlir/mlirfront/tilinglinalg/pass/routingimplement/include
    ${CMAKE_CURRENT_SOURCE_DIR}/src/mlir/mlirfront/tilinglinalg/pass/routingimplement/include/hw
    ${CMAKE_CURRENT_SOURCE_DIR}/src/mlir/runtime)
# kernel_trace.cpp / kernel_front.cpp use std::thread: glibc < 2.34 keeps
# pthread_create in libpthread, so link it explicitly.
find_package(Threads REQUIRED)
target_link_libraries(aiehlc-convtile PRIVATE Threads::Threads)

# Strip only for non-debug builds. In Debug / RelWithDebInfo we keep the symbol
# table + DWARF so gdb (e.g. `source script/aiehlc.sh -gdb ...`) can resolve
# functions like buildOutputTileDescriptor and set real breakpoints.
if(NOT CMAKE_BUILD_TYPE STREQUAL "Debug" AND NOT CMAKE_BUILD_TYPE STREQUAL "RelWithDebInfo")
    add_custom_command(TARGET aiehlc POST_BUILD
        COMMAND ${CMAKE_STRIP} $<TARGET_FILE:aiehlc>
        COMMENT "Stripping binary..."
    )
endif()

llvm_map_components_to_libnames(llvm_libs support core irreader)
# this will cause "LLVM Option 'help-list' registered more than once“ issue
#target_link_libraries(aiehlc PRIVATE ${llvm_libs})
add_subdirectory(${mlirfrontend})

message(STATUS "Found sub dir ${sub_lib_dir}")
link_directories(${CMAKE_CURRENT_SOURCE_DIR}/build/${sub_lib_dir})
target_link_libraries(aiehlc PRIVATE
    clangTooling
    clangBasic
    clangASTMatchers
	mlirtestlib
	aiehlctape
	${ANTLR4_LIBRARY_PATHS_LIST}
    MLIREmitCDialect  
    MLIRTargetCpp 
    MLIRNVVMDialect
    MLIRNVVMToLLVMIRTranslation
    MLIRGPUToNVVMTransforms
    MLIRGPUToGPURuntimeTransforms
    MLIRGPUTransforms
	MLIRIR
	MLIRControlFlowToLLVM
	MLIRBytecodeWriter
    MLIRParser
    # MLIR
    # MLIRStandardOps
	MLIRPass
	MLIRTransforms
	MLIRLLVMDialect
	MLIRSupport
	MLIRTargetLLVMIRExport
	MLIRMathToLLVM
			#MLIRROCDLToLLVMIRTranslation
			#MLIRGPUDialect
			MLIRSCFToEmitC
			#MLIRSCFToControlFlow
			#MLIRIndexToLLVM
			#MLIRGPUToROCDLTransforms
			#LLVM
    #the tiling logic need these
    MLIRFuncDialect
    MLIRFuncTransforms
    MLIRLinalgDialect
    MLIRLinalgTransforms
    MLIRMemRefDialect
    MLIRTransformDialect
    MLIRTransformUtils
    MLIRLinalgTransformOps
    MLIRTransformDialectTransforms
    #tiling logic end
    LLVMPasses
    #LLVMNVPTXCodeGen
    #LLVMNVPTXAsmPrinter
    #LLVMAMDGPUCodeGen
    #LLVMAMDGPUAsmParser
    dl
		#LLVM # use this replace ${llvm_libs} to fix the register more than once issue
)
