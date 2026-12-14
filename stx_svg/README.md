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
an element: an id, or an element path from the root (`/svg/g[2]/path`,
XPath's child steps). An empty one selects the entire picture. An item's
drawing depends only on the item, the elements holding it and what they
reference: the rest of the document is not walked.

Text is divided at the provider. The reader keeps the SVG side: the
cascade of the text properties (font and its parts, spacing, kerning,
anchors, baseline-shift, dominant- and alignment-baseline,
text-decoration, direction, unicode-bidi, writing-mode, the glyph
orientations, xml:lang, xml:space, and Tiny 1.2's text-align,
display-align and line-increment), white space, the x, y, dx, dy and
rotate lists across nested elements, text chunks and their anchors,
textLength over any number of runs, the runs of a textPath and the pen at
its path's end after it, the lines of a textArea (tbreak, breaks at
UAX #14 opportunities from `stxlib::textlayout`, greedy fill, overflow
hidden, start at the right edge right to left, columns from the right
edge in vertical text), vertical text (on a path too), and the
visual order of a chunk's or a line's pieces of one bidi level (UAX #9
rule L2, with unicode-bidi as explicit formatting characters). SVG fonts
(font, font-face, glyph, missing-glyph, hkern, vkern) are the reader's
own: it chooses glyphs (first match in document order, arabic-form by
the Unicode joining types over the Arabic blocks, across element
boundaries within a chunk, orientation and lang),
advances and kerns them, turns them by the glyph orientations, lays them
along a textPath, and draws their paths; TextSource::font_run tells the
provider such a run exists. Downloadable fonts are refused: a drawing
never fetches.
The provider gives a paragraph's bidi levels and turns a styled UTF-8
run into a borrowed outline, its advance and rise, its face's ascent and
descent, and its decoration lines; font selection, fallback and shaping
are its own. A document with text takes up to three measuring walks
before the counting walk (bidi levels, textLength, then chunk widths and
textArea lines), and the provider must answer the same run the same way
in each. A paragraph that is left to right throughout is laid out at the
pen, as in a document without bidi. The resulting paths work with the
existing drawing pack. With no provider the reader records
`Skipped::text` and continues. The caller keeps the provider and
selection alive through every walk.

GUI.Forms plays drawings through its painter. It depends
on STXlib only. The design is GUI.Forms' `work/stx-svg/DESIGN.md` and
`DESIGN_OUTPUT_FIRST.md`.
