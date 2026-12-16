# Independent R0 heap candidate

This candidate starts from the published native checkpoint
`0d79f77813ea26c4ba2a627919ed7648b7e23450`. It admits a null resource description
to the existing heap size/create/destroy DDI callbacks. The supported initial
subset is an explicit nonzero 64 KiB multiple, at most `0xffff0000` bytes, L0,
buffer heaps, node mask zero or one, alignment zero or 64 KiB, and the existing
CPU page properties. Resource inference via zero/UINT64_MAX size requires a
resource description and remains exclusive to the committed path.

An independent heap has no runtime resource handle or resource private object.
It uses the existing allocation-domain/paging path, associates no KMT resource,
and releases the individual allocation handle. All live heap objects are
registered with their device. Create rejects duplicate handles; Map, Unmap,
residency and destroy resolve the registry before dereferencing a heap handle.
Committed heaps register the exact paired resource pointer, which destroy must
match. A failed allocation/residency attempt rolls back through the existing
allocator. A failed release leaves its allocation in the device cleanup map.

The zero-public-version guard remains in place. This does not implement placed
resources, resource-only aliases, shared/opened heaps, GPU descriptors, system
runtime admission or complete D3D12 heap support.

The existing `build.py` now builds a fourth ARM64 target,
`DxKgslHeapContract1201.exe`. It uses fake WDK allocation/paging callbacks and
never opens a KMT or GPU device. It checks independent allocation association,
duplicate/foreign/stale handles, nested map, mismatched destroy, residency
failure rollback, failed release retention and committed-path association and
cleanup. The two callback function pointer signatures are checked against the
WDK typedefs. The allocator tracks the contiguous occupied range from the start of the
GPU virtual address space. Adjacent allocations append using a map insertion
hint. Releasing a heap rewinds the search to the first possible gap. A smaller
allocation can still reuse padding left by a larger alignment.

The fixture covers 64 adjacent heaps, failed residency while reusing a gap,
mixed 4 KiB and 64 KiB alignment, domain exhaustion and reverse cleanup.
GPU-only committed resources and independent heaps omit CPU_VISIBLE in
the kernel allocation request. Mapping these heaps must fail before a kernel
lock. Command and shader uploads retain CPU access.
The fixture expects 158 checks, zero failures, 75 releases and four deliberate
callback errors.

`DxKgslRuntimeQueue1201.exe --heap-only`, alongside the candidate DLL, performs
actual callback/KMT allocation of 64 KiB and 128 KiB heaps. It verifies nested
mapping, locked-evict rejection, duplicate-object residency deduplication,
eviction and MakeResident with paging-fence wait, every stored word after
residency, and individual-handle destruction without any resource association.
The expected final counters are allocated=2, released=2, paged=4, evicted=4,
owner contexts created=1/destroyed=1 and zero remaining errors. This mode does
not record or submit a GPU command list. Run the existing ordinary copy mode
separately for committed-resource and queue regression.

The isolated build receipts and patch against the published checkpoint are
under `artifacts/dx-kgsl-heap-only-20261201-01/`. No central source, package,
registry route or device state was changed by this worker.

Use the compute build of the probe, `DxKgslDdiCompute1201.exe`, for
`--color-clear` and `--graphics-draw`. These modes exercise GPU-only
render targets with CPU-visible readback. The copy probe rejects graphics
and compute options before opening a kernel device.

The normal clear and draw runs verify the GPU-only request, rejected heap
mapping, rendered pixels, readback padding and queue retirement. They report
`image_padding=unmapped`. To also seed and inspect the image allocation
directly, repeat the run with `--inspect-image-padding`. In that diagnostic
run the probe checks the original allocation flags and requests a CPU-visible
backing for that image from KMT. The driver still rejects heap mapping.
Run both modes to cover the original allocation and direct guard checks.
