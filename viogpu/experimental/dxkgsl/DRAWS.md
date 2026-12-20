# Native draw arguments

The experimental graphics profile records the arguments of `DrawInstanced`
and `DrawIndexedInstanced`. Each `RecordedDraw` stores a snapshot of the vertex
or index count, instance count, VFD vertex offset and VFD start-instance offset.
Indexed draws also keep the index address, first index, index width and view
bound. Rebinding the index buffer leaves earlier draws unchanged.

`encode_draw` emits both counts in `CP_DRAW_INDX_OFFSET`, the first vertex or
signed base vertex in `VFD_INDEX_OFFSET` and the start instance in
`VFD_INSTANCE_START_OFFSET`. This follows the direct draw path in Mesa's
`fd6_draw.cc`. A signed base vertex retains its two's complement bits. The
first index selects an entry independently of the base vertex. The recorder
and encoder both check R16 and R32 index ranges. An invalid range leaves the
output command stream untouched.

A zero count or zero instances produces no draw. Triangle lists may end with
an incomplete primitive, which the rasterizer ignores. The current vertex
shader reads only `SV_VertexID`. Instances repeat the same shader inputs.
The encoder sets the start-instance offset even though the shader profile
does not yet expose `SV_InstanceID` or per-instance vertex data.

The graphics profile requires an empty input layout, an empty root signature,
a pixel shader without inputs and one RGBA8 or BGRA8 target. Vertex buffers,
graphics resource bindings and interpolated shader inputs remain open work.
`adapter.cpp` advertises zero public DDI versions. Running the probe leaves
the system driver registration unchanged.

## Host checks

Use a pinned Mesa source tree with its generated headers and a WDK header.

```sh
python3 build-host-draw-checks.py \
  --wdk-header /path/to/wdkum/d3d12umddi.h \
  --mesa-source /path/to/mesa \
  --mesa-build /path/to/mesa-build \
  --output /path/to/new-evidence-directory
```

The host checks use the production recorders, `GraphicsBatch`,
`execute_operations`, `CommandStream` and `encode_draw`, WDK structure
declarations and Mesa register packers. Host handles, device discovery, shader
upload and submission are modeled. A separate PM4 decoder checks the counts,
offsets, index addressing and read/write references. Release and ASan/UBSan
runs exercise the draw contract and the probe's pixel coverage calculations.
Six deliberate mutations test whether the checks catch dropped offsets,
hardcoded counts, missing bounds checks and lost arguments.

## ARM64 probe

`build-compute-candidate.py` compiles the packet encoder from this checkout
using the IR3 entry in the Mesa build's `compile_commands.json`. To reuse
an ARM64 object built from the same encoder source, pass `--packet-object`.
The linked shader compiler still comes from `--shader-artifacts`.

Run the probe from the output directory beside
`viogpud3d12_kgsl_compute.dll` on a supported Windows ARM64 guest.

```powershell
.\DxKgslDdiCompute1201.exe --graphics-arguments
```

Use this option alone. Each of six cases checks the emitted packet before
GPU submission, verifies full and partial color readbacks and row padding,
and counts retirements. Check for a successful exit, six passing iterations
and stable driver reset counters. These checks exercise direct KMT submission.
Public D3D12 device creation and presentation require separate testing.
