// The ManagedThread profile's source-level check: see managed_profile.hpp
// for the call graph, the findings and the blind spots. This file holds the
// per-unit collector (a visitor that records each function's calls, the
// names it takes, its loops and its unprovable sites) and the judge (a
// breadth-first walk of the accumulated graph from the roots).

#include "managed_profile.hpp"

#include "clang/AST/Attr.h"
#include "clang/AST/Decl.h"
#include "clang/AST/DeclCXX.h"
#include "clang/AST/DeclTemplate.h"
#include "clang/AST/Expr.h"
#include "clang/AST/ExprCXX.h"
#include "clang/AST/RecursiveASTVisitor.h"
#include "clang/AST/Stmt.h"
#include "clang/AST/StmtCXX.h"
#include "clang/Basic/SourceManager.h"
#include "clang/UnifiedSymbolResolution/USRGeneration.h"
#include "llvm/ADT/SmallString.h"
#include "llvm/Support/raw_ostream.h"

#include <cstddef>
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace stxc_managed_profile {
namespace {

constexpr const char* boundary_annotation = "stxlib.managed.boundary";
constexpr const char* start_name = "stxlib::ManagedThread::start";
// How many wrappers function_named_by looks through.
constexpr unsigned unwrap_limit = 16U;

[[nodiscard]] bool is_boundary(const clang::FunctionDecl& function) {
    for (const clang::FunctionDecl* declaration : function.redecls()) {
        for (const clang::AnnotateAttr* attribute : (*declaration).specific_attrs<clang::AnnotateAttr>()) {
            if ((*attribute).getAnnotation() == boundary_annotation) {
                return true;
            }
        }
    }
    return false;
}

// STXlib decides its own safe points: namespace stxlib (at any depth
// below the global one), or a C name starting stxlib_.
[[nodiscard]] bool is_aware(const clang::FunctionDecl& function) {
    if (function.getName().starts_with("stxlib_")) {
        return true;
    }
    const clang::DeclContext* context = function.getDeclContext();
    const clang::NamespaceDecl* outermost = nullptr;
    while (context != nullptr) {
        const clang::NamespaceDecl* space = llvm::dyn_cast<clang::NamespaceDecl>(context);
        if (space != nullptr) {
            outermost = space;
        }
        context = (*context).getParent();
    }
    return outermost != nullptr && (*outermost).getName() == "stxlib";
}

[[nodiscard]] bool is_jump(const clang::FunctionDecl& function) {
    const llvm::StringRef name = function.getName();
    const bool result = name == "setjmp" || name == "_setjmp" || name == "sigsetjmp" || name == "longjmp"
                        || name == "_longjmp" || name == "siglongjmp" || name == "__builtin_setjmp"
                        || name == "__builtin_longjmp";
    return result;
}

// The function or lambda an argument names, through parentheses, casts,
// `&`, unary `+` and a lambda's conversion to a function pointer.
[[nodiscard]] const clang::FunctionDecl* function_named_by(const clang::Expr* expression) {
    for (unsigned step = 0U; step < unwrap_limit && expression != nullptr; ++step) {
        expression = (*expression).IgnoreParenImpCasts();
        const clang::DeclRefExpr* reference = llvm::dyn_cast<clang::DeclRefExpr>(expression);
        if (reference != nullptr) {
            return llvm::dyn_cast<clang::FunctionDecl>((*reference).getDecl());
        }
        const clang::LambdaExpr* lambda = llvm::dyn_cast<clang::LambdaExpr>(expression);
        if (lambda != nullptr) {
            return (*lambda).getCallOperator();
        }
        const clang::UnaryOperator* unary = llvm::dyn_cast<clang::UnaryOperator>(expression);
        if (unary != nullptr
            && ((*unary).getOpcode() == clang::UO_AddrOf || (*unary).getOpcode() == clang::UO_Plus)) {
            expression = (*unary).getSubExpr();
            continue;
        }
        const clang::CXXMemberCallExpr* member = llvm::dyn_cast<clang::CXXMemberCallExpr>(expression);
        if (member != nullptr && llvm::isa_and_nonnull<clang::CXXConversionDecl>((*member).getMethodDecl())) {
            expression = (*member).getImplicitObjectArgument();
            continue;
        }
        const clang::MaterializeTemporaryExpr* temporary = llvm::dyn_cast<clang::MaterializeTemporaryExpr>(expression);
        if (temporary != nullptr) {
            expression = (*temporary).getSubExpr();
            continue;
        }
        const clang::CXXBindTemporaryExpr* bound = llvm::dyn_cast<clang::CXXBindTemporaryExpr>(expression);
        if (bound != nullptr) {
            expression = (*bound).getSubExpr();
            continue;
        }
        return nullptr;
    }
    return nullptr;
}

class Collector : public clang::RecursiveASTVisitor<Collector> {
public:
    Collector(clang::ASTContext& context, Sink& sink, Facts& facts)
        : context_(context), source_manager_(context.getSourceManager()), sink_(sink), facts_(facts) {}

    [[nodiscard]] bool shouldVisitTemplateInstantiations() const {
        return true;
    }

    [[nodiscard]] bool shouldVisitImplicitCode() const {
        return true;
    }

    [[nodiscard]] bool shouldVisitLambdaBody() const {
        return true;
    }

    bool TraverseDecl(clang::Decl* declaration) {
        clang::FunctionDecl* function = llvm::dyn_cast_or_null<clang::FunctionDecl>(declaration);
        if (function == nullptr) {
            return clang::RecursiveASTVisitor<Collector>::TraverseDecl(declaration);
        }
        // A template's pattern: its instantiations are read instead.
        if ((*function).isDependentContext()) {
            return true;
        }
        note_declaration(*function);
        if (!(*function).doesThisDeclarationHaveABody()) {
            return clang::RecursiveASTVisitor<Collector>::TraverseDecl(declaration);
        }
        const std::string usr = usr_of(*function);
        if (is_boundary(*function)) {
            facts_.boundaries.insert(usr);
            return true;
        }
        facts_.defined.insert(usr);
        functions_.push_back(usr);
        const bool result = clang::RecursiveASTVisitor<Collector>::TraverseDecl(declaration);
        functions_.pop_back();
        return result;
    }

    bool TraverseLambdaExpr(clang::LambdaExpr* lambda) {
        const clang::CXXMethodDecl* call = (*lambda).getCallOperator();
        if (call == nullptr || (*call).isDependentContext()) {
            return true;
        }
        const std::string usr = usr_of(*call);
        facts_.names[usr] = "a lambda";
        if (is_boundary(*call)) {
            facts_.boundaries.insert(usr);
            return true;
        }
        facts_.defined.insert(usr);
        if (!functions_.empty()) {
            facts_.edges[functions_.back()].insert(usr);
        } else {
            facts_.scope_callbacks.insert(usr);
        }
        functions_.push_back(usr);
        const bool result = clang::RecursiveASTVisitor<Collector>::TraverseLambdaExpr(lambda);
        functions_.pop_back();
        return result;
    }

    bool VisitCXXMethodDecl(clang::CXXMethodDecl* method) {
        if ((*method).isDependentContext()) {
            return true;
        }
        const std::string usr = usr_of(*method);
        if ((*method).isPureVirtual()) {
            facts_.pure.insert(usr);
        }
        for (const clang::CXXMethodDecl* base : (*method).overridden_methods()) {
            facts_.overriders[usr_of(*base)].insert(usr);
        }
        return true;
    }

    bool VisitCallExpr(clang::CallExpr* call) {
        if (functions_.empty() || (*call).isTypeDependent()) {
            return true;
        }
        const clang::Expr* called = (*call).getCallee();
        if (called != nullptr) {
            callee_references_.insert((*called).IgnoreParenImpCasts());
        }
        const std::string where = sink_.where(site_of((*call).getExprLoc()));
        const clang::FunctionDecl* callee = (*call).getDirectCallee();
        if (callee == nullptr) {
            if (called == nullptr || llvm::isa<clang::CXXPseudoDestructorExpr>((*called).IgnoreParenImpCasts())) {
                return true;
            }
            in_function(where, "managed-indirect-call",
                        "a call through a function pointer: the profile checks its target at run time, and "
                        "whether it lands in instrumented code cannot be proven here");
            sink_.count("managed-calls-indirect", 1U);
            return true;
        }
        if ((*callee).getBuiltinID() != 0U && !is_jump(*callee)) {
            return true;
        }
        if (is_jump(*callee)) {
            in_function(where, "managed-longjmp",
                        "setjmp or longjmp: a jump across a bracketed call leaves the foreign depth raised, and no "
                        "poll acts after it");
            return true;
        }
        if ((*callee).getQualifiedNameAsString() == start_name && (*call).getNumArgs() > 0U) {
            const clang::FunctionDecl* entry = function_named_by((*call).getArg(0U));
            if (entry != nullptr) {
                facts_.roots.insert(usr_of(*entry));
            }
            return true;
        }
        note_declaration(*callee);
        const std::string callee_usr = usr_of(*callee);
        facts_.edges[functions_.back()].insert(callee_usr);
        const clang::CXXMemberCallExpr* member_call = llvm::dyn_cast<clang::CXXMemberCallExpr>(call);
        const clang::CXXMethodDecl* method = llvm::dyn_cast<clang::CXXMethodDecl>(callee);
        if (member_call != nullptr && method != nullptr && (*method).isVirtual() && !qualified_call(*member_call)
            && (*method).getDevirtualizedMethod((*member_call).getImplicitObjectArgument(),
                                                context_.getLangOpts().AppleKext)
                   == nullptr) {
            Site site;
            site.kind = SiteKind::virtual_call;
            site.where = where;
            site.function = functions_.back();
            site.callee = callee_usr;
            site.rule = "managed-virtual-call";
            add(site);
        } else {
            Site site;
            site.kind = SiteKind::call;
            site.where = where;
            site.function = functions_.back();
            site.callee = callee_usr;
            site.rule = "managed-uncovered-callee";
            add(site);
        }
        for (unsigned index = 0U; index < (*call).getNumArgs(); ++index) {
            const clang::FunctionDecl* passed = function_named_by((*call).getArg(index));
            if (passed == nullptr) {
                continue;
            }
            Site site;
            site.kind = SiteKind::callback;
            site.where = sink_.where(site_of((*(*call).getArg(index)).getExprLoc()));
            site.function = functions_.back();
            site.callee = callee_usr;
            site.target = usr_of(*passed);
            site.rule = "managed-foreign-callback";
            add(site);
        }
        return true;
    }

    bool VisitCXXConstructExpr(clang::CXXConstructExpr* construct) {
        if (functions_.empty()) {
            return true;
        }
        const clang::CXXConstructorDecl* constructor = (*construct).getConstructor();
        if (constructor == nullptr || (*constructor).isTrivial()) {
            return true;
        }
        call_edge(*constructor, (*construct).getExprLoc());
        return true;
    }

    bool VisitCXXBindTemporaryExpr(clang::CXXBindTemporaryExpr* bound) {
        if (functions_.empty() || (*bound).getTemporary() == nullptr) {
            return true;
        }
        const clang::CXXDestructorDecl* destructor = (*(*bound).getTemporary()).getDestructor();
        if (destructor != nullptr && !(*destructor).isTrivial()) {
            call_edge(*destructor, (*bound).getExprLoc());
        }
        return true;
    }

    bool VisitDeclRefExpr(clang::DeclRefExpr* reference) {
        const clang::FunctionDecl* function = llvm::dyn_cast<clang::FunctionDecl>((*reference).getDecl());
        if (function == nullptr || (*function).isDependentContext()) {
            return true;
        }
        if (callee_references_.count(reference) != 0U) {
            return true;
        }
        note_declaration(*function);
        const std::string usr = usr_of(*function);
        if (functions_.empty()) {
            facts_.scope_callbacks.insert(usr);
        } else {
            facts_.edges[functions_.back()].insert(usr);
        }
        const bool inline_definition = (*function).isInlined()
                                       || (*function).getTemplateSpecializationKind()
                                              == clang::TSK_ImplicitInstantiation;
        if (inline_definition && (*function).isExternallyVisible() && !functions_.empty()) {
            in_function(sink_.where(site_of((*reference).getExprLoc())), "managed-inline-target",
                        "the address of inline function " + (*function).getQualifiedNameAsString()
                            + " is taken: the linker may keep another unit's uninstrumented copy; give it a "
                              "single out-of-line definition in a profiled unit");
        }
        return true;
    }

    bool VisitMemberExpr(clang::MemberExpr* member) {
        if (functions_.empty() || callee_references_.count(member) != 0U) {
            return true;
        }
        const clang::CXXMethodDecl* method = llvm::dyn_cast<clang::CXXMethodDecl>((*member).getMemberDecl());
        if (method != nullptr && !(*method).isDependentContext()) {
            facts_.edges[functions_.back()].insert(usr_of(*method));
        }
        return true;
    }

    bool VisitVarDecl(clang::VarDecl* variable) {
        if (!functions_.empty() && (*variable).hasLocalStorage() && !llvm::isa<clang::ParmVarDecl>(variable)) {
            destructor_edge((*variable).getType(), (*variable).getLocation());
        }
        return true;
    }

    bool VisitForStmt(clang::ForStmt* loop) {
        static_cast<void>(loop);
        return note_loop();
    }

    bool VisitWhileStmt(clang::WhileStmt* loop) {
        static_cast<void>(loop);
        return note_loop();
    }

    bool VisitDoStmt(clang::DoStmt* loop) {
        static_cast<void>(loop);
        return note_loop();
    }

    bool VisitCXXForRangeStmt(clang::CXXForRangeStmt* loop) {
        static_cast<void>(loop);
        return note_loop();
    }

    bool VisitAsmStmt(clang::AsmStmt* statement) {
        in_function(sink_.where(site_of((*statement).getAsmLoc())), "managed-inline-asm",
                    "inline assembly: no poll runs inside it; keep it short and bounded, or move it behind a "
                    "declared boundary");
        return true;
    }

private:
    clang::ASTContext& context_;
    clang::SourceManager& source_manager_;
    Sink& sink_;
    Facts& facts_;
    std::vector<std::string> functions_;
    std::set<const clang::Expr*> callee_references_;

    [[nodiscard]] clang::SourceLocation site_of(const clang::SourceLocation location) const {
        if (location.isInvalid() || !location.isMacroID()) {
            return location;
        }
        return source_manager_.getFileLoc(location);
    }

    [[nodiscard]] std::string usr_of(const clang::Decl& declaration) const {
        llvm::SmallString<128> buffer;
        if (!clang::index::generateUSRForDecl(declaration.getCanonicalDecl(), buffer)) {
            return std::string(buffer.str());
        }
        // No USR (a declaration in an unnamed local class): its position.
        const std::string result =
            "@loc@" + source_manager_.getFileLoc(declaration.getLocation()).printToString(source_manager_);
        return result;
    }

    void note_declaration(const clang::FunctionDecl& function) {
        const std::string usr = usr_of(function);
        if (facts_.names.count(usr) == 0U) {
            facts_.names[usr] = function.getQualifiedNameAsString();
        }
        if (is_aware(function)) {
            facts_.aware.insert(usr);
        }
        if (is_boundary(function)) {
            facts_.boundaries.insert(usr);
        }
        if (!sink_.where((*function.getCanonicalDecl()).getLocation()).empty()) {
            facts_.project.insert(usr);
        }
    }

    [[nodiscard]] static bool qualified_call(const clang::CXXMemberCallExpr& call) {
        const clang::MemberExpr* member =
            llvm::dyn_cast<clang::MemberExpr>((*call.getCallee()).IgnoreParenImpCasts());
        return member != nullptr && (*member).hasQualifier();
    }

    void call_edge(const clang::FunctionDecl& callee, const clang::SourceLocation location) {
        note_declaration(callee);
        const std::string callee_usr = usr_of(callee);
        facts_.edges[functions_.back()].insert(callee_usr);
        Site site;
        site.kind = SiteKind::call;
        site.where = sink_.where(site_of(location));
        site.function = functions_.back();
        site.callee = callee_usr;
        site.rule = "managed-uncovered-callee";
        add(site);
    }

    void destructor_edge(const clang::QualType type, const clang::SourceLocation location) {
        const clang::Type* plain = type.isNull() ? nullptr : type.getTypePtr();
        const clang::CXXRecordDecl* record = plain == nullptr ? nullptr : (*plain).getAsCXXRecordDecl();
        if (record == nullptr || !(*record).hasDefinition()) {
            return;
        }
        const clang::CXXDestructorDecl* destructor = (*record).getDestructor();
        if (destructor != nullptr && !(*destructor).isTrivial()) {
            call_edge(*destructor, location);
        }
    }

    bool note_loop() {
        if (!functions_.empty()) {
            facts_.loops[functions_.back()] += 1U;
        }
        return true;
    }

    void in_function(const std::string& where, const char* rule, const std::string& message) {
        if (functions_.empty()) {
            return;
        }
        Site site;
        site.kind = SiteKind::in_function;
        site.where = where;
        site.function = functions_.back();
        site.rule = rule;
        site.message = message;
        add(site);
    }

    void add(const Site& site) {
        // A site outside the scope is still part of the graph (its edges
        // are recorded) but is never reported.
        if (site.where.empty()) {
            return;
        }
        facts_.sites.push_back(site);
    }
};

[[nodiscard]] std::string name_of(const Facts& facts, const std::string& usr) {
    const std::map<std::string, std::string>::const_iterator found = facts.names.find(usr);
    if (found == facts.names.end()) {
        return usr;
    }
    return (*found).second;
}

[[nodiscard]] bool covered(const Facts& facts, const std::string& usr) {
    const bool result = facts.defined.count(usr) != 0U || facts.aware.count(usr) != 0U;
    return result;
}

// Every function a root reaches, boundaries excluded.
[[nodiscard]] std::set<std::string> reachable_from_roots(const Facts& facts) {
    std::set<std::string> reached;
    std::vector<std::string> pending;
    if (facts.roots.empty()) {
        for (const std::string& function : facts.defined) {
            pending.push_back(function);
        }
    } else {
        for (const std::string& function : facts.roots) {
            pending.push_back(function);
        }
        for (const std::string& function : facts.scope_callbacks) {
            pending.push_back(function);
        }
    }
    while (!pending.empty()) {
        const std::string function = pending.back();
        pending.pop_back();
        if (facts.boundaries.count(function) != 0U || !reached.insert(function).second) {
            continue;
        }
        const std::map<std::string, std::set<std::string>>::const_iterator out = facts.edges.find(function);
        if (out != facts.edges.end()) {
            for (const std::string& next : (*out).second) {
                pending.push_back(next);
            }
        }
        const std::map<std::string, std::set<std::string>>::const_iterator down = facts.overriders.find(function);
        if (down != facts.overriders.end()) {
            for (const std::string& next : (*down).second) {
                pending.push_back(next);
            }
        }
    }
    return reached;
}

// The first overrider of `method` (itself included, pure ones excluded)
// that no profiled unit defines, or "".
[[nodiscard]] std::string uncovered_overrider(const Facts& facts, const std::string& method) {
    std::set<std::string> seen;
    std::vector<std::string> pending{method};
    while (!pending.empty()) {
        const std::string current = pending.back();
        pending.pop_back();
        if (!seen.insert(current).second) {
            continue;
        }
        if (facts.pure.count(current) == 0U && facts.boundaries.count(current) == 0U && !covered(facts, current)) {
            return current;
        }
        const std::map<std::string, std::set<std::string>>::const_iterator down = facts.overriders.find(current);
        if (down != facts.overriders.end()) {
            for (const std::string& next : (*down).second) {
                pending.push_back(next);
            }
        }
    }
    return "";
}

void found(std::set<std::string>& findings, const Site& site, const std::string& message) {
    findings.insert(site.where + ": warning: " + message + " [stxc-" + site.rule + "]");
}

} // namespace

void collect_unit(clang::ASTContext& context, const bool profiled, Sink& sink, Facts& facts) {
    if (!profiled) {
        facts.units_unprofiled += 1U;
        return;
    }
    facts.units_profiled += 1U;
    if (context.getLangOpts().CXXExceptions) {
        clang::SourceManager& source_manager = context.getSourceManager();
        Site site;
        site.kind = SiteKind::always;
        site.where = sink.where(source_manager.getLocForStartOfFile(source_manager.getMainFileID()));
        site.rule = "managed-exception";
        site.message = "a profiled unit compiled with exceptions: the profile needs -fno-exceptions (STXC-EXC); the "
                       "plugin refuses a bracketed call that may unwind";
        if (!site.where.empty()) {
            facts.sites.push_back(site);
        }
    }
    Collector collector(context, sink, facts);
    collector.TraverseDecl(context.getTranslationUnitDecl());
}

void judge(const Facts& facts, std::set<std::string>& findings, std::map<std::string, std::uint64_t>& coverage) {
    const std::set<std::string> reached = reachable_from_roots(facts);
    coverage["managed-units-profiled"] += facts.units_profiled;
    coverage["managed-units-unprofiled"] += facts.units_unprofiled;
    coverage["managed-functions"] += facts.defined.size();
    coverage["managed-functions-reachable"] += reached.size();
    coverage["managed-roots"] += facts.roots.size();
    coverage["managed-boundaries"] += facts.boundaries.size();
    for (const std::pair<const std::string, std::uint64_t>& entry : facts.loops) {
        if (reached.count(entry.first) != 0U) {
            coverage["managed-loops-covered"] += entry.second;
        }
    }
    for (const Site& site : facts.sites) {
        if (site.kind != SiteKind::always && reached.count(site.function) == 0U) {
            continue;
        }
        switch (site.kind) {
        case SiteKind::always:
        case SiteKind::in_function:
            found(findings, site, site.message);
            break;
        case SiteKind::call:
            if (facts.boundaries.count(site.callee) != 0U) {
                coverage["managed-calls-boundary"] += 1U;
            } else if (facts.aware.count(site.callee) != 0U) {
                coverage["managed-calls-aware"] += 1U;
            } else if (facts.defined.count(site.callee) != 0U) {
                coverage["managed-calls-covered"] += 1U;
            } else {
                coverage["managed-calls-foreign"] += 1U;
                if (facts.project.count(site.callee) != 0U) {
                    found(findings, site,
                          "calls " + name_of(facts, site.callee)
                              + ", which no profiled unit defines: it runs as foreign code, and a kill while it "
                                "runs takes the bounded abandon; profile its unit or declare it a boundary");
                }
            }
            break;
        case SiteKind::virtual_call: {
            coverage["managed-calls-virtual"] += 1U;
            const std::string missing = uncovered_overrider(facts, site.callee);
            if (!missing.empty()) {
                found(findings, site,
                      "a virtual call to " + name_of(facts, site.callee) + " may reach " + name_of(facts, missing)
                          + ", which no profiled unit defines: it runs as foreign code");
            }
            break;
        }
        case SiteKind::callback:
            if (facts.defined.count(site.target) != 0U && facts.boundaries.count(site.callee) == 0U
                && !covered(facts, site.callee)) {
                found(findings, site,
                      name_of(facts, site.target) + " is passed to " + name_of(facts, site.callee)
                          + ", which the profile does not instrument: when it calls back, the foreign depth is "
                            "raised, so no poll inside the callback acts until the call returns");
            }
            break;
        }
    }
}

} // namespace stxc_managed_profile
