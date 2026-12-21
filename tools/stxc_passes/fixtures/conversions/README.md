# Fixtures of the four conversion bans

`test_stxc_passes.py` (`ConversionBanTests`) runs `stxc_rewrite` with the
four rules over each file here and compares its findings with the
`// expect: <check>` marks: a `.fail.cpp` file holds forbidden forms, each
marked on the line its finding is placed at; a `.pass.cpp` file holds the
allowed forms and must give no finding. `value_preserving.pass.cpp` is the
regression fixture for the conversions the bans leave allowed: those that
keep their value and leave nothing pointing at a dead object.

`dangerous_conversion.pass.cpp` holds views that clang's -Wdangling sees
(a standard view of a standard owner, a lifetimebound conversion): the
lifetimebound gate reports those, so this rule must not, and no site is
reported twice.

The fixtures break the bans on purpose; the passes leave
`tools/stxc_passes` out of their scope.
