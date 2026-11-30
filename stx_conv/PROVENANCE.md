# Provenance

`stx_conv` is the CONV surface of the owner's Compact Ordered Nodal Variation
(CONV*) work. It is not a generic convolution or Gabor library.

Until STXC J9 the package also held the one- and two-dimensional CONV*
resampler (line plans, profiles, the image resize; behaviour reference
`falseywinchnet/plan-paint` revision `3edc452068d646b1ba68d7ae853abb1aa26ff6de`,
`src/conv.cpp` and `src/conv.hpp`, whose licence is retained verbatim in
`LICENSE`), the streaming resizer and the kernel collection. They moved to
`malkuth-software/deprecated_code` (entry `J9`, "replaced by `stxlib::conv`"),
with their tests, measurements and provenance as they were.

## Surfaces

`include/stx_conv/surface.hpp`, `src/surface.cpp` and
`src/detail/surface_kernel.hpp` restate the CPU CONV line cell and tensor
surface of the conv-teapot study (`malkuth-software/conv-teapot`, commit
`fc0a609`, `src/conv_line.hpp` and `src/surface.hpp`, MIT, the owner's own
work) in this repository's house style: seams with cubic-exact end
stencils, the continuous bubble limiter, and exact first derivatives carried
through admission by a one-derivative dual. The teapot's bands, joins, posed
surfaces and model data, its physics (`third_party/zc_phys`, PlaySuite
licence) and its GPU version are not used. `tests/surface/line_reference.txt`
is the first 100 of that repository's reference lines, which its
`tests/make_line_reference.py` wrote from this package's stream model (now
in deprecated_code with the stream). STXlib's `stxlib::conv::Surface`
restates this surface (STX 7d6eef6) with the same arithmetic in the same order.
