#include "memory.hpp"
#include "packet.hpp"
#include "shifted_imdct.hpp"
#include "stx_vorbis/decoder.hpp"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <limits>

namespace {
void check(const bool condition, const char* const message) {
    if (condition) return;
    std::fprintf(stderr, "%s\n", message);
    std::abort();
}
struct Allocation final {
    void* address{nullptr};
    std::size_t bytes{0};
    std::size_t alignment{0};
};
class Tracking final : public std::pmr::memory_resource {
public:
    std::size_t calls{0};
    std::size_t fail_at{0};
    std::size_t current{0};
    std::size_t peak{0};
    bool forbid{false};
    // The decoder whose limit this resource feeds, once constructed: its
    // report's transform_plan_bytes is the STXlib plan charge at each
    // moment (read here at every allocation, and by decode() after every
    // advance, the only other moments the charge rises), so accounted_peak
    // is the most the decoder's limit has counted: this resource's bytes
    // plus the charge.
    const stx_vorbis::Decoder* observed{nullptr};
    std::size_t accounted_peak{0};
    void note_charge() noexcept {
        const std::size_t charged = observed == nullptr ? 0 : (*observed).info().memory.transform_plan_bytes;
        accounted_peak = std::max(accounted_peak, current + charged);
    }
private:
    void* do_allocate(const std::size_t bytes, const std::size_t alignment) override {
        ++calls;
        if (forbid || calls == fail_at) throw std::bad_alloc();
        for (Allocation& record : allocations_) {
            if (record.address != nullptr) continue;
            void* const storage = (*std::pmr::new_delete_resource()).allocate(bytes, alignment);
            record = Allocation{storage, bytes, alignment};
            current += bytes;
            peak = std::max(peak, current);
            note_charge();
            return storage;
        }
        throw std::bad_alloc();
    }
    void do_deallocate(void* const pointer, const std::size_t bytes, const std::size_t alignment) override {
        for (Allocation& record : allocations_) {
            if (record.address != pointer) continue;
            check(bytes == record.bytes && alignment == record.alignment, "allocation release shape");
            (*std::pmr::new_delete_resource()).deallocate(pointer, bytes, alignment);
            current -= bytes;
            record = Allocation{};
            return;
        }
        check(false, "release of unknown allocation");
    }
    bool do_is_equal(const std::pmr::memory_resource& other) const noexcept override { return this == &other; }
    std::array<Allocation, 1024> allocations_{};
};

// STXlib's own count of the plans a stream's two blocks need (one plan when
// they are equal), independent of the transform's arithmetic.
std::size_t expected_plan_bytes(const unsigned int small_block, const unsigned int large_block) {
    const unsigned int blocks[2]{small_block, large_block};
    const unsigned int count = small_block == large_block ? 1U : 2U;
    std::size_t total = 0;
    for (unsigned int index = 0; index < count; ++index) {
        stxlib::OperationResult<stxlib::usize> counted =
            stxlib::fft::Plan64::bytes(blocks[index] / 2, stxlib::fft::Mode::shifted);
        check(counted.succeeded(), "STXlib counts the plan");
        total += *counted.value();
    }
    return total;
}

// The plans' state, tables and workspace come from STXlib's allocator
// (shifted_imdct.hpp); the transform charges their exact bytes (STXlib's
// query) to the Memory before making them (owner, 2026-12-01). So the
// Memory counts the buffers taken from upstream plus the plans, bytes()
// says the same, and the charge is returned when the transform goes.
void transform_trial(Tracking& upstream, stx_vorbis::detail::Memory& memory, const unsigned int small_block,
                     const unsigned int large_block) {
    {
        stx_vorbis::detail::ShiftedImdct<double> workspace(memory);
        workspace.prepare(small_block, large_block);
        const std::size_t plans = workspace.plan_bytes();
        const std::size_t bytes = workspace.bytes();
        check(plans == expected_plan_bytes(small_block, large_block), "the charge is STXlib's count of the plans");
        check(memory.current == bytes && upstream.current == bytes - plans,
              "all transform storage accounted: upstream buffers plus the plans' charge");
        // The charge comes after the buffers and nothing is released before it.
        check(memory.peak == upstream.peak + plans, "the plans are charged last");
        std::vector<double> input(large_block / 2, 0.0);
        std::vector<double> output(large_block, 1.0);
        upstream.forbid = true;
        const std::size_t calls = upstream.calls;
        for (unsigned int repeat = 0; repeat < 32; ++repeat) {
            workspace.execute(0, std::span<const double>(input).first(small_block / 2),
                std::span<double>(output).first(small_block));
            workspace.execute(1, input, output);
        }
        check(upstream.calls == calls && memory.current == bytes, "packet transforms never request allocation");
        for (const double sample : output) check(sample == 0.0, "zero transform");
        upstream.forbid = false;
    }
    check(memory.current == 0, "the transform returns its charge");
}

void transform_bounds(const unsigned int small, const unsigned int large) {
    Tracking measured;
    std::size_t accounted = 0;
    {
        stx_vorbis::detail::Memory memory(std::numeric_limits<std::size_t>::max(), &measured);
        transform_trial(measured, memory, small, large);
        accounted = memory.peak;
    }
    check(measured.current == 0, "transform lifetime cleanup");
    const std::size_t plans = expected_plan_bytes(small, large);
    check(accounted == measured.peak + plans, "the budget a transform needs is its buffers plus its plans");
    Tracking exact;
    {
        stx_vorbis::detail::Memory memory(accounted, &exact);
        transform_trial(exact, memory, small, large);
    }
    // One byte short, and a budget that holds every buffer but not the
    // plans: the charge is refused (limited, bad_alloc) before either plan
    // is made, and nothing stays charged or allocated.
    const std::size_t short_budgets[2]{accounted - 1, measured.peak};
    for (const std::size_t budget : short_budgets) {
        Tracking short_budget;
        stx_vorbis::detail::Memory memory(budget, &short_budget);
        bool rejected = false;
        try { transform_trial(short_budget, memory, small, large); }
        catch (const std::bad_alloc&) { rejected = true; }
        check(rejected && memory.limited && memory.current == 0 && short_budget.current == 0,
              "short transform budget rejected cleanly");
    }
    for (std::size_t failure = 1; failure <= measured.calls; ++failure) {
        Tracking failing;
        failing.fail_at = failure;
        stx_vorbis::detail::Memory memory(accounted, &failing);
        bool rejected = false;
        try { transform_trial(failing, memory, small, large); }
        catch (const std::bad_alloc&) { rejected = true; }
        check(rejected && failing.current == 0 && memory.current == 0, "partial provision releases all allocations");
    }
    std::printf("transform,%u,%u,bytes=%zu,plans=%zu,allocations=%zu\n", small, large, accounted, plans,
                measured.calls);
}

std::vector<std::uint8_t> read_fixture(const char* const path) {
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    check(file.good(), "fixture open");
    const std::streamoff length = file.tellg();
    check(length > 0 && length < 256 * 1024, "fixture extent");
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(length));
    file.seekg(0);
    file.read(reinterpret_cast<char*>(bytes.data()), length);
    check(file.good(), "fixture read");
    return bytes;
}

stx_vorbis::Status decode(stx_vorbis::Decoder& decoder, const std::span<const std::uint8_t> input,
                        Tracking& memory) {
    check(decoder.push(input, true).accepted == input.size(), "complete fixture feed");
    for (;;) {
        const stx_vorbis::Status status = decoder.advance();
        const stx_vorbis::MemoryReport report = decoder.info().memory;
        memory.note_charge();
        check(report.current_bytes == memory.current + report.transform_plan_bytes
                  && report.peak_bytes == memory.accounted_peak,
            "decoder reports exact upstream storage plus the transform plans' charge");
        if (status == stx_vorbis::Status::event) { decoder.acknowledge_event(); continue; }
        if (status != stx_vorbis::Status::pcm) return status;
        check(decoder.consume(decoder.output().frames) == stx_vorbis::Status::ok, "consume");
    }
}
void decoder_bounds(const std::span<const std::uint8_t> input) {
    Tracking measured;
    {
        stx_vorbis::Decoder decoder({}, stx_vorbis::Recovery::strict, stx_vorbis::Synthesis::automatic, &measured);
        measured.observed = &decoder;
        check(decode(decoder, input, measured) == stx_vorbis::Status::end, "measured decode");
        check(decoder.info().memory.transform_plan_bytes
                  == expected_plan_bytes(decoder.info().small_block, decoder.info().large_block),
              "the decoder charges STXlib's count of its plans");
        decoder.reset();
        check(decoder.info().memory.transform_plan_bytes == 0, "reset returns the plans' charge");
        check(decode(decoder, input, measured) == stx_vorbis::Status::end, "reset provisions replacement plans");
        measured.observed = nullptr;
    }
    check(measured.current == 0, "decoder cleanup");
    // The budget is what the limit counted: upstream storage plus the plans.
    for (std::size_t shortage = 0; shortage <= 1; ++shortage) {
        Tracking limited;
        stx_vorbis::Limits limits{};
        limits.memory_bytes = measured.accounted_peak - shortage;
        {
            stx_vorbis::Decoder decoder(limits, stx_vorbis::Recovery::strict, stx_vorbis::Synthesis::automatic, &limited);
            limited.observed = &decoder;
            stx_vorbis::Status status = decode(decoder, input, limited);
            if (status == stx_vorbis::Status::end) {
                decoder.reset();
                status = decode(decoder, input, limited);
            }
            check(status == (shortage == 0 ? stx_vorbis::Status::end : stx_vorbis::Status::resource_limit),
                "exact/one-byte-short decoder budget");
            check(limited.accounted_peak <= limits.memory_bytes, "decoder never exceeds byte cap");
            limited.observed = nullptr;
        }
        check(limited.current == 0, "limited decoder cleanup");
    }
    std::printf("decoder,peak=%zu,upstream_peak=%zu,allocations=%zu\n", measured.accounted_peak, measured.peak,
                measured.calls);
    // The default budget covers the largest stream's plans on top of the
    // decoder's own storage.
    check(stx_vorbis::Limits{}.memory_bytes == stx_vorbis::base_memory_bytes + stx_vorbis::transform_plan_bytes(),
          "default budget raised by exactly the largest plans' bytes");
    check(stx_vorbis::transform_plan_bytes() == expected_plan_bytes(4096, 8192),
          "the largest legal stream's plans are those of blocks 4096 and 8192");
}

void synthesis_selection(const std::span<const std::uint8_t> input) {
    const stx_vorbis::Limits limits{};
    stx_vorbis::OggDemuxer demux;
    check(demux.push(input, true).accepted == input.size(), "selection input");
    stx_vorbis::OggPacket packet{};
    check(demux.next_packet(packet) == stx_vorbis::Status::packet, "identification packet");
    const stx_vorbis::detail::Identification identification =
        stx_vorbis::detail::parse_identification(packet.bytes, limits);
    check(demux.next_packet(packet) == stx_vorbis::Status::packet, "comment packet");
    check(demux.next_packet(packet) == stx_vorbis::Status::packet, "setup packet");
    const stx_vorbis::Synthesis choices[]{stx_vorbis::Synthesis::automatic, stx_vorbis::Synthesis::scalar,
        stx_vorbis::Synthesis::neon, stx_vorbis::Synthesis::sse2, stx_vorbis::Synthesis::avx2,
            stx_vorbis::Synthesis::wasm128, stx_vorbis::Synthesis::autovectorized};
    for (const stx_vorbis::Synthesis choice : choices) {
        stx_vorbis::detail::Setup setup(std::pmr::new_delete_resource());
        setup.identification = identification;
        if (!stx_vorbis::synthesis_available(choice)) {
            bool rejected = false;
            try { stx_vorbis::detail::parse_setup(setup, packet.bytes, limits, std::pmr::new_delete_resource(), choice); }
            catch (const stx_vorbis::detail::DecodeFailure& failure) {
                rejected = failure.status == stx_vorbis::Status::unsupported;
            }
            check(rejected, "unavailable synthesis rejected");
            continue;
        }
        stx_vorbis::detail::parse_setup(setup, packet.bytes, limits, std::pmr::new_delete_resource(), choice);
        stx_vorbis::detail::Memory memory(std::numeric_limits<std::size_t>::max(), nullptr);
        stx_vorbis::detail::Workspace workspace(&memory);
        stx_vorbis::detail::prepare_workspace(workspace, setup, limits);
        const bool automatic = choice == stx_vorbis::Synthesis::automatic;
        check(setup.synthesis == choice && workspace.synthesize != nullptr, "synthesis selected at setup");
        for (unsigned int index = 0; index < 2; ++index)
            check(setup.transforms[index].permutation.empty() == automatic, "unused FFT tables not allocated");
        check(workspace.imdct.prepared() == automatic, "automatic alone owns shifted FFT plans");
        check(workspace.real.empty() == automatic, "only explicit FFT owns complex scratch");
        check((workspace.imdct.bytes() != 0) == automatic, "only automatic owns shifted FFT scratch");
    }
}
} // namespace

int main(const int argc, char** const argv) {
    check(argc >= 2, "fixture paths required");
    transform_bounds(64, 8192);
    transform_bounds(8192, 8192);
    std::vector<std::uint8_t> chain;
    for (int index = 1; index < argc; ++index) {
        const std::vector<std::uint8_t> input = read_fixture(argv[index]);
        synthesis_selection(input);
        decoder_bounds(input);
        chain.insert(chain.end(), input.begin(), input.end());
    }
    decoder_bounds(chain);
    return 0;
}
