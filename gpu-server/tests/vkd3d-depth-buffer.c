/* A depth buffer as Shadow of the Tomb Raider makes it under Proton (Direct3D 12, vkd3d-proton), through a guest's Venus and gpud.  The game asks
 * whether the CPU's caches cover the GPU's memory (CacheCoherentUMA) and, told yes, makes every texture in memory the CPU can write to.
 * vkd3d-proton refuses that for depth buffers (E_NOTIMPL), and the game clears the one it did not get.  It also asks whether the GPU shares the CPU's
 * memory (UMA) and, told no, copies its buffers into device-local ones.  So: the answers must be yes to UMA and no to CacheCoherentUMA (vkr patch
 * 0235: one memory type is not coherent), and a depth buffer of its own and one placed in a heap, made the way they ask for, must be cleared and
 * read back.
 *
 * By hand: it needs vkd3d-proton built for Linux (V: its source, B: its build folder) and a Mesa Venus driver.
 *   cc -I$V/include -I$V/khronos/Vulkan-Headers/include -I$B/include -o vkd3d-depth-buffer vkd3d-depth-buffer.c -L$B/libs/d3d12 -lvkd3d-proton-d3d12 -lvkd3d-proton-d3d12core
 *   gpud-host S R &    (its Vulkan driver: lavapipe)
 *   VN_DEBUG=vtest VTEST_SOCKET_NAME=S VK_DRIVER_FILES=.../virtio_icd.x86_64.json ./vkd3d-depth-buffer */
#define INITGUID
#include <vkd3d_windows.h>
#define COBJMACROS
#define WIDL_C_INLINE_WRAPPERS
#include <vkd3d_d3d12.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#define WIDTH 2880u
#define HEIGHT 1620u
#define ROW ((WIDTH * 4 + 255) & ~255u)
#define DEPTH 0.375f

static void need(HRESULT hr, const char *what)
{
    if (SUCCEEDED(hr)) return;
    printf("vkd3d-depth-buffer: FAIL %s: 0x%08x\n", what, (unsigned)hr);
    exit(1);
}

static ID3D12Device *device;
static ID3D12CommandQueue *queue;

/* Clears the depth buffer to DEPTH and reads a texel of its second and of its last row back.  Not of its first: lavapipe's shared memory starts with
 * a page of its own, which a vtest client maps as the memory's first. */
static void clear_and_check(ID3D12Resource *depth, const char *what)
{
    ID3D12DescriptorHeap *views;
    const D3D12_DESCRIPTOR_HEAP_DESC views_desc = {.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV, .NumDescriptors = 1};
    need(ID3D12Device_CreateDescriptorHeap(device, &views_desc, &IID_ID3D12DescriptorHeap, (void **)&views), "CreateDescriptorHeap");
    const D3D12_CPU_DESCRIPTOR_HANDLE view = ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(views);
    const D3D12_DEPTH_STENCIL_VIEW_DESC view_desc = {.Format = DXGI_FORMAT_D32_FLOAT_S8X24_UINT, .ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D};
    ID3D12Device_CreateDepthStencilView(device, depth, &view_desc, view);

    ID3D12Resource *copy;
    const D3D12_HEAP_PROPERTIES readback = {.Type = D3D12_HEAP_TYPE_READBACK};
    const D3D12_RESOURCE_DESC copy_desc = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = (UINT64)ROW * HEIGHT, .Height = 1, .DepthOrArraySize = 1,
                                           .MipLevels = 1, .SampleDesc = {1, 0}, .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    need(ID3D12Device_CreateCommittedResource(device, &readback, D3D12_HEAP_FLAG_NONE, &copy_desc, D3D12_RESOURCE_STATE_COPY_DEST, NULL,
                                              &IID_ID3D12Resource, (void **)&copy), "the readback buffer");
    ID3D12CommandAllocator *allocator;
    ID3D12GraphicsCommandList *list;
    need(ID3D12Device_CreateCommandAllocator(device, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, (void **)&allocator), "CreateCommandAllocator");
    need(ID3D12Device_CreateCommandList(device, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator, NULL, &IID_ID3D12GraphicsCommandList, (void **)&list),
         "CreateCommandList");
    ID3D12GraphicsCommandList_ClearDepthStencilView(list, view, D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, DEPTH, 0, 0, NULL);
    const D3D12_RESOURCE_BARRIER barrier = {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
        .Transition = {depth, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_COPY_SOURCE}};
    ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &barrier);
    const D3D12_TEXTURE_COPY_LOCATION from = {.pResource = depth, .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, .SubresourceIndex = 0};
    const D3D12_TEXTURE_COPY_LOCATION to = {.pResource = copy, .Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT,
                                            .PlacedFootprint = {0, {DXGI_FORMAT_R32_TYPELESS, WIDTH, HEIGHT, 1, ROW}}};
    ID3D12GraphicsCommandList_CopyTextureRegion(list, &to, 0, 0, 0, &from, NULL);
    need(ID3D12GraphicsCommandList_Close(list), "Close");

    ID3D12Fence *fence;
    need(ID3D12Device_CreateFence(device, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void **)&fence), "CreateFence");
    ID3D12CommandQueue_ExecuteCommandLists(queue, 1, (ID3D12CommandList *const *)&list);
    need(ID3D12CommandQueue_Signal(queue, fence, 1), "Signal");
    for (unsigned ms = 0; ID3D12Fence_GetCompletedValue(fence) != 1; ms++) {
        if (ms == 60000) need(E_FAIL, "the GPU's work within a minute");
        usleep(1000);
    }
    const float *data;
    need(ID3D12Resource_Map(copy, 0, NULL, (void **)&data), "Map");
    const float second = data[ROW / 4], last = data[(size_t)(HEIGHT - 1) * (ROW / 4) + WIDTH - 1];
    printf("vkd3d-depth-buffer: %s: cleared to %g, read back %g and %g\n", what, (double)DEPTH, (double)second, (double)last);
    if (second != DEPTH || last != DEPTH) need(E_FAIL, "the depth read back");
    ID3D12Resource_Unmap(copy, 0, NULL);
    ID3D12Fence_Release(fence);
    ID3D12GraphicsCommandList_Release(list);
    ID3D12CommandAllocator_Release(allocator);
    ID3D12Resource_Release(copy);
    ID3D12DescriptorHeap_Release(views);
}

int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    need(D3D12CreateDevice(NULL, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device, (void **)&device), "D3D12CreateDevice");
    const D3D12_COMMAND_QUEUE_DESC queue_desc = {.Type = D3D12_COMMAND_LIST_TYPE_DIRECT};
    need(ID3D12Device_CreateCommandQueue(device, &queue_desc, &IID_ID3D12CommandQueue, (void **)&queue), "CreateCommandQueue");
    D3D12_FEATURE_DATA_ARCHITECTURE arch = {0};
    need(ID3D12Device_CheckFeatureSupport(device, D3D12_FEATURE_ARCHITECTURE, &arch, sizeof(arch)), "CheckFeatureSupport");
    printf("vkd3d-depth-buffer: UMA %d, CacheCoherentUMA %d\n", arch.UMA, arch.CacheCoherentUMA);

    /* the game's two kinds of texture memory */
    const D3D12_HEAP_PROPERTIES memory = arch.CacheCoherentUMA
        ? (D3D12_HEAP_PROPERTIES){.Type = D3D12_HEAP_TYPE_CUSTOM, .CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_WRITE_COMBINE, .MemoryPoolPreference = D3D12_MEMORY_POOL_L0}
        : (D3D12_HEAP_PROPERTIES){.Type = D3D12_HEAP_TYPE_DEFAULT};
    const D3D12_RESOURCE_DESC desc = {.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, .Width = WIDTH, .Height = HEIGHT, .DepthOrArraySize = 1, .MipLevels = 1,
                                      .Format = DXGI_FORMAT_R32G8X24_TYPELESS, .SampleDesc = {1, 0}, .Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL};
    const D3D12_CLEAR_VALUE clear = {.Format = DXGI_FORMAT_D32_FLOAT_S8X24_UINT, .DepthStencil = {DEPTH, 0}};
    ID3D12Resource *depth;
    need(ID3D12Device_CreateCommittedResource(device, &memory, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_DEPTH_WRITE, &clear,
                                              &IID_ID3D12Resource, (void **)&depth), "a depth buffer of its own");
    clear_and_check(depth, "a depth buffer of its own");
    ID3D12Resource_Release(depth);

    /* its pool of render targets */
    ID3D12Heap *heap;
    const D3D12_HEAP_DESC heap_desc = {.SizeInBytes = UINT64_C(64) << 20, .Properties = memory, .Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT,
                                       .Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_RT_DS_TEXTURES};
    need(ID3D12Device_CreateHeap(device, &heap_desc, &IID_ID3D12Heap, (void **)&heap), "CreateHeap");
    need(ID3D12Device_CreatePlacedResource(device, heap, 0, &desc, D3D12_RESOURCE_STATE_DEPTH_WRITE, &clear, &IID_ID3D12Resource, (void **)&depth),
         "a depth buffer in a heap");
    clear_and_check(depth, "a depth buffer in a heap");
    ID3D12Resource_Release(depth);
    ID3D12Heap_Release(heap);
    if (!arch.UMA || arch.CacheCoherentUMA) need(E_FAIL, "UMA without CacheCoherentUMA");
    ID3D12CommandQueue_Release(queue);
    ID3D12Device_Release(device);
    puts("vkd3d-depth-buffer: PASS");
    return 0;
}
