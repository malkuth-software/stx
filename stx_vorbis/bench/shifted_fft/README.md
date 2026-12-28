# Automatic synthesis: PCM check and before/after timing

`Synthesis::automatic` computes the inverse MDCT through STXlib's shifted
(odd-frequency) real FFT, `stxlib::fft::Plan64` in `Mode::shifted`
(`../../src/shifted_imdct.hpp`, which writes down the transform identity and
the bin, sign and scale mapping from the BFFT BODFT it replaced on
2026-12-01). The BFFT experiment and provisioning records stay in
[`../bfft/`](../bfft/README.md).

## PCM check

`check_pcm.py` decodes each input with the candidate decoder
(`<build>/stx_vorbis_decode`, automatic synthesis) and a baseline decoder
(`--baseline`, with `--scalar` when `--baseline-scalar`). Every sample must
be finite, and within `2e-6 + 2e-6 |baseline|` of the baseline. It writes
`pcm.json` (largest error, values changed, byte identity with the baseline).
The scalar output's exact hashes are checked by `tools/expected_pcm.py`. The
stx-vorbis workflow runs this check against the same build's explicit scalar
decoder, over the same inputs and chain as `expected_pcm.py` (the example
below uses the two ten-second streams):

```sh
python stx_vorbis/bench/shifted_fft/check_pcm.py --build .build/stx-vorbis \
  --baseline .build/stx-vorbis/stx_vorbis_decode --baseline-scalar \
  --input stx_vorbis/bench/corpus/stereo-10s.ogg stx_vorbis/bench/corpus/surround-10s.ogg \
  --output .build/stx-production-pcm
```

To compare with the BFFT decoder, pass a `stx_vorbis_decode` built at the
commit before the change as `--baseline` (without `--baseline-scalar`).

## Before/after timing

- Whole decoder: `../run.py --build <build> --input <corpus files>
  --modes automatic avx2 scalar --label <name> --output <dir>` on a build
  with `-DSTX_VORBIS_BENCHMARKS=ON`, once at the commit before the change
  (BFFT) and once after (STXlib); `automatic` is the path that changed,
  `avx2`/`sse2`/`neon`/`scalar` are the unchanged complex-FFT controls.
- Kernel: `stx_vorbis_shifted_imdct` prints one CSV row per block size,
  round and implementation (`current` the complex FFT, `stxlib` the shifted
  path in float64, `stxlib-f32` in float32), in the columns
  `stx_vorbis_bodft` printed before the change (its `bodft` rows are BFFT).
  `STX_SIMD_LEVEL` lowers the tier STXlib's plans are made at.
