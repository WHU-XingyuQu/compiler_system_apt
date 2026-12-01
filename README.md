# ToyC 编译器

`compiler -token` 执行词法分析。`compiler -ast` 构造抽象语法树（AST），再检查名称、类型和控制流。`compiler -asm` 在同一前端上生成 RISC-V64 汇编；`compiler -asm -opt` 启用中间代码优化和寄存器分配。编译器主体使用 C++17，构建时只依赖标准库和 CMake。

## 构建与运行

在项目根目录的 Linux 或 WSL 环境中执行。需要 CMake 3.16 或更新版本，以及支持 C++17 的编译器。将下面的贯穿示例保存为 `input.c` 即可运行。

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
./build/compiler -token < input.c
./build/compiler -ast < input.c
./build/compiler -asm < input.c > build/input.s
./build/compiler -asm -opt < input.c > build/input-opt.s
```

```c
int main() {
    int x = 2 + 3 * 4;
    return x;
}
```

## 源码结构

| 阅读顺序 | 文件 | 接收和交出的数据 |
| --- | --- | --- |
| 1 | [main.cpp](src/main.cpp#L80) | 从标准输入读取源码，按参数选择打印 token、检查程序或输出汇编 |
| 2 | [token.hpp](src/token.hpp) · [lexer.hpp](src/lexer.hpp) · [lexer.cpp](src/lexer.cpp#L56) | 把源字符切成带类别、原文和位置的 token，并收集词法诊断 |
| 3 | [parser.hpp](src/parser.hpp) · [parser.cpp](src/parser.cpp#L22) · [ast.hpp](src/ast.hpp) | 从 token 构造函数、语句和表达式的 AST，并收集语法诊断 |
| 4 | [semantic.hpp](src/semantic.hpp) · [semantic.cpp](src/semantic.cpp#L50) | 遍历 AST，检查声明、作用域、类型和控制流，返回语义诊断 |
| 5 | [ir.hpp](src/ir.hpp) · [ir.cpp](src/ir.cpp) | 将 AST 展开为虚拟寄存器上的三地址指令和控制流 |
| 6 | [optimize.cpp](src/optimize.cpp) | 常量传播、公共表达式复用、线性表达式重组、死代码清理、循环不变量外提与范围分析 |
| 7 | [codegen.hpp](src/codegen.hpp) · [codegen.cpp](src/codegen.cpp) | 分配寄存器和栈槽，按 RV64 ABI 输出汇编 |
| 本地运行库 | [runtime/toyc.S](runtime/toyc.S) | 用 Linux 系统调用实现 `_start`、`getint` 和 `putint`，用于本地验证 |
| 构建与验收 | [CMakeLists.txt](CMakeLists.txt) · [check_frontend.py](tools/check_frontend.py) · [check_codegen.py](tools/check_codegen.py) · [check_backend_edges.py](tools/check_backend_edges.py) | 构建 `compiler`，直接读取课程 ZIP，验证输出、退出值和调用约定 |

## 1. 入口读取源码并分发

`main()` 持有完整的 `source`。一个 token 的 `text` 是一段 `std::string_view`，指向这份源字符串。Parser 也可以通过 token 引用原文，因为整个处理过程都发生在 `source` 的生命周期内。[入口源码](src/main.cpp#L94)

```cpp
const std::string source{std::istreambuf_iterator<char>(std::cin), {}};
const auto lexed = toyc::lex(source);
if (mode == "-asm") return compileProgram(lexed, optimize);
if (mode == "-token") printTokens(lexed);
else checkProgram(lexed);
```

## 2. 词法分析把字符切成 token

`Token::kind` 供 Parser 选择文法分支，`text` 供输出模块保留源码拼写，`pos` 用于定位诊断。行号从 `0` 开始。Lexer 统一在 `advance()` 中更新位置，Windows 的 CRLF 算一个换行。[数据结构](src/token.hpp#L9) · [位置更新](src/lexer.cpp#L74)

```cpp
struct Token {
    Kind kind;
    std::string_view text; // A slice of the input owned by the driver.
    SourcePos pos;
};
```

`scan()` 先记录扫描起点 `start`。如果当前字符是数字，就读完一段连续数字，再由 `emit()` 截取 `[start.offset, pos_.offset)`。因此 `004` 会按原文保留。`-` 单独成为 token，后面由 Parser 根据位置区分取负和减法。[数字扫描](src/lexer.cpp#L123) · [生成 token](src/lexer.cpp#L85)

```cpp
if (digit(current())) {
    do { advance(); } while (digit(current()));
    emit(Kind::Integer, start);
    return;
}
```

标识符分支先读完整个词再查关键字表，`int` 和 `integer` 因而分别得到关键字和普通标识符。符号表把 `>=` 和 `==` 等双字符符号排在单字符符号前。注释分支在匹配 `/` 之前运行，跳过注释内容时仍会更新位置。[关键字识别](src/lexer.cpp#L111) · [符号表](src/lexer.cpp#L17) · [注释处理](src/lexer.cpp#L95)

`-token` 对示例中的声明输出如下。左列是 token 的序号。[输出实现](src/main.cpp#L21)

```text
5:'int':"int"
6:Ident:"x"
7:'=':"="
8:IntConst:"2"
9:'+':"+"
10:IntConst:"3"
11:'*':"*"
12:IntConst:"4"
13:';':";"
```

把 `3` 改成 `$3` 后，`scan()` 在所有正常规则匹配失败时记录 `$` 的诊断，并推进游标。扫描下一轮从 `3` 开始，后面的 token 仍然完整。有效的非 ASCII UTF-8 字符报告一次，损坏的字节序列逐字节恢复。[非法字符处理](src/lexer.cpp#L136)

```cpp
result_.diagnostics.push_back({start, detail});
pos_.offset += width;
pos_.column += width;
```

扫描完毕后，Lexer 追加内部的 `End` 标记，供 Parser 前瞻。`printTokens()` 先打印 `reject`、错误行 `1 illegal character '$'` 和一个空行，然后打印恢复后的 token 序列。打印循环在 `End` 处停止。[扫描循环](src/lexer.cpp#L60) · [诊断与 token 输出](src/main.cpp#L21)

## 3. 语法分析从 token 构造 AST

### 函数和语句

`parseFunction()` 读入 `int main()`，再调用 `parseBlock()` 处理花括号内的语句。`parseStatement()` 看到 `int` 就进入声明分支，看到 `return` 就进入返回分支。标识符开头的语句需要再看下一个 token，只有 `Ident '='` 才进入赋值分支。`parsePrimary()` 在表达式中用标识符之后的 `(` 区分函数调用和变量引用。[函数与语句块](src/parser.cpp#L113) · [语句分流](src/parser.cpp#L147) · [基本表达式](src/parser.cpp#L257)

声明分支读取名字 `x`。有 `=` 时，`parseOr()` 从最低优先级开始解析初值，返回后由声明分支消费分号。`Decl` 节点持有变量名、常量标记和初值子树。[声明解析](src/parser.cpp#L183)

```cpp
const Token name = require(Kind::Ident, "expected variable name");
ExprPtr initializer;
if (match(Kind::Assign)) initializer = parseOr();
else if (isConst) report("expected '=' and an initializer");
expect(Kind::Semicolon, "expected ';'");
return stmt(first, Decl{name, isConst, std::move(initializer)});
```

### 表达式优先级和左结合

表达式从低到高经过 `||`、`&&`、关系与相等、加减、乘除和取模、一元运算与基本表达式。ToyC 的关系和相等运算位于同一层。每一层先让更高优先级的函数读操作数，再消费属于当前层的运算符。加减层和乘除层共用同一个组树函数。[优先级定义](src/parser.cpp#L237) · [左结合实现](src/parser.cpp#L227)

```cpp
ExprPtr parseAdd() { return parseLeftAssociative(&Parser::parseMultiply, {Kind::Plus, Kind::Minus}); }
ExprPtr parseMultiply() {
    return parseLeftAssociative(&Parser::parseUnary, {Kind::Star, Kind::Slash, Kind::Percent});
}
```

```cpp
auto left = (this->*next)();
while (std::find(operators.begin(), operators.end(), peek().kind) != operators.end()) {
    const Token op = take();
    auto right = (this->*next)();
    left = expr(op, Binary{std::move(left), std::move(right)});
}
return left;
```

对 `2 + 3 * 4`，`parseAdd()` 第一次调用 `parseMultiply()` 得到 `2`。消费 `+` 后，它第二次调用 `parseMultiply()`，得到整棵 `3 * 4` 子树，再把两边接到 `+` 节点上。对 `10 - 3 - 2`，第一轮更新 `left` 后，第二轮以 `10 - 3` 为左子树，得到 `(10 - 3) - 2`。循环对应文法 `AddExpr → MulExpr { ('+' | '-') MulExpr }`，在读完首个操作数后才进入循环。

示例在内存里的树形如下。`std::variant` 表示节点类型，`std::unique_ptr` 让父节点拥有子树。括号的分组作用通过树形保存。[AST 定义](src/ast.hpp#L11)

```text
Function(main, int)
└─ Block
   ├─ Decl(x)
   │  └─ Binary(+)
   │     ├─ Number(2)
   │     └─ Binary(*)
   │        ├─ Number(3)
   │        └─ Number(4)
   └─ Return
      └─ Name(x)
```

### 错误恢复与 s05

删掉声明行末的分号后，当前 token 会是下一行的 `return`。下面的 `expect()` 记录当前位置 `2`，失败时保留 `return`，因此下一轮还可以解析返回语句。遇到缺少操作数等错误时，`parseBlock()` 捕获 `ParseError`，用 `syncStatement()` 跳到分号、块边界或可识别的后续语句，再继续读取。[缺失分隔符](src/parser.cpp#L68) · [语句同步](src/parser.cpp#L103) · [语句块恢复](src/parser.cpp#L131)

```cpp
bool expect(Kind kind, const char* message) {
    if (match(kind)) return true;
    report(message);
    return false;
}
```

`s05_while_without_condition` 的第三行是 `while x = x + 1;`。这里没有 `(`，而 `Ident '='` 可以开始赋值语句。`parseControl()` 据此报告一次缺少整个括号条件，留下 `x = x + 1;` 供后面的 `parseStatement()` 读取。恢复路径跳过了条件解析，因而省去读取部分条件后在 `=` 处产生的第二条诊断。[控制语句恢复](src/parser.cpp#L194)

```cpp
const bool opened = match(Kind::LParen);
const bool bodyWithoutCondition = !opened && startsStatement() &&
                                   (!startsExpression() || startsAssignment());
if (bodyWithoutCondition) {
    // The next tokens can start a body, but cannot be a condition.
    // Leave them for parseStatement instead of inventing a second error.
    report("expected a parenthesized condition");
} else {
    if (!opened) report("expected '('");
    condition = parseOr();
    closed = expect(Kind::RParen, "expected ')'");
}
```

当前版本输出 `reject` 后跟一行 `2`，希冀接受这个结果。课程 ZIP 的答案是 `reject` 后跟两行 `2`，所以原样例比对会在这一例显示差异并返回非零退出码。语法诊断仍保留同一行上的独立错误。

## 4. 语义分析沿 AST 检查名字、类型和控制流

### 声明和作用域

`Checker` 用 `std::visit` 按 AST 的节点类型调用对应的检查函数。进入嵌套块时压入一层作用域，离开时弹出。形参和函数体最外层的变量共享一层。声明只在当前层检查重名，查找则由内向外。[函数登记与作用域](src/semantic.cpp#L76) · [按节点分派](src/semantic.cpp#L115)

```cpp
auto* variable = declare(node.name, node.isConst);
if (node.initializer) {
    const auto initial = requireInt(*node.initializer, reachable);
    if (variable && variable->isConst) variable->constant = initial.constant;
}
return next;
```

访问 `Decl(x)` 时，先登记 `x`，再检查初值。`2 + 3 * 4` 可以求得常量值 `14`，只有 `const` 变量才保存该常量属性。稍后读取 `Return(Name(x))` 时，内层优先的查找规则能定位 `x`。[声明检查](src/semantic.cpp#L137) · [变量引用](src/semantic.cpp#L195)

```cpp
for (auto scope = scopes_.rbegin(); scope != scopes_.rend(); ++scope) {
    const auto found = scope->find(name);
    if (found != scope->end()) return &found->second;
}
return nullptr;
```

函数签名单独保存返回类型和参数个数。检查器按源码顺序登记每个函数，并在检查该函数体前先登记它自己的签名，因此自递归可用，提前调用后续函数会被拒绝。`getint` 和 `putint` 的签名在检查程序前预置。[程序检查](src/semantic.cpp#L52) · [函数与调用](src/semantic.cpp#L201)

### 表达式类型和短路

`ExprInfo` 保存类型和可选的 32 位常量值。把示例的初值换成 `putint(1)`，Parser 仍会构造 `Call` 节点。语义分析查出 `putint` 返回 `Void`，`requireInt()` 随即报告源码行号 `1`。返回的 `Error` 向外层表达式传递已经发生的错误。[表达式信息](src/semantic.cpp#L13) · [整数类型检查](src/semantic.cpp#L183)

```cpp
const auto info = check(expr, reachable);
if (info.type != Type::Void) return info;
report(expr.token.pos, "void value used where an int is needed");
return {Type::Error};
```

逻辑运算的右侧始终检查名字和类型。若左侧常量足以确定结果，右侧会被标记为不可达。`0 && (1 / 0)` 因短路通过，`0 && missing` 仍会报告未声明的名字。[二元运算检查](src/semantic.cpp#L233)

### 返回路径

语句可能有四种出口。`next` 表示继续执行下一条语句，其余三种是 `returned`、`broke` 和 `continued`。一个 `if` 可以有多个出口，例如 `if (x > 0) return x;` 的两个分支合起来得到 `returned | next`。[出口和函数检查](src/semantic.cpp#L46) · [条件分支](src/semantic.cpp#L145)

```cpp
Exits exits = next;
for (const auto& statement : block.statements) {
    const Exits current = check(*statement, reachable && (exits & next));
    // Unreachable statements are checked, but cannot add exits to this block.
    if (exits & next) exits = (exits & ~next) | current;
}
return exits;
```

`exits & ~next` 保留之前已经返回、跳出循环或继续下一轮的路径。`| current` 加入从下一条语句产生的新路径。贯穿示例先执行声明，得到 `next`，再访问 `return x;`，得到 `returned`，所以 `main` 的结束大括号不可达。若把最后一条改成上面的条件返回，检查器仍保留假分支的 `next`，于是报告结束大括号所在的行号 `3`。循环在本层处理自己的 `break` 和 `continue`，循环外使用它们会报错。[语句块出口合并](src/semantic.cpp#L105) · [循环出口](src/semantic.cpp#L152)

## 5. 输出最终判定

`checkProgram()` 在词法诊断为空时调用 Parser。只有语法诊断为空才调用语义检查，因此恢复后的部分 AST 留在语法阶段。最终按源位置排序，`-ast` 成功时只打印 `accept`，失败时打印 `reject` 和行号。语法诊断允许同一行出现多次，语义诊断每行保留一条。[检查顺序与输出](src/main.cpp#L36)

```cpp
if (!lexed.diagnostics.empty()) {
    printDiagnostics(lexed.diagnostics, false);
    return;
}
const auto parsed = toyc::parse(lexed.tokens);
auto errors = parsed.diagnostics.empty()
    ? toyc::checkSemantics(parsed.program, lexed.tokens.back().pos) : parsed.diagnostics;
if (errors.empty()) {
    std::cout << "accept\n";
    return;
}
```

## 6. 将 AST 展开为三地址指令

`compileProgram()` 完成词法、语法和语义检查后调用 `generateAssembly()`。后端先执行 `ir::lower()`，再根据 `-opt` 选择是否优化，最后输出汇编。正常的 `-asm` 路径只向标准输出写汇编，诊断写到标准错误。

```cpp
std::string generateAssembly(const Program& program, bool optimize) {
    return Emitter().run(ir::lower(program, optimize), optimize);
}
```

### 虚拟寄存器与作用域

`Value` 表示一个 32 位立即数或一个虚拟寄存器。`Instruction` 保存操作、结果、操作数和跳转目标，函数保存参数寄存器列表和指令序列。这里的虚拟寄存器是中间代码中的编号，稍后才映射到真实寄存器或栈槽。

```cpp
struct Value {
    int reg = -1;
    std::int32_t constant = 0;
    static Value immediate(std::int32_t value) { return {-1, value}; }
    static Value temporary(int reg) { return {reg, 0}; }
    bool isConstant() const { return reg < 0; }
};
```

`Lowerer` 为变量分配可重复赋值的虚拟寄存器，为表达式结果分配新编号。作用域栈把名称映射到 `Value`，进入嵌套块时压栈，离开时弹栈。因此两个同名的 `x` 可以对应不同编号；`Assign` 通过内层优先查找，更新当前可见变量。

贯穿示例中的声明与返回，可以理解为以下指令。这里用 `v0` 等名称帮助阅读，实际结构中保存整数编号。

```text
v1 = Mul 3, 4
v2 = Add 2, v1
v0 = Copy v2             # 局部变量 x
Return v0
```

`operation()` 创建表达式结果，`copy()` 完成变量初始化、赋值和内联返回值传递。语句块按源码顺序展开，分隔符已经由 AST 结构体现。

### 短路、循环和返回

`condition(expr, yes, no)` 接收真、假两个出口，直接生成分支。对 `a && b`，先判断 `a`，为真时才进入 `b`；对 `a || b`，为假时才进入 `b`。逻辑非交换两个出口。普通关系比较直接生成带比较条件的 `Branch`。

```cpp
const int middle = label();
condition(*binary->left, kind == Kind::And ? middle : yes,
          kind == Kind::And ? no : middle);
mark(middle);
condition(*binary->right, yes, no);
```

例如 `x != 0 && 12 / x > 1` 先生成 `x != 0` 的分支，除法只在真出口执行。逻辑表达式需要作为值时，在真、假出口分别写入 `1`、`0`，再汇合。这样条件分支和表达式求值共享同一套短路规则。

`while` 对应条件头、循环体、出口三个标签。`loops_` 栈记录当前循环的条件头和出口；`continue` 跳到栈顶条件头，`break` 跳到栈顶出口，所以嵌套循环能够独立处理跳转。普通 `return` 生成 `Return` 指令，汇编阶段统一跳到函数尾声。

### 内联与尾递归

开启 `-opt` 时，`expressionValue(Call)` 可以直接展开被调用函数：先读取实参，再建立新的形参绑定和局部作用域，使用独立返回值寄存器、退出标签收集结果。活动调用栈避免递归内联，深度和指令数限制控制展开规模。函数实参先保存到临时值，保留嵌套调用的中间结果。

对当前函数的尾递归，`statementValue(Return)` 先计算并保存全部新实参，再同时更新参数对应的虚拟寄存器，跳回函数体入口。例如 `return walk(n - 1, next, slope);` 可以变成更新参数后的循环，省去每轮调用的栈帧。

## 7. 在中间代码上优化

`controlFlow()` 以标签、分支和返回划分基本块，建立前驱、后继关系。`liveness()` 从后向前计算活跃变量：某条指令定义的结果会覆盖旧值，指令使用的操作数则必须在之前保持有效。

```cpp
if (i.dest >= 0) live[i.dest] = false;
for (int reg : uses(i)) live[reg] = true;
```

`optimize()` 组合以下步骤：

| 函数 | 处理内容 | 保证条件 |
| --- | --- | --- |
| `simplify()` | 常量折叠、复制传播、代数恒等式和公共表达式复用 | 修改变量时使相关别名和表达式版本失效；只通过已访问的单前驱块继承可用值 |
| `unreachable()` | 删除常量分支和返回之后不可达的块 | 从入口沿控制流图遍历，只保留可达块 |
| `deadValues()` | 删除结果未被使用的纯计算 | 使用活跃性结果；保留函数调用等有副作用的指令 |
| `reassociate()` | 合并线性表达式中同一变量的常数系数 | 只展开同一基本块内单定义、单次使用的结果，确认叶子变量没有被覆盖，按 32 位字运算合并系数 |
| `emptyCountedLoop()` | 删除结果不再使用的有限计数循环 | 单一条件、单一步长 `+1` 更新、常量界限、无外部可见写入和调用 |
| `hoist()` | 将循环中不变的计算移到循环头之前 | 结果在整个函数中只有一个定义，操作数在循环内不变；调用保留在原位置 |
| `operandRanges()` | 根据整数运算和分支边界估计操作数范围 | 控制流汇合取范围并集，循环使用扩宽保证收敛，溢出时回到完整 32 位范围 |

例如 `2 + 3 * 4` 会折叠为立即数 `14`。`if (0)` 对应的块会被清理。循环内只参与死计算的变量先被删除，再检查剩余计数循环是否也满足删除条件。内联暴露的纯计算若只依赖循环外的 `seed`，可以由 `hoist()` 移到循环前计算。

`reassociate()` 把可展开的加、减、常数乘法收集为“寄存器 → 系数”与常量项。例如 `i*17 + i*23 - i*7` 合并为 `i*33`；跨语句保存的中间结果只有在使用一次且其操作数仍有效时才会展开。若 `old = a*17; a = a+1; result = old+a*23;`，`lastWrite` 会发现旧表达式中的 `a` 已被覆盖，保留 `old` 的原值。新形式至少节省两条中间指令才采用，随后清理失去用途的旧计算，再进行循环不变量外提。

范围分析为指令选择提供依据：当被除数已证明非负时，除以二的幂可以用移位，模二的幂可以用按位与。符号未知的二的幂取模先计算低位 `r = x & (|d| - 1)`；`x >= 0` 或 `r == 0` 时直接使用，其他情况减去 `|d|`。例如 `-9 % 8` 先得到低位 `7`，再修正为 `-1`，保持向零截断的余数规则。该分支缩短了非负输入的执行路径。其他常数除法使用乘法、移位和符号修正构造商，取模再按 `余数 = 原数 - 商 × 除数` 计算。

## 8. 分配寄存器并生成 RISC-V64 汇编

### 活跃性与调用约定

不带 `-opt` 时，所有被使用的虚拟寄存器都放在栈槽中，便于逐条对照中间代码。带 `-opt` 时，`allocate()` 根据活跃性建立冲突图：同时需要保存的值不能使用同一个物理寄存器。按使用频率和冲突程度贪心分配，放不下的值仍保存在栈中。

```cpp
if (i.dest >= 0) {
    for (int reg = 0; reg < count; ++reg)
        if (live.after[index][reg]) interfere(i.dest, reg);
}
```

后端保留 `t0`—`t3` 作为指令选择的临时寄存器。跨越函数调用仍然活跃的值只分配到 `s1`—`s11` 或栈槽；其他值还可以使用 `t4`—`t6`、`a0`—`a7`。被使用的 `s` 寄存器在序言保存，在尾声恢复。

函数调用遵守 RV64 整数调用约定：

- 前 8 个整数参数通过 `a0`—`a7` 传递，后续参数从调用时的 `0(sp)` 起，每个占 8 字节。
- 返回值使用 `a0`。ToyC 的 `int` 为 32 位，传递时保留符号扩展。
- 栈向低地址增长，函数栈帧按 16 字节对齐。
- 普通调用保存 `ra`，尾递归转循环后复用本次栈帧。

调用前先把全部实参暂存到出参区，再加载 `a0`—`a7`。这样实参原本处于这些寄存器中时也能正确交换，不会被前一个参数的搬移覆盖。被调函数同样先保存所有寄存器形参，再分配到各自的位置。第 9 个及以后的形参通过“本函数帧大小 + 传入参数偏移”读取。

### 栈槽和整数指令

函数执行期间 `sp` 保持固定，栈帧依次安排出参区、形参暂存区、溢出槽及保存寄存器。`memory()` 统一处理栈访问：偏移位于 `[-2048, 2047]` 时直接使用访存指令，超出时先计算地址。

```cpp
if (small(offset)) {
    line(opcode + " " + reg + ", " + std::to_string(offset) + "(sp)");
} else {
    line("li t2, " + std::to_string(offset));
    line("add t2, sp, t2");
    line(opcode + " " + reg + ", 0(t2)");
}
```

整数值使用 `lw/sw` 访问栈槽，返回地址和保存寄存器使用 `ld/sd`。算术使用 `addw/subw/mulw/divw/remw` 等 32 位指令，结果符号扩展到 64 位。比较、逻辑非使用比较指令，分支直接使用 `blt/bge/beq/bne`。标签以函数名区分，避免不同函数的局部标签冲突。

`write()` 是一条中间指令的结果写回边界。优化模式下，若结果已有物理寄存器，且上一条汇编正把结果写入临时寄存器 `t0`，就把该生产指令的目的寄存器直接改为分配结果。此时 `t0` 的临时值已完成用途，可以省去一次搬运；栈溢出结果仍通过 `sw` 保存。

```asm
# 合并前                     # 合并后
addw t0, s1, s2              addw s3, s1, s2
mv s3, t0
```

多条指令计算一个结果时只合并最后一步，前面仍然可以使用 `t0`。实现仅识别写入目标寄存器的计算、加载指令，不改写存储或分支。

以贯穿示例为例，优化后计算过程可归结为装入 `14` 并把它交给返回寄存器；函数序言、尾声继续遵守栈和寄存器保存规则。

ABI 和指令语义参考 [RISC-V psABI](https://github.com/riscv-non-isa/riscv-elf-psabi-doc/blob/master/riscv-cc.adoc) 与 [RV64I 指令规范](https://docs.riscv.org/reference/isa/unpriv/rv64.html)。

### 链接和执行生成程序

本地运行需要 RISC-V64 交叉工具链及 `qemu-riscv64`。项目自带的 `runtime/toyc.S` 使用 Linux 的 `read/write/exit` 系统调用，`getint` 读入有符号十进制整数，`putint` 输出整数且不附加换行。

```sh
./build/compiler -asm -opt < input.c > build/input.s
riscv64-linux-gnu-gcc -march=rv64gc -mabi=lp64d \
    -nostdlib -static -Wl,-e,_start \
    build/input.s runtime/toyc.S -o build/input-rv64
qemu-riscv64 ./build/input-rv64
echo $?
```

贯穿示例没有标准输出，退出码为 `14`。含有 `getint` 的程序继续通过标准输入重定向提供数据。平台使用课程的 `third_party/toyc/libtoyc.a` 链接；本地脚本默认使用项目运行库，也可通过 `--runtime` 指定其他兼容实现。

## 评测记录

本地使用课程样例 `task_target/cases20261110.zip`。脚本直接读取 ZIP，对照词法 token 和错误行号序列，以及语法与语义的判定和错误行号序列。[本地验收脚本](tools/check_frontend.py)

```sh
python3 tools/check_frontend.py ./build/compiler task_target/cases20261110.zip
```

| 本地验证（WSL Ubuntu，GCC 13.3.0，CMake 3.28.3） | 结果 |
| --- | --- |
| 词法分析 | 30/30 |
| 语法与语义分析 | 24/25，唯一差异为上文的 `s05_while_without_condition` |

样例包 SHA256 为 `1c2b62f5669ca6afebdff16fa03c72bb06c1af1125d34c3827df2e20aa5d9ea3`。

| 希冀提交时间（2026-11-15） | 题目 | 提交版本 | 结果 |
| --- | --- | --- | --- |
| 08:51:11 | 语法与语义分析 | `8a3b43f` | 24/25，96 分，`s05` 为错误输出 |
| 08:52:54 | 词法分析 | `8a3b43f` | 30/30，排行榜 100 分 |
| 09:05:34 | 语法与语义分析 | `3d9790e` | 希冀连接 GitHub 443 端口超时，尚未执行测试。原 ZIP 本地为 25/25 |
| 09:10:15 | 语法与语义分析 | `ec29fa8` | 同一无令牌地址成功拉取，24/25，96 分。只省略诊断文字时 `s05` 仍失分 |
| 09:12:34 | 语法与语义分析 | `088a3b7` | 25/25，`s05` 得 4 分，排行榜 100 分 |

### 任务三本地验证

`check_codegen.py` 直接读取同一份课程 ZIP，为各程序生成汇编，交叉链接后在 QEMU 中运行，逐项比对标准输出、退出码和标准错误。功能程序分别运行 `-asm` 和 `-asm -opt`；性能程序在优化模式下使用原来的三组输入，各组限制 20 秒。加上 `--benchmark` 会在同一环境运行 GCC `-O2` 参考程序，记录逐组时间、比例和档位。

```sh
python3 tools/check_codegen.py ./build/compiler task_target/cases20261110.zip \
    --suite all --benchmark --work build-codegen-check
python3 tools/check_backend_edges.py ./build/compiler --work build-backend-edges
```

2026-12-01 本地验证环境：WSL Ubuntu、GCC 13.3.0、交叉 GCC 13.3.0、CMake 3.28.3、QEMU 8.2.2。QEMU 在独立测试目录中运行。运行库为项目的 Linux RV64 实现。

| 检查 | 结果 |
| --- | --- |
| 课程 20 个功能程序，不优化 | 20/20，输出和退出码一致 |
| 同一批功能程序，开启优化 | 20/20，输出和退出码一致 |
| 课程 10 个性能程序、原始 30 组输入 | 30/30，均低于 20 秒 |
| 新版与 `c2c6a31` 前端输出逐字对照 | 55/55 完全一致 |
| 补充边界与 ABI 互操作检查 | 56/56 |

补充检查单独保存在 `check_backend_edges.py`，包括短路副作用、递归与尾调用、嵌套循环、线性表达式的变量覆盖与抵消、32 位溢出、负数及整数边界除模、280 参数的大栈帧，以及 GCC 调用 ToyC 和 ToyC 调用 GCC 的互操作验证。溢出检查使用 GCC `-fwrapv` 作为本地字运算参考。这些检查独立于课程样例计分。

课程性能 README 规定：功能权重为 85%，性能权重为 15%；30 组输入全部通过后，对速度比例 `R = GCC 时间 / 本编译器生成程序时间` 的各组档位分取平均。本地性能计时随运行环境变化，逐组时间与输出保存在本地 `report.json`，平台分数以希冀结果为准。

### 任务三希冀验证

| 提交时间（2026-12-01） | 版本 | 功能 | 性能 | 总分 | 结果说明 |
| --- | --- | --- | --- | --- | --- |
| 23:21:08 | `371d129` | 100 | 96 | 99.4 | 30 组性能输入全部正确，`p04`、`p06`、`p07` 的速度档位扣分 |
| 23:29:36 | `cbe0e1e` | 100 | 96.33 | 99.45 | 合并结果搬运后功能全通过，继续优化热循环取模的指令选择 |
| 23:37:02 | `106b872` | 100 | 99 | 99.85 | 符号修正取模使 27 组达到满分档，剩余 `p04` 三组为 90 分档 |
| 23:43:35 | `b19940f` | 100 | 100 | 100 | 线性表达式重组后全部通过，已核对排行榜三项均为 100 |

最终评测状态为 **PLATFORM_PASSED**。平台测试的源码版本是 `b19940f`；后续 README 记录提交只更新说明，编译器源码保持一致。任务三的执行链为 `AST → 三地址中间代码 → 优化 → 寄存器与栈帧分配 → RISC-V64 汇编`。功能测试覆盖语句、函数调用和作用域，性能测试的 30 组输入均达到满分档。

同一版本先前两次提交在 Git Clone 阶段返回 `Empty reply from server`，尚未执行编译。第三次使用 `https://github.com/WHU-XingyuQu/compiler_system_apt main` 成功拉取并评测；该地址形式用于后续重交。
