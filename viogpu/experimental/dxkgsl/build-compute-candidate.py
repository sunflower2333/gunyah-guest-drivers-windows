#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Workspace build using the retained native shader compiler objects/libraries."""
from pathlib import Path
import argparse
import hashlib
import json
import shlex
import subprocess

here = Path(__file__).resolve().parent
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--output", type=Path, required=True)
parser.add_argument("--compiler", type=Path, required=True, help="LLVM-MinGW ARM64 compiler executable")
parser.add_argument("--wdk-include", type=Path, required=True)
parser.add_argument("--shader-artifacts", type=Path, required=True, help="Generated shader headers and ARM64 object files")
parser.add_argument("--mesa-build", type=Path, required=True, help="ARM64 Mesa static compiler build directory")
parser.add_argument("--dxbc-headers", type=Path, required=True, help="dxbc-spirv source include directory")
parser.add_argument("--packet-object", type=Path,
                    help="Use a fresh ARM64 object from adreno-compute-packet.cpp instead of building it")
args = parser.parse_args()
out = args.output.resolve()
baseline = args.shader_artifacts.resolve(strict=True)
mesa = args.mesa_build.resolve(strict=True)
dxbc = args.dxbc_headers.resolve(strict=True)
compiler = args.compiler.absolute()
sdk = args.wdk_include.resolve(strict=True)
out.mkdir(parents=True, exist_ok=False)
flags = ["-std=c++17", "-O2", "-Wall", "-Wextra", "-fms-extensions", "-D_WIN32_WINNT=0x0A00",
         "-DNTDDI_VERSION=0x0A00000C", "-DDROIDVM_EXPERIMENTAL_COMPUTE", "-I", str(here),
         "-I", str(here / "transport"), "-I", str(baseline), "-isystem", str(sdk / "wdkum")]
for name in ("shared", "wdkshared", "um"):
    flags += ["-idirafter", str(sdk / name)]
transport = [here / "transport/tu_knl_wddm.cc", here / "transport/tu_wddm_dispatch.cc"]
libraries = [mesa / name for name in (
    "src/compiler/spirv/libvtn.a", "src/compiler/nir/libnir.a", "src/compiler/libcompiler.a",
    "src/compiler/isaspec/libisaspec.a", "src/freedreno/ir3/libfreedreno_ir3.a",
    "src/freedreno/isa/libir3decode.a", "src/freedreno/isa/libir3encode.a",
    "src/freedreno/common/libfreedreno_common.a", "src/util/libmesa_util.a",
    "src/util/libmesa_util_simd.a", "src/util/blake3/libblake3.a", "src/c11/impl/libmesa_util_c11.a",
    "subprojects/zlib-1.3.1/libz.a")]
libraries.append(baseline / "dxbc-arm64/libdxbc_spv.a")
packet = args.packet_object.resolve() if args.packet_object else out / "adreno-compute-packet.obj"
objects = [baseline / "shader-compiler-probe.obj", packet]
database = mesa / "compile_commands.json"

def packet_flags():
    # Reuse the IR3 build's target defines, generated include paths and ABI flags.
    # Keep dependency and output paths private to this build.
    rows = json.loads(database.read_text())
    entry = next((r for r in rows if Path(r["file"]).name == "ir3_compiler.c"), None)
    if entry is None:
        raise ValueError(f"No ir3_compiler.c command in {database}. Supply --packet-object.")
    command = entry.get("arguments") or shlex.split(entry["command"])
    args_iter = iter(command[1:])
    result = []
    for arg in args_iter:
        if arg in ("-MQ", "-MT", "-MF", "-o"):
            next(args_iter)
        elif arg == "-c" or arg == entry["file"] or arg.startswith("-std="):
            continue
        elif arg not in ("-MD", "-MMD", "-MP", "-Werror=implicit-function-declaration",
                          "-Werror=missing-prototypes"):
            result.append(arg)
    return [*result, "-std=c++20", "-DDROIDVM_DXBC_FIXTURE", "-DDROIDVM_COMPUTE_RUNTIME",
            "-I", str(here), "-I", str(baseline)]


receipt = {"boundary": "ARM64 cross-build with retained shader objects; no Windows/GPU execution",
           "commands": [], "outputs": {}, "status": "building"}
def run(name, arguments, options=flags):
    command = [str(compiler), *options, *map(str, arguments)]
    receipt["commands"].append(command)
    with (out / (name + ".log")).open("w") as log:
        subprocess.run(command, cwd=mesa, stdout=log, stderr=subprocess.STDOUT, check=True)

try:
    if args.packet_object and not packet.is_file():
        raise FileNotFoundError(packet)
    if not args.packet_object:
        run("packet", ["-c", here / "adreno-compute-packet.cpp", "-o", packet], packet_flags())
    run("compute-umd", ["-I", dxbc, here / "adapter.cpp", here / "dxbc-compute.cpp", *transport, *objects,
        "-static", "-shared", "-Wl,--no-insert-timestamp", "-o", out / "viogpud3d12_kgsl_compute.dll", "-Wl,--start-group", *libraries,
        "-Wl,--end-group", "-lsynchronization", "-ladvapi32"])
    run("compute-probe", [here / "runtime-queue-probe.cpp", *transport,
        "-static", "-Wl,--no-insert-timestamp", "-o", out / "DxKgslDdiCompute1201.exe"])
    for file in (out / "viogpud3d12_kgsl_compute.dll", out / "DxKgslDdiCompute1201.exe"):
        result = subprocess.run([str(compiler.parent / "llvm-readobj"), "--file-headers", "--coff-imports", str(file)],
                                capture_output=True, text=True, check=True)
        (out / (file.name + ".pe.txt")).write_text(result.stdout)
        if "IMAGE_FILE_MACHINE_ARM64" not in result.stdout:
            raise ValueError("not ARM64: " + str(file))
        receipt["outputs"][file.name] = hashlib.sha256(file.read_bytes()).hexdigest()
    receipt["status"] = "built"
finally:
    files = [*here.glob("*.c"), *here.glob("*.h"), *here.glob("*.cpp"), *here.glob("*.inc"), *here.glob("*.py"),
             *transport, *objects, *libraries, sdk / "wdkum/d3d12umddi.h",
             baseline / "shader-probe-dxbc-tokens.h", baseline / "graphics-probe-dxbc-tokens.h",
             baseline / "root-data-shader-tokens.h"]
    if not args.packet_object:
        files.append(database)
    receipt["missing_inputs"] = [str(p) for p in files if not p.is_file()]
    receipt["input_sha256"] = {str(p): hashlib.sha256(p.read_bytes()).hexdigest() for p in files if p.is_file()}
    if receipt["status"] != "built":
        receipt["status"] = "failed"
    (out / "build.json").write_text(json.dumps(receipt, indent=2) + "\n")
print(json.dumps(receipt["outputs"], indent=2))
