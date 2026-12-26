// DEFINE: %{cir} = %clang_cc1 -std=c++20 -triple x86_64-unknown-linux-gnu -fclangir -emit-cir -clangir-disable-passes %s -o -
// DEFINE: %{verify} = cir-opt -test-cir-use-after-move -verify-diagnostics -o /dev/null
// DEFINE: %{warns} = cir-opt -test-cir-use-after-move -o /dev/null 2>&1 | FileCheck %s
// RUN: %{cir} -fcxx-exceptions -fexceptions | %{verify}
// RUN: %{cir} -fcxx-exceptions -fexceptions | %{warns}
// RUN: %{cir} -fcxx-exceptions -fexceptions -O2 | %{verify}
// RUN: %{cir} -fcxx-exceptions -fexceptions -O2 | %{warns}
//
// -verify-diagnostics only reads the expectations in this file once a
// diagnostic points into it, so each configuration also checks that there is
// one.
// CHECK: warning:

// A catch handler starts with what holds at each call in the try block that
// can throw, both before and after the call, since the call can throw after
// doing any part of what it does.

#include "Inputs/std-move.h"

struct Item {
  int value;
  Item() noexcept;
  Item(const Item &);
  Item(Item &&) noexcept;
  Item &operator=(const Item &);
  ~Item();
  int get() const;
};

void take(Item);
void consume(Item &&);
void modify(Item &);
void modify_safely(Item &) noexcept;
void work();

void moved_before_throwing_call() {
  Item s;
  try {
    take(std::move(s)); // expected-note {{moved from here}}
  } catch (...) {
    s.get(); // expected-warning {{use of a moved-from 's'}}
  }
}

// The call can throw before it moves from `s`.
void consumed_by_throwing_call() {
  Item s;
  try {
    consume(std::move(s));
  } catch (...) {
    s.get();
  }
}

// The call can throw after it restored `s`.
void restored_by_throwing_call() {
  Item s;
  try {
    take(std::move(s));
    modify(s);
  } catch (...) {
    s.get();
  }
}

// The inner try does not catch every exception.
void nested_try() {
  Item s;
  try {
    try {
      take(std::move(s)); // expected-note {{moved from here}}
    } catch (int) {
    }
  } catch (...) {
    s.get(); // expected-warning {{use of a moved-from 's'}}
  }
}

void throw_before_move() {
  Item s;
  try {
    work();
    take(std::move(s));
  } catch (...) {
    s.get();
  }
}

void moved_in_try_and_used_after() {
  Item s;
  try {
    take(std::move(s)); // expected-note {{moved from here}}
  } catch (int) {
  }
  s.get(); // expected-warning {{use of a moved-from 's'}}
}

void restored_in_handler() {
  Item s;
  try {
    take(std::move(s));
  } catch (...) {
    s = Item();
  }
  s.get();
}

// A handler that does not fall through does not reach the code after it.
void handler_returns() {
  Item s;
  try {
    work();
  } catch (...) {
    return;
  }
  take(std::move(s)); // expected-note {{moved from here}}
  s.get(); // expected-warning {{use of a moved-from 's'}}
}

void thrown_after_move(bool b) {
  Item s;
  try {
    Item d(std::move(s)); // expected-note {{moved from here}}
    if (b)
      throw 1;
  } catch (int) {
    s.get(); // expected-warning {{use of a moved-from 's'}}
  }
}

// Code that the analysis does not follow can throw, and so can a dynamic_cast
// to a reference, or a destructor that a return runs.
void switch_before_move(int i) {
  Item s;
  try {
    switch (i) {
    case 0:
      work();
    }
    take(std::move(s));
  } catch (...) {
    s.get();
  }
}

struct Base {
  virtual ~Base();
};
struct Derived : Base {};
void cast_after_restore(Base &b) {
  Item s;
  try {
    take(std::move(s));
    modify_safely(s);
    dynamic_cast<Derived &>(b);
  } catch (...) {
    s.get();
  }
}

// A dynamic_cast to a pointer returns null instead of throwing.
void pointer_cast_before_move(Base *b) {
  Item s;
  try {
    if (!dynamic_cast<Derived *>(b))
      return;
    take(std::move(s)); // expected-note {{moved from here}}
  } catch (...) {
    s.get(); // expected-warning {{use of a moved-from 's'}}
  }
}

struct Thrower {
  ~Thrower() noexcept(false);
};
void destructor_after_restore() {
  Item s;
  try {
    take(std::move(s));
    modify_safely(s);
    Thrower t;
    return;
  } catch (...) {
    s.get();
  }
}

// The destructor of a variable declared in the condition of a loop runs when
// the loop ends, before the move.
template <bool Throws> struct Condition {
  Condition() noexcept;
  explicit operator bool() const noexcept;
  ~Condition() noexcept(!Throws);
};
void condition_destructor_before_move() {
  Item s;
  try {
    while (Condition<true> c{})
      break;
    take(std::move(s));
  } catch (...) {
    s.get();
  }
}

void safe_condition_destructor_before_move() {
  Item s;
  try {
    while (Condition<false> c{})
      break;
    take(std::move(s)); // expected-note {{moved from here}}
  } catch (...) {
    s.get(); // expected-warning {{use of a moved-from 's'}}
  }
}

// The destructor can also throw after the loop restored an object that it
// names otherwise.
Item &select(Item &) noexcept;
void restored_through_alias_before_cleanup() {
  Item s;
  Item &r = select(s);
  take(std::move(r));
  try {
    while (Condition<true> c{}) {
      modify_safely(s);
      break;
    }
  } catch (...) {
    r.get();
  }
}

void not_restored_before_cleanup() {
  Item s;
  Item &r = select(s);
  take(std::move(r)); // expected-note {{moved from here}}
  try {
    while (Condition<true> c{})
      break;
  } catch (...) {
    r.get(); // expected-warning {{use of a moved-from 'r'}}
  }
}
