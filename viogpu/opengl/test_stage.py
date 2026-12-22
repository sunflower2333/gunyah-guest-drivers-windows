#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Actual linked PE assembly/staging controls; fixtures never render or install."""
import contextlib
import copy
import io
import json
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

import package
import stage

INF = '''[Version]
Class=Display
CatalogFile=viogpuwddm.cat
[DestinationDirs]
DefaultDestDir = 13
[SourceDisksFiles]
viogpuwddm.sys = 1,,
[VioGpuWddm_Install.NT]
CopyFiles = VioGpuWddm_CopyFiles
AddReg = VioGpuWddm_DeviceSettings
[VioGpuWddm_CopyFiles]
viogpuwddm.sys
[VioGpuWddm_DeviceSettings]
HKR,,OpenGLProvider,0x00000000,"opengl_zink.dll"
'''


class StagingTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.clang, cls.link = shutil.which("clang"), shutil.which("lld-link")
        if not cls.clang or not cls.link:
            raise unittest.SkipTest("Real PE controls require clang and lld-link")
        cls.temp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.temp.cleanup)
        cls.base = Path(cls.temp.name)
        cls.payloads, cls.proxies, cls.providers = [cls.base / name for name in ("payloads", "proxies", "providers")]
        for path in (cls.payloads, cls.proxies, cls.providers):
            path.mkdir()

        def link(path, arch, symbols=(), imports=None, identity=None, executable=False):
            source, obj = cls.base / (path.name + ".c"), cls.base / (path.name + ".obj")
            text = '\n'.join('__declspec(dllexport) int ' + symbol + '(void) { return 1; }' for symbol in symbols)
            if identity:
                text += '\n__declspec(dllexport) const char viogpuOpenGLProviderIdentity[] = ' + json.dumps(identity) + ';'
            if imports:
                text += '\n__declspec(dllimport) int DrvValidateVersion(void);\nint dependency(void) { return DrvValidateVersion(); }'
            if executable:
                text += '\nint entry(void) { return 0; }'
            source.write_text(text)
            target = {"arm64": "aarch64", "x64": "x86_64", "x86": "i686"}[arch]
            subprocess.run([cls.clang, "-target", target + "-pc-windows-msvc", "-c", str(source), "-o", str(obj)],
                           check=True, capture_output=True)
            args = [cls.link, "/nodefaultlib", str(obj), "/out:" + str(path), "/implib:" + str(path.with_suffix(".lib"))]
            args += ["/entry:entry", "/subsystem:console"] if executable else ["/dll", "/noentry"]
            if imports:
                args += [str(imports)]
            subprocess.run(args, check=True, capture_output=True)

        metadata = {"schema": 1, "mesa": "c" * 40, "files": {}}
        for arch in package.MACHINES:
            payload = cls.payloads / ("opengl-zink-" + arch + "-candidate")
            payload.mkdir()
            gl = payload / ("viogpu_gl_" + arch + ".dll")
            link(gl, arch, package.EXPORTS[:19])
            for name in package.dlls(arch)[1:]:
                symbols = package.EXPORTS[19:] if name.startswith("viogpu_gl_vk_") else ()
                imports = gl.with_suffix(".lib") if name.startswith(("viogpu_egl_", "viogpu_gles1_", "viogpu_gles2_")) else None
                link(payload / name, arch, symbols, imports=imports)
            for lib in payload.glob("*.lib"):
                lib.unlink()
            (payload / "source-commit.txt").write_text(package.MESA_COMMIT + "\n")
            (payload / "SHA256SUMS.txt").write_text(''.join(package.digest(path) + "  " + path.name + "\n"
                                                          for path in sorted(payload.iterdir())))
            link(cls.proxies / ("viogpuopengl_" + arch + ".dll"), arch, package.EXPORTS)
            for name in ("system-probe", "small-stack-probe"):
                link(cls.proxies / (name + "-" + arch + ".exe"), arch, executable=True)
            for provider, backend in package.PROVIDERS.items():
                name = package.provider_dll(provider, arch)
                link(cls.providers / name, arch, package.EXPORTS[:19], identity="droidvm-opengl:" + backend)
                metadata["files"][name] = {"machine": arch, "role": "runtime", "provider": provider,
                                           "backend": backend, "sha256": package.digest(cls.providers / name)}
        # A machine-correct fixture exercises the packager's source-level ARM64X
        # contract. Real hybrid metadata and both ABI views are separate gates.
        link(cls.proxies / "viogpuopengl.dll", "arm64", package.EXPORTS)
        for lib in cls.providers.glob("*.lib"):
            lib.unlink()
        (cls.providers / "providers.json").write_text(json.dumps(metadata))
        cls.driver = cls.base / "driver"
        cls.driver.mkdir()
        link(cls.driver / "viogpuwddm.sys", "arm64", ("fixture",))
        (cls.driver / "viogpuwddm.lib").unlink()
        (cls.driver / "viogpuwddm.inf").write_text(INF)
        cls.link_fixture = staticmethod(link)

    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.driver = self.root / "driver"
        shutil.copytree(type(self).driver, self.driver)

    def assemble(self, providers=True, requested="auto"):
        output = self.root / "payload"
        args = type("Args", (), {"providers": self.providers if providers else None,
                                 "provider_mesa": "c" * 40, "provider_run": 1,
                                 "opengl_provider": requested, "output": output,
                                 "payloads": self.payloads, "proxies": self.proxies, "mesa_run": 2})()
        with contextlib.redirect_stdout(io.StringIO()):
            package.assemble(args)
        return output

    def run_stage(self, payload, requested="auto"):
        with contextlib.redirect_stdout(io.StringIO()):
            return stage.stage(self.driver, payload, self.root / "staged", requested)

    def rewrite_manifest(self, payload, change):
        path = payload / "flat-runtime.json"
        manifest = json.loads(path.read_text())
        change(manifest)
        path.write_text(json.dumps(manifest))

    def test_dual_payload_defaults_fd_and_excludes_probes(self):
        payload = self.assemble()
        receipt = self.run_stage(payload)
        self.assertEqual(receipt["OpenGLProvider"], "opengl_fd.dll")
        inf = (self.root / "staged/viogpuwddm.inf").read_text()
        self.assertEqual(stage.provider_directive(inf)[1], "opengl_fd.dll")
        self.assertNotIn("system-probe", inf)
        self.assertFalse(list((self.root / "staged").glob("*.exe")))
        self.assertEqual((self.driver / "viogpuwddm.inf").read_text(), INF)
        for name, entry in receipt["files"].items():
            self.assertEqual(package.digest(self.root / "staged" / name), entry["sha256"])

    def test_explicit_zink_manifest_is_respected(self):
        receipt = self.run_stage(self.assemble(requested="opengl_zink.dll"))
        self.assertEqual(receipt["OpenGLProvider"], "opengl_zink.dll")

    def test_staging_explicit_overrides_both_directions(self):
        payload = self.assemble(requested="opengl_zink.dll")
        for provider in ("opengl_fd.dll", "opengl_zink.dll"):
            with self.subTest(provider=provider):
                receipt = self.run_stage(payload, provider)
                self.assertEqual(receipt["OpenGLProvider"], provider)
                shutil.rmtree(self.root / "staged")

    def test_legacy_defaults_zink_and_refuses_fd(self):
        payload = self.assemble(providers=False)
        self.assertEqual(self.run_stage(payload)["OpenGLProvider"], "opengl_zink.dll")
        shutil.rmtree(self.root / "staged")
        with self.assertRaisesRegex(AssertionError, "verified provider payload"):
            self.run_stage(payload, "opengl_fd.dll")

    def test_tampered_provider_identity_refused_even_with_updated_hash(self):
        payload = self.assemble()
        shutil.copy2(payload / "opengl_zink.dll", payload / "opengl_fd.dll")
        self.rewrite_manifest(payload, lambda m: m["files"]["opengl_fd.dll"].update(sha256=package.digest(payload / "opengl_fd.dll")))
        with self.assertRaisesRegex(AssertionError, "identity mismatch"):
            self.run_stage(payload)

    def test_missing_provider_refused(self):
        payload = self.assemble()
        self.rewrite_manifest(payload, lambda m: m["files"].pop("opengl_fd_x86.dll"))
        with self.assertRaisesRegex(ValueError, "Missing provider"):
            self.run_stage(payload)

    def test_duplicate_manifest_keys_refused(self):
        payload = self.assemble()
        path = payload / "flat-runtime.json"
        path.write_text(path.read_text().replace('"schema": 1', '"schema": 0, "schema": 1'))
        with self.assertRaisesRegex(AssertionError, "Duplicate JSON"):
            self.run_stage(payload)

    def test_extra_public_runtime_refused(self):
        payload = self.assemble()
        shutil.copy2(payload / "opengl_fd.dll", payload / "opengl32.dll")
        entry = copy.deepcopy(json.loads((payload / "flat-runtime.json").read_text())["files"]["opengl_fd.dll"])
        self.rewrite_manifest(payload, lambda m: m["files"].update({"opengl32.dll": entry}))
        with self.assertRaisesRegex(ValueError, "Unexpected or missing installed"):
            self.run_stage(payload)

    def test_invalid_inf_selector_rows_refused(self):
        line = 'HKR,,OpenGLProvider,0x00000000,"opengl_zink.dll"'
        for altered in (INF + line + "\n", INF.replace(line, line.replace("0x00000000", "0x00010000")),
                        INF.replace(line, "") + "[Elsewhere]\n" + line + "\n"):
            with self.subTest(inf=altered), self.assertRaises(ValueError):
                stage.compose_inf(altered, ["probe.dll"], "opengl_fd.dll")

    def test_missing_selector_added_and_existing_replaced(self):
        for text in (INF, INF.replace('HKR,,OpenGLProvider,0x00000000,"opengl_zink.dll"\n', "")):
            result = stage.compose_inf(text, ["probe.dll"], "opengl_fd.dll")
            self.assertEqual(stage.provider_directive(result)[1], "opengl_fd.dll")

    def test_wrong_destinations_and_display_only_inf_refused(self):
        for text in (INF.replace("DefaultDestDir = 13", "DefaultDestDir = 12"),
                     INF.replace("VioGpuWddm", "VioGpuDod")):
            with self.subTest(inf=text), self.assertRaises(ValueError):
                stage.compose_inf(text, ["probe.dll"], "opengl_fd.dll")

    def test_unsigned_input_and_new_output_required(self):
        payload = self.assemble()
        (self.driver / "viogpuwddm.cat").write_bytes(b"fixture")
        with self.assertRaisesRegex(ValueError, "before catalog"):
            self.run_stage(payload)
        (self.driver / "viogpuwddm.cat").unlink()
        (self.root / "staged").mkdir()
        with self.assertRaisesRegex(ValueError, "new directory"):
            self.run_stage(payload)


if __name__ == "__main__":
    unittest.main()
