// stx_rtf2md RTF reader fuzzer: any bytes to RtfReader. A failed read must
// leave the document cleared and never report invalid_document (the reader's
// own defect guard); an accepted document must be in normal form,
// re-read unchanged from its markdown (rule 1 of the stage plan) and from
// its RTF as write_rtf writes it (rule 2). Any contract break
// aborts. A build check for CI smoke runs, not a certificate (owner revision
// of decision 6A).
#include "stx_rtf2md/document.hpp"
#include "stx_rtf2md/limits.hpp"
#include "stx_rtf2md/markdown.hpp"
#include "stx_rtf2md/rtf.hpp"

#include <array>
#include <cstddef>
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <span>
#include <string>
#include <vector>

namespace {

using namespace stx_rtf2md;

constexpr std::size_t input_limit = 65536;

struct Workspace final {
    Limits limits{};
    RtfReader reader{limits};
    MarkdownReader markdown_reader{limits};
    MarkdownWriter writer{limits};
    Document document{};
    Document reread{};
    LossReport loss{};
    std::vector<char> markdown = std::vector<char>(input_limit * 64U);
    RtfWriter rtf_writer{limits};
    std::vector<std::byte> rtf = std::vector<std::byte>(input_limit * 256U);
};

void require(bool condition) {
    if (!condition) {
        std::abort();
    }
}

}

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    if (size > input_limit) {
        return 0;
    }
    static Workspace* workspace = new Workspace();
    const std::span<const std::byte> rtf(reinterpret_cast<const std::byte*>(data), size);
    const Result result = (*workspace).reader.read(rtf, (*workspace).document, (*workspace).loss);
    // invalid_document from a reader is its own defect guard (a document it
    // built outside normal form), never an answer about the input.
    require(result.status != Status::invalid_document);
    if (result.status != Status::ok) {
        require((*workspace).document.blocks.empty() && (*workspace).document.text.empty());
        return 0;
    }
    require(check_normal_form((*workspace).document).violation == NormalFormViolation::none);
    const Result written = (*workspace).writer.write((*workspace).document, std::span<char>((*workspace).markdown));
    require(written.status == Status::ok);
    const std::span<const char> text((*workspace).markdown.data(), written.produced);
    const Result reread = (*workspace).markdown_reader.read(text, (*workspace).reread, (*workspace).loss);
    require(reread.status == Status::ok);
    require((*workspace).reread == (*workspace).document);
    const Result rtf_written = (*workspace).rtf_writer.write((*workspace).document, std::span<std::byte>((*workspace).rtf));
    require(rtf_written.status == Status::ok);
    const std::span<const std::byte> written_rtf((*workspace).rtf.data(), rtf_written.produced);
    const Result rtf_read = (*workspace).reader.read(written_rtf, (*workspace).reread, (*workspace).loss);
    require(rtf_read.status == Status::ok);
    require((*workspace).reread == (*workspace).document);
    return 0;
}

#if defined(STX_RTF2MD_FUZZ_STANDALONE)
namespace {

// The forbidden-character class (3a1ade7: a control character in a
// hyperlink's field instruction, found by GUI.Forms' RTF fuzzer, built a
// link outside normal form). Every character normal form forbids, and its
// neighbours, is put at every place the reader copies text from, in every
// spelling RTF has for it: a raw byte, a \'xx escape and a \uN escape. Each
// input goes through the fuzz entry, which aborts on invalid_document or a
// document outside normal form.
constexpr std::array<int, 12> forbidden_scalars{{0x00, 0x01, 0x08, 0x0B, 0x0C, 0x1A, 0x1F, 0x7F, 0x85, 0x2028,
                                                 0x2029, 0xFEFF}};

// The places the reader copies text from; '@' is where the character goes.
constexpr std::array<const char*, 7> sites{{
    "{\\rtf1 a@b\\par}",
    "{\\rtf1 {\\field{\\*\\fldinst HYPERLINK \"https://e@x.org\"}{\\fldrslt link}}\\par}",
    "{\\rtf1 {\\field{\\*\\fldinst HYPERLINK \"u\"}{\\fldrslt li@nk}}\\par}",
    "{\\rtf1 {\\field{\\*\\fldinst HYPERLINK \\\\l \"an@chor\"}{\\fldrslt link}}\\par}",
    "{\\rtf1{\\stylesheet{\\s1 heading 1;}}\\s1 H@\\par}",
    "{\\rtf1{\\stylesheet{\\s2 Code;}}\\s2 co@de\\line x\\par}",
    "{\\rtf1{\\*\\listtable{\\list{\\listlevel\\levelnfc23}\\listid1}}{\\*\\listoverridetable{\\listoverride"
    "\\listid1\\ls1}}\\ls1 it@em\\par}",
}};

// The scalar spelled as RTF: `form` 0 a raw byte (scalars below 0x80 only),
// 1 a \'xx escape (below 0x100), 2 a \uN escape with a '?' fallback.
bool spelled(int scalar, int form, std::string& out) {
    out.clear();
    if (form == 0) {
        if (scalar >= 0x80) return false;
        out.push_back(static_cast<char>(scalar));
        return true;
    }
    char buffer[24] = {};
    if (form == 1) {
        if (scalar >= 0x100) return false;
        std::snprintf(buffer, sizeof(buffer), "\\'%02x", scalar);
    } else {
        const int signed16 = scalar > 32767 ? scalar - 65536 : scalar;
        std::snprintf(buffer, sizeof(buffer), "\\u%d?", signed16);
    }
    out.assign(buffer);
    return true;
}

void sweep_forbidden_characters() {
    std::string spelling;
    std::string input;
    for (const char* const site : sites) {
        const std::string text(site);
        const std::size_t at = text.find('@');
        if (at == std::string::npos) std::abort();
        for (const int scalar : forbidden_scalars) {
            for (int form = 0; form < 3; ++form) {
                if (!spelled(scalar, form, spelling)) continue;
                input = text.substr(0, at) + spelling + text.substr(at + 1U);
                LLVMFuzzerTestOneInput(reinterpret_cast<const std::uint8_t*>(input.data()), input.size());
            }
        }
    }
}

// Negative control: normal form sees a forbidden character put into run
// text after the read, so the sweep's check is not vacuous.
void forbidden_character_control() {
    Limits limits{};
    RtfReader reader{limits};
    Document document{};
    LossReport loss{};
    const std::string input = "{\\rtf1 abc\\par}";
    const std::span<const std::byte> rtf(reinterpret_cast<const std::byte*>(input.data()), input.size());
    const Result result = reader.read(rtf, document, loss);
    require(result.status == Status::ok && !document.text.empty());
    require(check_normal_form(document).violation == NormalFormViolation::none);
    document.text[0] = '\x01';
    require(check_normal_form(document).violation == NormalFormViolation::forbidden_character);
}

} // namespace

int main() {
    forbidden_character_control();
    sweep_forbidden_characters();
    // Fixed inputs exercising the subset, then every prefix of the longest.
    const char* const inputs[] = {
        "{\\rtf1\\ansi{\\fonttbl{\\f0 Arial;}{\\f1\\fmodern Courier New;}}{\\colortbl;\\red1\\green2\\blue3;}"
        "\\qc\\b Title\\b0\\par\\pard{\\*\\listtable{\\list{\\listlevel\\levelnfc0}\\listid1}}"
        "{\\*\\listoverridetable{\\listoverride\\listid1\\ls1}}\\ls1 item\\par\\pard{\\field{\\*\\fldinst HYPERLINK "
        "\"u\"}{\\fldrslt link}} \\cf1\\f1 code\\line next\\u8364?\\par}",
        // The GUI.Forms RTF fuzzer's reproducer: a control character in a
        // hyperlink target.
        "{\\rtf1 {\\field{\\*\\fldinst HYPERLINK \"https\x1A//example.org\"}{\\fldrslt link}}\\par}",
        "{\\rtf1{\\stylesheet{\\s1 heading 1;}{\\s2 Code;}{\\s3 Quote;}}\\s1 H\\par\\s2 a\\par\\s2 b\\par\\s3\\li720 q}",
        "{\\rtf1 {\\pict\\bin2 }}}x{\\*\\unknown y}\\trowd\\intbl c\\cell\\row}",
    };
    for (const char* const input : inputs) {
        const std::string text(input);
        for (std::size_t length = 0; length <= text.size(); ++length) {
            LLVMFuzzerTestOneInput(reinterpret_cast<const std::uint8_t*>(text.data()), length);
        }
    }
    return 0;
}
#endif
