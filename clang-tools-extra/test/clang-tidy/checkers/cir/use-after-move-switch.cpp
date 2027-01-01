// REQUIRES: clang-tidy-cir
// RUN: %check_clang_tidy %s cir-use-after-move %t -- \
// RUN:   --experimental-cir-checks \
// RUN:   --config='{CheckOptions: {cir-use-after-move.FollowSwitch: true}}' \
// RUN:   -- --target=x86_64-unknown-linux-gnu

#include <utility>

struct Item {
  Item();
  Item(const Item &);
  Item(Item &&);
};
void take(Item);

void all_exits(int i) {
  Item x;
  switch (i) {
  case 0:
    take(std::move(x));
    break;
  default:
    take(std::move(x));
  }
  take(x);
  // CHECK-MESSAGES: :[[@LINE-1]]:8: warning: copy of a moved-from object
}

void no_default(int i) {
  Item x;
  switch (i) {
  case 0:
    take(std::move(x));
    break;
  }
  take(x);
}

#define BLOCK_ELSE switch (0) case 0: default:
void ambiguous_else_blocker(bool b) {
  Item x;
  take(std::move(x));
  BLOCK_ELSE
    if (b)
      take(x);
      // CHECK-MESSAGES: :[[@LINE-1]]:12: warning: copy of a moved-from object
    else
      return;
}

void constant_entry() {
  Item x;
  switch (2) {
  case 1:
    take(x);
    break;
  case 2:
    take(std::move(x));
    [[fallthrough]];
  case 3:
    take(x);
    // CHECK-MESSAGES: :[[@LINE-1]]:10: warning: copy of a moved-from object
  }
}
