// REQUIRES: clang-tidy-cir
// RUN: %check_clang_tidy %s cir-use-after-move %t -- \
// RUN:   --experimental-cir-checks \
// RUN:   --config='{CheckOptions: {cir-use-after-move.AnyPath: true}}' \
// RUN:   -- --target=x86_64-unknown-linux-gnu

#include <utility>

struct Item {
  Item() noexcept;
  Item(const Item &);
  Item(Item &&) noexcept;
  Item &operator=(const Item &);
};
void take(Item);
bool more();

void refill_one_path(bool b, const Item &other) {
  Item x;
  take(std::move(x));
  if (b)
    x = other;
  take(x);
  // CHECK-MESSAGES: :[[@LINE-1]]:8: warning: copy of a moved-from object
}

void exits_early(bool b) {
  Item x;
  if (b) {
    take(std::move(x));
    return;
  }
  take(x);
}

void loop_exit() {
  Item x;
  while (more()) {
    take(std::move(x));
    break;
  }
  take(x);
  // CHECK-MESSAGES: :[[@LINE-1]]:8: warning: copy of a moved-from object
}

void catch_after_possible_move(bool b) {
  Item x;
  try {
    if (b)
      take(std::move(x));
    throw 1;
  } catch (...) {
    take(x);
    // CHECK-MESSAGES: :[[@LINE-1]]:10: warning: copy of a moved-from object
  }
}
