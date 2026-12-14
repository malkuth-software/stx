# cond-init fixtures

One file per stage of the conditional-initialisation trace
(`../../rewrite/cond_init.hpp`). A line ending in `// expect: <rule>` must
be reported with that rule (`stxc-<rule>`); no other line may be. Each file
holds the three shapes of its class: a conditional write read without its
condition (rejected), the same read under the condition (accepted), and the
condition carried in a `std::optional` (accepted). `test_stxc_passes.py`
(CondInitFixtureTests) runs `stxc_rewrite --rules cond-init` over them.
