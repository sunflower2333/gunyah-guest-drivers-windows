#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Stage an OpenGL payload into an unsigned DIRID13 VioGpuWddm package.

The compatible Native Context kernel driver is an explicit input. This tool
does not register APIs on the older display-only viogpudo driver.
"""
import argparse
import json
from pathlib import Path
import re
import shutil

import package

REGISTRATION = {
    "OpenGLDriverName": ("viogpuopengl.dll", "0x00010000"),
    "OpenGLDriverNameWow": ("viogpuopengl_x86.dll", "0x00010000"),
    "VulkanDriverName": ("turnip.json", "0x00000000"),
    "VulkanDriverNameWow": ("turnip-wow.json", "0x00000000"),
}
RECEIPT = "viogpu-opengl-package.json"


def require(condition, message):
    if not condition:
        raise ValueError(message)


def section(text, name):
    matches = list(re.finditer(r"(?ims)^\[" + re.escape(name) +
                              r"\][ \t]*\r?\n(?P<body>.*?)(?=^\[|\Z)", text))
    require(len(matches) == 1, f"Expected exactly one INF section: {name}")
    return matches[0]


def append(text, name, lines):
    at = section(text, name).end("body")
    return text[:at].rstrip() + "\n" + "\n".join(lines) + "\n\n" + text[at:]


def provider_directive(text, missing=False):
    rows = list(re.finditer(r"(?im)^(?![ \t]*;)[^\r\n]*\bOpenGLProvider\b[^\r\n]*$", text))
    if not rows and missing:
        return None
    require(len(rows) == 1, "Expected one canonical OpenGL provider directive")
    row = rows[0]
    parsed = re.fullmatch(r'[ \t]*HKR[ \t]*,[ \t]*,[ \t]*OpenGLProvider[ \t]*,[ \t]*0x00000000[ \t]*,[ \t]*"(opengl_fd\.dll|opengl_zink\.dll)"[ \t]*(?:;[^\r\n]*)?', row.group(), re.I)
    require(parsed is not None, "Malformed canonical OpenGL provider directive")
    settings = section(text, "VioGpuWddm_DeviceSettings")
    require(settings.start("body") <= row.start() < settings.end("body"),
            "OpenGL provider must be in device settings")
    return row, parsed.group(1).lower()


def compose_inf(text, files, selected):
    require(selected in ("opengl_fd.dll", "opengl_zink.dll"), "Unknown canonical OpenGL provider")
    require(not re.search(r"(?i)OpenGLDriverName|VulkanDriverName|VioGpuWddm_OpenGLFiles|VioGpuWddm_OpenGLSettings", text),
            "INF already contains API registration or a generated inventory")
    destinations = section(text, "DestinationDirs").group("body")
    require(re.search(r"(?im)^DefaultDestDir\s*=\s*13\s*$", destinations),
            "OpenGL requires a compatible WDDM package running from DIRID13")
    require(not re.search(r"(?im)^VioGpuWddm_(CopyFiles|OpenGLFiles)\s*=", destinations),
            "Unexpected copy-list destination override")
    section(text, "VioGpuWddm_CopyFiles")
    source = section(text, "SourceDisksFiles").group("body")
    existing = {line.split("=", 1)[0].strip().casefold() for line in source.splitlines()
                if "=" in line and not line.lstrip().startswith(";")}
    require(not existing.intersection(name.casefold() for name in files), "OpenGL source file collision")
    text = append(text, "SourceDisksFiles", [f"{name} = 1,," for name in files])
    install = section(text, "VioGpuWddm_Install.NT")
    body = install.group("body")
    for directive, old, added in (("CopyFiles", "VioGpuWddm_CopyFiles", "VioGpuWddm_OpenGLFiles"),
                                  ("AddReg", "VioGpuWddm_DeviceSettings", "VioGpuWddm_OpenGLSettings")):
        pattern = r"(?im)^[ \t]*" + directive + r"[ \t]*=[ \t]*" + old + r"[ \t]*$"
        require(len(re.findall(pattern, body)) == 1, f"Unexpected {directive} directive")
        body = re.sub(pattern, f"{directive} = {old}, {added}", body)
    text = text[:install.start("body")] + body + text[install.end("body"):]
    current = provider_directive(text, missing=True)
    line = f'HKR,,OpenGLProvider,0x00000000,"{selected}"'
    if current:
        row, _ = current
        text = text[:row.start()] + line + text[row.end():]
    else:
        text = append(text, "VioGpuWddm_DeviceSettings", [line])
    text += "\n[VioGpuWddm_OpenGLFiles]\n" + "\n".join(files) + "\n"
    text += "\n[VioGpuWddm_OpenGLSettings]\n"
    for key, (filename, flags) in REGISTRATION.items():
        text += f'HKR,,{key},{flags},"%13%\\{filename}"\n'
    for suffix in ("", "Wow"):
        text += f"HKR,,OpenGLVersion{suffix},0x00010001,1\n"
        text += f"HKR,,OpenGLFlags{suffix},0x00010001,1\n"
    return text


def verify_payload(root, requested="auto"):
    require(__debug__, "Packaging requires Python assertions enabled")
    manifest = json.loads((root / "flat-runtime.json").read_text(encoding="utf-8-sig"),
                          object_pairs_hook=package.unique_object)
    require(manifest.get("schema") == 1 and manifest.get("family") == "opengl", "Wrong OpenGL manifest")
    require(manifest.get("sources", {}).get("mesa") == package.MESA_COMMIT, "Wrong legacy Mesa source")
    require(isinstance(manifest["sources"].get("mesa_run"), int) and manifest["sources"]["mesa_run"] > 0,
            "Missing legacy producer run")
    files = manifest.get("files", {})
    require(isinstance(files, dict) and files, "Missing OpenGL file inventory")
    seen, installed = set(), {}
    for name, entry in files.items():
        require(re.fullmatch(r"[A-Za-z0-9_.-]+", name) and not name.startswith(".") and
                name.casefold() not in seen, "Unsafe or duplicate flat filename")
        seen.add(name.casefold())
        path = root / name
        require(path.is_file() and not path.is_symlink() and package.digest(path) == entry.get("sha256"),
                f"OpenGL file/hash mismatch: {name}")
        machine, role = entry.get("machine"), entry.get("role")
        require(role in ("runtime", "icd", "probe"), f"Unknown file role: {name}")
        require(machine == "data" or machine in package.MACHINES or machine == "arm64x", "Unknown machine")
        if machine != "data":
            package.pe_exports(path, package.MACHINES["arm64" if machine == "arm64x" else machine])
        if role != "probe":
            installed[name] = entry
    canonical = {package.provider_dll(provider, arch) for provider in package.PROVIDERS for arch in package.MACHINES}
    metadata = manifest.get("opengl_providers")
    if metadata is None:
        require(not canonical.intersection(files), "Canonical DLLs need verified provider metadata")
        selected = package.select_provider(False, requested)
    else:
        require(isinstance(metadata, dict) and metadata.get("backends") == package.PROVIDERS and
                metadata.get("default") in ("opengl_fd.dll", "opengl_zink.dll"), "Wrong provider metadata")
        require(re.fullmatch(r"[a-f0-9]{40}", manifest["sources"].get("provider_mesa", "")), "Missing exact provider Mesa source")
        for provider, backend in package.PROVIDERS.items():
            for arch in package.MACHINES:
                name = package.provider_dll(provider, arch)
                entry = installed.get(name, {})
                require(entry.get("machine") == arch and entry.get("provider") == provider and
                        entry.get("backend") == backend and entry.get("role") == "runtime", f"Missing provider: {name}")
                package.verify_provider_file(root / name, provider, arch)
        selected = metadata["default"] if requested == "auto" else package.select_provider(True, requested)
    for arch, machine in package.MACHINES.items():
        for name in package.dlls(arch):
            require(name in installed and installed[name]["machine"] == arch, f"Missing private runtime: {name}")
            exports = package.pe_exports(root / name, machine)
            required = ()
            if name == f"viogpu_gl_{arch}.dll":
                required = package.EXPORTS[:19]
            elif name == f"viogpu_gl_vk_{arch}.dll":
                required = package.EXPORTS[19:]
            require(all(symbol in exports and exports[symbol] is None for symbol in required), "Missing real private ICD exports")
            package.verify_imports(root / name, arch)
    for name, machine in (("viogpuopengl.dll", "arm64x"), ("viogpuopengl_x86.dll", "x86")):
        require(installed.get(name, {}).get("machine") == machine and installed[name]["role"] == "icd", f"Missing ICD: {name}")
        exports = package.pe_exports(root / name, package.MACHINES["arm64" if machine == "arm64x" else machine])
        require(set(exports) == set(package.EXPORTS) and all(value is None for value in exports.values()), "Wrong ICD exports")
    for key, (name, _) in REGISTRATION.items():
        require(name in installed, f"Missing registered API: {name}")
        if name.endswith(".json"):
            data = json.loads((root / name).read_text(encoding="utf-8-sig"), object_pairs_hook=package.unique_object)
            expected = ".\\viogpuopengl_x86.dll" if key.endswith("Wow") else ".\\viogpuopengl.dll"
            require(data.get("ICD", {}).get("library_path") == expected, "Wrong same-package Vulkan ICD path")
    expected = {name for arch in package.MACHINES for name in package.dlls(arch)}
    expected |= {f"viogpuopengl_{arch}.dll" for arch in package.MACHINES}
    expected |= {"viogpuopengl.dll", "turnip.json", "turnip-wow.json", "source-identity.json"}
    if metadata is not None:
        expected |= canonical
    require(set(installed) == expected, "Unexpected or missing installed OpenGL files")
    return manifest, installed, selected


def stage(driver, payload, output, requested="auto"):
    require(driver.is_dir() and not driver.is_symlink(), "Missing unsigned driver directory")
    require(all(p.is_file() and not p.is_symlink() for p in driver.iterdir()), "Driver input must be flat regular files")
    require(not any(p.suffix.lower() == ".cat" for p in driver.iterdir()), "Stage before catalog creation/signing")
    infs = list(driver.glob("*.inf"))
    require(len(infs) == 1 and (driver / "viogpuwddm.sys").is_file(), "Requires one compatible VioGpuWddm INF and SYS")
    require(not (driver / RECEIPT).exists(), "Driver already contains an OpenGL receipt")
    package.pe_exports(driver / "viogpuwddm.sys", package.MACHINES["arm64"])
    manifest, installed, selected = verify_payload(payload, requested)
    names = {p.name.casefold() for p in driver.iterdir()}
    require(not names.intersection(name.casefold() for name in installed), "Runtime collides with driver files")
    text = compose_inf(infs[0].read_text(encoding="utf-8-sig"), sorted(installed), selected)
    require(not output.exists() and not output.resolve().is_relative_to(driver.resolve()) and
            not output.resolve().is_relative_to(payload.resolve()), "Output must be a new directory outside both inputs")
    shutil.copytree(driver, output)
    for name in installed:
        shutil.copy2(payload / name, output / name)
    (output / infs[0].name).write_text(text, encoding="utf-8")
    receipt = {"schema": 1, "state": "unsigned-staged", "OpenGLProvider": selected,
               "sources": manifest["sources"], "files": installed,
               "inf": {"name": infs[0].name, "sha256": package.digest(output / infs[0].name)}}
    (output / RECEIPT).write_text(json.dumps(receipt, indent=2) + "\n")
    print(f"PASS unsigned OpenGL staged with {selected}; catalog/signing/runtime acceptance remain")
    return receipt


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--driver", type=Path, required=True)
    parser.add_argument("--payload", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--opengl-provider", choices=("auto", "opengl_fd.dll", "opengl_zink.dll"), default="auto")
    args = parser.parse_args()
    stage(args.driver, args.payload, args.output, args.opengl_provider)


if __name__ == "__main__":
    main()
