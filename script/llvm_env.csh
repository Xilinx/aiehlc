# Source (tcsh/csh): point aiehlc's builds at the local LLVM/Clang/MLIR build.
#   source script/llvm_env.csh  ($AIEHLC_LLVM_SRC, else $AIEHLC_LLVM_SRC_DIR, else thirdparty/llvm-project-24)
if ( ! $?AIEHLC_LLVM_SRC && $?AIEHLC_LLVM_SRC_DIR ) setenv AIEHLC_LLVM_SRC ${AIEHLC_LLVM_SRC_DIR}
# run from the repo root (csh cannot locate a sourced script)
if ( ! $?AIEHLC_LLVM_SRC ) setenv AIEHLC_LLVM_SRC `pwd`/thirdparty/llvm-project-24
if ( ! $?AIEHLC_LLVM_BUILD ) setenv AIEHLC_LLVM_BUILD ${AIEHLC_LLVM_SRC}/build
if ( ! -x ${AIEHLC_LLVM_BUILD}/bin/mlir-tblgen ) echo "[llvm_env] WARNING: ${AIEHLC_LLVM_BUILD} has no bin/mlir-tblgen -- run script/llvm/build.sh"
setenv LLVM_INSTALL_DIR ${AIEHLC_LLVM_BUILD}
setenv LLVM_DIR ${AIEHLC_LLVM_BUILD}/lib/cmake/llvm
setenv MLIR_DIR ${AIEHLC_LLVM_BUILD}/lib/cmake/mlir
setenv Clang_DIR ${AIEHLC_LLVM_BUILD}/lib/cmake/clang
setenv PATH ${AIEHLC_LLVM_BUILD}/bin:${PATH}
rehash
