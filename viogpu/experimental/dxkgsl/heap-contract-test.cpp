/* SPDX-License-Identifier: MIT */
#include "adapter.cpp"
#include <cstdio>
#include <type_traits>

using namespace droidvm::adreno;
static_assert(std::is_same_v<decltype(&create_heap), PFND3D12DDI_CREATEHEAPANDRESOURCE_0003>);
static_assert(std::is_same_v<decltype(&destroy_heap), PFND3D12DDI_DESTROYHEAPANDRESOURCE>);

namespace {
struct Fake {
   std::map<D3DKMT_HANDLE, std::vector<uint32_t>> memory;
   std::map<D3DKMT_HANDLE, uint32_t> flags;
   D3DKMT_HANDLE next = 1;
   unsigned allocated = 0, released = 0, associated = 0, errors = 0, locks = 0;
   bool fail_page_in = false, fail_release = false;
};
void CALLBACK error(D3D10DDI_HRTDEVICE handle, HRESULT) { ++static_cast<Fake *>(handle.handle)->errors; }
HRESULT CALLBACK allocate_memory(HANDLE handle, D3DDDICB_ALLOCATE *request)
{
   auto &fake = *static_cast<Fake *>(handle);
   if (request->NumAllocations != 1)
      return E_INVALIDARG;
   auto &allocation = request->pAllocationInfo[0];
   const auto *info = static_cast<const VIOGPU_WDDM_ALLOCATION_INFO *>(allocation.pPrivateDriverData);
   allocation.hAllocation = fake.next++;
   fake.memory.emplace(allocation.hAllocation, std::vector<uint32_t>(info->Size / 4));
   fake.flags.emplace(allocation.hAllocation, info->Flags);
   request->hKMResource = request->hResource ? allocation.hAllocation : 0;
   fake.associated += request->hResource != nullptr;
   ++fake.allocated;
   return S_OK;
}
HRESULT CALLBACK release_memory(HANDLE handle, const D3DDDICB_DEALLOCATE *request)
{
   auto &fake = *static_cast<Fake *>(handle);
   if (fake.fail_release)
      return E_ACCESSDENIED;
   if (request->NumAllocations != 1 || !request->HandleList || !fake.memory.erase(request->HandleList[0]))
      return E_INVALIDARG;
   fake.flags.erase(request->HandleList[0]);
   ++fake.released;
   return S_OK;
}
HRESULT CALLBACK create_paging_queue(HANDLE, D3DDDICB_CREATEPAGINGQUEUE *request)
{
   request->hPagingQueue = 1;
   request->hSyncObject = 2;
   return S_OK;
}
HRESULT CALLBACK make_resident(HANDLE handle, D3DDDI_MAKERESIDENT *)
{
   return static_cast<Fake *>(handle)->fail_page_in ? E_OUTOFMEMORY : S_OK;
}
HRESULT CALLBACK evict_memory(HANDLE, D3DDDICB_EVICT *) { return S_OK; }
HRESULT CALLBACK map_memory(HANDLE handle, D3DDDICB_LOCK2 *request)
{
   auto &fake = *static_cast<Fake *>(handle);
   ++fake.locks;
   if (!(fake.flags[request->hAllocation] & VIOGPU_WDDM_ALLOCATION_CPU_VISIBLE))
      return E_ACCESSDENIED;
   auto &memory = fake.memory;
   const auto found = memory.find(request->hAllocation);
   if (found == memory.end())
      return E_INVALIDARG;
   request->pData = found->second.data();
   return S_OK;
}
HRESULT CALLBACK unmap_memory(HANDLE, const D3DDDICB_UNLOCK2 *) { return S_OK; }
}

int main()
{
   Fake fake;
   RuntimeContext context{};
   context.runtime_device = &fake;
   context.native.ContextId = 1; // Pre-opened fixture domain; no device API.
   context.native.VaStart = 0x100000;
   context.native.VaSize = 0x1000000;
   D3DDDI_DEVICECALLBACKS kernel{};
   kernel.pfnAllocateCb = allocate_memory;
   kernel.pfnDeallocateCb = release_memory;
   kernel.pfnCreatePagingQueueCb = create_paging_queue;
   kernel.pfnMakeResidentCb = make_resident;
   kernel.pfnEvictCb = evict_memory;
   kernel.pfnLock2Cb = map_memory;
   kernel.pfnUnlock2Cb = unmap_memory;
   D3D12DDI_CORELAYER_DEVICECALLBACKS_0003 user{};
   user.pfnSetErrorCb = error;
   Device device(context, kernel, user, {}), foreign(context, kernel, user, {});
   const D3D12DDI_HDEVICE handle{&device}, foreign_handle{&foreign};
   unsigned checks = 0, failures = 0;
   const auto check = [&](bool value, const char *name) {
      ++checks;
      if (!value) { ++failures; std::printf("FAIL %s\n", name); }
   };
   D3D12DDIARG_CREATEHEAP_0001 desc{};
   desc.ByteSize = heap_alignment;
   desc.Flags = D3D12DDI_HEAP_FLAG_BUFFERS;
   desc.CPUPageProperty = D3D12DDI_CPU_PAGE_PROPERTY_WRITE_BACK;
   alignas(Heap) unsigned char slot[sizeof(Heap)];
   const D3D12DDI_HHEAP heap{slot};
   const auto sizes = heap_size(handle, &desc, nullptr);
   check(sizes.Heap == sizeof(Heap) && !sizes.Resource, "independent heap sizes");
   check(create_heap(handle, &desc, heap, {}, nullptr, nullptr, {}) == S_OK &&
         fake.allocated == 1 && !fake.associated && !device.heaps->resource &&
         !device.heaps->allocation->associated && !device.heaps->allocation->runtime_resource,
         "individual allocation without runtime association");
   check(create_heap(handle, &desc, heap, {}, nullptr, nullptr, {}) == E_INVALIDARG && fake.allocated == 1,
         "duplicate heap rejected before allocation");
   void *map = nullptr, *nested = nullptr;
   const auto first_map = map_heap(handle, heap, &map), nested_map = map_heap(handle, heap, &nested);
   check(first_map == S_OK && nested_map == S_OK && map && nested == map && device.heaps->allocation->maps == 2,
         "nested independent heap map");
   if (map)
      static_cast<uint32_t *>(map)[7] = 0x91fe5a07;
   unmap_heap(handle, heap); unmap_heap(handle, heap);
   check(map_heap(foreign_handle, heap, &map) == E_INVALIDARG && !map, "foreign map rejected");
   ResidencyBatch foreign_batch;
   const D3D12DDI_HANDLE_AND_TYPE object{heap.pDrvPrivate, D3D12DDI_HT_HEAP};
   check(foreign_batch.collect(foreign, 1, &object, true) == E_INVALIDARG, "foreign residency rejected");
   const auto errors = fake.errors;
   destroy_heap(foreign_handle, heap, {});
   destroy_heap(handle, heap, {slot});
   check(fake.errors == errors + 2 && fake.memory.size() == 1 && device.heaps,
         "foreign and mismatched resource destroy leave owner intact");
   destroy_heap(handle, heap, {});
   check(!device.heaps && device.allocations.empty() && fake.memory.empty() && fake.released == 1,
         "independent destruction releases allocation");
   check(map_heap(handle, heap, &map) == E_INVALIDARG && !map, "destroyed map rejected");
   fake.fail_page_in = true;
   device.submitted_work_pending = true;
   check(create_heap(handle, &desc, heap, {}, nullptr, nullptr, {}) == E_OUTOFMEMORY &&
         !device.heaps && device.allocations.empty() && fake.memory.empty() && fake.allocated == fake.released,
         "residency failure rolls new allocation back while older GPU work is pending");
   fake.fail_page_in = false;
   check(create_heap(handle, &desc, heap, {}, nullptr, nullptr, {}) == S_OK, "heap recreated after rollback");
   const auto pending_released = fake.released;
   check(free_allocation(device, *device.heaps->allocation) == DXGI_ERROR_WAS_STILL_DRAWING &&
         fake.released == pending_released && device.allocations.size() == 1,
         "normal release retains pending GPU work protection");
   device.submitted_work_pending = false;
   fake.fail_release = true;
   destroy_heap(handle, heap, {});
   check(!device.heaps && device.allocations.size() == 1 && fake.memory.size() == 1,
         "failed release retains device allocation for cleanup");
   fake.fail_release = false;
   check(free_allocation(device, device.allocations.begin()->second) == S_OK && device.allocations.empty(),
         "retained allocation can be cleaned up");

   D3D12DDIARG_CREATERESOURCE_0003 buffer{};
   buffer.ResourceType = D3D12DDI_RT_BUFFER;
   buffer.Width = 4096;
   buffer.Height = buffer.DepthOrArraySize = buffer.MipLevels = buffer.SampleDesc.Count = 1;
   buffer.Layout = D3D12DDI_TL_ROW_MAJOR;
   desc.ByteSize = UINT64_MAX;
   alignas(Resource) unsigned char resource_slot[sizeof(Resource)];
   const D3D12DDI_HRESOURCE resource{resource_slot};
   check(create_heap(handle, &desc, heap, {resource_slot}, &buffer, nullptr, resource) == S_OK &&
         fake.associated == 1 && device.heaps->resource == resource.pDrvPrivate,
         "committed resource association preserved");
   const auto committed_errors = fake.errors;
   destroy_heap(handle, heap, {});
   check(fake.errors == committed_errors + 1 && device.heaps && fake.memory.size() == 1,
         "committed resource identity required on destroy");
   destroy_heap(handle, heap, resource);
   check(!device.heaps && device.allocations.empty() && fake.memory.empty() && fake.allocated == fake.released,
         "committed and individual allocations balanced");
   desc.CPUPageProperty = D3D12DDI_CPU_PAGE_PROPERTY_NOT_AVAILABLE;
   desc.ByteSize = heap_alignment;
   check(create_heap(handle, &desc, heap, {}, nullptr, nullptr, {}) == S_OK &&
         fake.flags.at(device.heaps->allocation->handle) == VIOGPU_WDDM_ALLOCATION_NATIVE,
         "GPU-only independent heap omits CPU-visible allocation flag");
   const auto prior_locks = fake.locks;
   map = reinterpret_cast<void *>(1);
   check(map_heap(handle, heap, &map) == DXGI_ERROR_INVALID_CALL && !map && fake.locks == prior_locks,
         "GPU-only independent heap rejects mapping before kernel lock");
   destroy_heap(handle, heap, {});
   desc.ByteSize = UINT64_MAX;
   check(create_heap(handle, &desc, heap, {resource_slot}, &buffer, nullptr, resource) == S_OK &&
         fake.flags.at(device.heaps->allocation->handle) == VIOGPU_WDDM_ALLOCATION_NATIVE,
         "GPU-only committed resource omits CPU-visible allocation flag");
   check(map_heap(handle, heap, &map) == DXGI_ERROR_INVALID_CALL && !map && fake.locks == prior_locks,
         "GPU-only committed resource rejects mapping before kernel lock");
   destroy_heap(handle, heap, resource);
   check(!device.heaps && device.allocations.empty() && fake.memory.empty() && fake.flags.empty() &&
         fake.allocated == fake.released, "GPU-only heaps release all kernel allocations");
   // Mixed alignment must preserve small gaps and failed residency must
   // restore the previous first-fit search position.
   Allocation *pages[64]{};
   const auto base = context.native.VaStart;
   for (unsigned i = 0; i < 64; ++i)
      check(allocate(device, heap_alignment, heap_alignment, nullptr, &pages[i]) == S_OK &&
            pages[i]->address == base + i * heap_alignment &&
            fake.flags.at(pages[i]->handle) == (VIOGPU_WDDM_ALLOCATION_NATIVE | VIOGPU_WDDM_ALLOCATION_CPU_VISIBLE) &&
            device.packed_bytes == (i + 1) * heap_alignment, "packed allocation");
   check(free_allocation(device, *pages[3]) == S_OK && device.packed_bytes == 3 * heap_alignment,
         "rewind to released heap");
   fake.fail_page_in = true;
   check(allocate(device, heap_alignment, heap_alignment, nullptr, &pages[3]) == E_OUTOFMEMORY &&
         device.packed_bytes == 3 * heap_alignment, "failed residency reopens hole");
   fake.fail_page_in = false;
   check(allocate(device, heap_alignment, heap_alignment, nullptr, &pages[3]) == S_OK &&
         pages[3]->address == base + 3 * heap_alignment && device.packed_bytes == 64 * heap_alignment,
         "refill joins allocated suffix");
   Allocation *small = nullptr, *large = nullptr, *gap = nullptr;
   check(allocate(device, native_page, native_page, nullptr, &small) == S_OK &&
         allocate(device, heap_alignment, heap_alignment, nullptr, &large) == S_OK &&
         allocate(device, heap_alignment - native_page, native_page, nullptr, &gap) == S_OK &&
         gap->address == small->address + native_page && large->address == base + 65 * heap_alignment &&
         device.packed_bytes == 66 * heap_alignment, "alignment gap remains available");
   Allocation *prefix = nullptr;
   check(allocate(device, native_page, native_page, nullptr, &prefix) == S_OK, "command page before aligned heaps");
   Allocation *suffix[32]{};
   for (unsigned i = 0; i < 32; ++i)
      check(allocate(device, heap_alignment, heap_alignment, nullptr, &suffix[i]) == S_OK &&
            suffix[i]->address == base + (67 + i) * heap_alignment &&
            device.heap_search_bytes == (68 + i) * heap_alignment &&
            device.packed_bytes == 66 * heap_alignment + native_page, "skip command page padding only for heaps");
   check(free_allocation(device, *suffix[1]) == S_OK &&
         device.heap_search_bytes == 68 * heap_alignment, "rewind the aligned search on release");
   Allocation *larger = nullptr;
   check(allocate(device, 2 * heap_alignment, heap_alignment, nullptr, &larger) == S_OK &&
         larger->address == base + 99 * heap_alignment && device.heap_search_bytes == 68 * heap_alignment,
         "a large heap preserves the smaller aligned hole");
   fake.fail_page_in = true;
   check(allocate(device, heap_alignment, heap_alignment, nullptr, &suffix[1]) == E_OUTOFMEMORY &&
         device.heap_search_bytes == 68 * heap_alignment, "residency failure reopens the aligned hole");
   fake.fail_page_in = false;
   check(allocate(device, heap_alignment, heap_alignment, nullptr, &suffix[1]) == S_OK &&
         suffix[1]->address == base + 68 * heap_alignment, "reuse the smaller aligned hole");
   check(allocate(device, heap_alignment - native_page, native_page, nullptr, &gap) == S_OK &&
         gap->address == prefix->address + native_page && device.packed_bytes == 101 * heap_alignment,
         "all command page padding reusable after heap churn");
   check(allocate(device, context.native.VaSize, heap_alignment, nullptr, &gap) == E_OUTOFMEMORY,
         "no space beyond domain");
   while (!device.allocations.empty()) {
      const HRESULT status = free_allocation(device, device.allocations.rbegin()->second);
      check(status == S_OK, "reverse cleanup");
      if (FAILED(status)) break;
   }
   check(!device.packed_bytes && !device.heap_search_bytes && fake.memory.empty() && fake.allocated == fake.released,
         "all heap addresses and allocations reclaimed");
   std::printf("Independent heap WDK contract checks=%u failures=%u allocated=%u released=%u expected_errors=%u\n",
               checks, failures, fake.allocated, fake.released, fake.errors);
   return failures ? 1 : 0;
}
