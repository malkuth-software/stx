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

#include "clang/AST/ASTConsumer.h"
#include "clang/AST/ASTContext.h"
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
#include "clang/Tooling/CommonOptionsParser.h"
#include "clang/Tooling/Core/Replacement.h"
#include "clang/Tooling/ReplacementsYaml.h"
#include "clang/Tooling/Tooling.h"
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
                                        llvm::cl::desc("Comma-separated rules: comma, public-data, integer, cond-init"),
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

enum class Mode { check, collect, fix };

// The run's settings, read once from the options.
struct Settings {
    Mode mode = Mode::check;
    bool comma = false;
    bool public_data = false;
    bool integer = false;
    bool cond_init = false;
    std::string root;
    std::vector<std::string> scope_directories;
    std::vector<std::string> exempt_paths;
    std::vector<std::string> exempt_suffixes;
    std::map<std::string, std::string> spellings;
    std::string alias_namespace;
    std::set<std::string> class_names;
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
        } else if (rule == "cond-init") {
            settings.cond_init = true;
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

// The rules' visitor, and the scope and report of the cond-init trace.
class Visitor : public clang::RecursiveASTVisitor<Visitor>, public stxc_cond_init::Sink {
public:
    Visitor(clang::ASTContext& context, const Settings& settings, Output& output)
        : context_(context), source_manager_(context.getSourceManager()), settings_(settings), output_(output),
          spellings_valid_(target_matches_spellings(context.getTargetInfo())) {}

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
    std::map<clang::FileID, std::string> file_paths_;
    std::map<clang::FileID, bool> writable_files_;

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
        const std::string path = path_of(file);
        const llvm::StringRef text(path);
        const std::string prefix = settings_.root + "/";
        if (text.starts_with(prefix)) {
            const llvm::StringRef relative = text.drop_front(prefix.size());
            for (const std::string& directory : settings_.scope_directories) {
                result = result || path_under(relative, directory);
            }
            for (const std::string& exempt : settings_.exempt_paths) {
                result = result && !path_under(relative, exempt);
            }
            for (const std::string& suffix : settings_.exempt_suffixes) {
                result = result && !relative.ends_with(suffix);
            }
        }
        writable_files_[file] = result;
        return result;
    }

    void report(const clang::SourceLocation location, llvm::StringRef rule, const std::string& message) override {
        if (location.isInvalid() || location.isMacroID() || !writable(location)) {
            return;
        }
        const clang::PresumedLoc presumed = source_manager_.getPresumedLoc(location, false);
        if (presumed.isInvalid()) {
            return;
        }
        const std::string path = path_of(source_manager_.getFileID(location));
        std::string line;
        llvm::raw_string_ostream stream(line);
        stream << path << ":" << presumed.getLine() << ":" << presumed.getColumn() << ": warning: " << message
               << " [stxc-" << rule << "]";
        output_.findings.insert(stream.str());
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

class Consumer : public clang::ASTConsumer {
public:
    Consumer(const Settings& settings, Output& output) : settings_(settings), output_(output) {}

    void HandleTranslationUnit(clang::ASTContext& context) override {
        Visitor visitor(context, settings_, output_);
        if (settings_.comma || settings_.public_data || settings_.integer) {
            visitor.TraverseDecl(context.getTranslationUnitDecl());
        }
        if (settings_.cond_init) {
            output_.coverage["units"] += 1U;
            stxc_cond_init::check_unit(context, visitor);
        }
    }

private:
    const Settings& settings_;
    Output& output_;
};

class Action : public clang::ASTFrontendAction {
public:
    Action(const Settings& settings, Output& output) : settings_(settings), output_(output) {}

    std::unique_ptr<clang::ASTConsumer> CreateASTConsumer(clang::CompilerInstance& instance,
                                                          llvm::StringRef file) override {
        static_cast<void>(instance);
        static_cast<void>(file);
        return std::make_unique<Consumer>(settings_, output_);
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
