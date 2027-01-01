// REQUIRES: clang-tidy-cir
// RUN: %check_clang_tidy %s cir-use-after-move %t -- \
// RUN:   --experimental-cir-checks \
// RUN:   --config='{CheckOptions: {cir-use-after-move.MapSetInsertMoves: true}}' \
// RUN:   -- --target=x86_64-unknown-linux-gnu

#include <map>
#include <set>
#include <utility>

struct Item {
  Item();
  Item(const Item &);
  Item(Item &&);
  bool operator<(const Item &) const;
};
void take(Item);

void insert(std::set<Item> &set, Item x) {
  set.insert(std::move(x));
  take(x);
  // CHECK-MESSAGES: :[[@LINE-1]]:8: warning: copy of a moved-from object
}

void emplace(std::map<int, Item> &map, Item x) {
  map.emplace(1, std::move(x));
  take(x);
  // CHECK-MESSAGES: :[[@LINE-1]]:8: warning: copy of a moved-from object
}

void try_emplace(std::map<int, Item> &map, Item x) {
  map.try_emplace(1, std::move(x));
  take(x);
}
