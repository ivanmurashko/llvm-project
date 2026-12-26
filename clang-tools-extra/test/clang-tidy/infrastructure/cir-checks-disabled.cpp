// UNSUPPORTED: clang-tidy-cir
// RUN: not clang-tidy --experimental-cir-checks --list-checks 2>&1 | FileCheck %s
// CHECK: error: --experimental-cir-checks requires a ClangIR-enabled clang-tidy build
