###############################################################################
# Copyright (C) 2025 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################

cmake_minimum_required(VERSION 3.5)
project(mlirtest)
#set(CMAKE_C_COMPILER "/scratch/staff/huaj/mlirdocker/llvm-project/build/bin/clang")
#set(CMAKE_CXX_COMPILER "/scratch/staff/huaj/mlirdocker/llvm-project/build/bin/clang++")
set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -pthread")

# Set the C++ standard to C++17
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

#cmake_policy(SET CMP0075 NEW)

#set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
#set(LLVM_INSTALL_DIR /usr/local/)
set(LLVM_ROOT /usr/local/)

#message(STATUS "use set LLVM_ROOT to change LLVM into your local llvm if the compile failed!!!")
#set(LLVM_ROOT "/Users/llvm/llvm-project/build" CACHE PATH "Root of an LLVM/Clang/MLIR install")

if(DEFINED LLVM_INSTALL_DIR AND NOT "${LLVM_INSTALL_DIR}" STREQUAL "")
  set(LLVM_ROOT "${LLVM_INSTALL_DIR}" CACHE PATH "Root of LLVM/Clang/MLIR install" FORCE)
endif()
message(STATUS "use set LLVM_ROOT to change LLVM into your local LLVM")

set(LLVM_ROOT_BIN_ARG "")
list(APPEND LLVM_ROOT_BIN_ARG --llvm-bin "${LLVM_ROOT}/bin/")

if(LLVM_ROOT)
  list(APPEND CMAKE_PREFIX_PATH
       "${LLVM_ROOT}"
       "${LLVM_ROOT}/lib/cmake"
       "${LLVM_ROOT}/lib/cmake/llvm"
       "${LLVM_ROOT}/lib/cmake/clang"
       "${LLVM_ROOT}/lib/cmake/mlir")
endif()

# ---- Find packages (auto-resolve via CMAKE_PREFIX_PATH) ----------------------
find_package(LLVM  REQUIRED CONFIG)
find_package(Clang REQUIRED CONFIG)
find_package(MLIR  REQUIRED CONFIG)
find_package(Boost REQUIRED CONFIG)

message(STATUS "Found Clang ${Clang_PACKAGE_VERSION}")
message(STATUS "Using ClangConfig.cmake in: ${Clang_DIR}")

message(STATUS "Clang_INCLUDE_DIRS is: ${Clang_INCLUDE_DIRS}")
message(STATUS "CLANG_INCLUDE_DIRS is: ${CLANG_INCLUDE_DIRS}")

include_directories(${Clang_INCLUDE_DIRS})
include_directories(${CLANG_INCLUDE_DIRS})

include_directories(${Boost_INCLUDE_DIRS})

include_directories(${LLVM_INSTALL_DIR}/include/)

message(STATUS "Using ${CLANG_INCLUDE_DIRS}")

set(MLIR_INC_ARGS "")
foreach(dir IN LISTS MLIR_INCLUDE_DIRS)
  list(APPEND MLIR_INC_ARGS --mlir-include "${dir}")
endforeach()

# Use parent CMAKE_BUILD_TYPE (Release) — Debug adds ~35MB to binary
# set(CMAKE_BUILD_TYPE Debug)

#include_directories(${CMAKE_CURRENT_SOURCE_DIR}/../Parser
#	                  ./mlirpass/)
include_directories(./mlirpass/)
include_directories(./mlirlinkrelocate/)
include_directories(./tilinglinalg/)

#file(GLOB PARSER_FILES ${CMAKE_CURRENT_SOURCE_DIR}/../Parser/*.cpp)
message("Parser src Directory: ${PARSER_FILES}")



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

set(SOURCE_FILES ./AieFrontEndTest.cc)

set(SOURCE_LIB_FILES ./AieFrontEnd.cc)
list(APPEND SOURCE_LIB_FILES ./AieDialect.cc)
list(APPEND SOURCE_LIB_FILES ./AieLinkDialect.cpp)
list(APPEND SOURCE_LIB_FILES ./mlirpass/aiehybrid.cc)
list(APPEND SOURCE_LIB_FILES ./tilinglinalg/tilinglinalg.cpp)
list(APPEND SOURCE_LIB_FILES ./tilinglinalg/tilingpass.cpp)
list(APPEND SOURCE_LIB_FILES ./tilinglinalg/routing/routingmanager.cpp)
# tilinglinalg pass pipeline sources (dialect managers)
list(APPEND SOURCE_LIB_FILES ./tilinglinalg/routinghw/routinghwmanager.cpp)
list(APPEND SOURCE_LIB_FILES ./tilinglinalg/dataflowmap/dmap/dmapmanager.cpp)
list(APPEND SOURCE_LIB_FILES ./tilinglinalg/dataflowmap/dmaphop/dmaphopmanager.cpp)
list(APPEND SOURCE_LIB_FILES ./tilinglinalg/dataflowmap/dfschedule/dfschedulemanager.cpp)
list(APPEND SOURCE_LIB_FILES ./tilinglinalg/dataflowmap/dfscheblueprint/dfscheblueprintmanager.cpp)
# tilinglinalg pass pipeline sources (lowering passes)
list(APPEND SOURCE_LIB_FILES ./tilinglinalg/pass/routinghwlower.cpp)
list(APPEND SOURCE_LIB_FILES ./tilinglinalg/pass/routinghwverify.cpp)
list(APPEND SOURCE_LIB_FILES ./tilinglinalg/pass/routinglower.cpp)
list(APPEND SOURCE_LIB_FILES ./tilinglinalg/pass/routingunrolling.cpp)
list(APPEND SOURCE_LIB_FILES ./tilinglinalg/pass/routingdeadargclean.cpp)
list(APPEND SOURCE_LIB_FILES ./tilinglinalg/pass/routingconstantfold.cpp)
list(APPEND SOURCE_LIB_FILES ./tilinglinalg/pass/passroutingtodmap/routingtodmap.cpp)
list(APPEND SOURCE_LIB_FILES ./tilinglinalg/pass/passdmaptodmaphop/dmaptodmaphop.cpp)
list(APPEND SOURCE_LIB_FILES ./tilinglinalg/pass/passdmaphoptoroutinghw/passdmaphoptoroutinghw.cpp)
list(APPEND SOURCE_LIB_FILES ./tilinglinalg/pass/passdmaphoptoroutinghw/planroutes.cpp)
list(APPEND SOURCE_LIB_FILES ./tilinglinalg/pass/dataflowplan/dataflowplan.cpp)
list(APPEND SOURCE_LIB_FILES ./tilinglinalg/pass/dataflowplan/planemit.cpp)
list(APPEND SOURCE_LIB_FILES ./tilinglinalg/pass/dataflowplan/plansynth.cpp)
list(APPEND SOURCE_LIB_FILES ./tilinglinalg/pass/dataflowplan/planplio.cpp)
list(APPEND SOURCE_LIB_FILES ./tilinglinalg/pass/dataflowplan/planboard.cpp)
list(APPEND SOURCE_LIB_FILES ./tilinglinalg/pass/dataflowplan/plandma.cpp)
list(APPEND SOURCE_LIB_FILES ./tilinglinalg/pass/dataflowplan/planresource.cpp)
list(APPEND SOURCE_LIB_FILES ./tilinglinalg/pass/dataflowplan/planreadback.cpp)
list(APPEND SOURCE_LIB_FILES ./tilinglinalg/pass/dataflowplan/planpaths.cpp)
list(APPEND SOURCE_LIB_FILES ./tilinglinalg/pass/dataflowplan/planresident.cpp)
list(APPEND SOURCE_LIB_FILES ./tilinglinalg/pass/dataflowplan/planresidentaddr.cpp)
list(APPEND SOURCE_LIB_FILES ./tilinglinalg/pass/dataflowplan/planregionir.cpp)
# Blueprint lowering: host path + kernel path share helper/ (core-tile DMA, lock
# and buffer config both paths must agree on).
list(APPEND SOURCE_LIB_FILES ./tilinglinalg/pass/passblueprintlowering/helper/flowtransfer_common.cpp)
list(APPEND SOURCE_LIB_FILES ./tilinglinalg/pass/passblueprintlowering/helper/flowtransfer_host.cpp)
list(APPEND SOURCE_LIB_FILES ./tilinglinalg/pass/passblueprintlowering/helper/flowtransfer_kernel.cpp)
list(APPEND SOURCE_LIB_FILES ./tilinglinalg/pass/passblueprintlowering/passblueprinttoschedule/passblueprinttoschedule.cpp)
list(APPEND SOURCE_LIB_FILES ./tilinglinalg/pass/passblueprintlowering/passblueprinttoschedulekernel/passblueprinttoschedulekernel.cpp)
list(APPEND SOURCE_LIB_FILES ./tilinglinalg/pass/passdmaphoptodfscheblueprint/passdmaphoptodfscheblueprint.cpp)
list(APPEND SOURCE_LIB_FILES ./tilinglinalg/pass/passdmaphopprovenancemap/passdmaphopprovenancemap.cpp)
list(APPEND SOURCE_LIB_FILES ./tilinglinalg/pass/passdfscheduleprovenancemap/passdfscheduleprovenancemap.cpp)
list(APPEND SOURCE_LIB_FILES ./tilinglinalg/pass/passroutingprovenancemap/passroutingprovenancemap.cpp)
list(APPEND SOURCE_LIB_FILES ./tilinglinalg/pass/passroutingresourcemap/passroutingresourcemap.cpp)
list(APPEND SOURCE_LIB_FILES ./tilinglinalg/pass/passschedulecanonicalize/passschedulecanonicalize.cpp)
list(APPEND SOURCE_LIB_FILES ./tilinglinalg/pass/passschedulesequentialop/passschedulesequentialop.cpp)
list(APPEND SOURCE_LIB_FILES ./tilinglinalg/pass/passwaitmerge/passwaitmerge.cpp)
list(APPEND SOURCE_LIB_FILES ./tilinglinalg/pass/passgroupregwrite/passgroupregwrite.cpp)
list(APPEND SOURCE_LIB_FILES ./tilinglinalg/pass/passapitocontrolpacket/passapitocontrolpacket.cpp)
list(APPEND SOURCE_LIB_FILES ./tilinglinalg/pass/passdfschedulekernelaggregation/passdfschedulekernelaggregation.cpp)
list(APPEND SOURCE_LIB_FILES ./tilinglinalg/pass/passdfscheduletoapi/passdfscheduletoapi.cpp)
list(APPEND SOURCE_LIB_FILES ./tilinglinalg/pass/passdfscheduletokernelapi/passdfscheduletokernelapi.cpp)
list(APPEND SOURCE_LIB_FILES ./tilinglinalg/pass/passcoretraceinsert/passcoretraceinsert.cpp)
list(APPEND SOURCE_LIB_FILES ./tilinglinalg/pass/passstartiointerleave/passstartiointerleave.cpp)
list(APPEND SOURCE_LIB_FILES ./tilinglinalg/pass/passdfscheduleextern/passdfscheduleextern.cpp)
list(APPEND SOURCE_LIB_FILES ./tilinglinalg/pass/passdfscheduleextern/upperextern.cpp)
list(APPEND SOURCE_LIB_FILES ./tilinglinalg/pass/passdfscheduleextern/escapescan.cpp)
list(APPEND SOURCE_LIB_FILES ./tilinglinalg/pass/program/programcontext.cpp)
list(APPEND SOURCE_LIB_FILES ./tilinglinalg/pass/program/programbuild.cpp)
list(APPEND SOURCE_LIB_FILES ./tilinglinalg/pass/program/programemit.cpp)
list(APPEND SOURCE_LIB_FILES ./tilinglinalg/pass/program/programroute.cpp)
list(APPEND SOURCE_LIB_FILES ./tilinglinalg/pass/program/programbatch.cpp)
list(APPEND SOURCE_LIB_FILES ./tilinglinalg/pass/program/programpipelinescan.cpp)
list(APPEND SOURCE_LIB_FILES ./tilinglinalg/pass/program/programpipelinebuild.cpp)
list(APPEND SOURCE_LIB_FILES ./tilinglinalg/pass/program/programpipelinecheck.cpp)
list(APPEND SOURCE_LIB_FILES ./tilinglinalg/pass/program/programpipelineddr.cpp)
list(APPEND SOURCE_LIB_FILES ./tilinglinalg/pass/program/programpipelinedevice.cpp)
list(APPEND SOURCE_LIB_FILES ./tilinglinalg/pass/program/programpipelineextern.cpp)
list(APPEND SOURCE_LIB_FILES ./tilinglinalg/pass/program/programpipelinetape.cpp)
list(APPEND SOURCE_LIB_FILES ./tilinglinalg/pass/program/programpipelineemit.cpp)
list(APPEND SOURCE_LIB_FILES ./tilinglinalg/pass/program/programpipelinekernel.cpp)
list(APPEND SOURCE_LIB_FILES ./tilinglinalg/pass/program/programpipelinestream.cpp)
list(APPEND SOURCE_LIB_FILES ./tilinglinalg/pass/program/programpipelinecli.cpp)
list(APPEND SOURCE_LIB_FILES ./tilinglinalg/pass/program/programpipelineresident.cpp)
list(APPEND SOURCE_LIB_FILES ./tilinglinalg/pass/program/programlowered.cpp)
list(APPEND SOURCE_LIB_FILES ./tilinglinalg/pass/program/programextern.cpp)
list(APPEND SOURCE_LIB_FILES ./tilinglinalg/pass/program/programpipelinecoreprog.cpp)
list(APPEND SOURCE_LIB_FILES ./tilinglinalg/pass/passmemtilejoin/passmemtilejoin.cpp)
# tilinglinalg routing implementation
list(APPEND SOURCE_LIB_FILES ./tilinglinalg/pass/routingimplement/routing/routingpath.cpp)
list(APPEND SOURCE_LIB_FILES ./tilinglinalg/pass/routingimplement/hw/hwresource.cpp)
list(APPEND SOURCE_LIB_FILES ./tilinglinalg/pass/routingimplement/hw/ResourceManager.cpp)
list(APPEND SOURCE_LIB_FILES ./tilinglinalg/pass/routingimplement/routing/routingtopology.cpp)
# runtime control-plane resource reservation table (pure C, source of truth for ResourceMgr)
list(APPEND SOURCE_LIB_FILES ../runtime/aie_runtime_resource.c)
# tilinglinalg pipeline wrapper
list(APPEND SOURCE_LIB_FILES ./tilinglinalg/pass/tilinglinalg_pipeline.cpp)
# its text passes over a kernel unit (no LLVM in it; aiehlc and the convautotile tools use it too)
list(APPEND SOURCE_LIB_FILES ../../llvm/convautotile/fe_text.cpp)
# high-level aiegraph dialect (TVM/Relay -> aiegraph -> per-op routing)
list(APPEND SOURCE_LIB_FILES ./frontend/aiegraph/aiegraphmanager.cpp)
list(APPEND SOURCE_LIB_FILES ./frontend/aiegraph/lower/AiegraphLowerDriver.cpp)
list(APPEND SOURCE_LIB_FILES ./frontend/aiegraph/lower/AiegraphProgram.cpp)


add_executable(mlirtest ${SOURCE_FILES})
add_library(mlirtestlib ${SOURCE_LIB_FILES} )
#add_library(mlirtestlib ${SOURCE_LIB_FILES} ${PARSER_FILES})
# The _aiebackend pybind11 module links this static lib into a shared object,
# which requires position-independent code (else ld errors: R_X86_64_PC32 against
# TypeIDResolver<>::id "can not be used when making a shared object").
set_target_properties(mlirtestlib PROPERTIES POSITION_INDEPENDENT_CODE ON)


add_custom_target(
	aiedialectteablegen ALL
  COMMAND ${CMAKE_COMMAND} -E echo "Running custom script for AIE dialect..."
	COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/gen.sh ${MLIR_INC_ARGS} ${LLVM_ROOT_BIN_ARG}
  COMMENT "Executing custom script before building AIE Dialect from tablegen"
)

add_custom_target(
	aielinkerdialectgen ALL
  COMMAND ${CMAKE_COMMAND} -E echo "Running custom script for linker dialect..."
	COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/mlirlinkrelocate/gen.sh ${MLIR_INC_ARGS} ${LLVM_ROOT_BIN_ARG}
  COMMENT "Executing custom script before building AIE Linker Dialect from tablegen"
)

add_custom_target(
	routingtablegen ALL
  COMMAND ${CMAKE_COMMAND} -E echo "Running custom script for routing..."
	COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/tilinglinalg/routing/gen.sh ${MLIR_INC_ARGS} ${LLVM_ROOT_BIN_ARG}
  COMMENT "Executing custom script before building Routing Dialect from tablegen"
)

#for the routine dialect tablegen
include_directories(./tilinglinalg/routing/inc)
#for the routine dialect cpp
include_directories(./tilinglinalg/routing/)
#for the routinehw dialect tablegen
include_directories(./tilinglinalg/routinghw/inc)
#for the routinehw dialect cpp
include_directories(./tilinglinalg/routinghw/)
#for common.h used by tilinglinalg pass headers
include_directories(${CMAKE_CURRENT_SOURCE_DIR}/../)
#for aie_runtime_resource.h / aie_runtime_control_plan.h (runtime control-plane reservation table)
include_directories(${CMAKE_CURRENT_SOURCE_DIR}/../runtime/)
#for the routing lower pass
include_directories(./tilinglinalg/pass/)
# tilinglinalg pass include directories
include_directories(./tilinglinalg/pass/routingimplement/include/)
include_directories(./tilinglinalg/pass/passroutingtodmap/)
include_directories(./tilinglinalg/pass/passblueprintlowering/)
include_directories(./tilinglinalg/pass/passblueprintlowering/passblueprinttoschedule/)
include_directories(./tilinglinalg/pass/passblueprintlowering/passblueprinttoschedulekernel/)
include_directories(./tilinglinalg/pass/passdmaphoptodfscheblueprint/)
include_directories(./tilinglinalg/pass/passdmaphopprovenancemap/)
include_directories(./tilinglinalg/pass/passdfscheduleprovenancemap/)
include_directories(./tilinglinalg/pass/passroutingprovenancemap/)
include_directories(./tilinglinalg/pass/passroutingresourcemap/)
include_directories(./tilinglinalg/pass/passdmaphoptoroutinghw/)
include_directories(./tilinglinalg/pass/passdmaptodmaphop/)
include_directories(./tilinglinalg/pass/passschedulecanonicalize/)
include_directories(./tilinglinalg/pass/passschedulesequentialop/)
include_directories(./tilinglinalg/pass/passwaitmerge/)
include_directories(./tilinglinalg/pass/passgroupregwrite/)
include_directories(./tilinglinalg/pass/passapitocontrolpacket/)
include_directories(./tilinglinalg/pass/passdfschedulekernelaggregation/)
include_directories(./tilinglinalg/pass/passdfscheduletoapi/)
include_directories(./tilinglinalg/pass/passdfscheduletokernelapi/)
include_directories(./tilinglinalg/pass/passcoretraceinsert/)
include_directories(./tilinglinalg/pass/kernelconfig/)
# tilinglinalg dataflowmap dialect includes
include_directories(./tilinglinalg/dataflowmap/dmap/inc/)
include_directories(./tilinglinalg/dataflowmap/dmap/)
include_directories(./tilinglinalg/dataflowmap/dmaphop/inc/)
include_directories(./tilinglinalg/dataflowmap/dmaphop/)
include_directories(./tilinglinalg/dataflowmap/dfschedule/inc/)
include_directories(./tilinglinalg/dataflowmap/dfschedule/)
include_directories(./tilinglinalg/dataflowmap/dfscheblueprint/inc/)
include_directories(./tilinglinalg/dataflowmap/dfscheblueprint/)
# high-level aiegraph dialect includes
include_directories(./frontend/aiegraph/inc/)
include_directories(./frontend/aiegraph/)
include_directories(./frontend/aiegraph/lower/)

add_dependencies(mlirtestlib aiedialectteablegen)
add_dependencies(mlirtestlib aielinkerdialectgen)
add_dependencies(mlirtestlib routingtablegen)

# tablegen for additional tilinglinalg dialects
add_custom_target(
	tilinglinalgdialecttablegen ALL
  COMMAND ${CMAKE_COMMAND} -E echo "Running tablegen for tilinglinalg dialects..."
	COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/tilinglinalg/routinghw/gen.sh ${MLIR_INC_ARGS} ${LLVM_ROOT_BIN_ARG}
  COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/tilinglinalg/dataflowmap/dmap/gen.sh ${MLIR_INC_ARGS} ${LLVM_ROOT_BIN_ARG}
  COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/tilinglinalg/dataflowmap/dmaphop/gen.sh ${MLIR_INC_ARGS} ${LLVM_ROOT_BIN_ARG}
  COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/tilinglinalg/dataflowmap/dfschedule/gen.sh ${MLIR_INC_ARGS} ${LLVM_ROOT_BIN_ARG}
  COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/tilinglinalg/dataflowmap/dfscheblueprint/gen.sh ${MLIR_INC_ARGS} ${LLVM_ROOT_BIN_ARG}
  COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/frontend/aiegraph/gen.sh ${MLIR_INC_ARGS} ${LLVM_ROOT_BIN_ARG}
  COMMENT "Executing tablegen for tilinglinalg dialects (routinghw, dmap, dmaphop, dfschedule, dfscheblueprint, aiegraph)"
)
add_dependencies(mlirtestlib tilinglinalgdialecttablegen)

# AIE backend pybind module (_aiebackend, frontend/aiebackend/): the Python
# binding over TilingLinalgPipeline shared by the Triton and TVM frontends.
# Built as part of this project so `make _aiebackend` works; links mlirtestlib
# (defined above) and reuses the aiegraph dialect headers generated by
# tilinglinalgdialecttablegen.
#
# Optional: it needs the Python development headers (python3-dev) and pybind11,
# neither of which is required by aiehlc itself. Probe for them non-REQUIRED here
# so a machine without them still configures the core build instead of failing
# the whole tree. Set AIEHLC_BUILD_AIEBACKEND=OFF to skip it unconditionally.
option(AIEHLC_BUILD_AIEBACKEND "Build the _aiebackend pybind11 module" ON)
if(AIEHLC_BUILD_AIEBACKEND)
  find_package(Python3 QUIET COMPONENTS Interpreter Development)
  find_package(pybind11 QUIET CONFIG)
  if(Python3_FOUND AND Python3_Development_FOUND AND pybind11_FOUND)
    add_subdirectory(frontend/aiebackend)
  else()
    message(STATUS
      "Skipping _aiebackend: missing Python3 Development headers "
      "(python3-dev) or pybind11. Core aiehlc is unaffected. Point cmake at an "
      "environment providing them (e.g. -DPython3_EXECUTABLE=<venv>/bin/python3 "
      "-Dpybind11_DIR=$(python3 -m pybind11 --cmakedir)) to enable it.")
  endif()
endif()

#add_library(mlirtestlib ${SOURCE_LIB_FILES} ${PARSER_FILES})
#add_executable(mlirtest ./AieDialect.cc)

#find_package(Curses REQUIRED)
#include_directories(${CURSES_INCLUDE_DIR})

#message(STATUS "curse include is ${CURSES_INCLUDE_DIR} lib is ${CURSES_LIBRARIES}")

#set(LLVM_PATH /scratch/staff/huaj/mlirdocker/)
#set(LLVM_LIBRARY_DIR ${LLVM_PATH}/acompiler/download/llvm/lib/)
#set(LLVM_LIBRARY_DIR ${LLVM_PATH}/llvm-project/build/lib/)
#if(NOT MLIR_DIR)
#	set(MLIR_DIR ${LLVM_LIBRARY_DIR}/cmake/mlir)
#endif()
#message(STATUS "${LLVM_LIBRARY_DIR}/cmake/mlir")
 
# MLIR
#find_package(MLIR REQUIRED CONFIG PATHS ${MLIR_DIR})

include_directories(${MLIR_INCLUDE_DIRS})
include_directories(${LLVM_INCLUDE_DIRS})

message(STATUS "mlir include is ${MLIR_INCLUDE_DIRS} lib is ${MLIR_LIB_DIRS} llvm flag is ${LLVM_LDFLAGS}")
#need -DLLVM_ENABLE_RTTI=ON to enable RTTI, as some thirdparty lib like antlr4 use RTTI
#and LLVM default disable RTTI , this will cause the typeinfo error without do the said
#enable
#target_compile_options(mlirtest PRIVATE -fno-rtti)

target_link_libraries(mlirtest PUBLIC
    clangTooling
    clangBasic
    clangASTMatchers
	mlirtestlib
	${ANTLR4_LIBRARY_PATHS_LIST}
  MLIREmitCDialect  
    MLIRTargetCpp     
    MLIRAMDGPUDialect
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
)
target_link_options(mlirtest PRIVATE ${LLVM_LDFLAGS})

# The `tape` dialect (tilinglinalg/tape/README.md): a launch tape as MLIR -- the word form / `T|` text of
# src/mlir/runtime/aie_tape_ir.h and uc/tape_text.h, the passes tape-dead / order / hoist, the cost model and the
# tool aiehlc-tape. Not in the default build: `make aiehlc-tape tape_dialect_test`.
add_custom_target(tapetablegen
  COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/tilinglinalg/tape/gen.sh ${MLIR_INC_ARGS} ${LLVM_ROOT_BIN_ARG}
  COMMENT "Executing tablegen for the tape dialect")
set(TAPE_DIR ${CMAKE_CURRENT_SOURCE_DIR}/tilinglinalg/tape)
add_library(aiehlctape STATIC EXCLUDE_FROM_ALL ${TAPE_DIR}/tapedialect.cpp ${TAPE_DIR}/tapeconvert.cpp
  ${TAPE_DIR}/tapepasses.cpp ${TAPE_DIR}/tapecli.cpp)
add_dependencies(aiehlctape tapetablegen)
target_include_directories(aiehlctape PUBLIC ${TAPE_DIR} ${TAPE_DIR}/inc ${CMAKE_CURRENT_SOURCE_DIR}/../runtime
  ${MLIR_INCLUDE_DIRS} ${LLVM_INCLUDE_DIRS})
target_link_libraries(aiehlctape PUBLIC MLIRIR MLIRParser MLIRPass MLIRSupport LLVMSupport)
add_executable(aiehlc-tape EXCLUDE_FROM_ALL ${TAPE_DIR}/tapetool.cpp)
target_link_libraries(aiehlc-tape PRIVATE aiehlctape)
add_executable(tape_dialect_test EXCLUDE_FROM_ALL ${TAPE_DIR}/unitest/test_tape_dialect.cpp)
target_link_libraries(tape_dialect_test PRIVATE aiehlctape)
