// Console d3d12_xs.dll: COM vtables, proxy objects, a trap for every slot not implemented, and the bridge for Win64 struct returns. Built on the
// public D3D12 C ABI in gfx.h / gfx_d3d12.h.
#ifndef XNATIVE_GFX_D3D12_XS_H
#define XNATIVE_GFX_D3D12_XS_H

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include "gfx.h"

#ifdef __cplusplus
extern "C" {
#endif

// Console extension descriptors.

typedef struct {
  UINT Type;
  INT  Priority;
  UINT Flags;
  UINT NodeMask;
  UINT EngineIndex;
  UINT HardwarePriority;
} D3D12XBOX_COMMAND_QUEUE_DESC;

typedef struct {
  UINT  Type;
  UINT  Flags;
  UINT  NodeMask;
  void *pCommandAllocator;
  void *pInitialState;
} D3D12XBOX_COMMAND_LIST_DESC;

typedef struct {
  const char *iface;
  uint32_t    slot;
  uint32_t    byte_offset;
  int         triggered;
} GfxXsTrapInfo;

typedef void (*GfxXsTrapFn)(void *ctx, const GfxXsTrapInfo *info);

enum {
  GFX_XS_DEVICE_SLOTS   = 134,
  GFX_XS_QUEUE_SLOTS    = 36,
  GFX_XS_CMDLIST_SLOTS  = 140,
  GFX_XS_ALLOC_SLOTS    = 10,
  GFX_XS_FENCE_SLOTS    = 13,
  GFX_XS_RESOURCE_SLOTS = 15,
  GFX_XS_DHEAP_SLOTS    = 11
};

#define XS_M(ret, name, ...)  ret (*name)(void *This, __VA_ARGS__);
#define XS_M0(ret, name)      ret (*name)(void *This);
#define XS_TRAP_SLOT(n)       HRESULT (*_reserved_##n)(void *This);

#define VT_XS_UNKNOWN \
  XS_M(HRESULT, QueryInterface, REFIID, void **) \
  XS_M0(ULONG, AddRef) \
  XS_M0(ULONG, Release)

#define VT_XS_OBJECT \
  VT_XS_UNKNOWN \
  XS_M(HRESULT, GetPrivateData, REFIID, UINT *, void *) \
  XS_M(HRESULT, SetPrivateData, REFIID, UINT, const void *) \
  XS_M(HRESULT, SetPrivateDataInterface, REFIID, const void *) \
  XS_M(HRESULT, SetName, const WCHAR *)

#define VT_XS_CHILD \
  VT_XS_OBJECT \
  XS_M(HRESULT, GetDevice, REFIID, void **)

// Console ID3D12Device / ID3D12DeviceX vtable (134 slots, +0x000..+0x428)
typedef struct ID3D12DeviceXsVtbl {
  VT_XS_OBJECT                                                                                      // 0..6
  XS_M0(UINT, GetNodeCount)                                                                         // 7 (+0x038)
  XS_M(HRESULT, CreateCommandQueue, const D3D12_COMMAND_QUEUE_DESC *, REFIID, void **)              // 8 (+0x040)
  XS_M(HRESULT, CreateCommandAllocator, UINT, REFIID, void **)                                      // 9 (+0x048)
  XS_M(HRESULT, CreateGraphicsPipelineState, const D3D12_GRAPHICS_PIPELINE_STATE_DESC *, REFIID, void **) // 10 (+0x050)
  XS_M(HRESULT, CreateComputePipelineState, const D3D12_COMPUTE_PIPELINE_STATE_DESC *, REFIID, void **)   // 11 (+0x058)
  XS_M(HRESULT, CreateCommandList, UINT, UINT, void *, void *, REFIID, void **)                     // 12 (+0x060)
  XS_M(HRESULT, CheckFeatureSupport, UINT, void *, UINT)                                            // 13 (+0x068)
  XS_M(HRESULT, CreateDescriptorHeap, const D3D12_DESCRIPTOR_HEAP_DESC *, REFIID, void **)          // 14 (+0x070)
  XS_M(UINT, GetDescriptorHandleIncrementSize, UINT)                                                // 15 (+0x078)
  XS_M(HRESULT, CreateRootSignature, UINT, const void *, SIZE_T, REFIID, void **)                   // 16 (+0x080)
  XS_M(void, CreateConstantBufferView, const D3D12_CONSTANT_BUFFER_VIEW_DESC *, D3D12_CPU_DESCRIPTOR_HANDLE) // 17 (+0x088)
  XS_M(void, CreateShaderResourceView, void *, const D3D12_SHADER_RESOURCE_VIEW_DESC *, D3D12_CPU_DESCRIPTOR_HANDLE) // 18 (+0x090)
  XS_M(void, CreateUnorderedAccessView, void *, void *, const D3D12_UNORDERED_ACCESS_VIEW_DESC *, D3D12_CPU_DESCRIPTOR_HANDLE) // 19 (+0x098)
  XS_M(void, CreateRenderTargetView, void *, const D3D12_RENDER_TARGET_VIEW_DESC *, D3D12_CPU_DESCRIPTOR_HANDLE) // 20 (+0x0a0)
  XS_M(void, CreateDepthStencilView, void *, const D3D12_DEPTH_STENCIL_VIEW_DESC *, D3D12_CPU_DESCRIPTOR_HANDLE) // 21 (+0x0a8)
  XS_M(void, CreateSampler, const D3D12_SAMPLER_DESC *, D3D12_CPU_DESCRIPTOR_HANDLE)                // 22 (+0x0b0)
  XS_M(void, CopyDescriptors, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE *, const UINT *, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE *, const UINT *, UINT) // 23 (+0x0b8)
  XS_M(void, CopyDescriptorsSimple, UINT, D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_CPU_DESCRIPTOR_HANDLE, UINT) // 24 (+0x0c0)
  // Console C-style sret ABI: RCX = &ret, RDX = This (swapped against the Windows MSVC C++ member ABI)
  D3D12_RESOURCE_ALLOCATION_INFO *(*GetResourceAllocationInfo)(
      D3D12_RESOURCE_ALLOCATION_INFO *ret, void *This, UINT visibleMask, UINT numResourceDescs,
      const D3D12_RESOURCE_DESC *pResourceDescs);                                                   // 25 (+0x0c8)
  D3D12_HEAP_PROPERTIES *(*GetCustomHeapProperties)(
      D3D12_HEAP_PROPERTIES *ret, void *This, UINT nodeMask, UINT heapType);                        // 26 (+0x0d0)
  XS_M(HRESULT, CreateCommittedResource, const D3D12_HEAP_PROPERTIES *, UINT, const D3D12_RESOURCE_DESC *, UINT, const D3D12_CLEAR_VALUE *, REFIID, void **) // 27 (+0x0d8)
  XS_M(HRESULT, CreateHeap, const D3D12_HEAP_DESC *, REFIID, void **)                               // 28 (+0x0e0)
  XS_M(HRESULT, CreatePlacedResource, void *, UINT64, const D3D12_RESOURCE_DESC *, UINT, const D3D12_CLEAR_VALUE *, REFIID, void **) // 29 (+0x0e8)
  XS_M(HRESULT, CreateReservedResource, const D3D12_RESOURCE_DESC *, UINT, const D3D12_CLEAR_VALUE *, REFIID, void **) // 30 (+0x0f0)
  XS_M(HRESULT, CreateSharedHandle, void *, const void *, DWORD, const WCHAR *, HANDLE *)           // 31 (+0x0f8)
  XS_M(HRESULT, OpenSharedHandle, HANDLE, REFIID, void **)                                          // 32 (+0x100)
  XS_M(HRESULT, OpenSharedHandleByName, const WCHAR *, DWORD, HANDLE *)                             // 33 (+0x108)
  XS_M(HRESULT, MakeResident, UINT, void *const *)                                                  // 34 (+0x110)
  XS_M(HRESULT, Evict, UINT, void *const *)                                                         // 35 (+0x118)
  XS_M(HRESULT, CreateFence, UINT64, UINT, REFIID, void **)                                         // 36 (+0x120)
  XS_M0(HRESULT, GetDeviceRemovedReason)                                                            // 37 (+0x128)
  XS_M(void, GetCopyableFootprints, const D3D12_RESOURCE_DESC *, UINT, UINT, UINT64, D3D12_PLACED_SUBRESOURCE_FOOTPRINT *, UINT *, UINT64 *, UINT64 *) // 38 (+0x130)
  XS_M(HRESULT, CreateQueryHeap, const void *, REFIID, void **)                                     // 39 (+0x138)
  XS_M(HRESULT, SetStablePowerState, D3D12_BOOL)                                                    // 40 (+0x140)
  XS_M(HRESULT, CreateCommandSignature, const D3D12_COMMAND_SIGNATURE_DESC *, void *, REFIID, void **) // 41 (+0x148)
  XS_M(void, GetResourceTiling, void *, UINT *, void *, void *, UINT *, UINT, void *)               // 42 (+0x150)
  XS_M(LUID *, GetAdapterLuid, LUID *)                                                              // 43 (+0x158)
  XS_TRAP_SLOT(44) XS_TRAP_SLOT(45) XS_TRAP_SLOT(46) XS_TRAP_SLOT(47)                               // 44..47
  XS_M(HRESULT, CreateCommandQueueX, const D3D12XBOX_COMMAND_QUEUE_DESC *, REFIID, void **)         // 48 (+0x180)
  XS_TRAP_SLOT(49) XS_TRAP_SLOT(50) XS_TRAP_SLOT(51) XS_TRAP_SLOT(52) XS_TRAP_SLOT(53) XS_TRAP_SLOT(54) // 49..54
  XS_M(HRESULT, CreatePipelineStateX_Graphics1, const D3D12_GRAPHICS_PIPELINE_STATE_DESC *, REFIID, void **) // 55 (+0x1b8)
  XS_TRAP_SLOT(56)                                                                                  // 56
  XS_M(HRESULT, CreatePipelineStateX_Graphics2, const D3D12_GRAPHICS_PIPELINE_STATE_DESC *, REFIID, void **) // 57 (+0x1c8)
  XS_TRAP_SLOT(58) XS_TRAP_SLOT(59) XS_TRAP_SLOT(60) XS_TRAP_SLOT(61)                               // 58..61
  XS_M(HRESULT, CreateComputePipelineStateX, const D3D12_COMPUTE_PIPELINE_STATE_DESC *, UINT, REFIID, void **) // 62 (+0x1f0)
  XS_TRAP_SLOT(63) XS_TRAP_SLOT(64) XS_TRAP_SLOT(65) XS_TRAP_SLOT(66)                               // 63..66
  XS_M(HRESULT, CreatePipelineState_Stream, const D3D12_PIPELINE_STATE_STREAM_DESC *, REFIID, void **) // 67 (+0x218, SHIFT +20)
  XS_TRAP_SLOT(68) XS_TRAP_SLOT(69) XS_TRAP_SLOT(70) XS_TRAP_SLOT(71) XS_TRAP_SLOT(72)              // 68..72
  XS_M(HRESULT, CreateCommandListX, const D3D12XBOX_COMMAND_LIST_DESC *, REFIID, void **)           // 73 (+0x248, SHIFT +61)
  XS_TRAP_SLOT(74) XS_TRAP_SLOT(75) XS_TRAP_SLOT(76) XS_TRAP_SLOT(77) XS_TRAP_SLOT(78) XS_TRAP_SLOT(79) // 74..79
  XS_TRAP_SLOT(80) XS_TRAP_SLOT(81) XS_TRAP_SLOT(82) XS_TRAP_SLOT(83) XS_TRAP_SLOT(84) XS_TRAP_SLOT(85) // 80..85
  XS_M(HRESULT, CreatePipelineStateX_MeshOrRT, const D3D12_PIPELINE_STATE_STREAM_DESC *, REFIID, void **) // 86 (+0x2b0)
  XS_TRAP_SLOT(87) XS_TRAP_SLOT(88) XS_TRAP_SLOT(89) XS_TRAP_SLOT(90) XS_TRAP_SLOT(91)              // 87..91
  XS_TRAP_SLOT(92) XS_TRAP_SLOT(93) XS_TRAP_SLOT(94) XS_TRAP_SLOT(95) XS_TRAP_SLOT(96)              // 92..96
  XS_TRAP_SLOT(97) XS_TRAP_SLOT(98) XS_TRAP_SLOT(99) XS_TRAP_SLOT(100)                              // 97..100
  XS_M(HRESULT, CreateStateObject, const void *, REFIID, void **)                                   // 101 (+0x328)
  XS_TRAP_SLOT(102) XS_TRAP_SLOT(103) XS_TRAP_SLOT(104) XS_TRAP_SLOT(105) XS_TRAP_SLOT(106)         // 102..106
  XS_TRAP_SLOT(107) XS_TRAP_SLOT(108) XS_TRAP_SLOT(109) XS_TRAP_SLOT(110) XS_TRAP_SLOT(111)         // 107..111
  XS_TRAP_SLOT(112) XS_TRAP_SLOT(113) XS_TRAP_SLOT(114) XS_TRAP_SLOT(115) XS_TRAP_SLOT(116)         // 112..116
  XS_TRAP_SLOT(117) XS_TRAP_SLOT(118) XS_TRAP_SLOT(119) XS_TRAP_SLOT(120) XS_TRAP_SLOT(121)         // 117..121
  XS_TRAP_SLOT(122) XS_TRAP_SLOT(123) XS_TRAP_SLOT(124) XS_TRAP_SLOT(125) XS_TRAP_SLOT(126)         // 122..126
  XS_TRAP_SLOT(127) XS_TRAP_SLOT(128) XS_TRAP_SLOT(129) XS_TRAP_SLOT(130) XS_TRAP_SLOT(131)         // 127..131
  XS_TRAP_SLOT(132)                                                                                 // 132
  XS_M(HRESULT, CreatePlacedResourceX, D3D12_GPU_VIRTUAL_ADDRESS, const D3D12_RESOURCE_DESC *, UINT, const D3D12_CLEAR_VALUE *, REFIID, void **) // 133 (+0x428)
} ID3D12DeviceXsVtbl;

// Console ID3D12CommandQueue / ID3D12CommandQueueX vtable (36 slots, +0x000..+0x118)
typedef struct ID3D12CommandQueueXsVtbl {
  VT_XS_CHILD                                                                                       // 0..7
  XS_M(void, UpdateTileMappings, void *, UINT, const void *, const void *, void *, UINT, const UINT *, const UINT *, const UINT *, UINT) // 8 (+0x040)
  XS_M(void, CopyTileMappings, void *, const void *, void *, const void *, const void *, UINT)      // 9 (+0x048)
  XS_M(void, ExecuteCommandLists, UINT, void *const *)                                              // 10 (+0x050)
  XS_M(void, SetMarker, UINT, const void *, UINT)                                                   // 11 (+0x058)
  XS_M(void, BeginEvent, UINT, const void *, UINT)                                                  // 12 (+0x060)
  XS_M0(void, EndEvent)                                                                             // 13 (+0x068)
  XS_TRAP_SLOT(14) XS_TRAP_SLOT(15)                                                                 // 14..15 (+2 console shift)
  XS_M(HRESULT, Signal, void *, UINT64)                                                             // 16 (+0x080, SHIFT +2)
  XS_M(HRESULT, Wait, void *, UINT64)                                                               // 17 (+0x088, SHIFT +2)
  XS_M(HRESULT, GetTimestampFrequency, UINT64 *)                                                    // 18 (+0x090, SHIFT +2)
  XS_M(HRESULT, GetClockCalibration, UINT64 *, UINT64 *)                                            // 19 (+0x098, SHIFT +2)
  XS_M(D3D12_COMMAND_QUEUE_DESC *, GetDesc, D3D12_COMMAND_QUEUE_DESC *)                             // 20 (+0x0a0, SHIFT +2)
  XS_TRAP_SLOT(21) XS_TRAP_SLOT(22)                                                                 // 21..22
  XS_M(HRESULT, SuspendX, UINT)                                                                     // 23 (+0x0b8, SuspendX / FlushX)
  XS_M0(HRESULT, ResumeX)                                                                           // 24 (+0x0c0, ResumeX / WaitIdleX)
  XS_TRAP_SLOT(25) XS_TRAP_SLOT(26) XS_TRAP_SLOT(27) XS_TRAP_SLOT(28)                               // 25..28
  XS_TRAP_SLOT(29) XS_TRAP_SLOT(30) XS_TRAP_SLOT(31)                                                // 29..31
  XS_M(HRESULT, PresentX, UINT, const void *, const void *)                                         // 32 (+0x100)
  XS_TRAP_SLOT(33) XS_TRAP_SLOT(34)                                                                 // 33..34
  XS_M(void, ExecuteCommandListsX, UINT, void *const *, UINT64, UINT)                               // 35 (+0x118, 5 args incl. This)
} ID3D12CommandQueueXsVtbl;

// Console ID3D12GraphicsCommandList / List1 / List6 / ListX vtable (140 slots, +0x000..+0x458)
typedef struct ID3D12GraphicsCommandListXsVtbl {
  VT_XS_CHILD                                                                                       // 0..7
  XS_M0(UINT, GetType)                                                                              // 8 (+0x040)
  XS_M0(HRESULT, Close)                                                                             // 9 (+0x048)
  XS_M(HRESULT, Reset, void *, void *)                                                              // 10 (+0x050)
  XS_M(void, ClearState, void *)                                                                    // 11 (+0x058)
  XS_M(void, DrawInstanced, UINT, UINT, UINT, UINT)                                                 // 12 (+0x060)
  XS_M(void, DrawIndexedInstanced, UINT, UINT, UINT, INT, UINT)                                     // 13 (+0x068)
  XS_M(void, Dispatch, UINT, UINT, UINT)                                                            // 14 (+0x070)
  XS_M(void, CopyBufferRegion, void *, UINT64, void *, UINT64, UINT64)                              // 15 (+0x078)
  XS_M(void, CopyTextureRegion, const D3D12_TEXTURE_COPY_LOCATION *, UINT, UINT, UINT, const D3D12_TEXTURE_COPY_LOCATION *, const D3D12_BOX *) // 16 (+0x080)
  XS_M(void, CopyResource, void *, void *)                                                          // 17 (+0x088)
  XS_M(void, CopyTiles, void *, const void *, const void *, void *, UINT64, UINT)                   // 18 (+0x090)
  XS_M(void, ResolveSubresource, void *, UINT, void *, UINT, UINT)                                  // 19 (+0x098)
  XS_M(void, IASetPrimitiveTopology, UINT)                                                          // 20 (+0x0a0)
  XS_M(void, RSSetViewports, UINT, const D3D12_VIEWPORT *)                                          // 21 (+0x0a8)
  XS_M(void, RSSetScissorRects, UINT, const D3D12_RECT *)                                           // 22 (+0x0b0)
  XS_M(void, OMSetBlendFactor, const FLOAT *)                                                       // 23 (+0x0b8)
  XS_M(void, OMSetStencilRef, UINT)                                                                 // 24 (+0x0c0)
  XS_M(void, SetPipelineState, void *)                                                              // 25 (+0x0c8)
  XS_M(void, ResourceBarrier, UINT, const D3D12_RESOURCE_BARRIER *)                                 // 26 (+0x0d0)
  XS_M(void, ExecuteBundle, void *)                                                                 // 27 (+0x0d8)
  // Moved up from Windows slots 52..55 (-24 slots):
  XS_M(void, BeginQuery, void *, UINT, UINT)                                                        // 28 (+0x0e0, SHIFT -24)
  XS_M(void, EndQuery, void *, UINT, UINT)                                                          // 29 (+0x0e8, SHIFT -24)
  XS_M(void, ResolveQueryData, void *, UINT, UINT, UINT, void *, UINT64)                            // 30 (+0x0f0, SHIFT -24)
  XS_M(void, SetPredication, void *, UINT64, UINT)                                                  // 31 (+0x0f8, SHIFT -24)
  // Shifted +4 slots from Windows 28..51:
  XS_M(void, SetDescriptorHeaps, UINT, void *const *)                                               // 32 (+0x100, SHIFT +4)
  XS_M(void, SetComputeRootSignature, void *)                                                       // 33 (+0x108, SHIFT +4)
  XS_M(void, SetGraphicsRootSignature, void *)                                                      // 34 (+0x110, SHIFT +4)
  XS_M(void, SetComputeRootDescriptorTable, UINT, D3D12_GPU_DESCRIPTOR_HANDLE)                      // 35 (+0x118, SHIFT +4)
  XS_M(void, SetGraphicsRootDescriptorTable, UINT, D3D12_GPU_DESCRIPTOR_HANDLE)                     // 36 (+0x120, SHIFT +4)
  XS_M(void, SetComputeRoot32BitConstant, UINT, UINT, UINT)                                         // 37 (+0x128, SHIFT +4)
  XS_M(void, SetGraphicsRoot32BitConstant, UINT, UINT, UINT)                                        // 38 (+0x130, SHIFT +4)
  XS_M(void, SetComputeRoot32BitConstants, UINT, UINT, const void *, UINT)                          // 39 (+0x138, SHIFT +4)
  XS_M(void, SetGraphicsRoot32BitConstants, UINT, UINT, const void *, UINT)                         // 40 (+0x140, SHIFT +4)
  XS_M(void, SetComputeRootConstantBufferView, UINT, UINT64)                                        // 41 (+0x148, SHIFT +4)
  XS_M(void, SetGraphicsRootConstantBufferView, UINT, UINT64)                                       // 42 (+0x150, SHIFT +4)
  XS_M(void, SetComputeRootShaderResourceView, UINT, UINT64)                                        // 43 (+0x158, SHIFT +4)
  XS_M(void, SetGraphicsRootShaderResourceView, UINT, UINT64)                                       // 44 (+0x160, SHIFT +4)
  XS_M(void, SetComputeRootUnorderedAccessView, UINT, UINT64)                                       // 45 (+0x168, SHIFT +4)
  XS_M(void, SetGraphicsRootUnorderedAccessView, UINT, UINT64)                                      // 46 (+0x170, SHIFT +4)
  XS_M(void, IASetIndexBuffer, const D3D12_INDEX_BUFFER_VIEW *)                                     // 47 (+0x178, SHIFT +4)
  XS_M(void, IASetVertexBuffers, UINT, UINT, const D3D12_VERTEX_BUFFER_VIEW *)                      // 48 (+0x180, SHIFT +4)
  XS_M(void, SOSetTargets, UINT, UINT, const void *)                                                // 49 (+0x188, SHIFT +4)
  XS_M(void, OMSetRenderTargets, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE *, D3D12_BOOL, const D3D12_CPU_DESCRIPTOR_HANDLE *) // 50 (+0x190, SHIFT +4)
  XS_M(void, ClearDepthStencilView, D3D12_CPU_DESCRIPTOR_HANDLE, UINT, FLOAT, uint8_t, UINT, const D3D12_RECT *) // 51 (+0x198, SHIFT +4)
  XS_M(void, ClearRenderTargetView, D3D12_CPU_DESCRIPTOR_HANDLE, const FLOAT *, UINT, const D3D12_RECT *) // 52 (+0x1a0, SHIFT +4)
  XS_M(void, ClearUnorderedAccessViewUint, D3D12_GPU_DESCRIPTOR_HANDLE, D3D12_CPU_DESCRIPTOR_HANDLE, void *, const UINT *, UINT, const D3D12_RECT *) // 53 (+0x1a8, SHIFT +4)
  XS_M(void, ClearUnorderedAccessViewFloat, D3D12_GPU_DESCRIPTOR_HANDLE, D3D12_CPU_DESCRIPTOR_HANDLE, void *, const FLOAT *, UINT, const D3D12_RECT *) // 54 (+0x1b0, SHIFT +4)
  XS_M(void, DiscardResource, void *, const void *)                                                 // 55 (+0x1b8, SHIFT +4)
  XS_M(void, SetMarker, UINT, const void *, UINT)                                                   // 56 (+0x1c0)
  XS_M(void, BeginEvent, UINT, const void *, UINT)                                                  // 57 (+0x1c8)
  XS_M0(void, EndEvent)                                                                             // 58 (+0x1d0)
  XS_TRAP_SLOT(59) XS_TRAP_SLOT(60)                                                                 // 59..60 (+2 console marker shift)
  XS_M(void, ExecuteIndirect, void *, UINT, void *, UINT64, void *, UINT64)                         // 61 (+0x1e8, SHIFT +2)
  XS_TRAP_SLOT(62) XS_TRAP_SLOT(63) XS_TRAP_SLOT(64) XS_TRAP_SLOT(65)                               // 62..65
  XS_TRAP_SLOT(66) XS_TRAP_SLOT(67) XS_TRAP_SLOT(68) XS_TRAP_SLOT(69)                               // 66..69
  XS_M(void, OMSetDepthBounds, FLOAT, FLOAT)                                                        // 70 (+0x230, SHIFT +8)
  XS_M(void, WriteLabelX, UINT64, UINT64, UINT)                                                     // 71 (+0x238)
  XS_M(void, WriteTimestampX, void *, UINT)                                                         // 72 (+0x240, WriteTimestampX / QueryX)
  XS_M(void, WaitLabelX, UINT64, UINT64, UINT64, UINT)                                              // 73 (+0x248)
  XS_TRAP_SLOT(74) XS_TRAP_SLOT(75) XS_TRAP_SLOT(76) XS_TRAP_SLOT(77) XS_TRAP_SLOT(78) XS_TRAP_SLOT(79) // 74..79
  XS_M(void, DispatchX, UINT, UINT, UINT, UINT)                                                     // 80 (+0x280, 4 args incl. flags)
  XS_TRAP_SLOT(81) XS_TRAP_SLOT(82) XS_TRAP_SLOT(83) XS_TRAP_SLOT(84) XS_TRAP_SLOT(85)              // 81..85
  XS_TRAP_SLOT(86) XS_TRAP_SLOT(87) XS_TRAP_SLOT(88) XS_TRAP_SLOT(89)                               // 86..89
  XS_M(void, WriteEventX, UINT, UINT64, UINT64)                                                     // 90 (+0x2d0)
  XS_TRAP_SLOT(91)  XS_TRAP_SLOT(92)  XS_TRAP_SLOT(93)  XS_TRAP_SLOT(94)  XS_TRAP_SLOT(95)          // 91..95
  XS_TRAP_SLOT(96)  XS_TRAP_SLOT(97)  XS_TRAP_SLOT(98)  XS_TRAP_SLOT(99)                            // 96..99
  XS_M(void, DispatchMeshX, UINT, UINT64, UINT64, UINT64)                                           // 100 (+0x320, CONSOLE_ONLY)
  XS_TRAP_SLOT(101) XS_TRAP_SLOT(102) XS_TRAP_SLOT(103) XS_TRAP_SLOT(104) XS_TRAP_SLOT(105)         // 101..105
  XS_TRAP_SLOT(106) XS_TRAP_SLOT(107) XS_TRAP_SLOT(108) XS_TRAP_SLOT(109) XS_TRAP_SLOT(110)         // 106..110
  XS_TRAP_SLOT(111) XS_TRAP_SLOT(112) XS_TRAP_SLOT(113) XS_TRAP_SLOT(114) XS_TRAP_SLOT(115)         // 111..115
  XS_TRAP_SLOT(116) XS_TRAP_SLOT(117) XS_TRAP_SLOT(118) XS_TRAP_SLOT(119) XS_TRAP_SLOT(120)         // 116..120
  XS_TRAP_SLOT(121) XS_TRAP_SLOT(122) XS_TRAP_SLOT(123) XS_TRAP_SLOT(124) XS_TRAP_SLOT(125)         // 121..125
  XS_TRAP_SLOT(126) XS_TRAP_SLOT(127) XS_TRAP_SLOT(128)                                             // 126..128
  XS_M(void, DispatchMesh, UINT, UINT, UINT)                                                        // 129 (+0x408, SHIFT +50)
  XS_TRAP_SLOT(130) XS_TRAP_SLOT(131) XS_TRAP_SLOT(132) XS_TRAP_SLOT(133) XS_TRAP_SLOT(134)         // 130..134
  XS_TRAP_SLOT(135) XS_TRAP_SLOT(136) XS_TRAP_SLOT(137) XS_TRAP_SLOT(138)                           // 135..138
  XS_M(HRESULT, ResetX, void *, void *, UINT)                                                       // 139 (+0x458, SHIFT +129)
} ID3D12GraphicsCommandListXsVtbl;

// Console ID3D12CommandAllocator / AllocatorX vtable (10 slots, +0x000..+0x048)
typedef struct ID3D12CommandAllocatorXsVtbl {
  VT_XS_CHILD                                                                                       // 0..7
  XS_M0(HRESULT, Reset)                                                                             // 8 (+0x040)
  XS_M(HRESULT, SetCallbackX, void *, void *)                                                       // 9 (+0x048)
} ID3D12CommandAllocatorXsVtbl;

// Console ID3D12Fence / FenceX vtable (13 slots, +0x000..+0x060)
typedef struct ID3D12FenceXsVtbl {
  VT_XS_CHILD                                                                                       // 0..7
  XS_M0(UINT64, GetCompletedValue)                                                                  // 8 (+0x040)
  XS_M(HRESULT, SetEventOnCompletion, UINT64, HANDLE)                                               // 9 (+0x048)
  XS_M(HRESULT, Signal, UINT64)                                                                     // 10 (+0x050)
  XS_TRAP_SLOT(11)                                                                                  // 11 (+0x058)
  XS_M0(uint64_t *, GetCpuAddressX)                                                                 // 12 (+0x060)
} ID3D12FenceXsVtbl;

// Console ID3D12Resource vtable (15 slots, +0x000..+0x070)
typedef struct ID3D12ResourceXsVtbl {
  VT_XS_CHILD                                                                                       // 0..7
  XS_M(HRESULT, Map, UINT, const D3D12_RANGE *, void **)                                            // 8 (+0x040)
  XS_M(void, Unmap, UINT, const D3D12_RANGE *)                                                      // 9 (+0x048)
  XS_M(D3D12_RESOURCE_DESC *, GetDesc, D3D12_RESOURCE_DESC *)                                       // 10 (+0x050)
  XS_M0(UINT64, GetGPUVirtualAddress)                                                               // 11 (+0x058)
  XS_M(HRESULT, WriteToSubresource, UINT, const D3D12_BOX *, const void *, UINT, UINT)              // 12 (+0x060)
  XS_M(HRESULT, ReadFromSubresource, void *, UINT, UINT, UINT, const D3D12_BOX *)                   // 13 (+0x068)
  XS_M(HRESULT, GetHeapProperties, D3D12_HEAP_PROPERTIES *, UINT *)                                 // 14 (+0x070)
} ID3D12ResourceXsVtbl;

// Console ID3D12DescriptorHeap vtable (11 slots, +0x000..+0x050)
typedef struct ID3D12DescriptorHeapXsVtbl {
  VT_XS_CHILD                                                                                       // 0..7
  XS_M(D3D12_DESCRIPTOR_HEAP_DESC *, GetDesc, D3D12_DESCRIPTOR_HEAP_DESC *)                         // 8 (+0x040)
  // Console ABI: 8-byte descriptor handles are returned in RAX, without a hidden return pointer in RDX.
  XS_M0(D3D12_CPU_DESCRIPTOR_HANDLE, GetCPUDescriptorHandleForHeapStart)                            // 9 (+0x048)
  XS_M0(D3D12_GPU_DESCRIPTOR_HANDLE, GetGPUDescriptorHandleForHeapStart)                            // 10 (+0x050)
} ID3D12DescriptorHeapXsVtbl;

#undef XS_M
#undef XS_M0
#undef XS_TRAP_SLOT

// Checks of the slots the game calls.
#define GFX_XS_SLOT(T, m, i) _Static_assert(offsetof(T, m) == (size_t)(i) * sizeof(void *), #T "." #m " != slot " #i)

// ID3D12Object + ID3D12Device + ID3D12DeviceX
GFX_XS_SLOT(ID3D12DeviceXsVtbl, QueryInterface, 0);
GFX_XS_SLOT(ID3D12DeviceXsVtbl, Release, 2);
GFX_XS_SLOT(ID3D12DeviceXsVtbl, SetName, 6);
GFX_XS_SLOT(ID3D12DeviceXsVtbl, CreateCommandQueue, 8);
GFX_XS_SLOT(ID3D12DeviceXsVtbl, CreateCommandAllocator, 9);
GFX_XS_SLOT(ID3D12DeviceXsVtbl, CreateDescriptorHeap, 14);
GFX_XS_SLOT(ID3D12DeviceXsVtbl, GetDescriptorHandleIncrementSize, 15);
GFX_XS_SLOT(ID3D12DeviceXsVtbl, CreateRootSignature, 16);
GFX_XS_SLOT(ID3D12DeviceXsVtbl, CreateConstantBufferView, 17);
GFX_XS_SLOT(ID3D12DeviceXsVtbl, CreateShaderResourceView, 18);
GFX_XS_SLOT(ID3D12DeviceXsVtbl, CreateUnorderedAccessView, 19);
GFX_XS_SLOT(ID3D12DeviceXsVtbl, CreateRenderTargetView, 20);
GFX_XS_SLOT(ID3D12DeviceXsVtbl, CreateDepthStencilView, 21);
GFX_XS_SLOT(ID3D12DeviceXsVtbl, CopyDescriptorsSimple, 24);
GFX_XS_SLOT(ID3D12DeviceXsVtbl, GetResourceAllocationInfo, 25);
GFX_XS_SLOT(ID3D12DeviceXsVtbl, GetCustomHeapProperties, 26);
GFX_XS_SLOT(ID3D12DeviceXsVtbl, CreateCommittedResource, 27);
GFX_XS_SLOT(ID3D12DeviceXsVtbl, CreateFence, 36);
GFX_XS_SLOT(ID3D12DeviceXsVtbl, CreateQueryHeap, 39);
GFX_XS_SLOT(ID3D12DeviceXsVtbl, CreateCommandSignature, 41);
GFX_XS_SLOT(ID3D12DeviceXsVtbl, CreateCommandQueueX, 48);
GFX_XS_SLOT(ID3D12DeviceXsVtbl, CreatePipelineStateX_Graphics1, 55);
GFX_XS_SLOT(ID3D12DeviceXsVtbl, CreatePipelineStateX_Graphics2, 57);
GFX_XS_SLOT(ID3D12DeviceXsVtbl, CreateComputePipelineStateX, 62);
GFX_XS_SLOT(ID3D12DeviceXsVtbl, CreatePipelineState_Stream, 67);
GFX_XS_SLOT(ID3D12DeviceXsVtbl, CreateCommandListX, 73);
GFX_XS_SLOT(ID3D12DeviceXsVtbl, CreatePipelineStateX_MeshOrRT, 86);
GFX_XS_SLOT(ID3D12DeviceXsVtbl, CreateStateObject, 101);
GFX_XS_SLOT(ID3D12DeviceXsVtbl, CreatePlacedResourceX, 133);

// ID3D12CommandQueue + ID3D12CommandQueueX
GFX_XS_SLOT(ID3D12CommandQueueXsVtbl, Release, 2);
GFX_XS_SLOT(ID3D12CommandQueueXsVtbl, Signal, 16);
GFX_XS_SLOT(ID3D12CommandQueueXsVtbl, GetTimestampFrequency, 18);
GFX_XS_SLOT(ID3D12CommandQueueXsVtbl, SuspendX, 23);
GFX_XS_SLOT(ID3D12CommandQueueXsVtbl, ResumeX, 24);
GFX_XS_SLOT(ID3D12CommandQueueXsVtbl, PresentX, 32);
GFX_XS_SLOT(ID3D12CommandQueueXsVtbl, ExecuteCommandListsX, 35);

// ID3D12GraphicsCommandList + List1 + List6 + ListX
GFX_XS_SLOT(ID3D12GraphicsCommandListXsVtbl, Close, 9);
GFX_XS_SLOT(ID3D12GraphicsCommandListXsVtbl, DrawInstanced, 12);
GFX_XS_SLOT(ID3D12GraphicsCommandListXsVtbl, DrawIndexedInstanced, 13);
GFX_XS_SLOT(ID3D12GraphicsCommandListXsVtbl, Dispatch, 14);
GFX_XS_SLOT(ID3D12GraphicsCommandListXsVtbl, CopyBufferRegion, 15);
GFX_XS_SLOT(ID3D12GraphicsCommandListXsVtbl, IASetPrimitiveTopology, 20);
GFX_XS_SLOT(ID3D12GraphicsCommandListXsVtbl, RSSetViewports, 21);
GFX_XS_SLOT(ID3D12GraphicsCommandListXsVtbl, RSSetScissorRects, 22);
GFX_XS_SLOT(ID3D12GraphicsCommandListXsVtbl, OMSetBlendFactor, 23);
GFX_XS_SLOT(ID3D12GraphicsCommandListXsVtbl, OMSetStencilRef, 24);
GFX_XS_SLOT(ID3D12GraphicsCommandListXsVtbl, SetPipelineState, 25);
GFX_XS_SLOT(ID3D12GraphicsCommandListXsVtbl, ResourceBarrier, 26);
GFX_XS_SLOT(ID3D12GraphicsCommandListXsVtbl, BeginQuery, 28);
GFX_XS_SLOT(ID3D12GraphicsCommandListXsVtbl, EndQuery, 29);
GFX_XS_SLOT(ID3D12GraphicsCommandListXsVtbl, ResolveQueryData, 30);
GFX_XS_SLOT(ID3D12GraphicsCommandListXsVtbl, SetPredication, 31);
GFX_XS_SLOT(ID3D12GraphicsCommandListXsVtbl, SetDescriptorHeaps, 32);
GFX_XS_SLOT(ID3D12GraphicsCommandListXsVtbl, SetComputeRootSignature, 33);
GFX_XS_SLOT(ID3D12GraphicsCommandListXsVtbl, SetGraphicsRootSignature, 34);
GFX_XS_SLOT(ID3D12GraphicsCommandListXsVtbl, SetComputeRootDescriptorTable, 35);
GFX_XS_SLOT(ID3D12GraphicsCommandListXsVtbl, SetGraphicsRootDescriptorTable, 36);
GFX_XS_SLOT(ID3D12GraphicsCommandListXsVtbl, SetComputeRoot32BitConstant, 37);
GFX_XS_SLOT(ID3D12GraphicsCommandListXsVtbl, SetComputeRoot32BitConstants, 39);
GFX_XS_SLOT(ID3D12GraphicsCommandListXsVtbl, SetGraphicsRoot32BitConstants, 40);
GFX_XS_SLOT(ID3D12GraphicsCommandListXsVtbl, SetComputeRootShaderResourceView, 43);
GFX_XS_SLOT(ID3D12GraphicsCommandListXsVtbl, SetGraphicsRootShaderResourceView, 44);
GFX_XS_SLOT(ID3D12GraphicsCommandListXsVtbl, SetComputeRootUnorderedAccessView, 45);
GFX_XS_SLOT(ID3D12GraphicsCommandListXsVtbl, SetGraphicsRootUnorderedAccessView, 46);
GFX_XS_SLOT(ID3D12GraphicsCommandListXsVtbl, IASetIndexBuffer, 47);
GFX_XS_SLOT(ID3D12GraphicsCommandListXsVtbl, IASetVertexBuffers, 48);
GFX_XS_SLOT(ID3D12GraphicsCommandListXsVtbl, OMSetRenderTargets, 50);
GFX_XS_SLOT(ID3D12GraphicsCommandListXsVtbl, ClearDepthStencilView, 51);
GFX_XS_SLOT(ID3D12GraphicsCommandListXsVtbl, ClearRenderTargetView, 52);
GFX_XS_SLOT(ID3D12GraphicsCommandListXsVtbl, ExecuteIndirect, 61);
GFX_XS_SLOT(ID3D12GraphicsCommandListXsVtbl, OMSetDepthBounds, 70);
GFX_XS_SLOT(ID3D12GraphicsCommandListXsVtbl, WriteLabelX, 71);
GFX_XS_SLOT(ID3D12GraphicsCommandListXsVtbl, WriteTimestampX, 72);
GFX_XS_SLOT(ID3D12GraphicsCommandListXsVtbl, WaitLabelX, 73);
GFX_XS_SLOT(ID3D12GraphicsCommandListXsVtbl, DispatchX, 80);
GFX_XS_SLOT(ID3D12GraphicsCommandListXsVtbl, WriteEventX, 90);
GFX_XS_SLOT(ID3D12GraphicsCommandListXsVtbl, DispatchMeshX, 100);
GFX_XS_SLOT(ID3D12GraphicsCommandListXsVtbl, DispatchMesh, 129);
GFX_XS_SLOT(ID3D12GraphicsCommandListXsVtbl, ResetX, 139);

// CommandAllocator, Fence, Resource, DescriptorHeap
GFX_XS_SLOT(ID3D12CommandAllocatorXsVtbl, Reset, 8);
GFX_XS_SLOT(ID3D12CommandAllocatorXsVtbl, SetCallbackX, 9);
GFX_XS_SLOT(ID3D12FenceXsVtbl, GetCompletedValue, 8);
GFX_XS_SLOT(ID3D12FenceXsVtbl, GetCpuAddressX, 12);
GFX_XS_SLOT(ID3D12ResourceXsVtbl, Map, 8);
GFX_XS_SLOT(ID3D12ResourceXsVtbl, Unmap, 9);
GFX_XS_SLOT(ID3D12DescriptorHeapXsVtbl, GetCPUDescriptorHandleForHeapStart, 9);
GFX_XS_SLOT(ID3D12DescriptorHeapXsVtbl, GetGPUDescriptorHandleForHeapStart, 10);

_Static_assert(sizeof(ID3D12DeviceXsVtbl)              == GFX_XS_DEVICE_SLOTS   * sizeof(void *), "DeviceXsVtbl size");
_Static_assert(sizeof(ID3D12CommandQueueXsVtbl)        == GFX_XS_QUEUE_SLOTS    * sizeof(void *), "QueueXsVtbl size");
_Static_assert(sizeof(ID3D12GraphicsCommandListXsVtbl) == GFX_XS_CMDLIST_SLOTS  * sizeof(void *), "CmdListXsVtbl size");
_Static_assert(sizeof(ID3D12CommandAllocatorXsVtbl)    == GFX_XS_ALLOC_SLOTS    * sizeof(void *), "AllocXsVtbl size");
_Static_assert(sizeof(ID3D12FenceXsVtbl)               == GFX_XS_FENCE_SLOTS    * sizeof(void *), "FenceXsVtbl size");
_Static_assert(sizeof(ID3D12ResourceXsVtbl)            == GFX_XS_RESOURCE_SLOTS * sizeof(void *), "ResourceXsVtbl size");
_Static_assert(sizeof(ID3D12DescriptorHeapXsVtbl)      == GFX_XS_DHEAP_SLOTS    * sizeof(void *), "DescHeapXsVtbl size");

// Proxy objects. The game's inlined D3D12 code reads the switches at fixed offsets.

#define GFX_XS_MAGIC 0x5853434Fu /* 'XSCO' */

typedef enum {
  GFX_XS_KIND_DEVICE = 1,
  GFX_XS_KIND_QUEUE,
  GFX_XS_KIND_ALLOC,
  GFX_XS_KIND_LIST,
  GFX_XS_KIND_FENCE,
  GFX_XS_KIND_RESOURCE,
  GFX_XS_KIND_DHEAP
} GfxXsKind;

typedef struct GfxXsBase {
  const void *v;       // +0x00
  uint32_t    magic;   // +0x08
  uint32_t    kind;    // +0x0c
  void       *inner;   // +0x10
} GfxXsBase;

typedef struct GfxXsDevice {
  const ID3D12DeviceXsVtbl *v;      // +0x00
  uint32_t                  magic;  // +0x08
  uint32_t                  kind;   // +0x0c
  ID3D12Device2            *inner;  // +0x10
  // Byte [dev + 0x18] == 1 turns the inlined CBV descriptor path off and forces vtable +0x88.
  uint8_t                   disable_inline_cbv; // +0x18
  uint8_t                   pad_[7];
  _Atomic uint32_t          refs;
  GfxXsTrapFn               trap_fn;
  void                     *trap_ctx;
  GfxXsTrapInfo             last_trap;
  uint32_t                  trap_count;
  uint32_t                  console_calls;
  uint64_t                  last_present_token;
  uint64_t                  last_execx_token;
  uint32_t                  last_execx_flags;
  uint32_t                  last_dispatchx_flags;
  uint32_t                  last_resetx_flags;
  uint32_t                  suspended;
} GfxXsDevice;

typedef struct GfxXsCommandList {
  const ID3D12GraphicsCommandListXsVtbl *v;      // +0x00
  uint32_t                               magic;  // +0x08
  uint32_t                               kind;   // +0x0c
  ID3D12GraphicsCommandList6            *inner;  // +0x10
  // [list + 0x18] = [list + 0x28] = [list + 0x30] = 0 turn the inlined PM4 paths off.
  uint64_t                               pm4_cur;            // +0x18 (0)
  uint64_t                               pm4_reserved;       // +0x20 (0)
  uint64_t                               pm4_dispatch_limit; // +0x28 (0)
  uint64_t                               pm4_limit;          // +0x30 (0)
  GfxXsDevice                           *dev;                // +0x38
  _Atomic uint32_t                       refs;
  uint32_t                               last_resetx_flags;
  uint32_t                               last_dispatchx_flags;
  uint64_t                               last_label_va;
  uint64_t                               last_label_val;
  uint32_t                               label_writes;
  uint32_t                               label_waits;
  uint32_t                               event_writes;
  uint32_t                               timestamp_writes;
  struct { uint64_t va, val, mask; uint32_t cmp; uint8_t after_list; } pending_waits[16];
  uint32_t                               npending_waits;
} GfxXsCommandList;

typedef struct GfxXsQueue {
  const ID3D12CommandQueueXsVtbl *v;
  uint32_t                        magic;
  uint32_t                        kind;
  ID3D12CommandQueue             *inner;
  GfxXsDevice                    *dev;
  _Atomic uint32_t                refs;
  uint32_t                        present_count;
  uint32_t                        execx_count;
} GfxXsQueue;

typedef struct GfxXsAllocator {
  const ID3D12CommandAllocatorXsVtbl *v;
  uint32_t                            magic;
  uint32_t                            kind;
  ID3D12CommandAllocator             *inner;
  GfxXsDevice                        *dev;
  _Atomic uint32_t                    refs;
  void                               *callback;
  void                               *callback_ctx;
} GfxXsAllocator;

typedef struct GfxXsFence {
  const ID3D12FenceXsVtbl *v;
  uint32_t                 magic;
  uint32_t                 kind;
  ID3D12Fence             *inner;
  GfxXsDevice             *dev;
  _Atomic uint32_t         refs;
  uint64_t                 cpu_value; // Backing cell exposed by ID3D12FenceX::GetCpuAddressX (+0x60)
} GfxXsFence;

typedef struct GfxXsResource {
  const ID3D12ResourceXsVtbl *v;
  uint32_t                    magic;
  uint32_t                    kind;
  ID3D12Resource             *inner;
  GfxXsDevice                *dev;
  _Atomic uint32_t            refs;
  D3D12_GPU_VIRTUAL_ADDRESS   placed_va;
} GfxXsResource;

typedef struct GfxXsDescHeap {
  const ID3D12DescriptorHeapXsVtbl *v;
  uint32_t                          magic;
  uint32_t                          kind;
  ID3D12DescriptorHeap             *inner;
  GfxXsDevice                      *dev;
  _Atomic uint32_t                  refs;
} GfxXsDescHeap;

// The offsets the game's inlined code reads.
_Static_assert(offsetof(GfxXsDevice, disable_inline_cbv) == 0x18, "Device +0x18 inline CBV kill switch");
_Static_assert(offsetof(GfxXsCommandList, pm4_cur) == 0x18, "CmdList +0x18 inline PM4 kill switch");
_Static_assert(offsetof(GfxXsCommandList, pm4_dispatch_limit) == 0x28, "CmdList +0x28 inline DispatchX kill switch");
_Static_assert(offsetof(GfxXsCommandList, pm4_limit) == 0x30, "CmdList +0x30 inline PM4 limit kill switch");

// Wrap an existing ID3D12Device2 in a console d3d12_xs.dll proxy device. Adds a reference to `inner` (caller keeps its own reference). Sets [dev +
// 0x18] = 1.
HRESULT gfxXsWrapDevice(ID3D12Device2 *inner, GfxXsDevice **out);

// Install an optional callback invoked whenever an unimplemented console vtable slot traps.
void gfxXsSetTrapHandler(GfxXsDevice *dev, GfxXsTrapFn fn, void *ctx);

// Unwrap a console proxy to its underlying COM pointer (or NULL if invalid/wrong kind).
void *gfxXsUnwrap(const void *proxy, GfxXsKind kind);

// Create a console descriptor heap backed by a title-allocated guest VA (e.g. from __XMemAllocationHooks__).
HRESULT gfxXsCreateDescHeapAtVa(GfxXsDevice *dev, const D3D12_DESCRIPTOR_HEAP_DESC *desc,
                                uint64_t external_va, REFIID riid, void **out);

// Extract the underlying ExecHandle texture and dimensions/format of a GfxXsResource (0 if buffer/invalid).
ExecHandle gfxXsResourceTex(const void *xs_res, uint32_t *out_w, uint32_t *out_h, uint32_t *out_dxgi_fmt);
struct XnRa;
struct XnRa *gfxXsDeviceRa(const void *xs_dev);
uint64_t gfxXsResourceRaId(const void *xs_res);
void gfxXsResourceRevive(const void *xs_res);
void gfxXsListProbeSrvs(const void *xs_list, const char *tag);
HRESULT gfxXsBlitUpscale(const void *xs_list, const void *xs_src, uint32_t sw, uint32_t sh,
                         const void *xs_dst, uint32_t dw, uint32_t dh);
HRESULT gfxXsScale(const void *xs_list, const GfxScale *p);

// Called by the stub of every slot that is not implemented.
HRESULT gfxXsTrap(void *This, const char *iface, uint32_t slot, uint32_t byte_offset);

#ifdef __cplusplus
}
#endif

#endif
