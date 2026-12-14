"""Compare valid CPU drawing jobs in the isolated M4 workspace."""
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import filecmp
import json
import shlex
import subprocess
import sys

root = Path(__file__).resolve().parents[1]
out = root / "build/paint-sweep"
reference = out / "reference"
sources = ["generator_kernels.cpp", "gradient_kernels.cpp", "blit_kernels.cpp", "shadow_kernels.cpp"]
if sys.argv[1] == "save":
    reference.mkdir(parents=True)
    for name in sources:
        (reference / name).write_bytes((root/"src"/name).read_bytes())
    sys.exit(0)

build = out / "native"
units = json.loads((build / "compile_commands.json").read_text())
unit = next(u for u in units if u["file"].endswith("/src/generator_kernels.cpp"))
args = shlex.split(unit["command"])
base = args[:args.index("-o")]
archives = [build / ("libstx_skia" + suffix + ".a") for suffix in ("", "_swizzle", "_blit")]

def compile_one(path):
    obj = folder/(path.name+".o")
    flags = base.copy()
    if mode == "checked":
        flags += ["-O2","-fsanitize=address,undefined","-fno-sanitize=vptr","-fno-sanitize-recover=all"]
    else:
        flags += ["-Rpass=loop-vectorize"]
    with obj.with_suffix(".log").open("w") as log:
        result = subprocess.run(flags+["-c",str(path),"-o",str(obj)],stderr=log)
    if result.returncode:
        print(obj.with_suffix(".log").read_text()[-1400:])
        result.check_returncode()
    return str(obj)

for mode in sys.argv[1:]:
    folder = out/mode
    folder.mkdir(parents=True,exist_ok=True)
    src = reference if mode == "before" else root/"src"
    with ThreadPoolExecutor(4) as pool:
        objects = list(pool.map(compile_one,[src/name for name in sources]+[root/"tools/paint_sweep.cpp"]))
    exe = folder/"sweep"
    cmd = [base[0], *objects, *archives, "-o", exe]
    if "-isysroot" in base:
        cmd += ["-isysroot",base[base.index("-isysroot")+1]]
    if mode == "checked":
        cmd += ["-fsanitize=address,undefined"]
    subprocess.run(cmd, cwd=build,check=True)
    print(mode,flush=True)
    subprocess.run([exe,folder/"pixels"],cwd=build,check=True,timeout=120)
    if mode != "before":
        if not filecmp.cmp(out/"before/pixels",folder/"pixels",shallow=False):
            raise RuntimeError("output differs")
        print("All bytes match", flush=True)
