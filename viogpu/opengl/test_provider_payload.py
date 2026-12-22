#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Exercise provider verification with actual linked PE fixtures, never a renderer."""
import contextlib
import importlib.util
import io
import json
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

spec = importlib.util.spec_from_file_location("opengl_package", Path(__file__).with_name("package.py"))
package = importlib.util.module_from_spec(spec)
spec.loader.exec_module(package)


class ProviderPayloadTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.clang, cls.link = shutil.which("clang"), shutil.which("lld-link")
        if not cls.clang or not cls.link:
            raise unittest.SkipTest("Real PE fixture checks require clang and lld-link")
        cls.temp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.temp.cleanup)
        cls.payload = Path(cls.temp.name) / "payload"
        cls.payload.mkdir()
        cls.metadata = {"schema": 1, "mesa": "c" * 40, "files": {}}
        for provider, backend in package.PROVIDERS.items():
            for arch, target in (("arm64", "aarch64"), ("x64", "x86_64"), ("x86", "i686")):
                name = package.provider_dll(provider, arch)
                source, obj = cls.payload.parent / (name + ".c"), cls.payload.parent / (name + ".obj")
                source.write_text('__declspec(dllexport) const char viogpuOpenGLProviderIdentity[] = '
                                  + json.dumps("droidvm-opengl:" + backend) + ';\n' +
                                  '\n'.join('__declspec(dllexport) int ' + symbol + '(void) { return 1; }'
                                            for symbol in package.EXPORTS[:19]) + '\n')
                subprocess.run([cls.clang, "-target", target + "-pc-windows-msvc", "-c", str(source), "-o", str(obj)],
                               check=True, capture_output=True)
                subprocess.run([cls.link, "/dll", "/noentry", "/nodefaultlib", str(obj), "/out:" + str(cls.payload / name)],
                               check=True, capture_output=True)
                (cls.payload / Path(name).with_suffix(".lib")).unlink(missing_ok=True)
                cls.metadata["files"][name] = {"provider": provider, "backend": backend,
                                               "machine": arch, "sha256": package.digest(cls.payload / name)}
        (cls.payload / "providers.json").write_text(json.dumps(cls.metadata))

    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name) / "payload"
        shutil.copytree(self.payload, self.root)
        self.metadata = json.loads((self.root / "providers.json").read_text())

    def verify(self):
        with contextlib.redirect_stdout(io.StringIO()):
            return package.verify_providers(self.root)

    def replace(self, target, source):
        shutil.copyfile(self.root / source, self.root / target)
        self.metadata["files"][target]["sha256"] = package.digest(self.root / target)
        (self.root / "providers.json").write_text(json.dumps(self.metadata))

    def test_real_linked_pe_identities_and_architectures(self):
        self.assertEqual(self.verify()["mesa"], "c" * 40)

    def test_provider_source_must_match_requested_successful_run(self):
        with self.assertRaisesRegex(AssertionError, "requested run"):
            package.verify_providers(self.root, "d" * 40)

    def test_duplicate_json_provider_is_rejected(self):
        manifest = self.root / "providers.json"
        manifest.write_text(manifest.read_text().replace('"provider": "fd"',
            '"provider": "zink", "provider": "fd"', 1))
        with self.assertRaisesRegex(AssertionError, "Duplicate JSON key: provider"):
            self.verify()

    def test_payload_default_and_explicit_provider_choices(self):
        metadata = self.verify()
        self.assertEqual(package.select_provider(bool(metadata)), "opengl_fd.dll")
        for provider in ("opengl_fd.dll", "opengl_zink.dll"):
            self.assertEqual(package.select_provider(bool(metadata), provider), provider)
        self.assertEqual(package.select_provider(False), "opengl_zink.dll")
        self.assertEqual(package.select_provider(False, "opengl_zink.dll"), "opengl_zink.dll")
        with self.assertRaisesRegex(AssertionError, "verified provider payload"):
            package.select_provider(False, "opengl_fd.dll")
        for invalid in ("", "opengl_fd_x86.dll", "C:\\other\\opengl_fd.dll"):
            with self.subTest(provider=invalid), self.assertRaisesRegex(AssertionError, "Unknown canonical"):
                package.select_provider(True, invalid)

    def test_renaming_zink_to_freedreno_is_rejected(self):
        self.replace("opengl_fd.dll", "opengl_zink.dll")
        with self.assertRaisesRegex(AssertionError, "identity mismatch"):
            self.verify()

    def test_renaming_native_to_x86_is_rejected(self):
        self.replace("opengl_fd_x86.dll", "opengl_fd.dll")
        with self.assertRaises(AssertionError):
            self.verify()

    def test_changed_binary_hash_is_rejected(self):
        with (self.root / "opengl_fd.dll").open("ab") as stream:
            stream.write(b"changed")
        with self.assertRaisesRegex(AssertionError, "hash mismatch"):
            self.verify()

    def test_missing_emulated_provider_is_rejected(self):
        del self.metadata["files"]["opengl_fd_x64.dll"]
        (self.root / "providers.json").write_text(json.dumps(self.metadata))
        with self.assertRaisesRegex(AssertionError, "all three architectures"):
            self.verify()


if __name__ == "__main__":
    unittest.main()
