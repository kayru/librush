#pragma once

#include "GfxDevice.h"

#if RUSH_RENDER_API == RUSH_RENDER_API_MTL

#include "GfxResource.h"
#include "GfxTiming.h"
#include "UtilResourcePool.h"
#include "Window.h"

#include <atomic>
#include <memory>
#include <mutex>
#include <semaphore>

#if defined(RUSH_PLATFORM_IOS)
#import <UIKit/UIKit.h>
#else
#import <Cocoa/Cocoa.h>
#endif
#import <Foundation/Foundation.h>
#import <QuartzCore/CAMetalLayer.h>
#import <QuartzCore/CAEDRMetadata.h>
#import <Metal/Metal.h>
#import <dispatch/dispatch.h>

namespace Rush
{

struct ShaderMTL : GfxRefCount
{
	u32 uniqueId = 0;

	id<MTLLibrary> library = nil;
	id<MTLFunction> function = nil;

	static ShaderMTL create(const GfxShaderSource& code);
	void destroy();
};

struct BufferMTL : GfxRefCount
{
	u32 uniqueId = 0;
	id<MTLBuffer> native = nil;
	id<MTLBuffer> stagingBuffer = nil; // shared-mode buffer for readback of private buffers
	u64 offset = 0;
	u64 size = 0;
	bool nativeFromUploadRing = false;
	u64 residentEncoder = 0;
	u32 residentUsage = 0;
	GfxBufferDesc desc;
	MTLIndexType indexType = MTLIndexTypeUInt32;

	void destroy();
};

struct AccelerationStructureMTL : GfxResourceBase
{
	u32 uniqueId = 0;
	GfxAccelerationStructureType type = GfxAccelerationStructureType::BottomLevel;
	u32 instanceCount = 0;

	DynamicArray<GfxRayTracingGeometryDesc> geometries;

	id<MTLAccelerationStructure> native = nil;
	u64 residentEncoder = 0;
	id<MTLBuffer> scratchBuffer = nil;
	id<MTLBuffer> instanceBuffer = nil;
	NSArray<id<MTLAccelerationStructure>>* instancedAccelerationStructures = nil;
	u64 accelerationStructureSize = 0;
	u64 scratchBufferSize = 0;

	void destroy();
};

struct QueryPoolMTL : GfxResourceBase
{
	void destroy() {}
};

struct DescriptorSetMTL : GfxRefCount
{
	u32                      uniqueId = 0;
	GfxDescriptorSetDesc     desc;
	DynamicArray<u64>        constantBufferOffsets;
	DynamicArray<GfxBuffer>  constantBuffers;
	DynamicArray<GfxTexture> textures;
	DynamicArray<GfxSampler> samplers;
	DynamicArray<GfxTexture> storageImages;
	DynamicArray<GfxBuffer>  storageBuffers;
	DynamicArray<id<MTLTexture>> typedBufferTextures;
	DynamicArray<GfxAccelerationStructure> accelerationStructures;

	id<MTLArgumentEncoder> encoder = nil; // tier 1 only
	id<MTLBuffer> argBuffer = nil;
	u64 argBufferOffset = 0;
	u64 argBufferSize = 0;
	bool argBufferFromUploadRing = false;

	void destroy();
};

struct RenderPipelineMTL : GfxRefCount
{
	u32 uniqueId = 0;

	GfxRenderPipelineDesc desc;

	GfxRef<GfxVertexShader> vs;
	GfxRef<GfxPixelShader> ps;

	id<MTLRenderPipelineState> renderPipeline = nil;
	id<MTLDepthStencilState> depthStencilState = nil;

	u32 constantBufferOffset = 0;
	u32 samplerOffset = 0;
	u32 sampledImageOffset = 0;
	u32 storageImageOffset = 0;
	u32 storageBufferOffset = 0;
	u32 descriptorSetCount = 0;

	DescriptorSetMTL defaultDescriptorSet;

	void destroy();
};

struct ComputePipelineMTL : GfxRefCount
{
	u32 uniqueId = 0;

	GfxComputePipelineDesc desc;

	id<MTLComputePipelineState> computePipeline = nil;

	u32 constantBufferOffset = 0;
	u32 samplerOffset = 0;
	u32 sampledImageOffset = 0;
	u32 storageImageOffset = 0;
	u32 storageBufferOffset = 0;
	u32 descriptorSetCount = 0;

	Tuple3<u16> workGroupSize = {};

	DescriptorSetMTL defaultDescriptorSet;

	void destroy();
};

struct RayTracingPipelineMTL : GfxRefCount
{
	u32 uniqueId = 0;

	GfxShaderBindingDesc bindings;
	u32 maxRecursionDepth = 1;

	ShaderMTL rayGen;
	ShaderMTL miss;
	ShaderMTL closestHit;
	ShaderMTL anyHit;

	id<MTLComputePipelineState> rayGenPipeline = nil;
	u32 descriptorSetCount = 0;
	DescriptorSetMTL defaultDescriptorSet;

	void destroy();
};


struct TextureMTL : GfxRefCount
{
	u32 uniqueId = 0;
	id<MTLTexture> native = nil;
	u64 gpuResourceId = 0;
	u64 residentEncoder = 0;
	u32 residentUsage = 0;
	GfxTextureDesc desc;
	static TextureMTL create(const GfxTextureDesc& desc, const GfxTextureData* data, u32 count, const void* pixels);
	void destroy();
};


struct SamplerMTL : GfxRefCount
{
	u32 uniqueId = 0;
	id<MTLSamplerState> native = nil;
	u64 gpuResourceId = 0;
	void destroy();
};

struct PipelineArchiveMTL : GfxRefCount
{
	u32 uniqueId = 0;
	// One Metal archive per session that added pipelines, each a u64 size and its bytes: adding render pipelines to a
	// loaded archive makes serializeToURL fail. Metal reads and writes them only through files
	DynamicArray<u8> data;
	NSMutableArray* files = nil;
	NSMutableArray* loaded = nil;
	NSMutableArray* added = nil; // descriptors of the pipelines not loaded
	NSUInteger exported = 0;
	void destroy();
};

class GfxDevice : public GfxRefCount
{
public:

	GfxDevice(Window* window, const GfxConfig& cfg);
	~GfxDevice();

	u32 generateId();

	void beginFrame();
	void applyOutputMode();
	void applyPresentInterval(u32 interval);

	GfxPresentMode m_presentMode = GfxPresentMode::Fifo;
	bool acquireBackBuffer(); // current frame's drawable (offscreen when skipping present); false when headless or none is available
	void createDefaultDepthBuffer(u32 width, u32 height);

	id<MTLDevice> m_metalDevice = nil;
	id<MTLCommandQueue> m_commandQueue = nil;
	CAMetalLayer* m_metalLayer = nil;
	GfxOutputMode m_outputMode = GfxOutputMode::SDR;
	GfxOutputMode m_desiredOutputMode = GfxOutputMode::SDR;
	float m_hdrMaxLuminanceNits = 1000.0f;

	id<MTLSharedEvent> m_progressEvent = nil;
	u64                m_nextProgressId = 1;

	struct Resources
	{
		ResourcePool<ShaderMTL, UntypedResourceHandle> shaders;
		ResourcePool<BufferMTL, GfxBuffer> buffers;
		ResourcePool<AccelerationStructureMTL, GfxAccelerationStructure> accelerationStructures;
		ResourcePool<RayTracingPipelineMTL, GfxRayTracingPipeline> rayTracingPipelines;
		ResourcePool<RenderPipelineMTL, GfxRenderPipeline> renderPipelines;
		ResourcePool<ComputePipelineMTL, GfxComputePipeline> computePipelines;
		ResourcePool<TextureMTL, GfxTexture> textures;
		ResourcePool<SamplerMTL, GfxSampler> samplers;
		ResourcePool<DescriptorSetMTL, GfxDescriptorSet> descriptorSets;
		ResourcePool<QueryPoolMTL, GfxQueryPool> queryPools;
		ResourcePool<PipelineArchiveMTL, GfxPipelineArchive> pipelineArchives;
	};

	Resources m_resources;
	std::mutex m_pipelineArchiveMutex;

	template <typename HandleType>
	static GfxOwn<HandleType> makeOwn(HandleType h) { return GfxOwn<HandleType>(h); }

	Window*             m_window = nullptr;
	WindowEventListener m_resizeEvents;

	GfxCapability m_caps;
	String m_adapterName;
	GfxStats m_stats;
	u64 m_frameCount = 0;


	// Shared with command buffer completed handlers, which may outlive the device
	struct TimingGpuState
	{
		std::mutex mutex;
		DynamicArray<GfxTimingInterval> intervals;
		u32 completed = 0;
		bool invalid = false;
	};

	struct TimingEncoder
	{
		u32 startSample = GfxTimingInvalidIndex;
		u32 endSample = GfxTimingInvalidIndex;
		bool dropped = false;
	};

	struct TimingFrame : GfxTimingFrame
	{
		void reset() override;

		std::shared_ptr<TimingGpuState> gpu = std::make_shared<TimingGpuState>();
		u32 committed = 0;

		DynamicArray<GfxTimingBlock> sampleBlocks;
		DynamicArray<TimingEncoder> encoders;
		DynamicArray<u32> boundaryEncoders; // encoders recorded before each boundary
	};

	static constexpr u32 SampleBlockSize = 4096; // Metal limit per sample buffer
	static constexpr u32 MaxSampleBlocks = 24; // Metal allows 32 live sample buffers per process

	TimingFrame* timingFrame() const { return static_cast<TimingFrame*>(m_timing.current()); }
	u32 acquireSamples(TimingFrame& frame, u32 count);
	u32 timingBoundary();
	void commitCommandBuffer(id<MTLCommandBuffer> commandBuffer, const char* what);
	void addCompletedCommandBuffer(id<MTLCommandBuffer> commandBuffer);
	void pollTiming();
	void resolveTimingFrame(TimingFrame& frame);

	GfxTimingCollector m_timing{[]() -> GfxTimingFrame* { return new TimingFrame; }};
	id<MTLCounterSet> m_timestampCounterSet = nil;
	DynamicArray<id<MTLCounterSampleBuffer>> m_sampleBlocks;
	DynamicArray<u32> m_freeSampleBlocks;

	// From sampleTimestamps; CPU values are host time in ns
	MTLTimestamp m_clockCpu = 0;
	MTLTimestamp m_clockGpu = 0;
	double m_clockScale = 1.0;
	bool m_clockCalibrated = false;

	// Isolated level: each encoder updates a fence of the current segment's bank and waits on
	// all fences of the previous segment's bank; banks swap at each top-level scope
	DynamicArray<id<MTLFence>> m_isolationFences[2];
	u32 m_isolationUsed[2] = {};
	u32 m_isolationBank = 0;
	id<MTLFence> acquireIsolationFence();
	void beginIsolationSegment();

	// Debug groups. Inside a render pass they go on its encoder. Outside, they wait until work
	// comes: a compute encoder takes them as its own groups (a marker never splits one), any other
	// encoder finds them pushed on the command buffer. Command buffer groups are popped before each
	// commit and pushed again on the next buffer. Places stack: command buffer, then pending or
	// compute encoder, then render encoder.
	enum class MarkerPlace : u8
	{
		Pending,
		CommandBuffer,
		ComputeEncoder,
		RenderEncoder,
	};
	struct Marker
	{
		NSString* name = nil; // retained
		MarkerPlace place = MarkerPlace::Pending;
	};
	DynamicArray<Marker> m_markers;
	void popCommandBufferMarkers();
	void pushCommandBufferMarkers();
	void flushPendingMarkers(); // before an encoder other than compute
	void pushPendingMarkers(id<MTLComputeCommandEncoder> encoder); // a new compute encoder
	void suspendComputeMarkers(id<MTLComputeCommandEncoder> encoder); // the compute encoder ends

#if !TARGET_OS_SIMULATOR
	// Shared: presented handlers may outlive the device
	struct PresentFeedback
	{
		struct Presented
		{
			u64 presentId = 0;
			CFTimeInterval hostSeconds = 0.0;
		};

		std::atomic<u32> inFlight = 0;
		std::mutex mutex;
		DynamicArray<Presented> presented;
	};
	std::shared_ptr<PresentFeedback> m_presentFeedback = std::make_shared<PresentFeedback>();
#endif
	static constexpr u32 MaxFramesInFlight = 3;
	using FrameSlots = std::counting_semaphore<MaxFramesInFlight>;
	std::shared_ptr<FrameSlots> m_frameSlots = std::make_shared<FrameSlots>(MaxFramesInFlight);

	static constexpr u32 MaxQueuedPresentTimings = 64;
	u64 m_nextPresentId = 1;
	u64 m_lastPresentId = 0;
	u64 m_minPresentDurationNs = 0;
	GfxDisplayTiming m_displayTiming;
	void updateDisplayTiming();

	std::atomic<u32> m_uniqueResourceCounter = 1;
	u64 m_encoderSerialCounter = 0;
	bool m_directArgumentBuffers = false; // tier 2

	id<CAMetalDrawable> m_drawable = nil;
	id<MTLTexture> m_backBufferTexture = nil;
	id<MTLTexture> m_offscreenBackBuffer = nil; // stands in for the drawable while skipping present
	bool m_skipPresent = false;
	MTLPixelFormat m_backBufferPixelFormat = MTLPixelFormatInvalid;
	id<MTLCommandBuffer> m_commandBuffer = nil;
	struct PendingScreenshot
	{
		id<MTLBuffer> buffer = nil;
		GfxScreenshotCallback callback = nullptr;
		void* userData = nullptr;
		u32 width = 0;
		u32 height = 0;
		GfxImageCopyInfo copyInfo;
	};

	PendingScreenshot m_pendingScreenshot;

	GfxRef<GfxTexture> m_defaultDepthBuffer;
	bool m_headless = false;

	struct DestructionQueue
	{
		DynamicArray<id> objects;
		void push(id obj) { if (obj) { objects.push_back(obj); } }
		bool empty() const { return objects.empty(); }
		void flush();
	};

	struct DestructionEpoch
	{
		GfxProgressId progressId;
		DestructionQueue queue;
	};

	// per-frame upload memory
	struct UploadChunk
	{
		id<MTLBuffer> buffer     = nil;
		u64           size       = 0;
		u32           idleFrames = 0;
	};

	struct UploadAllocation
	{
		id<MTLBuffer> buffer = nil;
		u64           offset = 0;
		void*         data   = nullptr;
	};

	struct RetiredUploadChunks
	{
		GfxProgressId             progressId;
		DynamicArray<UploadChunk> chunks;
	};

	UploadChunk                       m_uploadChunk;
	u64                               m_uploadOffset = 0;
	DynamicArray<UploadChunk>         m_usedUploadChunks;
	DynamicArray<UploadChunk>         m_freeUploadChunks;
	DynamicArray<RetiredUploadChunks> m_retiredUploadChunks;

	static constexpr u64 UploadChunkSize     = 4 * 1024 * 1024;
	static constexpr u32 MaxUploadIdleFrames = 120;

	UploadAllocation allocateUpload(u64 size, u64 alignment);
	void             trimUploadChunks();

	bool                        m_poisonResources     = false;
	id<MTLCommandBuffer>        m_uploadCommandBuffer = nil;
	id<MTLBuffer>               m_poisonBuffer        = nil;
	id<MTLComputePipelineState> m_fillBufferPipeline  = nil;

	id<MTLCommandBuffer> uploadCommandBuffer();
	void                 flushUploadCommandBuffer();

	DestructionQueue m_pendingDestructionQueue;
	DynamicArray<DestructionEpoch> m_destructionEpochs;

	void enqueueDestroy(id obj) { m_pendingDestructionQueue.push(obj); }
	void sealDestructionEpoch(GfxProgressId progressId);
	void drainCompletedDestructionEpochs();
};

class GfxContext : public GfxRefCount
{
public:

	enum
	{
		MaxSampledImages = 64,
		MaxStorageImages = 64,
		MaxVertexStreams = 8,
		MaxConstantBuffers = 4,
		MaxStorageBuffers = 64,
		MaxSamplers = 64,
		MaxDescriptorSets = 4,
		MaxAccelerationStructures = 1,

		// buffer indices: descriptor sets, then push constants, then vertex streams
		FirstVertexBufferIndex = MaxDescriptorSets + 1,
	};

	GfxContext();
	~GfxContext();

	void applyState();

	enum DirtyStateFlag
	{
		DirtyStateFlag_RenderPipeline = 1 << 0,
		DirtyStateFlag_ComputePipeline = 1 << 1,
		DirtyStateFlag_VertexBuffer = 1 << 2,
		DirtyStateFlag_IndexBuffer = 1 << 3,
		DirtyStateFlag_Texture = 1 << 4,
		DirtyStateFlag_Sampler = 1 << 8,
		DirtyStateFlag_ConstantBuffer = 1 << 9,
		DirtyStateFlag_StorageImage = 1 << 10,
		DirtyStateFlag_StorageBuffer = 1 << 11,
		DirtyStateFlag_DescriptorSet = 1 << 12,
		DirtyStateFlag_AccelerationStructure = 1 << 13,

		DirtyStateFlag_Descriptors = DirtyStateFlag_ConstantBuffer | DirtyStateFlag_Texture | DirtyStateFlag_Sampler | DirtyStateFlag_StorageImage | DirtyStateFlag_StorageBuffer | DirtyStateFlag_AccelerationStructure,

		DirtyStateFlag_Pipeline = DirtyStateFlag_RenderPipeline | DirtyStateFlag_ComputePipeline,
	};

	u32 m_dirtyState = 0xFFFFFFFF;

	id<MTLRenderCommandEncoder> m_commandEncoder = nil;
	id<MTLComputeCommandEncoder> m_computeCommandEncoder = nil;
	id<MTLFence> m_commandEncoderFence = nil;
	id<MTLFence> m_computeCommandEncoderFence = nil;
	bool m_passScope = false;

	void endComputeEncoder();
	void endRenderEncoder();

	GfxRef<GfxRenderPipeline> m_pendingRenderPipeline;
	GfxRef<GfxComputePipeline> m_pendingComputePipeline;
	GfxRef<GfxRayTracingPipeline> m_pendingRayTracingPipeline;
	GfxRef<GfxBuffer> m_constantBuffers[MaxConstantBuffers];
	u64 m_constantBufferOffsets[MaxConstantBuffers] = {};
	GfxRef<GfxSampler> m_samplers[MaxSamplers];
	GfxRef<GfxTexture> m_sampledImages[MaxSampledImages];
	GfxRef<GfxTexture> m_storageImages[MaxStorageImages];
	GfxRef<GfxBuffer> m_storageBuffers[MaxStorageBuffers];
	GfxRef<GfxAccelerationStructure> m_accelerationStructures[MaxAccelerationStructures];
	GfxRef<GfxDescriptorSet> m_descriptorSets[MaxDescriptorSets];
	GfxPassDesc m_passDesc;
	Tuple2u     m_passSize = {}; // smallest attachment: scissor bound

	GfxRef<GfxBuffer> m_vertexBuffers[MaxVertexStreams];
	u32 m_vertexBufferOffsets[MaxVertexStreams] = {};

	MTLIndexType m_indexType = MTLIndexTypeUInt32;
	u32 m_indexStride = 4;
	u32 m_indexBufferOffset = 0;
	GfxRef<GfxBuffer> m_indexBuffer;

	MTLPrimitiveType m_primitiveType = MTLPrimitiveTypeTriangle;

	u64 m_encoderSerial = 0;
	void onEncoderCreated();

};

}

#endif
