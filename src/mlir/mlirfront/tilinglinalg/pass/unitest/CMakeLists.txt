###############################################################################
# Copyright (C) 2025 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################

cmake_minimum_required(VERSION 3.5)
project(tablegen)
set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -pthread")

# Set the C++ standard to C++17
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

#set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
#set(LLVM_INSTALL_DIR /usr/local/)
#set(CMAKE_PREFIX_PATH "${LLVM_INSTALL_DIR}/lib/cmake/clang" ${CMAKE_PREFIX_PATH})
if(DEFINED ENV{AIEHLCLOCALBUILD})
    set(LLVM_ROOT "/Users/llvm/llvm-project/build")
    message(STATUS "AIEHLCLOCALBUILD is defined: using local LLVM at ${LLVM_ROOT}")
else()
    set(LLVM_ROOT "/usr/local")
    message(STATUS "AIEHLCLOCALBUILD is NOT defined: using system LLVM at ${LLVM_ROOT}")
endif()

if(DEFINED LLVM_INSTALL_DIR AND NOT "${LLVM_INSTALL_DIR}" STREQUAL "")
  set(LLVM_ROOT "${LLVM_INSTALL_DIR}" CACHE PATH "Root of LLVM/Clang/MLIR install" FORCE)
endif()
#set(LLVM_ROOT "/path/to/thirdparty/llvm-project/build" CACHE PATH "Root of an LLVM/Clang/MLIR install")

if(LLVM_ROOT)
  list(APPEND CMAKE_PREFIX_PATH
       "${LLVM_ROOT}"
       "${LLVM_ROOT}/lib/cmake"
       "${LLVM_ROOT}/lib/cmake/llvm"
       "${LLVM_ROOT}/lib/cmake/clang"
       "${LLVM_ROOT}/lib/cmake/mlir")
endif()

set(LLVM_ROOT_BIN_ARG "")
list(APPEND LLVM_ROOT_BIN_ARG --llvm-bin "${LLVM_ROOT}/bin/")

find_package(Clang REQUIRED CONFIG)
find_package(MLIR  REQUIRED CONFIG)

message(STATUS "Found Clang ${Clang_PACKAGE_VERSION}")
message(STATUS "Using ClangConfig.cmake in: ${Clang_DIR}")

message(STATUS "Clang_INCLUDE_DIRS is: ${Clang_INCLUDE_DIRS}")
message(STATUS "CLANG_INCLUDE_DIRS is: ${CLANG_INCLUDE_DIRS}")

include_directories(${Clang_INCLUDE_DIRS})
include_directories(${CLANG_INCLUDE_DIRS})

include_directories(${LLVM_INSTALL_DIR}/include/)

message(STATUS "Using ${CLANG_INCLUDE_DIRS}")

set(CMAKE_BUILD_TYPE Debug)

include_directories(../../../../)
include_directories(../../../../runtime/)
include_directories(../../routing/inc/)
include_directories(../../routinghw/inc/)
include_directories(../../routing/)
include_directories(../../routinghw/)
include_directories(../)
include_directories(../routingimplement/include/)
include_directories(../passroutingtodmap/)
include_directories(../passblueprintlowering/)
include_directories(../passblueprintlowering/passblueprinttoschedule/)
include_directories(../passblueprintlowering/passblueprinttoschedulekernel/)
include_directories(../passdmaphoptodfscheblueprint/)
include_directories(../passdmaphoptoroutinghw/)
include_directories(../passdmaptodmaphop/)
include_directories(../passschedulecanonicalize/)
include_directories(../passgroupregwrite/)
include_directories(../passdfschedulekernelaggregation/)
include_directories(../passschedulesequentialop/)
include_directories(../passwaitmerge/)
include_directories(../passdfscheduletoapi/)
include_directories(../passdfscheduletokernelapi/)
include_directories(../passcoretraceinsert/)
include_directories(../passdmaphopprovenancemap/)
include_directories(../passdfscheduleprovenancemap/)
include_directories(../passroutingprovenancemap/)
include_directories(../passroutingresourcemap/)
include_directories(../kernelconfig/)
include_directories(../../dataflowmap/dmap/inc/)
include_directories(../../dataflowmap/dmap/)
include_directories(../../dataflowmap/dmaphop/inc/)
include_directories(../../dataflowmap/dmaphop/)
include_directories(../../dataflowmap/dfschedule/inc/)
include_directories(../../dataflowmap/dfschedule/)
include_directories(../../dataflowmap/dfscheblueprint/inc/)
include_directories(../../dataflowmap/dfscheblueprint/)

#file(GLOB PARSER_FILES ${CMAKE_CURRENT_SOURCE_DIR}/../Parser/*.cpp)
message("Parser src Directory: ${PARSER_FILES}")

set(SOURCE_FILES ${CMAKE_CURRENT_SOURCE_DIR}/test.cpp 
                ${CMAKE_CURRENT_SOURCE_DIR}/../../routinghw/routinghwmanager.cpp 
                ${CMAKE_CURRENT_SOURCE_DIR}/../../routing/routingmanager.cpp
                ${CMAKE_CURRENT_SOURCE_DIR}/../../dataflowmap/dmap/dmapmanager.cpp
                ${CMAKE_CURRENT_SOURCE_DIR}/../../dataflowmap/dmaphop/dmaphopmanager.cpp
                ${CMAKE_CURRENT_SOURCE_DIR}/../../dataflowmap/dfschedule/dfschedulemanager.cpp
                ${CMAKE_CURRENT_SOURCE_DIR}/../../dataflowmap/dfscheblueprint/dfscheblueprintmanager.cpp
                ${CMAKE_CURRENT_SOURCE_DIR}/../routinghwlower.cpp
                ${CMAKE_CURRENT_SOURCE_DIR}/../routinghwverify.cpp
                ${CMAKE_CURRENT_SOURCE_DIR}/../routinglower.cpp
                ${CMAKE_CURRENT_SOURCE_DIR}/../routingunrolling.cpp
                ${CMAKE_CURRENT_SOURCE_DIR}/../routingdeadargclean.cpp
                ${CMAKE_CURRENT_SOURCE_DIR}/../routingconstantfold.cpp
                ${CMAKE_CURRENT_SOURCE_DIR}/../passroutingtodmap/routingtodmap.cpp
                ${CMAKE_CURRENT_SOURCE_DIR}/../passdmaptodmaphop/dmaptodmaphop.cpp
                ${CMAKE_CURRENT_SOURCE_DIR}/../passdmaphoptoroutinghw/passdmaphoptoroutinghw.cpp
                ${CMAKE_CURRENT_SOURCE_DIR}/../passblueprintlowering/helper/flowtransfer_common.cpp
                ${CMAKE_CURRENT_SOURCE_DIR}/../passblueprintlowering/helper/flowtransfer_host.cpp
                ${CMAKE_CURRENT_SOURCE_DIR}/../passblueprintlowering/helper/flowtransfer_kernel.cpp
                ${CMAKE_CURRENT_SOURCE_DIR}/../passblueprintlowering/passblueprinttoschedule/passblueprinttoschedule.cpp
                ${CMAKE_CURRENT_SOURCE_DIR}/../passblueprintlowering/passblueprinttoschedulekernel/passblueprinttoschedulekernel.cpp
                ${CMAKE_CURRENT_SOURCE_DIR}/../passdmaphoptodfscheblueprint/passdmaphoptodfscheblueprint.cpp
                ${CMAKE_CURRENT_SOURCE_DIR}/../passschedulecanonicalize/passschedulecanonicalize.cpp
                ${CMAKE_CURRENT_SOURCE_DIR}/../passgroupregwrite/passgroupregwrite.cpp
                ${CMAKE_CURRENT_SOURCE_DIR}/../passdfschedulekernelaggregation/passdfschedulekernelaggregation.cpp
                ${CMAKE_CURRENT_SOURCE_DIR}/../passschedulesequentialop/passschedulesequentialop.cpp
                ${CMAKE_CURRENT_SOURCE_DIR}/../passwaitmerge/passwaitmerge.cpp
                ${CMAKE_CURRENT_SOURCE_DIR}/../passdfscheduletoapi/passdfscheduletoapi.cpp
                ${CMAKE_CURRENT_SOURCE_DIR}/../passdfscheduletokernelapi/passdfscheduletokernelapi.cpp
                ${CMAKE_CURRENT_SOURCE_DIR}/../passcoretraceinsert/passcoretraceinsert.cpp
                ${CMAKE_CURRENT_SOURCE_DIR}/../passstartiointerleave/passstartiointerleave.cpp
                ${CMAKE_CURRENT_SOURCE_DIR}/../passdfscheduleextern/passdfscheduleextern.cpp
                ${CMAKE_CURRENT_SOURCE_DIR}/../passdfscheduleextern/upperextern.cpp
                ${CMAKE_CURRENT_SOURCE_DIR}/../program/programcontext.cpp
                ${CMAKE_CURRENT_SOURCE_DIR}/../program/programbuild.cpp
                ${CMAKE_CURRENT_SOURCE_DIR}/../program/programemit.cpp
                ${CMAKE_CURRENT_SOURCE_DIR}/../program/programroute.cpp
                ${CMAKE_CURRENT_SOURCE_DIR}/../program/programbatch.cpp
                ${CMAKE_CURRENT_SOURCE_DIR}/../passmemtilejoin/passmemtilejoin.cpp
                ${CMAKE_CURRENT_SOURCE_DIR}/../passdmaphopprovenancemap/passdmaphopprovenancemap.cpp
                ${CMAKE_CURRENT_SOURCE_DIR}/../passdfscheduleprovenancemap/passdfscheduleprovenancemap.cpp
                ${CMAKE_CURRENT_SOURCE_DIR}/../passroutingprovenancemap/passroutingprovenancemap.cpp
                ${CMAKE_CURRENT_SOURCE_DIR}/../passroutingresourcemap/passroutingresourcemap.cpp
                ${CMAKE_CURRENT_SOURCE_DIR}/../routingimplement/routing/routingpath.cpp
                ${CMAKE_CURRENT_SOURCE_DIR}/../routingimplement/hw/hwresource.cpp
                ${CMAKE_CURRENT_SOURCE_DIR}/../routingimplement/hw/ResourceManager.cpp
                ${CMAKE_CURRENT_SOURCE_DIR}/../routingimplement/routing/routingtopology.cpp
                ${CMAKE_CURRENT_SOURCE_DIR}/../../../../runtime/aie_runtime_resource.c
                ${CMAKE_CURRENT_SOURCE_DIR}/../tilinglinalg_pipeline.cpp
                )

add_executable(test ${SOURCE_FILES})

set(MLIR_INC_ARGS "")
foreach(dir IN LISTS MLIR_INCLUDE_DIRS)
  list(APPEND MLIR_INC_ARGS --mlir-include "${dir}")
endforeach()

add_custom_target(
	routingdilaect ALL
  COMMAND ${CMAKE_COMMAND} -E echo "Running custom script..."
	COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/../../routing/gen.sh ${MLIR_INC_ARGS} ${LLVM_ROOT_BIN_ARG}
  COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/../../routinghw/gen.sh ${MLIR_INC_ARGS} ${LLVM_ROOT_BIN_ARG}
  COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/../../dataflowmap/dmap/gen.sh ${MLIR_INC_ARGS} ${LLVM_ROOT_BIN_ARG}
  COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/../../dataflowmap/dmaphop/gen.sh ${MLIR_INC_ARGS} ${LLVM_ROOT_BIN_ARG}
  COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/../../dataflowmap/dfschedule/gen.sh ${MLIR_INC_ARGS} ${LLVM_ROOT_BIN_ARG}
  COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/../../dataflowmap/dfscheblueprint/gen.sh ${MLIR_INC_ARGS} ${LLVM_ROOT_BIN_ARG}
  COMMENT "Executing custom script before building AIE Dialect from tablegen"
)

add_dependencies(test routingdilaect)

#set(LLVM_PATH /scratch/staff/huaj/mlirdocker/)
#set(LLVM_LIBRARY_DIR ${LLVM_PATH}/llvm-project/build/lib/)
#if(NOT MLIR_DIR)
#	set(MLIR_DIR ${LLVM_LIBRARY_DIR}/cmake/mlir)
#endif()
#message(STATUS "${LLVM_LIBRARY_DIR}/cmake/mlir")
 
# MLIR
find_package(MLIR REQUIRED CONFIG PATHS ${MLIR_DIR})

include_directories(${MLIR_INCLUDE_DIRS})
include_directories(${LLVM_INCLUDE_DIRS})

message(STATUS "mlir include is ${MLIR_INCLUDE_DIRS} lib is ${MLIR_LIB_DIRS} llvm flag is ${LLVM_LDFLAGS}")

target_link_libraries(test PUBLIC
    clangTooling
    clangBasic
    clangASTMatchers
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
target_link_options(test PRIVATE ${LLVM_LDFLAGS})
