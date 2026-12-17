/* SPDX-License-Identifier: MIT */
#pragma once

#include "runtime-resource-barriers.h"

#include "adreno-compute-packet.h"
#include "runtime-copy.h"
#include "runtime-rtv-descriptors.h"

#include <algorithm>

namespace droidvm::adreno {

inline uint32_t color_pitch(const D3D12DDIARG_CREATERESOURCE_0003 &res)
{
   constexpr auto flags = D3D12DDI_RESOURCE_FLAG_0003_RENDER_TARGET |
                          D3D12DDI_RESOURCE_FLAG_0003_SHADER_RESOURCE;
   if (res.ResourceType != D3D12DDI_RT_TEXTURE2D || !res.Width || res.Width > 16384 ||
       !res.Height || res.Height > 16384 || res.DepthOrArraySize != 1 || res.MipLevels != 1 ||
       !supported_color_format(res.Format) || res.SampleDesc.Count != 1 || res.SampleDesc.Quality ||
       res.Layout != D3D12DDI_TL_UNDEFINED || res.pRowMajorLayout ||
       !(res.Flags & D3D12DDI_RESOURCE_FLAG_0003_RENDER_TARGET) || (res.Flags & ~flags) ||
       res.ReuseBufferGPUVA.BaseAddress.UMD.hResource.pDrvPrivate || res.ReuseBufferGPUVA.BaseAddress.UMD.Offset)
      return 0;
   return (static_cast<uint32_t>(res.Width) * 4 + 255) & ~255u;
}

inline void APIENTRY color_format_support(D3D12DDI_HDEVICE handle, DXGI_FORMAT format, UINT *out)
{
   if (out)
      *out = handle.pDrvPrivate && supported_color_format(format)
         ? D3D12DDI_FORMAT_SUPPORT_RENDERTARGET : 0;
}

inline void APIENTRY color_sample_levels(D3D12DDI_HDEVICE handle, DXGI_FORMAT format, UINT samples,
                                        D3D12DDI_MULTISAMPLE_QUALITY_LEVEL_FLAGS flags, UINT *out)
{
   if (out)
      *out = handle.pDrvPrivate && supported_color_format(format) && samples == 1 && !flags ? 1 : 0;
}

inline std::array<uint32_t, 4> clip_rect(const D3D12DDI_RECT &rect, const Resource &target)
{
   const auto coord = [](LONG position, uint32_t limit) {
      return static_cast<uint32_t>(std::clamp(position, 0L, static_cast<LONG>(limit)));
   };
   return {coord(rect.left, target.width), coord(rect.top, target.height),
           coord(rect.right, target.width), coord(rect.bottom, target.height)};
}

inline void APIENTRY record_clear(D3D12DDI_HCOMMANDLIST handle, D3D12DDI_CPU_DESCRIPTOR_HANDLE target,
                                  const FLOAT color[4], UINT count, const D3D12DDI_RECT *rects)
{
   auto *list = static_cast<RuntimeList *>(handle.pDrvPrivate);
   if (!list || FAILED(list->status))
      return;
   RenderTargetView view{};
   const bool valid_view = read_rtv(*list->device, target, view);
   auto *res = view.resource;
   if (list->closed || list->flags != D3D12DDI_COMMAND_QUEUE_FLAG_3D || !valid_view || !color ||
       (count && !rects) || (res && res->heap->device != list->device)) {
      list_error(*list, E_INVALIDARG);
      return;
   }
   if (!res)
      return;
   RecordedClear clear{list->copies.size(), res->heap->allocation, res->pitch, res->format, {}, {}};
   for (unsigned i = 0; i < 4; ++i) {
      const double channel = color[i];
      clear.color[i] = channel > 0.0 ? static_cast<uint32_t>(std::min(channel, 1.0) * 255.0 + 0.5) : 0;
   }
   try {
      if (!count) {
         clear.rect = {0, 0, res->width, res->height};
         list->operations.emplace_back(clear);
      }
      for (UINT i = 0; i < count; ++i) {
         clear.rect = clip_rect(rects[i], *res);
         if (clear.rect[0] < clear.rect[2] && clear.rect[1] < clear.rect[3])
            list->operations.emplace_back(clear);
      }
   } catch (const std::bad_alloc &) {
      list_error(*list, E_OUTOFMEMORY);
   }
}

struct ColorCopySurface {
   Resource *resource = nullptr;
   uint64_t offset = 0;
   uint32_t width = 0;
   uint32_t height = 0;
   uint32_t pitch = 0;
   DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
};

inline ColorCopySurface color_copy_surface(Resource *res, uint64_t offset, D3D12DDIARG_PLACED_RESOURCE layout)
{
   if (!res || !res->heap || !res->heap->allocation)
      return {};
   const auto &backing = *res->heap->allocation;
   if (res->offset > backing.bytes || res->bytes > backing.bytes - res->offset ||
       !backing.address || res->offset > UINT64_MAX - backing.address)
      return {};
   if (layout.Layout == D3D12DDI_RL_SELECT_SUBRESOURCE && res->pitch && !offset)
      return {res, 0, res->width, res->height, res->pitch, res->format};
   if (layout.Layout != D3D12DDI_RL_PLACED_PHYSICAL_SUBRESOURCE_PITCHED || !layout.pLayout || res->pitch ||
       offset % 512 || offset > res->bytes)
      return {};
   const auto &p = *static_cast<const D3D12DDIARG_PHYSICAL_SUBRESOURCE_PITCHED_LAYOUT *>(layout.pLayout);
   if (!supported_color_format(p.Format) || !p.PhysicalWidth || !p.PhysicalHeight ||
       p.PhysicalDepth != 1 || p.Pitch % 256 || p.PhysicalWidth > p.Pitch / 4 ||
       uint64_t(p.Pitch) * (p.PhysicalHeight - 1) + uint64_t(p.PhysicalWidth) * 4 > res->bytes - offset)
      return {};
   return {res, offset, p.PhysicalWidth, p.PhysicalHeight, p.Pitch, p.Format};
}

// Both handles are resolved under the device lock. All offsets in a
// footprint and box are relative to the logical resource, including aliases.
inline HRESULT append_color_copy(RuntimeList &list, const ColorCopySurface &to, UINT x, UINT y, UINT z,
                                 const ColorCopySurface &from, const D3D12DDI_BOX *box)
{
   if (list.closed || !from.resource || !to.resource || from.format != to.format || z ||
       from.resource->heap->device != list.device || to.resource->heap->device != list.device ||
       from.resource->heap->allocation == to.resource->heap->allocation)
      return E_INVALIDARG;
   const D3D12DDI_BOX region = box ? *box :
      D3D12DDI_BOX{0, 0, 0, static_cast<LONG>(from.width), static_cast<LONG>(from.height), 1};
   if (region.Front || region.Back != 1 || region.Left < 0 || region.Top < 0 ||
       region.Right < region.Left || region.Bottom < region.Top ||
       static_cast<UINT>(region.Right) > from.width || static_cast<UINT>(region.Bottom) > from.height ||
       x > to.width || y > to.height ||
       static_cast<UINT>(region.Right - region.Left) > to.width - x ||
       static_cast<UINT>(region.Bottom - region.Top) > to.height - y)
      return E_INVALIDARG;
   const uint64_t row_bytes = uint64_t(region.Right - region.Left) * 4;
   const UINT height = static_cast<UINT>(region.Bottom - region.Top);
   if (!row_bytes || !height)
      return S_OK;

   // Only collapse a rectangle when both strides equal the visible width.
   // Copying either row's padding can overwrite unrelated readback data.
   const bool contiguous = row_bytes == from.pitch && row_bytes == to.pitch;
   const UINT packets = contiguous ? 1 : height;
   const uint64_t bytes = contiguous ? row_bytes * height : row_bytes;
   auto *source = from.resource->heap->allocation;
   auto *destination = to.resource->heap->allocation;
   BufferRange src{source->address + from.resource->offset, from.resource->bytes,
                   from.offset + uint64_t(region.Top) * from.pitch + uint64_t(region.Left) * 4};
   BufferRange dst{destination->address + to.resource->offset, to.resource->bytes,
                   to.offset + uint64_t(y) * to.pitch + uint64_t(x) * 4};
   const size_t start = list.copies.size();
   if (packets > list.copies.max_size() - start)
      return E_OUTOFMEMORY;
   try {
      list.copies.resize(start + packets, RecordedCopy{source, destination, {}});
      for (UINT row = 0; row < packets; ++row) {
         if (!encode_buffer_copy(src, dst, bytes, list.copies[start + row].commands)) {
            list.copies.resize(start);
            return E_INVALIDARG;
         }
         src.offset += from.pitch;
         dst.offset += to.pitch;
      }
   } catch (const std::bad_alloc &) {
      return E_OUTOFMEMORY;
   }
   list.allow_copy_merge = false;
   return S_OK;
}

inline void APIENTRY record_color_copy(D3D12DDI_HCOMMANDLIST handle,
   const D3D12DDIARG_BUFFER_PLACEMENT *dst, D3D12DDIARG_PLACED_RESOURCE dst_layout, UINT x, UINT y, UINT z,
   const D3D12DDIARG_BUFFER_PLACEMENT *src, D3D12DDIARG_PLACED_RESOURCE src_layout, const D3D12DDI_BOX *box)
{
   auto *list = static_cast<RuntimeList *>(handle.pDrvPrivate);
   if (!list || FAILED(list->status))
      return;
   HRESULT status = E_INVALIDARG;
   if (src && dst) {
      const std::lock_guard<std::mutex> lock(list->device->mutex);
      const auto &s = src->BaseAddress.UMD;
      const auto &d = dst->BaseAddress.UMD;
      const auto from = color_copy_surface(find_resource(*list->device, s.hResource.pDrvPrivate), s.Offset, src_layout);
      const auto to = color_copy_surface(find_resource(*list->device, d.hResource.pDrvPrivate), d.Offset, dst_layout);
      status = append_color_copy(*list, to, x, y, z, from, box);
   }
   if (FAILED(status))
      list_error(*list, status);
}

inline void APIENTRY record_resource_copy(D3D12DDI_HCOMMANDLIST handle, D3D12DDI_HRESOURCE dst,
                                          D3D12DDI_HRESOURCE src)
{
   auto *list = static_cast<RuntimeList *>(handle.pDrvPrivate);
   if (!list || FAILED(list->status))
      return;
   HRESULT status = E_INVALIDARG;
   {
      const std::lock_guard<std::mutex> lock(list->device->mutex);
      auto *from = find_resource(*list->device, src.pDrvPrivate);
      auto *to = find_resource(*list->device, dst.pDrvPrivate);
      if (from && to && from->bytes == to->bytes && from->pitch == to->pitch) {
         if (!from->pitch) {
            status = append_buffer_copy(*list, to, 0, from, 0, from->bytes, true);
         } else if (from->width == to->width && from->height == to->height) {
            const D3D12DDIARG_PLACED_RESOURCE image{D3D12DDI_RL_SELECT_SUBRESOURCE, nullptr};
            status = append_color_copy(*list, color_copy_surface(to, 0, image), 0, 0, 0,
                                       color_copy_surface(from, 0, image), nullptr);
         }
      }
   }
   if (FAILED(status))
      list_error(*list, status);
}

} // namespace droidvm::adreno
