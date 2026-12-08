#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Verify final flat identities after Windows signature/catalog/ABI checks."""
import argparse
import json
import os
from pathlib import Path
import re
import subprocess

from flat_package import CANDIDATE_SOURCES, CANDIDATE_UMDS
from flat_package import LOADER_PROBES, MACHINES, RECEIPT, REGISTRATION, OPENGL_PROVIDERS
from flat_package import flat_name, pe_machine, require, sha, source_files

D3D10_MESA = "ebe4a6652a1e07e5a91d9b47d57ce30069d32136"

INSTALLER_FILES = (
    "INSTALL.cmd", "install-drivers.ps1", "pvmpower-devnode.ps1",
    "viogpu-unified-install.ps1", "viogpu-install-state.psm1",
    "viogpu-install-native.cs", "viogpu-api-registration.psm1",
    "viogpu-install-certificates.psm1", "DroidVM_Test.cer",
)
DEBUG_FILES = {"viogpuwddm.pdb", "viogpuwddm.map", "viogpud3d.pdb"}


def verify(output, parent, mesa, mesa_run, clvk, clvk_run, version, provider_mesa=None):
    driver = output / "drivers/viogpu"
    manifest = json.loads((driver / RECEIPT).read_text(encoding="utf-8-sig"))
    require(manifest.get("schema") == 1 and manifest.get("phase") == "signed-files" and
            manifest.get("layout") == "flat-driverstore", "Wrong final manifest format")
    require(manifest["driver_version"] == version and
            manifest["hardware_ids"] == [r"PCI\VEN_1AF4&DEV_1050"] and
            manifest["inf"] == "viogpuwddm.inf" and manifest["cat"] == "viogpuwddm.cat",
            "Wrong final driver identity")
    gl, cl = manifest["sources"]["opengl"], manifest["sources"]["opencl"]
    require(gl["parent"] == cl["parent"] == parent, "Mixed producer parent revisions")
    require(gl["mesa"] == mesa and gl["mesa_run"] == mesa_run, "Wrong OpenGL Mesa source/run")
    if provider_mesa is not None:
        require(gl.get("provider_mesa") == provider_mesa and
                manifest.get("opengl_providers", {}).get("backends") == {"fd": "freedreno-wddm", "zink": "zink"},
                "Wrong supplemental OpenGL provider source/backends")
    require(cl["clvk"] == clvk and cl["clvk_runtime_ci"] == clvk_run, "Wrong CLVK source/run")
    require(cl["compiler_original_sha256"] ==
            "79e236af8febd67fd02adfd93f81295c87e868e9fd861f71d03d1057e6be1f9d",
            "Wrong OpenCL compiler source identity")
    require(manifest.get("candidate_sources") == CANDIDATE_SOURCES,
            "Wrong DXVK/VKD3D candidate source pins")
    require(manifest.get("candidate_activation") == "unregistered-candidate",
            "DXVK/VKD3D candidates must remain unregistered")
    candidates = manifest.get("candidate_umds")
    require(isinstance(candidates, dict) and set(candidates) == set(CANDIDATE_UMDS),
            "Wrong DXVK/VKD3D candidate inventory")
    require(manifest["registration"] == {k: v[1] for k, v in REGISTRATION.items()},
            "Wrong API registration mapping")
    registered = {name.casefold() for name in manifest["registration"].values()}
    for name, (family, machine) in CANDIDATE_UMDS.items():
        entry = candidates[name]
        require(entry.get("family") == family and entry.get("machine") == machine and
                entry.get("role") == "candidate-runtime", f"Wrong candidate metadata: {name}")
        require(name.casefold() not in registered, f"Candidate UMD became registered: {name}")
        require(pe_machine(driver / name) == MACHINES[machine], f"Wrong candidate PE architecture: {name}")
    require(manifest["loader_probes"] == LOADER_PROBES, "Wrong loader helper mapping")
    inf = (driver / manifest["inf"]).read_text(encoding="utf-8-sig")
    if "opengl_provider" in manifest:
        provider = manifest["opengl_provider"]
        require(provider in OPENGL_PROVIDERS and
                f'HKR,,OpenGLProvider,0x00000000,"{provider}"' in inf,
                "Wrong canonical OpenGL provider registry selection")
    require(re.search(r"(?m)^DriverVer\s*=\s*[^,\r\n]+,\s*" + re.escape(version) + r"\s*$", inf),
            "INF version mismatch")
    names = set(source_files(inf))
    require(set(manifest["files"]) == (names - {RECEIPT}) | {manifest["inf"]},
            "Final manifest and INF copy inventory differ")
    require(set(LOADER_PROBES.values()) <= names, "Missing cataloged loader helpers")
    require(set(CANDIDATE_UMDS) <= names, "Missing cataloged DXVK/VKD3D candidates")
    for key, (_, name, _, flags) in REGISTRATION.items():
        require(f'HKR,,{key},{flags},"%13%\\{name}"' in inf, f"Wrong INF API value: {key}")
    paths = list(driver.iterdir())
    require(all(p.is_file() and not p.is_symlink() and p.stat().st_size for p in paths) and
            {p.name for p in paths} == names | {manifest["inf"], manifest["cat"]} | DEBUG_FILES,
            "Unexpected/missing flat payload or debug files")
    for name, digest in manifest["files"].items():
        flat_name(name)
        require(sha(driver / name) == digest, f"Signed file changed: {name}")
    for arch, name in LOADER_PROBES.items():
        require(pe_machine(driver / name) == MACHINES[arch], f"Wrong helper PE architecture: {name}")
    expected_loaders = [{"source": source, "system_directory": directory, "name": "OpenCL.dll",
                         "sha256": manifest["files"][source], "arch": arch}
                        for source, directory, arch in (("OpenCL.dll", "System32", "arm64x"),
                                                        ("OpenCL32.dll", "SysWOW64", "x86"))]
    require(manifest["system_loaders"] == expected_loaders, "Wrong public loader mapping")
    for name in INSTALLER_FILES:
        require((output / name).is_file() and not (output / name).is_symlink() and
                (output / name).stat().st_size, f"Missing installer root file: {name}")
    require(not any((output / name).exists() for name in ("opengl", "opencl", "DroidVM_Test.pfx")),
            "Obsolete sidecar or private signing key in final bundle")
    result = {"schema": 1, "layout": "flat-driverstore", "parent_commit": parent,
            "driver_version": version, "sources": manifest["sources"],
            "d3d10_mesa": D3D10_MESA,
            "candidate_sources": manifest["candidate_sources"],
            "candidate_activation": manifest["candidate_activation"],
            "candidate_umds": manifest["candidate_umds"],
            "validation": "signed catalog and architecture loading; actual GPU acceptance remains separate",
            "gpu_files": {p.name: sha(p) for p in sorted(paths)},
            "installer_files": {name: sha(output / name) for name in INSTALLER_FILES}}
    for key in ("opengl_provider", "opengl_providers"):
        if key in manifest:
            result[key] = manifest[key]
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", required=True, type=Path)
    for option in ("mesa", "clvk", "version"):
        parser.add_argument("--" + option, required=True)
    for option in ("mesa-run", "clvk-run"):
        parser.add_argument("--" + option, required=True, type=int)
    parser.add_argument("--provider-mesa")
    args = parser.parse_args()

    def git(*arguments):
        return subprocess.check_output(["git", *arguments], text=True).strip()

    parent = git("rev-parse", "HEAD")
    require(parent == os.environ.get("GITHUB_SHA", parent), "CI parent mismatch")
    d3d10_mesa = git("rev-parse", "HEAD:external/mesa")
    require(d3d10_mesa == D3D10_MESA, "Committed D3D10 Mesa gitlink mismatch")
    receipt = verify(args.output, parent, args.mesa, args.mesa_run, args.clvk, args.clvk_run, args.version, args.provider_mesa)
    require(receipt["d3d10_mesa"] == d3d10_mesa, "D3D10 Mesa receipt mismatch")
    (args.output / "joint-package-receipt.json").write_text(json.dumps(receipt, indent=2) + "\n")
    print(f"PASS unified flat bundle: {len(receipt['gpu_files'])} GPU files, "
          f"{len(receipt['installer_files'])} installer files, version {args.version}")


if __name__ == "__main__":
    main()
