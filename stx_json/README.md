# stx_json

JSON (RFC 8259) in standard C++ types: the public package over STXlib's one
JSON reader core (`stxlib/json_tape.hpp`, beside `stxlib::xml`), which
GUI.Forms, STXlib's MCP server and the appliance's web interface all read
through. Bounded memory, named refusals, no recursion.

- `include/stx_json/json.hpp`: the reader (`stx_json::read`, or a `Reader`
  in two steps over caller blocks), its limits and named refusals, and the
  `Document`, a flat value tape with exact integer and correctly rounded
  double queries.
- `include/stx_json/writer.hpp`: `Writer`, which appends checked JSON text
  to a `std::string`, and copies a document's values back out.
- STXlib's `src/algorithms/json/DESIGN.md`: the decisions, the node bound
  and the certification record (JSONTestSuite's implementation-defined
  cases, RFC 8259, fuzzing, bounded memory, speed).
- `tools/json_bench.cpp`: `stx_json_bench`, the speed comparison
  (`-DSTX_JSON_BENCH=ON`; not a test).

It depends on STXlib only: the core and the process's SIMD level, which
picks the scan kernels. Its tests read JSONTestSuite from `third_party/JSONTestSuite`
when that directory is present (`STX_JSON_TEST_SUITE_DIR`).
