#pragma once

#include "GfxCommon.h"
#include "Platform.h"
#include "UtilColor.h"
#include "UtilString.h"
#include "RushC.h"

namespace Rush
{

struct GfxShaderSource;
class GfxContext;
class GfxDevice;

struct GfxCpuInterval
{
	u64 beginNs = 0; // std::chrono::steady_clock nanoseconds
	u64 endNs   = 0;
};

struct GfxStats
{
	u32 drawCalls = 0;
	u32 vertices  = 0;
	u32 triangles = 0;

	// CPU time blocked on the display since Gfx_ResetStats: Metal nextDrawable, Vulkan swapchain
	// acquire, present and image reuse. The first MaxDisplayWaits waits are kept, for timelines.
	static constexpr u32 MaxDisplayWaits = 4;
	u64            displayWaitNs    = 0;
	u32            displayWaitCount = 0;
	GfxCpuInterval displayWaits[MaxDisplayWaits];
};


enum class GfxTimingLevel : u8
{
	Frame,    // whole-frame span and busy time only
	Scopes,   // plus chained scope timestamps, no barriers
	Isolated, // plus a full barrier before each top-level scope begins
};
static_assert(GfxTimingLevel{} == GfxTimingLevel::Frame, "Zero-initialized configs default to Frame");

enum class GfxTimingStatus : u8
{
	None         = 0,
	Unsupported  = 1 << 0, // no timestamps on this device or queue, scopes are not timed
	Overflow     = 1 << 1, // ran out of timestamp storage: later scopes dropped, open ones truncated
	Invalid      = 1 << 2, // some timestamps or command buffer times were missing or out of order
	Uncalibrated = 1 << 3, // CPU times are estimated, not calibrated (durations stay exact)
};
RUSH_IMPLEMENT_FLAG_OPERATORS(GfxTimingStatus, u8)

struct GfxScopeTime
{
	const char*    name    = nullptr; // valid until the next Gfx_GetFrameTimes call
	u32            parent  = ~0u;     // index into GfxFrameTimes::scopes, ~0u at top level
	GfxContextType queue   = GfxContextType::Graphics; // scopes nest and chain per queue
	u64            beginNs = 0;       // CPU clock: std::chrono::steady_clock nanoseconds
	u64            endNs   = 0;
	u64            busyNs  = 0;       // endNs - beginNs without the gaps between the frame's command buffers
};

struct GfxQueueTime
{
	u64 beginNs = 0;
	u64 endNs   = 0;
	u64 busyNs  = 0; // union of command buffer intervals on this queue, excluding time counted by earlier frames

	ArrayView<const GfxCpuInterval> busyIntervals; // that union: sorted, disjoint; valid like GfxFrameTimes::scopes
	ArrayView<const GfxCpuInterval> commandBuffers; // each command buffer whole, in begin order; may overlap on Metal
};

struct GfxFrameTimes
{
	u64             frame         = 0;
	u32             droppedFrames = 0; // completed frames discarded right before this one, because nobody polled
	GfxTimingStatus status        = GfxTimingStatus::None;
	GfxTimingLevel  level         = GfxTimingLevel::Frame;
	float           thermalState  = -1.0f; // 0 nominal to 1 critical, negative when unknown
	GfxQueueTime    graphics;
	GfxQueueTime    compute;
	GfxQueueTime    transfer;
	ArrayView<const GfxScopeTime> scopes; // instances in begin order, repeats included
};

struct GfxMappedBuffer
{
	void*     data = nullptr;
	u32       size = 0;
	GfxBuffer handle;
};

struct GfxMappedTexture
{
	void*      data = nullptr;
	u32        size = 0;
	GfxTexture handle;
};

enum class GfxOutputMode : u8
{
	SDR,
	HDR10,
	ScRGB,
};

enum class GfxPresentStage : u8
{
	None,
	QueueEnd,
	Dequeued,
	FirstPixelOut,
	FirstPixelVisible,
};

enum class GfxPresentMode : u8
{
	Fifo,
	FifoRelaxed,
	Mailbox,
	Immediate,
	count
};

inline bool Gfx_IsPresentModeSynced(GfxPresentMode mode)
{
	return mode == GfxPresentMode::Fifo || mode == GfxPresentMode::FifoRelaxed;
}

struct GfxPresentTiming
{
	u64             presentId   = 0;
	u64             presentedNs = 0;
	GfxPresentStage stage       = GfxPresentStage::None;
};

struct GfxDisplayTiming
{
	u64  refreshNs       = 0;
	bool variableRefresh = false;
};

struct GfxConfig
{
	GfxConfig() = default;
	GfxConfig(const AppConfig& cfg)
	{
		backBufferWidth  = cfg.maxWidth > 0 ? cfg.maxWidth : cfg.width;
		backBufferHeight = cfg.maxHeight > 0 ? cfg.maxHeight : cfg.height;
		useFullScreen    = cfg.fullScreen;
		presentInterval  = cfg.vsync;
		debug            = cfg.debug;
		warp             = cfg.warp;
		minimizeLatency  = cfg.minimizeLatency;
		headless         = cfg.headless;
		backBufferDepth  = cfg.backBufferDepth;
		timingLevel      = cfg.timingLevel;
		poisonResources  = cfg.gpuPoison;
		vulkanExtensions = cfg.vulkanExtensions;
	}

	u32  backBufferWidth  = 640;
	u32  backBufferHeight = 480;
	u32  presentInterval  = 1;
	bool useFullScreen    = false;
	bool debug            = false;
	bool warp             = false;
	bool minimizeLatency  = false;
	bool headless         = false;
	bool backBufferDepth  = true;

	bool poisonResources  = false;

	GfxTimingLevel timingLevel = GfxTimingLevel::Frame;
	GfxOutputMode  outputMode  = GfxOutputMode::SDR;

	ArrayView<const char* const> vulkanExtensions;
};

struct GfxCapability
{
	const char* apiName              = nullptr;
	StringView  adapterName          = StringView(nullptr, 0);
	StringView  driverVersion        = StringView(nullptr, 0);
	bool        debugOutput          = false;
	bool        debugMarkers         = false;
	bool        compute              = false;
	bool        instancing           = false;
	bool        drawIndirect         = false;
	bool        dispatchIndirect     = false;
	bool        shaderInt16          = false;
	bool        shaderInt64          = false;
	bool        shaderWaveIntrinsics = false;
	bool        asyncCompute         = false;
	bool        sampleLocations      = false;
	bool        pushConstants        = false;
	bool        descriptorIndexing   = false;
	bool        scalarBlockLayout    = false;
	bool        dualSourceBlend      = false;

	bool explicitVertexParameterAMD  = false;

	bool rayTracing                  = false;
	bool rayTracingPipeline          = false;
	bool rayTracingInline            = false;
	bool geometryShaderPassthroughNV = false;
	bool mixedSamplesNV              = false;
	bool meshShaderNV                = false;

	float deviceFarDepth  = 1.0f;
	float deviceNearDepth = 0.0f;

	u32 shaderTypeMask  = 0;
	u32 threadGroupSize = 64;

	u32 colorSampleCounts = 1;
	u32 depthSampleCounts = 1;

	u32 constantBufferAlignment = 4;

	u32 rtShaderHandleSize = 0;
	u32 rtSbtMaxStride = 0;
	u32 rtSbtAlignment = 0;

	GfxPresentStage presentTimingStage = GfxPresentStage::None;
	bool            minPresentDuration = false;
	u32             presentModes       = 1u << u32(GfxPresentMode::Fifo);

	bool supportsPresentMode(GfxPresentMode mode) const { return (presentModes >> u32(mode)) & 1; }

	bool   timestamps           = false;
	bool   timestampsAsyncCompute = false;
	bool   timestampsCalibrated = false;
	double timestampPeriodNs    = 0.0;

	GfxRenderTargetDesc backBufferDesc;

	GfxOutputMode outputMode         = GfxOutputMode::SDR;
	bool          hdrOutputSupported = false;
	float         displayHeadroom    = 0.0f; // ScRGB peak relative to SDR white (Apple EDR), 0 unknown

	bool shaderTypeSupported(GfxShaderSourceType type) const { return (shaderTypeMask & (1 << type)) != 0; }
};

struct GfxTextureData
{
	// Texels start at offset bytes past pixels, or past the Gfx_CreateTexture base when pixels is null
	u64         offset = 0;
	const void* pixels = nullptr;
	u32 mip    = 0;
	u32 slice  = 0;
	u32 width  = 0;
	u32 height = 0;
	u32 depth  = 0;

	const u8* texels(const void* base) const
	{
		const void* const origin = pixels ? pixels : base;
		return origin ? static_cast<const u8*>(origin) + offset : nullptr;
	}
};

enum class GfxPassFlags : u32
{
	None = RUSH_GFX_PASS_NONE,

	ClearColor        = RUSH_GFX_PASS_CLEAR_COLOR,
	ClearDepthStencil = RUSH_GFX_PASS_CLEAR_DEPTH_STENCIL,

	DiscardColor = RUSH_GFX_PASS_DISCARD_COLOR,

	ClearAll = ClearColor | ClearDepthStencil,
};
RUSH_IMPLEMENT_FLAG_OPERATORS(GfxPassFlags, u32)

struct GfxPassDesc
{
	static constexpr u32 MaxTargets = RUSH_GFX_MAX_RENDER_TARGETS;

	GfxTexture   color[MaxTargets];
	GfxTexture   depth;
	GfxPassFlags flags                   = GfxPassFlags::None;
	ColorRGBA    clearColors[MaxTargets] = {};
	float        clearDepth              = 1.0f;
	u8           clearStencil            = 0xFF;

	// Named passes get a debug label and, when timed, a timing scope. Gfx_GetCurrentPassDesc reports name as null.
	const char* name  = nullptr;
	bool        timed = true;

	u32 getColorTargetCount() const
	{
		u32 count = 0;
		for (u32 i = 0; i < MaxTargets && color[i].valid(); ++i)
		{
			count = i + 1;
		}
		return count;
	}
};

// device

GfxDevice* Gfx_CreateDevice(Window* window, const GfxConfig& cfg);
void       Gfx_Release(GfxDevice* dev);

void                 Gfx_BeginFrame();
void                 Gfx_EndFrame();
GfxProgressId        Gfx_Present();                // submit commands + present swapchain, return progress ID
void                 Gfx_SetPresentInterval(u32 interval);
void                 Gfx_SetMinPresentDuration(u64 ns);
void                 Gfx_SetPresentMode(GfxPresentMode mode);
GfxPresentMode       Gfx_GetPresentMode();
void                 Gfx_SetOutputMode(GfxOutputMode mode);
void                 Gfx_SetHdrMetadata(float maxLuminanceNits, float maxFrameAverageNits);
// The current frame renders as usual but is not shown: back buffer passes land
// in an offscreen texture. Call before the frame's first back buffer pass.
// A hint: backends that cannot skip present the frame.
void                 Gfx_SkipPresent();
// True when presenting now would block until the display frees a back buffer.
// Callers that must not be paced by the display skip such frames. Backends
// that cannot tell return false.
bool                 Gfx_PresentWouldWait();
u64                  Gfx_GetLastPresentId();
u32                  Gfx_GetPresentTimings(ArrayView<GfxPresentTiming> out);
GfxDisplayTiming     Gfx_GetDisplayTiming();
const GfxCapability& Gfx_GetCapability();

// GPU progress tracking: Submit/Present return a GfxProgressId.
// QueryProgress can poll (no flags), wait for a specific ID (Wait), or drain all work (Idle).
GfxProgressId        Gfx_Submit();                // flush pending commands to GPU, return progress ID
GfxProgressId        Gfx_GetPendingProgressId();  // return the most recently submitted progress ID
GfxProgressStatus    Gfx_QueryProgress(GfxProgressId id, GfxProgressFlags flags = GfxProgressFlags::None);

// Submit and wait for all GPU work to complete
inline void Gfx_Finish()
{
	GfxProgressId id = Gfx_Submit();
	Gfx_QueryProgress(id, GfxProgressFlags::Idle);
}

const GfxStats& Gfx_Stats();
void            Gfx_ResetStats();

// Frame times are always collected, scopes from GfxTimingLevel::Scopes up
void           Gfx_SetTimingLevel(GfxTimingLevel level); // applies from the next Gfx_BeginFrame
GfxTimingLevel Gfx_GetTimingLevel();
u64            Gfx_GetFrameIndex();

// Oldest completed frame not returned yet; never waits for the GPU. Data stays valid until the next call.
bool Gfx_GetFrameTimes(GfxFrameTimes& out);

// Balanced within a frame and context, outside render passes. Timed on the immediate and async compute contexts.
void Gfx_BeginScope(GfxContext* ctx, const char* name);
void Gfx_EndScope(GfxContext* ctx);

// Shaders, pipelines and pipeline archives can be created on any thread. Everything else, including the last release
// of a resource, stays on the thread that created the device.
GfxOwn<GfxVertexShader>      Gfx_CreateVertexShader(const GfxShaderSource& code);
GfxOwn<GfxPixelShader>       Gfx_CreatePixelShader(const GfxShaderSource& code);
GfxOwn<GfxGeometryShader>    Gfx_CreateGeometryShader(const GfxShaderSource& code);
GfxOwn<GfxComputeShader>     Gfx_CreateComputeShader(const GfxShaderSource& code);
GfxOwn<GfxMeshShader>        Gfx_CreateMeshShader(const GfxShaderSource& code);
GfxOwn<GfxRenderPipeline>    Gfx_CreateRenderPipeline(const GfxRenderPipelineDesc& desc);
GfxOwn<GfxComputePipeline>   Gfx_CreateComputePipeline(const GfxComputePipelineDesc& desc);
GfxOwn<GfxPipelineArchive>   Gfx_CreatePipelineArchive(ArrayView<const u8> data = {});
GfxOwn<GfxTexture>           Gfx_CreateTexture(const GfxTextureDesc& tex, const GfxTextureData* data = nullptr, u32 count = 0, const void* texels = nullptr);
GfxOwn<GfxSampler>           Gfx_CreateSamplerState(const GfxSamplerDesc& desc);
GfxOwn<GfxBuffer>            Gfx_CreateBuffer(const GfxBufferDesc& desc, const void* data = nullptr);

// A pipeline archive holds compiled pipelines, for the application to store. Created from the unmodified data of an
// earlier one, or empty when that came from another driver. Invalid when not supported.
// The data is empty when no pipelines were added since the last call. Over maxSize bytes it leaves out the pipelines not
// created since the archive was. One call at a time, on any thread.
DynamicArray<u8> Gfx_GetPipelineArchiveData(GfxPipelineArchiveArg h, u64 maxSize = ~0ull);

#ifdef RUSH_RENDER_SUPPORT_QUERY
GfxOwn<GfxQueryPool> Gfx_CreateQueryPool(const GfxQueryPoolDesc& desc);
void                 Gfx_ResetQuery(GfxContext* ctx, GfxQueryPool pool, u32 index, u32 count);
void                 Gfx_BeginQuery(
                    GfxContext* ctx, GfxQueryPool pool, u32 index, GfxQueryControlFlags flags = GfxQueryControlFlags::None);
void Gfx_EndQuery(GfxContext* ctx, GfxQueryPool pool, u32 index);
bool Gfx_GetQueryResults(
    GfxQueryPool pool, u32 index, u32 count, size_t dataSize, void* outData, u32 stride, GfxQueryResultFlags flags);
#endif // RUSH_RENDER_SUPPORT_QUERY

GfxOwn<GfxRayTracingPipeline>    Gfx_CreateRayTracingPipeline(const GfxRayTracingPipelineDesc& desc);
GfxOwn<GfxAccelerationStructure> Gfx_CreateAccelerationStructure(const GfxAccelerationStructureDesc& desc);
const u8*                        Gfx_GetRayTracingShaderHandle(GfxRayTracingPipelineArg h, GfxRayTracingShaderType type, u32 index);
u64                              Gfx_GetAccelerationStructureHandle(GfxAccelerationStructureArg h);
void                             Gfx_BuildAccelerationStructure(GfxContext* ctx, GfxAccelerationStructureArg h, GfxBufferArg instanceBuffer = InvalidResourceHandle());
void                             Gfx_SetAccelerationStructure(GfxContext* ctx, u32 idx, GfxAccelerationStructureArg h);
void                             Gfx_TraceRays(GfxContext* ctx, GfxRayTracingPipelineArg pipeline, GfxBufferArg hitGroups, u32 width, u32 height = 1, u32 depth = 1);

// Declares resource residency for bindless resources.
// NOTE: Gaphics usage requires an active render pass.
void Gfx_UseResources(GfxContext* ctx, const GfxResidencySet& residencySet, GfxResourceUsage usage);

void Gfx_Retain(GfxDevice* dev);
void Gfx_Retain(GfxContext* ctx);

#define RUSH_GFX_RETAIN_DECL(descType, handleType, memberName) void Gfx_Retain(handleType h);
RUSH_GFX_RESOURCE_LIST(RUSH_GFX_RETAIN_DECL)
#undef RUSH_GFX_RETAIN_DECL

#define RUSH_GFX_RELEASE_DECL(descType, handleType, memberName) void Gfx_Release(handleType h);
RUSH_GFX_RESOURCE_LIST(RUSH_GFX_RELEASE_DECL)
#undef RUSH_GFX_RELEASE_DECL

#ifdef RUSH_RENDER_SUPPORT_DESCRIPTOR_SETS
GfxOwn<GfxDescriptorSet> Gfx_CreateDescriptorSet(const GfxDescriptorSetDesc& desc);
void Gfx_SetDescriptors(GfxContext* ctx, u32 index, GfxDescriptorSetArg h);
void Gfx_UpdateDescriptorSet(GfxDescriptorSetArg d,
	const GfxBuffer* constantBuffers = nullptr,
	const GfxSampler* samplers = nullptr,
	const GfxTexture* textures = nullptr,
	const GfxTexture* storageImages = nullptr,
	const GfxBuffer* storageBuffers = nullptr,
	const GfxAccelerationStructure* accelStructures = nullptr);
#endif // RUSH_RENDER_SUPPORT_DESCRIPTOR_SETS

const GfxTextureDesc&  Gfx_GetTextureDesc(GfxTextureArg h);

GfxMappedBuffer Gfx_MapBuffer(GfxBufferArg h, u32 offset = 0, u32 size = 0);
void            Gfx_UnmapBuffer(GfxMappedBuffer& lock);
void            Gfx_UpdateBuffer(GfxContext* ctx, GfxBufferArg h, const void* data, u32 size = 0);
void*           Gfx_BeginUpdateBuffer(GfxContext* ctx, GfxBufferArg h, u32 size);
void            Gfx_EndUpdateBuffer(GfxContext* ctx, GfxBufferArg h);

#ifdef RUSH_RENDER_SUPPORT_BUFFER_ADDRESS
u64 Gfx_GetBufferAddress(GfxBufferArg h);
#else // RUSH_RENDER_SUPPORT_BUFFER_ADDRESS
inline u64 Gfx_GetBufferAddress(GfxBufferArg) { return 0; }
#endif // RUSH_RENDER_SUPPORT_BUFFER_ADDRESS

GfxContext* Gfx_AcquireContext();
void        Gfx_Release(GfxContext* ctx);

GfxContext* Gfx_BeginAsyncCompute(GfxContext* ctx);
void        Gfx_EndAsyncCompute(GfxContext* parentContext, GfxContext* asyncContext);

void Gfx_BeginPass(GfxContext* ctx, const GfxPassDesc& desc);
void Gfx_EndPass(GfxContext* ctx);
const GfxPassDesc* Gfx_GetCurrentPassDesc(GfxContext* ctx);

inline GfxRenderTargetDesc Gfx_GetRenderTargetDesc(GfxContext* ctx)
{
	const GfxPassDesc* pass = Gfx_GetCurrentPassDesc(ctx);
	RUSH_ASSERT_MSG(pass, "Gfx_GetRenderTargetDesc called outside of a render pass");
	GfxRenderTargetDesc result = GfxRenderTargetDesc::fromPassDesc(*pass);
	// TODO: this conflates "no attachments" with "use back buffer", which breaks UAV-only passes.
	// Fixing requires Gfx_BeginPass to not force-bind the back buffer when no attachments are specified.
	const bool useBackBuffer = !pass->color[0].valid() && !pass->depth.valid();
	if (useBackBuffer)
	{
		const auto& bbDesc = Gfx_GetCapability().backBufferDesc;
		result.colorFormats[0] = bbDesc.colorFormats[0];
		result.depthFormat = bbDesc.depthFormat;
		result.sampleCount = bbDesc.sampleCount;
	}
	return result;
}

void Gfx_SetViewport(GfxContext* ctx, const GfxViewport& _viewport);
void Gfx_SetScissorRect(GfxContext* ctx, const GfxRect& rect);
void Gfx_SetRenderPipeline(GfxContext* ctx, GfxRenderPipelineArg h);
void Gfx_SetComputePipeline(GfxContext* ctx, GfxComputePipelineArg h);
void Gfx_SetIndexStream(GfxContext* ctx, u32 offset, GfxFormat format, GfxBufferArg h);
void Gfx_SetIndexStream(GfxContext* ctx, GfxBufferArg h);
void Gfx_SetVertexStream(GfxContext* ctx, u32 idx, u32 offset, GfxBufferArg h);
void Gfx_SetTexture(GfxContext* ctx, u32 idx, GfxTextureArg h);
void Gfx_SetSampler(GfxContext* ctx, u32 idx, GfxSamplerArg h);
void Gfx_SetStorageImage(GfxContext* ctx, u32 idx, GfxTextureArg h);
void Gfx_SetStorageBuffer(GfxContext* ctx, u32 idx, GfxBufferArg h);
void Gfx_SetConstantBuffer(GfxContext* ctx, u32 index, GfxBufferArg h, size_t offset = 0);
void Gfx_FlushBarriers(GfxContext* ctx);
void Gfx_AddFullPipelineBarrier(GfxContext* ctx);
void Gfx_AddImageBarrier(GfxContext* ctx, GfxTextureArg textureHandle, GfxResourceState desiredState,
    GfxSubresourceRange* subresourceRange = nullptr);
void Gfx_ResolveImage(GfxContext* ctx, GfxTextureArg src, GfxTextureArg dst);

GfxImageCopyInfo Gfx_GetImageCopyInfo(GfxFormat format, Tuple3u size);

GfxImageCopyInfo Gfx_CopyTextureToBuffer(
    GfxContext*           ctx,
    GfxTextureArg         src,
    const GfxImageRegion& srcRegion,
    GfxBufferArg          dst,
    u64                   dstOffset = 0);

void Gfx_FillBuffer(GfxContext* ctx, GfxBufferArg h, u64 offset, u64 size, u32 value);
void Gfx_CopyBuffer(GfxContext* ctx, GfxBufferArg src, u64 srcOffset, GfxBufferArg dst, u64 dstOffset, u64 size);
void Gfx_WriteBuffer(GfxContext* ctx, GfxBufferArg h, u64 offset, const void* data, u64 size);
void Gfx_ClearTexture(GfxContext* ctx, GfxTextureArg h, const GfxClearValue& value);
void Gfx_CopyTexture(GfxContext* ctx, GfxTextureArg src, const GfxImageRegion& srcRegion, GfxTextureArg dst,
    const GfxImageRegion& dstRegion);
void Gfx_UpdateTexture(GfxContext* ctx, GfxTextureArg h, const GfxImageRegion& region, const void* texels,
    u32 bytesPerRow = 0);

void Gfx_Dispatch(GfxContext* ctx, u32 sizeX, u32 sizeY, u32 sizeZ);
void Gfx_Dispatch(GfxContext* ctx, u32 sizeX, u32 sizeY, u32 sizeZ, const void* pushConstants, u32 pushConstantsSize);

void Gfx_Draw(GfxContext* ctx, u32 firstVertex, u32 vertexCount);
void Gfx_DrawIndexed(GfxContext* ctx, u32 indexCount, u32 firstIndex, u32 baseVertex, u32 vertexCount);
void Gfx_DrawIndexed(GfxContext* ctx, u32 indexCount, u32 firstIndex, u32 baseVertex, u32 vertexCount,
    const void* pushConstants, u32 pushConstantsSize);
void Gfx_DrawIndexedInstanced(GfxContext* ctx, u32 indexCount, u32 firstIndex, u32 baseVertex, u32 vertexCount,
    u32 instanceCount, u32 instanceOffset);

void Gfx_DrawIndexedIndirect(GfxContext* ctx, GfxBufferArg argsBuffer, size_t argsBufferOffset, u32 drawCount);
void Gfx_DispatchIndirect(GfxContext* ctx, GfxBufferArg argsBuffer, size_t argsBufferOffset,
    const void* pushConstants = nullptr, u32 pushConstantsSize = 0);

void Gfx_DrawMesh(GfxContext* ctx, u32 taskCount, u32 firstTask, const void* pushConstants, u32 pushConstantsSize);

// Debug labels only, legal inside render passes
void Gfx_PushMarker(GfxContext* ctx, const char* marker);
void Gfx_PopMarker(GfxContext* ctx);

using GfxScreenshotCallback = void (*)(const ColorRGBA8* pixels, Tuple2u size, void* userData);
void Gfx_RequestScreenshot(GfxScreenshotCallback callback, void* userData = nullptr);

template <typename T> inline void Gfx_SetViewport(GfxContext* ctx, const Tuple2<T>& size)
{
	GfxViewport viewport;
	viewport.x = 0;
	viewport.y = 0;
	viewport.w = (float)size.x;
	viewport.h = (float)size.y;
	Gfx_SetViewport(ctx, viewport);
}

template <typename T> inline void Gfx_SetScissorRect(GfxContext* ctx, const Tuple2<T>& size)
{
	GfxRect rect;
	rect.left   = 0;
	rect.top    = 0;
	rect.right  = (int)size.x;
	rect.bottom = (int)size.y;
	Gfx_SetScissorRect(ctx, rect);
}

inline void Gfx_SetVertexStream(GfxContext* ctx, u32 idx, GfxBufferArg h) { Gfx_SetVertexStream(ctx, idx, 0, h); }
inline void Gfx_SetIndexStream(GfxContext* ctx, GfxBufferArg h) { Gfx_SetIndexStream(ctx, 0, GfxFormat_Unknown, h); }

inline GfxOwn<GfxBuffer> Gfx_CreateBuffer(GfxBufferFlags flags, GfxFormat format, u32 count = 0, u32 stride = 0, const void* data = nullptr)
{
	return Gfx_CreateBuffer(GfxBufferDesc(flags, format, count, stride), data);
}

inline GfxOwn<GfxBuffer> Gfx_CreateBuffer(GfxBufferFlags flags, u32 count = 0, u32 stride = 0, const void* data = nullptr)
{
	return Gfx_CreateBuffer(GfxBufferDesc(flags, count, stride), data);
}

inline GfxOwn<GfxTexture> Gfx_CreateTexture(const GfxTextureDesc& desc, const void* pixels)
{
	GfxTextureData data;
	return Gfx_CreateTexture(desc, &data, 1, pixels);
}

inline GfxOwn<GfxTexture> Gfx_CreateTexture(const GfxTextureDesc& desc, const GfxTextureData& data)
{
	return Gfx_CreateTexture(desc, &data, 1);
}

inline GfxOwn<GfxTexture> Gfx_CreateTexture(const GfxTextureDesc& desc, const std::initializer_list<GfxTextureData>& data)
{
	return Gfx_CreateTexture(desc, data.begin(), (u32)data.size());
}

struct GfxMarkerScope
{
	GfxMarkerScope(GfxContext* ctx, const char* marker) : m_ctx(ctx) { Gfx_PushMarker(m_ctx, marker); }
	~GfxMarkerScope() { Gfx_PopMarker(m_ctx); }

	GfxContext* m_ctx;
};

struct GfxScope
{
	GfxScope(GfxContext* ctx, const char* name) : m_ctx(ctx)
	{
		Gfx_BeginScope(m_ctx, name);
	}
	~GfxScope() { end(); }

	void end()
	{
		if (m_ctx)
		{
			Gfx_EndScope(m_ctx);
			m_ctx = nullptr;
		}
	}

	GfxScope(const GfxScope&)            = delete;
	GfxScope& operator=(const GfxScope&) = delete;

	GfxContext* m_ctx;
};

template <typename T> inline u32 Gfx_UpdateBufferT(GfxContext* ctx, GfxBufferArg h, const T& data)
{
	Gfx_UpdateBuffer(ctx, h, &data, sizeof(data));
	return (u32)sizeof(data);
}

template <typename T> inline u32 Gfx_UpdateBufferT(GfxContext* ctx, GfxBufferArg h, const DynamicArray<T>& data)
{
	u32 dataSize = (u32)(data.size() * sizeof(data[0]));
	Gfx_UpdateBuffer(ctx, h, data.data(), dataSize);
	return dataSize;
}

template <typename T> inline T* Gfx_BeginUpdateBuffer(GfxContext* ctx, GfxBufferArg h, u32 arrayCount=1)
{
	return reinterpret_cast<T*>(Gfx_BeginUpdateBuffer(ctx, h, u32(sizeof(T)* arrayCount)));
}

#ifndef RUSH_RENDER_SUPPORT_BARRIERS
inline void Gfx_FlushBarriers(GfxContext*) {};
inline void Gfx_AddFullPipelineBarrier(GfxContext*) {};
inline void Gfx_AddImageBarrier(
    GfxContext* ctx, GfxTextureArg textureHandle, GfxResourceState desiredState, GfxSubresourceRange* subresourceRange)
{
}
#endif // RUSH_RENDER_SUPPORT_BARRIERS

#ifndef RUSH_RENDER_SUPPORT_ASYNC_COMPUTE
inline GfxContext* Gfx_BeginAsyncCompute(GfxContext*) { return nullptr; }
inline void        Gfx_EndAsyncCompute(GfxContext*, GfxContext*) {}
#endif //RUSH_RENDER_SUPPORT_ASYNC_COMPUTE

#ifndef RUSH_RENDER_SUPPORT_MESH_SHADER
inline GfxOwn<GfxMeshShader> Gfx_CreateMeshShader(const GfxShaderSource& code) { return InvalidResourceHandle(); };
inline void Gfx_DrawMesh(GfxContext* ctx, u32 taskCount, u32 firstTask, const void* pushConstants, u32 pushConstantsSize) {};
#endif // RUSH_RENDER_SUPPORT_MESH_SHADER

#ifndef RUSH_RENDER_SUPPORT_RAY_TRACING
inline GfxOwn<GfxRayTracingPipeline> Gfx_CreateRayTracingPipeline(const GfxRayTracingPipelineDesc& desc) { return {}; }
inline GfxOwn<GfxAccelerationStructure> Gfx_CreateAccelerationStructure(const GfxAccelerationStructureDesc& desc) { return {}; }
inline const u8* Gfx_GetRayTracingShaderHandle(GfxRayTracingPipelineArg h, GfxRayTracingShaderType type, u32 index) { return {}; }
inline u64  Gfx_GetAccelerationStructureHandle(GfxAccelerationStructureArg h) { return 0; }
inline void Gfx_BuildAccelerationStructure(GfxContext* ctx, GfxAccelerationStructureArg h, GfxBufferArg instanceBuffer) {}
inline void Gfx_SetAccelerationStructure(GfxContext* ctx, u32 idx, GfxAccelerationStructureArg h) {}
inline void Gfx_TraceRays(GfxContext* ctx, GfxRayTracingPipelineArg pipeline, GfxBufferArg hitGroups, u32 width, u32 height, u32 depth) {}
#endif // RUSH_RENDER_SUPPORT_RAY_TRACING

// Null render API implementation

#if RUSH_RENDER_API == RUSH_RENDER_API_NULL
inline GfxDevice* Gfx_CreateDevice(Window* window, const GfxConfig& cfg) { return nullptr; }
inline void Gfx_Release(GfxDevice* dev) {}
inline void Gfx_BeginFrame() {}
inline void Gfx_EndFrame() {}
inline GfxProgressId Gfx_Present() { return {}; }
inline void Gfx_SetPresentInterval(u32 interval) {}
inline void Gfx_SetMinPresentDuration(u64) {}
inline void Gfx_SetPresentMode(GfxPresentMode) {}
inline GfxPresentMode Gfx_GetPresentMode() { return GfxPresentMode::Fifo; }
inline void Gfx_SetOutputMode(GfxOutputMode) {}
inline void Gfx_SetHdrMetadata(float, float) {}
inline void Gfx_SkipPresent() {}
inline bool Gfx_PresentWouldWait() { return false; }
inline u64 Gfx_GetLastPresentId() { return 0; }
inline u32 Gfx_GetPresentTimings(ArrayView<GfxPresentTiming>) { return 0; }
inline GfxDisplayTiming Gfx_GetDisplayTiming() { return {}; }
inline GfxProgressId Gfx_Submit() { return {}; }
inline GfxProgressId Gfx_GetPendingProgressId() { return {}; }
inline GfxProgressStatus Gfx_QueryProgress(GfxProgressId, GfxProgressFlags) { return GfxProgressStatus::Complete; }
inline const GfxCapability& Gfx_GetCapability() { static const GfxCapability cap; return cap; }
inline const GfxStats& Gfx_Stats() { static const GfxStats stats; return stats; }
inline void Gfx_ResetStats() {}
inline void Gfx_SetTimingLevel(GfxTimingLevel) {}
inline GfxTimingLevel Gfx_GetTimingLevel() { return GfxTimingLevel::Frame; }
inline u64 Gfx_GetFrameIndex() { return 0; }
inline bool Gfx_GetFrameTimes(GfxFrameTimes&) { return false; }
inline void Gfx_BeginScope(GfxContext*, const char*) {}
inline void Gfx_EndScope(GfxContext*) {}
inline GfxOwn<GfxVertexShader> Gfx_CreateVertexShader(const GfxShaderSource& code) { return {}; }
inline GfxOwn<GfxPixelShader> Gfx_CreatePixelShader(const GfxShaderSource& code) { return {}; }
inline GfxOwn<GfxGeometryShader> Gfx_CreateGeometryShader(const GfxShaderSource& code) { return {}; }
inline GfxOwn<GfxComputeShader> Gfx_CreateComputeShader(const GfxShaderSource& code) { return {}; }
inline GfxOwn<GfxRenderPipeline> Gfx_CreateRenderPipeline(const GfxRenderPipelineDesc& desc) { return {}; }
inline GfxOwn<GfxComputePipeline> Gfx_CreateComputePipeline(const GfxComputePipelineDesc& desc) { return {}; }
inline GfxOwn<GfxPipelineArchive> Gfx_CreatePipelineArchive(ArrayView<const u8> data) { return {}; }
inline DynamicArray<u8> Gfx_GetPipelineArchiveData(GfxPipelineArchiveArg h, u64 maxSize) { return {}; }
inline GfxOwn<GfxTexture> Gfx_CreateTexture(const GfxTextureDesc& tex, const GfxTextureData* data, u32 count, const void* texels) { return {}; }
inline GfxOwn<GfxSampler> Gfx_CreateSamplerState(const GfxSamplerDesc& desc) { return {}; }
inline GfxOwn<GfxBuffer> Gfx_CreateBuffer(const GfxBufferDesc& desc, const void* data) { return {}; }
inline void Gfx_Retain(GfxDevice* dev) {}
inline void Gfx_Retain(GfxContext* ctx) {}
#define RUSH_GFX_NULL_RETAIN(descType, handleType, memberName) inline void Gfx_Retain(handleType h) {}
RUSH_GFX_RESOURCE_LIST(RUSH_GFX_NULL_RETAIN)
#undef RUSH_GFX_NULL_RETAIN
#define RUSH_GFX_NULL_RELEASE(descType, handleType, memberName) inline void Gfx_Release(handleType h) {}
RUSH_GFX_RESOURCE_LIST(RUSH_GFX_NULL_RELEASE)
#undef RUSH_GFX_NULL_RELEASE
inline const GfxTextureDesc& Gfx_GetTextureDesc(GfxTextureArg h) { static const GfxTextureDesc desc; return desc; }
inline GfxMappedBuffer Gfx_MapBuffer(GfxBufferArg h, u32 offset, u32 size) { return {}; }
inline void Gfx_UnmapBuffer(GfxMappedBuffer& lock) {}
inline void Gfx_UpdateBuffer(GfxContext* ctx, GfxBufferArg h, const void* data, u32 size) {}
inline void* Gfx_BeginUpdateBuffer(GfxContext* ctx, GfxBufferArg h, u32 size) { return {}; }
inline void Gfx_EndUpdateBuffer(GfxContext* ctx, GfxBufferArg h) {}
inline GfxContext* Gfx_AcquireContext() { return {}; }
inline void Gfx_Release(GfxContext* ctx) {}
inline void Gfx_BeginPass(GfxContext* ctx, const GfxPassDesc& desc) {}
inline void Gfx_EndPass(GfxContext* ctx) {}
inline const GfxPassDesc* Gfx_GetCurrentPassDesc(GfxContext* ctx) { return nullptr; }
inline void Gfx_SetViewport(GfxContext* ctx, const GfxViewport& _viewport) {}
inline void Gfx_SetScissorRect(GfxContext* ctx, const GfxRect& rect) {}
inline void Gfx_SetRenderPipeline(GfxContext* ctx, GfxRenderPipelineArg h) {}
inline void Gfx_SetComputePipeline(GfxContext* ctx, GfxComputePipelineArg h) {}
inline void Gfx_SetIndexStream(GfxContext* ctx, u32 offset, GfxFormat format, GfxBufferArg h) {}
inline void Gfx_SetVertexStream(GfxContext* ctx, u32 idx, u32 offset, GfxBufferArg h) {}
inline void Gfx_SetTexture(GfxContext* ctx, u32 idx, GfxTextureArg h) {}
inline void Gfx_SetSampler(GfxContext* ctx, u32 idx, GfxSamplerArg h) {}
inline void Gfx_SetStorageImage(GfxContext* ctx, u32 idx, GfxTextureArg h) {}
inline void Gfx_SetStorageBuffer(GfxContext* ctx, u32 idx, GfxBufferArg h) {}
inline void Gfx_SetConstantBuffer(GfxContext* ctx, u32 index, GfxBufferArg h, size_t offset) {}
inline void Gfx_ResolveImage(GfxContext* ctx, GfxTextureArg src, GfxTextureArg dst) {}
inline GfxImageCopyInfo Gfx_GetImageCopyInfo(GfxFormat format, Tuple3u size)
{
	const u32 side = isGfxFormatBlockCompressed(format) ? 4 : 1;
	return {divUp(size.x, side) * side * side * getBitsPerPixel(format) / 8, divUp(size.y, side)};
}
inline GfxImageCopyInfo Gfx_CopyTextureToBuffer(GfxContext*, GfxTextureArg, const GfxImageRegion&, GfxBufferArg, u64) { return {}; }
inline void Gfx_Dispatch(GfxContext* ctx, u32 sizeX, u32 sizeY, u32 sizeZ) {}
inline void Gfx_Dispatch(GfxContext* ctx, u32 sizeX, u32 sizeY, u32 sizeZ, const void* pushConstants, u32 pushConstantsSize) {}
inline void Gfx_Draw(GfxContext* ctx, u32 firstVertex, u32 vertexCount) {}
inline void Gfx_DrawIndexed(GfxContext* ctx, u32 indexCount, u32 firstIndex, u32 baseVertex, u32 vertexCount) {}
inline void Gfx_DrawIndexed(GfxContext* ctx, u32 indexCount, u32 firstIndex, u32 baseVertex, u32 vertexCount, const void* pushConstants, u32 pushConstantsSize) {}
inline void Gfx_DrawIndexedInstanced(GfxContext* ctx, u32 indexCount, u32 firstIndex, u32 baseVertex, u32 vertexCount, u32 instanceCount, u32 instanceOffset) {}
inline void Gfx_DrawIndexedIndirect(GfxContext* ctx, GfxBufferArg argsBuffer, size_t argsBufferOffset, u32 drawCount) {}
inline void Gfx_DispatchIndirect(GfxContext* ctx, GfxBufferArg argsBuffer, size_t argsBufferOffset, const void* pushConstants, u32 pushConstantsSize) {}
inline void Gfx_PushMarker(GfxContext* ctx, const char* marker) {}
inline void Gfx_PopMarker(GfxContext* ctx) {}
inline void Gfx_RequestScreenshot(GfxScreenshotCallback callback, void* userData) {};
inline GfxOwn<GfxDescriptorSet> Gfx_CreateDescriptorSet(const GfxDescriptorSetDesc& desc) { return {}; }
inline void Gfx_SetDescriptors(GfxContext* ctx, u32 index, GfxDescriptorSetArg h) {}
inline void Gfx_UpdateDescriptorSet(GfxDescriptorSetArg d,
	const GfxBuffer* constantBuffers = nullptr,
	const GfxSampler* samplers = nullptr,
	const GfxTexture* textures = nullptr,
	const GfxTexture* storageImages = nullptr,
	const GfxBuffer* storageBuffers = nullptr,
	const GfxAccelerationStructure* accelStructures = nullptr) {}
inline void gfx_useResources(GfxContext* ctx, const GfxResidencySet& residencySet, GfxResourceUsage usage) {}
#endif // RUSH_RENDER_API == RUSH_RENDER_API_NULL

}
