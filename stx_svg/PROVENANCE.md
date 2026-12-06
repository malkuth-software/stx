# stx_svg provenance

All of stx_svg is original first-party C++ written for the stx libraries
against the W3C specifications: SVG 1.1 (Second Edition), SVG Tiny 1.2,
the parts of SVG 2 that real files use (`href` without a namespace,
`fr`), CSS 2.1's cascade and selectors, and CSS Color 4 (the keyword
table in `src/values.cpp` transcribes that specification's list).

LunaSVG (MIT), which GUI.Forms' Plan Paint used until this reader replaced
it, was read for how a small reader arranges its work (one document pass,
a flat property set, gradients resolved through `href`). No LunaSVG or
PlutoVG source, table or test is copied here.

The XML underneath is STXlib's (`stxlib::xml`), the path data reader
STXlib's (`stxlib::path_data`, moved there from GUI.Forms' theme
language); both are first-party.
