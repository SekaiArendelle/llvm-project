# Clang 中 explicit object calls 与 implicit object member functions 的前置知识

本文解释 C++23 显式对象成员函数在 Clang 中的表示方式，以及它与传统隐式对象成员函数、AST 调用节点和 Static Analyzer `CallEvent` 的关系。

理解这些概念后，就能回答一个容易混淆的问题：

> explicit object member function 在声明层是 instance method，为什么它在 Static Analyzer 中却不是 `CXXInstanceCall`？

简短答案是：

```text
CXXMethodDecl::isInstance()
    描述声明是不是非 static 成员函数

isa<CXXInstanceCall>(CallEvent)
    描述 analyzer 是否把该次调用建模为带有隐式 this 的调用事件
```

它们属于不同抽象层，不能等同。

## 1. C++ 中的三种成员函数

先区分三类函数：

```cpp
struct S {
  void implicit(int value) const &;

  void explicit_ref(this S &self, int value);

  static void static_member(S &self, int value);
};
```

| 函数 | C++ 分类 | 对象从哪里来 |
| --- | --- | --- |
| `implicit` | implicit object member function | 隐式对象参数，即通常所说的 `this` 对象 |
| `explicit_ref` | explicit object member function | 源码中显式写出的第一个参数 `self` |
| `static_member` | static member function | 没有语言层面的对象参数；`self` 只是普通参数 |

显式对象成员函数与 static member function 并不相同：

- 显式对象成员函数仍然是非 static 成员函数；
- 它参与成员查找，通常仍使用 `obj.f()` 语法调用；
- 它只是把原本隐藏的对象参数写进了函数参数列表。

## 2. implicit object member function

传统成员函数是 implicit object member function：

```cpp
struct Owner {
  void use() const;
  Owner &operator=(Owner &&other);
};
```

虽然源码中没有在参数列表里写对象参数，但调用：

```cpp
target.use();
target = std::move(source);
```

在语义上都需要一个对象：`target`。

可以把它概念化为：

```text
target.use()
  implicit object = target
  ordinary arguments = []

target.operator=(std::move(source))
  implicit object = target
  ordinary arguments = [source]
```

这里的“概念化”不是说 AST 一定真的生成了一个隐藏的 `ParmVarDecl`。对于 implicit object member function，对象通常通过专门的 AST/API 表示，而不属于 `FunctionDecl::parameters()`。

### `this`、cv qualifier 和 ref qualifier

implicit object member function 可以使用：

```cpp
void f() const &;
void g() &&;
```

这些 qualifier 共同决定隐式对象可以绑定到什么对象，以及函数体中 `this` 所指对象的类型和限定属性。

例如：

- `const` 控制对象是否被视为 const；
- `&` 要求左值对象；
- `&&` 要求右值对象。

函数体可以直接使用：

```cpp
this->member;
member;
```

## 3. explicit object member function

C++23 允许把对象写成第一个参数：

```cpp
struct Owner {
  void use(this const Owner &self);

  Owner &operator=(this Owner &self, Owner &&other) {
    self.pointer = other.pointer;
    return self;
  }
};
```

调用语法仍然可以是：

```cpp
target.use();
target = std::move(source);
```

但是参数含义变成了：

```text
target.use()
  explicit object argument = target
  non-object arguments = []

target = std::move(source)
  explicit object argument = target
  non-object arguments = [source]
```

### 没有隐式 `this`

显式对象成员函数中没有隐式 `this`：

```cpp
struct S {
  int value;

  void set(this S &self, int newValue) {
    self.value = newValue; // 正确
    // this->value = newValue; // 错误：没有隐式 this
    // value = newValue;       // 错误：不能隐式访问非 static 成员
  }
};
```

对象必须通过显式参数名访问。

### qualifier 写在对象参数类型上

显式对象成员函数不能再使用传统成员函数末尾的 cv/ref qualifier：

```cpp
void f(this const S &self); // 正确

// void f(this S &self) const; // 错误
// void f(this S &self) &;     // 错误
```

const、左值引用和右值引用信息已经由对象参数类型表达：

```cpp
void f(this S &self);        // 非 const 左值
void f(this const S &self);  // const 左值
void f(this S &&self);       // 非 const 右值
```

### 常见限制

Clang 的 Sema 测试覆盖了这些限制：

- 显式对象参数必须是第一个参数；
- 不能有默认实参；
- 不能是 parameter pack；
- 不能出现在 static member function 中；
- 不能出现在 virtual function 中；
- 不能出现在 constructor 或 destructor 中；
- 显式对象成员函数不能有末尾的 `const`、`volatile`、`&` 或 `&&` qualifier。

相关测试位于：

```text
clang/test/SemaCXX/cxx2b-deducing-this.cpp
```

## 4. “deducing this”是什么

“deducing this”是这项 C++23 特性的常用名称，但并非所有显式对象参数都会发生类型推导。

固定类型版本：

```cpp
void f(this S &self);
```

推导版本：

```cpp
struct S {
  template <class Self>
  void implementation(this Self &&self);

  void shorthand(this auto &&self);
};
```

`this auto &&self` 可以根据调用对象推导：

- const/非 const；
- 左值/右值；
- 在规则允许时，派生类类型。

它常用于减少传统写法中成组的重载：

```cpp
T &value() &;
const T &value() const &;
T &&value() &&;
const T &&value() const &&;
```

某些场景可以改写成一个显式对象模板成员函数。

## 5. Clang 声明层如何表示

无论对象是隐式还是显式的，这两种函数的声明节点都是：

```text
CXXMethodDecl
```

也就是说，下面两者都不是普通的顶层 `FunctionDecl`：

```cpp
void implicit(int);
void explicit_call(this S &, int);
```

它们都是类中的 `CXXMethodDecl`。

### `CXXMethodDecl::isInstance()`

Clang 中的实现非常简单：

```cpp
bool isInstance() const { return !isStatic(); }
```

因此：

| 声明 | `isStatic()` | `isInstance()` |
| --- | ---: | ---: |
| implicit object member function | false | true |
| explicit object member function | false | true |
| static member function | true | false |

所以 explicit object member function 在声明层确实是 instance method。

### 如何区分 implicit 与 explicit object

Clang 提供：

```cpp
bool CXXMethodDecl::isExplicitObjectMemberFunction() const {
  return !isStatic() && hasCXXExplicitFunctionObjectParameter();
}

bool CXXMethodDecl::isImplicitObjectMemberFunction() const {
  return !isStatic() && !hasCXXExplicitFunctionObjectParameter();
}
```

实现位置：

```text
clang/lib/AST/DeclCXX.cpp
clang/include/clang/AST/DeclCXX.h
```

### 显式对象参数是一个真正的 `ParmVarDecl`

<!-- 上一秒还在CXXMethodDecl, 怎么现在就FunctionDecl了 -->
显式对象参数会出现在 `FunctionDecl::parameters()` 中，而且通常是参数 0：

```text
parameters()[0] = self
parameters()[1] = other
```

`ParmVarDecl` 通过下面的 API 标记它：

```cpp
bool ParmVarDecl::isExplicitObjectParameter() const;
```

Clang 内部实际使用 `this` introducer 的源码位置是否有效来保存这个标记。

相关实现位于：

```text
clang/include/clang/AST/Decl.h
clang/lib/AST/Decl.cpp
```

### 参数数量的区别

对于：

```cpp
struct S {
  void implicit(int value);
  void explicit_call(this S &self, int value);
};
```

大致关系是：

| API/概念 | `implicit` | `explicit_call` |
| --- | ---: | ---: |
| `getNumParams()` | 1 | 2 |
| 对象是否在 `parameters()` 中 | 否 | 是，参数 0 |
| non-object parameters 数量 | 1 | 1 |

因此 Clang 还提供了跳过对象参数的 API，例如：

```cpp
FunctionDecl::getNumNonObjectParams();
FunctionDecl::getNonObjectParameter(I);
```

如果一段代码直接用 `getNumParams()` 或 `getParamDecl(0)`，就必须先确认它需要的是：

- 全部语法参数；还是
- 排除对象后的普通参数。

这正是许多 explicit-object 兼容性问题产生的地方。

### 统一取得“函数对象参数类型”

Clang 提供：

```cpp
QualType CXXMethodDecl::getFunctionObjectParameterReferenceType() const;
```

其行为是：

- explicit object member function：返回参数 0 的类型；
- implicit object member function：根据类类型和成员函数 qualifier 构造对象引用类型。

需要同时支持两类成员函数时，这个 API 通常比直接读取 `this` 类型更合适。

## 6. 函数地址的概念差异

传统 implicit object member function 的地址通常是 pointer-to-member：

```cpp
struct S {
  void implicit(int);
};

auto pointer = &S::implicit;
// 概念类型：void (S::*)(int)
```

显式对象成员函数的地址则是普通函数指针，而不是 pointer-to-member：

```cpp
struct S {
  void explicit_call(this S &, int);
};

auto pointer = &S::explicit_call;
// 概念类型：void (*)(S &, int)
```

这个区别很好地说明了显式对象函数的设计：

```text
它在名称查找和声明归属上是成员函数，
但调用签名中的对象是一个真正的函数参数。
```

Clang 的 overload resolution 中也明确把显式对象成员函数的地址视为 non-member function pointer。

## 7. Clang AST 中的调用表达式

声明节点和调用表达式节点是两回事。

### implicit object 普通成员调用

源码：

```cpp
object.implicit(42);
```

通常形成：

```text
CXXMemberCallExpr
  callee: MemberExpr
    implicit object: object
  arguments:
    42
```

`CXXMemberCallExpr` 提供：

```cpp
getImplicitObjectArgument();
```

并且普通参数列表不包含对象。

### explicit object 普通成员调用

源码：

```cpp
object.explicit_call(42);
```

在当前 Clang AST 中形成普通 `CallExpr`，对象会成为参数 0：

```text
CallExpr
  callee: explicit_call
  arguments:
    object
    42
```

虽然源码使用成员调用语法，但语义处理后没有需要保存在 `CXXMemberCallExpr` 中的隐式对象。

### overloaded operator 调用

运算符语法通常形成 `CXXOperatorCallExpr`：

```cpp
target = std::move(source);
```

AST 大致是：

```text
CXXOperatorCallExpr '='
  callee: operator=
  argument 0: target
  argument 1: std::move(source)
```

注意：无论运算符是 implicit-object 还是 explicit-object 形式，AST 的运算符表达式本身都需要保存语法中的操作数。之后的 Static Analyzer `CallEvent` 才会根据被调用声明的类别调整参数视图。

AST 节点定义位于：

```text
clang/include/clang/AST/ExprCXX.h
```

## 8. Static Analyzer 为什么还有 `CallEvent`

Static Analyzer 不希望每个 checker 都分别处理：

- `CallExpr`；
- `CXXMemberCallExpr`；
- `CXXOperatorCallExpr`；
- constructor/destructor；
- Objective-C message；
- block call。

因此它在 AST 调用表达式之上建立了一层统一抽象：

```text
CallEvent
```

重要子类包括：

```text
CallEvent
└─ AnyFunctionCall
   ├─ SimpleFunctionCall
   └─ CXXInstanceCall
      ├─ CXXMemberCall
      ├─ CXXMemberOperatorCall
      └─ CXXDestructorCall
```

定义位于：

```text
clang/include/clang/StaticAnalyzer/Core/PathSensitive/CallEvent.h
```

### `SimpleFunctionCall`

适合没有 analyzer 隐式对象的普通函数式调用。参数通过以下 API 访问：

```cpp
getArgSVal(0);
getArgExpr(0);
```

### `CXXInstanceCall`

这个类型专门提供 analyzer 的隐式对象接口：

```cpp
getCXXThisExpr();
getCXXThisVal();
```

所以 `CXXInstanceCall` 的“instance”更接近：

```text
这次调用是否有一个与普通参数分开保存的隐式 this 值
```

而不是简单表示：

```text
被调用声明是否满足 CXXMethodDecl::isInstance()
```

## 9. `CallEventManager` 的实际分派规则

关键代码位于：

```text
clang/lib/StaticAnalyzer/Core/CallEvent.cpp
CallEventManager::getSimpleCall()
```

核心逻辑可以简化成：

```cpp
if (isa<CXXMemberCallExpr>(CE))
  return CXXMemberCall; // 属于 CXXInstanceCall

if (auto *Op = dyn_cast<CXXOperatorCallExpr>(CE)) {
  if (Method->isImplicitObjectMemberFunction())
    return CXXMemberOperatorCall; // 属于 CXXInstanceCall

  if (Method->isStatic())
    return CXXStaticOperatorCall;
}

return SimpleFunctionCall;
```

由此得到：

| 源码调用 | AST | Analyzer `CallEvent` |
| --- | --- | --- |
| implicit-object `obj.f(x)` | `CXXMemberCallExpr` | `CXXMemberCall`，属于 `CXXInstanceCall` |
| explicit-object `obj.f(x)` | `CallExpr` | `SimpleFunctionCall` |
| implicit-object `a = b` | `CXXOperatorCallExpr` | `CXXMemberOperatorCall`，属于 `CXXInstanceCall` |
| explicit-object `a = b` | `CXXOperatorCallExpr` | `SimpleFunctionCall` |
| static operator call | `CXXOperatorCallExpr` | `CXXStaticOperatorCall` |

## 10. 参数视图的关键区别

考虑：

```cpp
target = std::move(source);
```

### implicit-object move assignment

声明：

```cpp
Owner &operator=(Owner &&other);
```

Analyzer 视图：

```text
CallEvent = CXXMemberOperatorCall
getCXXThisVal() = target
getArgSVal(0)   = source
```

AST 的 `CXXOperatorCallExpr` 虽然包含左右操作数，但 `CXXMemberOperatorCall` 会隐藏 AST 参数 0，因为它把这个参数解释为隐式 `this`。

对应代码：

```cpp
unsigned getNumArgs() const override {
  return getOriginExpr()->getNumArgs() - 1;
}

const Expr *getArgExpr(unsigned Index) const override {
  return getOriginExpr()->getArg(Index + 1);
}
```

### explicit-object move assignment

声明：

```cpp
Owner &operator=(this Owner &self, Owner &&other);
```

Analyzer 视图：

```text
CallEvent = SimpleFunctionCall
getArgSVal(0) = target / self
getArgSVal(1) = source / other
```

<!-- getCXXThisVal也许可以成为反驳explicit obj不能建模为CXXInstanceCall的论点，
    但对explicit obj特殊处理一下也不是很难?
    但 SimpleFunctionCall 绝对是一个重要的差异 -->
<!-- 当前的修复能正确处理this T self的情况吗? -->
它没有 `getCXXThisVal()`，因为对象本来就是普通参数 0。

### 对照图

```text
implicit-object operator=

  target = move(source)
  ├─ hidden this ───────────────> target
  └─ CallEvent argument 0 ──────> source


explicit-object operator=

  target = move(source)
  ├─ CallEvent argument 0 ──────> target / self
  └─ CallEvent argument 1 ──────> source / other
```

## 11. 为什么原来的 `MoveChecker` 会出错

原来的 `MoveChecker::checkPostCall()` 假设 move assignment 一定是传统成员调用：

```cpp
const MemRegion *ArgRegion = Call.getArgSVal(0).getAsRegion();
```

对于 implicit-object assignment：

```text
argument 0 = source
```

所以行为正确。

对于 explicit-object assignment：

```text
argument 0 = target
argument 1 = source
```

所以 checker 错误地把 `target` 标记为 moved-from。

与此同时，调用前代码包含：

```cpp
const auto *IC = dyn_cast<CXXInstanceCall>(&Call);
if (!IC)
  return;
```

显式对象 assignment 的 `CallEvent` 是 `SimpleFunctionCall`，因此还会在这里被完全跳过。

这解释了为什么修复需要：

1. 在调用后根据 `isExplicitObjectMemberFunction()` 选择参数 0 或参数 1；
2. 在尝试转换为 `CXXInstanceCall` 之前，单独处理显式对象 assignment；
3. 对显式对象 self-move 比较参数 0 和参数 1，而不是查询不存在的 `getCXXThisVal()`。

## 12. 阅读相关代码时的实用判断方法

看到成员函数相关代码时，不要只问：

```text
它是不是 CXXMethodDecl？
```

建议依次确认：

### 声明层

```cpp
Method->isStatic();
Method->isInstance();
Method->isImplicitObjectMemberFunction();
Method->isExplicitObjectMemberFunction();
Method->hasCXXExplicitFunctionObjectParameter();
```

### 参数层

```text
对象是否在 FunctionDecl::parameters() 中？
当前索引是全部参数索引，还是 non-object parameter 索引？
```

### AST 表达式层

```cpp
isa<CallExpr>(Expr);
isa<CXXMemberCallExpr>(Expr);
isa<CXXOperatorCallExpr>(Expr);
```

### Static Analyzer 层

```cpp
isa<SimpleFunctionCall>(&Call);
isa<CXXInstanceCall>(&Call);
Call.getArgSVal(Index);
InstanceCall.getCXXThisVal();
```

只有逐层确认，才能避免把“声明上是 instance method”错误推导成“analyzer 中必然是 `CXXInstanceCall`”。

## 13. 是否应该从根本上修改 `CallEvent`

看到显式对象调用被包装为 `SimpleFunctionCall` 后，一个自然问题是：是否应该把它改成 `CXXInstanceCall`？

这不是一个简单替换。

`CXXInstanceCall` 当前隐含了这些约定：

- 对象通过 `getCXXThisVal()` 单独提供；
- 普通参数列表不包含对象；
- member operator 的参数索引会跳过 AST 中的对象操作数；
- 调用栈绑定会额外创建 `this` binding。

显式对象函数的语义恰好不同：

- 没有隐式 `this`；
- 对象是一个真正的 `ParmVarDecl`；
- 参数 0 必须像普通参数一样绑定到 callee stack frame；
- 其函数地址是普通函数指针。

如果 analyzer 将来需要专门表示显式对象调用，更可能需要一个明确支持这些语义的新 `CallEvent` 类型或一组系统性调整，而不是直接复用现有 `CXXInstanceCall`。

因此，本次在 `MoveChecker` 中根据声明类型调整参数解释，是影响范围较小的修复方式。

## 14. 最重要的结论

可以把全文压缩成以下几点：

1. explicit object member function 和 implicit object member function 都是非 static `CXXMethodDecl`。
2. `CXXMethodDecl::isInstance()` 对二者都返回 true。
3. implicit-object 函数的对象不在普通参数列表中，通过隐式 `this` 表示。
4. explicit-object 函数的对象是参数 0，是一个真正的 `ParmVarDecl`。
5. 当前 Clang AST 将显式对象普通调用表示为 `CallExpr`，将显式对象运算符调用表示为 `CXXOperatorCallExpr`。
6. 当前 Static Analyzer 将这些显式对象调用包装为 `SimpleFunctionCall`，而不是 `CXXInstanceCall`。
7. `isa<CXXInstanceCall>(Call)` 表示这次 analyzer 调用事件具有单独的隐式 `this`，不等价于 `Method->isInstance()`。
8. 支持显式对象函数时，必须重新检查对象参数是否占用了参数 0，以及现有参数索引是否需要偏移。

## 15. 相关源码索引

```text
语言声明与参数：
  clang/include/clang/AST/Decl.h
  clang/include/clang/AST/DeclCXX.h
  clang/lib/AST/Decl.cpp
  clang/lib/AST/DeclCXX.cpp

AST 调用表达式：
  clang/include/clang/AST/ExprCXX.h

显式对象语义检查：
  clang/lib/Sema/SemaDecl.cpp
  clang/lib/Sema/SemaDeclCXX.cpp
  clang/lib/Sema/SemaOverload.cpp
  clang/test/SemaCXX/cxx2b-deducing-this.cpp

Static Analyzer 调用抽象：
  clang/include/clang/StaticAnalyzer/Core/PathSensitive/CallEvent.h
  clang/lib/StaticAnalyzer/Core/CallEvent.cpp

本次 checker 修复：
  clang/lib/StaticAnalyzer/Checkers/MoveChecker.cpp
  clang/test/Analysis/use-after-move-cxx23.cpp
```
