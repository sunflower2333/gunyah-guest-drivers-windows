#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Test production draw recording and packet emission with a host platform model."""
from pathlib import Path
import argparse
import hashlib
import json
import os
import re
import subprocess

here = Path(__file__).resolve().parent
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--wdk-header', type=Path, required=True)
parser.add_argument('--mesa-source', type=Path, required=True)
parser.add_argument('--mesa-build', type=Path, required=True)
parser.add_argument('--output', type=Path, required=True)
parser.add_argument('--compiler', default='clang++')
args = parser.parse_args()
out = args.output.resolve()
out.mkdir(parents=True, exist_ok=False)
header = args.wdk_header.read_text()
copy = (here / 'runtime-copy.h').read_text()
compute = (here / 'runtime-compute.h').read_text()
graphics = (here / 'runtime-graphics-shader.h').read_text()
color = (here / 'runtime-color.h').read_text()
packet = (here / 'adreno-compute-packet.cpp').read_text()

def function(source, name):
    match = re.search(r'^[^\n]*\b' + name + r'\([^;]+?\)\s*\n\{', source, re.M)
    if not match:
        raise ValueError('source function missing: ' + name)
    brace = source.index('{', match.start())
    depth, end = 1, brace + 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[match.start():end] + '\n'

def declaration(kind, name):
    match = re.search(r'typedef ' + kind + r' ' + name + r'\s*\{.*?\}\s*' + name + r';', header, re.S)
    if not match:
        raise ValueError('WDK declaration missing: ' + name)
    return match.group() + '\n'

model = r'''
#include "adreno-buffer-copy.h"
#include "adreno-compute-packet.h"
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <map>
#include <memory>
#include <mutex>
#include <variant>
#include <vector>
#define APIENTRY
using UINT=unsigned; using INT=int32_t; using FLOAT=float; using LONG=long;
using HRESULT=int32_t; using HANDLE=void*; using DXGI_FORMAT=unsigned;
using D3D12DDI_GPU_VIRTUAL_ADDRESS=uint64_t;
constexpr DXGI_FORMAT DXGI_FORMAT_UNKNOWN=0, DXGI_FORMAT_R8G8B8A8_UNORM=28,
 DXGI_FORMAT_B8G8R8A8_UNORM=87, DXGI_FORMAT_R16_UINT=57, DXGI_FORMAT_R32_UINT=42;
constexpr HRESULT S_OK=0,E_INVALIDARG=static_cast<HRESULT>(0x80070057u),
 E_OUTOFMEMORY=static_cast<HRESULT>(0x8007000eu),DXGI_ERROR_UNSUPPORTED=static_cast<HRESULT>(0x887a0004u);
inline bool FAILED(HRESULT hr) {return hr<0;}
struct D3D12DDI_HCOMMANDLIST {void*pDrvPrivate;};
struct D3D12DDI_HROOTSIGNATURE {void*pDrvPrivate;};
struct D3D12DDI_HRTCOMMANDLIST {HANDLE handle;};
struct D3D12DDI_RECT {LONG left,top,right,bottom;};
'''
for name in ('D3D12DDI_COMMAND_QUEUE_FLAGS', 'D3D12DDI_PRIMITIVE_TOPOLOGY'):
    model += declaration('enum', name)
for name in ('D3D12DDI_VIEWPORT', 'D3D12DDI_INDEX_BUFFER_VIEW'):
    model += declaration('struct', name)
model += r'''
namespace droidvm::adreno {
struct Allocation {uint64_t address,bytes; uint64_t buffer_bytes=0; void *map=nullptr;};
struct Device {
 std::mutex mutex; std::map<uint64_t,Allocation> allocations;
 void(*report_list_error)(D3D12DDI_HRTCOMMANDLIST,HRESULT)=nullptr;
 uint32_t gpu_id=800; uint64_t chip_id=0; uint32_t gmem_bytes=1024*1024;
};
'''
model += copy[copy.index('struct Resource;\n'):copy.index('// The caller holds device.mutex.')]
model += copy[copy.index('struct RecordedCopy {'):copy.index('struct RuntimeQueue {')]
model += compute[compute.index('enum class RootDataKind'):compute.index('struct RuntimeShader {')]
model += compute[compute.index('struct RuntimePipeline {'):compute.index('inline bool root_table_range')]
model += 'struct AllocatorRecording;\n'
model += copy[copy.index('struct RuntimeList {'):copy.index('inline HRESULT retire')]
model += function(copy, 'list_error')
model += function(color, 'clip_rect')
for name in ('set_graphics_root', 'set_viewports', 'set_scissors', 'set_topology', 'set_index_buffer',
             'record_graphics_draw', 'record_draw', 'record_indexed_draw'):
    model += function(graphics, name)
model += '}\n'
model += r'''
#include <cstring>
namespace droidvm::adreno {
constexpr uint64_t native_page=4096;
constexpr size_t graphics_completion_offset=native_page-8;
constexpr HRESULT E_FAIL=static_cast<HRESULT>(0x80004005u);
inline bool SUCCEEDED(HRESULT status) {return !FAILED(status);}
struct RuntimeQueue {
 Device *device; Allocation *command; Allocation *graphics_program;
 std::shared_ptr<const GraphicsShader> graphics_vertex,graphics_pixel;
};
struct RenderReference {const Allocation *allocation; uint32_t access;};
constexpr uint32_t VIOGPU_WDDM_REFERENCE_READ=1,VIOGPU_WDDM_REFERENCE_WRITE=2;
HRESULT test_render(RuntimeQueue&,const RenderReference*,size_t,uint32_t);
HRESULT submit_dispatch(RuntimeQueue&,const RecordedDispatch&);
HRESULT upload_graphics_program(RuntimeQueue&,const RecordedDraw&,uint64_t&);
inline HRESULT command_allocation(RuntimeQueue &queue) {return queue.command?S_OK:E_FAIL;}
inline HRESULT lock_allocation(Device&,Allocation &allocation,void **map) {
 *map=allocation.map; return *map?S_OK:E_FAIL;
}
inline HRESULT unlock_allocation(Device&,Allocation&) {return S_OK;}
template<unsigned Count>
inline HRESULT render_references(RuntimeQueue &queue,const RenderReference *refs,uint32_t bytes) {
 return test_render(queue,refs,Count,bytes);
}
// Copy/compute are not exercised here; the existing operation-order suite
// independently tests their production paths.
class CopyBatch {
public:
 static constexpr size_t page_packets=1;
 explicit CopyBatch(RuntimeQueue&) {}
 HRESULT append(const RecordedCopy*,size_t) {return DXGI_ERROR_UNSUPPORTED;}
 HRESULT submit() {return DXGI_ERROR_UNSUPPORTED;}
};
}
'''
operations = (here / 'runtime-operations.h').read_text()
model += '\n'.join(line for line in operations.splitlines()
                   if not line.startswith(('#include', '#pragma'))) + '\n'
(out / 'host-draw-recording.inc').write_text(model)
# The complete production CommandStream and encode_draw are used with the real
# Mesa register packers and cache-offset helper. Only device discovery is modeled.
encoder = packet[:packet.index('size_t encode_compute_probe(')]
ir3 = (args.mesa_source / 'src/freedreno/ir3/ir3_shader.h').read_text()
half_reg = re.search(r'^#define HALF_REG_ID .+$', ir3, re.M).group()
encoder = encoder.replace('#include "freedreno/ir3/ir3_shader.h"\n', half_reg + '\n')
encoder += function(packet, 'encode_draw')
(out / 'host-draw-encoder.inc').write_text(encoder)
flags = ['-std=c++20', '-Wall', '-Wextra', '-Werror', '-Wno-missing-field-initializers',
         '-Wno-unused-function', '-Wno-gnu-designator', '-Wno-c99-designator',
         '-Wno-nested-anon-types', '-Wno-gnu-anonymous-struct', '-Wno-reorder-init-list',
         '-DHAVE_ENDIAN_H', '-DHAVE___BUILTIN_BSWAP32', '-DHAVE___BUILTIN_BSWAP64',
         '-D_GNU_SOURCE', '-DFD_NO_DEPRECATED_PACK', '-DHAVE_PTHREAD', '-DHAVE_STRUCT_TIMESPEC']
for include in (out, here, args.mesa_source / 'src', args.mesa_source / 'include',
                args.mesa_build / 'src', args.mesa_source / 'src/freedreno',
                args.mesa_build / 'src/freedreno/registers/adreno'):
    flags += ['-I', str(include.resolve())]
receipt = {'boundary': 'Exact production draw recorder, GraphicsBatch, execute_operations, CommandStream and encode_draw; actual WDK struct declarations and Mesa packers; modeled host handles, device discovery, upload and transport; no Windows or GPU execution',
           'runs': [], 'mutations': [], 'inputs': {}}
source = here / 'draw-contract-test.cpp'
probe = here / 'draw-probe-contract-test.cpp'
for path in (here / 'runtime-copy.h', here / 'runtime-compute.h', here / 'runtime-graphics-shader.h',
             here / 'runtime-color.h', here / 'runtime-operations.h', here / 'adreno-compute-packet.h',
             here / 'adreno-compute-packet.cpp', source, probe, here / 'draw-probe-cases.h',
             Path(__file__).resolve(), args.wdk_header):
    receipt['inputs'][str(path)] = hashlib.sha256(path.read_bytes()).hexdigest()
for root, names in ((args.mesa_source / 'src', (
        'freedreno/common/fd6_hw.h', 'freedreno/common/fd6_gmem_cache.h',
        'freedreno/common/freedreno_dev_info.h', 'freedreno/common/freedreno_pm4.h',
        'freedreno/ir3/ir3_shader.h')),
        (args.mesa_build / 'src/freedreno/registers/adreno', (
        'a6xx-pack.xml.h', 'adreno-pm4-pack.xml.h', 'a6xx.xml.h', 'adreno_pm4.xml.h'))):
    for name in names:
        path = (root / name).resolve()
        receipt['inputs'][str(path)] = hashlib.sha256(path.read_bytes()).hexdigest()

def run(name, options, oracle=None, fixture=source):
    command = [args.compiler, *flags, *options, str(fixture), '-o', str(out / name)]
    result = subprocess.run(command, capture_output=True, text=True)
    (out / (name + '.build.log')).write_text(result.stdout + result.stderr)
    if result.returncode:
        raise RuntimeError('build failed: ' + name + '\n' + result.stderr[-5000:])
    result = subprocess.run([str(out / name)], capture_output=True, text=True,
                            env={**os.environ, 'UBSAN_OPTIONS': 'halt_on_error=1'})
    (out / (name + '.stdout')).write_text(result.stdout)
    (out / (name + '.stderr')).write_text(result.stderr)
    receipt['mutations' if oracle else 'runs'].append(
        {'name': name, 'command': command, 'exit': result.returncode, 'stdout': result.stdout.strip()})
    if oracle:
        if result.returncode != 1 or 'FAIL ' + oracle not in result.stdout:
            raise RuntimeError('mutation missed oracle: ' + name + result.stdout + result.stderr)
    elif result.returncode:
        raise RuntimeError('test failed: ' + name + result.stdout + result.stderr)

sanitizers = ['-O1', '-g', '-fsanitize=address,undefined', '-fno-omit-frame-pointer']
try:
    run('release', ['-O2'])
    run('sanitizers', sanitizers)
    run('probe-release', ['-O2'], fixture=probe)
    run('probe-sanitizers', sanitizers, fixture=probe)
    mutations = (
        ('hardcoded-count', 'encoder', 'draw->instances, draw->count', '1, 3', 'nonindexed draw packet arguments'),
        ('lost-vertex-offset', 'encoder', 'A6XX_VFD_INDEX_OFFSET(draw->vertex_offset)', 'A6XX_VFD_INDEX_OFFSET()', 'vertex offset register'),
        ('lost-instance-offset', 'encoder', 'A6XX_VFD_INSTANCE_START_OFFSET(draw->first_instance)', 'A6XX_VFD_INSTANCE_START_OFFSET()', 'instance offset register'),
        ('indexed-count-unbounded', 'recording', 'uint64_t(first) + vertices > view.SizeInBytes / stride', 'false', 'indexed range rejected atomically'),
        ('lost-snapshot', 'recording', 'draw.arguments = {vertices, instances, indexed ? static_cast<uint32_t>(base_vertex) : first,\n                     start_instance};', 'draw.arguments = {vertices, instances, (indexed ? static_cast<uint32_t>(base_vertex) : first) * 0u, start_instance};', 'recording snapshots nonindexed arguments'),
        ('lost-batch-arguments', 'recording', '&draw.arguments);', 'nullptr);', 'batch forwards dynamic draw arguments'),
    )
    for name, target, original, replacement, oracle in mutations:
        value = encoder if target == 'encoder' else model
        if original not in value:
            raise ValueError('mutation anchor differs: ' + name)
        path = out / ('host-draw-' + target + '.inc')
        path.write_text(value.replace(original, replacement))
        run(name, sanitizers, oracle)
        path.write_text(value)
    receipt['passed'] = True
finally:
    (out / 'host-draw-recording.inc').write_text(model)
    (out / 'host-draw-encoder.inc').write_text(encoder)
    (out / 'receipt.json').write_text(json.dumps(receipt, indent=2) + '\n')
print(json.dumps({'passed': receipt['passed'], 'runs': receipt['runs'], 'mutations': receipt['mutations']}, indent=2))
