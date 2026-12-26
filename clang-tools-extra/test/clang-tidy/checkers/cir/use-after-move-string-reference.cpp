// REQUIRES: clang-tidy-cir
// RUN: %check_clang_tidy -std=c++17-or-later %s cir-use-after-move %t -- \
// RUN:   --experimental-cir-checks -- --target=x86_64-unknown-linux-gnu

#include <string>
#include <utility>

void consume(std::string &&);
void restored_through_append_reference() {
  std::string a;
  std::string &r = a.append("x");
  consume(std::move(a));
  r = "y";
  a.size();
}

void append_reference_does_not_restore() {
  std::string a;
  std::string &r = a.append("x");
  consume(std::move(a));
  a.size();
  // CHECK-MESSAGES: :[[@LINE-1]]:3: warning: use of a moved-from object [cir-use-after-move]
  // CHECK-MESSAGES: :[[@LINE-3]]:11: note: object moved from here
}
