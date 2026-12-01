#include <stx_vorbis/source.hpp>
#include <stxlib/fft.hpp>

// The consumer's own shifted plan beside the decoder's: both from the one
// STXlib the installed stx_vorbis package brings.
int main(const int argc, char** const argv) {
    if (argc != 2) return 2;
    stxlib::OperationResult<stxlib::fft::Plan64> made = stxlib::fft::Plan64::make(128, stxlib::fft::Mode::shifted);
    if (made.failed()) return 1;
    const stxlib::fft::Plan64 plan = static_cast<stxlib::OperationResult<stxlib::fft::Plan64>&&>(made).take_value();
    if (plan.bins() != 64) return 1;
    stx_vorbis::FileSource source;
    if (source.open(argv[1]) != stx_vorbis::Status::ok) return 1;
    stx_vorbis::PullDecoder pull(source);
    stx_vorbis::Decoder& decoder = pull.decoder();
    std::uint64_t frames = 0;
    while (true) {
        const stx_vorbis::Status status = pull.advance();
        if (status == stx_vorbis::Status::end) break;
        if (status == stx_vorbis::Status::event) {
            decoder.acknowledge_event();
            continue;
        }
        if (status != stx_vorbis::Status::pcm) return 1;
        const stx_vorbis::PcmView pcm = decoder.output();
        frames += pcm.frames;
        if (decoder.consume(pcm.frames) != stx_vorbis::Status::ok) return 1;
    }
    if (frames == 0) return 1;
    return 0;
}
