# stx_json provenance

All of stx_json is original first-party C++ written for the stx libraries
against RFC 8259 (JSON), RFC 3629 and Unicode 15 table 3-7 (UTF-8).

The reader core, its kernels and its number reader moved to STXlib
(`src/algorithms/json/`, 2026-12-05); their provenance is recorded in
STXlib's PROVENANCE.md. What stays here is the standard-typed surface, the
writer, the tests and the benchmark.

`tests/death_check.cmake` is STXlib's (first-party) file of that name.

JSONTestSuite (Nicolas Seriot, MIT, https://github.com/nst/JSONTestSuite)
is the conformance corpus `tests/json_suite_tests.cpp` reads. It is not
vendored in this commit; when it is, it lives in `third_party/JSONTestSuite`
with its own LICENSE.
