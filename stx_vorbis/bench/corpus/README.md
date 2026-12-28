# Original benchmark input

These are original generated test signals (sine waves, seeded noise and
impulses), not recordings or third-party media, encoded once by an external
Vorbis encoder at quality 0.5 (stereo) and 0.4 (six channels). The bytes are
the fixture: stx has no encoder, and every platform decodes the same bytes.
They are not installed or linked into the shipping library. Their expected
decoded PCM is in `../../tests/expected_pcm.json` (`tools/expected_pcm.py`).

Each contains 480,017 PCM frames at 48 kHz (10.000354 seconds). SHA-256:

| File | Hash |
|---|---|
| stereo-10s.ogg | `f3bec4da04a0e61675b1f71dc55e41605826b1cb5150265c25d78597d26c4e16` |
| surround-10s.ogg | `8b02847d4d3bab7e5034340c0e8048ac74a5972343e853aef2e3a6ea2ad8f3fa` |
