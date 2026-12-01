#include "codegen.hpp"
#include "ir.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <numeric>
#include <set>
#include <sstream>
#include <utility>

namespace toyc {
namespace {

using ir::Instruction;
using ir::Op;
using ir::Value;

// t0-t3 are instruction-local scratch registers. The allocator never uses them.
const std::vector<std::string> registers{
    "s1", "s2", "s3", "s4", "s5", "s6", "s7", "s8", "s9", "s10", "s11",
    "t4", "t5", "t6", "a0", "a1", "a2", "a3", "a4", "a5", "a6", "a7",
};

struct Allocation {
    std::vector<int> colors;
    std::vector<bool> used;
};

Allocation allocate(const ir::Function& function, bool optimize) {
    const int count = function.registers;
    Allocation result{std::vector<int>(count, -1), std::vector<bool>(count)};
    std::vector<int> weight(count);
    for (const auto& i : function.code) for (int reg : ir::uses(i)) { result.used[reg] = true; ++weight[reg]; }
    if (!optimize) return result;
    const auto live = ir::liveness(function);
    std::vector<std::set<int>> graph(count);
    std::vector<bool> acrossCall(count);
    auto interfere = [&](int a, int b) {
        if (a != b) { graph[a].insert(b); graph[b].insert(a); }
    };
    for (int index = 0; index < static_cast<int>(function.code.size()); ++index) {
        const auto& i = function.code[index];
        if (i.dest >= 0) for (int reg = 0; reg < count; ++reg)
            if (live.after[index][reg]) interfere(i.dest, reg);
        if (i.op == Op::Call) for (int reg = 0; reg < count; ++reg)
            if (live.after[index][reg] && reg != i.dest) acrossCall[reg] = true;
    }
    for (int a : function.parameters) for (int b : function.parameters)
        if (result.used[a] && result.used[b]) interfere(a, b);
    std::vector<int> order(count);
    std::iota(order.begin(), order.end(), 0);
    std::stable_sort(order.begin(), order.end(), [&](int a, int b) {
        return weight[a] * (graph[b].size() + 1) > weight[b] * (graph[a].size() + 1);
    });
    for (int reg : order) {
        if (!result.used[reg]) continue;
        std::vector<bool> occupied(registers.size());
        for (int neighbor : graph[reg]) if (result.colors[neighbor] >= 0) occupied[result.colors[neighbor]] = true;
        const int available = acrossCall[reg] ? 11 : static_cast<int>(registers.size());
        for (int color = 0; color < available; ++color) if (!occupied[color]) {
            result.colors[reg] = color; break;
        }
    }
    return result;
}

int align16(int bytes) { return (bytes + 15) / 16 * 16; }
bool small(int value) { return value >= -2048 && value <= 2047; }

// Hacker's Delight signed-division multiplier, computed with unsigned 64-bit
// intermediates. The generated multiply uses signed 32-bit operands on RV64.
std::pair<std::int32_t, int> magic(std::int32_t divisor) {
    const std::uint64_t ad = divisor < 0 ? -static_cast<std::int64_t>(divisor) : divisor;
    const std::uint64_t two31 = std::uint64_t{1} << 31;
    const std::uint64_t t = two31 + (divisor < 0);
    const std::uint64_t anc = t - 1 - t % ad;
    std::uint64_t q1 = two31 / anc, r1 = two31 % anc;
    std::uint64_t q2 = two31 / ad, r2 = two31 % ad;
    int p = 31;
    std::uint64_t delta;
    do {
        ++p;
        q1 *= 2; r1 *= 2; if (r1 >= anc) { ++q1; r1 -= anc; }
        q2 *= 2; r2 *= 2; if (r2 >= ad) { ++q2; r2 -= ad; }
        delta = ad - r2;
    } while (q1 < delta || (q1 == delta && r1 == 0));
    std::int64_t multiplier = static_cast<std::int64_t>((q2 + 1) & 0xffffffffULL);
    if (multiplier > INT32_MAX) multiplier -= (std::int64_t{1} << 32);
    if (divisor < 0) multiplier = -multiplier;
    return {static_cast<std::int32_t>(multiplier), p - 32};
}

class Emitter {
public:
    std::string run(std::vector<ir::Function> functions, bool optimize) {
        optimize_ = optimize;
        rawLine(".option nopic"); rawLine(".text");
        for (auto& function : functions) {
            if (optimize_) ir::optimize(function);
            emitFunction(function);
        }
        rawLine(".section .note.GNU-stack,\"\",@progbits");
        std::ostringstream output;
        for (const auto& text : lines_) output << text << '\n';
        return output.str();
    }

private:
    void rawLine(const std::string& text) { lines_.push_back(text); }
    void line(const std::string& text) { rawLine("    " + text); }
    void move(const std::string& dest, const std::string& source) {
        if (dest != source) line("mv " + dest + ", " + source);
    }
    std::string label(int id) const { return ".L_toyc_" + function_->name + "_" + std::to_string(id); }
    std::string epilogue() const { return ".L_toyc_" + function_->name + "_return"; }
    void memory(const std::string& opcode, const std::string& reg, int offset) {
        if (small(offset)) line(opcode + " " + reg + ", " + std::to_string(offset) + "(sp)");
        else {
            line("li t2, " + std::to_string(offset)); line("add t2, sp, t2");
            line(opcode + " " + reg + ", 0(t2)");
        }
    }
    std::string read(Value value, const std::string& scratch) {
        if (value.isConstant()) {
            if (value.constant == 0) return "zero";
            line("li " + scratch + ", " + std::to_string(value.constant));
            return scratch;
        }
        if (allocation_.colors[value.reg] >= 0) return registers[allocation_.colors[value.reg]];
        memory("lw", scratch, slots_[value.reg]);
        return scratch;
    }
    void write(int reg, const std::string& source) {
        if (reg < 0 || !allocation_.used[reg]) return;
        if (allocation_.colors[reg] < 0) { memory("sw", source, slots_[reg]); return; }
        const auto& destination = registers[allocation_.colors[reg]];
        // t0 dies at this IR result boundary. Let its last producer write the
        // allocated register directly, including the last step of a sequence.
        if (optimize_ && source == "t0" && !lines_.empty()) {
            auto& previous = lines_.back();
            const auto operand = previous.find(' ', 4);
            static const std::set<std::string> producers{
                "li", "lw", "mv", "addw", "subw", "mulw", "divw", "remw",
                "negw", "seqz", "snez", "slt", "xor", "xori", "addiw",
                "slliw", "srliw", "sraiw", "srai", "mul", "and", "andi",
            };
            if (operand != std::string::npos && previous.compare(operand + 1, 3, "t0,") == 0 &&
                producers.count(previous.substr(4, operand - 4))) {
                previous.replace(operand + 1, 2, destination);
                return;
            }
        }
        move(destination, source);
    }
    void adjustStack(int bytes) {
        if (small(bytes)) line("addi sp, sp, " + std::to_string(bytes));
        else { line("li t2, " + std::to_string(bytes)); line("add sp, sp, t2"); }
    }
    void emitFunction(const ir::Function& function) {
        function_ = &function; allocation_ = allocate(function, optimize_);
        ranges_ = optimize_ ? ir::operandRanges(function) : std::vector<ir::Range>(function.code.size());
        int arguments = 0;
        bool hasCalls = false;
        for (const auto& i : function.code) if (i.op == Op::Call) {
            hasCalls = true; arguments = std::max(arguments, static_cast<int>(i.arguments.size()));
        }
        overflowBytes_ = std::max(0, arguments - 8) * 8;
        const int stagedBytes = std::min(8, arguments) * 8;
        int offset = overflowBytes_ + stagedBytes;
        const int parameterBase = offset;
        offset += static_cast<int>(function.parameters.size()) * 8;
        slots_.assign(function.registers, -1);
        for (int reg = 0; reg < function.registers; ++reg) if (allocation_.used[reg] && allocation_.colors[reg] < 0) {
            slots_[reg] = offset; offset += 8;
        }
        std::set<int> saved;
        for (int color : allocation_.colors) if (color >= 0 && color < 11) saved.insert(color);
        std::vector<std::pair<std::string, int>> saves{{"s0", offset}}; offset += 8;
        if (hasCalls) { saves.push_back({"ra", offset}); offset += 8; }
        for (int color : saved) { saves.push_back({registers[color], offset}); offset += 8; }
        frameBytes_ = align16(offset);
        rawLine(""); rawLine(".globl " + function.name);
        rawLine(".type " + function.name + ", @function"); rawLine(function.name + ":");
        adjustStack(-frameBytes_);
        for (const auto& [reg, slot] : saves) memory("sd", reg, slot);
        move("s0", "sp");
        // Stage incoming registers before assigning homes, so register cycles are safe.
        for (int index = 0; index < static_cast<int>(function.parameters.size()); ++index) {
            if (!allocation_.used[function.parameters[index]]) continue;
            if (index < 8) memory("sw", "a" + std::to_string(index), parameterBase + index * 8);
            else { memory("lw", "t0", frameBytes_ + (index - 8) * 8); memory("sw", "t0", parameterBase + index * 8); }
        }
        for (int index = 0; index < static_cast<int>(function.parameters.size()); ++index) {
            if (!allocation_.used[function.parameters[index]]) continue;
            memory("lw", "t0", parameterBase + index * 8); write(function.parameters[index], "t0");
        }
        for (int index = 0; index < static_cast<int>(function.code.size()); ++index) emit(function.code[index], index);
        rawLine(epilogue() + ":");
        for (auto save = saves.rbegin(); save != saves.rend(); ++save) memory("ld", save->first, save->second);
        adjustStack(frameBytes_); line("ret");
        rawLine(".size " + function.name + ", .-" + function.name);
    }

    void constantDivision(const std::string& source, std::int32_t divisor, bool nonnegative) {
        if (divisor == 1) { move("t0", source); return; }
        if (divisor == -1) { line("negw t0, " + source); return; }
        const std::uint64_t magnitude = divisor < 0 ? -static_cast<std::int64_t>(divisor) : divisor;
        if ((magnitude & (magnitude - 1)) == 0) {
            int shift = 0; while ((std::uint64_t{1} << shift) != magnitude) ++shift;
            if (nonnegative) line("srliw t0, " + source + ", " + std::to_string(shift));
            else {
                line("sraiw t1, " + source + ", 31");
                line("srliw t1, t1, " + std::to_string(32 - shift));
                line("addw t0, " + source + ", t1");
                line("sraiw t0, t0, " + std::to_string(shift));
            }
            if (divisor < 0) line("negw t0, t0");
            return;
        }
        const auto [multiplier, shift] = magic(divisor);
        line("li t1, " + std::to_string(multiplier));
        line("mul t0, " + source + ", t1"); line("srai t0, t0, 32");
        if (divisor > 0 && multiplier < 0) line("addw t0, t0, " + source);
        if (divisor < 0 && multiplier > 0) line("subw t0, t0, " + source);
        if (shift) line("sraiw t0, t0, " + std::to_string(shift));
        if (!nonnegative || divisor < 0) { line("srliw t1, t0, 31"); line("addw t0, t0, t1"); }
    }

    void binary(const Instruction& i, int index) {
        const std::string left = read(i.left, "t0");
        if (optimize_ && (i.op == Op::Add || i.op == Op::Sub) && i.right.isConstant()) {
            const std::int64_t immediate = static_cast<std::int64_t>(i.right.constant) * (i.op == Op::Sub ? -1 : 1);
            if (immediate >= -2048 && immediate <= 2047) {
                line("addiw t0, " + left + ", " + std::to_string(immediate)); write(i.dest, "t0"); return;
            }
        }
        if (optimize_ && (i.op == Op::Div || i.op == Op::Rem) && i.right.isConstant() && i.right.constant != 0) {
            std::string source = left;
            if (source == "t0") { move("t3", source); source = "t3"; }
            const auto divisor = i.right.constant;
            const std::uint64_t magnitude = divisor < 0 ? -static_cast<std::int64_t>(divisor) : divisor;
            if (i.op == Op::Rem && ranges_[index].low >= 0 && (magnitude & (magnitude - 1)) == 0) {
                const auto mask = magnitude - 1;
                if (mask <= 2047) line("andi t0, " + source + ", " + std::to_string(mask));
                else { line("li t1, " + std::to_string(mask)); line("and t0, " + source + ", t1"); }
            } else if (i.op == Op::Rem && (magnitude & (magnitude - 1)) == 0) {
                // Low bits are already the answer for nonnegative inputs. A
                // negative, nonzero residue needs one subtraction to obey
                // truncation toward zero, independent of the divisor's sign.
                const auto mask = magnitude - 1;
                const auto done = ".L_toyc_" + function_->name + "_rem_" + std::to_string(index);
                if (mask <= 2047) line("andi t0, " + source + ", " + std::to_string(mask));
                else { line("li t1, " + std::to_string(mask)); line("and t0, " + source + ", t1"); }
                line("bge " + source + ", zero, " + done);
                line("beq t0, zero, " + done);
                const auto correction = -static_cast<std::int64_t>(magnitude);
                if (small(static_cast<int>(correction))) line("addiw t0, t0, " + std::to_string(correction));
                else { line("li t1, " + std::to_string(correction)); line("addw t0, t0, t1"); }
                rawLine(done + ":");
            } else {
                constantDivision(source, divisor, ranges_[index].low >= 0);
                if (i.op == Op::Rem) {
                    line("li t1, " + std::to_string(divisor)); line("mulw t0, t0, t1");
                    line("subw t0, " + source + ", t0");
                }
            }
            write(i.dest, "t0"); return;
        }
        if (optimize_ && i.op == Op::Mul && i.right.isConstant() && i.right.constant > 0) {
            const auto constant = static_cast<std::uint32_t>(i.right.constant);
            if ((constant & (constant - 1)) == 0) {
                int shift = 0; while ((1u << shift) != constant) ++shift;
                line("slliw t0, " + left + ", " + std::to_string(shift)); write(i.dest, "t0"); return;
            }
        }
        const std::string right = read(i.right, "t1");
        switch (i.op) {
        case Op::Add: line("addw t0, " + left + ", " + right); break;
        case Op::Sub: line("subw t0, " + left + ", " + right); break;
        case Op::Mul: line("mulw t0, " + left + ", " + right); break;
        case Op::Div: line("divw t0, " + left + ", " + right); break;
        case Op::Rem: line("remw t0, " + left + ", " + right); break;
        case Op::Lt: line("slt t0, " + left + ", " + right); break;
        case Op::Le: line("slt t0, " + right + ", " + left); line("xori t0, t0, 1"); break;
        case Op::Eq: case Op::Ne:
            line("xor t0, " + left + ", " + right);
            line(std::string(i.op == Op::Eq ? "seqz" : "snez") + " t0, t0"); break;
        default: break;
        }
        write(i.dest, "t0");
    }

    void emit(const Instruction& i, int index) {
        switch (i.op) {
        case Op::Label: rawLine(label(i.target) + ":"); return;
        case Op::Jump:
            if (index + 1 == static_cast<int>(function_->code.size()) ||
                function_->code[index + 1].op != Op::Label || function_->code[index + 1].target != i.target)
                line("j " + label(i.target));
            return;
        case Op::Copy: write(i.dest, read(i.left, "t0")); return;
        case Op::Neg: case Op::Not: {
            const auto source = read(i.left, "t0");
            line(std::string(i.op == Op::Neg ? "negw" : "seqz") + " t0, " + source);
            write(i.dest, "t0"); return;
        }
        case Op::Branch: {
            const auto left = read(i.left, "t0"), right = read(i.right, "t1");
            bool invert = index + 1 < static_cast<int>(function_->code.size()) &&
                          function_->code[index + 1].op == Op::Label && function_->code[index + 1].target == i.target;
            std::string opcode;
            if (i.comparison == Op::Eq) opcode = invert ? "bne" : "beq";
            if (i.comparison == Op::Ne) opcode = invert ? "beq" : "bne";
            if (i.comparison == Op::Lt) opcode = invert ? "bge" : "blt";
            if (i.comparison == Op::Le) opcode = invert ? "blt" : "bge";
            if (i.comparison == Op::Le) line(opcode + " " + right + ", " + left + ", " + label(invert ? i.otherwise : i.target));
            else line(opcode + " " + left + ", " + right + ", " + label(invert ? i.otherwise : i.target));
            const int fallthrough = invert ? i.target : i.otherwise;
            if (index + 1 == static_cast<int>(function_->code.size()) || function_->code[index + 1].op != Op::Label ||
                function_->code[index + 1].target != fallthrough) line("j " + label(fallthrough));
            return;
        }
        case Op::Call:
            // Stage all arguments before overwriting a0-a7; nested calls and
            // more than eight arguments therefore obey the same ABI rules.
            for (int argument = 0; argument < static_cast<int>(i.arguments.size()); ++argument) {
                const auto source = read(i.arguments[argument], "t0");
                memory("sd", source, argument < 8 ? overflowBytes_ + argument * 8 : (argument - 8) * 8);
            }
            for (int argument = 0; argument < std::min(8, static_cast<int>(i.arguments.size())); ++argument)
                memory("ld", "a" + std::to_string(argument), overflowBytes_ + argument * 8);
            line("call " + i.callee); write(i.dest, "a0"); return;
        case Op::Return: move("a0", read(i.left, "t0")); line("j " + epilogue()); return;
        default: binary(i, index); return;
        }
    }

    std::vector<std::string> lines_;
    const ir::Function* function_ = nullptr;
    Allocation allocation_;
    std::vector<int> slots_;
    std::vector<ir::Range> ranges_;
    bool optimize_ = false;
    int frameBytes_ = 0, overflowBytes_ = 0;
};

} // namespace

std::string generateAssembly(const Program& program, bool optimize) {
    return Emitter().run(ir::lower(program, optimize), optimize);
}

} // namespace toyc
