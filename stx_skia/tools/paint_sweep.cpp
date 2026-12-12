// Deterministic valid drawing jobs. Save the actual output before timing,
// including row padding and masks, for comparison with the original code.
#include "stx_skia/generator_kernels.hpp"
#include "stx_skia/gradient_kernels.hpp"
#include "stx_skia/shadow_kernels.hpp"
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <vector>

namespace {
namespace k = stx_skia::kernels;
namespace g = stx_skia::gradient;
namespace b = stx_skia::blit;
using Clock = std::chrono::steady_clock;
using Bytes = std::vector<std::uint8_t>;

void record(std::ofstream& stream, std::span<const std::uint8_t> bytes) {
    stream.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
}
template<class Job>
void time_job(const char* name, Job& job, unsigned repeats) {
    std::array<double, 7> samples{};
    for (double& t : samples) {
        const Clock::time_point start = Clock::now();
        for (unsigned i = 0; i < repeats; ++i) { job(); }
        t = std::chrono::duration<double,std::micro>(Clock::now()-start).count()/repeats;
    }
    std::sort(samples.begin(), samples.end());
    std::printf("%s %.3f us\n",name,samples[3]);
}
struct Ramp {
    k::DeviceMap map{};
    k::GradientGeometry geometry{};
    k::PreparedRamp ramp{};
    SkIRect area{};
    k::PixelScratch pixels{};
    void operator()() {
        if (k::gradient_pixels(map,geometry,ramp,area,pixels) != k::GeneratorStatus::written) { std::abort(); }
    }
};
struct Mask {
    k::PixelScratch& pixels;
    k::CoverageView coverage;
    void operator()() {
        if (k::apply_coverage(pixels,coverage) != k::GeneratorStatus::written) { std::abort(); }
    }
};
struct Soft {
    k::CoverageView coverage;
    float sigma{};
    k::BlurScratch scratch{};
    void operator()() {
        if (k::blur_coverage(coverage,sigma,scratch) != k::GeneratorStatus::written) { std::abort(); }
    }
};
struct ShadowJob {
    SkIRect bounds{};
    stx_skia::shadow::OuterShadow outer{};
    stx_skia::shadow::InsetShadow inner{};
    stx_skia::shadow::ShadowScratch scratch{};
    Bytes alpha{};
    std::size_t stride{};
    bool inset{};
    void operator()() {
        using namespace stx_skia::shadow;
        const ShadowStatus result = inset ? inset_shadow_coverage(bounds,inner,alpha,stride,scratch) :
                                            outer_shadow_coverage(bounds,outer,alpha,stride,scratch);
        if (result != ShadowStatus::drawn && result != ShadowStatus::nothing) { std::abort(); }
    }
};
void shadows(std::ofstream& output) {
    ShadowJob job{};
    job.scratch.reserve(1100U*550U,1200);
    const SkRect rect = SkRect::MakeXYWH(12.25F,9.5F,480.0F,165.75F);
    for (float sigma : {0.25F,1.5F,4.0F}) {
        job.bounds = SkIRect::MakeWH(512,192);
        job.inset = true;
        job.stride = 519;
        job.alpha.resize(519U*192U);
        job.inner.clip = SkRRect::MakeRect(SkRect::MakeXYWH(10,15,480,156));
        job.inner.outside = SkRect::MakeXYWH(-10,-10,540,220);
        job.inner.sigma = sigma;
        for (const SkRect hole : {SkRect::MakeEmpty(), SkRect::MakeXYWH(24,30,440,115),
                                  SkRect::MakeXYWH(103,80,4,4)}) {
            job.inner.hole = SkRRect::MakeRect(hole);
            job();
            record(output,job.alpha);
            if (sigma == 4 && hole.width() == 440) { time_job("integer inset",job,25); }
        }
    }
    for (const float radius : {0.0F,12.0F,40.5F}) {
        job.outer = {SkRRect::MakeRectXY(rect,radius,radius), 3.25F, {}};
        job.inner = {job.outer.shape,SkRRect::MakeRectXY(rect.makeInset(8,8),radius,radius),
                     SkRect::MakeXYWH(-100,-100,800,500),3.25F,{}};
        for (bool inset : {false,true}) {
            job.inset = inset;
            for (SkIRect box : {SkIRect::MakeWH(512,192),SkIRect::MakeXYWH(138,12,179,60),
                                SkIRect::MakeXYWH(-7,31,38,60),SkIRect::MakeXYWH(467,99,53,110)}) {
                job.bounds = box;
                job.stride = static_cast<std::size_t>(box.width())+7U;
                job.alpha.assign(job.stride*static_cast<std::size_t>(box.height()),19);
                job();
                record(output,job.alpha);
                if (box.width()==512) {
                    std::printf("radius %.1f ",radius);
                    time_job(inset ? "inset" : "outer",job,12);
                }
            }
        }
    }
}
struct Fill {
    b::BlitTarget target{};
    b::BlitClip clip{};
    g::GradientRow row{};
    void operator()() {
        if (g::fill_gradient(target,clip,{&row,1}) != b::BlitStatus::success) { std::abort(); }
    }
};

void run(std::ofstream& output, int w, int h, bool timing) {
    const unsigned width = static_cast<unsigned>(w), height = static_cast<unsigned>(h);
    const std::size_t pitch = width+11U;
    Bytes alpha(pitch*height);
    for (std::size_t i = 0; i < alpha.size(); ++i) { alpha[i] = static_cast<std::uint8_t>((43*i+17*i/13)%256); }
    const std::array<SkColor,3> inks{0xd1f01120,0x70437462,0xfa818495};
    Ramp job{};
    job.area = SkIRect::MakeXYWH(-7,9,w,h);
    job.pixels.reserve(width*height);
    const SkPoint a = SkPoint::Make(0.25F,2.5F);
    const SkPoint c = SkPoint::Make(121.125F,42.0F);
    const std::array<k::GradientGeometry,6> shapes{
        k::LinearGradient{a,{c.fX,a.fY}},k::LinearGradient{a,{a.fX,c.fY}},
        k::LinearGradient{a,c},k::RadialGradient{c,115.0F},
        k::FocalGradient{a,c,112.0F,5.0F},k::ConicGradient{c,-45.0F,315.0F}};
    constexpr std::array<const char*,6> names{"horizontal","vertical","diagonal","radial","focal","conic"};
    for (const k::GradientSpread spread : {k::GradientSpread::pad,k::GradientSpread::repeat,
                                           k::GradientSpread::reflect,k::GradientSpread::decal}) {
        if (!job.ramp.prepare(SkSpan<const SkColor>(inks.data(), inks.size()),{},spread)) { std::abort(); }
        for (const float scale : {1.0F,-1.25F}) {
            job.map = {scale,0.75F,3.125F,-0.25F};
            for (std::size_t i = 0; i < shapes.size(); ++i) {
                job.geometry = shapes[i];
                job();
                record(output,job.pixels.view().pixels);
                if (timing && scale == 1 && spread == k::GradientSpread::pad) {
                    time_job(names[i],job,4);
                }
            }
        }
    }
    const k::CoverageView full{alpha,pitch,w,h,-7,9};
    for (int shift : {0, w/3, -w/2, w+4}) {
        job();
        Mask mask{job.pixels, {alpha,pitch,w,h,-7+shift,9-shift/2}};
        mask();
        record(output,job.pixels.view().pixels);
        if (timing && shift >= 0) { time_job(shift == 0 ? "mask" : shift > w ? "outside" : "partial",mask,12); }
    }
    if (timing) {
        const Bytes saved = alpha;
        for (unsigned mode = 0; mode < 3; ++mode) {
            for (unsigned y = 0; y < height; ++y) {
                for (unsigned x = 0; x < width; ++x) {
                    const unsigned edge = x < 11 || x+11 >= width ? 91U : 255U;
                    alpha[y*pitch+x] = static_cast<std::uint8_t>(mode==0 ? 255U : mode==1 ? 0U : edge);
                }
            }
            job();
            Mask mask{job.pixels,full};
            mask();
            record(output,job.pixels.view().pixels);
            time_job(mode==0 ? "solid" : mode==1 ? "clear" : "bands",mask,24);
        }
        std::copy(saved.begin(),saved.end(),alpha.begin());
    }
    Soft blur{full};
    blur.scratch.reserve((width+64U)*(height+64U),std::max(w,h)+64);
    for (float sigma : {0.0F,0.5F,1.0F,2.5F,5.5F,9.0F}) {
        blur.sigma = sigma;
        blur();
        record(output,blur.scratch.view().pixels);
        if (timing) { std::printf("sigma %.1f ",sigma); time_job("blur",blur,3); }
    }
    if (timing) {
        for (float sigma : {135.0F,136.0F}) {
            Soft large{{alpha,pitch,17,9,-2,1},sigma};
            large.scratch.reserve(850U*850U,850);
            large();
            record(output,large.scratch.view().pixels);
        }
    }
    const std::array<float,3> stops{0.0F,0.35F,1.0F};
    std::array<std::uint32_t,130> colours{};
    for (std::size_t i=0; i<colours.size(); ++i) { colours[i]=0x9f001220U + (static_cast<unsigned>(i)<<16U); }
    const std::size_t stride = 4U*width + 12;
    Bytes buffer(stride*height,117);
    Fill sample{};
    sample.row.ramp = {stops,colours};
    sample.row.area = {0,0,w,h};
    sample.row.field.ux = 1.0/width;
    sample.row.field.vy = 1.0/height;
    const b::ClipArea rectangle{0.125,0.25,w-0.25,h-0.5};
    b::ClipShape shape{};
    shape.rect = rectangle;
    shape.rounded = b::RoundedClipArea{rectangle,7.75};
    const std::optional<b::BlitClip> rounded = b::clip_of_shape(shape);
    if (!rounded) { std::abort(); }
    std::vector<std::uint16_t> weights(width*height);
    for (std::size_t i=0;i<weights.size();++i) { weights[i]=static_cast<std::uint16_t>(i%257); }
    for (unsigned type=0;type<3;++type) {
        sample.clip = type==0 ? b::clip_of_pixels(sample.row.area) : *rounded;
        if (type==2) { sample.clip.mask = b::CoverageClipView{weights,width,height,0,0}; }
        for (unsigned axis=0;axis<4;++axis) {
            sample.row.field.ux = axis==2 ? 0 : 1.0/width;
            sample.row.field.uy = axis==0 ? 0 : 1.0/height;
            sample.row.field.shape = axis==3 ? g::Shape::radial : g::Shape::linear;
            for (bool masked : {false,true}) {
                sample.row.coverage = masked ? b::CoverageSource{alpha,width,height,pitch,0,0} : b::CoverageSource{};
                for (bool opaque : {false,true}) {
                    std::fill(buffer.begin(),buffer.end(),117);
                    sample.target = {buffer.data(),stride,width,height,opaque};
                    sample();
                    record(output,buffer);
                    if (timing && !opaque && axis<2) {
                        std::printf("clip%u axis%u mask%d ",type,axis,masked);
                        time_job("fill",sample,3);
                    }
                }
            }
        }
    }
}
}
int main(int argc,char** argv) {
    if (argc != 2) { return 2; }
    std::ofstream output(argv[1],std::ios::binary);
    for (int w : {1,2,7,15,16,17,63,64,65,255,256,257,513}) {
        run(output,w,1,false);
        run(output,w,19,false);
    }
    // Check the mixed coverage path at a partially visible source,
    // with nested clips, non-repeating ramp entries and all mask values.
    for (unsigned j = 0; j < 64; ++j) {
        constexpr std::uint32_t width = 389, height = 13;
        std::array<float,2> stops{0,1};
        std::array<std::uint32_t,65> ramp{};
        for (unsigned i = 0; i < ramp.size(); ++i) {
            const unsigned a = (i*71U + j*43U) % 256U;
            ramp[i] = (a<<24U) | (a<<16U) | ((a/2U)<<8U) | a/3U;
        }
        Fill fill{};
        fill.row.area = {0,0,width,height};
        fill.row.field.ux = 0.019;
        fill.row.field.uy = j%2U == 0U ? 0.0 : -0.036;
        fill.row.field.spread = static_cast<g::Spread>(j%3U);
        fill.row.ramp = {stops,ramp};
        Bytes edges(411*height);
        for (std::size_t i = 0; i < edges.size(); ++i) {
            edges[i] = static_cast<std::uint8_t>((i*17U+j)%256);
        }
        if (j%4U < 2U) { fill.row.coverage = {edges,335,height,411,25,1}; }
        b::ClipShape shape{};
        shape.rect = {0.25,0.5,386.5,11.75};
        shape.rounded = b::RoundedClipArea{{1,1,380,11},5.25};
        shape.outer_rounded = b::RoundedClipArea{{0,0,382,13},6.25};
        std::vector<std::uint16_t> mask(width*height);
        for (std::size_t i=0;i<mask.size();++i) { mask[i]=static_cast<std::uint16_t>((i+j)%257); }
        if (j%8U < 4U) { shape.mask = b::CoverageClipView{mask,width,height,-13,2}; }
        fill.clip = b::clip_of_shape(shape).value();
        Bytes target(width*height*4U,96);
        fill.target = {target.data(),width*4U,width,height,j%5U==0};
        fill();
        record(output,target);
    }
    run(output,512,192,true);
    shadows(output);
    output.close();
    return output.good()?0:1;
}
