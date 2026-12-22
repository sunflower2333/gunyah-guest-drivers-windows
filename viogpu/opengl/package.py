#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Verify pinned Mesa artifacts and assemble the system ICD payload/INF."""
import argparse
import hashlib
import json
from pathlib import Path
import shutil
import struct
import subprocess

if not __debug__:
    raise RuntimeError("Packaging requires Python assertions enabled")

MESA_COMMIT = "3e50dd4ba4f941fcb4ddeb91d0cbd688cabfdb4a"
MESA_RUN = 34757244563
MACHINES = {"arm64": 0xAA64, "x64": 0x8664, "x86": 0x14C}
PROVIDERS = {"fd": "freedreno-wddm", "zink": "zink"}
DLL_STEMS = ("viogpu_gl", "viogpu_egl", "viogpu_gles1", "viogpu_gles2",
             "viogpu_gl_vk", "viogpu_gl_loader")
GENERIC_PRIVATE = {"libgallium_wgl.dll", "libegl.dll", "libglesv1_cm.dll",
                   "libglesv2.dll", "vulkan_freedreno.dll", "vulkan-1.dll", "z-1.dll"}
EXPORTS = [line.split()[0] for line in Path(__file__).with_name("proxy-exports.txt").read_text().splitlines()]

def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()

def unique_object(pairs):
    result = {}
    for key, value in pairs:
        assert key not in result, f"Duplicate JSON key: {key}"
        result[key] = value
    return result

def select_provider(has_providers, requested="auto"):
    selected = ("opengl_fd.dll" if has_providers else "opengl_zink.dll") if requested == "auto" else requested
    assert selected in ("opengl_fd.dll", "opengl_zink.dll"), "Unknown canonical OpenGL provider"
    assert has_providers or selected == "opengl_zink.dll", "Freedreno needs a verified provider payload"
    return selected

def dlls(arch):
    return tuple(f"{stem}_{arch}.dll" for stem in DLL_STEMS)

def provider_dll(provider, arch):
    return f"opengl_{provider}{'' if arch == 'arm64' else '_' + arch}.dll"

def pe_export_data(path, symbol):
    """Read the actual exported identity array; a filename/manifest cannot identify a renderer."""
    data = path.read_bytes()
    pe = struct.unpack_from("<I", data, 0x3c)[0]
    sections = struct.unpack_from("<H", data, pe + 6)[0]
    optional_size = struct.unpack_from("<H", data, pe + 20)[0]
    optional = pe + 24
    directories = optional + (112 if struct.unpack_from("<H", data, optional)[0] == 0x20B else 96)
    table = optional + optional_size
    def offset(rva):
        for index in range(sections):
            size, address, raw_size, raw = struct.unpack_from("<IIII", data, table + index * 40 + 8)
            if address <= rva < address + min(size, raw_size):
                return raw + rva - address
        raise ValueError(f"Export data outside file-backed section: {path} {rva:x}")
    def string(rva):
        at = offset(rva)
        end = data.index(0, at, min(len(data), at + 128))
        return data[at:end].decode("ascii")
    export_rva, export_size = struct.unpack_from("<II", data, directories)
    directory = offset(export_rva)
    count = struct.unpack_from("<I", data, directory + 24)[0]
    functions, names, ordinals = struct.unpack_from("<III", data, directory + 28)
    for index in range(count):
        if string(struct.unpack_from("<I", data, offset(names) + index * 4)[0]) != symbol:
            continue
        ordinal = struct.unpack_from("<H", data, offset(ordinals) + index * 2)[0]
        rva = struct.unpack_from("<I", data, offset(functions) + ordinal * 4)[0]
        assert not export_rva <= rva < export_rva + export_size, (path, "forwarded provider identity")
        return string(rva)
    raise ValueError(f"Missing provider identity export: {path}")

def verify_providers(root, expected_mesa=None):
    metadata = json.loads((root / "providers.json").read_text(encoding="utf-8-sig"), object_pairs_hook=unique_object)
    assert metadata.get("schema") == 1, "Wrong provider manifest schema"
    mesa = metadata.get("mesa", "")
    assert len(mesa) == 40 and all(c in "0123456789abcdef" for c in mesa), "Missing exact provider Mesa source"
    assert expected_mesa is None or mesa == expected_mesa, "Provider Mesa source differs from requested run"
    expected = {provider_dll(provider, arch) for provider in PROVIDERS for arch in MACHINES}
    assert set(metadata.get("files", {})) == expected, "Both providers need all three architectures"
    assert all(p.is_file() and not p.is_symlink() for p in root.iterdir()), "Provider input must be flat regular files"
    assert {p.name for p in root.iterdir()} == expected | {"providers.json"}, "Unexpected provider input files"
    for provider, backend in PROVIDERS.items():
        for arch, machine in MACHINES.items():
            name = provider_dll(provider, arch)
            path = root / name
            entry = metadata["files"][name]
            assert entry.get("provider") == provider and entry.get("backend") == backend and entry.get("machine") == arch, (path, "wrong provider declaration")
            assert digest(path) == entry.get("sha256"), (path, "provider hash mismatch")
            verify_provider_file(path, provider, arch)
    print("PASS real fd/zink provider identities, hashes, architecture and ICD/import contracts")
    return metadata

def verify_provider_file(path, provider, arch):
    """Verify actual provider bytes for both assembly and INF staging."""
    backend = PROVIDERS[provider]
    machine = MACHINES[arch]
    exports = pe_exports(path, machine)
    assert all(symbol in exports and exports[symbol] is None for symbol in EXPORTS[:19]), (path, "missing real ICD exports")
    assert pe_export_data(path, "viogpuOpenGLProviderIdentity") == "droidvm-opengl:" + backend, (path, "provider identity mismatch")
    imports = pe_imports(path)
    assert not imports & GENERIC_PRIVATE, (path, "generic private dependency")
    private = {value for value in imports if value.startswith(("viogpu_", "opengl_"))}
    allowed = set(dlls(arch)) if provider == "zink" else set()
    assert private <= allowed, (path, "wrong provider/architecture dependency", private)
    if provider == "fd":
        assert not any("vulkan" in value or "zink" in value for value in imports), (path, "Freedreno must use direct WDDM")


def pe_imports(path):
    """Read real import descriptors; filenames copied by staging are not proof."""
    data = path.read_bytes()
    pe = struct.unpack_from("<I", data, 0x3c)[0]
    sections = struct.unpack_from("<H", data, pe + 6)[0]
    optional_size = struct.unpack_from("<H", data, pe + 20)[0]
    optional = pe + 24
    magic = struct.unpack_from("<H", data, optional)[0]
    directories = optional + (112 if magic == 0x20B else 96)
    table = optional + optional_size
    def offset(rva):
        for i in range(sections):
            size, address, raw_size, raw = struct.unpack_from("<IIII", data, table+i*40+8)
            if address <= rva < address + max(size, raw_size):
                return raw+rva-address
        raise ValueError(f"Import RVA outside sections: {path} {rva:x}")
    def name(rva):
        start = offset(rva)
        return data[start:data.index(0, start)].decode("ascii").lower()
    imports = set()
    rva, size = struct.unpack_from("<II", data, directories + 8)
    if rva:
        start = offset(rva)
        for at in range(start, start + size, 20):
            fields = struct.unpack_from("<IIIII", data, at)
            if not any(fields):
                break
            imports.add(name(fields[3]))
    # Delay imports are also architecture-sensitive, and cannot be hidden by
    # a successful initial LoadLibrary test.
    rva, size = struct.unpack_from("<II", data, directories + 13 * 8)
    if rva:
        start = offset(rva)
        for at in range(start, start + size, 32):
            fields = struct.unpack_from("<IIIIIIII", data, at)
            if not any(fields):
                break
            assert fields[0] & 1, (path, "unsupported VA delay import")
            imports.add(name(fields[1]))
    return imports

def verify_imports(path, arch):
    imports = pe_imports(path)
    assert not (imports & GENERIC_PRIVATE), (path, "generic dependency", imports & GENERIC_PRIVATE)
    private = {name for name in imports if name.startswith("viogpu_")}
    assert private <= set(dlls(arch)), (path, "wrong architecture dependency", private)
    if path.name.startswith(("viogpu_egl_", "viogpu_gles1_", "viogpu_gles2_")):
        assert f"viogpu_gl_{arch}.dll" in private, (path, "missing Gallium import")
    return sorted(imports)

def pe_exports(path, machine):
    data = path.read_bytes()
    assert data[:2] == b"MZ", path
    pe = struct.unpack_from("<I", data, 0x3c)[0]
    assert data[pe:pe+4] == b"PE\0\0", path
    actual, sections = struct.unpack_from("<HH", data, pe+4)
    assert actual == machine, (path, hex(actual), hex(machine))
    optional_size = struct.unpack_from("<H", data, pe+20)[0]
    optional = pe+24
    magic = struct.unpack_from("<H", data, optional)[0]
    directories = optional + (112 if magic == 0x20B else 96)
    export_rva, export_size = struct.unpack_from("<II", data, directories)
    section_table = optional+optional_size
    def offset(rva):
        for i in range(sections):
            size, address, raw_size, raw = struct.unpack_from("<IIII", data, section_table+i*40+8)
            if address <= rva < address + max(size, raw_size):
                return raw+rva-address
        raise ValueError(f"RVA outside sections: {path} {rva:x}")
    def string(rva):
        start = offset(rva)
        return data[start:data.index(0, start)].decode("ascii")
    if not export_rva:
        return {}
    directory = offset(export_rva)
    count = struct.unpack_from("<I", data, directory+24)[0]
    functions, names, ordinals = struct.unpack_from("<III", data, directory+28)
    result = {}
    for i in range(count):
        name = string(struct.unpack_from("<I", data, offset(names)+4*i)[0])
        ordinal = struct.unpack_from("<H", data, offset(ordinals)+2*i)[0]
        address = struct.unpack_from("<I", data, offset(functions)+4*ordinal)[0]
        assert address, (path, name)
        result[name] = string(address) if export_rva <= address < export_rva+export_size else None
    return result

def verify_payload(root, arch):
    assert (root/"source-commit.txt").read_text(encoding="utf-8-sig").strip() == MESA_COMMIT
    entries = (root/"SHA256SUMS.txt").read_text(encoding="utf-8-sig").splitlines()
    names = set()
    for line in entries:
        sha, name = line.split("  ", 1)
        assert Path(name).name == name and name.lower() not in names and digest(root/name) == sha, (root, name)
        names.add(name.lower())
    assert all(path.is_file() for path in root.iterdir()), root
    assert names == {path.name.lower() for path in root.iterdir()} - {"sha256sums.txt"}, (root, "unmanifested files")
    for dll in dlls(arch):
        exports = pe_exports(root/dll, MACHINES[arch])
        verify_imports(root/dll, arch)
        required = EXPORTS[:19] if dll == f"viogpu_gl_{arch}.dll" else EXPORTS[19:] if dll == f"viogpu_gl_vk_{arch}.dll" else []
        for name in required:
            assert name in exports and exports[name] is None, (arch, dll, name, "must be real code export")
    print(f"PASS {arch}: all {len(entries)} hashes, real private imports, PE machines, 19 GL ICD + 3 Vulkan ICD exports")

def assemble(args):
    providers = verify_providers(args.providers, args.provider_mesa) if args.providers else None
    selected = select_provider(providers is not None, args.opengl_provider)
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=False)
    identity = {"mesa_commit": MESA_COMMIT, "mesa_run": args.mesa_run, "files": {}}
    runtime = {"schema": 1, "family": "opengl", "sources": {
        "mesa": MESA_COMMIT, "mesa_run": args.mesa_run,
        "parent": subprocess.check_output(["git", "rev-parse", "HEAD"], text=True).strip(),
    }, "files": {}}
    def record(path, machine, role):
        runtime["files"][path.name] = {"sha256": digest(path), "machine": machine, "role": role}
    if providers:
        runtime["sources"]["provider_mesa"] = providers["mesa"]
        runtime["sources"]["provider_manifest_sha256"] = digest(args.providers / "providers.json")
        if args.provider_run is not None:
            assert args.provider_run > 0, "Invalid provider source run"
            runtime["sources"]["provider_mesa_run"] = args.provider_run
        runtime["opengl_providers"] = {"default": selected, "backends": dict(PROVIDERS)}
        for name, entry in providers["files"].items():
            shutil.copy2(args.providers / name, output / name)
            record(output / name, entry["machine"], "runtime")
            runtime["files"][name].update(provider=entry["provider"], backend=entry["backend"])
    for arch, machine in MACHINES.items():
        source = args.payloads/f"opengl-zink-{arch}-candidate"
        verify_payload(source, arch)
        for dll in dlls(arch):
            shutil.copy2(source/dll, output/dll)
            identity["files"][dll] = digest(output/dll)
            record(output/dll, arch, "runtime")
        proxy = f"viogpuopengl_{arch}.dll"
        exports = pe_exports(args.proxies/proxy, machine)
        assert set(exports) == set(EXPORTS) and all(value is None for value in exports.values()), proxy
        shutil.copy2(args.proxies/proxy, output/proxy)
        record(output/proxy, arch, "icd" if arch == "x86" else "runtime")
        shutil.copy2(args.proxies/f"system-probe-{arch}.exe", output/f"system-probe-{arch}.exe")
        pe_exports(args.proxies/f"small-stack-probe-{arch}.exe", machine)
        shutil.copy2(args.proxies/f"small-stack-probe-{arch}.exe", output/f"small-stack-probe-{arch}.exe")
        probe_stems = ["system-probe", "small-stack-probe"]
        for stem in ("provider-selection-test", "dispatcher-fixture-test"):
            if (args.proxies/f"{stem}-{arch}.exe").exists():
                pe_exports(args.proxies/f"{stem}-{arch}.exe", machine)
                shutil.copy2(args.proxies/f"{stem}-{arch}.exe", output/f"{stem}-{arch}.exe")
                probe_stems.append(stem)
        for stem in probe_stems:
            record(output/f"{stem}-{arch}.exe", arch, "probe")
    hybrid = args.proxies/"viogpuopengl.dll"
    exports = pe_exports(hybrid, MACHINES["arm64"])
    assert set(exports) == set(EXPORTS), "ARM64X export table mismatch"
    # Both views contain adapter code that loads exact sibling paths. A pure
    # forwarder would depend on the external application's DLL search path.
    assert all(value is None for value in exports.values()), exports
    shutil.copy2(hybrid, output/hybrid.name)
    record(output/hybrid.name, "arm64x", "icd")
    for suffix, dll in (("", "viogpuopengl.dll"), ("-wow", "viogpuopengl_x86.dll")):
        (output/f"turnip{suffix}.json").write_text(json.dumps({
            "file_format_version": "1.0.0", "ICD": {"api_version": "1.4.304", "library_path": ".\\"+dll}
        }, indent=2)+"\n")
        record(output/f"turnip{suffix}.json", "data", "icd")
    (output/"source-identity.json").write_text(json.dumps(identity, indent=2)+"\n")
    record(output/"source-identity.json", "data", "runtime")
    (output/"flat-runtime.json").write_text(json.dumps(runtime, indent=2)+"\n")
    print("PASS flat system ICD payload assembled; not device/runtime acceptance")

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--payloads", type=Path)
    parser.add_argument("--proxies", type=Path)
    parser.add_argument("--output", type=Path)
    parser.add_argument("--mesa-run", type=int, default=MESA_RUN,
                        help="Successful legacy producer run at the unchanged exact MESA_COMMIT; recorded in package provenance")
    parser.add_argument("--providers", type=Path, help="Optional verified fd+zink canonical DLLs and providers.json; legacy pinned Zink input remains required")
    parser.add_argument("--opengl-provider", choices=("auto", "opengl_fd.dll", "opengl_zink.dll"), default="auto",
                        help="Default: Freedreno with verified fd+zink providers, otherwise legacy Zink; canonical names select explicitly")
    parser.add_argument("--provider-mesa", help="Expected exact supplemental provider Mesa source")
    parser.add_argument("--provider-run", type=int, help="Successful supplemental provider producer run, recorded separately from the legacy source run")
    parser.add_argument("--verify-providers-only", action="store_true")
    parser.add_argument("--verify-only", action="store_true")
    args = parser.parse_args()
    if args.mesa_run <= 0:
        parser.error("--mesa-run must be positive")
    if args.verify_providers_only:
        parser.error("--providers required") if args.providers is None else None
        verify_providers(args.providers, args.provider_mesa)
    elif args.verify_only:
        for arch in MACHINES:
            verify_payload(args.payloads/f"opengl-zink-{arch}-candidate", arch)
        if args.providers:
            verify_providers(args.providers, args.provider_mesa)
    else:
        assemble(args)

if __name__ == "__main__":
    main()
