// REQUIRES: clang-tidy-cir

// The checks that analyze ClangIR need --experimental-cir-checks.
// RUN: not clang-tidy -checks='-*,cir-use-after-move' --list-checks 2>&1 \
// RUN:   | FileCheck %s --check-prefix=LIST-NO-FLAG
// RUN: not clang-tidy -checks='-*,cir-use-after-move' --verify-config 2>&1 \
// RUN:   | FileCheck %s --check-prefix=VERIFY-NO-FLAG
// LIST-NO-FLAG: No checks enabled.
// VERIFY-NO-FLAG: warning: unknown check 'cir-use-after-move'

// They are listed in order with the other checks.
// RUN: clang-tidy --experimental-cir-checks \
// RUN:   -checks='-*,misc-unused-parameters,cir-*,bugprone-use-after-move' \
// RUN:   --list-checks | FileCheck %s --check-prefix=LIST
// RUN: clang-tidy --experimental-cir-checks -checks='-*,cir-use-after-move' \
// RUN:   --verify-config | FileCheck %s --check-prefix=VERIFY
// LIST: Enabled checks:
// LIST-NEXT: bugprone-use-after-move
// LIST-NEXT: cir-use-after-move
// LIST-NEXT: misc-unused-parameters
// LIST-EMPTY:
// VERIFY: No config errors detected.

// A file that CIRGen cannot handle yet gets a remark, and the next one is still
// analyzed. The check doesn't analyze C.
// RUN: echo 'int __attribute__((vectorcall)) f(int); int g() { return f(1); } int *p = 0;' > %t.cpp
// RUN: echo 'int f(void);' > %t.c
// RUN: clang-tidy --experimental-cir-checks -checks='-*,cir-use-after-move,modernize-use-nullptr' \
// RUN:   %t.cpp %t.c %s -- --target=x86_64-unknown-linux-gnu 2>&1 \
// RUN:   | FileCheck %s --implicit-check-not=remark:
// CHECK-DAG: remark: {{.*}}.tmp.cpp: CIR analysis incomplete: ClangIR code gen Not Yet Implemented
// CHECK-DAG: .tmp.cpp:1:{{[0-9]+}}: warning: use nullptr [modernize-use-nullptr]

struct Item {
  int value;
  Item() noexcept;
  Item(const Item &);
  Item(Item &&) noexcept;
  ~Item();
};

void moved_then_copied() {
  Item s;
  Item d(static_cast<Item &&>(s));
  Item c(s);
  // CHECK-DAG: :[[@LINE-1]]:10: warning: copy of a moved-from object [cir-use-after-move]
}
