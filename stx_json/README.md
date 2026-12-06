# stx_json

The JSON reader and writer (RFC 8259) of GUI.Forms and the stx packages:
one canonical reader, in bounded memory, with standard C++ types at its
surface.

- `include/stx_json/json.hpp`: the reader (`stx_json::read`, or a `Reader`
  in two steps over caller blocks), its limits and named refusals, and the
  `Document`, a flat value tape with exact integer and correctly rounded
  double queries.
- `include/stx_json/writer.hpp`: `Writer`, which appends checked JSON text
  to a `std::string`, and copies a document's values back out.
- `DESIGN.md`: the decisions and the certification record (JSONTestSuite's
  implementation-defined cases, RFC 8259, fuzzing, bounded memory, speed).
- `tools/json_bench.cpp`: `stx_json_bench`, the speed comparison
  (`-DSTX_JSON_BENCH=ON`; not a test).

It depends on STXlib only (the process's SIMD level picks the scan
kernels). Its tests read JSONTestSuite from `third_party/JSONTestSuite`
when that directory is present (`STX_JSON_TEST_SUITE_DIR`).
