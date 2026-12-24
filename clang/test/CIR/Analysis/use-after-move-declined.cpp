// RUN: %clang_cc1 -std=c++20 -triple x86_64-unknown-linux-gnu -fclangir -emit-cir -clangir-disable-passes %s -o - \
// RUN:   | cir-opt '-test-cir-use-after-move=skip-first' -o /dev/null 2>&1 \
// RUN:   | FileCheck %s --implicit-check-not=warning:

#include "Inputs/std-move.h"

struct Item {
  int value;
  Item() noexcept;
  Item(const Item &);
  Item(Item &&) noexcept;
  ~Item();
};

void declined_copy() {
  Item s;
  Item d(std::move(s));
  Item ignored(s);
  Item accepted(s);
  // CHECK: :[[@LINE-1]]:{{[0-9]+}}: warning: copy of a moved-from 's'
}
