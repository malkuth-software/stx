#!/usr/bin/env python3
"""stx_vorbis's decoded PCM against its own checked-in expected output.

The expectation is exact, so it is taken from the explicit scalar synthesis
(stx_vorbis_decode ... --scalar), whose operations do not depend on the CPU:
for each input, the sample count and the SHA-256 of the interleaved 32-bit
float PCM it writes. The automatic synthesis picks AVX2, NEON or wasm128 by
CPU and may differ from scalar within rounding; bench/shifted_fft/check_pcm.py
checks it against scalar within tolerance over the same inputs (the chain is
left under --work for it). The inputs are the checked-in files only:
  - tests/corpus/*.ogg, the synthetic fixtures (floor 0 and 1, residues 0 to 2,
    leading trim, a positive start);
  - bench/corpus/*.ogg, the two encoder-made ten-second streams (stereo and
    six channels);
  - chained.ogg, all of them in that order as one chained stream, written
    under --work at each run (a chain with channel and format changes).
Every sample must also be finite (no NaN, no infinity). stx_vorbis_streaming
then reads every input, the chain included, through the streaming API.

  check  compares with the expectation (tests/expected_pcm.json) and fails on
         any mismatch, any input missing from it, or any entry without an
         input. Then the negative control: the same comparison against the
         expectation with one hash changed by one hex digit must fail, or the
         check fails.
  write  rewrites the expectation from this build. Run it only when the
         decoder's output is meant to change, and say why in the commit.
"""
import argparse
import array
import hashlib
import json
import math
import pathlib
import subprocess
import sys

ROOT: pathlib.Path = pathlib.Path(__file__).resolve().parent.parent
EXPECTED: pathlib.Path = ROOT / 'tests' / 'expected_pcm.json'
CHAIN: str = 'chained.ogg'


def inputs(work: pathlib.Path) -> list[pathlib.Path]:
    """The checked-in inputs in a fixed order, then their chain."""
    paths: list[pathlib.Path] = sorted((ROOT / 'tests' / 'corpus').glob('*.ogg'))
    paths.extend(sorted((ROOT / 'bench' / 'corpus').glob('*.ogg')))
    chain: pathlib.Path = work / CHAIN
    data: bytearray = bytearray()
    path: pathlib.Path
    for path in paths:
        data.extend(path.read_bytes())
    chain.write_bytes(data)
    paths.append(chain)
    return paths


def decode(decoder: pathlib.Path, source: pathlib.Path, work: pathlib.Path) -> dict[str, str | int]:
    output: pathlib.Path = work / 'decoded.f32'
    subprocess.run([str(decoder), str(source), str(output), '--scalar'], check=True, stdout=subprocess.DEVNULL,
                   stderr=subprocess.PIPE)
    data: bytes = output.read_bytes()
    if len(data) % 4 != 0:
        raise RuntimeError(f'{source.name}: output is not whole float samples')
    samples: array.array = array.array('f')
    samples.frombytes(data)
    index: int
    for index in range(len(samples)):
        if not math.isfinite(samples[index]):
            raise RuntimeError(f'{source.name}: sample {index} is not finite')
    result: dict[str, str | int] = {'samples': len(samples), 'sha256': hashlib.sha256(data).hexdigest()}
    return result


def mismatches(actual: dict[str, dict[str, str | int]], expected: dict[str, dict[str, str | int]]) -> list[str]:
    found: list[str] = []
    name: str
    for name in sorted(actual):
        if name not in expected:
            found.append(f'{name}: not in the expectation')
        elif actual[name] != expected[name]:
            found.append(f'{name}: {actual[name]} != expected {expected[name]}')
    for name in sorted(expected):
        if name not in actual:
            found.append(f'{name}: expected, but no such input')
    return found


def flipped(expected: dict[str, dict[str, str | int]]) -> dict[str, dict[str, str | int]]:
    """The expectation with the first entry's hash changed in one hex digit."""
    result: dict[str, dict[str, str | int]] = {name: dict(entry) for name, entry in expected.items()}
    first: str = sorted(result)[0]
    digest: str = str(result[first]['sha256'])
    digit: str = '1' if digest[0] == '0' else '0'
    result[first]['sha256'] = digit + digest[1:]
    return result


def main() -> int:
    parser: argparse.ArgumentParser = argparse.ArgumentParser()
    parser.add_argument('command', choices=['check', 'write'])
    parser.add_argument('--build', type=pathlib.Path, required=True)
    parser.add_argument('--work', type=pathlib.Path, required=True)
    parser.add_argument('--expected', type=pathlib.Path, default=EXPECTED)
    arguments: argparse.Namespace = parser.parse_args()
    work: pathlib.Path = arguments.work.resolve()
    work.mkdir(parents=True, exist_ok=True)
    suffix: str = '.exe' if sys.platform == 'win32' else ''
    build: pathlib.Path = arguments.build.resolve()
    decoder: pathlib.Path = build / ('stx_vorbis_decode' + suffix)
    streaming: pathlib.Path = build / ('stx_vorbis_streaming' + suffix)
    paths: list[pathlib.Path] = inputs(work)
    actual: dict[str, dict[str, str | int]] = {}
    path: pathlib.Path
    for path in paths:
        actual[path.name] = decode(decoder, path, work)
    subprocess.run([str(streaming)] + [str(path) for path in paths], check=True, stdout=subprocess.DEVNULL,
                   stderr=subprocess.PIPE)
    (work / 'expected-pcm-results.json').write_text(json.dumps(actual, indent=2, sort_keys=True) + '\n',
                                                     encoding='utf-8')
    if arguments.command == 'write':
        arguments.expected.write_text(json.dumps(actual, indent=2, sort_keys=True) + '\n', encoding='utf-8')
        print(f'wrote {arguments.expected} ({len(actual)} inputs)')
        return 0
    if not arguments.expected.is_file():
        print(f'{arguments.expected}: missing; run this tool with "write" on a trusted build', file=sys.stderr)
        return 1
    expected: dict[str, dict[str, str | int]] = json.loads(arguments.expected.read_text(encoding='utf-8'))
    found: list[str] = mismatches(actual, expected)
    if found:
        print('\n'.join(found), file=sys.stderr)
        return 1
    if not mismatches(actual, flipped(expected)):
        print('negative control: a changed hash was not caught', file=sys.stderr)
        return 1
    print(f'{len(actual)} inputs match the expected PCM; the changed-hash control fails as it must')
    return 0


if __name__ == '__main__':
    sys.exit(main())
