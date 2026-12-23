// stxc_rewrite: the Clang rules of the STXC sweeping passes
// (tools/stxc_passes/README.md; audit D1 and D2).
//
// One run reads translation units with their real compile commands and, by
// --mode, reports or fixes the rules named by --rules:
//
// - comma: the comma operator, built in or overloaded (JSF AV 168, AUTOSAR
//   M5-18-1). Reported only; each remaining site needs a verdict.
// - public-data: a class (declared with `class`) with public data members
//   becomes a struct (JSF AV 67). The fix keeps the meaning: the keyword of
//   every declaration of the class becomes `struct`, members that came
//   before the first access specifier get an explicit `private:`, and bases
//   named without an access get an explicit `private`. Templates and their
//   specializations are reported, not fixed.
// - integer: the basic integer types become fixed-width ones (JSF AV 209,
//   AUTOSAR A3-9-1). The spellings come from --spelling (int, unsigned int,
//   short, unsigned short, long long, unsigned long long, and size for a
//   container loop counter); a type without a spelling (long, unsigned
//   long: their width differs between targets) is reported as a smell. Each
//   spelling must name the same type on every target, which the run checks
//   against the target's integer widths, so the rewrite changes spelling
//   and never meaning. A loop counter compared with a std::size_t bound,
//   starting at a non-negative literal and stepping by one, becomes the
//   size type when every use in the body is an index, a size-typed argument
//   or a comparison; a counter used otherwise (subtracted, stored, passed as
//   an int) and every count-down loop are reported as smells and left as
//   written. A typedef or alias declaration whose name is a spelling's own
//   (i32, int32_t) is that spelling's definition and is never rewritten:
//   `using i32 = int;` became `using i32 = i32;` when a unit reached the
//   alias header through an include (rollup 2).
// - cond-init: the conditional-initialisation trace (cond_init.hpp): a read
//   that some path reaching it does not establish the write of, a member a
//   constructor leaves unwritten on some path, a buffer read in its unfilled
//   part, an out-parameter read where the callee wrote it on some paths
//   only, a C ABI record's field accessed beyond the struct_size the path
//   has checked. Reported only; each site needs a construction fix. Its
//   coverage (what it traced, and what it could not) is printed as
//   `stxc-coverage<TAB>key<TAB>count` lines.
// - managed-profile: the ManagedThread safe-point profile's source check
//   (managed_profile.hpp): in the units compiled with
//   stxlib_managed_profile (STXLIB_MANAGED_PROFILE defined), the sites from
//   which the profile cannot prove a condemned run reaches a safe point.
//   Whole-program: give it every profiled unit of the build in one run.
//   Reported only; its coverage is printed as stxc-coverage lines
//   (managed-*).
//
// The four conversion bans (integrity upgrade, section 3), reported only:
// conversions that are dangerous or may be undefined. A conversion that
// keeps its value and leaves nothing pointing at a dead object stays
// allowed. Templates are read as instantiated, so a dependent operand is
// judged with its real type.
//
// - narrow-multiply: `*` or `*=` computed in `int` after an operand of an
//   unsigned type narrower than int (uint16_t, unsigned short, char16_t;
//   wchar_t where it is 16 bits) was promoted to it, when the product of
//   the operands' ranges can exceed INT_MAX: the overflow is undefined
//   although both operands were unsigned. An operand's range is its
//   constant value when it has one, otherwise its type's. Widening either
//   operand to unsigned int or wider makes the product unsigned and the
//   finding goes; so does a constant small enough (u16 * 2).
// - array-decay: an array converted to a pointer to its first element,
//   which keeps the value and loses the bound, where nothing re-establishes
//   the bound. The bound is re-established inside a named helper
//   (--decay-helpers), and by an extent check that registers the array: a
//   local declared in the same function, before the decay and in a block
//   that holds it, whose constructor is a named extent check
//   (--extent-checks) taking the array (the FFT kernels'
//   CheckedLocalExtent, which the checked-lane build checks every access
//   against: STXC C2). A helper that is not an extent check registers
//   nothing. The danger is the bound's loss: once the array is a bare
//   pointer, nothing keeps a later read or write within it. So not reported
//   either: the plain call that passes the array's own element count beside
//   it (`fill(buffer, 8U)`, `sum(table, table_count)`; the next argument, a
//   constant equal to the array's extent), where the bound travels with the
//   pointer as a view's count does. A smaller or computed count is still
//   reported. Not reported: the base of a subscript
//   (a[i] indexes within the bound), a string literal or __func__ (its bound
//   travels as its terminator), a conditional of those (`c ? "on" : "no"`,
//   whose arms of one length make the conditional the array), and code the
//   compiler writes (a range for's
//   begin). array-decay-parameter: a parameter declared as an array, which
//   the language makes a pointer.
// - dangerous-conversion: an implicit conversion that leaves a view of a
//   dead object, and the conversions with undefined behaviour beside it.
//   An implicit conversion that narrows or changes sign, a user-defined
//   one's argument, body or result included, is a standard conversion the
//   D1 narrowing pass already gates (-Wconversion, -Wsign-conversion), so
//   this rule does not report it again.
//   - dangerous-conversion-view-temporary: a view (std::span,
//     std::basic_string_view, stxlib::View, MutableView and TextView, the
//     gui_forms borrow types, anything marked gsl::Pointer) made implicitly
//     from a temporary that is not itself a view, when the view outlives
//     the statement: it initializes a variable or a member, is returned or
//     is assigned. Not reported where clang's -Wdangling sees the same site
//     (the lifetimebound gate), so no site is reported twice: the
//     conversion's parameter or object is marked lifetimebound, or the view
//     is a gsl::Pointer and the temporary a gsl::Owner (clang marks the
//     standard containers and strings). A view passed as an argument ends
//     with the statement and is not reported.
//   - dangerous-conversion-owner-upcast: a std::unique_ptr<Base> with the
//     default deleter made, assigned or reset from an owner of, or a
//     pointer to, a class derived from Base whose destructor is not
//     virtual: the deleter deletes through Base, which is undefined.
//     STXlib's Unique and Shared and std::shared_ptr destroy their object
//     as the type they made, so their upcasts are not reported.
//   - dangerous-conversion-null-text: a std::basic_string or
//     basic_string_view made, assigned or appended from a character pointer
//     that may be null (undefined): anything but a string literal, an
//     array, c_str() or data() of a basic_string, data() of a non-empty
//     std::array, what() of a std::exception, a call to a function marked
//     returns_nonnull or whose visible body returns only these, a named
//     pointer tested against null before the use, a const pointer variable
//     initialized with one of these (NonNullText says how), or a
//     conditional of those.
//     Copying conversions (std::string from a string_view, a view of a
//     named string) are not reported.
// - virtual-base: a derived-to-base conversion, implicit or written, whose
//   path goes through a virtual base (it reads the object to find the base,
//   so converting a dangling pointer is itself undefined), member access on
//   a base's member included. Allowed inside the named helpers
//   (--virtual-base-helpers), and where the operand names an object by
//   value (a variable that is not a reference or pointer, or a temporary),
//   whose liveness its own expression establishes.
//
// A finding inside a macro is placed where its code was written: a macro
// argument at the argument, a macro body at the macro's use.
//
// Modes:
//   check    print each finding: path:line:column: warning: message [stxc-rule]
//   collect  print `candidate<TAB>usr<TAB>qualified name` for each class the
//            public-data fix would convert (phase one of two)
//   fix      write the fixes as clang-apply-replacements YAML to
//            --export-fixes; --names holds the collected classes
//
// --paths names a scope file: `root DIR`, then `scope SUBDIR`, `exempt PATH`
// (a directory or file, relative to the root) and `exempt-suffix .EXT`
// lines. Only files under the root and a scope directory, under no exempt
// path and without an exempt suffix, are reported or changed. Macro bodies
// and arguments are never changed.
//
// Exit status: 0, or 3 when a unit did not compile.

#include "cond_init.hpp"
#include "managed_profile.hpp"

#include "clang/AST/ASTConsumer.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Attr.h"
#include "clang/AST/DeclCXX.h"
#include "clang/AST/DeclTemplate.h"
#include "clang/AST/Expr.h"
#include "clang/AST/ExprCXX.h"
#include "clang/AST/ParentMapContext.h"
#include "clang/AST/RecursiveASTVisitor.h"
#include "clang/AST/Stmt.h"
#include "clang/AST/TypeLoc.h"
#include "clang/Basic/CharInfo.h"
#include "clang/Basic/SourceManager.h"
#include "clang/Basic/TargetInfo.h"
#include "clang/Frontend/CompilerInstance.h"
#include "clang/Frontend/FrontendAction.h"
#include "clang/UnifiedSymbolResolution/USRGeneration.h"
#include "clang/Lex/Lexer.h"
#include "clang/Lex/PreprocessorOptions.h"
#include "clang/Tooling/CommonOptionsParser.h"
#include "clang/Tooling/Core/Replacement.h"
#include "clang/Tooling/ReplacementsYaml.h"
#include "clang/Tooling/Tooling.h"
#include "llvm/ADT/APFloat.h"
#include "llvm/ADT/APSInt.h"
#include "llvm/ADT/SmallString.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/YAMLTraits.h"
#include "llvm/Support/raw_ostream.h"

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace {

llvm::cl::OptionCategory rewrite_category("stxc_rewrite options");
llvm::cl::opt<std::string> mode_option("mode", llvm::cl::init("check"),
                                       llvm::cl::desc("check, collect or fix"), llvm::cl::cat(rewrite_category));
llvm::cl::opt<std::string> rules_option("rules", llvm::cl::Required,
                                        llvm::cl::desc("Comma-separated rules: comma, public-data, integer, "
                                                       "cond-init, narrow-multiply, array-decay, "
                                                       "dangerous-conversion, virtual-base, managed-profile"),
                                        llvm::cl::cat(rewrite_category));
llvm::cl::opt<std::string> paths_option("paths", llvm::cl::Required, llvm::cl::desc("The scope file"),
                                        llvm::cl::cat(rewrite_category));
llvm::cl::opt<std::string> spelling_option("spelling", llvm::cl::init(""),
                                           llvm::cl::desc("name=spelling;... for the integer rule"),
                                           llvm::cl::cat(rewrite_category));
llvm::cl::opt<std::string> alias_namespace_option(
    "alias-namespace", llvm::cl::init(""),
    llvm::cl::desc("The namespace the spellings live in: written bare inside it, qualified outside"),
    llvm::cl::cat(rewrite_category));
llvm::cl::opt<std::string> export_fixes_option("export-fixes", llvm::cl::init(""),
                                               llvm::cl::desc("fix mode: the YAML file to write"),
                                               llvm::cl::cat(rewrite_category));
llvm::cl::opt<std::string> names_option("names", llvm::cl::init(""),
                                        llvm::cl::desc("fix mode: the collected classes, one USR per line"),
                                        llvm::cl::cat(rewrite_category));
llvm::cl::opt<std::string> decay_helpers_option(
    "decay-helpers", llvm::cl::init(""),
    llvm::cl::desc("array-decay: the functions an array may decay in, qualified names separated by ;"),
    llvm::cl::cat(rewrite_category));
llvm::cl::opt<std::string> extent_checks_option(
    "extent-checks", llvm::cl::init(""),
    llvm::cl::desc("array-decay: the constructors whose local, made from an array, registers it, separated by ;"),
    llvm::cl::cat(rewrite_category));
llvm::cl::opt<std::string> virtual_base_helpers_option(
    "virtual-base-helpers", llvm::cl::init(""),
    llvm::cl::desc("virtual-base: the functions that may convert through a virtual base, separated by ;"),
    llvm::cl::cat(rewrite_category));

enum class Mode { check, collect, fix };

// The run's settings, read once from the options.
struct Settings {
    Mode mode = Mode::check;
    bool comma = false;
    bool public_data = false;
    bool integer = false;
    bool narrow_multiply = false;
    bool array_decay = false;
    bool dangerous_conversion = false;
    bool virtual_base = false;
    bool cond_init = false;
    bool managed_profile = false;
    std::string root;
    std::vector<std::string> scope_directories;
    std::vector<std::string> exempt_paths;
    std::vector<std::string> exempt_suffixes;
    std::map<std::string, std::string> spellings;
    std::string alias_namespace;
    std::set<std::string> class_names;
    // Qualified names without template arguments (stxlib::View::View); an
    // entry ending in ::* names every member of a class or namespace.
    std::vector<std::string> decay_helpers;
    std::vector<std::string> extent_checks;
    std::vector<std::string> virtual_base_helpers;
};

// Everything the run writes for one file position, kept once.
struct Edit {
    std::string path;
    unsigned offset = 0U;
    unsigned length = 0U;
    std::string text;

    [[nodiscard]] bool operator<(const Edit& other) const {
        return std::tie(path, offset, length, text) < std::tie(other.path, other.offset, other.length, other.text);
    }
};

struct Output {
    std::set<Edit> edits;
    std::set<std::string> candidates;
    std::set<std::string> findings;
    std::map<std::string, std::uint64_t> coverage;
    stxc_managed_profile::Facts managed;
};

[[nodiscard]] std::string trimmed(llvm::StringRef text) {
    const std::string result = text.trim().str();
    return result;
}

[[nodiscard]] bool read_lines(const std::string& path, std::vector<std::string>& lines) {
    llvm::ErrorOr<std::unique_ptr<llvm::MemoryBuffer>> buffer = llvm::MemoryBuffer::getFile(path);
    if (!buffer) {
        return false;
    }
    llvm::SmallVector<llvm::StringRef, 64> parts;
    (*(*buffer)).getBuffer().split(parts, '\n', -1, false);
    for (const llvm::StringRef part : parts) {
        lines.push_back(trimmed(part));
    }
    return true;
}

void split_names(llvm::StringRef text, std::vector<std::string>& names) {
    llvm::SmallVector<llvm::StringRef, 8> parts;
    text.split(parts, ';', -1, false);
    for (const llvm::StringRef part : parts) {
        const std::string name = trimmed(part);
        if (!name.empty()) {
            names.push_back(name);
        }
    }
}

[[nodiscard]] bool read_settings(Settings& settings) {
    if (mode_option == "check") {
        settings.mode = Mode::check;
    } else if (mode_option == "collect") {
        settings.mode = Mode::collect;
    } else if (mode_option == "fix") {
        settings.mode = Mode::fix;
    } else {
        llvm::errs() << "stxc_rewrite: --mode is check, collect or fix\n";
        return false;
    }
    llvm::SmallVector<llvm::StringRef, 4> rules;
    llvm::StringRef(rules_option).split(rules, ',', -1, false);
    for (const llvm::StringRef rule : rules) {
        if (rule == "comma") {
            settings.comma = true;
        } else if (rule == "public-data") {
            settings.public_data = true;
        } else if (rule == "integer") {
            settings.integer = true;
        } else if (rule == "narrow-multiply") {
            settings.narrow_multiply = true;
        } else if (rule == "array-decay") {
            settings.array_decay = true;
        } else if (rule == "dangerous-conversion") {
            settings.dangerous_conversion = true;
        } else if (rule == "virtual-base") {
            settings.virtual_base = true;
        } else if (rule == "cond-init") {
            settings.cond_init = true;
        } else if (rule == "managed-profile") {
            settings.managed_profile = true;
        } else {
            llvm::errs() << "stxc_rewrite: unknown rule " << rule << "\n";
            return false;
        }
    }
    std::vector<std::string> lines;
    if (!read_lines(paths_option, lines)) {
        llvm::errs() << "stxc_rewrite: cannot read " << paths_option << "\n";
        return false;
    }
    for (const std::string& line : lines) {
        const llvm::StringRef text(line);
        if (text.starts_with("root ")) {
            settings.root = trimmed(text.drop_front(5U));
        } else if (text.starts_with("scope ")) {
            settings.scope_directories.push_back(trimmed(text.drop_front(6U)));
        } else if (text.starts_with("exempt ")) {
            settings.exempt_paths.push_back(trimmed(text.drop_front(7U)));
        } else if (text.starts_with("exempt-suffix ")) {
            settings.exempt_suffixes.push_back(trimmed(text.drop_front(14U)));
        }
    }
    if (settings.root.empty()) {
        llvm::errs() << "stxc_rewrite: the scope file names no root\n";
        return false;
    }
    llvm::SmallVector<llvm::StringRef, 8> pairs;
    llvm::StringRef(spelling_option).split(pairs, ';', -1, false);
    for (const llvm::StringRef pair : pairs) {
        const std::pair<llvm::StringRef, llvm::StringRef> halves = pair.split('=');
        settings.spellings[trimmed(halves.first)] = trimmed(halves.second);
    }
    settings.alias_namespace = alias_namespace_option;
    split_names(decay_helpers_option, settings.decay_helpers);
    split_names(extent_checks_option, settings.extent_checks);
    split_names(virtual_base_helpers_option, settings.virtual_base_helpers);
    if (!names_option.empty()) {
        std::vector<std::string> names;
        if (!read_lines(names_option, names)) {
            llvm::errs() << "stxc_rewrite: cannot read " << names_option << "\n";
            return false;
        }
        for (const std::string& name : names) {
            const std::string usr = trimmed(llvm::StringRef(name).split('\t').first);
            if (!usr.empty()) {
                settings.class_names.insert(usr);
            }
        }
    }
    if (settings.mode == Mode::fix && export_fixes_option.empty()) {
        llvm::errs() << "stxc_rewrite: fix mode needs --export-fixes\n";
        return false;
    }
    return true;
}

[[nodiscard]] bool path_under(llvm::StringRef relative, llvm::StringRef prefix) {
    while (prefix.ends_with("/")) {
        prefix = prefix.drop_back();
    }
    const bool result = relative == prefix || (relative.starts_with(prefix) && relative.size() > prefix.size()
                                               && relative[prefix.size()] == '/');
    return result;
}

// The basic integer types the rule covers, by builtin kind; "" for the rest.
[[nodiscard]] llvm::StringRef integer_name(const clang::BuiltinType::Kind kind) {
    switch (kind) {
    case clang::BuiltinType::Int:
        return "int";
    case clang::BuiltinType::UInt:
        return "unsigned int";
    case clang::BuiltinType::Short:
        return "short";
    case clang::BuiltinType::UShort:
        return "unsigned short";
    case clang::BuiltinType::Long:
        return "long";
    case clang::BuiltinType::ULong:
        return "unsigned long";
    case clang::BuiltinType::LongLong:
        return "long long";
    case clang::BuiltinType::ULongLong:
        return "unsigned long long";
    default:
        return "";
    }
}

// Whether `text` is only integer keywords (signed, unsigned, short, long, int).
[[nodiscard]] bool integer_keywords_only(llvm::StringRef text) {
    llvm::SmallVector<llvm::StringRef, 4> words;
    text.split(words, ' ', -1, false);
    if (words.empty()) {
        return false;
    }
    for (llvm::StringRef word : words) {
        word = word.trim();
        if (word.empty()) {
            continue;
        }
        if (word != "signed" && word != "unsigned" && word != "short" && word != "long" && word != "int") {
            return false;
        }
    }
    return true;
}

// The spelling each covered type gets must name that very type on this
// target: std::int32_t and stxlib::i32 are int only where int is 32 bits.
[[nodiscard]] bool target_matches_spellings(const clang::TargetInfo& target) {
    const bool result = target.getIntWidth() == 32U && target.getShortWidth() == 16U
                        && target.getLongLongWidth() == 64U
                        && target.getIntTypeByWidth(32U, true) == clang::TargetInfo::SignedInt
                        && target.getIntTypeByWidth(16U, true) == clang::TargetInfo::SignedShort;
    return result;
}

// Where a site is and whether the run reports it: the scope file's root,
// scope directories and exemptions, applied to the file a location is in.
class SiteScope {
public:
    SiteScope(clang::SourceManager& source_manager, const Settings& settings, Output& output)
        : source_manager_(source_manager), settings_(settings), output_(output) {}

    [[nodiscard]] std::string path_of(const clang::FileID file) {
        const std::map<clang::FileID, std::string>::const_iterator found = file_paths_.find(file);
        if (found != file_paths_.end()) {
            return (*found).second;
        }
        std::string result;
        const clang::OptionalFileEntryRef entry = source_manager_.getFileEntryRefForID(file);
        if (entry) {
            const llvm::StringRef real = (*entry).getFileEntry().tryGetRealPathName();
            llvm::SmallString<256> path(real.empty() ? (*entry).getName() : real);
            static_cast<void>(llvm::sys::fs::make_absolute(path));
            llvm::sys::path::remove_dots(path, true);
            result = std::string(path.str());
        }
        file_paths_[file] = result;
        return result;
    }

    // Whether the file holding `location` is in scope: under the root and a
    // scope directory, and under no exempt path.
    [[nodiscard]] bool writable(const clang::SourceLocation location) {
        const clang::FileID file = source_manager_.getFileID(source_manager_.getSpellingLoc(location));
        const std::map<clang::FileID, bool>::const_iterator found = writable_files_.find(file);
        if (found != writable_files_.end()) {
            return (*found).second;
        }
        bool result = false;
        const std::string relative = relative_path(file);
        if (!relative.empty()) {
            result = scanned(relative);
            for (const std::string& exempt : settings_.exempt_paths) {
                result = result && !path_under(relative, exempt);
            }
            for (const std::string& suffix : settings_.exempt_suffixes) {
                result = result && !llvm::StringRef(relative).ends_with(suffix);
            }
        }
        writable_files_[file] = result;
        return result;
    }

    // The file location a finding is placed at: a macro argument where it
    // was written, a macro body at the macro's use.
    [[nodiscard]] clang::SourceLocation site_of(const clang::SourceLocation location) const {
        if (location.isInvalid() || !location.isMacroID()) {
            return location;
        }
        return source_manager_.getFileLoc(location);
    }

    // `path:line:column` of a file location in scope, otherwise "".
    [[nodiscard]] std::string where(const clang::SourceLocation location) {
        if (location.isInvalid() || location.isMacroID() || !writable(location)) {
            return "";
        }
        const clang::PresumedLoc presumed = source_manager_.getPresumedLoc(location, false);
        if (presumed.isInvalid()) {
            return "";
        }
        const std::string path = path_of(source_manager_.getFileID(location));
        std::string line;
        llvm::raw_string_ostream stream(line);
        stream << path << ":" << presumed.getLine() << ":" << presumed.getColumn();
        return stream.str();
    }

    void report(const clang::SourceLocation location, llvm::StringRef rule, const std::string& message) {
        const std::string place = where(location);
        if (place.empty()) {
            return;
        }
        output_.findings.insert(place + ": warning: " + message + " [stxc-" + rule.str() + "]");
    }

private:
    clang::SourceManager& source_manager_;
    const Settings& settings_;
    Output& output_;
    std::map<clang::FileID, std::string> file_paths_;
    std::map<clang::FileID, bool> writable_files_;

    // The file's path relative to the root, or "" when it is not under it.
    [[nodiscard]] std::string relative_path(const clang::FileID file) {
        const std::string path = path_of(file);
        const llvm::StringRef text(path);
        const std::string prefix = settings_.root + "/";
        if (!text.starts_with(prefix)) {
            return "";
        }
        return text.drop_front(prefix.size()).str();
    }

    [[nodiscard]] bool scanned(llvm::StringRef relative) const {
        bool result = false;
        for (const std::string& directory : settings_.scope_directories) {
            result = result || path_under(relative, directory);
        }
        return result;
    }
};

// The rules' visitor, and the scope and report of the cond-init trace.
class Visitor : public clang::RecursiveASTVisitor<Visitor>, public stxc_cond_init::Sink {
public:
    Visitor(clang::ASTContext& context, const Settings& settings, Output& output)
        : context_(context), source_manager_(context.getSourceManager()), settings_(settings), output_(output),
          spellings_valid_(target_matches_spellings(context.getTargetInfo())),
          sites_(context.getSourceManager(), settings, output) {}

    [[nodiscard]] bool in_scope(const clang::SourceLocation location) override {
        const bool result = location.isValid() && writable(location);
        return result;
    }

    void count(llvm::StringRef key, const std::uint64_t amount) override {
        output_.coverage[key.str()] += amount;
    }

    bool TraverseLinkageSpecDecl(clang::LinkageSpecDecl* declaration) {
        const bool c_linkage = (*declaration).getLanguage() == clang::LinkageSpecLanguageIDs::C;
        if (c_linkage) {
            ++c_linkage_depth_;
        }
        const bool result = clang::RecursiveASTVisitor<Visitor>::TraverseLinkageSpecDecl(declaration);
        if (c_linkage) {
            --c_linkage_depth_;
        }
        return result;
    }

    bool TraverseNamespaceDecl(clang::NamespaceDecl* declaration) {
        const bool alias_home = !settings_.alias_namespace.empty()
                                && (*declaration).getName() == settings_.alias_namespace
                                && (*(*(*declaration).getParent()).getRedeclContext()).isTranslationUnit();
        if (alias_home) {
            ++alias_depth_;
        }
        const bool result = clang::RecursiveASTVisitor<Visitor>::TraverseNamespaceDecl(declaration);
        if (alias_home) {
            --alias_depth_;
        }
        return result;
    }

    // An alias declaring one of the spellings' own names: its underlying
    // type is the definition the spelling stands for, so the integer rule
    // leaves every type written in it alone.
    bool TraverseTypedefDecl(clang::TypedefDecl* declaration) {
        const bool definition = settings_.integer && defines_spelling((*declaration).getName());
        if (definition) {
            ++spelling_definition_depth_;
        }
        const bool result = clang::RecursiveASTVisitor<Visitor>::TraverseTypedefDecl(declaration);
        if (definition) {
            --spelling_definition_depth_;
        }
        return result;
    }

    bool TraverseTypeAliasDecl(clang::TypeAliasDecl* declaration) {
        const bool definition = settings_.integer && defines_spelling((*declaration).getName());
        if (definition) {
            ++spelling_definition_depth_;
        }
        const bool result = clang::RecursiveASTVisitor<Visitor>::TraverseTypeAliasDecl(declaration);
        if (definition) {
            --spelling_definition_depth_;
        }
        return result;
    }

    bool VisitBinaryOperator(clang::BinaryOperator* expression) {
        if (settings_.comma && (*expression).getOpcode() == clang::BO_Comma) {
            report((*expression).getOperatorLoc(), "comma", "the comma operator");
        }
        return true;
    }

    bool VisitCXXOperatorCallExpr(clang::CXXOperatorCallExpr* expression) {
        if (settings_.comma && (*expression).getOperator() == clang::OO_Comma) {
            report((*expression).getOperatorLoc(), "comma", "an overloaded comma operator");
        }
        return true;
    }

    bool VisitFunctionDecl(clang::FunctionDecl* function) {
        if (settings_.integer && (*function).isMain()) {
            // main's int is the language's, not a choice.
            const clang::SourceLocation end = (*function).hasBody() ? (*(*function).getBody()).getBeginLoc()
                                                                  : (*function).getEndLoc();
            skipped_ranges_.emplace_back((*function).getBeginLoc(), end);
        }
        return true;
    }

    bool VisitCXXRecordDecl(clang::CXXRecordDecl* record) {
        if (!settings_.public_data || (*record).isLambda() || (*record).isImplicit()) {
            return true;
        }
        const clang::ClassTemplateSpecializationDecl* specialization =
            llvm::dyn_cast<clang::ClassTemplateSpecializationDecl>(record);
        if (specialization != nullptr) {
            if ((*specialization).getSpecializationKind() != clang::TSK_ExplicitSpecialization) {
                return true;
            }
        }
        if ((*record).isThisDeclarationADefinition() && (*record).isClass() && has_public_data(*record)) {
            const std::string name = (*record).getQualifiedNameAsString();
            report((*record).getLocation(), "public-data", "class " + name + " has public data: make it a struct");
            if (convertible(*record)) {
                const std::string usr = usr_of(*record);
                if (!usr.empty()) {
                    output_.candidates.insert(usr + "\t" + name);
                }
            }
        }
        if (settings_.mode == Mode::fix && in_class_names(*record)) {
            convert_declaration(*record);
        }
        return true;
    }

    bool VisitTypeLoc(clang::TypeLoc type_location) {
        if (!settings_.public_data || settings_.mode != Mode::fix || settings_.class_names.empty()) {
            return true;
        }
        const clang::CXXRecordDecl* record = (*type_location.getType()).getAsCXXRecordDecl();
        if (record == nullptr || !in_class_names(*record)) {
            return true;
        }
        // An elaborated mention (`class Name`, `friend class Name;`): its
        // keyword sits at the location's start, or just before the name.
        const clang::SourceLocation start = type_location.getBeginLoc();
        if (start.isInvalid() || start.isMacroID() || !writable(start)) {
            return true;
        }
        if (token_text(start) == "class") {
            add_edit(start, 5U, "struct");
            return true;
        }
        bool invalid = false;
        const std::pair<clang::FileID, unsigned> decomposed = source_manager_.getDecomposedLoc(start);
        const llvm::StringRef buffer = source_manager_.getBufferData(decomposed.first, &invalid);
        if (invalid) {
            return true;
        }
        std::size_t position = decomposed.second;
        while (position > 0U && (buffer[position - 1U] == ' ' || buffer[position - 1U] == '\t'
                                 || buffer[position - 1U] == '\n' || buffer[position - 1U] == '\r')) {
            --position;
        }
        if (position >= 5U && buffer.substr(position - 5U, 5U) == "class"
            && (position == 5U || !clang::isAsciiIdentifierContinue(buffer[position - 6U]))) {
            add_edit(start.getLocWithOffset(-static_cast<int>(decomposed.second - (position - 5U))), 5U, "struct");
        }
        return true;
    }

    bool VisitForStmt(clang::ForStmt* loop) {
        if (!settings_.integer) {
            return true;
        }
        const clang::DeclStmt* initial = llvm::dyn_cast_or_null<clang::DeclStmt>((*loop).getInit());
        if (initial == nullptr || !(*initial).isSingleDecl()) {
            return true;
        }
        const clang::VarDecl* counter = llvm::dyn_cast<clang::VarDecl>((*initial).getSingleDecl());
        if (counter == nullptr || (*counter).getTypeSourceInfo() == nullptr) {
            return true;
        }
        const clang::BuiltinTypeLoc written =
            (*(*counter).getTypeSourceInfo()).getTypeLoc().getUnqualifiedLoc().getAs<clang::BuiltinTypeLoc>();
        if (written.isNull() || integer_name((*written.getTypePtr()).getKind()).empty()) {
            return true;
        }
        const clang::SourceLocation key = written.getBeginLoc();
        if (key.isInvalid() || key.isMacroID() || !writable(key)) {
            return true;
        }
        if (counts_down(*loop, *counter)) {
            handled_.insert(key.getRawEncoding());
            report(key, "integer-count-down", "a count-down loop counter: choose its type by hand");
            return true;
        }
        if (!size_bounded(*loop, *counter)) {
            return true;
        }
        handled_.insert(key.getRawEncoding());
        if (!steps_by_one(*loop, *counter) || !starts_at_literal(*counter)) {
            report(key, "integer-step", "a container loop counter that does not start at a literal and step by "
                                        "one: choose its type by hand");
            return true;
        }
        if (!uses_are_sizes(*loop, *counter)) {
            report(key, "integer-counter-use", "a container loop counter used as other than an index, a size or "
                                               "a comparison (subtracted, stored or passed on): choose its type "
                                               "by hand");
            return true;
        }
        rewrite_integer(written, "size", "a container loop counter: the size type");
        return true;
    }

    bool VisitBuiltinTypeLoc(clang::BuiltinTypeLoc type_location) {
        if (!settings_.integer) {
            return true;
        }
        const llvm::StringRef name = integer_name((*type_location.getTypePtr()).getKind());
        const clang::SourceLocation start = type_location.getBeginLoc();
        if (name.empty() || start.isInvalid() || start.isMacroID() || !writable(start)) {
            return true;
        }
        if (handled_.count(start.getRawEncoding()) != 0U || c_linkage_depth_ > 0 || spelling_definition_depth_ > 0
            || in_skipped_range(start)) {
            return true;
        }
        rewrite_integer(type_location, name, "a basic integer type");
        return true;
    }

private:
    clang::ASTContext& context_;
    clang::SourceManager& source_manager_;
    const Settings& settings_;
    Output& output_;
    bool spellings_valid_ = false;
    int c_linkage_depth_ = 0;
    int alias_depth_ = 0;
    int spelling_definition_depth_ = 0;
    std::set<clang::SourceLocation::UIntTy> handled_;
    std::vector<std::pair<clang::SourceLocation, clang::SourceLocation>> skipped_ranges_;
    SiteScope sites_;

    [[nodiscard]] std::string path_of(const clang::FileID file) {
        return sites_.path_of(file);
    }

    [[nodiscard]] bool writable(const clang::SourceLocation location) {
        return sites_.writable(location);
    }

    void report(const clang::SourceLocation location, llvm::StringRef rule, const std::string& message) override {
        sites_.report(location, rule, message);
    }

    void add_edit(const clang::SourceLocation location, const unsigned length, const std::string& text) {
        if (settings_.mode != Mode::fix) {
            return;
        }
        const clang::FileID file = source_manager_.getFileID(location);
        Edit edit;
        edit.path = path_of(file);
        edit.offset = source_manager_.getFileOffset(location);
        edit.length = length;
        edit.text = text;
        if (!edit.path.empty()) {
            output_.edits.insert(edit);
        }
    }

    [[nodiscard]] llvm::StringRef token_text(const clang::SourceLocation location) const {
        const clang::CharSourceRange range = clang::CharSourceRange::getTokenRange(location, location);
        return clang::Lexer::getSourceText(range, source_manager_, context_.getLangOpts());
    }

    [[nodiscard]] std::string usr_of(const clang::CXXRecordDecl& record) const {
        llvm::SmallString<128> buffer;
        if (clang::index::generateUSRForDecl(record.getCanonicalDecl(), buffer)) {
            return "";
        }
        return std::string(buffer.str());
    }

    [[nodiscard]] bool in_class_names(const clang::CXXRecordDecl& record) const {
        if (settings_.class_names.empty()) {
            return false;
        }
        const std::string usr = usr_of(record);
        const bool result = !usr.empty() && settings_.class_names.count(usr) != 0U;
        return result;
    }

    [[nodiscard]] static bool has_public_data(const clang::CXXRecordDecl& record) {
        for (const clang::FieldDecl* field : record.fields()) {
            if (!(*field).isImplicit() && (*field).getAccess() == clang::AS_public) {
                return true;
            }
        }
        return false;
    }

    // Whether the fix may convert the class: not a template or a
    // specialization, written with `class` outside a macro, in scope.
    [[nodiscard]] bool convertible(const clang::CXXRecordDecl& record) {
        if (record.getDescribedClassTemplate() != nullptr || llvm::isa<clang::ClassTemplateSpecializationDecl>(record)
            || record.isDependentContext() || !context_.getLangOpts().CPlusPlus || context_.getLangOpts().ObjC) {
            return false;
        }
        const clang::SourceLocation keyword = record.getBeginLoc();
        const bool result = keyword.isValid() && !keyword.isMacroID() && writable(keyword)
                            && token_text(keyword) == "class";
        return result;
    }

    // One declaration of a converted class: its keyword becomes `struct`;
    // the definition keeps its members' and bases' access explicit.
    void convert_declaration(const clang::CXXRecordDecl& record) {
        const clang::SourceLocation keyword = record.getBeginLoc();
        if (keyword.isInvalid() || keyword.isMacroID() || !writable(keyword) || token_text(keyword) != "class") {
            return;
        }
        add_edit(keyword, 5U, "struct");
        if (!record.isThisDeclarationADefinition()) {
            return;
        }
        for (const clang::CXXBaseSpecifier& base : record.bases()) {
            if (base.getAccessSpecifierAsWritten() == clang::AS_none && base.getBeginLoc().isValid()
                && !base.getBeginLoc().isMacroID()) {
                add_edit(base.getBeginLoc(), 0U, "private ");
            }
        }
        bool needs_private = false;
        for (const clang::Decl* member : record.decls()) {
            if ((*member).isImplicit()) {
                continue;
            }
            needs_private = !llvm::isa<clang::AccessSpecDecl>(member);
            break;
        }
        const clang::SourceLocation brace = record.getBraceRange().getBegin();
        if (needs_private && brace.isValid() && !brace.isMacroID()) {
            add_edit(brace.getLocWithOffset(1), 0U, "\nprivate:");
        }
    }

    [[nodiscard]] bool in_skipped_range(const clang::SourceLocation location) const {
        for (const std::pair<clang::SourceLocation, clang::SourceLocation>& range : skipped_ranges_) {
            if (!source_manager_.isBeforeInTranslationUnit(location, range.first)
                && source_manager_.isBeforeInTranslationUnit(location, range.second)) {
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] static bool refers_to(const clang::Expr* expression, const clang::VarDecl& variable) {
        if (expression == nullptr) {
            return false;
        }
        const clang::DeclRefExpr* reference = llvm::dyn_cast<clang::DeclRefExpr>((*expression).IgnoreParenImpCasts());
        const bool result = reference != nullptr && (*reference).getDecl() == &variable;
        return result;
    }

    [[nodiscard]] bool size_typed(const clang::Expr* expression) const {
        if (expression == nullptr) {
            return false;
        }
        const clang::QualType type = (*(*expression).IgnoreParenImpCasts()).getType();
        if (type.isNull() || (*type).isDependentType()) {
            return false;
        }
        const bool result = context_.hasSameUnqualifiedType(type.getNonReferenceType(), context_.getSizeType());
        return result;
    }

    [[nodiscard]] bool counts_down(const clang::ForStmt& loop, const clang::VarDecl& counter) const {
        if (const clang::UnaryOperator* step = llvm::dyn_cast_or_null<clang::UnaryOperator>(loop.getInc())) {
            if ((*step).isDecrementOp() && refers_to((*step).getSubExpr(), counter)) {
                return true;
            }
        }
        if (const clang::CompoundAssignOperator* step =
                llvm::dyn_cast_or_null<clang::CompoundAssignOperator>(loop.getInc())) {
            if ((*step).getOpcode() == clang::BO_SubAssign && refers_to((*step).getLHS(), counter)) {
                return true;
            }
        }
        if (const clang::BinaryOperator* condition = llvm::dyn_cast_or_null<clang::BinaryOperator>(loop.getCond())) {
            const clang::BinaryOperatorKind kind = (*condition).getOpcode();
            if ((kind == clang::BO_GE || kind == clang::BO_GT) && refers_to((*condition).getLHS(), counter)) {
                return true;
            }
            if ((kind == clang::BO_LE || kind == clang::BO_LT) && refers_to((*condition).getRHS(), counter)) {
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] bool size_bounded(const clang::ForStmt& loop, const clang::VarDecl& counter) const {
        const clang::BinaryOperator* condition = llvm::dyn_cast_or_null<clang::BinaryOperator>(loop.getCond());
        if (condition == nullptr) {
            return false;
        }
        const clang::BinaryOperatorKind kind = (*condition).getOpcode();
        const bool forward = (kind == clang::BO_LT || kind == clang::BO_NE || kind == clang::BO_LE)
                             && refers_to((*condition).getLHS(), counter) && size_typed((*condition).getRHS());
        const bool reversed = (kind == clang::BO_GT || kind == clang::BO_NE || kind == clang::BO_GE)
                              && refers_to((*condition).getRHS(), counter) && size_typed((*condition).getLHS());
        return forward || reversed;
    }

    [[nodiscard]] static bool steps_by_one(const clang::ForStmt& loop, const clang::VarDecl& counter) {
        const clang::UnaryOperator* step = llvm::dyn_cast_or_null<clang::UnaryOperator>(loop.getInc());
        const bool result = step != nullptr && (*step).isIncrementOp() && refers_to((*step).getSubExpr(), counter);
        return result;
    }

    [[nodiscard]] static bool starts_at_literal(const clang::VarDecl& counter) {
        const clang::Expr* initial = counter.getInit();
        if (initial == nullptr) {
            return false;
        }
        const clang::IntegerLiteral* literal = llvm::dyn_cast<clang::IntegerLiteral>((*initial).IgnoreParenImpCasts());
        return literal != nullptr;
    }

    // The nearest parent of `expression` that is not a parenthesis or an
    // implicit cast, and the child of it that holds `expression`.
    [[nodiscard]] std::pair<const clang::Stmt*, const clang::Expr*> meaningful_parent(
        const clang::Expr* expression) const {
        const clang::Expr* child = expression;
        while (true) {
            const clang::DynTypedNodeList parents = context_.getParents(*child);
            if (parents.empty()) {
                return {nullptr, child};
            }
            const clang::Stmt* parent = parents[0].get<clang::Stmt>();
            if (parent == nullptr) {
                return {nullptr, child};
            }
            const clang::Expr* parent_expression = llvm::dyn_cast<clang::Expr>(parent);
            if (parent_expression != nullptr
                && (llvm::isa<clang::ImplicitCastExpr>(parent_expression)
                    || llvm::isa<clang::ParenExpr>(parent_expression))) {
                child = parent_expression;
                continue;
            }
            return {parent, child};
        }
    }

    [[nodiscard]] bool parameter_is_size(const clang::FunctionDecl* function, const unsigned index) const {
        if (function == nullptr || index >= (*function).getNumParams()) {
            return false;
        }
        const clang::QualType type = (*(*function).getParamDecl(index)).getType().getNonReferenceType();
        const bool result = !(*type).isDependentType()
                            && context_.hasSameUnqualifiedType(type, context_.getSizeType());
        return result;
    }

    // Whether one use of the counter stays a size after the rewrite: an
    // index, a size-typed argument, or a comparison with a size or literal.
    [[nodiscard]] bool use_is_size(const clang::DeclRefExpr& use) const {
        const std::pair<const clang::Stmt*, const clang::Expr*> found = meaningful_parent(&use);
        const clang::Stmt* parent = found.first;
        const clang::Expr* child = found.second;
        if (parent == nullptr) {
            return false;
        }
        if (const clang::ArraySubscriptExpr* subscript = llvm::dyn_cast<clang::ArraySubscriptExpr>(parent)) {
            return (*subscript).getIdx() == child;
        }
        if (const clang::CXXOperatorCallExpr* call = llvm::dyn_cast<clang::CXXOperatorCallExpr>(parent)) {
            if ((*call).getOperator() == clang::OO_Subscript && (*call).getNumArgs() == 2U
                && (*call).getArg(1U) == child) {
                const clang::CXXMethodDecl* method =
                    llvm::dyn_cast_or_null<clang::CXXMethodDecl>((*call).getDirectCallee());
                return parameter_is_size(method, 0U);
            }
            return false;
        }
        if (const clang::CallExpr* call = llvm::dyn_cast<clang::CallExpr>(parent)) {
            for (unsigned index = 0U; index < (*call).getNumArgs(); ++index) {
                if ((*call).getArg(index) == child) {
                    return parameter_is_size((*call).getDirectCallee(), index);
                }
            }
            return false;
        }
        if (const clang::BinaryOperator* comparison = llvm::dyn_cast<clang::BinaryOperator>(parent)) {
            if (!(*comparison).isComparisonOp()) {
                return false;
            }
            const clang::Expr* other =
                (*comparison).getLHS() == child ? (*comparison).getRHS() : (*comparison).getLHS();
            const bool literal = llvm::isa<clang::IntegerLiteral>((*other).IgnoreParenImpCasts());
            return literal || size_typed(other);
        }
        return false;
    }

    // Collects the counter's uses in a loop's body.
    class UseCollector : public clang::RecursiveASTVisitor<UseCollector> {
    public:
        explicit UseCollector(const clang::VarDecl& counter) : counter_(counter) {}

        bool VisitDeclRefExpr(clang::DeclRefExpr* reference) {
            if ((*reference).getDecl() == &counter_) {
                uses.push_back(reference);
            }
            return true;
        }

        std::vector<const clang::DeclRefExpr*> uses;

    private:
        const clang::VarDecl& counter_;
    };

    [[nodiscard]] bool uses_are_sizes(const clang::ForStmt& loop, const clang::VarDecl& counter) const {
        UseCollector collector(counter);
        collector.TraverseStmt(const_cast<clang::Stmt*>(loop.getBody()));
        for (const clang::DeclRefExpr* use : collector.uses) {
            if (!use_is_size(*use)) {
                return false;
            }
        }
        return true;
    }

    // Whether `name` is a spelling's own name, its last component: i32 for
    // "i32", int32_t for "std::int32_t".
    [[nodiscard]] bool defines_spelling(llvm::StringRef name) const {
        if (name.empty()) {
            return false;
        }
        for (const std::pair<const std::string, std::string>& entry : settings_.spellings) {
            const llvm::StringRef spelling(entry.second);
            const std::size_t separator = spelling.rfind("::");
            const llvm::StringRef last =
                separator == llvm::StringRef::npos ? spelling : spelling.drop_front(separator + 2U);
            if (last == name) {
                return true;
            }
        }
        return false;
    }

    // The spelling of `name` here: bare inside the alias namespace,
    // qualified outside it; "" when the run has none for it.
    [[nodiscard]] std::string spelling_for(llvm::StringRef name) const {
        const std::map<std::string, std::string>::const_iterator found = settings_.spellings.find(name.str());
        if (found == settings_.spellings.end() || (*found).second.empty()) {
            return "";
        }
        if (settings_.alias_namespace.empty() || alias_depth_ > 0) {
            return (*found).second;
        }
        return settings_.alias_namespace + "::" + (*found).second;
    }

    void rewrite_integer(const clang::BuiltinTypeLoc type_location, llvm::StringRef name, llvm::StringRef what) {
        const clang::SourceLocation start = type_location.getBeginLoc();
        const clang::CharSourceRange range = clang::CharSourceRange::getTokenRange(type_location.getSourceRange());
        const llvm::StringRef written = clang::Lexer::getSourceText(range, source_manager_, context_.getLangOpts());
        if (written.empty() || !integer_keywords_only(written) || range.getEnd().isMacroID()) {
            report(start, "integer-spelling", "a basic integer type spelled with something between its "
                                              "keywords: rewrite it by hand");
            return;
        }
        const std::string spelling = spelling_for(name);
        if (spelling.empty()) {
            report(start, "integer-platform", "`" + written.str() + "` has no fixed-width spelling here (its "
                                              "width differs between targets): choose one by hand");
            return;
        }
        if (!spellings_valid_) {
            report(start, "integer-platform", "this target's integer widths do not match the spellings");
            return;
        }
        report(start, "integer", what.str() + ": `" + written.str() + "` is `" + spelling + "`");
        const std::pair<clang::FileID, unsigned> begin = source_manager_.getDecomposedLoc(range.getBegin());
        const std::pair<clang::FileID, unsigned> end = source_manager_.getDecomposedLoc(
            clang::Lexer::getLocForEndOfToken(range.getEnd(), 0U, source_manager_, context_.getLangOpts()));
        if (begin.first != end.first || end.second <= begin.second) {
            return;
        }
        add_edit(range.getBegin(), end.second - begin.second, spelling);
    }
};

// A declaration's qualified name without template arguments, inline or
// anonymous namespaces: stxlib::View::View for every View<Element>'s
// constructor, the form the helper lists use.
[[nodiscard]] std::string plain_name(const clang::NamedDecl& declaration) {
    std::vector<std::string> parts;
    parts.push_back(declaration.getNameAsString());
    const clang::DeclContext* context = declaration.getDeclContext();
    while (context != nullptr && !(*context).isTranslationUnit()) {
        const clang::NamespaceDecl* space = llvm::dyn_cast<clang::NamespaceDecl>(context);
        const clang::NamedDecl* named = llvm::dyn_cast<clang::NamedDecl>(context);
        const bool skipped = named == nullptr || (space != nullptr && ((*space).isInline()
                                                                        || (*space).isAnonymousNamespace()));
        if (!skipped) {
            const std::string name = (*named).getNameAsString();
            if (!name.empty()) {
                parts.push_back(name);
            }
        }
        context = (*context).getParent();
    }
    std::string result;
    for (std::vector<std::string>::const_reverse_iterator part = parts.crbegin(); part != parts.crend(); ++part) {
        if (!result.empty()) {
            result += "::";
        }
        result += *part;
    }
    return result;
}

// Whether `name` is one of `helpers`: equal, or under an entry ending in ::*.
[[nodiscard]] bool helper_named(const std::string& name, const std::vector<std::string>& helpers) {
    for (const std::string& helper : helpers) {
        const llvm::StringRef entry(helper);
        if (entry.ends_with("::*")) {
            if (llvm::StringRef(name).starts_with(entry.drop_back(1U))) {
                return true;
            }
        } else if (name == helper) {
            return true;
        }
    }
    return false;
}

// The class a type names, through a reference, or null.
[[nodiscard]] const clang::CXXRecordDecl* record_of(const clang::QualType type) {
    if (type.isNull()) {
        return nullptr;
    }
    return (*type.getNonReferenceType()).getAsCXXRecordDecl();
}

// Whether a class carries a gsl attribute, written or inferred by clang;
// a specialization is judged by its primary template, as -Wdangling
// judges it.
template <typename Attribute>
[[nodiscard]] bool record_marked(const clang::CXXRecordDecl& record) {
    const clang::ClassTemplateSpecializationDecl* specialization =
        llvm::dyn_cast<clang::ClassTemplateSpecializationDecl>(&record);
    if (specialization == nullptr) {
        return record.hasAttr<Attribute>();
    }
    const clang::CXXRecordDecl* primary = (*(*specialization).getSpecializedTemplate()).getTemplatedDecl();
    const bool result = record.hasAttr<Attribute>() || (primary != nullptr && (*primary).hasAttr<Attribute>());
    return result;
}

// Whether a class is a non-owning view: marked gsl::Pointer, or one of the
// standard, STXlib and GUI.Forms views by name (the borrow types are not
// marked in every build).
[[nodiscard]] bool view_class(const clang::CXXRecordDecl& record) {
    if (record_marked<clang::PointerAttr>(record)) {
        return true;
    }
    const std::string name = plain_name(record);
    const bool result = name == "std::span" || name == "std::basic_string_view" || name == "stxlib::View"
                        || name == "stxlib::MutableView" || name == "stxlib::TextView"
                        || name == "gui_forms::BasicBorrowedSpan" || name == "gui_forms::BorrowedText"
                        || name == "gui_forms::BorrowedPointer";
    return result;
}

// Whether any declaration of a function marks its first parameter, or its
// object (an attribute after the parameter list), lifetimebound.
[[nodiscard]] bool lifetimebound_source(const clang::FunctionDecl& function, const bool object) {
    for (const clang::FunctionDecl* declaration : function.redecls()) {
        if (!object) {
            if ((*declaration).getNumParams() > 0U
                && (*(*declaration).getParamDecl(0U)).hasAttr<clang::LifetimeBoundAttr>()) {
                return true;
            }
            continue;
        }
        const clang::TypeSourceInfo* written = (*declaration).getTypeSourceInfo();
        if (written == nullptr) {
            continue;
        }
        clang::AttributedTypeLoc attributed = (*written).getTypeLoc().getAsAdjusted<clang::AttributedTypeLoc>();
        while (!attributed.isNull()) {
            if (attributed.getAttrAs<clang::LifetimeBoundAttr>() != nullptr) {
                return true;
            }
            attributed = attributed.getModifiedLoc().getAsAdjusted<clang::AttributedTypeLoc>();
        }
    }
    return false;
}

// Whether an expression is a temporary of class type: what a reference
// parameter or an object argument binds to that ends with the statement.
[[nodiscard]] bool temporary_object(const clang::Expr& expression) {
    const clang::Expr* current = expression.IgnoreParens();
    while (current != nullptr) {
        if (llvm::isa<clang::MaterializeTemporaryExpr>(current) || llvm::isa<clang::CXXBindTemporaryExpr>(current)) {
            return true;
        }
        const clang::ImplicitCastExpr* cast = llvm::dyn_cast<clang::ImplicitCastExpr>(current);
        if (cast == nullptr) {
            break;
        }
        current = (*(*cast).getSubExpr()).IgnoreParens();
    }
    const bool result = current != nullptr && (*current).isPRValue() && (*(*current).getType()).isRecordType();
    return result;
}

// A std::unique_ptr specialization, or null.
[[nodiscard]] const clang::ClassTemplateSpecializationDecl* unique_pointer(const clang::CXXRecordDecl* record) {
    const clang::ClassTemplateSpecializationDecl* specialization =
        llvm::dyn_cast_or_null<clang::ClassTemplateSpecializationDecl>(record);
    if (specialization == nullptr || plain_name(*specialization) != "std::unique_ptr"
        || (*specialization).getTemplateArgs().size() < 2U) {
        return nullptr;
    }
    return specialization;
}

// The class a template argument names, or null.
[[nodiscard]] const clang::CXXRecordDecl* argument_class(const clang::TemplateArgument& argument) {
    if (argument.getKind() != clang::TemplateArgument::Type) {
        return nullptr;
    }
    return (*argument.getAsType()).getAsCXXRecordDecl();
}

// The class whose object an expression carries the address of: a
// pointer's pointee, or what a std::unique_ptr owns; null otherwise.
[[nodiscard]] const clang::CXXRecordDecl* carried_class(const clang::Expr& expression) {
    const clang::QualType type = (*expression.IgnoreParenImpCasts()).getType();
    if (type.isNull()) {
        return nullptr;
    }
    if ((*type).isPointerType()) {
        return (*(*type).getPointeeType()).getAsCXXRecordDecl();
    }
    const clang::ClassTemplateSpecializationDecl* owner = unique_pointer(record_of(type));
    if (owner == nullptr) {
        return nullptr;
    }
    return argument_class((*owner).getTemplateArgs()[0U]);
}

// Whether a class's destructor is virtual: declared virtual, or not
// declared and a base's virtual (the implicit one then is).
[[nodiscard]] bool virtual_destructor(const clang::CXXRecordDecl& record) {
    std::vector<const clang::CXXRecordDecl*> pending;
    pending.push_back(&record);
    while (!pending.empty()) {
        const clang::CXXRecordDecl* definition = (*pending.back()).getDefinition();
        pending.pop_back();
        if (definition == nullptr) {
            continue;
        }
        const clang::CXXDestructorDecl* destructor = (*definition).getDestructor();
        if (destructor != nullptr) {
            if ((*destructor).isVirtual()) {
                return true;
            }
            continue;
        }
        for (const clang::CXXBaseSpecifier& base : (*definition).bases()) {
            const clang::CXXRecordDecl* parent = (*base.getType()).getAsCXXRecordDecl();
            if (parent != nullptr) {
                pending.push_back(parent);
            }
        }
    }
    return false;
}

// Whether a type is a pointer to a character type.
[[nodiscard]] bool character_pointer(const clang::QualType type) {
    const bool result = !type.isNull() && (*type).isPointerType() && (*(*type).getPointeeType()).isAnyCharacterType();
    return result;
}

// Whether a class is std::basic_string or std::basic_string_view.
[[nodiscard]] bool text_class(const clang::CXXRecordDecl* record) {
    if (record == nullptr) {
        return false;
    }
    const std::string name = plain_name(*record);
    const bool result = name == "std::basic_string" || name == "std::basic_string_view";
    return result;
}

// Whether a std::array has at least one element: its data() is then never
// null (a zero-length array's may be).
[[nodiscard]] bool nonempty_std_array(const clang::CXXRecordDecl& record) {
    const clang::ClassTemplateSpecializationDecl* specialization =
        llvm::dyn_cast<clang::ClassTemplateSpecializationDecl>(&record);
    if (specialization == nullptr || plain_name(record) != "std::array") {
        return false;
    }
    const clang::TemplateArgumentList& arguments = (*specialization).getTemplateArgs();
    const bool result = arguments.size() == 2U && arguments[1].getKind() == clang::TemplateArgument::Integral
                        && arguments[1].getAsIntegral().getBoolValue();
    return result;
}

// The return statements of one function body, without those of the lambdas,
// blocks and local classes it holds (they return from something else).
class ReturnedValues : public clang::RecursiveASTVisitor<ReturnedValues> {
public:
    explicit ReturnedValues(std::vector<const clang::ReturnStmt*>& found) : found_(found) {}

    bool VisitReturnStmt(clang::ReturnStmt* statement) {
        found_.push_back(statement);
        return true;
    }

    bool TraverseLambdaExpr(clang::LambdaExpr* lambda) {
        static_cast<void>(lambda);
        return true;
    }

    bool TraverseBlockExpr(clang::BlockExpr* block) {
        static_cast<void>(block);
        return true;
    }

    bool TraverseDecl(clang::Decl* declaration) {
        if (declaration != nullptr
            && (llvm::isa<clang::FunctionDecl>(declaration) || llvm::isa<clang::CXXRecordDecl>(declaration))) {
            return true;
        }
        return clang::RecursiveASTVisitor<ReturnedValues>::TraverseDecl(declaration);
    }

private:
    std::vector<const clang::ReturnStmt*>& found_;
};

// Whether a character pointer cannot be null (dangerous-conversion-null-text
// reports only a pointer that may be). It cannot be when it is:
// - a string literal or __func__, an array, c_str() or data() of a
//   std::basic_string, or data() of a non-empty std::array;
// - what() of std::exception or of a class derived from it (the standard
//   makes it a null-terminated string, and an override keeps that contract);
// - a call to a function marked returns_nonnull, or to one whose body this
//   unit holds, that no override can replace (not virtual, or final), and
//   whose every return is one of these (the `*_name(value)` tables);
// - a named pointer (a variable, or a member of this object) inside the arm
//   of a conditional or the right of && or || that has tested it against
//   null; inside the branch of an if that has; or after an if, earlier in
//   the same block, that leaves the block when it is null. The if forms
//   need the pointer itself const, so nothing sets it between the test and
//   the use;
// - a variable whose pointer is itself const (a parameter aside) and whose
//   initializer is one of these;
// - a conditional whose both arms are one of these.
// Anything else may be null: a parameter, a member, an element of an array
// of pointers (argv's included: its last element is null), getenv's answer.
class NonNullText final {
public:
    explicit NonNullText(clang::ASTContext& context) : context_(context) {}

    [[nodiscard]] bool safe(const clang::Expr& expression) {
        std::vector<const clang::Expr*> pending;
        pending.push_back(&expression);
        while (!pending.empty()) {
            const clang::Expr* current = (*pending.back()).IgnoreParens();
            pending.pop_back();
            bool array = false;
            const clang::ImplicitCastExpr* cast = llvm::dyn_cast<clang::ImplicitCastExpr>(current);
            while (cast != nullptr && !array) {
                array = (*cast).getCastKind() == clang::CK_ArrayToPointerDecay;
                current = (*(*cast).getSubExpr()).IgnoreParens();
                cast = llvm::dyn_cast<clang::ImplicitCastExpr>(current);
            }
            if (array || llvm::isa<clang::StringLiteral>(current) || llvm::isa<clang::PredefinedExpr>(current)) {
                continue;
            }
            const clang::ConditionalOperator* conditional = llvm::dyn_cast<clang::ConditionalOperator>(current);
            if (conditional != nullptr) {
                pending.push_back((*conditional).getTrueExpr());
                pending.push_back((*conditional).getFalseExpr());
                continue;
            }
            // A pointer variable's braces: `const char* const name{value}`.
            const clang::InitListExpr* braces = llvm::dyn_cast<clang::InitListExpr>(current);
            if (braces != nullptr && (*braces).getNumInits() == 1U) {
                pending.push_back((*braces).getInit(0U));
                continue;
            }
            const clang::CallExpr* call = llvm::dyn_cast<clang::CallExpr>(current);
            const bool answered = call != nullptr ? call_safe(*call) : (checked(*current) || initialized(*current));
            if (!answered) {
                return false;
            }
        }
        return true;
    }

private:
    clang::ASTContext& context_;
    // Per function (its canonical declaration): whether every return of its
    // body cannot be null, and the functions whose bodies are being read (a
    // function reached again through recursion is answered "may be null").
    std::map<const clang::FunctionDecl*, bool> answers_;
    std::set<const clang::FunctionDecl*> open_;
    // The variables whose initializers are being read (one reached again
    // through its own initializer is answered "may be null").
    std::set<const clang::VarDecl*> open_variables_;

    // Whether `use` names a variable whose pointer is itself const and whose
    // initializer cannot be null: nothing sets it after.
    [[nodiscard]] bool initialized(const clang::Expr& use) {
        const clang::DeclRefExpr* reference = llvm::dyn_cast<clang::DeclRefExpr>(use.IgnoreParenImpCasts());
        const clang::VarDecl* variable =
            reference == nullptr ? nullptr : llvm::dyn_cast<clang::VarDecl>((*reference).getDecl());
        if (variable == nullptr || llvm::isa<clang::ParmVarDecl>(variable) || !(*variable).getType().isConstQualified()
            || (*variable).getInit() == nullptr || open_variables_.count(variable) != 0U) {
            return false;
        }
        open_variables_.insert(variable);
        const bool result = safe(*(*variable).getInit());
        open_variables_.erase(variable);
        return result;
    }

    [[nodiscard]] bool call_safe(const clang::CallExpr& call) {
        const clang::CXXMemberCallExpr* member = llvm::dyn_cast<clang::CXXMemberCallExpr>(&call);
        const clang::CXXMethodDecl* method = member == nullptr ? nullptr : (*member).getMethodDecl();
        if (method != nullptr && (*method).getIdentifier() != nullptr) {
            const llvm::StringRef name = (*method).getName();
            const bool string_text = (name == "c_str" || name == "data")
                                     && plain_name(*(*method).getParent()) == "std::basic_string";
            const bool array_text = name == "data" && nonempty_std_array(*(*method).getParent());
            const bool exception_text = name == "what" && (*method).getNumParams() == 0U && exception_what(*method);
            if (string_text || array_text || exception_text) {
                return true;
            }
        }
        const clang::FunctionDecl* callee = call.getDirectCallee();
        const bool result = callee != nullptr && returns_text(*callee);
        return result;
    }

    // Whether `method` is std::exception::what or overrides it.
    [[nodiscard]] static bool exception_what(const clang::CXXMethodDecl& method) {
        std::vector<const clang::CXXMethodDecl*> pending;
        pending.push_back(&method);
        while (!pending.empty()) {
            const clang::CXXMethodDecl* current = pending.back();
            pending.pop_back();
            if (plain_name(*(*current).getParent()) == "std::exception") {
                return true;
            }
            for (const clang::CXXMethodDecl* overridden : (*current).overridden_methods()) {
                pending.push_back(overridden);
            }
        }
        return false;
    }

    [[nodiscard]] bool returns_text(const clang::FunctionDecl& callee) {
        if (callee.hasAttr<clang::ReturnsNonNullAttr>()
            || (*callee.getMostRecentDecl()).hasAttr<clang::ReturnsNonNullAttr>()) {
            return true;
        }
        const clang::FunctionDecl* definition = nullptr;
        if (!callee.hasBody(definition) || definition == nullptr || (*definition).getBody() == nullptr) {
            return false;
        }
        const clang::CXXMethodDecl* method = llvm::dyn_cast<clang::CXXMethodDecl>(definition);
        if (method != nullptr && (*method).isVirtual() && !(*method).hasAttr<clang::FinalAttr>()
            && !(*(*method).getParent()).hasAttr<clang::FinalAttr>()) {
            return false;
        }
        const clang::FunctionDecl* key = (*definition).getCanonicalDecl();
        const std::map<const clang::FunctionDecl*, bool>::const_iterator known = answers_.find(key);
        if (known != answers_.end()) {
            return (*known).second;
        }
        if (open_.count(key) != 0U) {
            return false;
        }
        open_.insert(key);
        std::vector<const clang::ReturnStmt*> returns;
        ReturnedValues collector(returns);
        collector.TraverseStmt((*definition).getBody());
        bool result = !returns.empty();
        for (const clang::ReturnStmt* returned : returns) {
            const clang::Expr* value = (*returned).getRetValue();
            if (value == nullptr || !safe(*value)) {
                result = false;
                break;
            }
        }
        open_.erase(key);
        answers_[key] = result;
        return result;
    }

    // The variable or member of this object a pointer expression names, or
    // null.
    [[nodiscard]] static const clang::ValueDecl* pointer_name(const clang::Expr& expression) {
        const clang::Expr* current = expression.IgnoreParenImpCasts();
        const clang::DeclRefExpr* reference = llvm::dyn_cast<clang::DeclRefExpr>(current);
        if (reference != nullptr) {
            return (*reference).getDecl();
        }
        const clang::MemberExpr* member = llvm::dyn_cast<clang::MemberExpr>(current);
        if (member != nullptr && llvm::isa<clang::CXXThisExpr>((*(*member).getBase()).IgnoreParenImpCasts())) {
            return (*member).getMemberDecl();
        }
        return nullptr;
    }

    // Whether `condition`, when it is `when`, proves `name` is not null:
    // `name`, `name != nullptr`, `!name` and `name == nullptr` (either side),
    // through && when true and || when false.
    [[nodiscard]] bool proves(const clang::Expr& condition, const clang::ValueDecl& name, const bool when) const {
        const clang::Expr* current = condition.IgnoreParenImpCasts();
        const clang::UnaryOperator* unary = llvm::dyn_cast<clang::UnaryOperator>(current);
        if (unary != nullptr && (*unary).getOpcode() == clang::UO_LNot) {
            return proves(*(*unary).getSubExpr(), name, !when);
        }
        const clang::BinaryOperator* binary = llvm::dyn_cast<clang::BinaryOperator>(current);
        if (binary != nullptr) {
            const clang::BinaryOperatorKind kind = (*binary).getOpcode();
            if ((kind == clang::BO_LAnd && when) || (kind == clang::BO_LOr && !when)) {
                const bool either = proves(*(*binary).getLHS(), name, when) || proves(*(*binary).getRHS(), name, when);
                return either;
            }
            if (kind == clang::BO_NE || kind == clang::BO_EQ) {
                const bool tested = (tests_null(*(*binary).getLHS(), *(*binary).getRHS(), name)
                                     || tests_null(*(*binary).getRHS(), *(*binary).getLHS(), name));
                const bool result = tested && (kind == clang::BO_NE) == when;
                return result;
            }
            return false;
        }
        const bool result = when && pointer_name(*current) == &name;
        return result;
    }

    // Whether `named` names `name` and `null` is a null pointer constant.
    [[nodiscard]] bool tests_null(const clang::Expr& named, const clang::Expr& null,
                                  const clang::ValueDecl& name) const {
        const bool result = pointer_name(named) == &name
                            && null.isNullPointerConstant(context_, clang::Expr::NPC_ValueDependentIsNotNull)
                                   != clang::Expr::NPCK_NotNull;
        return result;
    }

    // Whether a statement always leaves the block it is in: return, throw,
    // break, continue, goto, a call to a function that does not return, or a
    // block that ends in one.
    [[nodiscard]] static bool leaves(const clang::Stmt& statement) {
        const clang::Stmt* current = &statement;
        const clang::CompoundStmt* block = llvm::dyn_cast<clang::CompoundStmt>(current);
        while (block != nullptr) {
            if ((*block).body_empty()) {
                return false;
            }
            current = (*block).body_back();
            block = llvm::dyn_cast<clang::CompoundStmt>(current);
        }
        if (llvm::isa<clang::ReturnStmt>(current) || llvm::isa<clang::BreakStmt>(current)
            || llvm::isa<clang::ContinueStmt>(current) || llvm::isa<clang::GotoStmt>(current)) {
            return true;
        }
        const clang::Expr* expression = llvm::dyn_cast<clang::Expr>(current);
        if (expression == nullptr) {
            return false;
        }
        const clang::Expr* inner = (*expression).IgnoreImplicit();
        if (llvm::isa<clang::CXXThrowExpr>(inner)) {
            return true;
        }
        const clang::CallExpr* call = llvm::dyn_cast<clang::CallExpr>(inner);
        const clang::FunctionDecl* callee = call == nullptr ? nullptr : (*call).getDirectCallee();
        const bool result = callee != nullptr && (*callee).isNoReturn();
        return result;
    }

    // Whether a named pointer has been tested against null on every path to
    // `use` (the forms in the class comment).
    [[nodiscard]] bool checked(const clang::Expr& use) const {
        const clang::ValueDecl* name = pointer_name(use);
        if (name == nullptr) {
            return false;
        }
        const clang::QualType type = (*name).getType();
        const bool fixed = llvm::isa<clang::VarDecl>(name) && type.isConstQualified();
        clang::DynTypedNode child = clang::DynTypedNode::create(use);
        while (true) {
            const clang::DynTypedNodeList parents = context_.getParents(child);
            if (parents.empty()) {
                return false;
            }
            const clang::DynTypedNode parent = parents[0];
            const clang::Stmt* from = child.get<clang::Stmt>();
            const clang::Stmt* statement = parent.get<clang::Stmt>();
            if (statement == nullptr) {
                // A variable's initializer goes on to its declaration
                // statement; any other declaration ends the search.
                if (parent.get<clang::VarDecl>() == nullptr) {
                    return false;
                }
                child = parent;
                continue;
            }
            if (llvm::isa<clang::LambdaExpr>(statement) || llvm::isa<clang::BlockExpr>(statement)) {
                return false;
            }
            const clang::ConditionalOperator* conditional = llvm::dyn_cast<clang::ConditionalOperator>(statement);
            if (conditional != nullptr && from != nullptr) {
                if ((from == (*conditional).getTrueExpr() && proves(*(*conditional).getCond(), *name, true))
                    || (from == (*conditional).getFalseExpr() && proves(*(*conditional).getCond(), *name, false))) {
                    return true;
                }
            }
            const clang::BinaryOperator* binary = llvm::dyn_cast<clang::BinaryOperator>(statement);
            if (binary != nullptr && from == (*binary).getRHS()) {
                if (((*binary).getOpcode() == clang::BO_LAnd && proves(*(*binary).getLHS(), *name, true))
                    || ((*binary).getOpcode() == clang::BO_LOr && proves(*(*binary).getLHS(), *name, false))) {
                    return true;
                }
            }
            const clang::IfStmt* branch = llvm::dyn_cast<clang::IfStmt>(statement);
            if (branch != nullptr && fixed && from != nullptr) {
                if ((from == (*branch).getThen() && proves(*(*branch).getCond(), *name, true))
                    || (from == (*branch).getElse() && proves(*(*branch).getCond(), *name, false))) {
                    return true;
                }
            }
            const clang::CompoundStmt* block = llvm::dyn_cast<clang::CompoundStmt>(statement);
            if (block != nullptr && fixed && from != nullptr) {
                for (const clang::Stmt* earlier : (*block).body()) {
                    if (earlier == from) {
                        break;
                    }
                    const clang::IfStmt* guard = llvm::dyn_cast<clang::IfStmt>(earlier);
                    if (guard != nullptr && (*guard).getElse() == nullptr && leaves(*(*guard).getThen())
                        && proves(*(*guard).getCond(), *name, false)) {
                        return true;
                    }
                }
            }
            child = parent;
        }
    }
};

// An extent check that registers a local array (array-decay): from the
// check's declaration to the end of the block that holds it.
struct ExtentRegistration {
    const clang::VarDecl* array = nullptr;
    clang::SourceLocation from{};
    clang::SourceLocation until{};
};

// Collects, in one function body, the locals whose constructor is a named
// extent check (--extent-checks) taking a local array: each registers that
// array.
class ExtentRegistrations : public clang::RecursiveASTVisitor<ExtentRegistrations> {
public:
    ExtentRegistrations(clang::ASTContext& context, const std::vector<std::string>& helpers,
                        std::vector<ExtentRegistration>& found)
        : context_(context), helpers_(helpers), found_(found) {}

    bool VisitVarDecl(clang::VarDecl* holder) {
        const clang::Expr* initializer = (*holder).getInit();
        if (initializer == nullptr) {
            return true;
        }
        const clang::CXXConstructExpr* construct =
            llvm::dyn_cast<clang::CXXConstructExpr>((*initializer).IgnoreImplicit());
        if (construct == nullptr || !helper_named(plain_name(*(*construct).getConstructor()), helpers_)) {
            return true;
        }
        const clang::CompoundStmt* block = enclosing_block(*holder);
        if (block == nullptr) {
            return true;
        }
        for (const clang::Expr* argument : (*construct).arguments()) {
            const clang::DeclRefExpr* reference = llvm::dyn_cast<clang::DeclRefExpr>((*argument).IgnoreParenImpCasts());
            if (reference == nullptr) {
                continue;
            }
            const clang::VarDecl* array = llvm::dyn_cast<clang::VarDecl>((*reference).getDecl());
            if (array != nullptr && (*(*array).getType()).isArrayType()) {
                ExtentRegistration registration{};
                registration.array = array;
                registration.from = (*holder).getLocation();
                registration.until = (*block).getRBracLoc();
                found_.push_back(registration);
            }
        }
        return true;
    }

private:
    clang::ASTContext& context_;
    const std::vector<std::string>& helpers_;
    std::vector<ExtentRegistration>& found_;

    [[nodiscard]] const clang::CompoundStmt* enclosing_block(const clang::VarDecl& holder) {
        const clang::DynTypedNodeList statements = context_.getParents(holder);
        if (statements.empty()) {
            return nullptr;
        }
        const clang::DeclStmt* statement = statements[0].get<clang::DeclStmt>();
        if (statement == nullptr) {
            return nullptr;
        }
        const clang::DynTypedNodeList blocks = context_.getParents(*statement);
        if (blocks.empty()) {
            return nullptr;
        }
        return blocks[0].get<clang::CompoundStmt>();
    }
};

// The four conversion bans (see the file's first lines). Templates are read
// as instantiated; declarations in system headers are not read at all.
class ConversionVisitor : public clang::RecursiveASTVisitor<ConversionVisitor> {
public:
    ConversionVisitor(clang::ASTContext& context, const Settings& settings, Output& output)
        : context_(context), source_manager_(context.getSourceManager()), settings_(settings),
          sites_(context.getSourceManager(), settings, output), text_safety_(context) {}

    [[nodiscard]] bool shouldVisitTemplateInstantiations() const {
        return true;
    }

    bool TraverseDecl(clang::Decl* declaration) {
        if (declaration == nullptr) {
            return true;
        }
        const clang::SourceLocation location = (*declaration).getLocation();
        if (!llvm::isa<clang::TranslationUnitDecl>(declaration) && location.isValid()
            && source_manager_.isInSystemHeader(location)) {
            return true;
        }
        const clang::FunctionDecl* function = llvm::dyn_cast<clang::FunctionDecl>(declaration);
        if (function != nullptr) {
            functions_.push_back(function);
        }
        const bool result = clang::RecursiveASTVisitor<ConversionVisitor>::TraverseDecl(declaration);
        if (function != nullptr) {
            functions_.pop_back();
        }
        return result;
    }

    // narrow-multiply: `*` and `*=` (a compound assignment is a binary
    // operator too, so this sees both).
    bool VisitBinaryOperator(clang::BinaryOperator* expression) {
        if (!settings_.narrow_multiply || (*expression).isTypeDependent() || (*expression).isValueDependent()) {
            return true;
        }
        const clang::BinaryOperatorKind kind = (*expression).getOpcode();
        clang::QualType computed;
        if (kind == clang::BO_Mul) {
            computed = (*expression).getType();
        } else if (kind == clang::BO_MulAssign) {
            const clang::CompoundAssignOperator* compound = llvm::dyn_cast<clang::CompoundAssignOperator>(expression);
            if (compound == nullptr) {
                return true;
            }
            computed = (*compound).getComputationResultType();
        } else {
            return true;
        }
        if (computed.isNull() || !promoted_int(computed)) {
            return true;
        }
        const clang::Expr* left = (*(*expression).getLHS()).IgnoreParenImpCasts();
        const clang::Expr* right = (*(*expression).getRHS()).IgnoreParenImpCasts();
        if (!narrow_unsigned(*left) && !narrow_unsigned(*right)) {
            return true;
        }
        const unsigned width = context_.getIntWidth(computed);
        const std::uint64_t limit = (std::uint64_t{1} << (width - 1U)) - 1U;
        const std::uint64_t left_bound = bound_of(*left);
        const std::uint64_t right_bound = bound_of(*right);
        const bool exceeds = left_bound != 0U && right_bound != 0U && left_bound > limit / right_bound;
        if (!exceeds) {
            return true;
        }
        sites_.report(sites_.site_of((*expression).getOperatorLoc()), "narrow-multiply",
                      "a product of a narrow unsigned operand promoted to int can overflow int (undefined): "
                      "widen an operand to an unsigned type at least as wide as unsigned int first");
        return true;
    }

    bool VisitCastExpr(clang::CastExpr* cast) {
        const clang::CastKind kind = (*cast).getCastKind();
        if (settings_.array_decay && kind == clang::CK_ArrayToPointerDecay) {
            check_decay(*cast);
        }
        if (settings_.virtual_base && (kind == clang::CK_DerivedToBase || kind == clang::CK_UncheckedDerivedToBase)) {
            check_virtual_base(*cast);
        }
        if (settings_.dangerous_conversion
            && (kind == clang::CK_ConstructorConversion || kind == clang::CK_UserDefinedConversion)) {
            const clang::ImplicitCastExpr* implicit = llvm::dyn_cast<clang::ImplicitCastExpr>(cast);
            if (implicit != nullptr) {
                check_conversion_use(*implicit);
            }
        }
        return true;
    }

    // An aggregate's braces: the traversal reads their syntactic form, but the
    // conversions that initialize each element (`Framed framed{Buffer{}}` makes
    // a Window from the Buffer) are only in the semantic form. Those casts are
    // checked here; the ones the syntactic form also holds were seen already.
    bool VisitInitListExpr(clang::InitListExpr* list) {
        clang::InitListExpr* semantic = (*list).isSemanticForm() ? nullptr : (*list).getSemanticForm();
        if (semantic == nullptr || semantic == list) {
            return true;
        }
        std::set<const clang::Expr*> seen;
        for (const clang::Expr* written : (*list).inits()) {
            seen.insert(written);
        }
        for (clang::Expr* element : (*semantic).inits()) {
            clang::ImplicitCastExpr* cast = llvm::dyn_cast_or_null<clang::ImplicitCastExpr>(element);
            while (cast != nullptr && seen.count(cast) == 0U) {
                VisitCastExpr(cast);
                cast = llvm::dyn_cast<clang::ImplicitCastExpr>((*cast).getSubExpr());
            }
        }
        return true;
    }

    // array-decay-parameter: `void f(int values[4])` is `void f(int* values)`.
    bool VisitParmVarDecl(clang::ParmVarDecl* parameter) {
        if (!settings_.array_decay || (*parameter).isImplicit()) {
            return true;
        }
        const clang::QualType original = (*parameter).getOriginalType();
        if (original.isNull() || !(*original).isArrayType()) {
            return true;
        }
        const clang::FunctionDecl* function = llvm::dyn_cast<clang::FunctionDecl>((*parameter).getDeclContext());
        if (function != nullptr) {
            if ((*function).isMain() || (*function).isTemplateInstantiation()
                || helper_named(plain_name(*function), settings_.decay_helpers)) {
                return true;
            }
        }
        sites_.report(sites_.site_of((*parameter).getLocation()), "array-decay-parameter",
                      "an array parameter is a pointer, and its bound is lost at every call: take a span, a "
                      "borrowed view or a reference to the array");
        return true;
    }

    // dangerous-conversion-owner-upcast and -null-text, made: implicit
    // and written constructions alike.
    bool VisitCXXConstructExpr(clang::CXXConstructExpr* construct) {
        if (!settings_.dangerous_conversion || (*construct).getNumArgs() == 0U) {
            return true;
        }
        const clang::CXXConstructorDecl* constructor = (*construct).getConstructor();
        if (constructor == nullptr) {
            return true;
        }
        const clang::CXXRecordDecl* made = (*constructor).getParent();
        check_owner_upcast(made, *(*construct).getArg(0U));
        if (text_class(made) && (*constructor).getNumParams() > 0U
            && character_pointer((*(*constructor).getParamDecl(0U)).getType())) {
            // (pointer) or (pointer, allocator): the forms that read to the
            // terminator; (pointer, count) and (first, last) do not.
            const bool terminated =
                (*constructor).getNumParams() == 1U
                || ((*constructor).getNumParams() == 2U
                    && (*(*(*constructor).getParamDecl(1U)).getType().getNonReferenceType()).isRecordType());
            if (terminated) {
                check_null_text(*(*construct).getArg(0U));
            }
        }
        return true;
    }

    // The same, assigned: `owner = std::move(derived)`, `text = pointer`,
    // `text += pointer`.
    bool VisitCXXOperatorCallExpr(clang::CXXOperatorCallExpr* call) {
        if (!settings_.dangerous_conversion || (*call).getNumArgs() != 2U) {
            return true;
        }
        const clang::OverloadedOperatorKind kind = (*call).getOperator();
        const clang::CXXMethodDecl* method = llvm::dyn_cast_or_null<clang::CXXMethodDecl>((*call).getDirectCallee());
        if (method == nullptr || (kind != clang::OO_Equal && kind != clang::OO_PlusEqual)) {
            return true;
        }
        if (kind == clang::OO_Equal) {
            check_owner_upcast((*method).getParent(), *(*call).getArg(1U));
        }
        if (text_class((*method).getParent()) && (*method).getNumParams() == 1U
            && character_pointer((*(*method).getParamDecl(0U)).getType())) {
            check_null_text(*(*call).getArg(1U));
        }
        return true;
    }

    // The same, by member: `owner.reset(pointer)`, `text.append(pointer)`,
    // `text.assign(pointer)`.
    bool VisitCXXMemberCallExpr(clang::CXXMemberCallExpr* call) {
        if (!settings_.dangerous_conversion || (*call).getNumArgs() != 1U) {
            return true;
        }
        const clang::CXXMethodDecl* method = (*call).getMethodDecl();
        if (method == nullptr || (*method).getIdentifier() == nullptr) {
            return true;
        }
        const llvm::StringRef name = (*method).getName();
        if (name == "reset") {
            check_owner_upcast((*method).getParent(), *(*call).getArg(0U));
        }
        if ((name == "append" || name == "assign") && text_class((*method).getParent())
            && (*method).getNumParams() == 1U && character_pointer((*(*method).getParamDecl(0U)).getType())) {
            check_null_text(*(*call).getArg(0U));
        }
        return true;
    }

private:
    clang::ASTContext& context_;
    clang::SourceManager& source_manager_;
    const Settings& settings_;
    SiteScope sites_;
    NonNullText text_safety_;
    std::vector<const clang::FunctionDecl*> functions_;
    std::map<const clang::FunctionDecl*, std::vector<ExtentRegistration>> registrations_;

    // Whether `type` is int: the type a narrow operand is promoted to.
    [[nodiscard]] static bool promoted_int(const clang::QualType type) {
        const clang::BuiltinType* builtin = (*type.getCanonicalType()).getAs<clang::BuiltinType>();
        const bool result = builtin != nullptr && (*builtin).getKind() == clang::BuiltinType::Int;
        return result;
    }

    // Whether an operand, before promotion, is unsigned and narrower than int.
    [[nodiscard]] bool narrow_unsigned(const clang::Expr& operand) const {
        const clang::QualType type = operand.getType().getCanonicalType();
        if (type.isNull() || (*type).isDependentType() || (*type).isBooleanType() || !(*type).isIntegerType()) {
            return false;
        }
        const bool result = (*type).isUnsignedIntegerType()
                            && context_.getIntWidth(type) < context_.getIntWidth(context_.IntTy);
        return result;
    }

    // The largest magnitude an operand can have: its value when it is a
    // constant, otherwise its type's; unbounded for what is not an integer.
    [[nodiscard]] std::uint64_t bound_of(const clang::Expr& operand) const {
        const std::uint64_t unbounded = ~std::uint64_t{0};
        if (operand.isTypeDependent() || operand.isValueDependent()) {
            return unbounded;
        }
        clang::Expr::EvalResult evaluated;
        if (operand.EvaluateAsInt(evaluated, context_)) {
            const llvm::APSInt value = evaluated.Val.getInt();
            const llvm::APSInt magnitude = value.isSigned() && value.isNegative() ? -value : value;
            if (magnitude.getActiveBits() > 63U) {
                return unbounded;
            }
            return magnitude.getZExtValue();
        }
        const clang::QualType type = operand.getType().getCanonicalType();
        if ((*type).isBooleanType()) {
            return 1U;
        }
        if (!(*type).isIntegerType()) {
            return unbounded;
        }
        const unsigned width = context_.getIntWidth(type);
        if (width >= 64U) {
            return unbounded;
        }
        if ((*type).isUnsignedIntegerType()) {
            return (std::uint64_t{1} << width) - 1U;
        }
        return std::uint64_t{1} << (width - 1U);
    }

    [[nodiscard]] bool in_helper(const std::vector<std::string>& helpers) const {
        if (functions_.empty() || helpers.empty()) {
            return false;
        }
        const bool result = helper_named(plain_name(*functions_.back()), helpers);
        return result;
    }

    // Whether the decayed array is the base of a subscript, a[i].
    [[nodiscard]] bool subscripted(const clang::CastExpr& cast) const {
        const clang::DynTypedNodeList parents = context_.getParents(cast);
        if (parents.empty()) {
            return false;
        }
        const clang::ArraySubscriptExpr* subscript = parents[0].get<clang::ArraySubscriptExpr>();
        const bool result = subscript != nullptr && (*subscript).getBase() == static_cast<const clang::Expr*>(&cast);
        return result;
    }

    // Whether the decayed array is registered by an extent check in scope
    // here: in the same function, after the check's declaration and before
    // the end of its block.
    [[nodiscard]] bool extent_registered(const clang::CastExpr& cast) {
        const clang::DeclRefExpr* reference = llvm::dyn_cast<clang::DeclRefExpr>((*cast.getSubExpr()).IgnoreParens());
        if (reference == nullptr || functions_.empty()) {
            return false;
        }
        const clang::VarDecl* array = llvm::dyn_cast<clang::VarDecl>((*reference).getDecl());
        if (array == nullptr) {
            return false;
        }
        const clang::SourceLocation at = source_manager_.getFileLoc(cast.getExprLoc());
        for (const ExtentRegistration& registration : registrations_of(*functions_.back())) {
            if (registration.array != array) {
                continue;
            }
            const clang::SourceLocation from = source_manager_.getFileLoc(registration.from);
            const clang::SourceLocation until = source_manager_.getFileLoc(registration.until);
            if (source_manager_.isBeforeInTranslationUnit(from, at)
                && !source_manager_.isBeforeInTranslationUnit(until, at)) {
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] const std::vector<ExtentRegistration>& registrations_of(const clang::FunctionDecl& function) {
        const std::map<const clang::FunctionDecl*, std::vector<ExtentRegistration>>::const_iterator found =
            registrations_.find(&function);
        if (found != registrations_.end()) {
            return (*found).second;
        }
        std::vector<ExtentRegistration>& made = registrations_[&function];
        clang::Stmt* body = function.getBody();
        if (!settings_.extent_checks.empty() && body != nullptr) {
            ExtentRegistrations collector(context_, settings_.extent_checks, made);
            collector.TraverseStmt(body);
        }
        return made;
    }

    // Whether `operand` names a constant character array initialized by a
    // string literal (`constexpr char message[] = "...";`): the literal
    // under a name, as terminated as the literal itself, since a const
    // array cannot lose its terminator. A mutable array, or one made from a
    // braced list, is not.
    [[nodiscard]] static bool named_literal(const clang::Expr& operand) {
        const clang::DeclRefExpr* reference = llvm::dyn_cast<clang::DeclRefExpr>(&operand);
        if (reference == nullptr) {
            return false;
        }
        const clang::VarDecl* variable = llvm::dyn_cast<clang::VarDecl>((*reference).getDecl());
        if (variable == nullptr || llvm::isa<clang::ParmVarDecl>(variable)) {
            return false;
        }
        const clang::QualType type = (*variable).getType();
        const clang::ArrayType* array = (*type).getAsArrayTypeUnsafe();
        if (array == nullptr) {
            return false;
        }
        // The const of `const char name[]` is the element's.
        const clang::QualType element = (*array).getElementType();
        if (!(type.isConstQualified() || element.isConstQualified()) || !(*element).isAnyCharacterType()) {
            return false;
        }
        const clang::Expr* initializer = (*variable).getAnyInitializer();
        if (initializer == nullptr) {
            return false;
        }
        const bool result = llvm::isa<clang::StringLiteral>((*initializer).IgnoreImplicit());
        return result;
    }

    // Whether an array operand is text that carries its bound as its
    // terminator: a string literal or __func__, a constant array a string
    // literal initializes (named_literal), or a conditional whose arms are
    // (literals of one length make the conditional itself the array).
    [[nodiscard]] static bool terminated_text(const clang::Expr& operand) {
        std::vector<const clang::Expr*> pending;
        pending.push_back(&operand);
        while (!pending.empty()) {
            const clang::Expr* current = (*pending.back()).IgnoreParens();
            pending.pop_back();
            if (llvm::isa<clang::StringLiteral>(current) || llvm::isa<clang::PredefinedExpr>(current)
                || named_literal(*current)) {
                continue;
            }
            const clang::ConditionalOperator* conditional = llvm::dyn_cast<clang::ConditionalOperator>(current);
            if (conditional == nullptr) {
                return false;
            }
            pending.push_back((*conditional).getTrueExpr());
            pending.push_back((*conditional).getFalseExpr());
        }
        return true;
    }

    // Whether the decayed array is an argument of a call whose next
    // argument is a constant equal to the array's element count: the plain
    // call that passes the array with its own size beside it. Implicit
    // conversions after the decay (to a const pointer) are looked through.
    [[nodiscard]] bool sized_beside(const clang::CastExpr& cast) {
        const clang::ConstantArrayType* array =
            context_.getAsConstantArrayType((*cast.getSubExpr()).getType());
        if (array == nullptr) {
            return false;
        }
        const clang::Expr* argument = &cast;
        const clang::CallExpr* call = nullptr;
        for (;;) {
            const clang::DynTypedNodeList parents = context_.getParents(*argument);
            if (parents.empty()) {
                return false;
            }
            const clang::Expr* above = parents[0].get<clang::Expr>();
            if (above == nullptr) {
                return false;
            }
            if (llvm::isa<clang::ImplicitCastExpr>(above) || llvm::isa<clang::ParenExpr>(above)) {
                argument = above;
                continue;
            }
            call = llvm::dyn_cast<clang::CallExpr>(above);
            break;
        }
        if (call == nullptr) {
            return false;
        }
        for (unsigned index = 0U; index + 1U < (*call).getNumArgs(); ++index) {
            if ((*call).getArg(index) != argument) {
                continue;
            }
            const clang::Expr& count = *(*(*call).getArg(index + 1U)).IgnoreImpCasts();
            if (count.isTypeDependent() || count.isValueDependent()) {
                return false;
            }
            clang::Expr::EvalResult evaluated;
            if (!count.EvaluateAsInt(evaluated, context_)) {
                return false;
            }
            const llvm::APSInt value = evaluated.Val.getInt();
            const bool result = !(value.isSigned() && value.isNegative()) && value.getActiveBits() <= 64U
                                && value.getZExtValue() == (*array).getSize().getZExtValue();
            return result;
        }
        return false;
    }

    void check_decay(const clang::CastExpr& cast) {
        const clang::Expr* operand = (*cast.getSubExpr()).IgnoreParens();
        if (terminated_text(*operand)) {
            return;
        }
        if (subscripted(cast) || in_helper(settings_.decay_helpers) || extent_registered(cast)
            || sized_beside(cast)) {
            return;
        }
        sites_.report(sites_.site_of(cast.getExprLoc()), "array-decay",
                      "an array decays to a pointer and loses its bound, and no extent check or named helper "
                      "re-establishes it: pass a span or a borrowed view, or register the array");
    }

    // Whether the converted operand names a live object by value: a
    // variable that is neither a reference nor a pointer, or a temporary.
    [[nodiscard]] static bool names_object_by_value(const clang::Expr& operand) {
        const clang::Expr* inner = operand.IgnoreParens();
        if (llvm::isa<clang::MaterializeTemporaryExpr>(inner) || llvm::isa<clang::CXXTemporaryObjectExpr>(inner)
            || llvm::isa<clang::CXXBindTemporaryExpr>(inner)) {
            return true;
        }
        const clang::DeclRefExpr* reference = llvm::dyn_cast<clang::DeclRefExpr>(inner);
        if (reference == nullptr) {
            return false;
        }
        const clang::VarDecl* variable = llvm::dyn_cast<clang::VarDecl>((*reference).getDecl());
        if (variable == nullptr) {
            return false;
        }
        const clang::QualType type = (*variable).getType();
        const bool result = !(*type).isReferenceType() && !(*type).isPointerType();
        return result;
    }

    void check_virtual_base(const clang::CastExpr& cast) {
        bool through_virtual = false;
        for (clang::CastExpr::path_const_iterator step = cast.path_begin(); step != cast.path_end(); ++step) {
            through_virtual = through_virtual || (**step).isVirtual();
        }
        if (!through_virtual || names_object_by_value(*cast.getSubExpr())
            || in_helper(settings_.virtual_base_helpers)) {
            return;
        }
        sites_.report(sites_.site_of(cast.getExprLoc()), "virtual-base",
                      "a conversion through a virtual base reads the object to find the base (undefined on a "
                      "dangling pointer): convert a named object, or go through a named helper");
    }

    // An implicit conversion through a constructor or a conversion operator:
    // dangerous-conversion-view-temporary.
    void check_conversion_use(const clang::ImplicitCastExpr& cast) {
        const clang::Expr* converted = (*cast.getSubExpr()).IgnoreImplicit();
        if (cast.getCastKind() == clang::CK_ConstructorConversion) {
            const clang::CXXConstructExpr* construct = llvm::dyn_cast<clang::CXXConstructExpr>(converted);
            if (construct != nullptr && (*construct).getNumArgs() > 0U && (*construct).getConstructor() != nullptr) {
                check_view_from_temporary(cast, *(*construct).getArg(0U),
                                          lifetimebound_source(*(*construct).getConstructor(), false));
            }
            return;
        }
        const clang::CXXMemberCallExpr* call = llvm::dyn_cast<clang::CXXMemberCallExpr>(converted);
        if (call == nullptr) {
            return;
        }
        const clang::Expr* object = (*call).getImplicitObjectArgument();
        const clang::CXXMethodDecl* method = (*call).getMethodDecl();
        if (object != nullptr && method != nullptr) {
            check_view_from_temporary(cast, *object, lifetimebound_source(*method, true));
        }
    }

    // Whether a view outlives the statement that made it: it initializes a
    // variable or a member (in a constructor's initializers or the member's
    // own), is returned, or is assigned; copied or moved on the way, or
    // placed in an initializer list.
    [[nodiscard]] bool outlives_statement(const clang::Expr& expression) {
        const clang::Expr* current = &expression;
        while (current != nullptr) {
            const clang::DynTypedNodeList parents = context_.getParents(*current);
            if (parents.empty()) {
                return false;
            }
            const clang::DynTypedNode& parent = parents[0];
            if (parent.get<clang::VarDecl>() != nullptr || parent.get<clang::FieldDecl>() != nullptr
                || parent.get<clang::ReturnStmt>() != nullptr || parent.get<clang::CXXCtorInitializer>() != nullptr) {
                return true;
            }
            const clang::BinaryOperator* binary = parent.get<clang::BinaryOperator>();
            if (binary != nullptr) {
                return (*binary).isAssignmentOp() && (*binary).getRHS() == current;
            }
            const clang::CXXOperatorCallExpr* assignment = parent.get<clang::CXXOperatorCallExpr>();
            if (assignment != nullptr) {
                return (*assignment).getOperator() == clang::OO_Equal && (*assignment).getNumArgs() == 2U
                       && (*assignment).getArg(1U) == current;
            }
            const clang::CXXConstructExpr* copy = parent.get<clang::CXXConstructExpr>();
            const bool carried = parent.get<clang::ImplicitCastExpr>() != nullptr
                                 || parent.get<clang::ParenExpr>() != nullptr
                                 || parent.get<clang::MaterializeTemporaryExpr>() != nullptr
                                 || parent.get<clang::ExprWithCleanups>() != nullptr
                                 || parent.get<clang::CXXBindTemporaryExpr>() != nullptr
                                 || parent.get<clang::InitListExpr>() != nullptr
                                 || (copy != nullptr && (*copy).getConstructor() != nullptr
                                     && (*(*copy).getConstructor()).isCopyOrMoveConstructor());
            if (!carried) {
                return false;
            }
            current = parent.get<clang::Expr>();
        }
        return false;
    }

    // dangerous-conversion-view-temporary: a view made implicitly from a
    // temporary that outlives the statement, where -Wdangling does not see
    // it (`annotated`: the conversion's source is marked lifetimebound).
    void check_view_from_temporary(const clang::ImplicitCastExpr& cast, const clang::Expr& source,
                                   const bool annotated) {
        const clang::CXXRecordDecl* view = record_of(cast.getType());
        const clang::CXXRecordDecl* owner = record_of(source.getType());
        if (view == nullptr || owner == nullptr || !view_class(*view) || view_class(*owner)
            || !temporary_object(source)) {
            return;
        }
        const bool seen_by_dangling =
            annotated || (record_marked<clang::PointerAttr>(*view) && record_marked<clang::OwnerAttr>(*owner));
        if (seen_by_dangling || !outlives_statement(cast)) {
            return;
        }
        sites_.report(sites_.site_of(cast.getExprLoc()), "dangerous-conversion-view-temporary",
                      "a view made implicitly from a temporary outlives the statement and points at a dead "
                      "object: keep the owner in a variable first, or mark the conversion lifetimebound");
    }

    // dangerous-conversion-owner-upcast: `made` is the owner being made or
    // assigned, `source` what it takes.
    void check_owner_upcast(const clang::CXXRecordDecl* made, const clang::Expr& source) {
        const clang::ClassTemplateSpecializationDecl* target = unique_pointer(made);
        if (target == nullptr) {
            return;
        }
        const clang::CXXRecordDecl* deleter = argument_class((*target).getTemplateArgs()[1U]);
        if (deleter == nullptr || plain_name(*deleter) != "std::default_delete") {
            return;
        }
        const clang::CXXRecordDecl* base = argument_class((*target).getTemplateArgs()[0U]);
        const clang::CXXRecordDecl* derived = carried_class(source);
        if (base == nullptr || derived == nullptr || (*base).getDefinition() == nullptr
            || (*derived).getDefinition() == nullptr) {
            return;
        }
        if ((*base).getCanonicalDecl() == (*derived).getCanonicalDecl()
            || !(*(*derived).getDefinition()).isDerivedFrom((*base).getDefinition()) || virtual_destructor(*base)) {
            return;
        }
        sites_.report(sites_.site_of(source.getExprLoc()), "dangerous-conversion-owner-upcast",
                      "a std::unique_ptr to " + plain_name(*base) + " takes a " + plain_name(*derived)
                          + " and will delete it through a base without a virtual destructor (undefined): give "
                            "the base a virtual destructor, or keep the derived owner");
    }

    // dangerous-conversion-null-text: a string or view made from `pointer`.
    void check_null_text(const clang::Expr& pointer) {
        if (text_safety_.safe(pointer)) {
            return;
        }
        sites_.report(sites_.site_of(pointer.getExprLoc()), "dangerous-conversion-null-text",
                      "a string or string view made from a character pointer that may be null (undefined): "
                      "check it first, or take a string view or a literal");
    }
};

// The scope and counts of the managed-profile check.
class ManagedSink final : public stxc_managed_profile::Sink {
public:
    ManagedSink(clang::SourceManager& source_manager, const Settings& settings, Output& output)
        : output_(output), sites_(source_manager, settings, output) {}

    [[nodiscard]] std::string where(const clang::SourceLocation location) override {
        return sites_.where(location);
    }

    void count(llvm::StringRef key, const std::uint64_t amount) override {
        output_.coverage[key.str()] += amount;
    }

private:
    Output& output_;
    SiteScope sites_;
};

class Consumer : public clang::ASTConsumer {
public:
    Consumer(const Settings& settings, Output& output, const bool profiled)
        : settings_(settings), output_(output), profiled_(profiled) {}

    void HandleTranslationUnit(clang::ASTContext& context) override {
        if (settings_.managed_profile) {
            ManagedSink sink(context.getSourceManager(), settings_, output_);
            stxc_managed_profile::collect_unit(context, profiled_, sink, output_.managed);
        }
        if (settings_.comma || settings_.public_data || settings_.integer || settings_.cond_init) {
            Visitor visitor(context, settings_, output_);
            if (settings_.comma || settings_.public_data || settings_.integer) {
                visitor.TraverseDecl(context.getTranslationUnitDecl());
            }
            if (settings_.cond_init) {
                output_.coverage["units"] += 1U;
                stxc_cond_init::check_unit(context, visitor);
            }
        }
        if (settings_.narrow_multiply || settings_.array_decay || settings_.dangerous_conversion
            || settings_.virtual_base) {
            ConversionVisitor conversions(context, settings_, output_);
            conversions.TraverseDecl(context.getTranslationUnitDecl());
        }
    }

private:
    const Settings& settings_;
    Output& output_;
    const bool profiled_;
};

// Whether the unit's command line defines STXLIB_MANAGED_PROFILE (what
// stxlib_managed_profile adds beside the plugin).
[[nodiscard]] bool managed_profiled(const clang::CompilerInstance& instance) {
    bool result = false;
    for (const std::pair<std::string, bool>& macro : instance.getPreprocessorOpts().Macros) {
        const llvm::StringRef text(macro.first);
        if (text == "STXLIB_MANAGED_PROFILE" || text.starts_with("STXLIB_MANAGED_PROFILE=")) {
            result = !macro.second;
        }
    }
    return result;
}

class Action : public clang::ASTFrontendAction {
public:
    Action(const Settings& settings, Output& output) : settings_(settings), output_(output) {}

    std::unique_ptr<clang::ASTConsumer> CreateASTConsumer(clang::CompilerInstance& instance,
                                                          llvm::StringRef file) override {
        static_cast<void>(file);
        return std::make_unique<Consumer>(settings_, output_, managed_profiled(instance));
    }

private:
    const Settings& settings_;
    Output& output_;
};

class ActionFactory : public clang::tooling::FrontendActionFactory {
public:
    ActionFactory(const Settings& settings, Output& output) : settings_(settings), output_(output) {}

    std::unique_ptr<clang::FrontendAction> create() override {
        return std::make_unique<Action>(settings_, output_);
    }

private:
    const Settings& settings_;
    Output& output_;
};

[[nodiscard]] bool write_fixes(const std::string& path, const std::string& main_file, const Output& output) {
    clang::tooling::TranslationUnitReplacements replacements;
    replacements.MainSourceFile = main_file;
    for (const Edit& edit : output.edits) {
        replacements.Replacements.emplace_back(edit.path, edit.offset, edit.length, edit.text);
    }
    std::error_code error;
    llvm::raw_fd_ostream stream(path, error, llvm::sys::fs::OF_None);
    if (error) {
        llvm::errs() << "stxc_rewrite: cannot write " << path << ": " << error.message() << "\n";
        return false;
    }
    if (!replacements.Replacements.empty()) {
        llvm::yaml::Output yaml(stream);
        yaml << replacements;
    }
    return true;
}

} // namespace

int main(int argc, const char** argv) {
    llvm::Expected<clang::tooling::CommonOptionsParser> parser =
        clang::tooling::CommonOptionsParser::create(argc, argv, rewrite_category);
    if (!parser) {
        llvm::errs() << llvm::toString(parser.takeError()) << "\n";
        return 2;
    }
    Settings settings;
    if (!read_settings(settings)) {
        return 2;
    }
    Output output;
    clang::tooling::ClangTool tool((*parser).getCompilations(), (*parser).getSourcePathList());
    ActionFactory factory(settings, output);
    const int status = tool.run(&factory);
    if (settings.managed_profile) {
        stxc_managed_profile::judge(output.managed, output.findings, output.coverage);
    }
    for (const std::string& finding : output.findings) {
        llvm::outs() << finding << "\n";
    }
    for (const std::pair<const std::string, std::uint64_t>& entry : output.coverage) {
        llvm::outs() << "stxc-coverage\t" << entry.first << "\t" << entry.second << "\n";
    }
    if (settings.mode == Mode::collect) {
        for (const std::string& candidate : output.candidates) {
            llvm::outs() << "candidate\t" << candidate << "\n";
        }
    }
    if (settings.mode == Mode::fix) {
        const std::string main_file = (*parser).getSourcePathList().empty() ? "" : (*parser).getSourcePathList()[0];
        if (!write_fixes(export_fixes_option, main_file, output)) {
            return 2;
        }
    }
    return status == 0 ? 0 : 3;
}
