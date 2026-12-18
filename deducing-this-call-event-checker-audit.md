# Explicit-object calls in Static Analyzer checkers

## Conclusion

Explicit-object calls being represented as `SimpleFunctionCall` is not only a
`MoveChecker` concern. The current representation is correct for ordinary
argument binding, including a by-value object parameter such as `this T self`,
but it breaks the assumption made by several checkers that every non-static
C++ method call is a `CXXInstanceCall`.

At least one concrete loss of modeling was reproduced in `ContainerModeling`.
There are also two systematic problems that affect multiple checkers:

1. checkers that obtain the receiver exclusively through
   `CXXInstanceCall::getCXXThisVal()` ignore explicit-object calls;
2. method matching and method-shape checks often count the explicit object
   parameter as an ordinary parameter, although the existing checker logic
   expects the number of non-object parameters.

This supports adding a better `CallEvent` abstraction. However, simply treating
the call as an existing `CXXInstanceCall` would be unsafe because that class is
designed around a synthetic implicit `this` parameter.

## Confirmed: `ContainerModeling` misses explicit-object methods

`ContainerModeling::checkPostCall()` handles `begin`, `end`, container
modifiers, and assignment only after successfully casting the call to
`CXXInstanceCall`. An explicit-object method arrives as `SimpleFunctionCall`,
so the checker returns without modeling it.

A small experiment compared otherwise equivalent declarations:

```cpp
struct ImplicitContainer {
  iterator begin();
  iterator end();
};

struct ExplicitContainer {
  iterator begin(this ExplicitContainer &);
  iterator end(this ExplicitContainer &);
};
```

With `debug.DebugContainerModeling`, the implicit-object calls created stable
container begin/end symbols. The explicit-object calls left both values
`Unknown`. This was reproduced with the current analyzer on the `vv` machine.

Consequences include missed iterator/container state updates for:

- `begin` and `end`;
- `clear`, `push_*`, `pop_*`, `insert`, `erase`, and related modifiers;
- copy and move assignment;
- mismatch and invalidation diagnostics that depend on the missing container
  state.

`MismatchedIteratorChecker` has the same receiver dependency for container
member functions such as `insert` and `erase`, although its overloaded-operator
path has a function-style fallback.

## Confirmed in code: `CallDescription` counts the object argument

`CallDescription::matches()` currently compares `RequiredArgs` with
`Call.getNumArgs()` and `RequiredParams` with `Call.parameters().size()`.

For an ordinary `CXXInstanceCall`, neither count contains the implicit object.
For an explicit-object `SimpleFunctionCall`, both counts contain the explicit
object parameter. Therefore a description such as:

```cpp
CallDescription{CDM::CXXMethod, {"method"}, 0}
```

matches `obj.method()` when `method` has an implicit object parameter, but not
the equivalent `method(this T &)` declaration. This affects every
`CDM::CXXMethod` description that specifies an argument count.

Current users include:

- `BlockInCriticalSectionChecker` (`std::mutex::lock` and `unlock`);
- `CastValueChecker` (`clang::castAs` and `getAs`);
- `ContainerModeling` modifier methods;
- `MIGChecker` C++ deallocators;
- `SmartPtrModeling::swap`;
- other library-specific descriptions.

Some of these checkers only recognize APIs that do not currently use explicit
object parameters, so this is not necessarily an observable bug in those APIs
today. It is nevertheless a general mismatch in the abstraction.

## Strongly suspected: iterator type recognition

`Iterator.cpp::isIterator()` recognizes iterator operations with checks such
as:

```cpp
Method->getNumParams() == 0 // prefix ++ and operator*
Method->getNumParams() == 1 // postfix ++
```

For an explicit-object operator, `getNumParams()` includes the object
parameter. Prefix `++` and `operator*` therefore look like one-parameter
operators, and postfix `++` looks like a two-parameter operator. Such a type may
fail `isIteratorType()` even though it otherwise satisfies the checker's
iterator requirements.

The likely local correction is to use `getNumNonObjectParams()` and
`getNonObjectParameter()` wherever the code is reasoning about the operator's
non-object operands. This issue is related to deducing-this parameter modeling,
but is independent of the concrete `CallEvent` subclass.

## Other likely or future-sensitive checker issues

### Receiver-based models

The following checkers contain paths that only run for `CXXInstanceCall` or
`CXXMemberCall`:

- `CastValueChecker`;
- `InnerPointerChecker`;
- `SmartPtrModeling`;
- `RetainCountChecker`;
- `BlockInCriticalSectionChecker`;
- `ContainerModeling` and `MismatchedIteratorChecker`;
- the already fixed `MoveChecker`.

For several of them the recognized APIs are currently standard-library,
Clang, LLVM, or platform APIs that do not use explicit object parameters. They
should therefore be described as latent compatibility problems rather than
confirmed current diagnostics regressions.

Some handlers also use an unchecked `cast<CXXInstanceCall>` or
`cast<CXXMemberCall>`. Fixing only `CallDescription` argument counts could turn
an existing missed match into an assertion failure. Matching and receiver
access need to be updated together.

### `MallocChecker` call-kind assumption

`MallocChecker::mayFreeAnyEscapedMemoryOrIsModeledExplicitly()` assumes that a
`SimpleFunctionCall` is a straight function call and that other C++ calls can
free memory conservatively. An explicit-object method violates that assumption
and enters the function-call/system-header heuristics instead. For ordinary
user code this still takes the conservative path, but a method declared in a
system header could be treated less conservatively. This is a plausible
soundness issue, but it was not reduced to a warning test during this audit.

### Retain-count identity handling

`RetainCountChecker` has method-specific receiver effects and an
`IdentityThis` path that assumes a `CXXMemberCallExpr`. An explicit-object
method receiving such a summary could miss its receiver effect or hit an
invalid cast. Whether an existing supported API can trigger this combination
was not established.

## Paths that already behave reasonably

Not every use of function-style modeling is broken:

- `SimpleFunctionCall` binds an explicit object parameter as a real parameter.
  This correctly preserves the distinct temporary region of `this T self`.
- Inlining explicit-object method bodies works through
  `AnyFunctionCall::getRuntimeDefinition()` and ordinary parameter binding.
- A comparison experiment with defaulted trivial assignment propagated member
  values correctly for both implicit- and explicit-object assignment. The
  `CXXInstanceCall`-only trivial-copy fast path did not cause an observed
  correctness failure in that test.
- `IteratorRangeChecker`, `InvalidatedIteratorChecker`, and much of
  `IteratorModeling` deliberately fall back to function-style argument
  indexing for overloaded operators. In those paths, arg0 is the explicit
  object and is generally the correct value to inspect.
- `CallAndMessageChecker` checks the explicit object along with the ordinary
  arguments for uninitialized values. Its null-implicit-`this` check is not
  directly applicable to a reference explicit object parameter.
- `LifetimeModeling` visits explicitly attributed parameters normally. An
  explicit object parameter is a real parameter, so its lifetime attribute can
  be handled by that path.
- `VirtualCallChecker` is not relevant because an explicit-object member
  function cannot be virtual.

## Constraints on a better `CallEvent` abstraction

An abstraction should expose a common semantic object for both implicit- and
explicit-object methods, while retaining the real argument and parameter
semantics of explicit-object functions.

In particular, it needs to distinguish at least these views:

1. the object expression/value used by receiver-oriented checkers;
2. the list of non-object arguments used by method-oriented checkers and
   `CallDescription`;
3. the complete AST argument list used for binding the callee's real
   parameters;
4. whether the object is a reference to the caller's object or a by-value
   temporary (`this T self`).

Making explicit-object calls ordinary `CXXInstanceCall`s without changing its
contract would be wrong:

- `CXXInstanceCall::getCXXThisVal()` currently means an implicit `this` value;
- its stack-frame initialization binds a synthetic `this` region;
- ordinary member-operator argument access skips the AST's object argument;
- an explicit object parameter must instead be bound as a declared parameter,
  and a by-value parameter must retain its separate temporary region.

A dedicated `CXXExplicitObjectCall`, or a more general object-call interface
shared by `CXXInstanceCall` and explicit-object calls, appears safer than only
changing the class selected by `CallEventManager`. The exact inheritance is
less important than providing normalized receiver/non-object-argument access
without losing full argument-to-parameter binding.

## Suggested next investigation

Before implementing the abstraction, focused regression tests would be useful
for:

- `CallDescription` matching with zero and one non-object argument;
- `ContainerModeling` begin/end and modifiers;
- iterator recognition and prefix/postfix operators;
- explicit-object receiver access by a generic checker;
- both `this T &self` and `this T self`;
- conservative invalidation of system-header explicit-object methods.

These tests would make it possible to judge whether a proposed abstraction
actually improves all checkers rather than merely simplifying `MoveChecker`.
