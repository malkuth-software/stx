# stx_json provenance

All of stx_json is original first-party C++ written for the stx libraries
against RFC 8259 (JSON), RFC 3629 and Unicode 15 table 3-7 (UTF-8).

The reader core, its kernels and its number reader moved to STXlib
(`src/algorithms/json/`, 2026-12-05); their provenance is recorded in
STXlib's PROVENANCE.md. What stays here is the standard-typed surface, the
writer, the tests and the benchmark.

`tests/death_check.cmake` is STXlib's (first-party) file of that name.

JSONTestSuite (Nicolas Seriot, MIT, https://github.com/nst/JSONTestSuite)
is the conformance corpus `tests/json_suite_tests.cpp` reads. Its
`test_parsing` directory (commit 1ef36fa01286573e846ac449e8683f8833c5b26a)
is vendored in `third_party/JSONTestSuite` with the suite's LICENSE and a
README; it is test data only, never compiled or installed.

The benchmark's comparison, yyjson (MIT), and the twitter, citm_catalog and
canada corpora are not vendored: `tools/json_bench.cpp` takes yyjson from
`STX_JSON_BENCH_YYJSON_DIR` and the corpora by path.
