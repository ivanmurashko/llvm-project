// REQUIRES: clang-tidy-cir
// RUN: %check_clang_tidy -std=c++17-or-later %s cir-use-after-move %t -- \
// RUN:   --experimental-cir-checks -- --target=x86_64-unknown-linux-gnu

#include <utility>

namespace std {
template <class T> class unique_ptr {
public:
  unique_ptr() noexcept;
  unique_ptr(unique_ptr &&) noexcept;
  ~unique_ptr();
  T *get() const noexcept;
  T &operator*() const;
  T *operator->() const noexcept;
  explicit operator bool() const noexcept;
};
template <class T> class shared_ptr {
public:
  shared_ptr() noexcept;
  shared_ptr(const shared_ptr &);
  shared_ptr(shared_ptr &&) noexcept;
  T *operator->() const noexcept;
};
} // namespace std

struct Item {
  int value;
  Item() noexcept;
  Item(const Item &);
  Item(Item &&) noexcept;
  Item &operator=(const Item &);
  Item &operator=(Item &&) noexcept;
  ~Item();
  int size() const;
  void clear();
  Item &self();
  explicit operator bool() const noexcept;
};

struct Items {
  Items(Items &&);
  ~Items();
  Item *begin();
  Item *end();
  int size() const;
  void push_back(const Item &);
  void push_back(Item &&);
  bool try_emplace(const Item &, Item &&);
  Item &operator[](Item &&);
};

struct Wrapper {
  explicit Wrapper(Item &&);
  explicit Wrapper(Item &);
  ~Wrapper();
  void write();
  Item &member();
  Item item;
};

void take(Item);
void consume(Items &&);
void observe(const Item &);
void fill(Item &);
Item &&pass(Item &&);
bool next();

void member_call() {
  Item s;
  take(std::move(s));
  int n = s.size();
  // CHECK-MESSAGES: :[[@LINE-1]]:11: warning: use of a moved-from object [cir-use-after-move]
  // CHECK-MESSAGES: :[[@LINE-3]]:8: note: object moved from here
}

void const_reference_argument() {
  Item s;
  take(std::move(s));
  observe(s);
  // CHECK-MESSAGES: :[[@LINE-1]]:11: warning: use of a moved-from object [cir-use-after-move]
  // CHECK-MESSAGES: :[[@LINE-3]]:8: note: object moved from here
}

// A call that can modify a moved-from object can also restore it.
void restored_by_call() {
  Item s, t;
  take(std::move(s));
  s.clear();
  observe(s);
  take(std::move(t));
  fill(t);
  observe(t);
}

void moved_twice() {
  Item s;
  take(std::move(s));
  take(std::move(s));
  // CHECK-MESSAGES: :[[@LINE-1]]:8: warning: move from a moved-from object [cir-use-after-move]
  // CHECK-MESSAGES: :[[@LINE-3]]:8: note: object moved from here
}

void move_assignment() {
  Item s, d;
  d = std::move(s);
  observe(s);
  // CHECK-MESSAGES: :[[@LINE-1]]:11: warning: use of a moved-from object [cir-use-after-move]
  // CHECK-MESSAGES: :[[@LINE-3]]:7: note: object moved from here
}

void copy_assignment() {
  Item s, d;
  take(std::move(s));
  d = s;
  // CHECK-MESSAGES: :[[@LINE-1]]:7: warning: copy of a moved-from object [cir-use-after-move]
  // CHECK-MESSAGES: :[[@LINE-3]]:8: note: object moved from here
}

void consumed_by_call(Items v) {
  Item s;
  v.push_back(std::move(s));
  observe(s);
  // CHECK-MESSAGES: :[[@LINE-1]]:11: warning: use of a moved-from object [cir-use-after-move]
  // CHECK-MESSAGES: :[[@LINE-3]]:15: note: object moved from here

  for (Item &item : v)
    observe(item);
  consume(std::move(v));
  v.size();
  // CHECK-MESSAGES: :[[@LINE-1]]:3: warning: use of a moved-from object [cir-use-after-move]
  // CHECK-MESSAGES: :[[@LINE-3]]:11: note: object moved from here
}

void consumed_by_constructor() {
  Item s;
  Wrapper w(std::move(s));
  observe(s);
  // CHECK-MESSAGES: :[[@LINE-1]]:11: warning: use of a moved-from object [cir-use-after-move]
  // CHECK-MESSAGES: :[[@LINE-3]]:13: note: object moved from here
}

// The call receives all of its arguments before it moves from one of them.
void consume_first(Item &&, const Item &);
void consumed_and_read_by_same_call() {
  Item s;
  consume_first(std::move(s), s);
}

void consumed_in_each_iteration(Items &items) {
  Item s;
  while (next())
    items.push_back(std::move(s));
  // CHECK-MESSAGES: :[[@LINE-1]]:21: warning: move from a moved-from object [cir-use-after-move]
  // CHECK-MESSAGES: :[[@LINE-2]]:21: note: object moved from here in an earlier iteration of the loop
}

// Each iteration creates a new lambda.
template <class F> void each(F &&f) { f(); }
void temporary_in_each_iteration() {
  while (next())
    each([] {});
}

// These calls only move from an argument if they insert it, or not at all.
void maybe_consumed(Items &items) {
  Item k, s, t;
  items.try_emplace(k, std::move(s));
  observe(s);
  items[std::move(k)];
  observe(k);
  Item &&r = pass(std::move(t));
  observe(t);
}

// Only member functions with these names are taken to be insertions.
void insert(Item &&);
void consumed_by_function_named_insert() {
  Item s;
  insert(std::move(s));
  observe(s);
  // CHECK-MESSAGES: :[[@LINE-1]]:11: warning: use of a moved-from object [cir-use-after-move]
  // CHECK-MESSAGES: :[[@LINE-3]]:10: note: object moved from here
}

// A smart pointer is null after a move. Only dereferencing it is a use.
void smart_pointer() {
  std::unique_ptr<Item> p;
  std::unique_ptr<Item> *const pointer = &p;
  std::unique_ptr<Item> q(std::move(p));
  if (p.get())
    return;
  if (pointer->get())
    return;
  if (p)
    return;
  int n = p->size();
  // CHECK-MESSAGES: :[[@LINE-1]]:11: warning: use of a moved-from object [cir-use-after-move]
  // CHECK-MESSAGES: :[[@LINE-9]]:27: note: object moved from here
}

// Dereferencing an object reads it, even through a non-const operator.
struct Handle {
  Handle() noexcept;
  Handle(Handle &&) noexcept;
  ~Handle();
  Item *operator->();
};
void take_handle(Handle);

void non_const_dereference() {
  Handle h;
  take_handle(std::move(h));
  int n = h->size();
  // CHECK-MESSAGES: :[[@LINE-1]]:11: warning: use of a moved-from object [cir-use-after-move]
  // CHECK-MESSAGES: :[[@LINE-3]]:15: note: object moved from here
}

void observe_two(const Item &, const Item &);

void two_moved_arguments() {
  Item s, t;
  take(std::move(s));
  take(std::move(t));
  observe_two(s, t);
  // CHECK-MESSAGES: :[[@LINE-1]]:15: warning: use of a moved-from object [cir-use-after-move]
  // CHECK-MESSAGES: :[[@LINE-4]]:8: note: object moved from here
  // CHECK-MESSAGES: :[[@LINE-3]]:18: warning: use of a moved-from object [cir-use-after-move]
  // CHECK-MESSAGES: :[[@LINE-5]]:8: note: object moved from here
}

int shared_pointer_copy_then_dereference() {
  std::shared_ptr<Item> p;
  auto a = std::move(p);
  auto b = p;
  return p->size();
  // CHECK-MESSAGES: :[[@LINE-1]]:10: warning: use of a moved-from object [cir-use-after-move]
  // CHECK-MESSAGES: :[[@LINE-4]]:12: note: object moved from here
}

struct Buf {
  int n;
  Buf() = default;
  Buf(const Buf &);
  Buf(Buf &&) noexcept;
  ~Buf();
};

void take_buf(Buf);
void trivial_default_constructor() {
  while (next()) {
    Buf fresh;
    take_buf(std::move(fresh));
  }
  Buf b;
  take_buf(std::move(b));
  take_buf(b);
  // CHECK-MESSAGES: :[[@LINE-1]]:12: warning: copy of a moved-from object [cir-use-after-move]
  // CHECK-MESSAGES: :[[@LINE-3]]:12: note: object moved from here
}

void kept_reference_result(Wrapper h, Item s, Item t) {
  Item &r = h.member();
  take(std::move(h.item));
  r = Item();
  h.item.size();

  Item &self = t.self();
  take(std::move(t));
  self.clear();
  t.size();

  Wrapper w(s.self());
  take(std::move(s));
  w.write();
  s.size();
}

Item next_item();
void condition_variable() {
  while (Item c = next_item()) {
    take(std::move(c));
    c.size();
    // CHECK-MESSAGES: :[[@LINE-1]]:5: warning: use of a moved-from object [cir-use-after-move]
    // CHECK-MESSAGES: :[[@LINE-3]]:10: note: object moved from here
  }
  while (Item c = next_item())
    take(std::move(c));
}
