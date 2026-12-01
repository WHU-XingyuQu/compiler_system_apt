#include "ir.hpp"

#include <algorithm>
#include <charconv>
#include <stdexcept>
#include <unordered_map>
#include <utility>

namespace toyc::ir {
namespace {

Op binaryOp(Kind kind) {
    switch (kind) {
    case Kind::Plus: return Op::Add;
    case Kind::Minus: return Op::Sub;
    case Kind::Star: return Op::Mul;
    case Kind::Slash: return Op::Div;
    case Kind::Percent: return Op::Rem;
    case Kind::Less: case Kind::Greater: return Op::Lt;
    case Kind::LessEqual: case Kind::GreaterEqual: return Op::Le;
    case Kind::Equal: return Op::Eq;
    case Kind::NotEqual: return Op::Ne;
    default: throw std::logic_error("unexpected binary operator");
    }
}

class Lowerer {
public:
    std::vector<Function> run(const Program& program, bool optimize) {
        optimize_ = optimize;
        for (const auto& fn : program.functions) functions_.emplace(fn.name.text, &fn);
        std::vector<Function> result;
        for (const auto& fn : program.functions) {
            function_ = Function{};
            function_.name = std::string(fn.name.text);
            nextLabel_ = 0;
            scopes_.clear(); loops_.clear(); returns_.clear(); activeCalls_.clear();
            scopes_.emplace_back();
            for (const auto& parameter : fn.parameters) {
                const int reg = fresh();
                scopes_.back()[parameter.text] = Value::temporary(reg);
                function_.parameters.push_back(reg);
            }
            bodyLabel_ = label();
            mark(bodyLabel_);
            activeCalls_.push_back(fn.name.text);
            block(fn.body);
            Instruction end{Op::Return};
            end.left = Value::immediate(0);
            emit(std::move(end)); // Also covers an implicit return from a void function.
            result.push_back(std::move(function_));
        }
        return result;
    }

private:
    struct ReturnTarget { int value, label; };
    int fresh() { return function_.registers++; }
    int label() { return nextLabel_++; }
    void emit(Instruction instruction) { function_.code.push_back(std::move(instruction)); }
    void mark(int id) { Instruction i{Op::Label}; i.target = id; emit(std::move(i)); }
    void jump(int id) { Instruction i{Op::Jump}; i.target = id; emit(std::move(i)); }
    void copy(int dest, Value value) {
        Instruction i{Op::Copy}; i.dest = dest; i.left = value; emit(std::move(i));
    }
    Value lookup(std::string_view name) const {
        for (auto scope = scopes_.rbegin(); scope != scopes_.rend(); ++scope) {
            const auto it = scope->find(name);
            if (it != scope->end()) return it->second;
        }
        throw std::logic_error("unbound name after semantic checking");
    }
    Value operation(Op op, Value left, Value right = {}) {
        Instruction i{op}; i.dest = fresh(); i.left = left; i.right = right;
        const Value result = Value::temporary(i.dest);
        emit(std::move(i));
        return result;
    }
    void branch(Op comparison, Value left, Value right, int yes, int no) {
        Instruction i{Op::Branch}; i.comparison = comparison;
        i.left = left; i.right = right; i.target = yes; i.otherwise = no;
        emit(std::move(i));
    }

    // Branch form preserves short circuit evaluation, including calls on the RHS.
    void condition(const Expr& expression, int yes, int no) {
        if (const auto* unary = std::get_if<Unary>(&expression.node)) {
            if (expression.token.kind == Kind::Bang) {
                condition(*unary->operand, no, yes);
                return;
            }
        }
        if (const auto* binary = std::get_if<Binary>(&expression.node)) {
            const auto kind = expression.token.kind;
            if (kind == Kind::And || kind == Kind::Or) {
                const int middle = label();
                condition(*binary->left, kind == Kind::And ? middle : yes,
                          kind == Kind::And ? no : middle);
                mark(middle);
                condition(*binary->right, yes, no);
                return;
            }
            if (kind == Kind::Less || kind == Kind::LessEqual || kind == Kind::Greater ||
                kind == Kind::GreaterEqual || kind == Kind::Equal || kind == Kind::NotEqual) {
                Value left = value(*binary->left), right = value(*binary->right);
                if (kind == Kind::Greater || kind == Kind::GreaterEqual) std::swap(left, right);
                branch(binaryOp(kind), left, right, yes, no);
                return;
            }
        }
        branch(Op::Ne, value(expression), Value::immediate(0), yes, no);
    }

    Value value(const Expr& expression) {
        return std::visit([&](const auto& node) { return expressionValue(node, expression.token); },
                          expression.node);
    }
    Value expressionValue(const Number&, const Token& token) {
        std::int64_t number = 0;
        std::from_chars(token.text.data(), token.text.data() + token.text.size(), number);
        if (number > INT32_MAX) number -= (std::int64_t{1} << 32);
        return Value::immediate(static_cast<std::int32_t>(number));
    }
    Value expressionValue(const Name&, const Token& token) { return lookup(token.text); }
    Value expressionValue(const Unary& unary, const Token& token) {
        const Value operand = value(*unary.operand);
        if (token.kind == Kind::Plus) return operand;
        return operation(token.kind == Kind::Minus ? Op::Neg : Op::Not, operand);
    }
    Value expressionValue(const Binary& binary, const Token& token) {
        if (token.kind == Kind::And || token.kind == Kind::Or) {
            const int result = fresh(), yes = label(), no = label(), end = label();
            const int middle = label();
            condition(*binary.left, token.kind == Kind::And ? middle : yes,
                      token.kind == Kind::And ? no : middle);
            mark(middle); condition(*binary.right, yes, no);
            mark(yes); copy(result, Value::immediate(1)); jump(end);
            mark(no); copy(result, Value::immediate(0)); mark(end);
            return Value::temporary(result);
        }
        Value left = value(*binary.left), right = value(*binary.right);
        if (token.kind == Kind::Greater || token.kind == Kind::GreaterEqual) std::swap(left, right);
        return operation(binaryOp(token.kind), left, right);
    }
    Value expressionValue(const Call& call, const Token& token) {
        std::vector<Value> arguments;
        for (const auto& argument : call.arguments) {
            const Value item = value(*argument);
            const int saved = fresh(); copy(saved, item);
            arguments.push_back(Value::temporary(saved));
        }
        const auto callee = functions_.find(token.text);
        const bool active = std::find(activeCalls_.begin(), activeCalls_.end(), token.text) != activeCalls_.end();
        // Inlining uses the same lowering rules, with fresh locals and an exit label.
        if (optimize_ && callee != functions_.end() && !active && activeCalls_.size() < 8 &&
            function_.code.size() < 12000) {
            const int result = fresh(), end = label();
            scopes_.emplace_back();
            for (std::size_t i = 0; i < arguments.size(); ++i) {
                const int reg = fresh(); copy(reg, arguments[i]);
                scopes_.back()[callee->second->parameters[i].text] = Value::temporary(reg);
            }
            returns_.push_back({result, end}); activeCalls_.push_back(token.text);
            block(callee->second->body);
            activeCalls_.pop_back(); returns_.pop_back(); scopes_.pop_back();
            mark(end);
            return Value::temporary(result);
        }
        Instruction i{Op::Call}; i.dest = fresh(); i.callee = std::string(token.text);
        i.arguments = std::move(arguments);
        const Value result = Value::temporary(i.dest); emit(std::move(i));
        return result;
    }

    void block(const Block& body) {
        for (const auto& statement : body.statements) statementValue(*statement);
    }
    void statementValue(const Stmt& statement) {
        std::visit([&](const auto& node) { statementValue(node); }, statement.node);
    }
    void statementValue(const Block& body) {
        scopes_.emplace_back(); block(body); scopes_.pop_back();
    }
    void statementValue(const Empty&) {}
    void statementValue(const ExprStmt& statement) { value(*statement.expression); }
    void statementValue(const Assign& statement) { copy(lookup(statement.name.text).reg, value(*statement.value)); }
    void statementValue(const Decl& declaration) {
        const int reg = fresh();
        scopes_.back()[declaration.name.text] = Value::temporary(reg);
        const Value initial = declaration.initializer ? value(*declaration.initializer) : Value::immediate(0);
        copy(reg, initial);
        if (declaration.isConst && initial.isConstant()) scopes_.back()[declaration.name.text] = initial;
    }
    void statementValue(const If& statement) {
        const int yes = label(), no = label(), end = label();
        condition(*statement.condition, yes, no);
        mark(yes); statementValue(*statement.thenBranch); jump(end);
        mark(no); if (statement.elseBranch) statementValue(*statement.elseBranch);
        mark(end);
    }
    void statementValue(const While& statement) {
        const int head = label(), body = label(), end = label();
        mark(head); condition(*statement.condition, body, end); mark(body);
        loops_.push_back({head, end}); statementValue(*statement.body); loops_.pop_back();
        jump(head); mark(end);
    }
    void statementValue(const Break&) { jump(loops_.back().second); }
    void statementValue(const Continue&) { jump(loops_.back().first); }
    void statementValue(const Return& statement) {
        if (optimize_ && returns_.empty() && statement.value) {
            const auto* call = std::get_if<Call>(&statement.value->node);
            if (call && statement.value->token.text == function_.name) {
                std::vector<Value> arguments;
                for (const auto& argument : call->arguments) {
                    const int saved = fresh(); copy(saved, value(*argument));
                    arguments.push_back(Value::temporary(saved));
                }
                for (std::size_t i = 0; i < arguments.size(); ++i) copy(function_.parameters[i], arguments[i]);
                jump(bodyLabel_);
                return;
            }
        }
        const Value result = statement.value ? value(*statement.value) : Value::immediate(0);
        if (!returns_.empty()) {
            copy(returns_.back().value, result); jump(returns_.back().label);
        } else {
            Instruction i{Op::Return}; i.left = result; emit(std::move(i));
        }
    }

    Function function_;
    std::unordered_map<std::string_view, const toyc::Function*> functions_;
    std::vector<std::unordered_map<std::string_view, Value>> scopes_;
    std::vector<std::pair<int, int>> loops_;
    std::vector<ReturnTarget> returns_;
    std::vector<std::string_view> activeCalls_;
    bool optimize_ = false;
    int nextLabel_ = 0, bodyLabel_ = 0;
};

} // namespace

std::vector<Function> lower(const Program& program, bool optimize) {
    return Lowerer().run(program, optimize);
}

std::vector<int> uses(const Instruction& instruction) {
    std::vector<int> result;
    auto add = [&](Value value) { if (!value.isConstant()) result.push_back(value.reg); };
    switch (instruction.op) {
    case Op::Label: case Op::Jump: break;
    case Op::Call: for (Value argument : instruction.arguments) add(argument); break;
    case Op::Copy: case Op::Neg: case Op::Not: case Op::Return: add(instruction.left); break;
    default: add(instruction.left); add(instruction.right); break;
    }
    return result;
}

bool isPure(Op op) { return op <= Op::Ne; }

Flow controlFlow(const Function& function) {
    Flow flow;
    const auto& code = function.code;
    std::vector<int> starts{0};
    for (int i = 0; i < static_cast<int>(code.size()); ++i) {
        if (code[i].op == Op::Label) starts.push_back(i);
        if ((code[i].op == Op::Jump || code[i].op == Op::Branch || code[i].op == Op::Return) &&
            i + 1 < static_cast<int>(code.size())) starts.push_back(i + 1);
    }
    std::sort(starts.begin(), starts.end()); starts.erase(std::unique(starts.begin(), starts.end()), starts.end());
    std::unordered_map<int, int> labels;
    flow.owner.resize(code.size());
    for (int b = 0; b < static_cast<int>(starts.size()); ++b) {
        const int end = b + 1 < static_cast<int>(starts.size()) ? starts[b + 1] : static_cast<int>(code.size());
        flow.blocks.push_back({starts[b], end, {}, {}});
        for (int i = starts[b]; i < end; ++i) {
            flow.owner[i] = b;
            if (code[i].op == Op::Label) labels[code[i].target] = b;
        }
    }
    for (int b = 0; b < static_cast<int>(flow.blocks.size()); ++b) {
        const auto& last = code[flow.blocks[b].end - 1];
        auto edge = [&](int successor) {
            if (std::find(flow.blocks[b].successors.begin(), flow.blocks[b].successors.end(), successor) == flow.blocks[b].successors.end()) {
                flow.blocks[b].successors.push_back(successor);
                flow.blocks[successor].predecessors.push_back(b);
            }
        };
        if (last.op == Op::Jump || last.op == Op::Branch) edge(labels.at(last.target));
        if (last.op == Op::Branch) edge(labels.at(last.otherwise));
        if (last.op != Op::Jump && last.op != Op::Branch && last.op != Op::Return &&
            b + 1 < static_cast<int>(flow.blocks.size())) edge(b + 1);
    }
    return flow;
}

} // namespace toyc::ir
