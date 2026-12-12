# stx_svg

The SVG reader: SVG text to a flat, immutable drawing in bounded memory,
and packs of pre-read drawings for builds that embed their icons.

- `include/stx_svg/drawing.hpp`: the drawing (draws, paths, paints, slots,
  gradients with ready ramps, clips, masks with their content, labels,
  frame, diagnostics) and its
  validation.
- `include/stx_svg/reader.hpp`: the reader in four steps over three caller
  blocks, its limits and its named refusals; `read_drawing` for callers that
  let it allocate.
- `include/stx_svg/pack.hpp`: many named drawings in one block.
- `tools/svg_pack.cpp`: `stx_svg_pack OUTPUT INPUT...`, the build tool
  (`stx_svg::pack_tool`).

The optional third argument of `read_drawing` supplies a `TextSource` and
an element id. An empty id selects the entire picture. XML, the cascade,
positions and references stay in the reader. The provider turns a styled
UTF-8 run into a borrowed outline and advance. It must return consistent
results on both the counting and writing walks. The resulting paths
work with the existing drawing pack. With no provider the reader records
`Skipped::text` and continues. The caller keeps the provider and selection
alive through both walks.

GUI.Forms plays drawings through its painter. It depends
on STXlib only. The design is GUI.Forms' `work/stx-svg/DESIGN.md` and
`DESIGN_OUTPUT_FIRST.md`.
