#pragma once

// The ManagedThread profile's source-level check (rule managed-profile of
// stxc_rewrite; tools/managed_safepoints/README.md, GUI.Forms
// docs/user/managed-threads.md). The pass plugin instruments every unit
// compiled with stxlib_managed_profile (which defines
// STXLIB_MANAGED_PROFILE); this check reads the same units as source and
// says where the profile cannot prove that a condemned run reaches a safe
// point, so each such site gets a construction fix or a declared boundary.
//
// It runs once over every profiled unit of a build, as one program: facts
// accumulate per unit (collect_unit) and are judged together (judge).
//
// The instrumented call graph: functions defined in a profiled unit,
// template instantiations, inline functions and lambdas' call operators
// included (the plugin instruments them, and redirects calls to inline
// definitions to its own instrumented copies). Its roots are the entry
// functions passed to stxlib::ManagedThread::start, and the functions whose
// address is taken outside any function (callback tables); with no root in
// the build, every profiled function is a root. A function is reachable from
// a root through direct calls, constructors and destructors, the overriders
// of a virtual call, and every function or lambda a reachable function
// names (a callback it may pass on). Reachability stops at a declared
// cancellation boundary (STXLIB_MANAGED_BOUNDARY): its body is not checked,
// and a call to it is counted, never reported.
//
// Findings, in reachable functions only:
//
//   managed-uncovered-callee  a call to a function the project declares (in
//       the run's scope) that no profiled unit defines: it runs as foreign
//       code, so a kill while it runs takes the bounded abandon. Profile
//       its unit, or declare it a boundary.
//   managed-virtual-call  a virtual call one of whose known overriders no
//       profiled unit defines.
//   managed-indirect-call  a call through a function pointer: the plugin
//       checks its target at run time, and the check cannot be proven here.
//   managed-foreign-callback  a profiled function or lambda passed to
//       foreign code: when that code calls it back the foreign depth is
//       raised, so no poll inside it acts until the foreign call returns.
//   managed-inline-target  the address of an inline function or template
//       instantiation taken: the linker may keep another unit's
//       uninstrumented copy, so a call through it is not proven covered.
//   managed-inline-asm  inline assembly: no poll inside it.
//   managed-longjmp  setjmp or longjmp: a jump across a bracketed call
//       leaves the foreign depth raised.
//   managed-exception  a profiled unit compiled with exceptions: the plugin
//       refuses a bracketed call that may unwind (STXC-EXC).
//
// Not reported: a call to STXlib (namespace stxlib, or a name starting
// stxlib_), which decides its own safe points; a call to the host or the
// standard library outside the scope (bracketed and counted as foreign);
// loops, which the plugin covers by construction in every profiled
// function (counted). Blind spots: a call the AST does not show (a
// destructor at the end of a full expression other than a bound temporary,
// an allocation function), and a call through a std::function or other
// type-erased wrapper, which is an indirect call inside that wrapper.

#include "clang/AST/ASTContext.h"
#include "clang/Basic/SourceLocation.h"
#include "llvm/ADT/StringRef.h"

#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace stxc_managed_profile {

// Where the check reports: site positions and the counts.
class Sink {
public:
    Sink() = default;
    Sink(const Sink&) = delete;
    Sink& operator=(const Sink&) = delete;
    Sink(Sink&&) = delete;
    Sink& operator=(Sink&&) = delete;
    virtual ~Sink() = default;

    // `path:line:column` of `location` when its file is in the run's scope,
    // otherwise "".
    [[nodiscard]] virtual std::string where(clang::SourceLocation location) = 0;
    // Adds `amount` to the coverage counter `key`.
    virtual void count(llvm::StringRef key, std::uint64_t amount) = 0;
};

enum class SiteKind { always, in_function, call, virtual_call, callback };

// One place a finding may be made, judged once the whole build is read.
struct Site {
    SiteKind kind = SiteKind::always;
    std::string where;
    std::string function;
    std::string callee;
    std::string target;
    std::string rule;
    std::string message;
};

// What every profiled unit of the run adds; functions are named by USR.
struct Facts {
    std::uint64_t units_profiled = 0U;
    std::uint64_t units_unprofiled = 0U;
    std::set<std::string> defined;
    std::set<std::string> boundaries;
    std::set<std::string> aware;
    std::set<std::string> project;
    std::set<std::string> pure;
    std::set<std::string> roots;
    std::set<std::string> scope_callbacks;
    std::map<std::string, std::set<std::string>> edges;
    std::map<std::string, std::set<std::string>> overriders;
    std::map<std::string, std::uint64_t> loops;
    std::map<std::string, std::string> names;
    std::vector<Site> sites;
};

// Adds one unit's facts; a unit compiled without STXLIB_MANAGED_PROFILE is
// counted and adds nothing else.
void collect_unit(clang::ASTContext& context, bool profiled, Sink& sink, Facts& facts);

// Judges the accumulated facts: each finding as
// `path:line:column: warning: message [stxc-rule]`, and the counts.
void judge(const Facts& facts, std::set<std::string>& findings, std::map<std::string, std::uint64_t>& coverage);

} // namespace stxc_managed_profile
