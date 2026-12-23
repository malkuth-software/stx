# stxc_passes: the STXC sweeping passes (audit D1 and D2)

Each line of the STXC audit's D1 list that wave 1 left open, and the D2
integer rewrite, is one **pass** here: a gate (a CI check that fails on a
violation) and, where the rule can be applied mechanically, a fixer. The
passes touch nearly every file, and rollup 2 merges several branches, so
every fixer is a script that can be run again on any tree: on a tree it has
fixed, it changes nothing; after a merge, it fixes what the merge brought.

The same `stxc_passes.py`, `rewrite/` and tests are in GUI.Forms, STXlib and
stx (`tools/stxc_passes/`), each with its own `passes.toml` and baselines.
GUI.Forms holds the master copy; copy the three files over when they change.

## The passes

In apply order (`passes.toml`):

| pass | item | kind | fixer | rule |
|---|---|---|---|---|
| `cctype` | D1 | text | by hand | no `<cctype>`; STXlib `ascii.hpp` |
| `virtual-default-argument` | D1 | text | by hand | no default argument on a virtual function or overrider (the painter's 7) |
| `macro` | D1 | text | verdicts | `constexpr` instead of `#define` constants and function-like macros |
| `thrown-type` | D1 | tidy | by hand | thrown types derive from `std::exception` (`hicpp-exception-baseclass`) |
| `switch-default` | D1 | tidy | by hand | a default, or every enumerator named (`bugprone-switch-missing-default-case`, `-Wswitch`) |
| `one-declarator` | D1 | tidy | fix-its | one declarator per declaration (`readability-isolate-declaration`) |
| `c-style-cast` | D1 | tidy | fix-its | no C-style casts (`google-readability-casting`) |
| `initialised` | D1 | tidy | fix-its | every variable initialised at declaration (`cppcoreguidelines-init-variables`) |
| `implicit-bool` | D1 | tidy | fix-its | no implicit bool conversion (`readability-implicit-bool-conversion`, strict) |
| `comma` | D1 | tool | verdicts | no comma operator |
| `public-data-struct` | D1 | tool | rewrite | a class with public data is a struct |
| `shadow` | D1 | tidy | verdicts | `-Wshadow-all` |
| `narrowing` | D1 | tidy | verdicts | implicit narrowing and sign changes (`-Wconversion -Wsign-conversion -Wdouble-promotion`, `bugprone-narrowing-conversions`) |
| `special-members` | D1 | tidy | verdicts | special members all or none (`cppcoreguidelines-special-member-functions`), save what says nothing (below) |
| `unused` | D1 | tidy | verdicts | no unused variable, parameter or function (`-Wunused*`) |
| `integer-types` | D2 | tool | rewrite | fixed-width integers; container loop counters `std::size_t` |
| `narrow-multiply` | IU3 | tool | gate | no `*` computed in `int` from a promoted unsigned operand narrower than int that can overflow it |
| `array-decay` | IU3 | tool | gate | no array-to-pointer decay that no extent check, named helper or count of the array's own size beside it covers |
| `dangerous-conversion` | IU3 | tool | gate | no view made implicitly from a temporary that outlives the statement (where -Wdangling does not see it), no `std::unique_ptr` upcast to a base without a virtual destructor, no text from a character pointer that may be null |
| `virtual-base` | IU3 | tool | gate | no derived-to-base conversion through a virtual base |
| `cond-init` | I2 | tool | by hand, verdicts required | every path reaching a read establishes its write (below) |

Kinds: **text** passes read source text with comments and literals blanked
and need no build. **tidy** passes run clang-tidy (the build compiler's
own, LLVM 23) over the build's `compile_commands.json`; compiler warnings
are read through clang-tidy as `clang-diagnostic-*`, so a warning gate has a
baseline instead of breaking the build before its sites are fixed. **tool**
passes run `rewrite/stxc_rewrite`, a Clang 23 LibTooling program
(`stxc_rewrite.cpp` says what each rule matches and changes).

A fixer writes clang-apply-replacements YAML per unit and the fixes are
applied once each, so a header included by many units is edited once.
Before they are applied, every path in the YAML is respelled as its real
path: clang-tidy names a header as the `#include` that reached it spelled
it (`lifecycle/../accelerator/x.hpp` and `accelerator/x.hpp`), and
clang-apply-replacements merges one fix from several units only when the
spellings agree. The first sweep (rollup 2) applied an implicit-bool fix
twice that way: `connected_ && window_` became
`connected_ && ((window_ != nullptr) != nullptr)`, which broke the three
units including it, and the next pass reported them as not parsing.

A pass's `fix_exempt` zones are read by its gate but left alone by its
fixer: the sites there need a hand fix, and carry the baseline's verdict
until they have one.

### The conversion bans (IU3)

The integrity upgrade's section 3 bans four silent conversions that are
dangerous or may be undefined, and leaves every conversion that keeps its
value and leaves nothing pointing at a dead object allowed (`int32_t` to
`double`, `float` to `double`, unscoped enum to `int`, `T*` to `void*`, a
widening converting constructor, an upcast to a base with a virtual
destructor). Implicit narrowing and sign changes are the `narrowing`
pass's (`-Wconversion`), and a view clang's -Wdangling sees dangle is the
lifetimebound gate's; the bans report neither again. They are `stxc_rewrite` rules, gates only, run in their own
invocation; its first lines say what each matches. What they see and what
they do not:

- They read the units of one build's `compile_commands.json`, templates as
  instantiated there. Code another target or configuration compiles (the
  other platforms' hosts, GUI.Forms' checked-borrow build) is not read.
- `narrow-multiply` judges an operand's range by its constant value or its
  type; it does not follow values through variables, so `u16 * int` is
  reported whatever the int holds. Addition, subtraction and shifts are not
  reported (16-bit sums cannot overflow `int`; shifts are defined).
- `array-decay` is there for the bound's loss: once an array is a bare
  pointer, nothing keeps a later read or write within it. It leaves out the
  plain call that passes the array's own element count beside it, as the
  next argument, a constant (`fill(buffer, sizeof(buffer))` for a `char`
  array, `sum(table, table_count)`): the bound travels with the pointer as
  a view's count does. A smaller or computed count, a size in bytes of
  wider elements, or the size given before the array is reported. It also
  leaves out a subscript's base, a string literal,
  `__func__`, a constant character array a string literal initializes
  (`constexpr char message[] = "..."`: the literal under a name), a
  conditional of those (`c ? "on" : "no"`: arms of one
  length make the conditional itself the array that decays), and the
  compiler's own code (a range for's begin). A bound lost without a
  decay (`&array[0]`, `std::data`) is not seen. The helpers are
  `[pass.options] helpers`, qualified names without template arguments;
  `Name::*` admits every member. A decay inside a helper is allowed, and
  so is a decay of an array an extent check registers: a local made from
  the array by a constructor in `[pass.options] extent_checks` (the FFT
  kernels' `CheckedLocalExtent`), declared before
  the decay in the same function, in a block that still holds it. A helper
  that is not an extent check registers nothing. The registration is trusted; whether
  every access stays inside the extent is the checked-lane run's question
  (STXC C2), not this pass's.
- `dangerous-conversion` reads implicit conversions through a constructor
  or a conversion operator, and every construction, `=`, `+=`, `append`,
  `assign` and `reset` of the standard types it names:
  - `-view-temporary`: a view (`std::span`, `std::basic_string_view`,
    `stxlib::View`, `MutableView`, `TextView`, the `gui_forms` borrow
    types, any `gsl::Pointer`) made from a temporary that is not a view,
    which then initializes a variable or member, is returned or is
    assigned. Left to -Wdangling, so never reported twice: a conversion
    whose parameter or object is `lifetimebound`, and a `gsl::Pointer` view
    of a `gsl::Owner` (clang marks the standard containers and strings). A
    view passed as an argument ends with the statement and is not reported;
    a view carried out through another object's constructor is not seen.
  - `-owner-upcast`: a `std::unique_ptr<Base>` with `std::default_delete`
    from a pointer to or owner of a derived class, when `Base`'s
    destructor is not virtual. STXlib's `Unique` and `Shared` record the
    destroy function of the type they made, and `std::shared_ptr` its
    deleter, so their upcasts are safe and not read.
  - `-null-text`: a `std::basic_string` or `basic_string_view` made,
    assigned or appended from a character pointer that may be null; one
    that cannot be is not reported: a literal, an array,
    `c_str()` or `data()` of a `std::basic_string`, `data()` of a non-empty
    `std::array` (a text buffer); `what()` of `std::exception` or a class
    derived from it; a call to a function marked `returns_nonnull` (GUI.Forms
    spells it `GUI_FORMS_RETURNS_NONNULL`), or to one whose body the unit
    holds, that no override replaces, and whose every return is one of these (the
    `*_name(value)` tables); a named pointer inside the arm of a conditional,
    or the right of `&&` or `||`, that tested it against null; inside an
    `if` that tested it, or after an `if` in the same block that leaves when
    it is null (both only for a pointer that is itself `const`); a `const`
    pointer variable (not a parameter) initialized with one of these; and a
    conditional of those. An element of an array of pointers (`argv[i]`
    included: `argv[argc]` is null) may be null and is reported; comparisons,
    `find` and the other members that take a character pointer are not read.
- `virtual-base` admits an operand that names an object by value (a
  variable that is neither a reference nor a pointer, or a temporary) and
  a conversion inside a named helper; every other conversion through a
  virtual base is reported, whether or not the object is alive.

Their fixtures (`fixtures/conversions/`) hold each forbidden form, the
allowed forms, and a regression file of the value-preserving conversions
no ban may catch.
### The conditional-initialisation trace (cond-init)

`initialised` gives every variable a value where it is declared, so no read
sees indeterminate memory; but the value it writes is often a placeholder
(`0`, `false`, `nullptr`, `{}`) the program never meant to read. cond-init
(`rewrite/cond_init.hpp` and `.cpp`) checks the meaning: for every read,
every path reaching it must establish the write. A write under a condition
accepts only reads whose path carries that condition; any other read is
reported, and each report is fixed by construction (write unconditionally,
or carry the condition in a `std::optional` or a state type). Its pass has
`verdicts = "required"`: `check` fails while any baseline entry still says
`unreviewed:`; and `gate = "after-review"`: a check of every pass leaves it
out until its baseline is recorded with a verdict on every entry, so a
pending or unreviewed first baseline does not fail every other change.

Five stages, each a fixture under `fixtures/cond_init/` and a rule:

| stage | rule | reported |
|---|---|---|
| 1 locals | `stxc-cond-init-local` | a read where some path holds the placeholder (or no write at all) and another the write |
| 2 members | `stxc-cond-init-member`, `-member-state` | a member read during construction before every path wrote it; one a constructor leaves unwritten on some path; one left at its default initialiser on some paths and written on others |
| 3 buffers | `stxc-cond-init-buffer` | an element read that a path has not written (constant indices tracked per element, others against the whole buffer) |
| 4 out-parameters | `stxc-cond-init-out` | a read after a call that writes the value through a reference or pointer on some paths, unless the read's path tests the call's result; the callee's per-function summary says when it writes |
| 5 C ABI records | `stxc-cond-init-abi` | a field of a record with a `struct_size` member accessed beyond the size the path has compared `struct_size` with |

What it cannot see is printed with `check`, beside counts over the units it
read: values whose address escapes (taken, captured, passed to a callee it
cannot summarise) are not traced; class types other than `std::array` are
not traced; aliasing through pointers and references is not followed;
members are traced inside constructors only, and a call that hands `this`
on counts as writing every member on some paths; callees without a body in
the unit, in system headers, or virtual count as writing on some paths, so
a read after them is reported; templates are traced in their first
instantiation; past fixed sizes it drops conditions, which reports more,
never less. A clean run says the trace found no such read on the units it
read, and no more than that.

### The ManagedThread profile's check (managed-profile)

`stxc_rewrite --rules managed-profile` reads the units compiled with
`stxlib_managed_profile` (their command line defines
`STXLIB_MANAGED_PROFILE`; `cmake/StxlibManagedProfile.cmake`) and says
where the safe-point plugin (`tools/managed_safepoints`) cannot prove that a
condemned run reaches a safe point: a call into project code no profiled
unit defines, a virtual call that may reach one, a call through a function
pointer, a profiled callback handed to foreign code, the address of an
inline function, inline assembly, setjmp and longjmp, and a profiled unit
built with exceptions. Only sites reachable from a ManagedThread entry
count; a declared cancellation boundary (`STXLIB_MANAGED_BOUNDARY`) stops
the walk, and STXlib's own functions decide their own safe points.
`rewrite/managed_profile.hpp` has the graph and the blind spots.

It is whole-program: facts from every unit are judged together, so
`stxc_passes.py` runs it once over every profiled unit in scope, in shard 1
of a sharded check, whatever a pull request's selection. Its counts
(`managed-*`) go into `--coverage` under `(whole program)`. STXlib's own
units are never profiled, so its gate reads none; GUI.Forms' content
targets are what it judges. The fixtures are in `fixtures/managed_profile`
(ManagedProfileFixtureTests).

### What special-members does not ask (special-members)

The rule is there for a class that can be copied or moved by accident: one
that frees in its destructor while an implicit copy shares what it frees.
clang-tidy asks every class that declares one special member for all five;
two of its asks say nothing and are not findings:

- the move members of a class whose copy constructor and copy assignment
  are deleted (`AllowMissingMoveFunctionsWhenCopyIsDeleted`): a
  user-declared copy suppresses the implicit move, so an rvalue finds the
  deleted copy;
- the destructor of a class whose declared copy and move members are all
  deleted (`special_members_say_nothing` in `stxc_passes.py`, read from the
  class's text): it is neither copied nor moved, and its implicit
  destructor is the only one it can have.

`fixtures/special_members` holds both shapes and the classes still
reported (`SpecialMemberTests`).

### What the rewrites keep

- **public-data-struct**: every declaration of the class changes keyword
  (two phases: the classes are collected from every unit, then each unit
  rewrites the declarations it sees, forward and friend declarations
  included); members before the first access specifier get `private:`;
  bases without an access get `private`. Templates are reported, not
  rewritten. After the rewrite, `apply` lists `class Name` declarations
  left in files no unit compiled (another platform's host) or namesakes.
  MSVC mangles `class` and `struct` differently, so those must agree.
- **integer-types**: a spelling replaces a type only where it names the
  same type on the target (checked per unit against the target's integer
  widths): `int` is `std::int32_t`, `unsigned` `std::uint32_t`, `short`
  `std::int16_t`, `unsigned short` `std::uint16_t` in GUI.Forms and stx;
  STXlib uses its own `i32`, `u32`, `i16`, `u16`, `i64`, `u64` and `usize`
  (`stxlib/types.hpp`, bare inside `namespace stxlib`, qualified outside).
  `long` and `unsigned long` differ between LP64 and LLP64 and stay as
  smells; so does `long long` outside STXlib (`std::int64_t` is `long` on
  Linux). A container loop counter (compared with a `std::size_t` bound,
  starting at a literal, stepping by one, used only as an index, a
  size-typed argument or in comparisons) becomes the size type; count-down
  loops, other steps and counters that are subtracted, stored or passed as
  an `int` are smells, left as written. `main`, `extern "C"`, macro text,
  C headers (`*.h`) and the host surface are left alone. Afterwards each
  changed file includes `<cstdint>` or `<cstddef>` itself; with alias
  spellings, each file the rewrite changed that names an alias includes the
  header declaring them (`[spelling] alias_header`, STXlib's
  `"stxlib/types.hpp"`), beside the includes of its directory. A header
  that saw the alias only through what one unit included before it broke
  every other unit (rollup 2: `require.hpp`'s `i32`, and through
  `STXLIB_REQUIRE` every `View` constructor: about forty units). The alias
  header itself is never rewritten: the integer pass always leaves it out,
  whatever the configuration says, and `stxc_rewrite` never touches a
  typedef or alias declaration named for a spelling (`i32`, `int32_t`).
  Once the include above had brought the header into `require.hpp`'s
  units, a second `apply` turned `using i32 = int;` into
  `using i32 = i32;` (rollup 2).
- **public-data-struct** residue: the `class Name` declarations `apply`
  lists are in a namespace where a converted class of that name lives (or
  inside it): a declaration of the converted class in a file no unit
  compiled (make it `struct`: MSVC mangles the keyword), or a namesake
  (leave it). A `class Name` in another namespace is another class and is
  not listed.

### Scope and exemptions

`passes.toml` names the scanned directories and the excluded ones (vendored
code, and the development programs written against LLVM's API). Every
`third_party` directory is left out as well, whatever the configuration
says: its units are never read, clang-tidy's `--exclude-header-filter`
leaves out its headers, and `apply` drops any fix in a `third_party` file
before it merges and applies them (a pinned provenance hash refuses any
change to vendored code, and the first sweep broke one).

Every exemption holds for a header reached through an `#include` as it
does for a unit. The zones' directories and suffixes, the generated files
and the alias header go into clang-tidy's `--exclude-header-filter` and
`stxc_rewrite`'s scope file, and before the fixes are applied `apply`
drops every fix in a file outside the fixer's scope: third_party,
excluded, a zone of `exempt` or `fix_exempt` (globs no filter carries
included), or the alias header. Zones:

- `host`: the host surface (the platform hosts and the C ABI), which speaks
  foreign interfaces in their own types; exempt from the cast, bool,
  narrowing, struct and integer passes and from the macro gate.
- `generated`: generated directories, and every file whose first lines say
  it is generated; regenerate these from their generators, never by hand.
- `kernels` (STXlib): the FFT kernels that C1 (the generator's extent
  proof) and C2 (the checked-lane proof) cover; exempt from
  `one-declarator` and `initialised` as D1 says.
- `c_language`: C headers and sources (`*.h`, `*.c`).
- `objc`: Objective-C and Objective-C++ (`*.mm`, `*.m`), exempt from
  `initialised` and `implicit-bool`. These passes run clang-tidy's own
  checks, which do not model Objective-C: init-variables takes a fast
  enumeration variable (`for (NSURL* url in urls)`, assigned by the loop)
  for an uninitialised one and inserts ` = nullptr` before the next `,` or
  `;`, inside the loop's first statement (rollup 2: assignments to message
  sends, readonly properties, a `const` variable and `continue`, in six
  `.mm` files); implicit-bool reads `BOOL` as `bool` on arm64 and as
  `signed char` on x86-64, so its fixes differ by target. Every such file
  is platform host code.
- `initialised` lists `host` under `fix_exempt`: a fix-it there writes the
  value of the platform type on the target it ran on (`pthread_t` is a
  pointer on macOS and an integer on glibc, `sigset_t` an integer on macOS
  and a struct on glibc), so the `= NULL` and `= 0` written on the M4
  broke Linux.

## Baselines

What no fixer can change safely is accepted only from the pass's baseline,
`baselines/<pass>.txt`, one site per line:

    path<TAB>rule<TAB>the site's source line, spaces collapsed<TAB>verdict

A site is keyed by file, rule and source text, not line number. A baseline
only shrinks: `check` fails on a finding missing from it and on an entry no
finding matches (the site was fixed: remove the line). `record` writes the
first baseline of a pass (state `pending` until then), keeps the verdicts
of sites already recorded, and refuses to add a site to a recorded
baseline. New entries carry `unreviewed: <message>` until a person writes
the verdict. `shrinks --against <commit>` fails when a recorded baseline
holds a site its version at that commit did not (RepositoryTests runs it
against `STXC_SHRINK_BASE`, default `HEAD`).

## Running

Without a build (CI's checks job runs this):

    python3 -B -m unittest discover -s tools/stxc_passes -p test_stxc_passes.py
    python3 -B tools/stxc_passes/stxc_passes.py check --text-only

With a build (configure with `-DCMAKE_EXPORT_COMPILE_COMMANDS=ON` and build
first, so generated headers exist), on the M4 or Linux:

    python3 -B tools/stxc_passes/stxc_passes.py build-tool        # once; --llvm-dir if not found
    python3 -B tools/stxc_passes/stxc_passes.py check --build <build>

The cond-init trace's first run records its baseline; then each entry gets
a construction fix (or, where none is possible yet, a reason):

    python3 -B tools/stxc_passes/stxc_passes.py check --build <build> --pass cond-init --coverage <build>/cond-init-coverage.json
    python3 -B tools/stxc_passes/stxc_passes.py record --build <build> --pass cond-init

### The integrator's rerun (rollup 2)

After merging the rollup's other branches, in each of stxlib, stx and
gui_forms, on a fresh build of the merged tree:

    python3 -B tools/stxc_passes/stxc_passes.py build-tool
    python3 -B tools/stxc_passes/stxc_passes.py apply --build <build> --commit
    # rebuild (the fixes change sources), then:
    python3 -B tools/stxc_passes/stxc_passes.py record --build <build> --pass <each pending pass>
    python3 -B tools/stxc_passes/stxc_passes.py check --build <build>

`apply --commit` makes one commit per pass that changed something. `record`
is for a baseline still `pending` (the first run) or to drop fixed sites;
it never grows a recorded baseline. Run `apply` again on the result: it
must change nothing. Then the full build and test suite.

Exit status of every command: 0 clean, 1 findings or stale entries, 2 the
passes could not run (no build, no clang-tidy, a unit that did not parse).
When a unit stops parsing during `apply`, the error names the passes the
run had already applied: an earlier fix broke it, not the build's flags.

The tests' `FixtureTests` run the fixers on a small tree holding each shape
the first sweep broke and compile the result (LLVM 23 needed; set
`STXC_FIXTURES=0` on a machine that must not run a compiler).
