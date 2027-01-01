// REQUIRES: clang-tidy-cir
// RUN: %check_clang_tidy -check-suffixes=,BASE %s cir-use-after-move %t -- \
// RUN:   --experimental-cir-checks \
// RUN:   --config='{CheckOptions: {cir-use-after-move.MemberUses: true}}' \
// RUN:   -- --target=x86_64-unknown-linux-gnu

// RUN: %check_clang_tidy %s cir-use-after-move %t -- \
// RUN:   --experimental-cir-checks \
// RUN:   --config='{CheckOptions: {cir-use-after-move.MemberUses: true, cir-use-after-move.WholeObjectMemberUses: true}}' \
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

struct Outer {
  Item item;
  Outer();
  Outer(Outer &&);
};
void takeOuter(Outer);

void nested_field() {
  Outer x;
  x.item.count = 0;
  takeOuter(std::move(x));
  x.item.count = 1;
  // CHECK-MESSAGES: :[[@LINE-1]]:3: warning: use of a moved-from object
}

void retain(int *);
void nested_address_escape() {
  Outer x;
  int *p = &x.item.count;
  retain(p);
  takeOuter(std::move(x));
  x.item.count = 1;
}

struct Derived : Item {
  int extra;
};

int after_base_move(Derived &x) {
  take(std::move(x));
  return x.extra;
  // CHECK-MESSAGES-BASE: :[[@LINE-1]]:12: warning: use of a moved-from object
}
