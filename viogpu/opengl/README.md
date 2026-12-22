# Windows OpenGL provider component

This component dispatches the Windows OpenGL ICD to direct Gallium
Freedreno/WDDM or Zink over Turnip. A verified dual-provider package defaults
to Freedreno. Zink remains an explicit recovery choice. Old packages without
canonical providers retain their legacy Zink behavior.

This is a source and unsigned packaging milestone. The repository baseline
does not contain the compatible full `viogpuwddm` Native Context kernel
driver, Mesa source, or a producer workflow for these backend artifacts.
The existing `viogpudo` remains a display-only driver. These files do not
enable GPU execution on it, and the normal baseline driver workflow does
not install this component. A working signed package requires those external
inputs plus target validation.

| Caller on Windows ARM64 | ICD | Provider siblings |
| --- | --- | --- |
| ARM64 | `viogpuopengl.dll`, ARM64X native view | `opengl_fd.dll` / `opengl_zink.dll` |
| x64 / ARM64EC | `viogpuopengl.dll`, ARM64X EC view | `opengl_fd_x64.dll` / `opengl_zink_x64.dll` |
| x86 | `viogpuopengl_x86.dll` | `opengl_fd_x86.dll` / `opengl_zink_x86.dll` |

The device software key stores one provider name as a `REG_SZ`. The dual-provider INF sets the following default.

```ini
HKR,,OpenGLProvider,0x00000000,"opengl_fd.dll"
```

Set it to `opengl_zink.dll` for Zink and restart GL clients. The dispatcher
matches a present display device's absolute `OpenGLDriverName` to its own
DriverStore package. It rejects paths, invalid types, incomplete strings,
unknown names and conflicting matching-device values. A missing selector
retains Zink for old packages. A selected but missing or invalid Freedreno
DLL fails to load. The legacy
`viogpu_gl_<arch>.dll` fallback applies only when the canonical Zink DLL is
absent. An invalid canonical Zink DLL causes the load to fail.

Each canonical provider must export the data array
`viogpuOpenGLProviderIdentity`, containing `droidvm-opengl:freedreno-wddm`
or `droidvm-opengl:zink`. Both dispatcher and packager verify it. Freedreno
must have no Vulkan, Zink or other private-provider imports. Zink uses the
private, architecture-specific Gallium/Vulkan runtime beside the dispatcher.
Loading uses exact sibling paths and refuses conflicting private modules
from another package. Full-capacity path buffers are allocated on the heap
to support constrained Vulkan loader worker stacks.

Build prerequisites are MSVC with ARM64, ARM64EC, x64 and x86 tools plus a
Windows SDK, Python 3.9 or newer, and an explicitly selected Mesa checkout
containing `include/vulkan/vulkan_core.h` and
`src/gallium/frontends/wgl/gldrv.h`. The small
`viogpu_private_gl.h` naming contract is included here, so no hidden sibling
checkout or submodule is required. No Mesa gitlink or pin is added.

```powershell
./viogpu/opengl/build-proxy.ps1 -Mesa C:/src/mesa -Output gl-proxies
python viogpu/opengl/package.py --payloads mesa-artifacts --proxies gl-proxies --providers provider-artifacts --provider-mesa <exact-mesa-commit> --provider-run <successful-run> --mesa-run <legacy-run> --output gl-payload
python viogpu/opengl/stage.py --driver unsigned-wddm --payload gl-payload --output staged-wddm
```

`package.py` accepts the three original `opengl-zink-<arch>-candidate`
directories produced from exact Mesa source
`3e50dd4ba4f941fcb4ddeb91d0cbd688cabfdb4a`. It checks each source marker,
SHA256 inventory, PE machine, real ICD exports and import descriptors,
including delay imports. That legacy input is still required for the private
Vulkan/EGL/GLES dependencies. The historical default producer run
`34757244563` identifies the original artifacts. They may have expired. Supply a refreshed successful run at that same source when building.
The packager never downloads or builds these artifacts.

The optional provider directory must contain exactly six canonical provider
DLLs and `providers.json`. The example shows one entry. Include both providers for all
three architectures using the names in the table.

```json
{
  "schema": 1,
  "mesa": "<exact 40-character provider Mesa source commit>",
  "files": {
    "opengl_fd.dll": {
      "provider": "fd", "backend": "freedreno-wddm",
      "machine": "arm64", "sha256": "<actual DLL SHA256>"
    }
  }
}
```

Zink entries use `provider=zink` and `backend=zink`. Filenames and manifests
alone cannot identify a renderer. Verification checks the PE identity,
exports and imports. Producer success and source provenance must be checked
by the caller before accepting an artifact. The recorded commit/hash does
not authenticate an untrusted producer.

`--opengl-provider auto` is the package default. It resolves to
`opengl_fd.dll` with verified dual providers and `opengl_zink.dll` without
them. Choose either canonical name to set the provider explicitly.
Selecting FD requires its provider payload. The resolved choice is stored in `flat-runtime.json`.
`stage.py` preserves that choice unless explicitly overridden with the same
option, verifies the real provider PE files again, excludes all probes, and
creates a new unsigned package with one matching selector in
`VioGpuWddm_DeviceSettings`. It rejects duplicate or malformed selectors,
duplicate JSON keys, file collisions, public `opengl32.dll` payloads and
already-cataloged inputs. Neither input directory is modified.

Staging requires a compatible flat ARM64 `viogpuwddm.sys` package with one
INF using `DefaultDestDir=13` and the established
`VioGpuWddm_Install.NT`, `VioGpuWddm_CopyFiles` and
`VioGpuWddm_DeviceSettings` sections. It adds the GL/Vulkan files to the
same INF, device-scoped ICD registration and a provenance receipt. Create
and sign a fresh catalog afterward using the complete driver build system.
This component does not supply signing, installation or rollback automation.

The legacy private files for each architecture are
`viogpu_gl_<arch>.dll`, `viogpu_egl_<arch>.dll`,
`viogpu_gles1_<arch>.dll`, `viogpu_gles2_<arch>.dll`,
`viogpu_gl_vk_<arch>.dll` and `viogpu_gl_loader_<arch>.dll`.
They use private import names assigned before linking. The two same-directory
Vulkan manifests point to the hybrid/native and x86 dispatchers. No global
Khronos registration or PATH override is required.

The package tests require clang and lld-link on PATH.

```sh
python3 -m unittest discover -s viogpu/opengl -p 'test_*.py' -v
```

The tests link actual ARM64, AMD64 and x86 PE fixtures to exercise identities,
source pins, import dependencies, refusal cases, complete payload assembly
and INF/default propagation. Fixtures do not render and are never installed.
They use a machine-correct stand-in for ARM64X. Hybrid metadata and the second
ABI view require separate validation. `build-proxy.ps1` uses Microsoft's real
ARM64X linker recipe for production dispatchers. Its output still needs
separate PE hybrid auditing and execution of both views on Windows ARM64.

`provider-selection-test.cpp` tests exact policy and architecture mapping.
`dispatcher-fixture-test.cpp` executes production registry selection against
unique HKCU keys while substituting only SetupAPI discovery. It removes its
keys afterward. `system-probe --load-only`, `--load-default` and
`--load-freedreno` observe the provider loaded through `DrvValidateVersion`
and validate the separate Vulkan entrypoints. The FD mode adds an explicit
provider expectation and changes no registry values.
`--system-freedreno` additionally performs the real system WGL renderer/pixel
check on a configured target. `test-flat-runtime.ps1` checks missing,
wrong-architecture and foreign-package dependencies. The optional
`build-small-stack-control.ps1 -Mesa <path>` recreates the former automatic
path storage as a negative control.

Compile/link checks, fixture tests and successful unsigned staging establish
their specific source/ABI/package contracts. GPU rendering, FD performance,
system registration, sustained presentation and desktop stability require
the compatible kernel driver and final signed payload on the target.
