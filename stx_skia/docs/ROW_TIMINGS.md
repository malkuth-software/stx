# CPU gradient and glyph rows on Apple M4

The commands in the stx root AGENTS.md compare with f02cbd9a6ece4de6df60c87805ee0275b237fce9.
Both builds use gf1 Clang 23.1.7 at -O3 with FP contraction off, the same
blitter and the same process. The harness checks all destination and padding
bytes before timing and after each pair. A warmup precedes eleven pairs
with alternating order. Each ratio divides the original median elapsed
time by the candidate median. The table uses the median ratio across
three launches for each target mode. These are synthetic repeated draws.

| Case | Pixels | Opaque target | Alpha target |
|---|---|---:|---:|
| Horizontal opaque | 1920 × 128 | 29.21× | 29.75× |
| Horizontal translucent | 1920 × 128 | 8.04× | 7.99× |
| Horizontal mixed | 1920 × 128 | 2.67× | 2.67× |
| Vertical linear | 1920 × 128 | 8.83× | 8.82× |
| Diagonal linear | 17 × 2 | 0.992× | 0.991× |
| Radial | 1920 × 128 | 0.994× | 0.995× |
| Masked diagonal | 1920 × 128 | 1.003× | 1.000× |
| Single glyph piece | 1024 × 64 | 1.000× | 1.002× |
| Overlapping pieces | 1024 × 64 | 2.16× | 2.21× |
| Adjacent pieces | 1024 × 64 | 1.66× | 1.70× |
| Overlapping pieces | 23 × 15 | 1.10× | 1.09× |

Reusing shading alone measured 7.19× for the large horizontal opaque
case and 2.99× for translucent on the opaque target in the first pass.
Classifying each reused chunk lets opaque pixels copy directly and lets
Clang vectorize the partial-alpha blend four pixels at a time. Mixed
chunks keep the conditional blend. Fully transparent chunks can skip all
stores, an extreme case excluded from the table. Small diagonal and
large radial draws measured up to 0.9% slower among these controls.

A stable piece width lets Clang vectorize 16 coverage bytes at a time
without changing integer division or piece order. Single pieces bypass
that loop. No inference about application frame time or x86 performance
follows from these measurements.
