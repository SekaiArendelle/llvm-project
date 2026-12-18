# `issue.md` 问题说明：Clang Static Analyzer 没有正确建模显式对象成员函数调用

## 结论

这个 issue 描述的不是 C++ 编译或代码生成错误，而是 **Clang Static Analyzer 对 C++23 显式对象成员函数（explicit object member function，也常被称为 “deducing this”）的调用建模不完整**。

核心矛盾是：

- 从 C++ 语言和声明的角度看，显式对象成员函数仍然是非 `static` 成员函数；
- 但从 Static Analyzer 的 `CallEvent` 分类看，对它的调用没有被表示成 `CXXInstanceCall`，而是退化成了普通的 `SimpleFunctionCall`；
- 不少 checker 默认“非静态成员函数调用一定是 `CXXInstanceCall`”，所以遇到显式对象成员函数时会直接跳过、取错参数，或者错误判断函数签名。

因此，同一项操作仅仅从传统的隐式 `this` 写法改成显式对象参数写法，分析结果就可能改变，产生误报或漏报。

## 1. 什么是显式对象成员函数

传统成员函数的对象参数是隐含的：

```cpp
struct S {
  void f(int value); // 隐含的对象参数是 *this
};

S s;
s.f(1);
```

可以概念性地把这次调用看成：

```text
receiver（接收者） = s
普通实参             = [1]
```

C++23 允许把对象参数显式写在形参列表的第一位：

```cpp
struct S {
  void f(this S &self, int value);
};

S s;
s.f(1);
```

这里 `self` 就是显式对象参数。调用语法依然是 `s.f(1)`，语义上仍然可以理解为：

```text
receiver（接收者） = s
普通实参             = [1]
```

不过在 AST 和函数声明的数据结构中，`self` 是一个真实存在的第一个参数，而传统成员函数的 `this` 不是普通的 `ParmVarDecl`。这个表示差异正是问题的起点。

## 2. 根因：调用被分到了错误的抽象类别

Static Analyzer 会在 `CallEventManager::getSimpleCall` 中把 AST 调用表达式转换成不同的 `CallEvent`：

- `CXXMemberCallExpr` 被转换为 `CXXMemberCall`，它属于 `CXXInstanceCall`；
- `CXXOperatorCallExpr` 只有在 callee 满足 `isImplicitObjectMemberFunction()` 时，才被转换为 `CXXMemberOperatorCall`，它也属于 `CXXInstanceCall`；
- 其他情况最后都成为 `SimpleFunctionCall`。

相关代码位于 [`clang/lib/StaticAnalyzer/Core/CallEvent.cpp`](clang/lib/StaticAnalyzer/Core/CallEvent.cpp)。

显式对象调用恰好避开了前两个分支：

### 普通成员调用

对于如下声明和调用：

```cpp
struct S {
  void f(this S &self);
};

S s;
s.f();
```

`s.f()` 在 AST 中是普通的 `CallExpr`，而不是 `CXXMemberCallExpr`，所以不会创建 `CXXMemberCall`。

### 运算符调用

对于如下代码：

```cpp
struct S {
  S &operator=(this S &self, S &&other);
};

a = static_cast<S &&>(b);
```

AST 节点是 `CXXOperatorCallExpr`，但这个函数是 **显式** 对象成员函数，`isImplicitObjectMemberFunction()` 返回 `false`；它又不是 `static` 函数，因此仍会落到末尾的 `SimpleFunctionCall`。

最终形成了下面的断层：

| 调用 | C++ 声明性质 | Static Analyzer 中的 `CallEvent` |
| --- | --- | --- |
| 传统 `obj.f()` | 非静态、隐式对象成员函数 | `CXXInstanceCall` |
| 显式对象参数的 `obj.f()` | 非静态、显式对象成员函数 | `SimpleFunctionCall` |
| 普通自由函数 | 非成员函数 | `SimpleFunctionCall` |

也就是说，分析器在调用事件这一层把显式对象成员函数当成了更接近普通函数的形式。其真实 callee 声明仍是 `CXXMethodDecl`，但依赖 `dyn_cast<CXXInstanceCall>` 的 checker 看不到这一点。

## 3. 参数视图也不一致

两种调用在 checker 眼中的参数编号不同。

传统成员函数：

```cpp
S &operator=(S &&other);
```

其 `CXXInstanceCall` 视图大致是：

```text
getCXXThisVal() = 左侧对象
getNumArgs()    = 1
getArgSVal(0)  = other
```

显式对象版本：

```cpp
S &operator=(this S &self, S &&other);
```

目前被表示成 `SimpleFunctionCall`，因此视图大致变成：

```text
没有 getCXXThisVal()
getNumArgs()    = 2
getArgSVal(0)  = self，也就是左侧对象
getArgSVal(1)  = other
```

如果 checker 沿用传统成员函数的假设，把 `getArgSVal(0)` 当成第一个普通参数，它就会把接收者 `self` 错当成 `other`。如果 checker 先要求调用必须是 `CXXInstanceCall`，则会直接放弃分析。

## 4. 已知影响一：`cplusplus.Move` 可能产生误报

[`MoveChecker.cpp`](clang/lib/StaticAnalyzer/Checkers/MoveChecker.cpp) 在处理移动赋值时，按传统实例调用的参数布局把 `getArgSVal(0)` 当成移动源对象，并通过 `CXXInstanceCall::getCXXThisVal()` 取得赋值目标。

对显式对象移动赋值来说：

```cpp
S &operator=(this S &self, S &&other);
```

当前 `SimpleFunctionCall` 的第 0 个参数实际上是 `self`，不是 `other`。同时，这个调用又无法转换成 `CXXInstanceCall`，所以 checker 不能识别接收者并执行相应的自移动等检查。

结果是 MoveChecker 可能错误地把赋值目标标记为 “moved-from”，随后正常使用该对象时便报告“使用了已被移动的对象”。这就是 issue 提到的 `cplusplus.Move` false positive（误报）的本质：**参数错位加上接收者信息缺失**。

## 5. 已知影响二：`ContainerModeling` 完全忽略这类容器方法

[`ContainerModeling::checkPostCall`](clang/lib/StaticAnalyzer/Checkers/ContainerModeling.cpp) 只在调用能够转换为 `CXXInstanceCall` 时才处理：

- `begin()` 和 `end()`；
- `clear`、`push_*`、`pop_*`、`insert`、`erase` 等修改操作；
- 拷贝赋值和移动赋值。

传统容器方法调用能够通过这个类型检查，分析器会记录容器的 begin/end 符号、迭代器位置和失效状态。显式对象方法被归类为 `SimpleFunctionCall` 后，`dyn_cast<CXXInstanceCall>` 失败，整个建模分支不会执行。

issue 中复现结果的含义是：

- 传统 `begin()`/`end()`：容器边界被记录为符号，例如 `$b0`、`$e0`；
- 显式对象 `begin()`/`end()`：没有记录边界，调试输出为 `Not a symbol`。

直接后果是后续 checker 缺少它们所依赖的容器状态。例如：

- `MismatchedIteratorChecker` 可能无法发现混用了不同容器的迭代器；
- 迭代器失效相关 checker 可能无法发现容器修改后继续使用旧迭代器。

这些通常表现为 false negative（漏报），而不是崩溃。

## 6. 已知影响三：显式对象迭代器不会被识别成迭代器

[`iterator::isIterator`](clang/lib/StaticAnalyzer/Checkers/Iterator.cpp) 通过检查运算符的方法参数数量来识别一个类型是否像迭代器：

```text
前置 ++     参数数为 0
后置 ++     参数数为 1（那个 int 占位参数）
operator*   参数数为 0
```

这个逻辑对隐式对象成员函数成立，因为隐含的对象不计入 `getNumParams()`。

改成显式对象参数后，形参计数会多 1：

```cpp
Iterator &operator++(this Iterator &self);      // getNumParams() == 1
Iterator operator++(this Iterator &self, int); // getNumParams() == 2
T &operator*(this Iterator &self);              // getNumParams() == 1
```

于是：

- 前置 `++` 可能被错看成后置 `++`；
- 真正的后置 `++` 不满足任何预期计数；
- `operator*` 也不满足零参数条件；
- 最终 `isIterator()` 返回 `false`。

`IteratorModeling` 因而不会为该类型传播迭代器位置。issue 中“传统版本得到 `$i0`，显式对象版本得到 `Not a symbol`”就是这个现象。

这里局部修复应使用只统计非对象参数的 API，例如：

```cpp
getNumNonObjectParams()
getNonObjectParameter(I)
```

但这只能修复迭代器类型识别这一处，不能解决整个 `CallEvent` 抽象问题。

## 7. 更广泛的问题：`CallDescription` 的参数个数匹配也会失败

[`CallDescription::matches`](clang/lib/StaticAnalyzer/Core/CallDescription.cpp) 会把声明中要求的参数数量与下面两个值比较：

```cpp
Call.getNumArgs()
Call.parameters().size()
```

传统 `CXXInstanceCall` 的这两个视图都不包含隐式对象；显式对象 `SimpleFunctionCall` 的这两个视图都会包含第一位的显式对象参数。

例如某个 checker 用下面的描述匹配一个无普通参数的 C++ 方法：

```cpp
CallDescription{CDM::CXXMethod, {"clear"}, 0}
```

传统 `container.clear()` 的参数数是 0，可以匹配；等价的 `clear(this Container &self)` 在当前调用视图中的实参数是 1，因此匹配失败。

所以，只要一个 `CDM::CXXMethod` 描述指定了参数数量，就潜在地存在相同问题。当前标准库可能还没有使用对应的显式对象写法，因此并非每一处都会立即出现用户可见的 bug，但底层抽象显然不一致。

## 8. 为什么不能直接把它改成现有的 `CXXInstanceCall`

最直观的修复似乎是：只要 callee 是显式对象成员函数，就创建 `CXXInstanceCall`。issue 特别指出，这样做并不安全。

现有 `CXXInstanceCall` 的设计建立在“存在一个合成的、隐式的 `this`”之上：

- `getCXXThisVal()` 从成员调用的 base expression 中取得接收者；
- 创建被调函数栈帧时，会专门构造并绑定 `this`；
- 普通参数绑定逻辑默认参数列表里没有对象参数。

显式对象函数却没有这种隐式 `this`。它的对象是第一个真实形参，必须按形参自身的类型和值类别绑定。尤其是下面这种按值对象参数：

```cpp
void f(this S self);
```

`self` 是一个独立的按值对象，应该有自己的临时对象/参数区域，而不是原对象的别名。当前 `SimpleFunctionCall` 的普通参数绑定反而能正确保留这一语义。如果粗暴地套用 `CXXInstanceCall` 的隐式 `this` 逻辑，可能造成：

- 同一个对象被当作隐式 `this` 和普通第一参数重复处理；
- 普通参数编号整体错位；
- 按值 `self` 被错误地当成原对象的引用或别名；
- 栈帧中的对象区域和生命周期建模错误。

因此，问题不是改一个类型判断就能彻底解决的。

## 9. 比较合理的修复方向

issue 提出了两个方向：

1. 新增专门的 `CXXExplicitObjectCall`，明确表示“这是成员调用，但对象来自真实的第一形参”；
2. 在不同调用事件之上提供共享接口，向 checker 暴露一个归一化视图：

   ```text
   receiver             = 对象，不论它是隐式 this 还是显式对象参数
   non-object arguments = 排除对象后的普通参数
   ```

无论选择哪一种方案，都需要同时处理至少三层语义：

- 调用分类：checker 能知道它是非静态成员调用；
- 接收者获取：能统一取得被调用对象；
- 参数归一化：普通参数计数和索引不受对象参数写法影响，同时保留按值对象参数的真实绑定语义。

此外，还应把 issue 中的复现样例转成 lit 回归测试，覆盖：

- 普通显式对象成员调用与显式对象运算符调用的 `CallEvent`；
- `MoveChecker` 不误标记移动赋值目标；
- `ContainerModeling` 能记录 begin/end 并处理修改操作；
- `IteratorModeling` 能识别显式对象版本的 `++` 和 `*`；
- `CallDescription` 按“非对象参数数目”稳定匹配；
- `this T &self` 和 `this T self` 两种绑定方式，避免修复引用形式时破坏按值形式。

## 10. 一句话概括

这个 issue 的本质是：**Clang Static Analyzer 尚未建立一个既能把显式对象函数视为成员调用、又能保留其“对象是实际形参”语义的调用模型。** 现有 checker 因而有时把接收者当成普通参数，有时又因为拿不到 `CXXInstanceCall` 而完全跳过，最终导致 MoveChecker 误报以及容器、迭代器分析漏报。
