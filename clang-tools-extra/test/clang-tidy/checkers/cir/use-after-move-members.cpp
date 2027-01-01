// REQUIRES: clang-tidy-cir
// RUN: %check_clang_tidy %s cir-use-after-move %t -- \
// RUN:   --experimental-cir-checks \
// RUN:   --config='{CheckOptions: {cir-use-after-move.MemberUses: true}}' \
// RUN:   -- --target=x86_64-unknown-linux-gnu

#include <utility>

struct Field {
  int value;
  void change();
};

struct Item {
  int count;
  Field field;
  Item();
  Item(Item &&);
};
void take(Item);

int read() {
  Item x;
  take(std::move(x));
  return x.count;
  // CHECK-MESSAGES: :[[@LINE-1]]:{{[0-9]+}}: warning: use of a moved-from object
}

void write() {
  Item x;
  take(std::move(x));
  x.count = 1;
  // CHECK-MESSAGES: :[[@LINE-1]]:{{[0-9]+}}: warning: use of a moved-from object
}

void call() {
  Item x;
  take(std::move(x));
  x.field.change();
  // CHECK-MESSAGES: :[[@LINE-1]]:{{[0-9]+}}: warning: use of a moved-from object
}
