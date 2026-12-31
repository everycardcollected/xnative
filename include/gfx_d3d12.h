// Direct3D 12 COM ABI as plain C vtables, written from the public d3d12 method order and struct layouts only. Enums are carried as fixed-width
// integers (same ABI). Aggregate returns use the explicit-return-pointer form, which is what the Microsoft x64 C++ ABI does for member functions
// returning structs.
#ifndef GFX_D3D12_H
#define GFX_D3D12_H
#include <stddef.h>
#include <stdint.h>
#include "xnative_com_base.h"

typedef int32_t D3D12_BOOL;
#define DXGI_ERROR_NOT_FOUND ((HRESULT)0x887A0002u)
#define DXGI_ERROR_MORE_DATA ((HRESULT)0x887A0003u)

extern const GUID IID_IUnknown, IID_ID3D12Object, IID_ID3D12DeviceChild, IID_ID3D12Pageable,
  IID_ID3D12RootSignature, IID_ID3D12Heap, IID_ID3D12Resource, IID_ID3D12CommandAllocator, IID_ID3D12Fence,
  IID_ID3D12PipelineState, IID_ID3D12DescriptorHeap, IID_ID3D12CommandSignature, IID_ID3D12CommandList,
  IID_ID3D12GraphicsCommandList, IID_ID3D12GraphicsCommandList1, IID_ID3D12GraphicsCommandList2,
  IID_ID3D12GraphicsCommandList3, IID_ID3D12GraphicsCommandList4, IID_ID3D12GraphicsCommandList5,
  IID_ID3D12GraphicsCommandList6, IID_ID3D12CommandQueue, IID_ID3D12Device, IID_ID3D12Device1, IID_ID3D12Device2;

enum { DXGI_FORMAT_UNKNOWN = 0, DXGI_FORMAT_R32G32B32A32_FLOAT = 2,
  DXGI_FORMAT_D32_FLOAT_S8X24_UINT = 20,
  DXGI_FORMAT_X32_TYPELESS_G8X24_UINT = 22,
  DXGI_FORMAT_R8G8B8A8_UNORM = 28, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB = 29,
  DXGI_FORMAT_R32_TYPELESS = 39, DXGI_FORMAT_D32_FLOAT = 40,
  DXGI_FORMAT_R32_UINT = 42, DXGI_FORMAT_R16_UINT = 57, DXGI_FORMAT_R8_TYPELESS = 60 };
enum { D3D12_COMMAND_LIST_TYPE_DIRECT, D3D12_COMMAND_LIST_TYPE_COMPUTE = 2, D3D12_COMMAND_LIST_TYPE_COPY };
enum { D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, D3D12_DESCRIPTOR_HEAP_TYPE_DSV };
enum { D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE = 1 };
enum { D3D12_HEAP_TYPE_DEFAULT = 1, D3D12_HEAP_TYPE_UPLOAD, D3D12_HEAP_TYPE_READBACK, D3D12_HEAP_TYPE_CUSTOM };
enum { D3D12_RESOURCE_DIMENSION_BUFFER = 1, D3D12_RESOURCE_DIMENSION_TEXTURE1D, D3D12_RESOURCE_DIMENSION_TEXTURE2D, D3D12_RESOURCE_DIMENSION_TEXTURE3D };
enum { D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET = 1, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL = 2,
  D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS = 4, D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE = 8 };
enum { D3D12_RESOURCE_STATE_COMMON = 0, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER = 1, D3D12_RESOURCE_STATE_INDEX_BUFFER = 2,
  D3D12_RESOURCE_STATE_RENDER_TARGET = 4, D3D12_RESOURCE_STATE_UNORDERED_ACCESS = 8, D3D12_RESOURCE_STATE_DEPTH_WRITE = 0x10,
  D3D12_RESOURCE_STATE_DEPTH_READ = 0x20, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE = 0x40,
  D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE = 0x80, D3D12_RESOURCE_STATE_STREAM_OUT = 0x100,
  D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT = 0x200, D3D12_RESOURCE_STATE_COPY_DEST = 0x400, D3D12_RESOURCE_STATE_COPY_SOURCE = 0x800,
  D3D12_RESOURCE_STATE_RESOLVE_DEST = 0x1000, D3D12_RESOURCE_STATE_RESOLVE_SOURCE = 0x2000 };
enum { D3D12_SRV_DIMENSION_BUFFER = 1, D3D12_SRV_DIMENSION_TEXTURE2D = 4 };
enum { D3D12_UAV_DIMENSION_BUFFER = 1, D3D12_UAV_DIMENSION_TEXTURE2D = 4, D3D12_UAV_DIMENSION_TEXTURE2DARRAY };
enum { D3D12_RTV_DIMENSION_TEXTURE1D = 2, D3D12_RTV_DIMENSION_TEXTURE1DARRAY, D3D12_RTV_DIMENSION_TEXTURE2D,
  D3D12_RTV_DIMENSION_TEXTURE2DARRAY, D3D12_RTV_DIMENSION_TEXTURE2DMS, D3D12_RTV_DIMENSION_TEXTURE2DMSARRAY, D3D12_RTV_DIMENSION_TEXTURE3D };
enum { D3D12_DSV_DIMENSION_TEXTURE1D = 1, D3D12_DSV_DIMENSION_TEXTURE1DARRAY, D3D12_DSV_DIMENSION_TEXTURE2D,
  D3D12_DSV_DIMENSION_TEXTURE2DARRAY, D3D12_DSV_DIMENSION_TEXTURE2DMS, D3D12_DSV_DIMENSION_TEXTURE2DMSARRAY };
enum { D3D12_BUFFER_SRV_FLAG_RAW = 1, D3D12_BUFFER_UAV_FLAG_RAW = 1 };
enum { D3D12_CLEAR_FLAG_DEPTH = 1 };
enum { D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE, D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS, D3D12_ROOT_PARAMETER_TYPE_CBV,
  D3D12_ROOT_PARAMETER_TYPE_SRV, D3D12_ROOT_PARAMETER_TYPE_UAV };
enum { D3D12_DESCRIPTOR_RANGE_TYPE_SRV, D3D12_DESCRIPTOR_RANGE_TYPE_UAV, D3D12_DESCRIPTOR_RANGE_TYPE_CBV, D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER };
enum { D3D12_RESOURCE_BARRIER_TYPE_TRANSITION, D3D12_RESOURCE_BARRIER_TYPE_ALIASING, D3D12_RESOURCE_BARRIER_TYPE_UAV };
enum { D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY = 1, D3D12_RESOURCE_BARRIER_FLAG_END_ONLY = 2 };
enum { D3D12_BARRIER_TYPE_GLOBAL = 0, D3D12_BARRIER_TYPE_TEXTURE = 1 };
enum {
  D3D12_BARRIER_SYNC_NONE = 0x0u,
  D3D12_BARRIER_SYNC_ALL = 0x1u,
  D3D12_BARRIER_SYNC_DRAW = 0x2u,
  D3D12_BARRIER_SYNC_INDEX_INPUT = 0x4u,
  D3D12_BARRIER_SYNC_VERTEX_SHADING = 0x8u,
  D3D12_BARRIER_SYNC_PIXEL_SHADING = 0x10u,
  D3D12_BARRIER_SYNC_DEPTH_STENCIL = 0x20u,
  D3D12_BARRIER_SYNC_RENDER_TARGET = 0x40u,
  D3D12_BARRIER_SYNC_COMPUTE_SHADING = 0x80u,
  D3D12_BARRIER_SYNC_RAYTRACING = 0x100u,
  D3D12_BARRIER_SYNC_COPY = 0x200u,
  D3D12_BARRIER_SYNC_RESOLVE = 0x400u,
  D3D12_BARRIER_SYNC_EXECUTE_INDIRECT = 0x800u,
  D3D12_BARRIER_SYNC_ALL_SHADING = 0x1000u,
  D3D12_BARRIER_SYNC_NON_PIXEL_SHADING = 0x2000u,
  D3D12_BARRIER_SYNC_EMIT_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO = 0x4000u,
  D3D12_BARRIER_SYNC_CLEAR_UNORDERED_ACCESS_VIEW = 0x8000u,
  D3D12_BARRIER_SYNC_BUILD_RAYTRACING_ACCELERATION_STRUCTURE = 0x800000u,
  D3D12_BARRIER_SYNC_COPY_RAYTRACING_ACCELERATION_STRUCTURE = 0x1000000u
};
#define D3D12_BARRIER_SYNC_SPLIT 0x80000000u
enum {
  D3D12_BARRIER_ACCESS_COMMON = 0x0u,
  D3D12_BARRIER_ACCESS_VERTEX_BUFFER = 0x1u,
  D3D12_BARRIER_ACCESS_CONSTANT_BUFFER = 0x2u,
  D3D12_BARRIER_ACCESS_INDEX_BUFFER = 0x4u,
  D3D12_BARRIER_ACCESS_RENDER_TARGET = 0x8u,
  D3D12_BARRIER_ACCESS_UNORDERED_ACCESS = 0x10u,
  D3D12_BARRIER_ACCESS_DEPTH_STENCIL_WRITE = 0x20u,
  D3D12_BARRIER_ACCESS_DEPTH_STENCIL_READ = 0x40u,
  D3D12_BARRIER_ACCESS_SHADER_RESOURCE = 0x80u,
  D3D12_BARRIER_ACCESS_STREAM_OUTPUT = 0x100u,
  D3D12_BARRIER_ACCESS_INDIRECT_ARGUMENT = 0x200u,
  D3D12_BARRIER_ACCESS_COPY_DEST = 0x400u,
  D3D12_BARRIER_ACCESS_COPY_SOURCE = 0x800u,
  D3D12_BARRIER_ACCESS_RESOLVE_DEST = 0x1000u,
  D3D12_BARRIER_ACCESS_RESOLVE_SOURCE = 0x2000u
};
#define D3D12_BARRIER_ACCESS_NO_ACCESS 0x80000000u
#define D3D12_BARRIER_LAYOUT_UNDEFINED 0xffffffffu
// console gen9 D3D12_BARRIER_LAYOUT (queue-specific layouts have distinct values).
enum {
  D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS = 3u,
  D3D12_BARRIER_LAYOUT_SHADER_RESOURCE = 6u,
  D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_UNORDERED_ACCESS = 20u,
  D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_SHADER_RESOURCE = 21u,
  D3D12_BARRIER_LAYOUT_COMPUTE_QUEUE_UNORDERED_ACCESS = 26u,
  D3D12_BARRIER_LAYOUT_COMPUTE_QUEUE_SHADER_RESOURCE = 27u
};
enum { D3D12_TEXTURE_BARRIER_FLAG_DISCARD = 1u };
enum { D3D12_INDIRECT_ARGUMENT_TYPE_DRAW, D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED, D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH,
  D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH = 10 };
enum { D3D12_PSO_ROOT_SIGNATURE, D3D12_PSO_VS, D3D12_PSO_PS, D3D12_PSO_DS, D3D12_PSO_HS, D3D12_PSO_GS, D3D12_PSO_CS,
  D3D12_PSO_STREAM_OUTPUT, D3D12_PSO_BLEND, D3D12_PSO_SAMPLE_MASK, D3D12_PSO_RASTERIZER, D3D12_PSO_DEPTH_STENCIL,
  D3D12_PSO_INPUT_LAYOUT, D3D12_PSO_IB_STRIP_CUT_VALUE, D3D12_PSO_PRIMITIVE_TOPOLOGY, D3D12_PSO_RENDER_TARGET_FORMATS,
  D3D12_PSO_DEPTH_STENCIL_FORMAT, D3D12_PSO_SAMPLE_DESC, D3D12_PSO_NODE_MASK, D3D12_PSO_CACHED_PSO, D3D12_PSO_FLAGS,
  D3D12_PSO_DEPTH_STENCIL1, D3D12_PSO_AS = 24, D3D12_PSO_MS = 25 };
enum { D3D12_FEATURE_ARCHITECTURE = 1, D3D12_FEATURE_GPU_VIRTUAL_ADDRESS_SUPPORT = 6, D3D12_FEATURE_SHADER_MODEL = 7, D3D12_FEATURE_ROOT_SIGNATURE = 12 };
#define D3D12_REQ_SUBRESOURCE_ALL 0xffffffffu
#define D3D12_APPEND_ALIGNED_ELEMENT 0xffffffffu
#define D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING 0x1688u

typedef struct { SIZE_T ptr; } D3D12_CPU_DESCRIPTOR_HANDLE;
typedef struct { UINT64 ptr; } D3D12_GPU_DESCRIPTOR_HANDLE;
typedef UINT64 D3D12_GPU_VIRTUAL_ADDRESS;
typedef struct { INT left, top, right, bottom; } D3D12_RECT;
typedef struct { UINT left, top, front, right, bottom, back; } D3D12_BOX;
typedef struct { FLOAT TopLeftX, TopLeftY, Width, Height, MinDepth, MaxDepth; } D3D12_VIEWPORT;
typedef struct { UINT Count, Quality; } DXGI_SAMPLE_DESC;
typedef struct { DWORD LowPart; INT HighPart; } LUID;
typedef struct { SIZE_T Begin, End; } D3D12_RANGE;
typedef struct { UINT Type; INT Priority; UINT Flags, NodeMask; } D3D12_COMMAND_QUEUE_DESC;
typedef struct { UINT Type, NumDescriptors, Flags, NodeMask; } D3D12_DESCRIPTOR_HEAP_DESC;
typedef struct { UINT Type, CPUPageProperty, MemoryPoolPreference, CreationNodeMask, VisibleNodeMask; } D3D12_HEAP_PROPERTIES;
typedef struct { UINT64 SizeInBytes; D3D12_HEAP_PROPERTIES Properties; UINT64 Alignment; UINT Flags; } D3D12_HEAP_DESC;
typedef struct { UINT Dimension; UINT64 Alignment, Width; UINT Height; uint16_t DepthOrArraySize, MipLevels; UINT Format;
  DXGI_SAMPLE_DESC SampleDesc; UINT Layout, Flags; } D3D12_RESOURCE_DESC;
typedef struct { UINT64 SizeInBytes, Alignment; } D3D12_RESOURCE_ALLOCATION_INFO;
typedef struct { UINT Format; union { FLOAT Color[4]; struct { FLOAT Depth; uint8_t Stencil; } DepthStencil; }; } D3D12_CLEAR_VALUE;
typedef struct { const void *pShaderBytecode; SIZE_T BytecodeLength; } D3D12_SHADER_BYTECODE;
typedef struct { const void *pSODeclaration; UINT NumEntries; const UINT *pBufferStrides; UINT NumStrides, RasterizedStream; } D3D12_STREAM_OUTPUT_DESC;
typedef struct { D3D12_BOOL BlendEnable, LogicOpEnable; UINT SrcBlend, DestBlend, BlendOp, SrcBlendAlpha, DestBlendAlpha, BlendOpAlpha, LogicOp;
  uint8_t RenderTargetWriteMask; } D3D12_RENDER_TARGET_BLEND_DESC;
typedef struct { D3D12_BOOL AlphaToCoverageEnable, IndependentBlendEnable; D3D12_RENDER_TARGET_BLEND_DESC RenderTarget[8]; } D3D12_BLEND_DESC;
typedef struct { UINT FillMode, CullMode; D3D12_BOOL FrontCounterClockwise; INT DepthBias; FLOAT DepthBiasClamp, SlopeScaledDepthBias;
  D3D12_BOOL DepthClipEnable, MultisampleEnable, AntialiasedLineEnable; UINT ForcedSampleCount, ConservativeRaster; } D3D12_RASTERIZER_DESC;
typedef struct { UINT StencilFailOp, StencilDepthFailOp, StencilPassOp, StencilFunc; } D3D12_DEPTH_STENCILOP_DESC;
typedef struct { D3D12_BOOL DepthEnable; UINT DepthWriteMask, DepthFunc; D3D12_BOOL StencilEnable; uint8_t StencilReadMask, StencilWriteMask;
  D3D12_DEPTH_STENCILOP_DESC FrontFace, BackFace; } D3D12_DEPTH_STENCIL_DESC;
typedef struct { D3D12_DEPTH_STENCIL_DESC d; D3D12_BOOL DepthBoundsTestEnable; } D3D12_DEPTH_STENCIL_DESC1;
typedef struct { const char *SemanticName; UINT SemanticIndex, Format, InputSlot, AlignedByteOffset, InputSlotClass, InstanceDataStepRate; } D3D12_INPUT_ELEMENT_DESC;
typedef struct { const D3D12_INPUT_ELEMENT_DESC *pInputElementDescs; UINT NumElements; } D3D12_INPUT_LAYOUT_DESC;
typedef struct { const void *pCachedBlob; SIZE_T CachedBlobSizeInBytes; } D3D12_CACHED_PIPELINE_STATE;
typedef struct { UINT RTFormats[8], NumRenderTargets; } D3D12_RT_FORMAT_ARRAY;
typedef struct { void *pRootSignature; D3D12_SHADER_BYTECODE VS, PS, DS, HS, GS; D3D12_STREAM_OUTPUT_DESC StreamOutput;
  D3D12_BLEND_DESC BlendState; UINT SampleMask; D3D12_RASTERIZER_DESC RasterizerState; D3D12_DEPTH_STENCIL_DESC DepthStencilState;
  D3D12_INPUT_LAYOUT_DESC InputLayout; UINT IBStripCutValue, PrimitiveTopologyType, NumRenderTargets, RTVFormats[8], DSVFormat;
  DXGI_SAMPLE_DESC SampleDesc; UINT NodeMask; D3D12_CACHED_PIPELINE_STATE CachedPSO; UINT Flags; } D3D12_GRAPHICS_PIPELINE_STATE_DESC;
typedef struct { void *pRootSignature; D3D12_SHADER_BYTECODE CS; UINT NodeMask; D3D12_CACHED_PIPELINE_STATE CachedPSO; UINT Flags; } D3D12_COMPUTE_PIPELINE_STATE_DESC;
typedef struct { SIZE_T SizeInBytes; void *pPipelineStateSubobjectStream; } D3D12_PIPELINE_STATE_STREAM_DESC;
typedef struct { D3D12_GPU_VIRTUAL_ADDRESS BufferLocation; UINT SizeInBytes; } D3D12_CONSTANT_BUFFER_VIEW_DESC;
typedef struct { UINT Format, ViewDimension, Shader4ComponentMapping; union {
  struct { UINT64 FirstElement; UINT NumElements, StructureByteStride, Flags; } Buffer;
  struct { UINT MostDetailedMip, MipLevels; FLOAT ResourceMinLODClamp; } Texture1D;
  struct { UINT MostDetailedMip, MipLevels, FirstArraySlice, ArraySize; FLOAT ResourceMinLODClamp; } Texture1DArray;
  struct { UINT MostDetailedMip, MipLevels, PlaneSlice; FLOAT ResourceMinLODClamp; } Texture2D;
  struct { UINT MostDetailedMip, MipLevels, FirstArraySlice, ArraySize, PlaneSlice; FLOAT ResourceMinLODClamp; } Texture2DArray;
  struct { UINT Unused; } Texture2DMS;
  struct { UINT FirstArraySlice, ArraySize; } Texture2DMSArray;
  struct { UINT MostDetailedMip, MipLevels; FLOAT ResourceMinLODClamp; } Texture3D;
  struct { UINT MostDetailedMip, MipLevels; FLOAT ResourceMinLODClamp; } TextureCube;
  struct { UINT MostDetailedMip, MipLevels, First2DArrayFace, NumCubes; FLOAT ResourceMinLODClamp; } TextureCubeArray;
}; } D3D12_SHADER_RESOURCE_VIEW_DESC;
typedef struct { UINT Format, ViewDimension; union {
  struct { UINT64 FirstElement; UINT NumElements, StructureByteStride; UINT64 CounterOffsetInBytes; UINT Flags; } Buffer;
  struct { UINT MipSlice; } Texture1D;
  struct { UINT MipSlice, FirstArraySlice, ArraySize; } Texture1DArray;
  struct { UINT MipSlice, PlaneSlice; } Texture2D;
  struct { UINT MipSlice, FirstArraySlice, ArraySize, PlaneSlice; } Texture2DArray;
  struct { UINT MipSlice, FirstWSlice, WSize; } Texture3D;
}; } D3D12_UNORDERED_ACCESS_VIEW_DESC;
typedef struct { UINT Format, ViewDimension; union {
  struct { UINT64 FirstElement; UINT NumElements; } Buffer;
  struct { UINT MipSlice; } Texture1D;
  struct { UINT MipSlice, FirstArraySlice, ArraySize; } Texture1DArray;
  struct { UINT MipSlice, PlaneSlice; } Texture2D;
  struct { UINT MipSlice, FirstArraySlice, ArraySize, PlaneSlice; } Texture2DArray;
  struct { UINT FirstArraySlice, ArraySize; } Texture2DMSArray;
  struct { UINT MipSlice, FirstWSlice, WSize; } Texture3D;
}; } D3D12_RENDER_TARGET_VIEW_DESC;
typedef struct { UINT Format, ViewDimension, Flags; union {
  struct { UINT MipSlice; } Texture1D;
  struct { UINT MipSlice, FirstArraySlice, ArraySize; } Texture1DArray;
  struct { UINT MipSlice; } Texture2D;
  struct { UINT MipSlice, FirstArraySlice, ArraySize; } Texture2DArray;
  struct { UINT FirstArraySlice, ArraySize; } Texture2DMSArray;
}; } D3D12_DEPTH_STENCIL_VIEW_DESC;
typedef struct { UINT Filter, AddressU, AddressV, AddressW; FLOAT MipLODBias; UINT MaxAnisotropy, ComparisonFunc; FLOAT BorderColor[4], MinLOD, MaxLOD; } D3D12_SAMPLER_DESC;
typedef struct { UINT Format, Width, Height, Depth, RowPitch; } D3D12_SUBRESOURCE_FOOTPRINT;
typedef struct { UINT64 Offset; D3D12_SUBRESOURCE_FOOTPRINT Footprint; } D3D12_PLACED_SUBRESOURCE_FOOTPRINT;
typedef struct { void *pResource; UINT Type; union { D3D12_PLACED_SUBRESOURCE_FOOTPRINT PlacedFootprint; UINT SubresourceIndex; }; } D3D12_TEXTURE_COPY_LOCATION;
typedef struct { UINT Type, Flags; union {
  struct { void *pResource; UINT Subresource, StateBefore, StateAfter; } Transition;
  struct { void *pResourceBefore, *pResourceAfter; } Aliasing;
  struct { void *pResource; } UAV;
}; } D3D12_RESOURCE_BARRIER;
typedef struct { UINT32 SyncBefore, SyncAfter, AccessBefore, AccessAfter; } D3D12_GLOBAL_BARRIER;
typedef struct { UINT32 IndexOrFirstMipLevel, NumMipLevels, FirstArraySlice, NumArraySlices, FirstPlane, NumPlanes; } D3D12_BARRIER_SUBRESOURCE_RANGE;
typedef struct {
  UINT32 SyncBefore, SyncAfter, AccessBefore, AccessAfter, LayoutBefore, LayoutAfter;
  void *pResource;
  D3D12_BARRIER_SUBRESOURCE_RANGE Subresources;
  UINT32 Flags;
} D3D12_TEXTURE_BARRIER;
typedef struct {
  UINT32 SyncBefore, SyncAfter, AccessBefore, AccessAfter;
  void *pResource;
  UINT64 Offset, Size;
} D3D12_BUFFER_BARRIER;
typedef struct {
  UINT32 Type, NumBarriers;
  union {
    const D3D12_GLOBAL_BARRIER  *pGlobalBarriers;
    const D3D12_TEXTURE_BARRIER *pTextureBarriers;
    const D3D12_BUFFER_BARRIER  *pBufferBarriers;
  };
} D3D12_BARRIER_GROUP;
typedef struct { D3D12_GPU_VIRTUAL_ADDRESS BufferLocation; UINT SizeInBytes, Format; } D3D12_INDEX_BUFFER_VIEW;
typedef struct { D3D12_GPU_VIRTUAL_ADDRESS BufferLocation; UINT SizeInBytes, StrideInBytes; } D3D12_VERTEX_BUFFER_VIEW;
typedef struct { UINT Type; union { struct { UINT Slot; } VertexBuffer; struct { UINT RootParameterIndex, DestOffsetIn32BitValues, Num32BitValuesToSet; } Constant;
  struct { UINT RootParameterIndex; } View; }; } D3D12_INDIRECT_ARGUMENT_DESC;
typedef struct { UINT ByteStride, NumArgumentDescs; const D3D12_INDIRECT_ARGUMENT_DESC *pArgumentDescs; UINT NodeMask; } D3D12_COMMAND_SIGNATURE_DESC;
typedef struct { UINT RangeType, NumDescriptors, BaseShaderRegister, RegisterSpace, OffsetInDescriptorsFromTableStart; } D3D12_DESCRIPTOR_RANGE;
typedef struct { UINT ParameterType; union {
  struct { UINT NumDescriptorRanges; const D3D12_DESCRIPTOR_RANGE *pDescriptorRanges; } DescriptorTable;
  struct { UINT ShaderRegister, RegisterSpace, Num32BitValues; } Constants;
  struct { UINT ShaderRegister, RegisterSpace; } Descriptor; }; UINT ShaderVisibility; } D3D12_ROOT_PARAMETER;
typedef struct { UINT Filter, AddressU, AddressV, AddressW; FLOAT MipLODBias; UINT MaxAnisotropy, ComparisonFunc, BorderColor; FLOAT MinLOD, MaxLOD;
  UINT ShaderRegister, RegisterSpace, ShaderVisibility; } D3D12_STATIC_SAMPLER_DESC;
typedef struct { UINT NumParameters; const D3D12_ROOT_PARAMETER *pParameters; UINT NumStaticSamplers; const D3D12_STATIC_SAMPLER_DESC *pStaticSamplers; UINT Flags; } D3D12_ROOT_SIGNATURE_DESC;

_Static_assert(sizeof(D3D12_RESOURCE_DESC) == 56, "RESOURCE_DESC");
_Static_assert(sizeof(D3D12_HEAP_DESC) == 48, "HEAP_DESC");
_Static_assert(sizeof(D3D12_GRAPHICS_PIPELINE_STATE_DESC) == 656, "GRAPHICS_PSO_DESC");
_Static_assert(sizeof(D3D12_COMPUTE_PIPELINE_STATE_DESC) == 56, "COMPUTE_PSO_DESC");
_Static_assert(sizeof(D3D12_BLEND_DESC) == 328, "BLEND_DESC");
_Static_assert(sizeof(D3D12_RASTERIZER_DESC) == 44, "RASTERIZER_DESC");
_Static_assert(sizeof(D3D12_DEPTH_STENCIL_DESC) == 52, "DEPTH_STENCIL_DESC");
_Static_assert(sizeof(D3D12_SHADER_RESOURCE_VIEW_DESC) == 40, "SRV_DESC");
_Static_assert(sizeof(D3D12_UNORDERED_ACCESS_VIEW_DESC) == 40, "UAV_DESC");
_Static_assert(sizeof(D3D12_RENDER_TARGET_VIEW_DESC) == 24, "RTV_DESC");
_Static_assert(sizeof(D3D12_DEPTH_STENCIL_VIEW_DESC) == 24, "DSV_DESC");
_Static_assert(sizeof(D3D12_SAMPLER_DESC) == 52, "SAMPLER_DESC");
_Static_assert(sizeof(D3D12_RESOURCE_BARRIER) == 32, "BARRIER");
_Static_assert(sizeof(D3D12_TEXTURE_COPY_LOCATION) == 48, "COPY_LOCATION");
_Static_assert(sizeof(D3D12_ROOT_PARAMETER) == 32, "ROOT_PARAMETER");
_Static_assert(sizeof(D3D12_STATIC_SAMPLER_DESC) == 52, "STATIC_SAMPLER");
_Static_assert(sizeof(D3D12_CONSTANT_BUFFER_VIEW_DESC) == 16, "CBV_DESC");
_Static_assert(sizeof(D3D12_INDIRECT_ARGUMENT_DESC) == 16, "INDIRECT_ARG");
_Static_assert(sizeof(D3D12_GLOBAL_BARRIER) == 16, "GLOBAL_BARRIER");
_Static_assert(sizeof(D3D12_BARRIER_SUBRESOURCE_RANGE) == 24, "BARRIER_SUBRESOURCE_RANGE");
_Static_assert(sizeof(D3D12_TEXTURE_BARRIER) == 64, "TEXTURE_BARRIER");
_Static_assert(sizeof(D3D12_BUFFER_BARRIER) == 40, "BUFFER_BARRIER");
_Static_assert(sizeof(D3D12_BARRIER_GROUP) == 16, "BARRIER_GROUP");

// `void *` this, so shared IUnknown/Object/DeviceChild slots need no casts
#define M(ret, name, ...) ret (*name)(void *This, ##__VA_ARGS__);
#define M0(ret, name) ret (*name)(void *This);
#define VT_UNKNOWN M(HRESULT, QueryInterface, REFIID, void **) M0(ULONG, AddRef) M0(ULONG, Release)
#define VT_OBJECT VT_UNKNOWN \
  M(HRESULT, GetPrivateData, REFIID, UINT *, void *) M(HRESULT, SetPrivateData, REFIID, UINT, const void *) \
  M(HRESULT, SetPrivateDataInterface, REFIID, const void *) M(HRESULT, SetName, const WCHAR *)
#define VT_CHILD VT_OBJECT M(HRESULT, GetDevice, REFIID, void **)

typedef struct { VT_UNKNOWN } IUnknownVtbl;
typedef struct { VT_CHILD } ID3D12DeviceChildVtbl;
typedef ID3D12DeviceChildVtbl ID3D12RootSignatureVtbl, ID3D12CommandSignatureVtbl;
typedef struct { VT_CHILD M(D3D12_HEAP_DESC *, GetDesc, D3D12_HEAP_DESC *) } ID3D12HeapVtbl;
typedef struct { VT_CHILD
  M(HRESULT, Map, UINT, const D3D12_RANGE *, void **) M(void, Unmap, UINT, const D3D12_RANGE *)
  M(D3D12_RESOURCE_DESC *, GetDesc, D3D12_RESOURCE_DESC *) M0(UINT64, GetGPUVirtualAddress)
  M(HRESULT, WriteToSubresource, UINT, const D3D12_BOX *, const void *, UINT, UINT)
  M(HRESULT, ReadFromSubresource, void *, UINT, UINT, UINT, const D3D12_BOX *)
  M(HRESULT, GetHeapProperties, D3D12_HEAP_PROPERTIES *, UINT *)
} ID3D12ResourceVtbl;
typedef struct { VT_CHILD M0(HRESULT, Reset) } ID3D12CommandAllocatorVtbl;
typedef struct { VT_CHILD M0(UINT64, GetCompletedValue) M(HRESULT, SetEventOnCompletion, UINT64, HANDLE) M(HRESULT, Signal, UINT64) } ID3D12FenceVtbl;
typedef struct { VT_CHILD M(HRESULT, GetCachedBlob, void **) } ID3D12PipelineStateVtbl;
typedef struct { VT_CHILD
  M(D3D12_DESCRIPTOR_HEAP_DESC *, GetDesc, D3D12_DESCRIPTOR_HEAP_DESC *)
  M(D3D12_CPU_DESCRIPTOR_HANDLE *, GetCPUDescriptorHandleForHeapStart, D3D12_CPU_DESCRIPTOR_HANDLE *)
  M(D3D12_GPU_DESCRIPTOR_HANDLE *, GetGPUDescriptorHandleForHeapStart, D3D12_GPU_DESCRIPTOR_HANDLE *)
} ID3D12DescriptorHeapVtbl;
typedef struct { VT_CHILD
  M(void, UpdateTileMappings, void *, UINT, const void *, const void *, void *, UINT, const UINT *, const UINT *, const UINT *, UINT)
  M(void, CopyTileMappings, void *, const void *, void *, const void *, const void *, UINT)
  M(void, ExecuteCommandLists, UINT, void *const *)
  M(void, SetMarker, UINT, const void *, UINT) M(void, BeginEvent, UINT, const void *, UINT) M0(void, EndEvent)
  M(HRESULT, Signal, void *, UINT64) M(HRESULT, Wait, void *, UINT64)
  M(HRESULT, GetTimestampFrequency, UINT64 *) M(HRESULT, GetClockCalibration, UINT64 *, UINT64 *)
  M(D3D12_COMMAND_QUEUE_DESC *, GetDesc, D3D12_COMMAND_QUEUE_DESC *)
} ID3D12CommandQueueVtbl;
typedef struct { VT_CHILD
  M0(UINT, GetType)
  M0(HRESULT, Close) M(HRESULT, Reset, void *, void *) M(void, ClearState, void *)
  M(void, DrawInstanced, UINT, UINT, UINT, UINT) M(void, DrawIndexedInstanced, UINT, UINT, UINT, INT, UINT) M(void, Dispatch, UINT, UINT, UINT)
  M(void, CopyBufferRegion, void *, UINT64, void *, UINT64, UINT64)
  M(void, CopyTextureRegion, const D3D12_TEXTURE_COPY_LOCATION *, UINT, UINT, UINT, const D3D12_TEXTURE_COPY_LOCATION *, const D3D12_BOX *)
  M(void, CopyResource, void *, void *) M(void, CopyTiles, void *, const void *, const void *, void *, UINT64, UINT)
  M(void, ResolveSubresource, void *, UINT, void *, UINT, UINT)
  M(void, IASetPrimitiveTopology, UINT) M(void, RSSetViewports, UINT, const D3D12_VIEWPORT *) M(void, RSSetScissorRects, UINT, const D3D12_RECT *)
  M(void, OMSetBlendFactor, const FLOAT *) M(void, OMSetStencilRef, UINT) M(void, SetPipelineState, void *)
  M(void, ResourceBarrier, UINT, const D3D12_RESOURCE_BARRIER *) M(void, ExecuteBundle, void *) M(void, SetDescriptorHeaps, UINT, void *const *)
  M(void, SetComputeRootSignature, void *) M(void, SetGraphicsRootSignature, void *)
  M(void, SetComputeRootDescriptorTable, UINT, D3D12_GPU_DESCRIPTOR_HANDLE) M(void, SetGraphicsRootDescriptorTable, UINT, D3D12_GPU_DESCRIPTOR_HANDLE)
  M(void, SetComputeRoot32BitConstant, UINT, UINT, UINT) M(void, SetGraphicsRoot32BitConstant, UINT, UINT, UINT)
  M(void, SetComputeRoot32BitConstants, UINT, UINT, const void *, UINT) M(void, SetGraphicsRoot32BitConstants, UINT, UINT, const void *, UINT)
  M(void, SetComputeRootConstantBufferView, UINT, UINT64) M(void, SetGraphicsRootConstantBufferView, UINT, UINT64)
  M(void, SetComputeRootShaderResourceView, UINT, UINT64) M(void, SetGraphicsRootShaderResourceView, UINT, UINT64)
  M(void, SetComputeRootUnorderedAccessView, UINT, UINT64) M(void, SetGraphicsRootUnorderedAccessView, UINT, UINT64)
  M(void, IASetIndexBuffer, const D3D12_INDEX_BUFFER_VIEW *) M(void, IASetVertexBuffers, UINT, UINT, const D3D12_VERTEX_BUFFER_VIEW *)
  M(void, SOSetTargets, UINT, UINT, const void *)
  M(void, OMSetRenderTargets, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE *, D3D12_BOOL, const D3D12_CPU_DESCRIPTOR_HANDLE *)
  M(void, ClearDepthStencilView, D3D12_CPU_DESCRIPTOR_HANDLE, UINT, FLOAT, uint8_t, UINT, const D3D12_RECT *)
  M(void, ClearRenderTargetView, D3D12_CPU_DESCRIPTOR_HANDLE, const FLOAT *, UINT, const D3D12_RECT *)
  M(void, ClearUnorderedAccessViewUint, D3D12_GPU_DESCRIPTOR_HANDLE, D3D12_CPU_DESCRIPTOR_HANDLE, void *, const UINT *, UINT, const D3D12_RECT *)
  M(void, ClearUnorderedAccessViewFloat, D3D12_GPU_DESCRIPTOR_HANDLE, D3D12_CPU_DESCRIPTOR_HANDLE, void *, const FLOAT *, UINT, const D3D12_RECT *)
  M(void, DiscardResource, void *, const void *) M(void, BeginQuery, void *, UINT, UINT) M(void, EndQuery, void *, UINT, UINT)
  M(void, ResolveQueryData, void *, UINT, UINT, UINT, void *, UINT64) M(void, SetPredication, void *, UINT64, UINT)
  M(void, SetMarker, UINT, const void *, UINT) M(void, BeginEvent, UINT, const void *, UINT) M0(void, EndEvent)
  M(void, ExecuteIndirect, void *, UINT, void *, UINT64, void *, UINT64)
  // ID3D12GraphicsCommandList1
  M(void, AtomicCopyBufferUINT, void *, UINT64, void *, UINT64, UINT, void *const *, const void *)
  M(void, AtomicCopyBufferUINT64, void *, UINT64, void *, UINT64, UINT, void *const *, const void *)
  M(void, OMSetDepthBounds, FLOAT, FLOAT) M(void, SetSamplePositions, UINT, UINT, void *)
  M(void, ResolveSubresourceRegion, void *, UINT, UINT, UINT, void *, UINT, void *, UINT, UINT) M(void, SetViewInstanceMask, UINT)
  M(void, WriteBufferImmediate, UINT, const void *, const void *)                 // 2
  M(void, SetProtectedResourceSession, void *)                                    // 3
  M(void, BeginRenderPass, UINT, const void *, const void *, UINT) M0(void, EndRenderPass)  // 4
  M(void, InitializeMetaCommand, void *, const void *, SIZE_T) M(void, ExecuteMetaCommand, void *, const void *, SIZE_T)
  M(void, BuildRaytracingAccelerationStructure, const void *, UINT, const void *)
  M(void, EmitRaytracingAccelerationStructurePostbuildInfo, const void *, UINT, const UINT64 *)
  M(void, CopyRaytracingAccelerationStructure, UINT64, UINT64, UINT) M(void, SetPipelineState1, void *) M(void, DispatchRays, const void *)
  M(void, RSSetShadingRate, UINT, const UINT *) M(void, RSSetShadingRateImage, void *)      // 5
  M(void, DispatchMesh, UINT, UINT, UINT)                                          // 6
} ID3D12GraphicsCommandList6Vtbl;
typedef struct { VT_OBJECT
  M0(UINT, GetNodeCount)
  M(HRESULT, CreateCommandQueue, const D3D12_COMMAND_QUEUE_DESC *, REFIID, void **) M(HRESULT, CreateCommandAllocator, UINT, REFIID, void **)
  M(HRESULT, CreateGraphicsPipelineState, const D3D12_GRAPHICS_PIPELINE_STATE_DESC *, REFIID, void **)
  M(HRESULT, CreateComputePipelineState, const D3D12_COMPUTE_PIPELINE_STATE_DESC *, REFIID, void **)
  M(HRESULT, CreateCommandList, UINT, UINT, void *, void *, REFIID, void **) M(HRESULT, CheckFeatureSupport, UINT, void *, UINT)
  M(HRESULT, CreateDescriptorHeap, const D3D12_DESCRIPTOR_HEAP_DESC *, REFIID, void **) M(UINT, GetDescriptorHandleIncrementSize, UINT)
  M(HRESULT, CreateRootSignature, UINT, const void *, SIZE_T, REFIID, void **)
  M(void, CreateConstantBufferView, const D3D12_CONSTANT_BUFFER_VIEW_DESC *, D3D12_CPU_DESCRIPTOR_HANDLE)
  M(void, CreateShaderResourceView, void *, const D3D12_SHADER_RESOURCE_VIEW_DESC *, D3D12_CPU_DESCRIPTOR_HANDLE)
  M(void, CreateUnorderedAccessView, void *, void *, const D3D12_UNORDERED_ACCESS_VIEW_DESC *, D3D12_CPU_DESCRIPTOR_HANDLE)
  M(void, CreateRenderTargetView, void *, const D3D12_RENDER_TARGET_VIEW_DESC *, D3D12_CPU_DESCRIPTOR_HANDLE)
  M(void, CreateDepthStencilView, void *, const D3D12_DEPTH_STENCIL_VIEW_DESC *, D3D12_CPU_DESCRIPTOR_HANDLE)
  M(void, CreateSampler, const D3D12_SAMPLER_DESC *, D3D12_CPU_DESCRIPTOR_HANDLE)
  M(void, CopyDescriptors, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE *, const UINT *, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE *, const UINT *, UINT)
  M(void, CopyDescriptorsSimple, UINT, D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_CPU_DESCRIPTOR_HANDLE, UINT)
  M(D3D12_RESOURCE_ALLOCATION_INFO *, GetResourceAllocationInfo, D3D12_RESOURCE_ALLOCATION_INFO *, UINT, UINT, const D3D12_RESOURCE_DESC *)
  M(D3D12_HEAP_PROPERTIES *, GetCustomHeapProperties, D3D12_HEAP_PROPERTIES *, UINT, UINT)
  M(HRESULT, CreateCommittedResource, const D3D12_HEAP_PROPERTIES *, UINT, const D3D12_RESOURCE_DESC *, UINT, const D3D12_CLEAR_VALUE *, REFIID, void **)
  M(HRESULT, CreateHeap, const D3D12_HEAP_DESC *, REFIID, void **)
  M(HRESULT, CreatePlacedResource, void *, UINT64, const D3D12_RESOURCE_DESC *, UINT, const D3D12_CLEAR_VALUE *, REFIID, void **)
  M(HRESULT, CreateReservedResource, const D3D12_RESOURCE_DESC *, UINT, const D3D12_CLEAR_VALUE *, REFIID, void **)
  M(HRESULT, CreateSharedHandle, void *, const void *, DWORD, const WCHAR *, HANDLE *) M(HRESULT, OpenSharedHandle, HANDLE, REFIID, void **)
  M(HRESULT, OpenSharedHandleByName, const WCHAR *, DWORD, HANDLE *)
  M(HRESULT, MakeResident, UINT, void *const *) M(HRESULT, Evict, UINT, void *const *)
  M(HRESULT, CreateFence, UINT64, UINT, REFIID, void **) M0(HRESULT, GetDeviceRemovedReason)
  M(void, GetCopyableFootprints, const D3D12_RESOURCE_DESC *, UINT, UINT, UINT64, D3D12_PLACED_SUBRESOURCE_FOOTPRINT *, UINT *, UINT64 *, UINT64 *)
  M(HRESULT, CreateQueryHeap, const void *, REFIID, void **) M(HRESULT, SetStablePowerState, D3D12_BOOL)
  M(HRESULT, CreateCommandSignature, const D3D12_COMMAND_SIGNATURE_DESC *, void *, REFIID, void **)
  M(void, GetResourceTiling, void *, UINT *, void *, void *, UINT *, UINT, void *) M(LUID *, GetAdapterLuid, LUID *)
  // ID3D12Device1
  M(HRESULT, CreatePipelineLibrary, const void *, SIZE_T, REFIID, void **)
  M(HRESULT, SetEventOnMultipleFenceCompletion, void *const *, const UINT64 *, UINT, UINT, HANDLE) M(HRESULT, SetResidencyPriority, UINT, void *const *, const UINT *)
  M(HRESULT, CreatePipelineState, const D3D12_PIPELINE_STATE_STREAM_DESC *, REFIID, void **)  // ID3D12Device2
} ID3D12Device2Vtbl;
#undef M
#undef M0

typedef struct { const IUnknownVtbl *v; } IUnknown;
typedef struct { const ID3D12Device2Vtbl *v; } ID3D12Device, ID3D12Device2;
typedef struct { const ID3D12CommandQueueVtbl *v; } ID3D12CommandQueue;
typedef struct { const ID3D12CommandAllocatorVtbl *v; } ID3D12CommandAllocator;
typedef struct { const ID3D12GraphicsCommandList6Vtbl *v; } ID3D12GraphicsCommandList, ID3D12GraphicsCommandList6;
typedef struct { const ID3D12FenceVtbl *v; } ID3D12Fence;
typedef struct { const ID3D12ResourceVtbl *v; } ID3D12Resource;
typedef struct { const ID3D12HeapVtbl *v; } ID3D12Heap;
typedef struct { const ID3D12DescriptorHeapVtbl *v; } ID3D12DescriptorHeap;
typedef struct { const ID3D12RootSignatureVtbl *v; } ID3D12RootSignature;
typedef struct { const ID3D12PipelineStateVtbl *v; } ID3D12PipelineState;
typedef struct { const ID3D12CommandSignatureVtbl *v; } ID3D12CommandSignature;

// Public slot indices; a reordered table must not compile.
#define GFX_SLOT(T, m, i) _Static_assert(offsetof(T, m) == (i) * sizeof(void *), #T "." #m)
GFX_SLOT(ID3D12Device2Vtbl, CreateCommandQueue, 8); GFX_SLOT(ID3D12Device2Vtbl, CreateCommandList, 12);
GFX_SLOT(ID3D12Device2Vtbl, CreateRootSignature, 16); GFX_SLOT(ID3D12Device2Vtbl, CreateSampler, 22);
GFX_SLOT(ID3D12Device2Vtbl, CreateCommittedResource, 27); GFX_SLOT(ID3D12Device2Vtbl, CreateFence, 36);
GFX_SLOT(ID3D12Device2Vtbl, CreateCommandSignature, 41); GFX_SLOT(ID3D12Device2Vtbl, GetAdapterLuid, 43);
GFX_SLOT(ID3D12Device2Vtbl, CreatePipelineState, 47);
GFX_SLOT(ID3D12CommandQueueVtbl, ExecuteCommandLists, 10); GFX_SLOT(ID3D12CommandQueueVtbl, GetDesc, 18);
GFX_SLOT(ID3D12GraphicsCommandList6Vtbl, Close, 9); GFX_SLOT(ID3D12GraphicsCommandList6Vtbl, DrawInstanced, 12);
GFX_SLOT(ID3D12GraphicsCommandList6Vtbl, ResourceBarrier, 26); GFX_SLOT(ID3D12GraphicsCommandList6Vtbl, OMSetRenderTargets, 46);
GFX_SLOT(ID3D12GraphicsCommandList6Vtbl, ExecuteIndirect, 59); GFX_SLOT(ID3D12GraphicsCommandList6Vtbl, WriteBufferImmediate, 66);
GFX_SLOT(ID3D12GraphicsCommandList6Vtbl, BeginRenderPass, 68); GFX_SLOT(ID3D12GraphicsCommandList6Vtbl, DispatchMesh, 79);
#endif
