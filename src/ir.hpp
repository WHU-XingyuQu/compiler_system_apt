#pragma once

#include "ast.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace toyc::ir {

// Variables have mutable virtual registers; expression results get fresh ones.
struct Value {
    int reg = -1;
    std::int32_t constant = 0;
    static Value immediate(std::int32_t value) { return {-1, value}; }
    static Value temporary(int reg) { return {reg, 0}; }
    bool isConstant() const { return reg < 0; }
    bool operator==(const Value& other) const {
        return reg == other.reg && (reg >= 0 || constant == other.constant);
    }
    bool operator!=(const Value& other) const { return !(*this == other); }
};

enum class Op { Copy, Add, Sub, Mul, Div, Rem, Neg, Not, Lt, Le, Eq, Ne,
                Label, Jump, Branch, Call, Return };

struct Instruction {
    explicit Instruction(Op operation) : op(operation) {}
    Op op;
    int dest = -1;
    Value left, right;
    int target = -1, otherwise = -1;
    Op comparison = Op::Ne;
    std::string callee;
    std::vector<Value> arguments;
};

struct Function {
    std::string name;
    std::vector<int> parameters;
    std::vector<Instruction> code;
    int registers = 0;
};

struct BasicBlock {
    int begin, end; // Half-open instruction range.
    std::vector<int> successors, predecessors;
};

struct Flow {
    std::vector<BasicBlock> blocks;
    std::vector<int> owner;
};

struct Range {
    std::int64_t low = INT32_MIN, high = INT32_MAX;
    bool operator==(const Range& other) const { return low == other.low && high == other.high; }
};

struct Liveness {
    std::vector<std::vector<bool>> before, after;
};

std::vector<Function> lower(const Program& program, bool optimize);
Flow controlFlow(const Function& function);
std::vector<int> uses(const Instruction& instruction);
bool isPure(Op op);
Liveness liveness(const Function& function);
void optimize(Function& function);
std::vector<Range> operandRanges(const Function& function);

} // namespace toyc::ir
