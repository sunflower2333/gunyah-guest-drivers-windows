# Flat Windows GL/Vulkan/GLES runtime

The runtime connects Microsoft's OpenGL ICD interface to the selected Mesa
provider: direct Gallium Freedreno/WDDM or Zink over Turnip.
All architecture DLLs share the graphics driver directory. Mesa's app-local
`opengl32.dll` is a build probe dependency only and is excluded from this payload.

| Caller on Windows ARM64 | ICD entry | Selected provider siblings |
| --- | --- | --- |
| Native ARM64 | `viogpuopengl.dll`, ARM64X native view | `opengl_fd.dll` / `opengl_zink.dll` |
| x64/EC | `viogpuopengl.dll`, ARM64X EC view | `opengl_fd_x64.dll` / `opengl_zink_x64.dll` |
| x86 | `viogpuopengl_x86.dll` | `opengl_fd_x86.dll` / `opengl_zink_x86.dll` |

The display INF stores one device-scoped `REG_SZ` selector:

```ini
HKR,,OpenGLProvider,0x00000000,"opengl_zink.dll"
```

Set the value to `opengl_fd.dll` for the direct Freedreno provider. The
dispatcher reads the present display device's driver key, matches the absolute
`OpenGLDriverName` to its own DriverStore directory, and maps the canonical
selector to the caller's architecture. Unknown names, paths, invalid types and
conflicting selections for matching devices fail. Selection is fixed when a
process first initializes GL; restart clients after changing it.

Keep the OpenGL ICD and both Vulkan manifests in the same flat package.
`VulkanDriverName` and `VulkanDriverNameWow` point to that package's `turnip.json`
and `turnip-wow.json`, whose relative DLL paths resolve to its dispatchers.
Zink can fall back to GDI Generic if Windows discovers a Vulkan dispatcher
from a different installation. After changing the registered ICD path, verify
the new path with `KMTQAITYPE_UMOPENGLINFO`. Restarting the display device
refreshes that path when Windows retains the old adapter registration.

Freedreno loads no Vulkan ICD/loader and has no renderer fallback. Each new
provider exports the DATA array `viogpuOpenGLProviderIdentity`, containing
`droidvm-opengl:freedreno-wddm` or `droidvm-opengl:zink`. Both the dispatcher and
packager verify this identity. Renaming a Zink/software DLL cannot select it
as Freedreno. Zink remains the default: when its canonical DLL is absent, the
dispatcher supports the old `viogpu_gl_<arch>.dll` package. A present but broken
or mislabeled canonical DLL fails instead of taking that compatibility path.

The ARM64X binary combines adapter code for two ABIs. It does not merge the
complete Mesa backends: the x64 backend remains AMD64 code. An actual backend
ARM64X build needs both native and ARM64EC object/import-library closures and
separate per-view exports. Mesa's existing ARM64EC build and CHPE verifier
provide a starting point; they are not full backend ARM64X runtime proof.

For each `arm64`, `x64`, `x86`, private runtime files are:

- `viogpu_gl_<arch>.dll`: Gallium WGL ICD and shared GL dispatch
- `viogpu_egl_<arch>.dll`, `viogpu_gles1_<arch>.dll`, `viogpu_gles2_<arch>.dll`
- `viogpu_gl_vk_<arch>.dll`: Turnip Vulkan ICD
- `viogpu_gl_loader_<arch>.dll`: private Khronos Vulkan loader

Meson and the pinned loader's CMake/module definitions assign these names before
linking. EGL/GLES import their exact architecture's Gallium DLL. Zlib is static,
so there is no shared `z-1.dll`. The proxy and Zink resolve private dependencies
from their own directory, reject same-name modules from another package, and
can coexist with an application's public `vulkan-1.dll`.

`turnip.json` and `turnip-wow.json` reference same-directory native/ARM64X and
x86 proxies. The driver INF owns device-scoped GL/Vulkan registration. No global
Khronos key or PATH override is needed. Windows has no system EGL/GLES ICD
registration contract; clients must select these explicit private DLL paths.

`package.py` verifies the pinned source/run, all input hashes, PE architecture,
real ICD exports and actual import descriptors including delay imports. It
rejects generic private dependencies, foreign-architecture imports and extra
input files. `flat-runtime.json` schema 1 records every payload file's hash,
machine and role; the main driver composer stages runtime/ICD files into the
same INF/catalog. Probes are CI outputs, not installed driver payload.

The existing pinned Zink input and command line remain supported. To add both
real provider sets, pass `--providers <directory>` to `package.py`. The flat
directory must contain exactly six canonical provider DLLs and `providers.json`:

```json
{
  "schema": 1,
  "mesa": "<exact 40-character provider Mesa commit>",
  "files": {
    "opengl_fd.dll": {
      "provider": "fd", "backend": "freedreno-wddm",
      "machine": "arm64", "sha256": "<actual DLL SHA256>"
    }
  }
}
```

The file map must include both providers for `arm64`, `x64` and `x86` using
the names in the table. Zink entries declare `provider=zink`, `backend=zink`.
Verification reads actual exported identity bytes, ICD code exports, PE
machines and import tables, then checks hashes. Freedreno rejects Vulkan and
other private-provider imports. This is source/PE evidence; it does not prove
GPU execution.

`package.py --opengl-provider opengl_fd.dll` propagates that default through
`flat-runtime.json`. The main `viogpu/package/flat_package.py` composer reads
it, or accepts `--opengl-provider opengl_fd.dll` explicitly. It requires both
verified provider sets and writes the selected canonical REG_SZ into the
same flat display INF before signing. The unified installer verifies the
value and includes its previous typed/absent state in rollback. Old Zink-only
manifests retain their existing installer contract.

For the signed production build, dispatch `build-arm64-drivers.yml` with
`opengl_provider_run`, `opengl_provider_commit`, `opengl_provider_artifact`
(default `opengl-providers-candidate`) and `opengl_provider`. The provider run
must be successful, its GitHub head SHA must equal the requested commit, and
`providers.json` must name that same source. The reusable OpenGL job verifies
and merges the supplemental artifact before the normal same-INF PE/catalog
signing path. With empty provider inputs, existing Zink-only callers continue
using the legacy Zink source. Pass `opengl_mesa_run` when a fresh run of
Mesa's `windows-opengl-zink.yml` supplies the three legacy payloads. Its
head commit must be `3e50dd4ba4f941fcb4ddeb91d0cbd688cabfdb4a`. The
workflow records the actual run in both package manifests and checks it
during signed-bundle verification. The historical default run
`34757244563` has expired artifacts. `viogpu-opengl-pair.yml` accepts
the same inputs and records the source identities before running the provider
package job. Use the normal driver workflow to sign and catalog providers.

The OpenGL workflow builds and executes actual ARM64, ARM64X x64-view and x86
ICD/EGL/GLES load probes on Windows ARM64. Vulkan negotiation and GL version
validation run twice on 64 KiB reserved worker stacks. A current-source control
restores the former automatic 128 KiB path storage and must fail specifically
with `STATUS_STACK_OVERFLOW`. Missing dependencies, wrong architecture DLLs and
foreign-package modules must fail; a preloaded public Vulkan loader must pass.

These calls create no graphics context or GPU workload. Real system WGL,
GLES1/2 triangle readback/presentation, Vulkan applications, desktop stability
and stress acceptance still require the target device with the final signed
driver package. The root workflow owns final INF, signing and installation.

`provider-selection-test.cpp` checks the canonical names and architecture
mapping. `dispatcher-fixture-test.cpp` runs the production registry-selection
code against unique HKCU keys, substituting only SetupAPI device discovery.
The OpenGL workflow runs these on all three Windows ARM64 process
architectures. `test_provider_payload.py` links small PE fixtures to check
identity and machine refusals; those fixtures are never rendering payloads.

References:

- https://learn.microsoft.com/en-us/windows-hardware/drivers/display/loading-an-opengl-installable-client-driver
- https://learn.microsoft.com/en-us/windows/arm/arm64ec
- https://learn.microsoft.com/en-us/windows/arm/arm64x-build
- https://raw.githubusercontent.com/KhronosGroup/Vulkan-Loader/vulkan-sdk-1.4.304.0/docs/LoaderDriverInterface.md
