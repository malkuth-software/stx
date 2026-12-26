# Codec ownership belongs to stx_png/stx_cng, never the raster library.
list(REMOVE_ITEM stx_sources skia/src/core/SkSharedMutex.cpp)
list(FILTER stx_sources EXCLUDE REGEX "skia/src/(codec|encode|android)/")
list(FILTER stx_sources EXCLUDE REGEX "skia/src/ports/SkImageGeneratorCG\\.cpp$")
list(APPEND stx_sources src/encoded_image.cpp)
# Effects outside the admitted GUI drawing contract. Registration is disabled;
# these factories are neither called by the consumer nor needed by its filters.
list(FILTER stx_sources EXCLUDE REGEX "skia/src/effects/(Sk1DPathEffect|Sk2DPathEffect|SkCornerPathEffect|SkDiscretePathEffect|SkEmbossMask|SkEmbossMaskFilter|SkHighContrastFilter|SkTableMaskFilter|SkTrimPathEffect)\\.cpp$")

# The SIMD tiers (include/stx_skia/simd.hpp): the compiler baseline (128-bit SSE2/NEON) and,
# on x86-64 baseline builds, an avx2_fma variant chosen at run time. No SSSE3, AVX-only,
# ERMS or LoongArch variants; the avx2_fma units are stx_skia's own (CONVERSION.md).
list(FILTER stx_sources EXCLUDE REGEX "skia/src/core/.*_opts_(ssse3|ml3|lasx|avx|erms)\\.cpp$")
if(STX_SKIA_ISA STREQUAL "baseline" AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64)$")
    list(APPEND stx_sources skia/src/opts/SkOpts_ml3.cpp skia/src/core/SkBlitRow_opts_ml3.cpp
        skia/src/core/SkSwizzler_opts_ml3.cpp)
    set(stx_skia_ml3_units ON)
endif()
# The autovectorized forms (include/stx_skia/simd.hpp, Path; docs/ISA_PROFILES.md, "SIMD paths"):
# in the baseline profile, each family's <stem>_autovec.cpp and, on x86-64, <stem>_autovec_ml3.cpp,
# wherever the unit exists, so a family's autovectorized form turns on by existing.
# stx_skia_autovec_families and stx_skia_autovec_ml3_families name the families compiled;
# CMakeLists.txt defines STX_SKIA_AUTOVEC_<FAMILY> and STX_SKIA_AUTOVEC_ML3_<FAMILY> from them, and
# each family's init() offers what is defined.
set(stx_skia_autovec_families "")
set(stx_skia_autovec_ml3_families "")
if(STX_SKIA_ISA STREQUAL "baseline")
    set(stx_skia_autovec_stems
        BLITROW skia/src/core/SkBlitRow_opts
        SWIZZLER skia/src/core/SkSwizzler_opts
        BLITMASK skia/src/core/SkBlitMask_opts
        MEMSET skia/src/core/SkMemset_opts)
    # Probe the actual compilation target. Emscripten does not identify
    # SIMD128 through CMAKE_SYSTEM_PROCESSOR, and scalar Wasm stays scalar.
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        include(CheckCXXSourceCompiles)
        check_cxx_source_compiles("
            #if !defined(__wasm_simd128__) && !defined(__x86_64__) && !defined(__aarch64__) && !defined(_M_X64) && !defined(_M_ARM64)
            #error Unsupported raster target
            #endif
            #if !__has_builtin(__builtin_elementwise_sqrt) || !__has_builtin(__builtin_elementwise_roundeven)
            #error Missing vector arithmetic
            #endif
            int main() { return 0; }" STX_SKIA_CAN_VECTORIZE_RP)
        if(STX_SKIA_CAN_VECTORIZE_RP)
            list(APPEND stx_skia_autovec_stems RP skia/src/opts/SkOpts)
        endif()
    endif()
    list(LENGTH stx_skia_autovec_stems stx_skia_autovec_stem_entries)
    math(EXPR stx_skia_autovec_last "${stx_skia_autovec_stem_entries} - 2")
    foreach(family_index RANGE 0 ${stx_skia_autovec_last} 2)
        math(EXPR stem_index "${family_index} + 1")
        list(GET stx_skia_autovec_stems ${family_index} family)
        list(GET stx_skia_autovec_stems ${stem_index} stem)
        if(EXISTS "${stx_library_root}/${stem}_autovec.cpp")
            list(APPEND stx_sources ${stem}_autovec.cpp)
            list(APPEND stx_skia_autovec_families ${family})
        endif()
        if(stx_skia_ml3_units AND EXISTS "${stx_library_root}/${stem}_autovec_ml3.cpp")
            list(APPEND stx_sources ${stem}_autovec_ml3.cpp)
            list(APPEND stx_skia_autovec_ml3_families ${family})
        endif()
    endforeach()
endif()

# General image effects belong to GUI.Forms. Factory implementations and the
# mask-to-image adapters are removed; core implementations are excluded below.
list(FILTER stx_sources EXCLUDE REGEX "skia/src/effects/imagefilters/")

# CSS/backdrop image evaluation belongs to the first-party GUI.Forms engine.
list(FILTER stx_sources EXCLUDE REGEX "skia/src/core/(SkBlurEngine|SkImageFilter|SkImageFilterCache|SkImageFilterTypes|SkLocalMatrixImageFilter)\\.cpp$")

# Runtime shader compilation and programmable meshes are outside the CPU contract.
list(FILTER stx_sources EXCLUDE REGEX "skia/src/sksl/")
list(REMOVE_ITEM stx_sources skia/src/core/SkKnownRuntimeEffects.cpp)
list(REMOVE_ITEM stx_sources skia/src/core/SkRuntimeEffect.cpp)
list(REMOVE_ITEM stx_sources skia/src/core/SkRuntimeBlender.cpp)
list(REMOVE_ITEM stx_sources skia/src/core/SkMesh.cpp)
list(REMOVE_ITEM stx_sources skia/src/core/SkCapabilities.cpp)
list(REMOVE_ITEM stx_sources skia/src/shaders/SkGainmapShader.cpp)
list(REMOVE_ITEM stx_sources skia/src/shaders/SkRuntimeShader.cpp)
list(REMOVE_ITEM stx_sources skia/src/effects/SkBlenders.cpp)
list(REMOVE_ITEM stx_sources skia/src/effects/colorfilters/SkRuntimeColorFilter.cpp)
list(REMOVE_ITEM stx_sources skia/src/utils/SkShaderUtils.cpp)

# Text enters through external image masks, not Skia glyph drawing.
list(REMOVE_ITEM stx_sources skia/src/core/SkDraw_text.cpp)
list(REMOVE_ITEM stx_sources skia/src/core/SkGlyphRunPainter.cpp)
list(REMOVE_ITEM stx_sources skia/src/core/SkOverdrawCanvas.cpp)
list(REMOVE_ITEM stx_sources skia/src/utils/SkTextUtils.cpp)
list(REMOVE_ITEM stx_sources skia/src/text/GlyphRun.cpp)

# No recorded pictures, capture or deferred picture images.
list(REMOVE_ITEM stx_sources skia/src/capture/SkCapture.cpp)
list(REMOVE_ITEM stx_sources skia/src/capture/SkCaptureCanvas.cpp)
list(REMOVE_ITEM stx_sources skia/src/capture/SkCaptureManager.cpp)
list(REMOVE_ITEM stx_sources skia/src/core/SkBBHFactory.cpp)
list(REMOVE_ITEM stx_sources skia/src/core/SkBigPicture.cpp)
list(REMOVE_ITEM stx_sources skia/src/core/SkPicture.cpp)
list(REMOVE_ITEM stx_sources skia/src/core/SkPictureData.cpp)
list(REMOVE_ITEM stx_sources skia/src/core/SkPictureFlat.cpp)
list(REMOVE_ITEM stx_sources skia/src/core/SkPicturePlayback.cpp)
list(REMOVE_ITEM stx_sources skia/src/core/SkPictureRecord.cpp)
list(REMOVE_ITEM stx_sources skia/src/core/SkPictureRecorder.cpp)
list(REMOVE_ITEM stx_sources skia/src/core/SkRTree.cpp)
list(REMOVE_ITEM stx_sources skia/src/core/SkRecord.cpp)
list(REMOVE_ITEM stx_sources skia/src/core/SkRecordCanvas.cpp)
list(REMOVE_ITEM stx_sources skia/src/core/SkRecordDraw.cpp)
list(REMOVE_ITEM stx_sources skia/src/core/SkRecordOpts.cpp)
list(REMOVE_ITEM stx_sources skia/src/core/SkRecordedDrawable.cpp)
list(REMOVE_ITEM stx_sources skia/src/core/SkRecords.cpp)
list(REMOVE_ITEM stx_sources skia/src/image/SkImage_LazyFactories.cpp)
list(REMOVE_ITEM stx_sources skia/src/image/SkImage_Picture.cpp)
list(REMOVE_ITEM stx_sources skia/src/image/SkPictureImageGenerator.cpp)
list(REMOVE_ITEM stx_sources skia/src/shaders/SkPictureShader.cpp)
list(REMOVE_ITEM stx_sources skia/src/utils/SkMultiPictureDocument.cpp)

# Font parsing, rasterization, text blobs and strike caches are external.
list(REMOVE_ITEM stx_sources skia/src/core/SkDescriptor.cpp)
list(REMOVE_ITEM stx_sources skia/src/core/SkFont.cpp)
list(REMOVE_ITEM stx_sources skia/src/core/SkFontDescriptor.cpp)
list(REMOVE_ITEM stx_sources skia/src/core/SkFontMetricsPriv.cpp)
list(REMOVE_ITEM stx_sources skia/src/core/SkFontMgr.cpp)
list(REMOVE_ITEM stx_sources skia/src/core/SkFontStream.cpp)
list(REMOVE_ITEM stx_sources skia/src/core/SkFont_serial.cpp)
list(REMOVE_ITEM stx_sources skia/src/core/SkGlyph.cpp)
list(REMOVE_ITEM stx_sources skia/src/core/SkScalerContext.cpp)
list(REMOVE_ITEM stx_sources skia/src/core/SkStrike.cpp)
list(REMOVE_ITEM stx_sources skia/src/core/SkStrikeCache.cpp)
list(REMOVE_ITEM stx_sources skia/src/core/SkStrikeRef.cpp)
list(REMOVE_ITEM stx_sources skia/src/core/SkStrikeSpec.cpp)
list(REMOVE_ITEM stx_sources skia/src/core/SkTextBlob.cpp)
list(REMOVE_ITEM stx_sources skia/src/core/SkTypeface.cpp)
list(REMOVE_ITEM stx_sources skia/src/core/SkTypefaceCache.cpp)
list(REMOVE_ITEM stx_sources skia/src/core/SkTypeface_remote.cpp)
list(REMOVE_ITEM stx_sources skia/src/ports/SkFontConfigInterface.cpp)
list(REMOVE_ITEM stx_sources skia/src/ports/SkFontConfigInterface_direct.cpp)
list(REMOVE_ITEM stx_sources skia/src/ports/SkFontConfigInterface_direct_factory.cpp)
list(REMOVE_ITEM stx_sources skia/src/ports/SkFontHost_FreeType.cpp)
list(REMOVE_ITEM stx_sources skia/src/ports/SkFontHost_FreeType_common.cpp)
list(REMOVE_ITEM stx_sources skia/src/ports/SkFontHost_win.cpp)
list(REMOVE_ITEM stx_sources skia/src/ports/SkFontMgr_FontConfigInterface.cpp)
list(REMOVE_ITEM stx_sources skia/src/ports/SkFontMgr_android.cpp)
list(REMOVE_ITEM stx_sources skia/src/ports/SkFontMgr_android_ndk.cpp)
list(REMOVE_ITEM stx_sources skia/src/ports/SkFontMgr_android_parser.cpp)
list(REMOVE_ITEM stx_sources skia/src/ports/SkFontMgr_custom.cpp)
list(REMOVE_ITEM stx_sources skia/src/ports/SkFontMgr_custom_directory.cpp)
list(REMOVE_ITEM stx_sources skia/src/ports/SkFontMgr_custom_embedded.cpp)
list(REMOVE_ITEM stx_sources skia/src/ports/SkFontMgr_custom_empty.cpp)
list(REMOVE_ITEM stx_sources skia/src/ports/SkFontMgr_fontations_empty.cpp)
list(REMOVE_ITEM stx_sources skia/src/ports/SkFontMgr_fontconfig.cpp)
list(REMOVE_ITEM stx_sources skia/src/ports/SkFontMgr_fuchsia.cpp)
list(REMOVE_ITEM stx_sources skia/src/ports/SkFontMgr_mac_ct.cpp)
list(REMOVE_ITEM stx_sources skia/src/ports/SkFontMgr_win_dw.cpp)
list(REMOVE_ITEM stx_sources skia/src/ports/SkFontScanner_fontations.cpp)
list(REMOVE_ITEM stx_sources skia/src/ports/SkScalerContext_mac_ct.cpp)
list(REMOVE_ITEM stx_sources skia/src/ports/SkScalerContext_win_dw.cpp)
list(REMOVE_ITEM stx_sources skia/src/ports/SkTypeface_fontations.cpp)
list(REMOVE_ITEM stx_sources skia/src/ports/SkTypeface_mac_ct.cpp)
list(REMOVE_ITEM stx_sources skia/src/ports/SkTypeface_proxy.cpp)
list(REMOVE_ITEM stx_sources skia/src/ports/SkTypeface_win_dw.cpp)
list(REMOVE_ITEM stx_sources skia/src/text/SlugFromBuffer.cpp)
list(REMOVE_ITEM stx_sources skia/src/text/StrikeForGPU.cpp)
list(REMOVE_ITEM stx_sources skia/src/text/gpu/GlyphVector.cpp)
list(REMOVE_ITEM stx_sources skia/src/text/gpu/SkChromeRemoteGlyphCache.cpp)
list(REMOVE_ITEM stx_sources skia/src/text/gpu/Slug.cpp)
list(REMOVE_ITEM stx_sources skia/src/text/gpu/SlugImpl.cpp)
list(REMOVE_ITEM stx_sources skia/src/text/gpu/StrikeCache.cpp)
list(REMOVE_ITEM stx_sources skia/src/text/gpu/TextBlob.cpp)
list(REMOVE_ITEM stx_sources skia/src/text/gpu/TextBlobRedrawCoordinator.cpp)
list(REMOVE_ITEM stx_sources skia/src/utils/SkCharToGlyphCache.cpp)
list(REMOVE_ITEM stx_sources skia/src/utils/SkCustomTypeface.cpp)
list(REMOVE_ITEM stx_sources skia/src/utils/SkOrderedFontMgr.cpp)
list(REMOVE_ITEM stx_sources skia/src/utils/mac/SkCTFont.cpp)
list(REMOVE_ITEM stx_sources skia/src/utils/mac/SkCTFontCreateExactCopy.cpp)
list(REMOVE_ITEM stx_sources skia/src/utils/win/SkDWriteFontFileStream.cpp)
list(REMOVE_ITEM stx_sources skia/src/utils/win/SkDWrite.cpp)
list(REMOVE_ITEM stx_sources skia/src/core/SkMaskGamma.cpp)
list(REMOVE_ITEM stx_sources skia/src/sfnt/SkOTUtils.cpp)
list(REMOVE_ITEM stx_sources skia/src/sfnt/SkOTTable_name.cpp)

# Owned broadcast invalidation replaces the unused generic message bus.
list(APPEND stx_sources skia/src/core/SkResourceCacheInvalidation.cpp)

# Nothing in the tree includes SkQuadClipper.h or names its classes.
list(REMOVE_ITEM stx_sources skia/src/core/SkQuadClipper.cpp)

# File I/O belongs to the consumer: GUI.Forms reads font files itself, and SkData has no
# file loaders, so the OS file ports go.
list(FILTER stx_sources EXCLUDE REGEX "skia/src/ports/SkOSFile_(posix|stdio|win)\\.cpp$")

# skcms keeps only transfer-function and gamut arithmetic; the ICC parser and the transform
# engine are removed (owner decision, 2026-10-28).
list(REMOVE_ITEM stx_sources skia/modules/skcms/src/skcms_TransformBaseline.cc)
