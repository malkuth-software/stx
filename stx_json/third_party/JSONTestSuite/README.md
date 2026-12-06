# JSONTestSuite (test_parsing only)

- Source: https://github.com/nst/JSONTestSuite
- Commit: 1ef36fa01286573e846ac449e8683f8833c5b26a
- Licence: MIT, Copyright (c) 2016 Nicolas Seriot; the notice is in LICENSE
  beside this file.
- Fetched: 2026-12-06, with the owner's approval.

Only `test_parsing/` (318 files: y_ must read, n_ must be refused, i_ are
implementation-defined) and the suite's LICENSE are kept here. The rest of
the upstream repository (its runner, results, article and the `parsers/`
tree, which holds other projects' code under their own licences) is not
copied.

Used by `tests/json_suite_tests.cpp` (ctest `stx_json_suite_tests`), which
holds stx_json's decision for each of the 35 i_ files. A test file is data
only and is never compiled or linked into stx_json.

To update: replace `test_parsing/` and LICENSE from a newer commit, record
the commit here, and decide every new i_ file in the test (an undecided i_
file fails it).
