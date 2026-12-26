// REQUIRES: clang-tidy-cir
// RUN: %check_clang_tidy -std=c++17-or-later %s cir-use-after-move %t -- \
// RUN:   --experimental-cir-checks -- --target=x86_64-unknown-linux-gnu

#include <utility>

namespace std {
// libstdc++ declares the members of std::shared_ptr in base classes.
template <class T> class __shared_ptr_access {
public:
  T *operator->() const noexcept;
};
template <class T> class __shared_ptr : public __shared_ptr_access<T> {
public:
  T *get() const noexcept;
  explicit operator bool() const noexcept;
};
template <class T> class shared_ptr : public __shared_ptr<T> {
public:
  shared_ptr() noexcept;
  shared_ptr(shared_ptr &&) noexcept;
  ~shared_ptr();
};
} // namespace std

struct Item {
  int value;
  char flag;
  Item() noexcept;
  Item(const Item &);
  Item(Item &&) noexcept;
  Item &operator=(Item &&) noexcept;
  ~Item();
  int size() const;
  Item &self();
  const char *data() const;
};

struct Sized {
  int Count;
  int size() const;
};
struct Vector : Sized {
  Vector();
  Vector(Vector &&);
  ~Vector();
};

void take(Item);
void consume(Item &&);

void reference_parameter(Item &&s) {
  take(std::move(s));
  int n = s.size();
  // CHECK-MESSAGES: :[[@LINE-1]]:11: warning: use of a moved-from object [cir-use-after-move]
  // CHECK-MESSAGES: :[[@LINE-3]]:8: note: object moved from here
}

struct Holder {
  Item Held;
  explicit Holder(Item &&I);
};

// The initializers of a constructor run before its body.
Holder::Holder(Item &&I) : Held(std::move(I)) {
  int n = I.size();
  // CHECK-MESSAGES: :[[@LINE-1]]:11: warning: use of a moved-from object [cir-use-after-move]
  // CHECK-MESSAGES: :[[@LINE-3]]:33: note: object moved from here
}

void inherited_member_call() {
  Vector v;
  Vector w(std::move(v));
  int n = v.size();
  // CHECK-MESSAGES: :[[@LINE-1]]:11: warning: use of a moved-from object [cir-use-after-move]
  // CHECK-MESSAGES: :[[@LINE-3]]:12: note: object moved from here
}

// Only the callee knows whether it moves from what `std::forward` passes on.
template <class T> void forward_twice(T &&t) {
  consume(std::forward<T>(t));
  consume(std::forward<T>(t));
}
template void forward_twice<Item>(Item &&);

// A move constructor moves from what `std::forward` passes on as an rvalue.
template <class T> void forward_to_constructor(T &&t) {
  Item i(std::forward<T>(t));
  int n = t.size();
  // CHECK-MESSAGES: :[[@LINE-1]]:11: warning: use of a moved-from object [cir-use-after-move]
  // CHECK-MESSAGES: :[[@LINE-3]]:10: note: object moved from here
}
template void forward_to_constructor<Item>(Item &&);
template void forward_to_constructor<Item &>(Item &);

// So does a move assignment, even if it returns an rvalue reference.
struct Odd {
  Odd();
  Odd(const Odd &);
  Odd &&operator=(Odd &&);
  int size() const;
};
template <class T> void forward_to_assignment(T &&t) {
  Odd d;
  d = std::forward<T>(t);
  int n = t.size();
  // CHECK-MESSAGES: :[[@LINE-1]]:11: warning: use of a moved-from object [cir-use-after-move]
  // CHECK-MESSAGES: :[[@LINE-3]]:7: note: object moved from here
}
template void forward_to_assignment<Odd>(Odd &&);

void move_assignment_returning_rvalue_reference() {
  Odd s, d;
  d = std::move(s);
  int n = s.size();
  // CHECK-MESSAGES: :[[@LINE-1]]:11: warning: use of a moved-from object [cir-use-after-move]
  // CHECK-MESSAGES: :[[@LINE-3]]:7: note: object moved from here
}

// The object of an assignment is its destination, even with a `&&` qualifier.
struct Target {
  Target();
  Target(Target &&);
  Target &&operator=(Target &&) &&;
  int size() const;
};
void assign_to_rvalue() {
  Target d, s;
  (std::move(d) = std::move(s)).size();
  int n = d.size();
  n = s.size();
  // CHECK-MESSAGES: :[[@LINE-1]]:7: warning: use of a moved-from object [cir-use-after-move]
  // CHECK-MESSAGES: :[[@LINE-4]]:19: note: object moved from here
}

// A move leaves an object of a trivially copyable class unchanged.
struct View {
  const char *data;
  int size() const;
};
void keep(View &&);
void trivially_copyable() {
  View v{};
  keep(std::move(v));
  int n = v.size();
}

// A smart pointer is null after a move, even if its members are inherited.
void take_shared(std::shared_ptr<Item>);
void inherited_smart_pointer_members() {
  std::shared_ptr<Item> p;
  take_shared(std::move(p));
  if (p.get() || p)
    return;
  int n = p->size();
  // CHECK-MESSAGES: :[[@LINE-1]]:11: warning: use of a moved-from object [cir-use-after-move]
  // CHECK-MESSAGES: :[[@LINE-5]]:15: note: object moved from here
}

struct Items {
  Items(Items &&);
  ~Items();
  Item *begin();
  Item *end();
  Item &at(int);
  Item &front();
  int size() const;
};

void range_for_element(Items &items) {
  for (Item &item : items) {
    take(std::move(item));
    int n = item.size();
    // CHECK-MESSAGES: :[[@LINE-1]]:13: warning: use of a moved-from object [cir-use-after-move]
    // CHECK-MESSAGES: :[[@LINE-3]]:10: note: object moved from here
  }
}

// A member function with a `&&` qualifier moves from its object.
struct Builder {
  Builder() noexcept;
  ~Builder();
  Item build() &&;
  Item takeFirst() &&;
  Item takeSecond() &&;
  Builder &&self() &&;
  int size() const;
};

void use_after_build() {
  Builder b;
  Item i = std::move(b).build();
  int n = b.size();
  // CHECK-MESSAGES: :[[@LINE-1]]:11: warning: use of a moved-from object [cir-use-after-move]
  // CHECK-MESSAGES: :[[@LINE-3]]:12: note: object moved from here
}

// Such member functions often move only a part of the object, like getters
// that each move a member out of it.
void take_apart() {
  Builder b;
  Item first = std::move(b).takeFirst();
  Item second = std::move(b).takeSecond();
}

// A member function that returns an rvalue reference to its object does not
// move from it.
void use_after_self() {
  Builder b;
  std::move(b).self();
  int n = b.size();
}

void inherited_member_read_before_move() {
  Vector v;
  int n = v.Count;
  Vector w(std::move(v));
  v.size();
  // CHECK-MESSAGES: :[[@LINE-1]]:3: warning: use of a moved-from object [cir-use-after-move]
  // CHECK-MESSAGES: :[[@LINE-3]]:12: note: object moved from here
}

Item &select(Item &);

void restored_through_returned_reference() {
  Item s;
  Item &r = select(s);
  take(std::move(s));
  r = Item();
  s.size();
}

void returned_reference_does_not_restore() {
  Item s;
  Item &r = select(s);
  take(std::move(s));
  s.size();
  // CHECK-MESSAGES: :[[@LINE-1]]:3: warning: use of a moved-from object [cir-use-after-move]
  // CHECK-MESSAGES: :[[@LINE-3]]:8: note: object moved from here
}

void returned_pointer_is_kept() {
  Item s;
  Item *p = &select(s);
  take(std::move(s));
  *p = Item();
  s.size();
}

struct Writer {
  Writer(Item &);
  ~Writer();
  void write();
};

void returned_reference_escapes(Item &s) {
  Item &r = s.self();
  Writer w(r);
  take(std::move(s));
  w.write();
  s.size();
}

Item &entry(const Item &);

void modifying_entry_does_not_restore_key(Item &key) {
  Item &r = entry(key);
  take(std::move(key));
  r.value = 1;
  key.size();
  // CHECK-MESSAGES: :[[@LINE-1]]:3: warning: use of a moved-from object [cir-use-after-move]
  // CHECK-MESSAGES: :[[@LINE-4]]:8: note: object moved from here
}

void reference_escapes_through_constructor(Item s) {
  Item &r = s.self();
  Writer w(r);
  take(std::move(s));
  w.write();
  s.size();
}

void reference_escapes_through_pointer(Item s) {
  Item &r = s.self();
  Item *p = &r;
  take(std::move(s));
  *p = Item();
  s.size();
}

void reference_escapes_through_capture(Item s) {
  Item &r = s.self();
  auto write = [&r] { r = Item(); };
  take(std::move(s));
  write();
  s.size();
}

void consume(Items &&);
void element_reference_escapes(Items v) {
  Item &r = v.front();
  Writer w(r);
  consume(std::move(v));
  w.write();
  v.size();
  // CHECK-MESSAGES: :[[@LINE-1]]:3: warning: use of a moved-from object [cir-use-after-move]
  // CHECK-MESSAGES: :[[@LINE-4]]:11: note: object moved from here
}

void restored_through_container(Items &items) {
  Item &r = items.at(0);
  take(std::move(r));
  items.at(0) = Item();
  r.size();
}

void container_reference_is_tracked(Items &items) {
  Item &r = items.at(0);
  take(std::move(r));
  r.size();
  // CHECK-MESSAGES: :[[@LINE-1]]:3: warning: use of a moved-from object [cir-use-after-move]
  // CHECK-MESSAGES: :[[@LINE-3]]:8: note: object moved from here
}

extern Items global_items;
Item &select(Item &, Items &);
Item &get_item();
Item &at(int);

void not_only_local_roots(bool b) {
  Item s, t;
  Item &conditional = b ? s : t;
  take(std::move(conditional));
  s = Item();
  t = Item();
  conditional.size();

  Item &mixed = select(s, global_items);
  take(std::move(mixed));
  select(s, global_items) = Item();
  mixed.size();

  Item &without_arguments = get_item();
  take(std::move(without_arguments));
  get_item() = Item();
  without_arguments.size();

  Item &with_scalar_argument = at(0);
  take(std::move(with_scalar_argument));
  at(0) = Item();
  with_scalar_argument.size();
}

// The indirect callee is not an argument that can supply a local root.
void indirect_result_without_pointer_arguments(Item &(*lookup)(int)) {
  Item &r = lookup(0);
  take(std::move(r));
  r.size();
}

struct VirtualItem {
  int value;
  VirtualItem() noexcept;
  VirtualItem(const VirtualItem &);
  VirtualItem(VirtualItem &&) noexcept;
  virtual ~VirtualItem();
  virtual int size() const;
};

void take(VirtualItem);
void virtual_read(VirtualItem &s) {
  take(std::move(s));
  s.size();
  // CHECK-MESSAGES: :[[@LINE-1]]:3: warning: use of a moved-from object [cir-use-after-move]
  // CHECK-MESSAGES: :[[@LINE-3]]:8: note: object moved from here
}

void build_twice() {
  Builder b;
  Item first = std::move(b).build();
  Item second = std::move(b).build();
  // CHECK-MESSAGES: :[[@LINE-1]]:17: warning: move from a moved-from object [cir-use-after-move]
  // CHECK-MESSAGES: :[[@LINE-3]]:16: note: object moved from here
}

struct Extended : Item {
  Extended(Extended &&) noexcept;
  char extra;
  Item &base();
};
void consume(Extended &&);

void kept_base_with_tail_padding(Extended e) {
  Item *p = &e.base();
  consume(std::move(e));
  *p = Item();
  e.size();
}

void binding_alias_does_not_write_through_it(Item &s) {
  Item &r = s.self();
  take(std::move(s));
  Item &alias = r;
  s.size();
  // CHECK-MESSAGES: :[[@LINE-1]]:3: warning: use of a moved-from object [cir-use-after-move]
  // CHECK-MESSAGES: :[[@LINE-4]]:8: note: object moved from here
}

void assigning_before_move(Item s) {
  s = Item();
  take(std::move(s));
  s.size();
  // CHECK-MESSAGES: :[[@LINE-1]]:3: warning: use of a moved-from object [cir-use-after-move]
  // CHECK-MESSAGES: :[[@LINE-3]]:8: note: object moved from here
}

void observe(const char *);
void keeping_scalar_address_before_move(Item s) {
  const char *p = s.data();
  observe(p);
  take(std::move(s));
  s.size();
  // CHECK-MESSAGES: :[[@LINE-1]]:3: warning: use of a moved-from object [cir-use-after-move]
  // CHECK-MESSAGES: :[[@LINE-3]]:8: note: object moved from here
}
