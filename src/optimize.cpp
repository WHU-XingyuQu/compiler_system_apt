#include "ir.hpp"

#include <algorithm>
#include <deque>
#include <map>
#include <numeric>
#include <optional>
#include <set>
#include <tuple>

namespace toyc::ir {
namespace {

std::int32_t word(std::int64_t value) {
    value &= 0xffffffffLL;
    if (value > INT32_MAX) value -= (std::int64_t{1} << 32);
    return static_cast<std::int32_t>(value);
}

std::optional<std::int32_t> evaluate(Op op, std::int32_t left, std::int32_t right) {
    const std::int64_t l = left, r = right;
    switch (op) {
    case Op::Copy: return left;
    case Op::Add: return word(l + r);
    case Op::Sub: return word(l - r);
    case Op::Mul: return word(l * r);
    case Op::Div: if (r != 0) return word(l / r); break;
    case Op::Rem: if (r != 0) return word(l % r); break;
    case Op::Neg: return word(-l);
    case Op::Not: return !l;
    case Op::Lt: return l < r;
    case Op::Le: return l <= r;
    case Op::Eq: return l == r;
    case Op::Ne: return l != r;
    default: break;
    }
    return std::nullopt;
}

bool unreachable(Function& function) {
    const auto flow = controlFlow(function);
    std::vector<bool> seen(flow.blocks.size());
    std::vector<int> todo{0};
    while (!todo.empty()) {
        const int b = todo.back(); todo.pop_back();
        if (seen[b]) continue;
        seen[b] = true;
        for (int next : flow.blocks[b].successors) todo.push_back(next);
    }
    std::vector<Instruction> code;
    for (int i = 0; i < static_cast<int>(function.code.size()); ++i) {
        if (seen[flow.owner[i]]) code.push_back(std::move(function.code[i]));
    }
    const bool changed = code.size() != function.code.size();
    function.code = std::move(code);
    return changed;
}

// Available values are inherited only through a visited single predecessor.
// A definition invalidates aliases and value-number entries for that register.
bool simplify(Function& function) {
    const auto flow = controlFlow(function);
    using Key = std::tuple<Op, int, std::int32_t, int, int, std::int32_t, int>;
    struct State {
        std::vector<Value> values;
        std::vector<int> versions;
        std::map<Key, std::pair<int, int>> expressions;
    };
    std::vector<State> states(flow.blocks.size());
    bool changed = false;
    for (int b = 0; b < static_cast<int>(flow.blocks.size()); ++b) {
        State state;
        if (flow.blocks[b].predecessors.size() == 1 && flow.blocks[b].predecessors[0] < b) {
            state = states[flow.blocks[b].predecessors[0]];
        } else {
            for (int reg = 0; reg < function.registers; ++reg) state.values.push_back(Value::temporary(reg));
            state.versions.resize(function.registers);
        }
        auto resolve = [&](Value value) { return value.isConstant() ? value : state.values[value.reg]; };
        auto version = [&](Value value) { return value.isConstant() ? 0 : state.versions[value.reg]; };
        for (int index = flow.blocks[b].begin; index < flow.blocks[b].end; ++index) {
            auto& i = function.code[index];
            const auto oldOp = i.op;
            const auto oldLeft = i.left, oldRight = i.right;
            i.left = resolve(i.left); i.right = resolve(i.right);
            for (auto& argument : i.arguments) argument = resolve(argument);
            if (i.dest >= 0) {
                for (int reg = 0; reg < function.registers; ++reg) {
                    if (!state.values[reg].isConstant() && state.values[reg].reg == i.dest)
                        state.values[reg] = Value::temporary(reg);
                }
                ++state.versions[i.dest];
                state.values[i.dest] = Value::temporary(i.dest);
            }
            if (isPure(i.op)) {
                const bool unary = i.op == Op::Copy || i.op == Op::Neg || i.op == Op::Not;
                if (i.left.isConstant() && (unary || i.right.isConstant())) {
                    if (const auto constant = evaluate(i.op, i.left.constant, i.right.constant)) {
                        i.op = Op::Copy; i.left = Value::immediate(*constant);
                    }
                }
                if ((i.op == Op::Add || i.op == Op::Sub) && i.right == Value::immediate(0)) i.op = Op::Copy;
                if ((i.op == Op::Mul || i.op == Op::Div) && i.right == Value::immediate(1)) i.op = Op::Copy;
                if (i.op == Op::Mul && (i.left == Value::immediate(0) || i.right == Value::immediate(0))) {
                    i.op = Op::Copy; i.left = Value::immediate(0);
                }
                if (i.op == Op::Sub && i.left == i.right) { i.op = Op::Copy; i.left = Value::immediate(0); }
                if (i.op == Op::Copy) {
                    if (i.left.isConstant() || i.left.reg != i.dest) state.values[i.dest] = i.left;
                } else {
                    const Key key{i.op, i.left.reg, i.left.constant, version(i.left),
                                  i.right.reg, i.right.constant, version(i.right)};
                    const auto found = state.expressions.find(key);
                    if (found != state.expressions.end() && state.versions[found->second.first] == found->second.second) {
                        i.op = Op::Copy; i.left = Value::temporary(found->second.first);
                        state.values[i.dest] = i.left;
                    } else state.expressions[key] = {i.dest, state.versions[i.dest]};
                }
            } else if (i.op == Op::Branch && i.left.isConstant() && i.right.isConstant()) {
                const bool taken = *evaluate(i.comparison, i.left.constant, i.right.constant) != 0;
                i.op = Op::Jump; if (!taken) i.target = i.otherwise;
            }
            changed |= i.op != oldOp || !(i.left == oldLeft) || !(i.right == oldRight);
        }
        states[b] = std::move(state);
    }
    return changed;
}

bool deadValues(Function& function) {
    const auto live = liveness(function);
    std::vector<Instruction> code;
    for (int index = 0; index < static_cast<int>(function.code.size()); ++index) {
        auto& i = function.code[index];
        if (isPure(i.op) && !live.after[index][i.dest]) continue;
        if (i.op == Op::Copy && i.left == Value::temporary(i.dest)) continue;
        code.push_back(std::move(i));
    }
    const bool changed = code.size() != function.code.size();
    function.code = std::move(code);
    return changed;
}

// Remove a finite, side-effect-free counted loop when none of its definitions
// is live at its exit. The +1 update and constant bound prove termination.
bool emptyCountedLoop(Function& function) {
    std::map<int, int> labels;
    for (int i = 0; i < static_cast<int>(function.code.size()); ++i)
        if (function.code[i].op == Op::Label) labels[function.code[i].target] = i;
    const auto live = liveness(function);
    for (int end = 0; end < static_cast<int>(function.code.size()); ++end) {
        const auto& back = function.code[end];
        if (back.op != Op::Jump || labels[back.target] >= end) continue;
        const int begin = labels[back.target];
        const Instruction* test = nullptr;
        int branches = 0, jumps = 0;
        bool valid = true;
        for (int k = begin; k <= end; ++k) {
            const auto& i = function.code[k];
            if (i.op == Op::Branch) { test = &i; ++branches; }
            else if (i.op == Op::Jump) ++jumps;
            else if (i.op != Op::Label && !isPure(i.op)) valid = false;
        }
        if (!valid || branches != 1 || jumps != 1 || test->left.isConstant() || !test->right.isConstant() ||
            (test->comparison != Op::Lt && test->comparison != Op::Le)) continue;
        if (test->comparison == Op::Le && test->right.constant == INT32_MAX) continue;
        if (labels[test->target] <= begin || labels[test->target] >= end || labels[test->otherwise] <= end) continue;
        const int counter = test->left.reg, exit = labels[test->otherwise];
        const Instruction* update = nullptr;
        int writes = 0;
        for (int k = begin; k <= end; ++k) {
            const auto& i = function.code[k];
            if (i.dest >= 0 && live.before[exit][i.dest]) valid = false;
            if (i.dest == counter) { update = &i; ++writes; }
        }
        if (!valid || writes != 1 || update->op != Op::Copy || update->left.isConstant()) continue;
        const Instruction* increment = nullptr;
        for (int k = begin; k <= end; ++k)
            if (function.code[k].dest == update->left.reg) increment = &function.code[k];
        if (!increment || increment->op != Op::Add || increment->left != Value::temporary(counter) ||
            increment->right != Value::immediate(1)) continue;
        function.code.erase(function.code.begin() + begin, function.code.begin() + end + 1);
        return true;
    }
    return false;
}

// Structured while loops have backward jumps to their header. Hoist only
// single-definition values whose operands are invariant in the whole loop.
bool hoist(Function& function) {
    std::map<int, int> labels;
    for (int i = 0; i < static_cast<int>(function.code.size()); ++i)
        if (function.code[i].op == Op::Label) labels[function.code[i].target] = i;
    std::vector<std::pair<int, int>> loops;
    for (int i = 0; i < static_cast<int>(function.code.size()); ++i) {
        const auto& instruction = function.code[i];
        if (instruction.op == Op::Jump && labels[instruction.target] < i)
            loops.push_back({labels[instruction.target], i});
    }
    std::sort(loops.begin(), loops.end(), [](auto a, auto b) { return a.second - a.first < b.second - b.first; });
    std::vector<int> total(function.registers);
    for (const auto& i : function.code) if (i.dest >= 0) ++total[i.dest];
    for (auto [begin, end] : loops) {
        std::vector<bool> modified(function.registers), moved(function.code.size());
        for (int i = begin; i <= end; ++i) if (function.code[i].dest >= 0) modified[function.code[i].dest] = true;
        std::vector<Instruction> prefix;
        bool progress;
        do {
            progress = false;
            for (int index = begin + 1; index < end; ++index) {
                const auto& i = function.code[index];
                if (moved[index] || !isPure(i.op) || total[i.dest] != 1) continue;
                bool invariant = true;
                for (int reg : uses(i)) invariant &= !modified[reg];
                if (!invariant) continue;
                moved[index] = true; modified[i.dest] = false;
                prefix.push_back(i); progress = true;
            }
        } while (progress);
        if (prefix.empty()) continue;
        std::vector<Instruction> code;
        for (int index = 0; index < static_cast<int>(function.code.size()); ++index) {
            if (index == begin) for (auto& i : prefix) code.push_back(std::move(i));
            if (!moved[index]) code.push_back(std::move(function.code[index]));
        }
        function.code = std::move(code);
        return true; // Recompute indices before considering another loop.
    }
    return false;
}

Range rangeOf(Value value, const std::vector<Range>& state) {
    return value.isConstant() ? Range{value.constant, value.constant} : state[value.reg];
}

Range calculate(const Instruction& i, const std::vector<Range>& state) {
    const auto l = rangeOf(i.left, state), r = rangeOf(i.right, state);
    Range result;
    switch (i.op) {
    case Op::Copy: return l;
    case Op::Add: result = {l.low + r.low, l.high + r.high}; break;
    case Op::Sub: result = {l.low - r.high, l.high - r.low}; break;
    case Op::Mul: {
        const auto values = {l.low*r.low, l.low*r.high, l.high*r.low, l.high*r.high};
        result = {*std::min_element(values.begin(), values.end()), *std::max_element(values.begin(), values.end())};
        break;
    }
    case Op::Neg: result = {-l.high, -l.low}; break;
    case Op::Not: case Op::Lt: case Op::Le: case Op::Eq: case Op::Ne: return {0, 1};
    case Op::Rem:
        if (r.low == r.high && r.low != 0) {
            const auto bound = std::max(-r.low, r.low) - 1;
            return {l.low >= 0 ? 0 : -bound, l.high <= 0 ? 0 : bound};
        }
        return {};
    case Op::Div:
        if (r.low == r.high && r.low != 0 && !(l.low == INT32_MIN && r.low == -1)) {
            result = {l.low/r.low, l.high/r.low};
            if (result.low > result.high) std::swap(result.low, result.high);
            break;
        }
        return {};
    default: return {};
    }
    return result.low < INT32_MIN || result.high > INT32_MAX ? Range{} : result;
}

// Refine both sides of a comparison for the selected CFG edge.
void refine(const Instruction& i, bool taken, std::vector<Range>& state) {
    Op comparison = i.comparison;
    Value left = i.left, right = i.right;
    if (!taken) {
        if (comparison == Op::Eq) comparison = Op::Ne;
        else if (comparison == Op::Ne) comparison = Op::Eq;
        else { std::swap(left, right); comparison = comparison == Op::Lt ? Op::Le : Op::Lt; }
    }
    auto l = rangeOf(left, state), r = rangeOf(right, state);
    if (comparison == Op::Lt || comparison == Op::Le) {
        const int strict = comparison == Op::Lt ? 1 : 0;
        l.high = std::min(l.high, r.high - strict);
        r.low = std::max(r.low, l.low + strict);
    } else if (comparison == Op::Eq) {
        const Range shared{std::max(l.low, r.low), std::min(l.high, r.high)};
        l = shared; r = shared;
    }
    if (l.low > l.high || r.low > r.high) return; // Keep unreachable edges conservative.
    if (!left.isConstant()) state[left.reg] = l;
    if (!right.isConstant()) state[right.reg] = r;
}

} // namespace

Liveness liveness(const Function& function) {
    const auto flow = controlFlow(function);
    const int count = static_cast<int>(flow.blocks.size()), regs = function.registers;
    std::vector<std::vector<bool>> in(count, std::vector<bool>(regs)), out = in;
    bool changed;
    do {
        changed = false;
        for (int b = count - 1; b >= 0; --b) {
            std::vector<bool> live(regs);
            for (int next : flow.blocks[b].successors)
                for (int r = 0; r < regs; ++r) live[r] = live[r] || in[next][r];
            out[b] = live;
            for (int index = flow.blocks[b].end - 1; index >= flow.blocks[b].begin; --index) {
                const auto& i = function.code[index];
                if (i.dest >= 0) live[i.dest] = false;
                for (int reg : uses(i)) live[reg] = true;
            }
            if (live != in[b]) { in[b] = std::move(live); changed = true; }
        }
    } while (changed);
    Liveness result;
    result.before.resize(function.code.size()); result.after.resize(function.code.size());
    for (int b = 0; b < count; ++b) {
        auto live = out[b];
        for (int index = flow.blocks[b].end - 1; index >= flow.blocks[b].begin; --index) {
            result.after[index] = live;
            const auto& i = function.code[index];
            if (i.dest >= 0) live[i.dest] = false;
            for (int reg : uses(i)) live[reg] = true;
            result.before[index] = live;
        }
    }
    return result;
}

void optimize(Function& function) {
    unreachable(function);
    for (int pass = 0; pass < 12; ++pass) {
        bool changed = simplify(function);
        changed |= unreachable(function);
        changed |= deadValues(function);
        changed |= emptyCountedLoop(function);
        if (!changed) break;
    }
    for (int pass = 0; pass < 20 && hoist(function); ++pass) {}
    for (int pass = 0; pass < 4; ++pass) {
        simplify(function); unreachable(function);
        if (!deadValues(function)) break;
    }
}

std::vector<Range> operandRanges(const Function& function) {
    const auto flow = controlFlow(function);
    const int count = static_cast<int>(flow.blocks.size()), regs = function.registers;
    std::vector<std::vector<Range>> in(count, std::vector<Range>(regs));
    std::vector<bool> seen(count), queued(count);
    std::vector<int> changes(count);
    std::deque<int> todo{0}; seen[0] = queued[0] = true;
    std::map<int, int> labels;
    for (int index = 0; index < static_cast<int>(function.code.size()); ++index)
        if (function.code[index].op == Op::Label) labels[function.code[index].target] = flow.owner[index];
    while (!todo.empty()) {
        const int b = todo.front(); todo.pop_front(); queued[b] = false;
        auto state = in[b];
        for (int index = flow.blocks[b].begin; index < flow.blocks[b].end; ++index) {
            const auto& i = function.code[index];
            if (i.dest >= 0) state[i.dest] = calculate(i, state);
        }
        const auto& last = function.code[flow.blocks[b].end - 1];
        for (int next : flow.blocks[b].successors) {
            auto edge = state;
            if (last.op == Op::Branch) refine(last, labels.at(last.target) == next, edge);
            bool changed = !seen[next];
            if (!seen[next]) in[next] = edge;
            else {
                const bool widen = next <= b && changes[next] >= 3;
                for (int r = 0; r < regs; ++r) {
                    Range merged{std::min(in[next][r].low, edge[r].low), std::max(in[next][r].high, edge[r].high)};
                    if (widen && merged.low < in[next][r].low) merged.low = INT32_MIN;
                    if (widen && merged.high > in[next][r].high) merged.high = INT32_MAX;
                    if (!(merged == in[next][r])) { in[next][r] = merged; changed = true; }
                }
            }
            if (changed) {
                seen[next] = true; ++changes[next];
                if (!queued[next]) { todo.push_back(next); queued[next] = true; }
            }
        }
    }
    std::vector<Range> result(function.code.size());
    for (int b = 0; b < count; ++b) {
        auto state = in[b];
        for (int index = flow.blocks[b].begin; index < flow.blocks[b].end; ++index) {
            const auto& i = function.code[index];
            result[index] = rangeOf(i.left, state);
            if (i.dest >= 0) state[i.dest] = calculate(i, state);
        }
    }
    return result;
}

} // namespace toyc::ir
