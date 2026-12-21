# managed-profile fixtures

A small program for the ManagedThread profile's source check
(`../../rewrite/managed_profile.hpp`). A line ending in
`// expect: <rule>` must be reported with that rule (`stxc-<rule>`); no
other line may be. `test_stxc_passes.py` (ManagedProfileFixtureTests) runs
`stxc_rewrite --rules managed-profile` once over the three units, with the
scope `src` (so `host/` stands for the host and its libraries):

- `src/content.cpp`, compiled with `-DSTXLIB_MANAGED_PROFILE=1
  -fno-exceptions`: one root (`entry`, passed to
  `stxlib::ManagedThread::start`) and one site of each kind, reached through
  a template instantiation, a lambda, a callback and a virtual call; the
  same calls in a declared boundary (`transaction`) and in a function no
  root reaches (`never_started`) are not reported;
- `src/exceptions.cpp`, profiled but compiled with `-fexceptions`;
- `src/plain.cpp`, not profiled: it defines `unprofiled_helper`, which
  still counts as foreign, since its unit is not instrumented.

`src/managed_thread.hpp` stands in for STXlib's header (the start call,
the aware heartbeat, the boundary macro).
