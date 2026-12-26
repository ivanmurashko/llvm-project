// REQUIRES: clang-tidy-cir
// RUN: %check_clang_tidy -std=c++17-or-later %s cir-use-after-move %t -- \
// RUN:   --experimental-cir-checks -- --target=x86_64-unknown-linux-gnu \
// RUN:   -fexceptions

// A call that is not noexcept can throw, so this std::move must be noexcept.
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
  int size() const;
};

void take(Item);
void consume(Item &&);

void use_in_handler() {
  Item s;
  try {
    take(std::move(s));
  } catch (...) {
    int n = s.size();
    // CHECK-MESSAGES: :[[@LINE-1]]:13: warning: use of a moved-from object [cir-use-after-move]
    // CHECK-MESSAGES: :[[@LINE-4]]:10: note: object moved from here
  }
}

void use_after_handler() {
  Item s;
  try {
    take(std::move(s));
  } catch (int) {
  }
  int n = s.size();
  // CHECK-MESSAGES: :[[@LINE-1]]:11: warning: use of a moved-from object [cir-use-after-move]
  // CHECK-MESSAGES: :[[@LINE-5]]:10: note: object moved from here
}

// The callee can throw before it moves from `s`.
void consumed_by_throwing_call() {
  Item s;
  try {
    consume(std::move(s));
  } catch (...) {
    int n = s.size();
  }
}

struct ThrowingDestructor {
  ThrowingDestructor() noexcept;
  ~ThrowingDestructor() noexcept(false);
};

void destructor_throws_before_move() {
  Item s;
  try {
    try {
      throw ThrowingDestructor();
    } catch (...) {
    }
    take(std::move(s));
  } catch (...) {
    s.size();
  }
}

void catch_by_value() {
  try {
    throw Item();
  } catch (Item e) {
    take(std::move(e));
    e.size();
    // CHECK-MESSAGES: :[[@LINE-1]]:5: warning: use of a moved-from object [cir-use-after-move]
    // CHECK-MESSAGES: :[[@LINE-3]]:10: note: object moved from here
  }
}
