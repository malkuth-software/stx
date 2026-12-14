#pragma once

// The conditional-initialisation trace (rule cond-init of stxc_rewrite; the
// STXC integrity upgrade, section 2). For every read of a traced value,
// every path that reaches the read must have written the value. A write
// made under a condition accepts only reads whose own path establishes that
// condition; any other read is rejected. A rejected site is fixed by
// construction, never by a verdict that it happens to be safe: initialise
// the value unconditionally, or carry the condition in its type (an
// Optional, a result type, a tagged state) so that the read must test it.
//
// What is traced, by stage of the brief:
//
// 1. locals of scalar type (arithmetic, enumeration, pointer) declared with
//    a placeholder (zero, false, nullptr, NaN, `{}`) or with no initialiser
//    at all, that are later assigned; a pointer is judged where it is
//    dereferenced, since nullptr is the absent state of its own type;
// 2. members of scalar type in every constructor, the implicitly defined
//    ones included: written on every path to the constructor's end, never
//    read before;
// 3. local built-in arrays and std::array of scalar elements filled in part
//    (element by constant index, or a whole-extent filling loop);
// 4. values written through out-parameters, by a summary of the callee per
//    parameter: written always, never, only when the result is true or only
//    when it is false, or on some paths;
// 5. fields of C ABI records that carry `struct_size`, reached through a
//    pointer or held as a member: a field is accessed only on paths where
//    struct_size has been compared against an end that covers it.
//
// Path conditions are tracked as literals on each reaching definition: a
// branch on a condition the trace can name (a local or parameter, its
// negation, its comparison with a constant or another such variable, or an
// out-parameter call's result, directly or through a local initialised from
// it) adds the literal to every definition on that edge and drops every
// definition whose literal says the edge cannot be taken. A write to a
// variable the condition reads ends the literals of that condition.
//
// What it cannot see, and reports as counts (stxc-coverage lines): a value
// whose address escapes (taken, bound to a reference, captured, passed to a
// callee that is not summarised as an out-parameter) is not traced; class
// types other than std::array are not traced (std::optional among them,
// which is the construction fix); a member call or a call that passes
// `this` during construction is followed only into a callee with a body in
// the unit; templates are traced in their first instantiation only;
// indices that are not constants are judged against the whole buffer;
// definitions per value beyond a fixed count, and literals per definition
// beyond a fixed count, are joined without their conditions (more reads
// are then rejected, never fewer).

#include "clang/AST/ASTContext.h"
#include "clang/Basic/SourceLocation.h"
#include "llvm/ADT/StringRef.h"

#include <cstdint>
#include <string>

namespace stxc_cond_init {

// Where the trace reports: the scope check, the findings and the counts.
class Sink {
public:
    Sink() = default;
    Sink(const Sink&) = delete;
    Sink& operator=(const Sink&) = delete;
    Sink(Sink&&) = delete;
    Sink& operator=(Sink&&) = delete;
    virtual ~Sink() = default;

    // Whether the file holding `location` is in the run's scope.
    [[nodiscard]] virtual bool in_scope(clang::SourceLocation location) = 0;
    // One finding; `rule` is the rule's name without the `stxc-` prefix.
    virtual void report(clang::SourceLocation location, llvm::StringRef rule, const std::string& message) = 0;
    // Adds `amount` to the coverage counter `key`.
    virtual void count(llvm::StringRef key, std::uint64_t amount) = 0;
};

// Traces every function definition of the unit whose location is in scope.
void check_unit(clang::ASTContext& context, Sink& sink);

} // namespace stxc_cond_init
