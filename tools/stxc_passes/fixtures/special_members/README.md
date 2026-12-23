# Fixtures of the special-members pass

`test_stxc_passes.py` (`SpecialMemberTests`) runs clang-tidy's
`cppcoreguidelines-special-member-functions` with the repository's
`special-members` options over each file here, drops what
`special_members_say_nothing` drops, and compares the findings with the
`// expect: cppcoreguidelines-special-member-functions` marks.
`special_members.fail.cpp` holds classes that can be copied or moved by
accident, each marked on its head line; `special_members.pass.cpp` holds the
asks that say nothing and must give no finding.
