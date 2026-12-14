// The conditional-initialisation trace: see cond_init.hpp for the rule, the
// five stages and the blind spots. This file holds the reaching-definition
// dataflow over Clang's CFG that every stage shares, the per-function
// summaries of stage 4 (and of the member functions a constructor calls),
// and the struct_size bounds of stage 5.
//
// Each traced value is a slot. A program point holds, per slot, the facts
// that reach it: where the value came from (unwritten, the placeholder, a
// write, or the caller's value in a summary) and the branch literals of the
// path that carried it. Facts are joined by union, so a read sees every
// path. The analysis runs to a fixpoint without judging, then visits each
// block once more from its fixpoint state and judges each read there.

#include "cond_init.hpp"

#include "clang/AST/Attr.h"
#include "clang/AST/Decl.h"
#include "clang/AST/DeclCXX.h"
#include "clang/AST/DeclTemplate.h"
#include "clang/AST/Expr.h"
#include "clang/AST/ExprCXX.h"
#include "clang/AST/ParentMap.h"
#include "clang/AST/RecursiveASTVisitor.h"
#include "clang/AST/Stmt.h"
#include "clang/Analysis/CFG.h"
#include "clang/Basic/SourceManager.h"
#include "clang/Lex/Lexer.h"
#include "llvm/Support/raw_ostream.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace stxc_cond_init {
namespace {

// Facts per slot at one point before their conditions are dropped, and
// literals per fact before the oldest is dropped: both only lose precision,
// so more reads are rejected, never fewer.
constexpr std::size_t fact_limit = 32U;
constexpr std::size_t guard_limit = 8U;
// A function with more blocks, or whose fixpoint takes more visits per
// block, is not traced (counted as functions-not-traced).
constexpr std::size_t block_limit = 6000U;
constexpr std::size_t visits_per_block = 64U;
// How deep summaries of callees may nest; deeper callees are unknown.
constexpr unsigned summary_depth_limit = 4U;
// Elements of a buffer tracked one by one; the rest only as a whole.
constexpr std::uint64_t element_bits = 64U;

enum class Origin : std::uint8_t { unwritten = 0, placeholder = 1, written = 2, incoming = 3 };

// A branch taken on a path: the atom (a condition the trace can name) and
// the value it had.
struct Literal {
    std::uint32_t atom = 0U;
    bool value = false;

    [[nodiscard]] bool operator<(const Literal& other) const {
        return std::tie(atom, value) < std::tie(other.atom, other.value);
    }
    [[nodiscard]] bool operator==(const Literal& other) const {
        return atom == other.atom && value == other.value;
    }
};

// One definition reaching a point, with the literals of the path that
// carried it. For a buffer, `origin` is its initialiser's and `elements`
// the elements written since (bit k: element k), `all_elements` every one.
struct Fact {
    Origin origin = Origin::unwritten;
    std::uint64_t elements = 0U;
    bool all_elements = false;
    std::vector<Literal> guard;

    [[nodiscard]] bool operator<(const Fact& other) const {
        return std::tie(origin, elements, all_elements, guard)
               < std::tie(other.origin, other.elements, other.all_elements, other.guard);
    }
    [[nodiscard]] bool operator==(const Fact& other) const {
        return origin == other.origin && elements == other.elements && all_elements == other.all_elements
               && guard == other.guard;
    }
};

using Facts = std::vector<Fact>;

// What is known at one program point: the facts per slot, and per C ABI
// record (a pointer variable or a member holding one) the least struct_size
// this path has established.
struct State {
    bool reachable = false;
    std::map<std::uint32_t, Facts> facts;
    std::map<const clang::ValueDecl*, std::uint64_t> bounds;

    [[nodiscard]] bool operator==(const State& other) const {
        return reachable == other.reachable && facts == other.facts && bounds == other.bounds;
    }
};

enum class SlotKind : std::uint8_t { local, buffer, member, parameter };

// One traced value.
struct Slot {
    SlotKind kind = SlotKind::local;
    const clang::ValueDecl* declaration = nullptr;
    // A pointer: judged where it is dereferenced (nullptr is its own type's
    // absent state; copying it on is not a read of a meaningless value).
    bool pointer = false;
    // A parameter `T* p` traced as *p (a summary's out-parameter).
    bool through_pointer = false;
    bool standard_array = false;
    std::uint64_t extent = 0U;
    // Members: every write in this function stores a constant (a state
    // value, whose initialiser is one of its states, not a placeholder).
    bool constant_writes = true;
    std::string placeholder;
};

// How a callee treats one out-parameter, or a member function one member.
enum class Effect : std::uint8_t { never, always, when_true, when_false, sometimes };

struct Summary {
    bool known = false;
    std::map<unsigned, Effect> parameters;
    std::set<unsigned> parameter_reads;
    std::map<const clang::FieldDecl*, Effect> members;
    std::set<const clang::FieldDecl*> member_reads;
};

[[nodiscard]] Effect parameter_effect(const Summary& summary, const unsigned index) {
    if (!summary.known) {
        return Effect::sometimes;
    }
    const std::map<unsigned, Effect>::const_iterator found = summary.parameters.find(index);
    if (found == summary.parameters.end()) {
        return Effect::sometimes;
    }
    return (*found).second;
}

// How one mention of a value uses it.
enum class Use : std::uint8_t { none, read, write, update, out_argument, escape };

struct VariableUse {
    bool escaped = false;
    bool updated = false;
    bool out_argument = false;
    std::uint32_t assignments = 0U;
    bool constant_assignments = true;
};

// The value a block's return gives the caller, as far as the trace can tell.
enum class ReturnValue : std::uint8_t { unknown, truthy, falsy };

struct ExitRecord {
    State state;
    ReturnValue value = ReturnValue::unknown;
};

[[nodiscard]] std::string address_text(const void* address) {
    std::string text;
    llvm::raw_string_ostream stream(text);
    stream << address;
    return stream.str();
}

// `expression` without parentheses and no-op (qualification) casts.
[[nodiscard]] const clang::Expr* strip(const clang::Expr* expression) {
    const clang::Expr* current = expression;
    while (current != nullptr) {
        const clang::Expr* inner = (*current).IgnoreParens();
        const clang::ImplicitCastExpr* cast = llvm::dyn_cast<clang::ImplicitCastExpr>(inner);
        if (cast != nullptr && (*cast).getCastKind() == clang::CK_NoOp) {
            current = (*cast).getSubExpr();
            continue;
        }
        return inner;
    }
    return current;
}

// The nearest parent of `expression` that is not a parenthesis or a no-op
// cast, and the child of it on the way up.
[[nodiscard]] std::pair<const clang::Stmt*, const clang::Expr*> meaningful_parent(const clang::ParentMap& parents,
                                                                                const clang::Expr* expression) {
    const clang::Expr* child = expression;
    while (true) {
        const clang::Stmt* parent = parents.getParent(child);
        if (parent == nullptr) {
            return {nullptr, child};
        }
        if (llvm::isa<clang::ParenExpr>(parent)) {
            child = llvm::cast<clang::Expr>(parent);
            continue;
        }
        const clang::ImplicitCastExpr* cast = llvm::dyn_cast<clang::ImplicitCastExpr>(parent);
        if (cast != nullptr && (*cast).getCastKind() == clang::CK_NoOp) {
            child = cast;
            continue;
        }
        return {parent, child};
    }
}

[[nodiscard]] bool traced_scalar(const clang::QualType type) {
    const bool result = !type.isNull() && !(*type).isReferenceType() && (*type).isScalarType()
                        && !type.isVolatileQualified() && !(*type).isDependentType();
    return result;
}

// Whether `expression` is a placeholder: a constant zero, false, nullptr or
// NaN, or a value-initialisation (`{}`, `T()`): what a mechanical
// initialisation writes, not a value the program computed.
[[nodiscard]] bool zero_like(const clang::Expr* expression, const clang::ASTContext& context) {
    if (expression == nullptr) {
        return false;
    }
    const clang::Expr* inner = (*expression).IgnoreParenImpCasts();
    if (llvm::isa<clang::CXXNullPtrLiteralExpr>(inner) || llvm::isa<clang::GNUNullExpr>(inner)
        || llvm::isa<clang::ImplicitValueInitExpr>(inner) || llvm::isa<clang::CXXScalarValueInitExpr>(inner)) {
        return true;
    }
    if (const clang::InitListExpr* list = llvm::dyn_cast<clang::InitListExpr>(inner)) {
        if ((*list).getNumInits() == 0U) {
            return true;
        }
        if ((*list).getNumInits() == 1U) {
            return zero_like((*list).getInit(0U), context);
        }
        return false;
    }
    if ((*inner).isValueDependent() || (*inner).isTypeDependent()) {
        return false;
    }
    clang::Expr::EvalResult result;
    if (!(*inner).EvaluateAsRValue(result, context) || result.HasSideEffects) {
        return false;
    }
    if (result.Val.isInt()) {
        return result.Val.getInt().isZero();
    }
    if (result.Val.isFloat()) {
        return result.Val.getFloat().isZero() || result.Val.getFloat().isNaN();
    }
    if (result.Val.isLValue()) {
        return result.Val.isNullPointer();
    }
    return false;
}

// Whether `expression` is a constant the program did not compute.
[[nodiscard]] bool constant_expression(const clang::Expr* expression, const clang::ASTContext& context) {
    if (expression == nullptr) {
        return false;
    }
    const clang::Expr* inner = (*expression).IgnoreParenImpCasts();
    if ((*inner).isValueDependent() || (*inner).isTypeDependent()) {
        return false;
    }
    clang::Expr::EvalResult result;
    const bool result_known = (*inner).EvaluateAsRValue(result, context) && !result.HasSideEffects;
    return result_known;
}

[[nodiscard]] bool integer_constant(const clang::Expr* expression, const clang::ASTContext& context,
                                    std::int64_t& value) {
    if (expression == nullptr) {
        return false;
    }
    const clang::Expr* inner = (*expression).IgnoreParenImpCasts();
    if ((*inner).isValueDependent() || (*inner).isTypeDependent()) {
        return false;
    }
    clang::Expr::EvalResult result;
    if (!(*inner).EvaluateAsInt(result, context) || result.HasSideEffects) {
        return false;
    }
    const llvm::APSInt& number = result.Val.getInt();
    const bool fits = number.isSigned() ? number.getSignificantBits() <= 64U : number.getActiveBits() <= 63U;
    if (!fits) {
        return false;
    }
    value = number.getExtValue();
    return true;
}

// The element type and extent of std::array<T, N>; false for other types.
[[nodiscard]] bool standard_array(const clang::QualType type, clang::QualType& element, std::uint64_t& extent) {
    if (type.isNull()) {
        return false;
    }
    const clang::ClassTemplateSpecializationDecl* specialization =
        llvm::dyn_cast_or_null<clang::ClassTemplateSpecializationDecl>((*type).getAsCXXRecordDecl());
    if (specialization == nullptr || !(*specialization).isInStdNamespace() || (*specialization).getName() != "array") {
        return false;
    }
    const clang::TemplateArgumentList& arguments = (*specialization).getTemplateArgs();
    if (arguments.size() != 2U || arguments[0].getKind() != clang::TemplateArgument::Type
        || arguments[1].getKind() != clang::TemplateArgument::Integral) {
        return false;
    }
    element = arguments[0].getAsType();
    extent = arguments[1].getAsIntegral().getZExtValue();
    return true;
}

[[nodiscard]] bool has_struct_size(const clang::RecordDecl* record) {
    if (record == nullptr || (*record).isInvalidDecl() || (*record).isUnion()) {
        return false;
    }
    for (const clang::FieldDecl* field : (*record).fields()) {
        if ((*field).getName() == "struct_size") {
            return true;
        }
    }
    return false;
}

// Whether `expression` is `this` or `*this`.
[[nodiscard]] bool is_this(const clang::Expr* expression) {
    if (expression == nullptr) {
        return false;
    }
    const clang::Expr* inner = (*expression).IgnoreParenImpCasts();
    if (llvm::isa<clang::CXXThisExpr>(inner)) {
        return true;
    }
    const clang::UnaryOperator* dereference = llvm::dyn_cast<clang::UnaryOperator>(inner);
    const bool result = dereference != nullptr && (*dereference).getOpcode() == clang::UO_Deref
                        && llvm::isa<clang::CXXThisExpr>((*(*dereference).getSubExpr()).IgnoreParenImpCasts());
    return result;
}

[[nodiscard]] const clang::FunctionDecl* callee_of(const clang::Expr& call) {
    if (const clang::CallExpr* plain = llvm::dyn_cast<clang::CallExpr>(&call)) {
        return (*plain).getDirectCallee();
    }
    if (const clang::CXXConstructExpr* construction = llvm::dyn_cast<clang::CXXConstructExpr>(&call)) {
        return (*construction).getConstructor();
    }
    return nullptr;
}

[[nodiscard]] std::vector<const clang::Expr*> arguments_of(const clang::Expr& call) {
    std::vector<const clang::Expr*> arguments;
    if (const clang::CallExpr* plain = llvm::dyn_cast<clang::CallExpr>(&call)) {
        for (unsigned index = 0U; index < (*plain).getNumArgs(); ++index) {
            arguments.push_back((*plain).getArg(index));
        }
    } else if (const clang::CXXConstructExpr* construction = llvm::dyn_cast<clang::CXXConstructExpr>(&call)) {
        for (unsigned index = 0U; index < (*construction).getNumArgs(); ++index) {
            arguments.push_back((*construction).getArg(index));
        }
    }
    return arguments;
}

// The parameter argument `index` of `call` binds to; nullptr for the object
// of a member operator, a variadic argument or an unknown callee.
[[nodiscard]] const clang::ParmVarDecl* parameter_for(const clang::Expr& call, const unsigned index) {
    const clang::FunctionDecl* callee = callee_of(call);
    if (callee == nullptr) {
        return nullptr;
    }
    unsigned position = index;
    if (llvm::isa<clang::CXXOperatorCallExpr>(&call)) {
        const clang::CXXMethodDecl* method = llvm::dyn_cast<clang::CXXMethodDecl>(callee);
        if (method != nullptr && (*method).isInstance()) {
            if (index == 0U) {
                return nullptr;
            }
            position = index - 1U;
        }
    }
    if (position >= (*callee).getNumParams()) {
        return nullptr;
    }
    return (*callee).getParamDecl(position);
}

[[nodiscard]] bool writable_reference(const clang::QualType type) {
    const bool result = (*type).isLValueReferenceType() && !(*type).getPointeeType().isConstQualified();
    return result;
}

[[nodiscard]] bool writable_pointer(const clang::QualType type) {
    const bool result = (*type).isPointerType() && !(*type).getPointeeType().isConstQualified();
    return result;
}

[[nodiscard]] std::string source_text(const clang::SourceRange range, const clang::ASTContext& context) {
    const clang::CharSourceRange characters = clang::CharSourceRange::getTokenRange(range);
    const llvm::StringRef text =
        clang::Lexer::getSourceText(characters, context.getSourceManager(), context.getLangOpts());
    std::string result = text.str();
    if (result.size() > 40U) {
        result = result.substr(0U, 37U) + "...";
    }
    return result;
}

void normalise(Facts& facts, std::uint64_t& collapsed) {
    std::sort(facts.begin(), facts.end());
    facts.erase(std::unique(facts.begin(), facts.end()), facts.end());
    if (facts.size() <= fact_limit) {
        return;
    }
    for (Fact& fact : facts) {
        fact.guard.clear();
    }
    std::sort(facts.begin(), facts.end());
    facts.erase(std::unique(facts.begin(), facts.end()), facts.end());
    ++collapsed;
}

// Adds `literal` to the fact's path; false when the path already took the
// other branch of the same atom (the edge cannot be taken on it).
[[nodiscard]] bool add_literal(Fact& fact, const Literal literal) {
    Literal opposite;
    opposite.atom = literal.atom;
    opposite.value = !literal.value;
    if (std::find(fact.guard.begin(), fact.guard.end(), opposite) != fact.guard.end()) {
        return false;
    }
    if (std::find(fact.guard.begin(), fact.guard.end(), literal) != fact.guard.end()) {
        return true;
    }
    if (fact.guard.size() >= guard_limit) {
        fact.guard.erase(fact.guard.begin());
    }
    fact.guard.insert(std::upper_bound(fact.guard.begin(), fact.guard.end(), literal), literal);
    return true;
}

// Collects the mentions a function body makes, leaving out unevaluated
// operands (they read nothing) and lambda bodies (whose captures escape).
class Collector : public clang::RecursiveASTVisitor<Collector> {
public:
    bool VisitDeclRefExpr(clang::DeclRefExpr* reference) {
        references.push_back(reference);
        return true;
    }
    bool VisitMemberExpr(clang::MemberExpr* member) {
        members.push_back(member);
        return true;
    }
    bool VisitForStmt(clang::ForStmt* loop) {
        loops.push_back(loop);
        return true;
    }
    bool TraverseLambdaExpr(clang::LambdaExpr* lambda) {
        lambdas.push_back(lambda);
        return true;
    }
    bool TraverseUnaryExprOrTypeTraitExpr(clang::UnaryExprOrTypeTraitExpr* expression) {
        static_cast<void>(expression);
        return true;
    }
    bool TraverseCXXTypeidExpr(clang::CXXTypeidExpr* expression) {
        static_cast<void>(expression);
        return true;
    }
    bool TraverseCXXNoexceptExpr(clang::CXXNoexceptExpr* expression) {
        static_cast<void>(expression);
        return true;
    }

    std::vector<const clang::DeclRefExpr*> references;
    std::vector<const clang::MemberExpr*> members;
    std::vector<const clang::ForStmt*> loops;
    std::vector<const clang::LambdaExpr*> lambdas;
};

// Whether a loop body leaves early or reads the buffer it fills.
class FillBodyCheck : public clang::RecursiveASTVisitor<FillBodyCheck> {
public:
    explicit FillBodyCheck(const clang::VarDecl& buffer) : buffer_(buffer) {}

    bool VisitBreakStmt(clang::BreakStmt* statement) {
        static_cast<void>(statement);
        leaves = true;
        return true;
    }
    bool VisitContinueStmt(clang::ContinueStmt* statement) {
        static_cast<void>(statement);
        leaves = true;
        return true;
    }
    bool VisitReturnStmt(clang::ReturnStmt* statement) {
        static_cast<void>(statement);
        leaves = true;
        return true;
    }
    bool VisitGotoStmt(clang::GotoStmt* statement) {
        static_cast<void>(statement);
        leaves = true;
        return true;
    }
    bool VisitCXXThrowExpr(clang::CXXThrowExpr* expression) {
        static_cast<void>(expression);
        leaves = true;
        return true;
    }
    bool VisitDeclRefExpr(clang::DeclRefExpr* reference) {
        if ((*reference).getDecl() == &buffer_) {
            ++mentions;
        }
        return true;
    }

    bool leaves = false;
    std::uint32_t mentions = 0U;

private:
    const clang::VarDecl& buffer_;
};

class Unit;

// One function's trace: in report mode it judges reads and reports; in
// summary mode it computes how the function treats its out-parameters (and,
// for a member function, its object's members) for a caller.
class FunctionAnalysis {
public:
    FunctionAnalysis(Unit& unit, const clang::FunctionDecl& function, bool reporting, unsigned depth);
    FunctionAnalysis(const FunctionAnalysis&) = delete;
    FunctionAnalysis& operator=(const FunctionAnalysis&) = delete;
    FunctionAnalysis(FunctionAnalysis&&) = delete;
    FunctionAnalysis& operator=(FunctionAnalysis&&) = delete;
    ~FunctionAnalysis() = default;

    // Traces the function; false when it is not traced (no CFG, too large,
    // no fixpoint within the visit limit).
    [[nodiscard]] bool run();
    [[nodiscard]] Summary summary() const;

private:
    Unit& unit_;
    clang::ASTContext& context_;
    const clang::FunctionDecl& function_;
    const clang::CXXConstructorDecl* constructor_ = nullptr;
    // The class whose members are traced: the constructor's in report mode,
    // a member function's in summary mode; nullptr otherwise.
    const clang::CXXRecordDecl* member_class_ = nullptr;
    const bool reporting_;
    const unsigned depth_;
    bool judging_ = false;
    bool abi_relevant_ = false;
    std::unique_ptr<clang::ParentMap> parents_;
    std::unique_ptr<clang::CFG> cfg_;
    std::vector<Slot> slots_;
    std::map<const clang::ValueDecl*, std::uint32_t> slot_by_declaration_;
    std::map<const clang::VarDecl*, VariableUse> variable_uses_;
    std::map<const clang::FieldDecl*, VariableUse> member_uses_;
    std::map<std::string, std::uint32_t> atom_ids_;
    std::map<const clang::VarDecl*, std::vector<std::uint32_t>> atoms_of_variable_;
    std::map<const clang::Stmt*, std::uint32_t> call_atoms_;
    std::map<const clang::VarDecl*, std::uint32_t> atom_aliases_;
    std::map<const clang::VarDecl*, const clang::ValueDecl*> bound_aliases_;
    std::map<const clang::VarDecl*, std::vector<std::uint32_t>> fill_loops_;
    std::set<std::uint32_t> out_slots_;
    std::set<std::uint32_t> escaped_parameters_;
    std::set<const clang::ParmVarDecl*> nonnull_parameters_;
    std::set<std::uint32_t> read_before_write_;
    std::vector<ExitRecord> exits_;
    std::uint64_t collapsed_ = 0U;

    // ---- setup
    void collect_uses(const Collector& collector);
    [[nodiscard]] Use classify(const clang::Expr& node, bool& constant_write) const;
    [[nodiscard]] Use argument_use(const clang::Expr& call, const clang::Expr& argument) const;
    [[nodiscard]] Use buffer_use(const clang::DeclRefExpr& reference, bool standard) const;
    [[nodiscard]] Use pointer_parameter_use(const clang::DeclRefExpr& reference) const;
    void choose_locals();
    void choose_members();
    void choose_parameters();
    void find_fill_loops(const Collector& collector);
    std::uint32_t add_slot(const Slot& slot);
    [[nodiscard]] State initial_state() const;
    [[nodiscard]] Fact initial_fact(const clang::VarDecl& variable, const Slot& slot) const;

    // ---- dataflow
    [[nodiscard]] bool fixpoint(std::vector<State>& entries);
    void judge_blocks(const std::vector<State>& entries);
    void transfer(const clang::CFGBlock& block, State& state);
    void transfer_statement(const clang::Stmt& statement, State& state);
    void transfer_initializer(const clang::CXXCtorInitializer& initializer, State& state);
    void transfer_call(const clang::Expr& call, State& state);
    void transfer_member_call(const clang::Expr& call, State& state);
    void declare(const clang::VarDecl& variable, State& state);
    [[nodiscard]] bool join_into(State& target, const State& incoming);
    [[nodiscard]] bool refine(const clang::CFGBlock& block, unsigned edge, State& state);
    [[nodiscard]] static bool ends_abnormally(const clang::CFGBlock& block);
    [[nodiscard]] ReturnValue return_value(const clang::CFGBlock& block) const;

    // ---- slots and atoms
    [[nodiscard]] std::optional<std::uint32_t> slot_of(const clang::Expr* expression) const;
    [[nodiscard]] bool element_of(const clang::Expr* expression, std::uint32_t& slot,
                                  std::optional<std::uint64_t>& index) const;
    [[nodiscard]] const clang::VarDecl* variable_of(const clang::Expr* expression) const;
    [[nodiscard]] bool atom_eligible(const clang::VarDecl& variable) const;
    [[nodiscard]] std::string term(const clang::Expr* expression, std::vector<const clang::VarDecl*>& variables) const;
    [[nodiscard]] const clang::Expr* strip_test(const clang::Expr* condition, bool& when_true) const;
    [[nodiscard]] bool atom_of(const clang::Expr* condition, std::uint32_t& atom, bool& when_true);
    std::uint32_t intern(const std::string& key, const std::vector<const clang::VarDecl*>& variables);
    std::uint32_t call_atom(const clang::Expr& call);
    void kill_variable(const clang::VarDecl* variable, State& state);
    void remove_atom(std::uint32_t atom, State& state);
    [[nodiscard]] bool add_literal_everywhere(State& state, Literal literal);

    // ---- reads and writes
    void write_lvalue(const clang::Expr& target, State& state);
    void judge_lvalue(const clang::Expr& target, State& state, clang::SourceLocation location);
    void judge_dereference(const clang::Expr* pointer, State& state, clang::SourceLocation location);
    void judge_slot(std::uint32_t slot, const State& state, clang::SourceLocation location);
    void judge_element(std::uint32_t slot, std::optional<std::uint64_t> index, const State& state,
                       clang::SourceLocation location);
    void apply_effect(std::uint32_t slot, Effect effect, std::uint32_t atom, State& state);
    void set_written(Facts& facts);

    // ---- C ABI records
    [[nodiscard]] const clang::ValueDecl* record_key(const clang::Expr* base, bool arrow) const;
    [[nodiscard]] const clang::ValueDecl* struct_size_key(const clang::Expr* expression) const;
    void refine_bounds(const clang::Expr* condition, bool edge_true, State& state) const;
    void judge_abi(const clang::MemberExpr& member, const State& state);

    // ---- constructors
    void check_constructor_exits();

    void count(llvm::StringRef key, std::uint64_t amount);
    void report(clang::SourceLocation location, llvm::StringRef rule, const std::string& message);
};

// The unit: its summaries, shared by every function's trace.
class Unit {
public:
    Unit(clang::ASTContext& context, Sink& sink) : context_(context), sink_(sink) {}
    Unit(const Unit&) = delete;
    Unit& operator=(const Unit&) = delete;
    Unit(Unit&&) = delete;
    Unit& operator=(Unit&&) = delete;
    ~Unit() = default;

    [[nodiscard]] clang::ASTContext& context() {
        return context_;
    }
    [[nodiscard]] Sink& sink() {
        return sink_;
    }

    // How `callee` treats its out-parameters and members, from its body in
    // this unit; unknown when it has none here, is in a system header, is
    // being traced already (recursion) or lies too deep.
    [[nodiscard]] Summary summary_for(const clang::FunctionDecl* callee, unsigned depth) {
        Summary unknown;
        if (callee == nullptr || depth >= summary_depth_limit) {
            return unknown;
        }
        const clang::FunctionDecl* definition = nullptr;
        if (!(*callee).hasBody(definition) || definition == nullptr || (*definition).getBody() == nullptr) {
            return unknown;
        }
        if (context_.getSourceManager().isInSystemHeader((*definition).getLocation())
            || (*definition).isDependentContext()) {
            return unknown;
        }
        const clang::FunctionDecl* key = (*definition).getCanonicalDecl();
        const std::map<const clang::FunctionDecl*, Summary>::const_iterator found = summaries_.find(key);
        if (found != summaries_.end()) {
            return (*found).second;
        }
        if (in_progress_.count(key) != 0U) {
            return unknown;
        }
        in_progress_.insert(key);
        FunctionAnalysis analysis(*this, *definition, false, depth + 1U);
        const bool traced = analysis.run();
        in_progress_.erase(key);
        Summary result = traced ? analysis.summary() : unknown;
        summaries_[key] = result;
        return result;
    }

private:
    clang::ASTContext& context_;
    Sink& sink_;
    std::map<const clang::FunctionDecl*, Summary> summaries_;
    std::set<const clang::FunctionDecl*> in_progress_;
};

FunctionAnalysis::FunctionAnalysis(Unit& unit, const clang::FunctionDecl& function, const bool reporting,
                                   const unsigned depth)
    : unit_(unit), context_(unit.context()), function_(function), reporting_(reporting), depth_(depth) {}

void FunctionAnalysis::count(llvm::StringRef key, const std::uint64_t amount) {
    if (reporting_ && amount != 0U) {
        unit_.sink().count(key, amount);
    }
}

void FunctionAnalysis::report(const clang::SourceLocation location, llvm::StringRef rule, const std::string& message) {
    if (!reporting_ || !judging_) {
        return;
    }
    count("sites-rejected", 1U);
    const clang::SourceLocation expanded = context_.getSourceManager().getExpansionLoc(location);
    unit_.sink().report(expanded, rule, message);
}

bool FunctionAnalysis::run() {
    const clang::Stmt* body = function_.getBody();
    if (body == nullptr) {
        return false;
    }
    constructor_ = llvm::dyn_cast<clang::CXXConstructorDecl>(&function_);
    const clang::CXXMethodDecl* method = llvm::dyn_cast<clang::CXXMethodDecl>(&function_);
    if (reporting_ && constructor_ != nullptr) {
        count("constructors", 1U);
        if ((*constructor_).isDelegatingConstructor()) {
            count("constructors-delegating", 1U);
        } else if (!(*(*constructor_).getParent()).isUnion()) {
            member_class_ = (*constructor_).getParent();
        }
    }
    if (!reporting_ && method != nullptr && (*method).isInstance() && constructor_ == nullptr
        && !llvm::isa<clang::CXXDestructorDecl>(method) && !(*(*method).getParent()).isUnion()) {
        member_class_ = (*method).getParent();
    }
    parents_ = std::make_unique<clang::ParentMap>(const_cast<clang::Stmt*>(body));
    Collector collector;
    collector.TraverseStmt(const_cast<clang::Stmt*>(body));
    if (constructor_ != nullptr) {
        for (const clang::CXXCtorInitializer* initializer : (*constructor_).inits()) {
            clang::Expr* initial = (*initializer).getInit();
            if (initial != nullptr) {
                (*parents_).addStmt(initial);
                collector.TraverseStmt(initial);
            }
        }
    }
    collect_uses(collector);
    choose_locals();
    choose_members();
    if (!reporting_) {
        choose_parameters();
    }
    find_fill_loops(collector);
    count("functions", 1U);
    if (slots_.empty() && !abi_relevant_) {
        return true;
    }
    clang::CFG::BuildOptions options;
    options.setAllAlwaysAdd();
    options.AddInitializers = true;
    options.PruneTriviallyFalseEdges = true;
    cfg_ = clang::CFG::buildCFG(&function_, const_cast<clang::Stmt*>(body), &context_, options);
    if (cfg_ == nullptr || (*cfg_).getNumBlockIDs() > block_limit) {
        count("functions-not-traced", 1U);
        return false;
    }
    std::vector<State> entries((*cfg_).getNumBlockIDs());
    if (!fixpoint(entries)) {
        count("functions-not-traced", 1U);
        return false;
    }
    judge_blocks(entries);
    if (reporting_ && member_class_ != nullptr) {
        check_constructor_exits();
    }
    count("facts-joined-without-conditions", collapsed_);
    return true;
}

// ---------------------------------------------------------------------------
// Setup: which values are traced

Use FunctionAnalysis::argument_use(const clang::Expr& call, const clang::Expr& argument) const {
    const std::vector<const clang::Expr*> arguments = arguments_of(call);
    for (unsigned index = 0U; index < arguments.size(); ++index) {
        if (arguments[index] != &argument) {
            continue;
        }
        const clang::ParmVarDecl* parameter = parameter_for(call, index);
        if (parameter == nullptr) {
            const bool variadic = callee_of(call) != nullptr && !llvm::isa<clang::CXXOperatorCallExpr>(&call);
            return variadic ? Use::read : Use::escape;
        }
        const clang::QualType type = (*parameter).getType();
        if (writable_reference(type)) {
            return Use::out_argument;
        }
        return Use::read;
    }
    return Use::escape;
}

Use FunctionAnalysis::classify(const clang::Expr& node, bool& constant_write) const {
    constant_write = false;
    const std::pair<const clang::Stmt*, const clang::Expr*> found = meaningful_parent(*parents_, &node);
    const clang::Stmt* parent = found.first;
    const clang::Expr* child = found.second;
    if (parent == nullptr) {
        return Use::none;
    }
    if (const clang::ImplicitCastExpr* cast = llvm::dyn_cast<clang::ImplicitCastExpr>(parent)) {
        return (*cast).getCastKind() == clang::CK_LValueToRValue ? Use::read : Use::escape;
    }
    if (const clang::BinaryOperator* binary = llvm::dyn_cast<clang::BinaryOperator>(parent)) {
        if ((*binary).isAssignmentOp() && (*binary).getLHS() == child) {
            if ((*binary).isCompoundAssignmentOp()) {
                return Use::update;
            }
            constant_write = constant_expression((*binary).getRHS(), context_);
            return Use::write;
        }
        return Use::escape;
    }
    if (const clang::UnaryOperator* unary = llvm::dyn_cast<clang::UnaryOperator>(parent)) {
        if ((*unary).isIncrementDecrementOp()) {
            return Use::update;
        }
        if ((*unary).getOpcode() == clang::UO_AddrOf) {
            const std::pair<const clang::Stmt*, const clang::Expr*> above = meaningful_parent(*parents_, unary);
            if (above.first != nullptr
                && (llvm::isa<clang::CallExpr>(above.first) || llvm::isa<clang::CXXConstructExpr>(above.first))) {
                const clang::Expr& call = *llvm::cast<clang::Expr>(above.first);
                const std::vector<const clang::Expr*> arguments = arguments_of(call);
                for (unsigned index = 0U; index < arguments.size(); ++index) {
                    if (arguments[index] != above.second) {
                        continue;
                    }
                    const clang::ParmVarDecl* parameter = parameter_for(call, index);
                    if (parameter != nullptr && writable_pointer((*parameter).getType())) {
                        return Use::out_argument;
                    }
                }
            }
        }
        return Use::escape;
    }
    if (llvm::isa<clang::CallExpr>(parent) || llvm::isa<clang::CXXConstructExpr>(parent)) {
        return argument_use(*llvm::cast<clang::Expr>(parent), *child);
    }
    if (llvm::isa<clang::UnaryExprOrTypeTraitExpr>(parent) || llvm::isa<clang::CXXTypeidExpr>(parent)
        || llvm::isa<clang::CXXNoexceptExpr>(parent)) {
        return Use::none;
    }
    return Use::escape;
}

// How a mention of a buffer uses it: an element access (classified as a
// scalar), a std::array fill or size, or an escape (decayed, passed on,
// copied, iterated).
Use FunctionAnalysis::buffer_use(const clang::DeclRefExpr& reference, const bool standard) const {
    const std::pair<const clang::Stmt*, const clang::Expr*> found = meaningful_parent(*parents_, &reference);
    const clang::Stmt* parent = found.first;
    bool constant_write = false;
    if (parent == nullptr) {
        return Use::none;
    }
    if (standard) {
        if (const clang::CXXOperatorCallExpr* call = llvm::dyn_cast<clang::CXXOperatorCallExpr>(parent)) {
            if ((*call).getOperator() == clang::OO_Subscript && (*call).getNumArgs() == 2U
                && (*call).getArg(0U) == found.second) {
                const Use element = classify(*call, constant_write);
                return element == Use::out_argument ? Use::escape : element;
            }
            return Use::escape;
        }
        if (const clang::MemberExpr* member = llvm::dyn_cast<clang::MemberExpr>(parent)) {
            // getNameAsString: an operator's name is not an identifier.
            const std::string name = (*(*member).getMemberDecl()).getNameAsString();
            if (name == "fill" || name == "size" || name == "max_size" || name == "empty") {
                return name == "fill" ? Use::write : Use::read;
            }
        }
        return Use::escape;
    }
    const clang::ImplicitCastExpr* decay = llvm::dyn_cast<clang::ImplicitCastExpr>(parent);
    if (decay == nullptr || (*decay).getCastKind() != clang::CK_ArrayToPointerDecay) {
        return Use::escape;
    }
    const std::pair<const clang::Stmt*, const clang::Expr*> above = meaningful_parent(*parents_, decay);
    const clang::ArraySubscriptExpr* subscript = llvm::dyn_cast_or_null<clang::ArraySubscriptExpr>(above.first);
    if (subscript == nullptr || (*subscript).getBase() != above.second) {
        return Use::escape;
    }
    const Use element = classify(*subscript, constant_write);
    return element == Use::out_argument ? Use::escape : element;
}

// How a summary's `T* p` parameter is used: dereferenced (classified as the
// scalar it points to), tested against null, or escaped.
Use FunctionAnalysis::pointer_parameter_use(const clang::DeclRefExpr& reference) const {
    const std::pair<const clang::Stmt*, const clang::Expr*> found = meaningful_parent(*parents_, &reference);
    const clang::ImplicitCastExpr* load = llvm::dyn_cast_or_null<clang::ImplicitCastExpr>(found.first);
    if (load == nullptr || (*load).getCastKind() != clang::CK_LValueToRValue) {
        return found.first == nullptr ? Use::none : Use::escape;
    }
    const std::pair<const clang::Stmt*, const clang::Expr*> above = meaningful_parent(*parents_, load);
    const clang::Stmt* parent = above.first;
    bool constant_write = false;
    if (const clang::UnaryOperator* unary = llvm::dyn_cast_or_null<clang::UnaryOperator>(parent)) {
        if ((*unary).getOpcode() == clang::UO_Deref) {
            const Use target = classify(*unary, constant_write);
            return target == Use::out_argument ? Use::escape : target;
        }
        if ((*unary).getOpcode() == clang::UO_LNot) {
            return Use::read;
        }
        return Use::escape;
    }
    if (const clang::BinaryOperator* binary = llvm::dyn_cast_or_null<clang::BinaryOperator>(parent)) {
        return (*binary).isEqualityOp() ? Use::read : Use::escape;
    }
    if (const clang::ImplicitCastExpr* cast = llvm::dyn_cast_or_null<clang::ImplicitCastExpr>(parent)) {
        return (*cast).getCastKind() == clang::CK_PointerToBoolean ? Use::read : Use::escape;
    }
    return Use::escape;
}

void FunctionAnalysis::collect_uses(const Collector& collector) {
    for (const clang::LambdaExpr* lambda : collector.lambdas) {
        for (const clang::LambdaCapture& capture : (*lambda).captures()) {
            if (!capture.capturesVariable()) {
                continue;
            }
            const clang::VarDecl* captured = llvm::dyn_cast_or_null<clang::VarDecl>(capture.getCapturedVar());
            if (captured != nullptr) {
                variable_uses_[captured].escaped = true;
            }
        }
    }
    for (const clang::DeclRefExpr* reference : collector.references) {
        const clang::VarDecl* variable = llvm::dyn_cast<clang::VarDecl>((*reference).getDecl());
        if (variable == nullptr || !(*variable).hasLocalStorage()) {
            continue;
        }
        VariableUse& use = variable_uses_[variable];
        const clang::QualType type = (*variable).getType();
        clang::QualType element;
        std::uint64_t extent = 0U;
        Use kind = Use::escape;
        bool constant_write = false;
        if (context_.getAsConstantArrayType(type) != nullptr) {
            kind = buffer_use(*reference, false);
        } else if (standard_array(type, element, extent)) {
            kind = buffer_use(*reference, true);
        } else if (llvm::isa<clang::ParmVarDecl>(variable) && writable_pointer(type)
                   && traced_scalar((*type).getPointeeType())) {
            kind = pointer_parameter_use(*reference);
        } else {
            kind = classify(*reference, constant_write);
        }
        switch (kind) {
        case Use::none:
        case Use::read:
            break;
        case Use::write:
            ++use.assignments;
            use.constant_assignments = use.constant_assignments && constant_write;
            break;
        case Use::update:
            use.updated = true;
            break;
        case Use::out_argument:
            use.out_argument = true;
            break;
        case Use::escape:
            use.escaped = true;
            break;
        }
    }
    for (const clang::MemberExpr* member : collector.members) {
        const clang::FieldDecl* field = llvm::dyn_cast<clang::FieldDecl>((*member).getMemberDecl());
        if (field == nullptr) {
            continue;
        }
        if (has_struct_size((*field).getParent())) {
            abi_relevant_ = true;
        }
        if (!is_this((*member).getBase()) || member_class_ == nullptr
            || (*field).getParent() != member_class_) {
            continue;
        }
        bool constant_write = false;
        const Use kind = classify(*member, constant_write);
        VariableUse& use = member_uses_[field];
        switch (kind) {
        case Use::none:
        case Use::read:
            break;
        case Use::write:
            ++use.assignments;
            use.constant_assignments = use.constant_assignments && constant_write;
            break;
        case Use::update:
            use.updated = true;
            break;
        case Use::out_argument:
            use.out_argument = true;
            break;
        case Use::escape:
            use.escaped = true;
            break;
        }
    }
}

std::uint32_t FunctionAnalysis::add_slot(const Slot& slot) {
    const std::uint32_t identifier = static_cast<std::uint32_t>(slots_.size());
    slots_.push_back(slot);
    slot_by_declaration_[slot.declaration] = identifier;
    return identifier;
}

void FunctionAnalysis::choose_locals() {
    for (const std::pair<const clang::VarDecl* const, VariableUse>& entry : variable_uses_) {
        const clang::VarDecl& variable = *entry.first;
        const VariableUse& use = entry.second;
        if (llvm::isa<clang::ParmVarDecl>(&variable) || !(*variable.getDeclContext()).isFunctionOrMethod()
            || variable.isStaticLocal() || variable.isExceptionVariable() || variable.isImplicit()) {
            continue;
        }
        const clang::QualType type = variable.getType();
        clang::QualType element;
        std::uint64_t extent = 0U;
        const clang::ConstantArrayType* array = context_.getAsConstantArrayType(type);
        const bool standard = standard_array(type, element, extent);
        if (array != nullptr) {
            element = (*array).getElementType();
            extent = (*array).getZExtSize();
        }
        if (array != nullptr || standard) {
            if (!traced_scalar(element)) {
                continue;
            }
            if (use.escaped || use.out_argument) {
                count("buffers-escaped", 1U);
                continue;
            }
            Slot slot;
            slot.kind = SlotKind::buffer;
            slot.declaration = &variable;
            slot.standard_array = standard;
            slot.extent = extent;
            static_cast<void>(add_slot(slot));
            count("buffers-traced", 1U);
            continue;
        }
        if (!traced_scalar(type)) {
            if ((*type).isRecordType()) {
                count("locals-class-type", 1U);
            }
            continue;
        }
        const clang::Expr* initial = variable.getInit();
        const bool placeholder = initial != nullptr && zero_like(initial, context_);
        if (initial != nullptr && !placeholder) {
            count("locals-computed", 1U);
            continue;
        }
        if (use.escaped) {
            count("locals-escaped", 1U);
            continue;
        }
        if (placeholder) {
            if (use.updated) {
                count("locals-accumulator", 1U);
                continue;
            }
            if (use.assignments == 0U && !use.out_argument) {
                count("locals-never-written", 1U);
                continue;
            }
            if (use.constant_assignments && !use.out_argument) {
                count("locals-state", 1U);
                continue;
            }
        }
        Slot slot;
        slot.kind = SlotKind::local;
        slot.declaration = &variable;
        slot.pointer = (*type).isPointerType();
        slot.placeholder = initial != nullptr ? source_text((*initial).getSourceRange(), context_) : "";
        if (slot.placeholder.empty() && initial != nullptr) {
            slot.placeholder = "{}";
        }
        static_cast<void>(add_slot(slot));
        count("locals-traced", 1U);
    }
}

void FunctionAnalysis::choose_members() {
    if (member_class_ == nullptr) {
        return;
    }
    for (const clang::FieldDecl* field : (*member_class_).fields()) {
        const clang::QualType type = (*field).getType();
        if (!traced_scalar(type) || type.isConstQualified() || (*field).isAnonymousStructOrUnion()
            || (*field).isUnnamedBitField()) {
            continue;
        }
        const std::map<const clang::FieldDecl*, VariableUse>::const_iterator found = member_uses_.find(field);
        const bool escaped = found != member_uses_.end() && (*found).second.escaped;
        if (escaped && reporting_) {
            count("members-escaped", 1U);
            continue;
        }
        Slot slot;
        slot.kind = SlotKind::member;
        slot.declaration = field;
        slot.pointer = (*type).isPointerType();
        slot.constant_writes = found == member_uses_.end() || (*found).second.constant_assignments;
        if ((*field).hasInClassInitializer() && (*field).getInClassInitializer() != nullptr) {
            slot.placeholder = source_text((*(*field).getInClassInitializer()).getSourceRange(), context_);
        }
        const std::uint32_t identifier = add_slot(slot);
        if (escaped) {
            escaped_parameters_.insert(identifier);
        }
        count("members-traced", 1U);
    }
}

void FunctionAnalysis::choose_parameters() {
    for (const clang::ParmVarDecl* parameter : function_.parameters()) {
        const clang::QualType type = (*parameter).getType();
        const bool reference = writable_reference(type) && traced_scalar((*type).getPointeeType());
        const bool pointer = writable_pointer(type) && traced_scalar((*type).getPointeeType());
        if (!reference && !pointer) {
            continue;
        }
        Slot slot;
        slot.kind = SlotKind::parameter;
        slot.declaration = parameter;
        slot.through_pointer = pointer;
        const std::uint32_t identifier = add_slot(slot);
        const std::map<const clang::VarDecl*, VariableUse>::const_iterator found = variable_uses_.find(parameter);
        if (found != variable_uses_.end() && (*found).second.escaped) {
            escaped_parameters_.insert(identifier);
        }
        if (pointer) {
            nonnull_parameters_.insert(parameter);
        }
    }
}

// `for (i = 0; i < N; ++i) buffer[i] = ...;` with N the buffer's extent, the
// assignment a statement of the body itself, and a body that neither leaves
// early nor reads the buffer: the loop writes every element.
void FunctionAnalysis::find_fill_loops(const Collector& collector) {
    for (const clang::ForStmt* loop : collector.loops) {
        const clang::DeclStmt* initial = llvm::dyn_cast_or_null<clang::DeclStmt>((*loop).getInit());
        if (initial == nullptr || !(*initial).isSingleDecl()) {
            continue;
        }
        const clang::VarDecl* counter = llvm::dyn_cast<clang::VarDecl>((*initial).getSingleDecl());
        std::int64_t start = -1;
        if (counter == nullptr || !integer_constant((*counter).getInit(), context_, start) || start != 0) {
            continue;
        }
        const clang::BinaryOperator* condition = llvm::dyn_cast_or_null<clang::BinaryOperator>((*loop).getCond());
        std::int64_t bound = 0;
        if (condition == nullptr || (*condition).getOpcode() != clang::BO_LT
            || variable_of((*condition).getLHS()) != counter
            || !integer_constant((*condition).getRHS(), context_, bound)) {
            continue;
        }
        const clang::UnaryOperator* step = llvm::dyn_cast_or_null<clang::UnaryOperator>((*loop).getInc());
        if (step == nullptr || !(*step).isIncrementOp() || variable_of((*step).getSubExpr()) != counter) {
            continue;
        }
        std::vector<const clang::Stmt*> statements;
        const clang::Stmt* body = (*loop).getBody();
        if (const clang::CompoundStmt* block = llvm::dyn_cast_or_null<clang::CompoundStmt>(body)) {
            for (const clang::Stmt* statement : (*block).body()) {
                statements.push_back(statement);
            }
        } else if (body != nullptr) {
            statements.push_back(body);
        }
        for (const clang::Stmt* statement : statements) {
            const clang::BinaryOperator* assignment = llvm::dyn_cast<clang::BinaryOperator>(statement);
            if (assignment == nullptr || (*assignment).getOpcode() != clang::BO_Assign) {
                continue;
            }
            const clang::Expr* target = strip((*assignment).getLHS());
            const clang::Expr* base = nullptr;
            const clang::Expr* index = nullptr;
            if (const clang::ArraySubscriptExpr* subscript = llvm::dyn_cast<clang::ArraySubscriptExpr>(target)) {
                base = (*subscript).getBase();
                index = (*subscript).getIdx();
            } else if (const clang::CXXOperatorCallExpr* call = llvm::dyn_cast<clang::CXXOperatorCallExpr>(target)) {
                if ((*call).getOperator() == clang::OO_Subscript && (*call).getNumArgs() == 2U) {
                    base = (*call).getArg(0U);
                    index = (*call).getArg(1U);
                }
            }
            const clang::VarDecl* buffer = variable_of(base);
            if (buffer == nullptr || variable_of(index) != counter) {
                continue;
            }
            const std::map<const clang::ValueDecl*, std::uint32_t>::const_iterator found =
                slot_by_declaration_.find(buffer);
            if (found == slot_by_declaration_.end() || slots_[(*found).second].kind != SlotKind::buffer
                || slots_[(*found).second].extent != static_cast<std::uint64_t>(bound)) {
                continue;
            }
            FillBodyCheck check(*buffer);
            check.TraverseStmt(const_cast<clang::Stmt*>(body));
            if (check.leaves || check.mentions != 1U) {
                continue;
            }
            fill_loops_[counter].push_back((*found).second);
        }
    }
}

State FunctionAnalysis::initial_state() const {
    State state;
    state.reachable = true;
    for (std::uint32_t identifier = 0U; identifier < slots_.size(); ++identifier) {
        const Slot& slot = slots_[identifier];
        if (slot.kind == SlotKind::member) {
            Fact fact;
            fact.origin = reporting_ ? Origin::unwritten : Origin::incoming;
            state.facts[identifier].push_back(fact);
        } else if (slot.kind == SlotKind::parameter) {
            Fact fact;
            fact.origin = Origin::incoming;
            state.facts[identifier].push_back(fact);
        }
    }
    return state;
}

Fact FunctionAnalysis::initial_fact(const clang::VarDecl& variable, const Slot& slot) const {
    Fact fact;
    const clang::Expr* initial = variable.getInit();
    if (slot.kind != SlotKind::buffer) {
        fact.origin = initial == nullptr ? Origin::unwritten : Origin::placeholder;
        return fact;
    }
    if (initial == nullptr) {
        fact.origin = Origin::unwritten;
        return fact;
    }
    const clang::Expr* inner = (*initial).IgnoreParenImpCasts();
    if (llvm::isa<clang::StringLiteral>(inner)) {
        fact.origin = Origin::written;
        return fact;
    }
    if (const clang::CXXConstructExpr* construction = llvm::dyn_cast<clang::CXXConstructExpr>(inner)) {
        fact.origin = (*construction).requiresZeroInitialization() ? Origin::placeholder : Origin::unwritten;
        return fact;
    }
    const clang::InitListExpr* list = llvm::dyn_cast<clang::InitListExpr>(inner);
    // std::array's semantic form holds the member array's list inside.
    if (list != nullptr && slot.standard_array && (*list).getNumInits() == 1U) {
        const clang::InitListExpr* inside =
            llvm::dyn_cast<clang::InitListExpr>((*(*list).getInit(0U)).IgnoreParenImpCasts());
        if (inside != nullptr) {
            list = inside;
        }
    }
    if (list == nullptr) {
        fact.origin = Origin::written;
        return fact;
    }
    std::uint64_t explicit_count = 0U;
    for (unsigned index = 0U; index < (*list).getNumInits(); ++index) {
        if (!llvm::isa<clang::ImplicitValueInitExpr>((*(*list).getInit(index)).IgnoreParenImpCasts())) {
            explicit_count = static_cast<std::uint64_t>(index) + 1U;
        }
    }
    if (explicit_count >= slot.extent) {
        fact.origin = Origin::written;
        return fact;
    }
    fact.origin = Origin::placeholder;
    for (std::uint64_t index = 0U; index < explicit_count && index < element_bits; ++index) {
        fact.elements |= std::uint64_t{1} << index;
    }
    return fact;
}

// ---------------------------------------------------------------------------
// Slots and atoms

const clang::VarDecl* FunctionAnalysis::variable_of(const clang::Expr* expression) const {
    if (expression == nullptr) {
        return nullptr;
    }
    const clang::DeclRefExpr* reference = llvm::dyn_cast<clang::DeclRefExpr>((*expression).IgnoreParenImpCasts());
    if (reference == nullptr) {
        return nullptr;
    }
    return llvm::dyn_cast<clang::VarDecl>((*reference).getDecl());
}

std::optional<std::uint32_t> FunctionAnalysis::slot_of(const clang::Expr* expression) const {
    const clang::Expr* inner = strip(expression);
    if (inner == nullptr) {
        return std::nullopt;
    }
    const clang::ValueDecl* declaration = nullptr;
    bool through_pointer = false;
    if (const clang::DeclRefExpr* reference = llvm::dyn_cast<clang::DeclRefExpr>(inner)) {
        declaration = (*reference).getDecl();
    } else if (const clang::UnaryOperator* unary = llvm::dyn_cast<clang::UnaryOperator>(inner)) {
        if ((*unary).getOpcode() == clang::UO_Deref) {
            declaration = variable_of((*unary).getSubExpr());
            through_pointer = true;
        }
    } else if (const clang::MemberExpr* member = llvm::dyn_cast<clang::MemberExpr>(inner)) {
        if (is_this((*member).getBase())) {
            declaration = llvm::dyn_cast<clang::FieldDecl>((*member).getMemberDecl());
        }
    }
    if (declaration == nullptr) {
        return std::nullopt;
    }
    const std::map<const clang::ValueDecl*, std::uint32_t>::const_iterator found =
        slot_by_declaration_.find(declaration);
    if (found == slot_by_declaration_.end()) {
        return std::nullopt;
    }
    const Slot& slot = slots_[(*found).second];
    if (slot.kind == SlotKind::buffer || slot.through_pointer != through_pointer) {
        return std::nullopt;
    }
    return (*found).second;
}

bool FunctionAnalysis::element_of(const clang::Expr* expression, std::uint32_t& slot,
                                  std::optional<std::uint64_t>& index) const {
    const clang::Expr* inner = strip(expression);
    const clang::Expr* base = nullptr;
    const clang::Expr* position = nullptr;
    if (const clang::ArraySubscriptExpr* subscript = llvm::dyn_cast_or_null<clang::ArraySubscriptExpr>(inner)) {
        base = (*subscript).getBase();
        position = (*subscript).getIdx();
    } else if (const clang::CXXOperatorCallExpr* call = llvm::dyn_cast_or_null<clang::CXXOperatorCallExpr>(inner)) {
        if ((*call).getOperator() == clang::OO_Subscript && (*call).getNumArgs() == 2U) {
            base = (*call).getArg(0U);
            position = (*call).getArg(1U);
        }
    }
    const clang::VarDecl* buffer = variable_of(base);
    if (buffer == nullptr) {
        return false;
    }
    const std::map<const clang::ValueDecl*, std::uint32_t>::const_iterator found = slot_by_declaration_.find(buffer);
    if (found == slot_by_declaration_.end() || slots_[(*found).second].kind != SlotKind::buffer) {
        return false;
    }
    slot = (*found).second;
    std::int64_t constant = 0;
    index = std::nullopt;
    if (integer_constant(position, context_, constant) && constant >= 0) {
        index = static_cast<std::uint64_t>(constant);
    }
    return true;
}

bool FunctionAnalysis::atom_eligible(const clang::VarDecl& variable) const {
    if (!variable.hasLocalStorage() || (*variable.getType()).isReferenceType()
        || variable.getType().isVolatileQualified()) {
        return false;
    }
    const std::map<const clang::VarDecl*, VariableUse>::const_iterator found = variable_uses_.find(&variable);
    const bool result = found == variable_uses_.end() || !(*found).second.escaped;
    return result;
}

std::string FunctionAnalysis::term(const clang::Expr* expression, std::vector<const clang::VarDecl*>& variables) const {
    const clang::Expr* inner = (*expression).IgnoreParenImpCasts();
    if (const clang::DeclRefExpr* reference = llvm::dyn_cast<clang::DeclRefExpr>(inner)) {
        const clang::VarDecl* variable = llvm::dyn_cast<clang::VarDecl>((*reference).getDecl());
        if (variable != nullptr && atom_eligible(*variable)) {
            variables.push_back(variable);
            return "v" + address_text(variable);
        }
        if (llvm::isa<clang::EnumConstantDecl>((*reference).getDecl())) {
            std::int64_t value = 0;
            if (integer_constant(inner, context_, value)) {
                return "k" + std::to_string(value);
            }
        }
        return "";
    }
    if ((*inner).isValueDependent() || (*inner).isTypeDependent()) {
        return "";
    }
    if ((*inner).isNullPointerConstant(context_, clang::Expr::NPC_ValueDependentIsNotNull)
        != clang::Expr::NPCK_NotNull) {
        return "k0";
    }
    std::int64_t value = 0;
    if (integer_constant(inner, context_, value)) {
        return "k" + std::to_string(value);
    }
    return "";
}

// `condition` without negations and comparisons with zero or null: the
// expression left, and the truth it must have for the condition to hold.
const clang::Expr* FunctionAnalysis::strip_test(const clang::Expr* condition, bool& when_true) const {
    when_true = true;
    const clang::Expr* inner = (*condition).IgnoreParenImpCasts();
    for (unsigned step = 0U; step < 8U; ++step) {
        if (const clang::UnaryOperator* unary = llvm::dyn_cast<clang::UnaryOperator>(inner)) {
            if ((*unary).getOpcode() == clang::UO_LNot) {
                inner = (*(*unary).getSubExpr()).IgnoreParenImpCasts();
                when_true = !when_true;
                continue;
            }
        }
        if (const clang::BinaryOperator* binary = llvm::dyn_cast<clang::BinaryOperator>(inner)) {
            if ((*binary).isEqualityOp()) {
                std::vector<const clang::VarDecl*> ignored;
                const bool zero_right = term((*binary).getRHS(), ignored) == "k0";
                const bool zero_left = !zero_right && term((*binary).getLHS(), ignored) == "k0";
                if (zero_right || zero_left) {
                    inner = (*(zero_right ? (*binary).getLHS() : (*binary).getRHS())).IgnoreParenImpCasts();
                    if ((*binary).getOpcode() == clang::BO_EQ) {
                        when_true = !when_true;
                    }
                    continue;
                }
            }
        }
        break;
    }
    return inner;
}

std::uint32_t FunctionAnalysis::intern(const std::string& key, const std::vector<const clang::VarDecl*>& variables) {
    const std::map<std::string, std::uint32_t>::const_iterator found = atom_ids_.find(key);
    if (found != atom_ids_.end()) {
        return (*found).second;
    }
    const std::uint32_t atom = static_cast<std::uint32_t>(atom_ids_.size());
    atom_ids_[key] = atom;
    for (const clang::VarDecl* variable : variables) {
        atoms_of_variable_[variable].push_back(atom);
    }
    return atom;
}

std::uint32_t FunctionAnalysis::call_atom(const clang::Expr& call) {
    const std::map<const clang::Stmt*, std::uint32_t>::const_iterator found = call_atoms_.find(&call);
    if (found != call_atoms_.end()) {
        return (*found).second;
    }
    const std::vector<const clang::VarDecl*> none;
    const std::uint32_t atom = intern("c" + address_text(&call), none);
    call_atoms_[&call] = atom;
    return atom;
}

bool FunctionAnalysis::atom_of(const clang::Expr* condition, std::uint32_t& atom, bool& when_true) {
    const clang::Expr* inner = strip_test(condition, when_true);
    const std::map<const clang::Stmt*, std::uint32_t>::const_iterator call = call_atoms_.find(inner);
    if (call != call_atoms_.end()) {
        atom = (*call).second;
        return true;
    }
    if (const clang::DeclRefExpr* reference = llvm::dyn_cast<clang::DeclRefExpr>(inner)) {
        const clang::VarDecl* variable = llvm::dyn_cast<clang::VarDecl>((*reference).getDecl());
        const std::map<const clang::VarDecl*, std::uint32_t>::const_iterator alias =
            variable == nullptr ? atom_aliases_.end() : atom_aliases_.find(variable);
        if (alias != atom_aliases_.end()) {
            atom = (*alias).second;
            return true;
        }
    }
    std::vector<const clang::VarDecl*> variables;
    std::string key;
    const clang::BinaryOperator* comparison = llvm::dyn_cast<clang::BinaryOperator>(inner);
    if (comparison != nullptr && (*comparison).isComparisonOp()) {
        const std::string left = term((*comparison).getLHS(), variables);
        const std::string right = term((*comparison).getRHS(), variables);
        if (left.empty() || right.empty() || variables.empty()) {
            return false;
        }
        std::string relation;
        bool flip = false;
        switch ((*comparison).getOpcode()) {
        case clang::BO_EQ:
            relation = "eq";
            break;
        case clang::BO_NE:
            relation = "eq";
            flip = true;
            break;
        case clang::BO_LT:
            relation = "lt";
            break;
        case clang::BO_GE:
            relation = "lt";
            flip = true;
            break;
        case clang::BO_GT:
            relation = "gt";
            break;
        case clang::BO_LE:
            relation = "gt";
            flip = true;
            break;
        default:
            return false;
        }
        if (flip) {
            when_true = !when_true;
        }
        key = relation + ":" + left + ":" + right;
    } else {
        const std::string single = term(inner, variables);
        if (single.empty() || variables.empty()) {
            return false;
        }
        key = "t:" + single;
    }
    atom = intern(key, variables);
    return true;
}

void FunctionAnalysis::remove_atom(const std::uint32_t atom, State& state) {
    for (std::pair<const std::uint32_t, Facts>& entry : state.facts) {
        bool changed = false;
        for (Fact& fact : entry.second) {
            const std::size_t before = fact.guard.size();
            std::vector<Literal> kept;
            for (const Literal& literal : fact.guard) {
                if (literal.atom != atom) {
                    kept.push_back(literal);
                }
            }
            fact.guard = kept;
            changed = changed || fact.guard.size() != before;
        }
        if (changed) {
            normalise(entry.second, collapsed_);
        }
    }
}

void FunctionAnalysis::kill_variable(const clang::VarDecl* variable, State& state) {
    if (variable == nullptr) {
        return;
    }
    const std::map<const clang::VarDecl*, std::vector<std::uint32_t>>::const_iterator found =
        atoms_of_variable_.find(variable);
    if (found == atoms_of_variable_.end()) {
        return;
    }
    for (const std::uint32_t atom : (*found).second) {
        remove_atom(atom, state);
    }
}

bool FunctionAnalysis::add_literal_everywhere(State& state, const Literal literal) {
    for (std::pair<const std::uint32_t, Facts>& entry : state.facts) {
        if (entry.second.empty()) {
            continue;
        }
        Facts kept;
        for (const Fact& fact : entry.second) {
            Fact extended = fact;
            if (add_literal(extended, literal)) {
                kept.push_back(extended);
            }
        }
        if (kept.empty()) {
            return false;
        }
        normalise(kept, collapsed_);
        entry.second = kept;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Dataflow

bool FunctionAnalysis::ends_abnormally(const clang::CFGBlock& block) {
    const clang::Stmt* terminator = block.getTerminatorStmt();
    const bool result = block.hasNoReturnElement()
                        || (terminator != nullptr && llvm::isa<clang::CXXThrowExpr>(terminator));
    return result;
}

bool FunctionAnalysis::join_into(State& target, const State& incoming) {
    if (!incoming.reachable) {
        return false;
    }
    if (!target.reachable) {
        target = incoming;
        return true;
    }
    bool changed = false;
    for (const std::pair<const std::uint32_t, Facts>& entry : incoming.facts) {
        Facts& existing = target.facts[entry.first];
        Facts merged = existing;
        merged.insert(merged.end(), entry.second.begin(), entry.second.end());
        normalise(merged, collapsed_);
        if (merged != existing) {
            existing = merged;
            changed = true;
        }
    }
    std::map<const clang::ValueDecl*, std::uint64_t> bounds;
    for (const std::pair<const clang::ValueDecl* const, std::uint64_t>& entry : target.bounds) {
        const std::map<const clang::ValueDecl*, std::uint64_t>::const_iterator other =
            incoming.bounds.find(entry.first);
        if (other != incoming.bounds.end()) {
            bounds[entry.first] = std::min(entry.second, (*other).second);
        }
    }
    if (bounds != target.bounds) {
        target.bounds = bounds;
        changed = true;
    }
    return changed;
}

bool FunctionAnalysis::refine(const clang::CFGBlock& block, const unsigned edge, State& state) {
    if (block.succ_size() != 2U) {
        return true;
    }
    const clang::Expr* condition = block.getLastCondition();
    if (condition == nullptr) {
        return true;
    }
    const bool edge_true = edge == 0U;
    refine_bounds(condition, edge_true, state);
    bool when_true = true;
    const clang::Expr* tested = strip_test(condition, when_true);
    const bool non_null = edge_true == when_true;
    // A pointer tested on this edge: a placeholder (null) cannot reach the
    // non-null side; a summary's `T* p` out-parameter is taken as non-null.
    const std::optional<std::uint32_t> pointer = slot_of(tested);
    const std::map<std::uint32_t, Facts>::iterator pointer_facts =
        pointer && slots_[*pointer].pointer && non_null ? state.facts.find(*pointer) : state.facts.end();
    if (pointer_facts != state.facts.end()) {
        Facts kept;
        for (const Fact& fact : (*pointer_facts).second) {
            if (fact.origin != Origin::placeholder) {
                kept.push_back(fact);
            }
        }
        if (!(*pointer_facts).second.empty() && kept.empty()) {
            return false;
        }
        (*pointer_facts).second = kept;
    }
    const clang::ParmVarDecl* parameter = llvm::dyn_cast_or_null<clang::ParmVarDecl>(variable_of(tested));
    if (parameter != nullptr && nonnull_parameters_.count(parameter) != 0U && !non_null) {
        return false;
    }
    std::uint32_t atom = 0U;
    bool atom_true = true;
    if (!atom_of(condition, atom, atom_true)) {
        return true;
    }
    Literal literal;
    literal.atom = atom;
    literal.value = edge_true == atom_true;
    return add_literal_everywhere(state, literal);
}

bool FunctionAnalysis::fixpoint(std::vector<State>& entries) {
    const clang::CFG& cfg = *cfg_;
    const clang::CFGBlock& entry = cfg.getEntry();
    entries[entry.getBlockID()] = initial_state();
    std::deque<const clang::CFGBlock*> work;
    std::vector<bool> queued(cfg.getNumBlockIDs(), false);
    work.push_back(&entry);
    queued[entry.getBlockID()] = true;
    const std::size_t limit = static_cast<std::size_t>(cfg.getNumBlockIDs()) * visits_per_block + 64U;
    std::size_t visits = 0U;
    while (!work.empty()) {
        const clang::CFGBlock* block = work.front();
        work.pop_front();
        queued[(*block).getBlockID()] = false;
        ++visits;
        if (visits > limit) {
            return false;
        }
        State state = entries[(*block).getBlockID()];
        if (!state.reachable) {
            continue;
        }
        transfer(*block, state);
        unsigned edge = 0U;
        for (const clang::CFGBlock::AdjacentBlock& adjacent : (*block).succs()) {
            const unsigned this_edge = edge;
            ++edge;
            const clang::CFGBlock* successor = adjacent.getReachableBlock();
            if (successor == nullptr) {
                continue;
            }
            if (successor == &cfg.getExit() && ends_abnormally(*block)) {
                continue;
            }
            State edge_state = state;
            if (!refine(*block, this_edge, edge_state)) {
                continue;
            }
            if (join_into(entries[(*successor).getBlockID()], edge_state) && !queued[(*successor).getBlockID()]) {
                work.push_back(successor);
                queued[(*successor).getBlockID()] = true;
            }
        }
    }
    return true;
}

ReturnValue FunctionAnalysis::return_value(const clang::CFGBlock& block) const {
    if (block.empty()) {
        return ReturnValue::unknown;
    }
    const std::optional<clang::CFGStmt> last = (*block.rbegin()).getAs<clang::CFGStmt>();
    if (!last) {
        return ReturnValue::unknown;
    }
    const clang::ReturnStmt* statement = llvm::dyn_cast<clang::ReturnStmt>((*last).getStmt());
    if (statement == nullptr || (*statement).getRetValue() == nullptr) {
        return ReturnValue::unknown;
    }
    const clang::Expr* value = (*(*statement).getRetValue()).IgnoreParenImpCasts();
    if ((*value).isValueDependent() || (*value).HasSideEffects(context_)) {
        return ReturnValue::unknown;
    }
    bool truth = false;
    if (!(*value).EvaluateAsBooleanCondition(truth, context_)) {
        return ReturnValue::unknown;
    }
    return truth ? ReturnValue::truthy : ReturnValue::falsy;
}

void FunctionAnalysis::judge_blocks(const std::vector<State>& entries) {
    judging_ = true;
    const clang::CFG& cfg = *cfg_;
    for (const clang::CFGBlock* block : cfg) {
        State state = entries[(*block).getBlockID()];
        if (!state.reachable) {
            continue;
        }
        transfer(*block, state);
        if (!state.reachable || ends_abnormally(*block)) {
            continue;
        }
        for (const clang::CFGBlock::AdjacentBlock& adjacent : (*block).succs()) {
            if (adjacent.getReachableBlock() == &cfg.getExit()) {
                ExitRecord record;
                record.state = state;
                record.value = return_value(*block);
                exits_.push_back(record);
                break;
            }
        }
    }
    judging_ = false;
}

void FunctionAnalysis::transfer(const clang::CFGBlock& block, State& state) {
    for (const clang::CFGElement& element : block) {
        if (!state.reachable) {
            return;
        }
        const std::optional<clang::CFGStmt> statement = element.getAs<clang::CFGStmt>();
        if (statement) {
            transfer_statement(*(*statement).getStmt(), state);
            continue;
        }
        const std::optional<clang::CFGInitializer> initializer = element.getAs<clang::CFGInitializer>();
        if (initializer) {
            transfer_initializer(*(*initializer).getInitializer(), state);
        }
    }
}

void FunctionAnalysis::set_written(Facts& facts) {
    for (Fact& fact : facts) {
        fact.origin = Origin::written;
        fact.elements = 0U;
        fact.all_elements = false;
    }
    normalise(facts, collapsed_);
}

void FunctionAnalysis::declare(const clang::VarDecl& variable, State& state) {
    kill_variable(&variable, state);
    const std::map<const clang::ValueDecl*, std::uint32_t>::const_iterator found =
        slot_by_declaration_.find(&variable);
    if (found != slot_by_declaration_.end()) {
        Facts fresh;
        fresh.push_back(initial_fact(variable, slots_[(*found).second]));
        state.facts[(*found).second] = fresh;
    }
    const std::map<const clang::VarDecl*, std::vector<std::uint32_t>>::const_iterator fill =
        fill_loops_.find(&variable);
    if (fill != fill_loops_.end()) {
        for (const std::uint32_t buffer : (*fill).second) {
            for (Fact& fact : state.facts[buffer]) {
                fact.all_elements = true;
            }
            normalise(state.facts[buffer], collapsed_);
        }
    }
    // A local the program never writes again, initialised from an
    // out-parameter call or from a record's struct_size, stands for it.
    const std::map<const clang::VarDecl*, VariableUse>::const_iterator use = variable_uses_.find(&variable);
    const bool settled = use == variable_uses_.end()
                         || (!(*use).second.escaped && !(*use).second.updated && (*use).second.assignments == 0U
                             && !(*use).second.out_argument);
    const clang::Expr* initial = variable.getInit();
    if (!settled || initial == nullptr) {
        return;
    }
    const clang::Expr* inner = (*initial).IgnoreParenImpCasts();
    const std::map<const clang::Stmt*, std::uint32_t>::const_iterator call = call_atoms_.find(inner);
    if (call != call_atoms_.end()) {
        atom_aliases_[&variable] = (*call).second;
    }
    const clang::ValueDecl* record = struct_size_key(inner);
    if (record != nullptr) {
        bound_aliases_[&variable] = record;
    }
}

void FunctionAnalysis::transfer_initializer(const clang::CXXCtorInitializer& initializer, State& state) {
    if (!initializer.isMemberInitializer()) {
        return;
    }
    const std::map<const clang::ValueDecl*, std::uint32_t>::const_iterator found =
        slot_by_declaration_.find(initializer.getMember());
    if (found == slot_by_declaration_.end()) {
        return;
    }
    const clang::Expr* initial = initializer.getInit();
    if (const clang::CXXDefaultInitExpr* in_class = llvm::dyn_cast_or_null<clang::CXXDefaultInitExpr>(initial)) {
        initial = (*in_class).getExpr();
    }
    // Default-initialisation of a scalar writes nothing.
    if (initial == nullptr) {
        return;
    }
    if (const clang::CXXConstructExpr* construction = llvm::dyn_cast<clang::CXXConstructExpr>(initial)) {
        if ((*(*construction).getConstructor()).isTrivial() && !(*construction).requiresZeroInitialization()) {
            return;
        }
    }
    const Origin origin = zero_like(initial, context_) ? Origin::placeholder : Origin::written;
    Facts& facts = state.facts[(*found).second];
    for (Fact& fact : facts) {
        fact.origin = origin;
    }
    normalise(facts, collapsed_);
}

void FunctionAnalysis::write_lvalue(const clang::Expr& target, State& state) {
    const std::optional<std::uint32_t> slot = slot_of(&target);
    if (slot) {
        std::map<std::uint32_t, Facts>::iterator facts = state.facts.find(*slot);
        if (facts != state.facts.end()) {
            set_written((*facts).second);
        }
        return;
    }
    std::uint32_t buffer = 0U;
    std::optional<std::uint64_t> index;
    if (!element_of(&target, buffer, index)) {
        return;
    }
    if (!index || *index >= element_bits) {
        if (judging_) {
            count("buffer-variable-index", 1U);
        }
        return;
    }
    std::map<std::uint32_t, Facts>::iterator facts = state.facts.find(buffer);
    if (facts == state.facts.end()) {
        return;
    }
    for (Fact& fact : (*facts).second) {
        fact.elements |= std::uint64_t{1} << *index;
        if (slots_[buffer].extent <= element_bits && slots_[buffer].extent > 0U
            && fact.elements == (slots_[buffer].extent == element_bits
                                     ? ~std::uint64_t{0}
                                     : ((std::uint64_t{1} << slots_[buffer].extent) - 1U))) {
            fact.all_elements = true;
        }
    }
    normalise((*facts).second, collapsed_);
}

void FunctionAnalysis::judge_lvalue(const clang::Expr& target, State& state, const clang::SourceLocation location) {
    const std::optional<std::uint32_t> slot = slot_of(&target);
    if (slot) {
        // A pointer is judged where it is dereferenced; copying one on is
        // judged only when it may be indeterminate (no initialiser).
        bool indeterminate = false;
        const std::map<std::uint32_t, Facts>::const_iterator facts = state.facts.find(*slot);
        if (facts != state.facts.end()) {
            for (const Fact& fact : (*facts).second) {
                indeterminate = indeterminate || fact.origin == Origin::unwritten;
            }
        }
        if (!slots_[*slot].pointer || indeterminate) {
            judge_slot(*slot, state, location);
        }
        return;
    }
    std::uint32_t buffer = 0U;
    std::optional<std::uint64_t> index;
    if (element_of(&target, buffer, index)) {
        judge_element(buffer, index, state, location);
    }
}

void FunctionAnalysis::judge_dereference(const clang::Expr* pointer, State& state,
                                         const clang::SourceLocation location) {
    if (pointer == nullptr) {
        return;
    }
    const std::optional<std::uint32_t> slot = slot_of((*pointer).IgnoreParenImpCasts());
    if (slot && slots_[*slot].pointer) {
        judge_slot(*slot, state, location);
    }
}

void FunctionAnalysis::judge_slot(const std::uint32_t slot, const State& state, const clang::SourceLocation location) {
    if (!judging_) {
        return;
    }
    const std::map<std::uint32_t, Facts>::const_iterator found = state.facts.find(slot);
    if (found == state.facts.end() || (*found).second.empty()) {
        return;
    }
    bool unwritten = false;
    bool placeholder = false;
    bool written = false;
    bool incoming = false;
    for (const Fact& fact : (*found).second) {
        unwritten = unwritten || fact.origin == Origin::unwritten;
        placeholder = placeholder || fact.origin == Origin::placeholder;
        written = written || fact.origin == Origin::written;
        incoming = incoming || fact.origin == Origin::incoming;
    }
    if (!reporting_) {
        if (incoming) {
            read_before_write_.insert(slot);
        }
        return;
    }
    count("reads-judged", 1U);
    const Slot& traced = slots_[slot];
    const std::string name = (*traced.declaration).getNameAsString();
    if (traced.kind == SlotKind::member) {
        if (unwritten || (placeholder && written)) {
            report(location, "cond-init-member",
                   "member `" + name + "` is read here during construction, before every path reaching it has "
                   "written it: write it in the member initialiser list or give it a default member initialiser");
        }
        return;
    }
    if (unwritten) {
        report(location, "cond-init-local",
               "`" + name + "` is " + (traced.pointer ? "dereferenced" : "read") + " here, but a path reaching it "
               "has not written it (it has no initialiser): initialise it unconditionally, or carry the "
               "condition in an Optional or a state type");
        return;
    }
    if (!(placeholder && written)) {
        return;
    }
    if (out_slots_.count(slot) != 0U) {
        report(location, "cond-init-out",
               "`" + name + "` is " + (traced.pointer ? "dereferenced" : "read") + " here, but the call that writes "
               "it through an out-parameter writes it on some paths only, and this read's path does not test "
               "which: return the value as an Optional or a result, or read it only where the call's result "
               "says it was written");
        return;
    }
    report(location, "cond-init-local",
           "`" + name + "` is " + (traced.pointer ? "dereferenced" : "read") + " here, but on some paths reaching it "
           "it still holds its placeholder `" + traced.placeholder + "`: it is written under a condition this "
           "read's path does not establish; initialise it unconditionally, or carry the condition in an "
           "Optional or a state type");
}

void FunctionAnalysis::judge_element(const std::uint32_t slot, const std::optional<std::uint64_t> index,
                                     const State& state, const clang::SourceLocation location) {
    if (!judging_ || !reporting_) {
        return;
    }
    const std::map<std::uint32_t, Facts>::const_iterator found = state.facts.find(slot);
    if (found == state.facts.end() || (*found).second.empty()) {
        return;
    }
    bool unwritten = false;
    bool placeholder = false;
    bool written = false;
    for (const Fact& fact : (*found).second) {
        bool here = fact.all_elements || fact.origin == Origin::written;
        if (!here && index && *index < element_bits) {
            here = ((fact.elements >> *index) & 1U) != 0U;
        } else if (!here && !index && fact.elements != 0U) {
            // Some elements written, the index unknown: it may be one of them.
            written = true;
        }
        if (here) {
            written = true;
        } else if (fact.origin == Origin::placeholder) {
            placeholder = true;
        } else {
            unwritten = true;
        }
    }
    count("reads-judged", 1U);
    if (!index) {
        count("buffer-variable-index", 1U);
    }
    if (unwritten || (placeholder && written)) {
        const std::string name = (*slots_[slot].declaration).getNameAsString();
        report(location, "cond-init-buffer",
               "an element of `" + name + "` is read here that a path reaching it has not written (the buffer "
               "is filled in part" + std::string(index ? "" : ", and the index is not a constant") +
               "): fill it whole before reading, or read only the filled part through a span of it");
    }
}

void FunctionAnalysis::apply_effect(const std::uint32_t slot, const Effect effect, const std::uint32_t atom,
                                    State& state) {
    std::map<std::uint32_t, Facts>::iterator found = state.facts.find(slot);
    if (found == state.facts.end()) {
        return;
    }
    Facts& facts = (*found).second;
    Facts result;
    switch (effect) {
    case Effect::never:
        return;
    case Effect::always:
        set_written(facts);
        return;
    case Effect::when_true:
    case Effect::when_false: {
        const bool written_when = effect == Effect::when_true;
        for (const Fact& fact : facts) {
            Fact written = fact;
            written.origin = Origin::written;
            Literal yes;
            yes.atom = atom;
            yes.value = written_when;
            if (add_literal(written, yes)) {
                result.push_back(written);
            }
            Fact kept = fact;
            Literal no;
            no.atom = atom;
            no.value = !written_when;
            if (add_literal(kept, no)) {
                result.push_back(kept);
            }
        }
        break;
    }
    case Effect::sometimes:
        for (const Fact& fact : facts) {
            result.push_back(fact);
            Fact written = fact;
            written.origin = Origin::written;
            result.push_back(written);
        }
        break;
    }
    normalise(result, collapsed_);
    facts = result;
}

void FunctionAnalysis::transfer_call(const clang::Expr& call, State& state) {
    // std::array::fill writes every element.
    if (const clang::CXXMemberCallExpr* member = llvm::dyn_cast<clang::CXXMemberCallExpr>(&call)) {
        const clang::CXXMethodDecl* method = (*member).getMethodDecl();
        const clang::VarDecl* object = variable_of((*member).getImplicitObjectArgument());
        if (method != nullptr && object != nullptr && (*method).getNameAsString() == "fill") {
            const std::map<const clang::ValueDecl*, std::uint32_t>::const_iterator found =
                slot_by_declaration_.find(object);
            if (found != slot_by_declaration_.end() && slots_[(*found).second].kind == SlotKind::buffer) {
                for (Fact& fact : state.facts[(*found).second]) {
                    fact.all_elements = true;
                }
                normalise(state.facts[(*found).second], collapsed_);
            }
        }
    }
    const clang::FunctionDecl* callee = callee_of(call);
    const std::vector<const clang::Expr*> arguments = arguments_of(call);
    bool atom_fresh = false;
    std::uint32_t atom = 0U;
    for (unsigned index = 0U; index < arguments.size(); ++index) {
        const clang::ParmVarDecl* parameter = parameter_for(call, index);
        if (parameter == nullptr) {
            continue;
        }
        const clang::QualType type = (*parameter).getType();
        const clang::Expr* argument = strip(arguments[index]);
        const clang::Expr* target = nullptr;
        if (writable_reference(type)) {
            target = argument;
        } else if (writable_pointer(type)) {
            const clang::UnaryOperator* address = llvm::dyn_cast<clang::UnaryOperator>(argument);
            if (address != nullptr && (*address).getOpcode() == clang::UO_AddrOf) {
                target = strip((*address).getSubExpr());
            }
        } else if ((*type).isReferenceType()) {
            judge_lvalue(*argument, state, (*argument).getExprLoc());
            continue;
        }
        if (target == nullptr) {
            continue;
        }
        kill_variable(variable_of(target), state);
        const std::optional<std::uint32_t> slot = slot_of(target);
        if (!slot || slots_[*slot].kind == SlotKind::buffer) {
            continue;
        }
        if (!atom_fresh) {
            atom = call_atom(call);
            remove_atom(atom, state);
            atom_fresh = true;
        }
        const clang::CXXMethodDecl* method = llvm::dyn_cast_or_null<clang::CXXMethodDecl>(callee);
        const bool dynamic = method != nullptr && (*method).isVirtual() && !(*method).hasAttr<clang::FinalAttr>()
                             && !(*(*method).getParent()).hasAttr<clang::FinalAttr>();
        const Summary summary = dynamic ? Summary{} : unit_.summary_for(callee, depth_);
        if (judging_) {
            count(summary.known ? "out-arguments-summarised" : "out-arguments-unknown", 1U);
        }
        const unsigned position = (*parameter).getFunctionScopeIndex();
        if (summary.known && summary.parameter_reads.count(position) != 0U) {
            judge_slot(*slot, state, (*target).getExprLoc());
        }
        apply_effect(*slot, parameter_effect(summary, position), atom, state);
        out_slots_.insert(*slot);
    }
    transfer_member_call(call, state);
}

// A member function called on the object under construction (or under a
// summarised member function), or `this` handed to any call.
void FunctionAnalysis::transfer_member_call(const clang::Expr& call, State& state) {
    if (member_class_ == nullptr) {
        return;
    }
    const clang::FunctionDecl* method = nullptr;
    bool unknown = false;
    if (const clang::CXXMemberCallExpr* member = llvm::dyn_cast<clang::CXXMemberCallExpr>(&call)) {
        if (is_this((*member).getImplicitObjectArgument())) {
            method = (*member).getMethodDecl();
        }
    }
    for (const clang::Expr* argument : arguments_of(call)) {
        unknown = unknown || is_this(argument);
    }
    if (method == nullptr && !unknown) {
        return;
    }
    const Summary summary = unknown ? Summary{} : unit_.summary_for(method, depth_);
    if (judging_) {
        count(summary.known ? "member-calls-followed" : "member-calls-unknown", 1U);
    }
    const std::uint32_t atom = call_atom(call);
    remove_atom(atom, state);
    for (std::uint32_t slot = 0U; slot < slots_.size(); ++slot) {
        if (slots_[slot].kind != SlotKind::member) {
            continue;
        }
        const clang::FieldDecl* field = llvm::cast<clang::FieldDecl>(slots_[slot].declaration);
        Effect effect = Effect::sometimes;
        if (summary.known) {
            if (summary.member_reads.count(field) != 0U) {
                judge_slot(slot, state, call.getExprLoc());
            }
            const std::map<const clang::FieldDecl*, Effect>::const_iterator found = summary.members.find(field);
            effect = found == summary.members.end() ? Effect::never : (*found).second;
        }
        apply_effect(slot, effect, atom, state);
    }
}

void FunctionAnalysis::transfer_statement(const clang::Stmt& statement, State& state) {
    if (const clang::DeclStmt* declarations = llvm::dyn_cast<clang::DeclStmt>(&statement)) {
        for (const clang::Decl* declaration : (*declarations).decls()) {
            const clang::VarDecl* variable = llvm::dyn_cast<clang::VarDecl>(declaration);
            if (variable != nullptr) {
                declare(*variable, state);
            }
        }
        return;
    }
    if (const clang::BinaryOperator* binary = llvm::dyn_cast<clang::BinaryOperator>(&statement)) {
        if (!(*binary).isAssignmentOp()) {
            return;
        }
        const clang::Expr& target = *(*binary).getLHS();
        if ((*binary).isCompoundAssignmentOp()) {
            judge_lvalue(target, state, (*binary).getOperatorLoc());
        }
        write_lvalue(target, state);
        kill_variable(variable_of(&target), state);
        return;
    }
    if (const clang::UnaryOperator* unary = llvm::dyn_cast<clang::UnaryOperator>(&statement)) {
        const clang::Expr& operand = *(*unary).getSubExpr();
        if ((*unary).isIncrementDecrementOp()) {
            judge_lvalue(operand, state, (*unary).getOperatorLoc());
            write_lvalue(operand, state);
            kill_variable(variable_of(&operand), state);
        } else if ((*unary).getOpcode() == clang::UO_Deref) {
            judge_dereference(&operand, state, (*unary).getOperatorLoc());
        }
        return;
    }
    if (const clang::ImplicitCastExpr* cast = llvm::dyn_cast<clang::ImplicitCastExpr>(&statement)) {
        if ((*cast).getCastKind() == clang::CK_LValueToRValue) {
            judge_lvalue(*(*cast).getSubExpr(), state, (*cast).getExprLoc());
        }
        return;
    }
    if (const clang::MemberExpr* member = llvm::dyn_cast<clang::MemberExpr>(&statement)) {
        if ((*member).isArrow()) {
            judge_dereference((*member).getBase(), state, (*member).getOperatorLoc());
        }
        judge_abi(*member, state);
        return;
    }
    if (const clang::ArraySubscriptExpr* subscript = llvm::dyn_cast<clang::ArraySubscriptExpr>(&statement)) {
        judge_dereference((*subscript).getBase(), state, (*subscript).getExprLoc());
        return;
    }
    if (llvm::isa<clang::CallExpr>(&statement) || llvm::isa<clang::CXXConstructExpr>(&statement)) {
        transfer_call(*llvm::cast<clang::Expr>(&statement), state);
    }
}

// ---------------------------------------------------------------------------
// C ABI records (stage 5)

// The record a struct_size field belongs to: a pointer variable (`p->f`,
// `(*p).f`) or a member of this holding the record (`table_.f`).
const clang::ValueDecl* FunctionAnalysis::record_key(const clang::Expr* base, const bool arrow) const {
    if (base == nullptr) {
        return nullptr;
    }
    const clang::Expr* inner = (*base).IgnoreParenImpCasts();
    if (arrow) {
        const clang::VarDecl* variable = variable_of(inner);
        const bool pointer = variable != nullptr && (*(*variable).getType()).isPointerType();
        return pointer ? variable : nullptr;
    }
    if (const clang::UnaryOperator* unary = llvm::dyn_cast<clang::UnaryOperator>(inner)) {
        if ((*unary).getOpcode() == clang::UO_Deref) {
            const clang::VarDecl* variable = variable_of((*unary).getSubExpr());
            const bool pointer = variable != nullptr && (*(*variable).getType()).isPointerType();
            return pointer ? variable : nullptr;
        }
        return nullptr;
    }
    if (const clang::MemberExpr* member = llvm::dyn_cast<clang::MemberExpr>(inner)) {
        if (is_this((*member).getBase())) {
            return llvm::dyn_cast<clang::FieldDecl>((*member).getMemberDecl());
        }
    }
    return nullptr;
}

const clang::ValueDecl* FunctionAnalysis::struct_size_key(const clang::Expr* expression) const {
    if (expression == nullptr) {
        return nullptr;
    }
    const clang::Expr* inner = (*expression).IgnoreParenImpCasts();
    if (const clang::MemberExpr* member = llvm::dyn_cast<clang::MemberExpr>(inner)) {
        if ((*(*member).getMemberDecl()).getNameAsString() == "struct_size") {
            return record_key((*member).getBase(), (*member).isArrow());
        }
        return nullptr;
    }
    const clang::VarDecl* variable = variable_of(inner);
    if (variable == nullptr) {
        return nullptr;
    }
    const std::map<const clang::VarDecl*, const clang::ValueDecl*>::const_iterator found =
        bound_aliases_.find(variable);
    return found == bound_aliases_.end() ? nullptr : (*found).second;
}

void FunctionAnalysis::refine_bounds(const clang::Expr* condition, const bool edge_true, State& state) const {
    const clang::Expr* inner = (*condition).IgnoreParenImpCasts();
    bool holds = edge_true;
    while (const clang::UnaryOperator* unary = llvm::dyn_cast<clang::UnaryOperator>(inner)) {
        if ((*unary).getOpcode() != clang::UO_LNot) {
            return;
        }
        inner = (*(*unary).getSubExpr()).IgnoreParenImpCasts();
        holds = !holds;
    }
    const clang::BinaryOperator* comparison = llvm::dyn_cast<clang::BinaryOperator>(inner);
    if (comparison == nullptr || !(*comparison).isComparisonOp()) {
        return;
    }
    clang::BinaryOperatorKind relation = (*comparison).getOpcode();
    const clang::ValueDecl* record = struct_size_key((*comparison).getLHS());
    std::int64_t limit = 0;
    bool known = record != nullptr && integer_constant((*comparison).getRHS(), context_, limit);
    if (!known) {
        record = struct_size_key((*comparison).getRHS());
        known = record != nullptr && integer_constant((*comparison).getLHS(), context_, limit);
        // Mirrored, so that struct_size is on the left.
        if (relation == clang::BO_LT) {
            relation = clang::BO_GT;
        } else if (relation == clang::BO_GT) {
            relation = clang::BO_LT;
        } else if (relation == clang::BO_LE) {
            relation = clang::BO_GE;
        } else if (relation == clang::BO_GE) {
            relation = clang::BO_LE;
        }
    }
    if (!known || limit < 0) {
        return;
    }
    const std::uint64_t value = static_cast<std::uint64_t>(limit);
    std::uint64_t least = 0U;
    switch (relation) {
    case clang::BO_LT:
        least = holds ? 0U : value;
        break;
    case clang::BO_LE:
        least = holds ? 0U : value + 1U;
        break;
    case clang::BO_GT:
        least = holds ? value + 1U : 0U;
        break;
    case clang::BO_GE:
        least = holds ? value : 0U;
        break;
    case clang::BO_EQ:
        least = holds ? value : 0U;
        break;
    case clang::BO_NE:
        least = holds ? 0U : value;
        break;
    default:
        return;
    }
    if (least == 0U) {
        return;
    }
    std::uint64_t& bound = state.bounds[record];
    bound = std::max(bound, least);
}

void FunctionAnalysis::judge_abi(const clang::MemberExpr& member, const State& state) {
    if (!judging_ || !reporting_) {
        return;
    }
    const clang::FieldDecl* field = llvm::dyn_cast<clang::FieldDecl>(member.getMemberDecl());
    if (field == nullptr || (*field).getName() == "struct_size" || (*field).isBitField()) {
        return;
    }
    const clang::RecordDecl* record = (*field).getParent();
    if (!has_struct_size(record) || (*record).isDependentType() || !(*record).isCompleteDefinition()) {
        return;
    }
    const clang::ValueDecl* key = record_key(member.getBase(), member.isArrow());
    if (key == nullptr) {
        return;
    }
    const std::uint64_t start = context_.getFieldOffset(field) / 8U;
    const std::uint64_t size =
        static_cast<std::uint64_t>(context_.getTypeSizeInChars((*field).getType()).getQuantity());
    const std::uint64_t end = start + size;
    const std::map<const clang::ValueDecl*, std::uint64_t>::const_iterator found = state.bounds.find(key);
    const std::uint64_t bound = found == state.bounds.end() ? 0U : (*found).second;
    count("abi-accesses", 1U);
    if (end <= bound) {
        return;
    }
    report(member.getMemberLoc(), "cond-init-abi",
           "`" + (*field).getNameAsString() + "` (bytes " + std::to_string(start) + " to " + std::to_string(end) +
           " of `" + (*record).getNameAsString() + "`) is accessed here, but on this path struct_size is known "
           "only to be at least " + std::to_string(bound) + ": compare struct_size with the field's end first");
}

// ---------------------------------------------------------------------------
// Constructors (stage 2)

void FunctionAnalysis::check_constructor_exits() {
    if (exits_.empty()) {
        return;
    }
    judging_ = true;
    const bool implicit = (*constructor_).isImplicit() || (*constructor_).isDefaulted();
    for (std::uint32_t slot = 0U; slot < slots_.size(); ++slot) {
        if (slots_[slot].kind != SlotKind::member) {
            continue;
        }
        bool unwritten = false;
        bool placeholder = false;
        bool written = false;
        for (const ExitRecord& exit : exits_) {
            const std::map<std::uint32_t, Facts>::const_iterator found = exit.state.facts.find(slot);
            if (found == exit.state.facts.end()) {
                continue;
            }
            for (const Fact& fact : (*found).second) {
                unwritten = unwritten || fact.origin == Origin::unwritten;
                placeholder = placeholder || fact.origin == Origin::placeholder;
                written = written || fact.origin == Origin::written;
            }
        }
        const clang::FieldDecl& field = *llvm::cast<clang::FieldDecl>(slots_[slot].declaration);
        const std::string name = field.getNameAsString();
        const std::string owner = (*(*constructor_).getParent()).getNameAsString();
        if (unwritten && implicit) {
            report(field.getLocation(), "cond-init-member",
                   "member `" + name + "` has no default member initialiser, and the defaulted constructor of `" +
                   owner + "` leaves it indeterminate: give it a default member initialiser");
        } else if (unwritten) {
            report((*constructor_).getLocation(), "cond-init-member",
                   "this constructor of `" + owner + "` leaves member `" + name + "` unwritten on some path: give "
                   "it a default member initialiser, or write it on every path");
        } else if (placeholder && written && !slots_[slot].pointer && !slots_[slot].constant_writes) {
            report((*constructor_).getLocation(), "cond-init-member-state",
                   "this constructor of `" + owner + "` writes member `" + name + "` on some paths and leaves its "
                   "placeholder `" + slots_[slot].placeholder + "` on others: carry the state in its type (an "
                   "Optional or a variant), or write it on every path");
        }
    }
    judging_ = false;
}

Summary FunctionAnalysis::summary() const {
    Summary result;
    result.known = true;
    for (std::uint32_t slot = 0U; slot < slots_.size(); ++slot) {
        const Slot& traced = slots_[slot];
        if (traced.kind != SlotKind::parameter && traced.kind != SlotKind::member) {
            continue;
        }
        // A function that never returns normally leaves its caller's value
        // as it was on the paths that continue (none).
        Effect effect = exits_.empty() ? Effect::never : Effect::sometimes;
        if (escaped_parameters_.count(slot) == 0U && !exits_.empty()) {
            bool always = true;
            bool never = true;
            bool when_true = true;
            bool when_false = true;
            bool any_true = false;
            bool any_false = false;
            for (const ExitRecord& exit : exits_) {
                const std::map<std::uint32_t, Facts>::const_iterator found = exit.state.facts.find(slot);
                bool all_written = found != exit.state.facts.end() && !(*found).second.empty();
                bool none_written = true;
                if (found != exit.state.facts.end()) {
                    for (const Fact& fact : (*found).second) {
                        all_written = all_written && fact.origin == Origin::written;
                        none_written = none_written && fact.origin != Origin::written;
                    }
                }
                always = always && all_written;
                never = never && none_written;
                if (exit.value == ReturnValue::truthy) {
                    any_true = true;
                    when_true = when_true && all_written;
                } else if (exit.value == ReturnValue::falsy) {
                    any_false = true;
                    when_false = when_false && all_written;
                } else {
                    when_true = when_true && all_written;
                    when_false = when_false && all_written;
                }
            }
            if (always) {
                effect = Effect::always;
            } else if (never) {
                effect = Effect::never;
            } else if (when_true && any_true) {
                effect = Effect::when_true;
            } else if (when_false && any_false) {
                effect = Effect::when_false;
            }
        }
        const bool reads = read_before_write_.count(slot) != 0U;
        if (traced.kind == SlotKind::parameter) {
            const unsigned position = (*llvm::cast<clang::ParmVarDecl>(traced.declaration)).getFunctionScopeIndex();
            result.parameters[position] = effect;
            if (reads) {
                result.parameter_reads.insert(position);
            }
        } else {
            const clang::FieldDecl* field = llvm::cast<clang::FieldDecl>(traced.declaration);
            result.members[field] = effect;
            if (reads) {
                result.member_reads.insert(field);
            }
        }
    }
    return result;
}

// ---------------------------------------------------------------------------
// The unit

class FunctionCollector : public clang::RecursiveASTVisitor<FunctionCollector> {
public:
    [[nodiscard]] bool shouldVisitTemplateInstantiations() const {
        return true;
    }
    [[nodiscard]] bool shouldVisitImplicitCode() const {
        return true;
    }
    bool VisitFunctionDecl(clang::FunctionDecl* function) {
        if ((*function).doesThisDeclarationHaveABody()) {
            functions.push_back(function);
        }
        return true;
    }

    std::vector<const clang::FunctionDecl*> functions;
};

} // namespace

void check_unit(clang::ASTContext& context, Sink& sink) {
    FunctionCollector collector;
    collector.TraverseDecl(context.getTranslationUnitDecl());
    Unit unit(context, sink);
    std::set<const clang::FunctionDecl*> patterns;
    const clang::SourceManager& source_manager = context.getSourceManager();
    for (const clang::FunctionDecl* function : collector.functions) {
        const clang::SourceLocation location = source_manager.getExpansionLoc((*function).getLocation());
        if (location.isInvalid() || !sink.in_scope(location)) {
            continue;
        }
        if ((*function).isDependentContext()) {
            sink.count("templates-not-traced", 1U);
            continue;
        }
        const clang::FunctionDecl* pattern = (*function).getTemplateInstantiationPattern();
        if (pattern != nullptr) {
            if (patterns.count(pattern) != 0U) {
                sink.count("instantiations-not-traced", 1U);
                continue;
            }
            patterns.insert(pattern);
        }
        FunctionAnalysis analysis(unit, *function, true, 0U);
        static_cast<void>(analysis.run());
    }
}

} // namespace stxc_cond_init
