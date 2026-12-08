"""Fill-kernel timings.

Usage: python3 tools/measure_fill.py [build] [--record]

Runs <build>/stx_skia_memset_tests --benchmark (default build/candidate) seven times and checks
the median of each row against stx_skia's own record (tools/recorded.py). Rows are the kernel
as compiled (kernel_default), the kernel after run-time dispatch (kernel_dispatched), and
canvas solid fills. Writes build/candidate/fill-measurements.json.
"""
import pathlib
import subprocess
import sys

import recorded


def main():
    _, arguments = recorded.split_record_flag(sys.argv[1:])
    build = pathlib.Path(arguments[0] if arguments else "build/candidate")

    def run():
        output = subprocess.check_output([str(build / "stx_skia_memset_tests"), "--benchmark"],
                                         text=True)
        rows = {}
        for line in output.splitlines()[1:]:
            kind, case, seconds, _ = line.split(",")
            rows[f"{kind}:{case}"] = {"seconds": float(seconds)}
        return rows

    return recorded.measure("measure_fill", run, "candidate/fill-measurements.json",
        "Fill kernel as compiled, after dispatch, and canvas solid fills.", warmup=False)


if __name__ == "__main__":
    sys.exit(main())
