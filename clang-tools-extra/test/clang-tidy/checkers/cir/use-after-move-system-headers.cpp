// REQUIRES: clang-tidy-cir
// RUN: clang-tidy --experimental-cir-checks -checks='-*,cir-use-after-move' \
// RUN:   %s -- --target=x86_64-unknown-linux-gnu \
// RUN:   -isystem %S/Inputs/use-after-move \
// RUN:   | FileCheck %s --implicit-check-not='warning:'
// RUN: clang-tidy --experimental-cir-checks -checks='-*,cir-use-after-move' \
// RUN:   --system-headers %s -- --target=x86_64-unknown-linux-gnu \
// RUN:   -isystem %S/Inputs/use-after-move \
// RUN:   | FileCheck %s --check-prefixes=CHECK,SYSTEM \
// RUN:   --implicit-check-not='warning:'

namespace std {
template <class T> struct remove_reference { using type = T; };
template <class T> struct remove_reference<T &> { using type = T; };
template <class T>
constexpr typename remove_reference<T>::type &&move(T &&t) noexcept {
  return static_cast<typename remove_reference<T>::type &&>(t);
}
} // namespace std

struct Item {
  int value;
  Item() noexcept;
  Item(const Item &);
  Item(Item &&) noexcept;
  ~Item();
};

#include <system.h>

// A copy in a system header is only reported with --system-headers.
// SYSTEM-DAG: system.h:8:15: warning: copy of a moved-from object
void call_system_function() { system_function(); }

// A system macro that copies its argument copies what the user wrote.
void copy_in_system_macro() {
  Item s;
  Item moved(std::move(s));
  SYSTEM_COPY(copied, s);
  // CHECK-DAG: :[[@LINE-1]]:23: warning: copy of a moved-from object
}
