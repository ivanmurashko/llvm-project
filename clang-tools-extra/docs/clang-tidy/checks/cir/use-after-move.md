```{title} clang-tidy - cir-use-after-move
```

# cir-use-after-move

Warns when an object is used after it was moved from. This check is
experimental: it is only available in builds with ClangIR support, and only
with the `--experimental-cir-checks` option.

The check analyzes the ClangIR (CIR) of the translation unit, in which it
identifies an object by its storage rather than by the expression that names
it. A move through a reference is therefore matched with a use that names the
object directly, and the other way around, which
{doc}`bugprone-use-after-move <../bugprone/use-after-move>` doesn't do:

```c++
struct Packet {
  std::string payload, backup;
};

void archive(Packet p) {
  std::string &body = p.payload;
  std::string saved(std::move(body));
  std::string copy(p.payload); // warning: copy of a moved-from object
}
```

A move constructor or a move assignment moves from an object, and so does a
call that binds it to a non-const rvalue reference, like
`std::vector::push_back(T &&)` or a member function with a `&&` qualifier:

```c++
size_t add(std::vector<std::string> &names, std::string name) {
  names.push_back(std::move(name));
  return name.size(); // warning: use of a moved-from object
}
```

Some calls with such a parameter don't always move from the argument, and the
check doesn't take them to move from it:

- The member functions `insert`, `emplace`, `emplace_hint`, `try_emplace` and
  `insert_or_assign` of a map or a set with unique keys only move from the
  argument if they insert it, except for the mapped value of
  `insert_or_assign`, which they assign otherwise. The other standard
  containers always insert. Either way, only an element or a mapped value of
  the type of the argument moves from it: an element like a `std::string_view`
  only borrows a `std::string`. For a class outside of `std`, the check can't
  tell and treats it like a map.
- `emplace_back` and `emplace_front` when the class declares a `value_type`
  that differs from the argument's type.
- `operator[]`, and functions that pass the argument on by returning an rvalue
  reference, like `std::get`, and `std::forward_as_tuple`. A move assignment
  moves even if it returns an rvalue reference.
- An assignment, from its destination, even if it has a `&&` qualifier.
- A function that receives an argument that `std::forward` passes on, unless
  it is a move constructor or a move assignment: only the callee knows whether
  it moves from it.
- Any call, for an object of a trivially copyable class, like a
  `std::string_view`, which a move leaves unchanged.

A member function with a `&&` qualifier often moves only a part of its object,
like a getter that moves a member out of it, so calling a different
`&&`-qualified member function is not reported as a second move.

The check reports the first use of a moved-from object, which can be:

- a copy, by a copy constructor or a copy assignment, but not a trivial one,
  which a class with a user-defined move constructor can have;
- another move, including the implicit one in `return x;`. The compiler can
  elide that move by constructing `x` in place of the return value (the named
  return value optimization), and the check doesn't report such a return;
- a call that takes the object as a const reference or pointer, calls a
  const member function of it, or dereferences it with `operator*` or
  `operator->`. The check doesn't look into the called function, so a call
  that only takes the address of the object still uses it. A call that can
  modify the object, like `clear()`, can also restore it, so the check stops
  looking for a use. `std::unique_ptr`, `std::shared_ptr` and `std::weak_ptr`
  are null after a move, so only dereferencing one is a use of it. The
  standard also specifies what some member functions of other types return
  after a move, so calling them is not a use: `has_value()` and
  `operator bool` of `std::optional`, `owns_lock()`, `operator bool` and
  `mutex()` of `std::unique_lock` and `std::shared_lock`, `joinable()` and
  `get_id()` of `std::thread` and `std::jthread`, `valid()` of
  `std::future`, `std::shared_future` and `std::packaged_task`, and `index()`
  and `valueless_by_exception()` of `std::variant`. Comparing a
  `std::optional` with `std::nullopt` is not a use either.

The check reports a use when:

- the object is a local variable of class type, including a parameter passed
  by value, the object that a local reference refers to, like a reference
  parameter or the element of a range-based `for` loop, or one of their
  direct data members, possibly named through a local reference;
- the object is moved-from on every path to the use, so a move on one
  branch of an `if` is not enough. A move in a loop also reaches the uses in
  the later iterations of the loop, even if its bounds only allow one, but
  not the code after a `for` or `while` loop, whose body may not run;
- the move and the use are in separate statements, declarators or
  constructor initializers, which C++ evaluates one after the other, or the
  use is by the call that moved from the object in an earlier iteration of a
  loop;
- nothing in between may have changed the object: an assignment to it, its
  destruction, a call that can modify it, or a use that the analysis doesn't
  model, like storing its address. A reference that a call returned can
  refer to a part of what the call received, so a write through that
  reference can also restore the object. A call that does not receive the
  reference parameter itself can still restore the object it refers to. A constructor can keep the address of an
  argument in the object it constructs, so the check stops tracking the
  arguments of a constructor that doesn't move from them. A call whose
  returned reference or pointer is kept may also keep access to the objects
  it receives by mutable reference or pointer.

```c++
void log(std::string message);
void send(std::string message);

void retry(std::string request) {
  while (!done()) {
    log(request); // warning: copy of a moved-from object
    send(std::move(request)); // note: object moved from here in an earlier
                              // iteration of the loop
  }
}
```

The check has these limitations:

- A variable without a visible initialization is treated as new in each
  iteration of a loop. Its moves in earlier iterations are not reported.
- Members of the current object through `this`, by-value lambda captures,
  and coroutine locals are not tracked.
- Calls through pointers to member functions and static call operators are
  not matched.
- Dereferencing a moved-from smart pointer guarded by a null test,
  such as `if (p) return *p;`, is still reported.
- Non-const member calls other than dereference operators are not treated
  as reads. This includes `v[0]` and range-based loops over a moved-from
  non-const container.
- A use is only matched with a move of the same object, not of the variable
  that contains it or of one of its members.
- A base class subobject denotes its object. A call on the complete object
  after moving from one of its base classes is reported, including a call
  inside a derived move assignment that invokes the base move assignment.
  A use through a base class of the moved base class is not matched.
  Binding a reference to a base class subobject stops tracking the object.
- Global variables, members of unions, members whose type is an empty class,
  members of base classes and members of members are not tracked.
- A `catch` handler starts with what holds wherever the `try` block can throw,
  both before and after a call that throws, so a move by a call that throws
  does not count. A handler can also be entered when destroying an exception
  object at the end of an inner handler throws.
- The check doesn't follow `switch` statements, and stops tracking the objects
  that they use. This includes the `switch` statements in GoogleTest's
  `EXPECT_*` and `ASSERT_*` macros.
- It doesn't analyze functions with labels, which a `goto` can reach from
  anywhere.
- Like code generation, the check only sees the functions that the
  translation unit emits, so it doesn't analyze an inline function that the
  translation unit doesn't use.

The check analyzes C++ code. For translation units that ClangIR cannot
generate yet, including those for targets with the Microsoft C++ ABI, it
reports a remark such as `CIR analysis incomplete: <reason>` and analyzes
nothing.
