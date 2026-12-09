// JSONTestSuite (Nicolas Seriot, MIT; https://github.com/nst/JSONTestSuite),
// its test_parsing directory: every y_ file must read, every n_ file must
// be refused, and every i_ file must end as its decision below says. An i_
// file with no decision fails the test, so a newer suite cannot pass
// without its new cases being decided here.
//
// y_ files are read with the RFC's own latitude (Duplicates::keep), since
// the suite's y_object_duplicated_key* files are RFC-valid; the default,
// refusing repeated names, is checked against those two files separately.
//
// Usage: stx_json_suite_tests <test_parsing directory>

#include "stx_json/json.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <string_view>
#include <vector>

namespace {

using stx_json::Duplicates;
using stx_json::Error;
using stx_json::Limits;
using stx_json::Options;
using stx_json::ReadResult;

int failures = 0;

void require(const bool condition, const std::string_view message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
        ++failures;
    }
}

// What stx_json does with each implementation-defined case, and why.
struct Decision final {
    std::string_view file{};
    bool accepted{};
    // The refusal, for a refused case.
    Error error{Error::none};
    std::string_view reason{};
};

constexpr std::array<Decision, 35> decisions{{
    // Numbers: the grammar is all a read checks; the value's range is the
    // query's (integer() none, number() none on overflow, a correctly
    // rounded zero or subnormal on underflow).
    {"i_number_double_huge_neg_exp.json", true, Error::none, "grammar valid; number() rounds to 0"},
    {"i_number_huge_exp.json", true, Error::none, "grammar valid; number() none (overflow)"},
    {"i_number_neg_int_huge_exp.json", true, Error::none, "grammar valid; number() rounds to -0"},
    {"i_number_pos_double_huge_exp.json", true, Error::none, "grammar valid; number() none (overflow)"},
    {"i_number_real_neg_overflow.json", true, Error::none, "grammar valid; number() none (overflow)"},
    {"i_number_real_pos_overflow.json", true, Error::none, "grammar valid; number() none (overflow)"},
    {"i_number_real_underflow.json", true, Error::none, "grammar valid; number() rounds to 0"},
    {"i_number_too_big_neg_int.json", true, Error::none, "grammar valid; integer() none, number() rounds"},
    {"i_number_too_big_pos_int.json", true, Error::none, "grammar valid; integer() none, number() rounds"},
    {"i_number_very_big_negative_int.json", true, Error::none, "grammar valid; integer() none, number() rounds"},
    // Escaped surrogates must pair: a lone one names no scalar value and
    // could not be held as UTF-8.
    {"i_object_key_lone_2nd_surrogate.json", false, Error::invalid_unicode_escape, "lone low surrogate"},
    {"i_string_1st_surrogate_but_2nd_missing.json", false, Error::invalid_unicode_escape, "lone high surrogate"},
    {"i_string_1st_valid_surrogate_2nd_invalid.json", false, Error::invalid_unicode_escape, "high, then not low"},
    {"i_string_incomplete_surrogate_and_escape_valid.json", false, Error::invalid_unicode_escape, "high, then \\n"},
    {"i_string_incomplete_surrogate_pair.json", false, Error::invalid_unicode_escape, "high, then text"},
    {"i_string_incomplete_surrogates_escape_valid.json", false, Error::invalid_unicode_escape, "two highs"},
    {"i_string_invalid_lonely_surrogate.json", false, Error::invalid_unicode_escape, "lone high surrogate"},
    {"i_string_invalid_surrogate.json", false, Error::invalid_unicode_escape, "high, then text"},
    {"i_string_inverted_surrogates_U+1D11E.json", false, Error::invalid_unicode_escape, "low before high"},
    {"i_string_lone_second_surrogate.json", false, Error::invalid_unicode_escape, "lone low surrogate"},
    // The input is UTF-8, well-formed: anything else is refused at its
    // first bad byte.
    {"i_string_UTF-16LE_with_BOM.json", false, Error::syntax_error, "UTF-16 is not read"},
    {"i_string_UTF-8_invalid_sequence.json", false, Error::invalid_utf8, "ill-formed UTF-8"},
    {"i_string_UTF8_surrogate_U+D800.json", false, Error::invalid_utf8, "an encoded surrogate"},
    {"i_string_invalid_utf-8.json", false, Error::invalid_utf8, "ill-formed UTF-8"},
    {"i_string_iso_latin_1.json", false, Error::invalid_utf8, "Latin-1 is not UTF-8"},
    {"i_string_lone_utf8_continuation_byte.json", false, Error::invalid_utf8, "a lone continuation byte"},
    {"i_string_not_in_unicode_range.json", false, Error::invalid_utf8, "above U+10FFFF"},
    {"i_string_overlong_sequence_2_bytes.json", false, Error::invalid_utf8, "an overlong form"},
    {"i_string_overlong_sequence_6_bytes.json", false, Error::invalid_utf8, "an overlong form"},
    {"i_string_overlong_sequence_6_bytes_null.json", false, Error::invalid_utf8, "an overlong form"},
    {"i_string_truncated-utf-8.json", false, Error::invalid_utf8, "a truncated sequence"},
    {"i_string_utf16BE_no_BOM.json", false, Error::syntax_error, "UTF-16 is not read"},
    {"i_string_utf16LE_no_BOM.json", false, Error::syntax_error, "UTF-16 is not read"},
    // Depth: 500 arrays pass the default depth of 512 levels.
    {"i_structure_500_nested_arrays.json", true, Error::none, "within the default depth (512)"},
    // RFC 8259 section 8.1: a text MUST NOT carry a byte order mark; a
    // reader MAY ignore one. stx_json refuses it, so no file has two forms.
    {"i_structure_UTF-8_BOM_empty_object.json", false, Error::byte_order_mark, "a byte order mark"},
}};

std::string read_file(const std::filesystem::path& path) {
    std::ifstream stream(path, std::ios::binary);
    const std::string bytes((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
    return bytes;
}

const Decision* decision_for(const std::string_view file) {
    for (const Decision& decision : decisions) {
        if (decision.file == file) return &decision;
    }
    return nullptr;
}

} // namespace

int main(int argc, char** argv) {
    if (argc != 2) {
        std::cerr << "usage: stx_json_suite_tests <JSONTestSuite test_parsing directory>\n";
        return 2;
    }
    std::vector<std::filesystem::path> files{};
    for (const std::filesystem::directory_entry& entry : std::filesystem::directory_iterator(argv[1])) {
        if (entry.is_regular_file() && entry.path().extension() == ".json") files.push_back(entry.path());
    }
    std::sort(files.begin(), files.end());
    Options keep{};
    keep.duplicates = Duplicates::keep;
    std::size_t accepted_count = 0U;
    std::size_t refused_count = 0U;
    std::size_t decided_count = 0U;
    for (const std::filesystem::path& path : files) {
        const std::string name = path.filename().string();
        const std::string bytes = read_file(path);
        const ReadResult result = stx_json::read(bytes, Limits{}, keep);
        if (name.rfind("y_", 0U) == 0U) {
            require(result.succeeded(), "accepts " + name);
            accepted_count += 1U;
        } else if (name.rfind("n_", 0U) == 0U) {
            require(!result.succeeded(), "refuses " + name);
            refused_count += 1U;
        } else if (name.rfind("i_", 0U) == 0U) {
            const Decision* const decision = decision_for(name);
            require(decision != nullptr, "has a recorded decision: " + name);
            if (decision == nullptr) continue;
            decided_count += 1U;
            const Error error = result.failure() == nullptr ? Error::none : (*result.failure()).error;
            require(result.succeeded() == (*decision).accepted && error == (*decision).error,
                    "ends as decided: " + name + " (" + std::string((*decision).reason) + "), gave " +
                        std::string(stx_json::error_name(error)));
        }
    }
    // The default refuses the suite's two RFC-valid repeated-name files.
    for (const std::string_view name : {"y_object_duplicated_key.json", "y_object_duplicated_key_and_value.json"}) {
        const std::filesystem::path path = std::filesystem::path(argv[1]) / std::string(name);
        if (!std::filesystem::exists(path)) continue;
        const ReadResult result = stx_json::read(read_file(path));
        require(result.failure() != nullptr && (*result.failure()).error == Error::duplicate_name,
                "the default refuses " + std::string(name));
    }
    require(decided_count == decisions.size(), "every recorded decision has its file");
    require(accepted_count != 0U && refused_count != 0U, "the directory holds the suite");
    std::cout << "JSONTestSuite: " << accepted_count << " y_, " << refused_count << " n_, " << decided_count
              << " i_ files\n";
    if (failures != 0) {
        std::cerr << failures << " failure(s)\n";
        return 1;
    }
    std::cout << "stx_json suite tests passed\n";
    return 0;
}
