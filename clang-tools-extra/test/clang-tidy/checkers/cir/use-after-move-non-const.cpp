// REQUIRES: clang-tidy-cir
// RUN: %check_clang_tidy -check-suffixes=,CUSTOM %s cir-use-after-move %t -- \
// RUN:   --experimental-cir-checks \
// RUN:   --config='{CheckOptions: {cir-use-after-move.NonConstMemberUses: true}}' \
// RUN:   -- --target=x86_64-unknown-linux-gnu

// RUN: %check_clang_tidy %s cir-use-after-move %t -- \
// RUN:   --experimental-cir-checks \
// RUN:   --config='{CheckOptions: {cir-use-after-move.NonConstMemberUses: true, cir-use-after-move.NamedRefills: true}}' \
// RUN:   -- --target=x86_64-unknown-linux-gnu

#include <utility>
#include <vector>
#include <memory>

struct Item {
  Item();
  Item(Item &&);
  void mutate();
  void clear();
  [[clang::reinitializes]] void refill();
};
void take(Item);

void mutation() {
  Item x;
  take(std::move(x));
  x.mutate();
  // CHECK-MESSAGES: :[[@LINE-1]]:3: warning: use of a moved-from object
}

void custom_clear() {
  Item x;
  take(std::move(x));
  x.clear();
  // CHECK-MESSAGES-CUSTOM: :[[@LINE-1]]:3: warning: use of a moved-from object
}

void annotated_refill() {
  Item x;
  take(std::move(x));
  x.refill();
  x.mutate();
}

void library_refills(std::vector<int> v, std::unique_ptr<int> p) {
  std::vector<int> moved(std::move(v));
  v.clear();
  v.push_back(42);
  std::unique_ptr<int> owner(std::move(p));
  p.reset();
  (void)*p;
}
