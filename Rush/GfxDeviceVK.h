#pragma once

#include "GfxDevice.h"

#if RUSH_RENDER_API == RUSH_RENDER_API_VK

#ifndef VK_ENABLE_BETA_EXTENSIONS
#define VK_ENABLE_BETA_EXTENSIONS
#endif

#include "GfxResource.h"
#include "GfxTiming.h"
#include "Window.h"
#include "UtilArray.h"
#include "UtilResourcePool.h"
#include "UtilHash.h"
#include "UtilMemory.h"
#include "UtilRangeAllocator.h"
#include "UtilString.h"

#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include <volk.h>

namespace Rush
{

struct DescriptorPoolVK;

struct DestructionQueueVK;

struct DestructionEpoch
{
	GfxProgressId progressId;
	UniquePtr<DestructionQueueVK> queue;
};

union MemoryTraitsVK {
	struct
	{
		bool deviceLocal : 1;
		bool hostVisible : 1;
		bool hostCoherent : 1;
		bool hostCached : 1;
		bool lazilyAllocated : 1;
	};
	u32 bits;
};

struct ShaderVK : GfxResourceBase
{
	VkShaderModule module = VK_NULL_HANDLE;
	String         entry;

	struct InputMapping
	{
		GfxVertexFormatDesc::Semantic semantic = GfxVertexFormatDesc::Semantic::Unused;
		u8                            semanticIndex = 0;
		u8                            location = 0;
	};

	DynamicArray<InputMapping> inputMappings;

	void destroy();
};

using DescriptorSetLayoutArray = StaticArray<VkDescriptorSetLayout, GfxShaderBindingDesc::MaxDescriptorSets>;

struct PipelineBaseVK : GfxResourceBase
{
	GfxShaderBindingDesc bindings;

	DescriptorSetLayoutArray setLayouts; // lifetime managed by device
	VkPipelineLayout         pipelineLayout = VK_NULL_HANDLE;

	VkDescriptorUpdateTemplate defaultSetTemplate = VK_NULL_HANDLE; // lifetime managed by device

	DynamicArray<VkDescriptorSet> descriptorSetCache;
	u32                           descriptorSetCacheFrame = 0;

};

struct RenderPipelineVK : PipelineBaseVK
{
	GfxRenderPipelineDesc desc;

	GfxRef<GfxVertexShader>   vs;
	GfxRef<GfxGeometryShader> gs;
	GfxRef<GfxPixelShader>    ps;
	GfxRef<GfxMeshShader>     ms;

	VkPipeline pipeline = VK_NULL_HANDLE;

	u32 vertexStreamCount = 0;

	void destroy();
};

struct PipelineArchiveVK : GfxResourceBase
{
	struct Binary
	{
		VkPipelineBinaryKeyKHR                  key = {VK_STRUCTURE_TYPE_PIPELINE_BINARY_KEY_KHR};
		std::shared_ptr<const DynamicArray<u8>> data;
	};

	struct Pipeline
	{
		DynamicArray<Binary*> binaries;
		bool                  created = false;
	};

	std::unordered_map<std::string, Binary>   binaries; // by their keys; pipelines share them
	std::unordered_map<std::string, Pipeline> pipelines; // by pipeline key
	bool dirty = false;

	void destroy();
};

struct ComputePipelineVK : PipelineBaseVK
{
	GfxComputePipelineDesc desc;

	GfxRef<GfxComputeShader> cs;

	VkPipeline pipeline = VK_NULL_HANDLE;

	Tuple3<u16> workGroupSize = {};

	void destroy();
};

// Memory owned by one buffer or image: a range of a pooled block, or a dedicated allocation
struct DeviceAllocationVK
{
	VkDeviceMemory  memory = VK_NULL_HANDLE;
	u64             offset = 0;
	u64             size   = 0; // nonCoherentAtomSize multiple in non-coherent memory
	u8*             mapped = nullptr;
	u32             pool   = ~0u; // ~0u: dedicated
	RangeAllocation range;
};

struct BufferVK : GfxResourceBase
{
	GfxBufferDesc             desc;
	DeviceAllocationVK        allocation; // none for renamed transient buffers
	VkDescriptorBufferInfo    info            = {};
	VkBufferView              bufferView      = VK_NULL_HANDLE;
	bool                      ownsBuffer      = false;
	bool                      mappedNonCoherent = false; // invalidate before the CPU reads
	u32                       size            = 0;
	u32                       lastUpdateFrame = ~0u;
	u64                       deviceAddress   = 0;

	void destroy();
};

struct TextureVK : GfxResourceBase
{
	GfxTextureDesc desc;
	u32            aspectFlags = 0;

	DeviceAllocationVK allocation;

	VkImage image     = VK_NULL_HANDLE;
	bool    ownsImage = false;

	VkImageView   imageView             = VK_NULL_HANDLE;
	VkImageView   depthStencilImageView = VK_NULL_HANDLE;
	VkImageLayout currentLayout         = VK_IMAGE_LAYOUT_UNDEFINED;

	static TextureVK create(const GfxTextureDesc& desc, const GfxTextureData* data, u32 count, const void* pixels);
	static TextureVK create(const GfxTextureDesc& desc, VkImage image, VkImageLayout initialLayout);

	void destroy();
};

struct SamplerVK : GfxResourceBase
{
	GfxSamplerDesc desc;
	VkSampler      native = VK_NULL_HANDLE;

	void destroy();
};

struct DescriptorSetVK : GfxResourceBase
{
	GfxDescriptorSetDesc     desc;
	VkDescriptorSetLayout    layout = VK_NULL_HANDLE; // lifetime managed by device
	VkDescriptorSet          native = VK_NULL_HANDLE;
	DescriptorPoolVK*        pool = nullptr;
	DynamicArray<GfxRef<GfxTexture>> textures;
	DynamicArray<GfxRef<GfxTexture>> storageImages;

	void destroy();
};

struct RayTracingPipelineVK : PipelineBaseVK
{
	VkShaderModule rayGen     = VK_NULL_HANDLE;
	VkShaderModule miss       = VK_NULL_HANDLE;
	VkShaderModule closestHit = VK_NULL_HANDLE;
	VkShaderModule anyHit     = VK_NULL_HANDLE;

	VkPipeline pipeline = VK_NULL_HANDLE;

	u32 maxRecursionDepth = 1;

	BufferVK systemSbt;

	DynamicArray<u8> shaderHandles;

	u32 rayGenOffset   = 0;
	u32 missOffset     = 0;
	u32 hitGroupOffset = 0;

	void destroy();
};

struct AccelerationStructureVK : GfxResourceBase
{
	VkAccelerationStructureKHR native = VK_NULL_HANDLE;
	u64 deviceAddress = 0;

	VkAccelerationStructureCreateInfoKHR createInfo = { VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR };
	VkAccelerationStructureBuildGeometryInfoKHR buildInfo = { VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR };
	VkAccelerationStructureBuildSizesInfoKHR buildSize = { VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR };

	GfxAccelerationStructureType                           type = GfxAccelerationStructureType::BottomLevel;
	DynamicArray<GfxRayTracingGeometryDesc>                geometries;
	DynamicArray<VkAccelerationStructureGeometryKHR>       nativeGeometries;
	DynamicArray<VkAccelerationStructureBuildRangeInfoKHR> rangeInfos;
	DynamicArray<u32>                                      primitiveCounts;

	u32 instanceCount = 0;

	BufferVK buffer;

	void destroy();
};

struct QueryPoolVK : GfxResourceBase
{
	GfxQueryPoolDesc desc   = {};
	VkQueryPool      native = VK_NULL_HANDLE;

	void destroy();
};

struct MemoryBlockVK
{
	VkDeviceMemory memory       = VK_NULL_HANDLE;
	u64            offset       = 0;
	u64            size         = 0;
	VkBuffer       buffer       = VK_NULL_HANDLE;
	void*          mappedBuffer = nullptr;
	u64            deviceAddress = 0;
	u32            idleFrames    = 0;
};

// Buffer and image memory: blocks per memory type, sub-allocated with RangeAllocator.
// Buffers and images never share a block, so bufferImageGranularity does not apply.
// Host-visible blocks stay mapped.
class DeviceMemoryVK
{
public:
	enum class Kind : u8
	{
		Buffer,
		Image
	};

	struct Request
	{
		VkMemoryRequirements requirements = {};
		u32                  memoryType   = 0;
		Kind                 kind         = Kind::Buffer;
		bool                 dedicated    = false; // driver requires or prefers it
		VkBuffer             buffer       = VK_NULL_HANDLE;
		VkImage              image        = VK_NULL_HANDLE;
	};

	DeviceAllocationVK allocate(const Request& request);
	void               free(const DeviceAllocationVK& allocation); // after the GPU is done with it
	void               release();

private:
	struct Block
	{
		VkDeviceMemory memory = VK_NULL_HANDLE;
		u8*            mapped = nullptr;
		RangeAllocator ranges;
	};

	static constexpr u64 MaxBlockSize = 64ull << 20;

	VkDeviceMemory allocateMemory(const Request& request, u64 size, u8** outMapped);
	void           freeMemory(VkDeviceMemory memory, u8* mapped);

	std::vector<Block> m_pools[VK_MAX_MEMORY_TYPES * 2];
};

class MemoryAllocatorVK
{
public:

	void          init(bool hostVisible);
	MemoryBlockVK alloc(u64 size, u64 alignment);
	void          releaseBlocks(bool immediate);

	void addBlock(const MemoryBlockVK& block);

	MemoryBlockVK allocBlock(u64 blockSize);
	void          freeBlock(MemoryBlockVK block, bool immediate);

	DynamicArray<MemoryBlockVK> m_availableBlocks;
	DynamicArray<MemoryBlockVK> m_fullBlocks;
	bool                        m_hostVisible = false;

	static const u32 m_defaultBlockSize = 16 * 1024 * 1024;
	static const u32 m_maxIdleFrames    = 120;
};

struct DescriptorPoolVK
{
	RUSH_DISALLOW_COPY_AND_ASSIGN(DescriptorPoolVK)

	struct DescriptorsPerSetDesc
	{
		u16 staticUniformBuffers = 0;
		u16 dynamicUniformBuffers = 0;
		u16 samplers = 0;
		u16 sampledImages = 0;
		u16 storageImages = 0;
		u16 storageBuffers = 0;
		u16 storageTexelBuffers = 0;
		u16 accelerationStructures = 0;
	};

	DescriptorPoolVK() = default;
	DescriptorPoolVK(VkDevice vulkanDevice, const DescriptorsPerSetDesc& desc, u32 maxSets);
	DescriptorPoolVK(DescriptorPoolVK&& other) noexcept;
	~DescriptorPoolVK();
	void reset();

	VkDevice m_vulkanDevice = VK_NULL_HANDLE;
	VkDescriptorPool m_descriptorPool = VK_NULL_HANDLE;
};

class GfxDevice : public GfxRefCount
{
public:
	GfxDevice(Window* window, const GfxConfig& cfg);
	~GfxDevice();

	VkRenderPass  createRenderPass(const GfxPassDesc& desc);
	VkFramebuffer createFrameBuffer(const GfxPassDesc& desc, VkRenderPass renderPass);

	VkDescriptorSetLayout createDescriptorSetLayout(const GfxDescriptorSetDesc& desc,
		u32 resourceStageFlags,
		bool useDynamicUniformBuffers);

	DescriptorSetLayoutArray createDescriptorSetLayouts(const GfxShaderBindingDesc& desc, u32 resourceStageFlags);

	void          createSwapChain();
	bool          acquireBackBuffer();
	GfxTexture    backBufferTexture();

	void beginFrame();
	void endFrame();

	u32 memoryTypeFromProperties(u32 memoryTypeBits, VkFlags requiredFlags, VkFlags incompatibleFlags = 0);
	u32 uploadMemoryType(u32 memoryTypeBits);
	u32 readbackMemoryType(u32 memoryTypeBits, bool* outNonCoherent);

	void flushUploadContext(GfxContext* dependentContext = nullptr, bool waitForCompletion = false);

	void captureScreenshot(VkSemaphore signalSemaphore);

	struct FrameBufferKey
	{
		VkRenderPass renderPass;
		u32          depthBufferId;
		u32          colorBufferId[GfxPassDesc::MaxTargets];

		bool operator==(const FrameBufferKey& other) const
		{
			for (u32 i = 0; i < GfxPassDesc::MaxTargets; ++i)
			{
				if (colorBufferId[i] != other.colorBufferId[i])
				{
					return false;
				}
			}

			return depthBufferId == other.depthBufferId && renderPass == other.renderPass;
		}

		struct Hash
		{
			size_t operator()(const FrameBufferKey& k) const { return (size_t)k.renderPass; }
		};
	};

	struct RenderPassKey
	{
		GfxFormat    depthStencilFormat;
		GfxFormat    colorFormats[GfxPassDesc::MaxTargets];
		GfxPassFlags flags;
		u32 colorSampleCount = 0;
		u32 depthSampleCount = 0;

		bool operator==(const RenderPassKey& other) const
		{
			for (u32 i = 0; i < GfxPassDesc::MaxTargets; ++i)
			{
				if (colorFormats[i] != other.colorFormats[i])
				{
					return false;
				}
			}

			return flags == other.flags && depthStencilFormat == other.depthStencilFormat 
				&& colorSampleCount == other.colorSampleCount 
				&& depthSampleCount == other.depthSampleCount;
		}

		struct Hash
		{
			size_t operator()(const RenderPassKey& k) const
			{
				return (size_t)k.colorFormats[0] ^ (size_t)k.flags ^ (size_t)k.depthStencilFormat;
			}
		};
	};

	struct DescriptorSetLayoutKey
	{
		GfxDescriptorSetDesc desc;
		u32 resourceStageFlags = 0;
		bool useDynamicUniformBuffers = 0;

		bool operator==(const DescriptorSetLayoutKey& other) const
		{
			return desc == other.desc
				&& resourceStageFlags == other.resourceStageFlags
				&& useDynamicUniformBuffers == other.useDynamicUniformBuffers;
		}

		struct Hash
		{
			size_t operator()(const DescriptorSetLayoutKey& k) const
			{
				return size_t(hashFnv1a64(&k.desc, sizeof(k.desc)));
			}
		};
	};

	GfxConfig     m_cfg;
	GfxCapability m_caps;

	VkDebugUtilsMessengerEXT         m_debugMessenger = VK_NULL_HANDLE;
	VkInstance                       m_vulkanInstance = VK_NULL_HANDLE;
	VkDevice                         m_vulkanDevice   = VK_NULL_HANDLE;
	VkPhysicalDevice                 m_physicalDevice = VK_NULL_HANDLE;
	VkPhysicalDeviceProperties       m_physicalDeviceProps;
	char                             m_driverVersion[32] = {};
	VkPhysicalDeviceProperties2      m_physicalDeviceProps2 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2 };
	VkPhysicalDeviceFeatures2        m_physicalDeviceFeatures2 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2 };
	VkPhysicalDeviceRayTracingPipelineFeaturesKHR m_physicalDeviceRayTracingPipelineFeatures = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_FEATURES_KHR };
	VkPhysicalDeviceAccelerationStructureFeaturesKHR m_physicalDeviceAccelerationStructureFeatures = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR };
	VkPhysicalDeviceRayQueryFeaturesKHR m_physicalDeviceRayQueryFeatures = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR };
	VkPhysicalDeviceDescriptorIndexingFeatures m_physicalDeviceDescriptorIndexingFeatures = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES };
	VkPhysicalDeviceMeshShaderFeaturesNV m_nvMeshShaderFeatures = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_FEATURES_NV };
	VkPhysicalDeviceTimelineSemaphoreFeatures m_timelineSemaphoreFeatures = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES };
	VkPhysicalDeviceBufferDeviceAddressFeatures m_bufferDeviceAddressFeatures = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES };
	VkPhysicalDeviceShaderDrawParametersFeatures m_shaderDrawParametersFeatures = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_DRAW_PARAMETERS_FEATURES };
	VkPhysicalDeviceScalarBlockLayoutFeatures m_scalarBlockLayoutFeatures = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SCALAR_BLOCK_LAYOUT_FEATURES };
	VkPhysicalDeviceHostQueryResetFeatures m_hostQueryResetFeatures = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_HOST_QUERY_RESET_FEATURES };
	VkPhysicalDeviceSynchronization2Features m_synchronization2Features = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES };
	VkPhysicalDeviceMemoryProperties m_deviceMemoryProps = {};
	VkPhysicalDeviceAccelerationStructurePropertiesKHR m_accelerationStructureProps = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_PROPERTIES_KHR };
	VkPhysicalDeviceRayTracingPipelinePropertiesKHR m_rayTracingPipelineProps = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_PROPERTIES_KHR };
	VkPhysicalDeviceMeshShaderPropertiesNV m_nvMeshShaderProps = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_PROPERTIES_NV };
	VkPhysicalDeviceDescriptorIndexingProperties m_descriptorIndexingProperties = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_PROPERTIES };
	DynamicArray<MemoryTraitsVK>      m_memoryTraits;

	VkCommandPool m_graphicsCommandPool = VK_NULL_HANDLE;
	VkCommandPool m_computeCommandPool  = VK_NULL_HANDLE;
	VkCommandPool m_transferCommandPool = VK_NULL_HANDLE;

	VkPipelineCache m_pipelineCache = VK_NULL_HANDLE;

	VkSemaphore m_progressSemaphore = VK_NULL_HANDLE;
	u64         m_nextProgressId  = 1;

	std::unordered_map<FrameBufferKey, VkFramebuffer, FrameBufferKey::Hash> m_frameBuffers;

	std::mutex m_pipelineArchiveMutex;
	std::mutex m_pipelineObjectMutex;
	std::unordered_map<RenderPassKey, VkRenderPass, RenderPassKey::Hash>    m_renderPasses;
	std::unordered_map<DescriptorSetLayoutKey, VkDescriptorSetLayout, DescriptorSetLayoutKey::Hash> m_descriptorSetLayouts;
	std::unordered_map<VkDescriptorSetLayout, VkDescriptorUpdateTemplate> m_defaultSetTemplates;

	// bumped on resource destruction
	u64 m_resourceGeneration = 1;

	VkDescriptorUpdateTemplate getDefaultSetTemplate(VkDescriptorSetLayout layout, const GfxDescriptorSetDesc& desc);

	DynamicArray<VkPhysicalDevice>        m_physicalDevices;
	DynamicArray<VkQueueFamilyProperties> m_queueProps;

	VkQueue m_graphicsQueue = VK_NULL_HANDLE;
	VkQueue m_computeQueue  = VK_NULL_HANDLE;
	VkQueue m_transferQueue = VK_NULL_HANDLE;

	u32 m_graphicsQueueIndex = 0xFFFFFFFF;
	u32 m_computeQueueIndex  = 0xFFFFFFFF;
	u32 m_transferQueueIndex = 0xFFFFFFFF;

	DynamicArray<VkSemaphore> m_semaphorePool;
	VkSemaphore               allocSemaphore();
	void                      freeSemaphore(VkSemaphore x);

	// swap chain

	VkSwapchainKHR        m_swapChain                   = VK_NULL_HANDLE;
	VkSurfaceKHR          m_swapChainSurface            = VK_NULL_HANDLE;
	VkExtent2D            m_swapChainExtent             = VkExtent2D{0, 0};
	VkPresentModeKHR      m_swapChainPresentMode        = VK_PRESENT_MODE_MAX_ENUM_KHR;
	DynamicArray<VkImage> m_swapChainImages;
	// Per swap chain image: signaled by the frame's last submit, waited by present
	DynamicArray<VkSemaphore> m_renderCompleteSemaphores;
	u32                   m_swapChainIndex = 0;
	bool                  m_swapChainValid = false;
	bool                  m_surfaceLost    = false;
	bool                  m_swapChainSuboptimal = false;
	bool                  m_swapChainCopySupported = false;
	// This frame owns m_swapChainIndex and must present it
	bool                  m_backBufferAcquired = false;
	bool                  m_skipPresent = false;
	bool                  m_offscreenBackBufferUsed = false;

	DynamicArray<VkPresentModeKHR> m_availablePresentModes;

	GfxOwn<GfxTexture>               m_depthBufferTexture;
	DynamicArray<GfxOwn<GfxTexture>> m_swapChainTextures;
	// Back buffer passes render here in frames without an acquired image (skipped present, minimized)
	GfxOwn<GfxTexture>               m_offscreenBackBuffer;

	// resources

	struct Resources
	{
		ResourcePool<ShaderVK, UntypedResourceHandle>                   shaders;
		ResourcePool<BufferVK, GfxBuffer>                               buffers;
		ResourcePool<TextureVK, GfxTexture>                             textures;
		ResourcePool<SamplerVK, GfxSampler>                             samplers;
		ResourcePool<RenderPipelineVK, GfxRenderPipeline>               renderPipelines;
		ResourcePool<ComputePipelineVK, GfxComputePipeline>             computePipelines;
		ResourcePool<DescriptorSetVK, GfxDescriptorSet>                 descriptorSets;
		ResourcePool<RayTracingPipelineVK, GfxRayTracingPipeline>       rayTracingPipelines;
		ResourcePool<AccelerationStructureVK, GfxAccelerationStructure> accelerationStructures;
		ResourcePool<QueryPoolVK, GfxQueryPool>                         queryPools;
		ResourcePool<PipelineArchiveVK, GfxPipelineArchive>             pipelineArchives;
	};

	Resources m_resources;

	template <typename HandleType>
	static GfxOwn<HandleType> makeOwn(HandleType h) { return GfxOwn<HandleType>(h); }

	struct FrameData
	{
		FrameData();

		VkDescriptorPool currentDescriptorPool = VK_NULL_HANDLE;
		DynamicArray<DescriptorPoolVK> descriptorPools;
		DynamicArray<DescriptorPoolVK> availableDescriptorPools;

		u32           frameIndex             = ~0u;
		VkFence       lastGraphicsFence      = VK_NULL_HANDLE;
		GfxProgressId lastPresentProgressId;

		VkSemaphore presentCompleteSemaphore = VK_NULL_HANDLE;
		bool        presentCompleteSemaphoreWaited = false;
	};

	DynamicArray<FrameData> m_frameData;
	FrameData*              m_currentFrame = nullptr;
	u32                     m_frameDataIndex = 0;

	DynamicArray<DestructionEpoch> m_destructionEpochs;
	UniquePtr<DestructionQueueVK>  m_pendingDestructionQueue;

	MemoryAllocatorVK m_transientLocalAllocator;
	MemoryAllocatorVK m_transientHostAllocator;
	DeviceMemoryVK    m_deviceMemory;

	u32 m_uniqueResourceCounter = 1;
	u32 m_frameCount            = 0;
	u64 m_imageLayoutChanges    = 0;

	GfxStats m_stats;


	struct TimingCommandBuffer
	{
		u32            beginQuery = GfxTimingInvalidIndex;
		u32            endQuery   = GfxTimingInvalidIndex;
		GfxContextType queue      = GfxContextType::Graphics;
	};

	struct TimingFrame : GfxTimingFrame
	{
		void reset() override;

		u64 lastProgress = 0; // the frame is complete once the progress semaphore reaches it

		DynamicArray<GfxTimingBlock> queryBlocks;
		DynamicArray<u32> boundaryQueries;
		DynamicArray<TimingCommandBuffer> commandBuffers;
	};

	static constexpr u32 QueryBlockSize = 512;
	static constexpr u32 MaxQueryBlocks = 64;

	TimingFrame* timingFrame() const { return static_cast<TimingFrame*>(m_timing.current()); }
	bool scopesTimed(GfxContext* ctx) const;
	u32  writeTimestamp(GfxContext* ctx);
	u32  timingBoundary(GfxContext* ctx);
	void pollTiming();
	void resolveTimingFrame(TimingFrame& frame);
	bool calibrateTimestamps();

	GfxTimingCollector        m_timing{[]() -> GfxTimingFrame* { return new TimingFrame; }};
	DynamicArray<VkQueryPool> m_queryBlocks;
	DynamicArray<u32>         m_freeQueryBlocks;
	bool                      m_hostQueryReset   = false;
	bool                      m_synchronization2 = false;
	u32                       m_timestampValidBits[u32(GfxContextType::count)] = {};
	double                    m_timestampPeriod  = 1.0;

	// GPU ticks to steady clock ns: calibrated, or estimated from completion times
	PFN_vkGetCalibratedTimestampsKHR m_getCalibratedTimestamps = nullptr;
	VkTimeDomainKHR m_hostTimeDomain   = VK_TIME_DOMAIN_DEVICE_KHR;
	bool            m_clockCalibrated  = false;
	u64             m_clockGpu         = 0;
	u64             m_clockCpuNs       = 0;
	bool            m_clockEstimated   = false;
	u32             m_framesSinceCalibration = 0;

	GfxContext* m_currentUploadContext = nullptr;

	DynamicArray<GfxContext*> m_freeContexts[u32(GfxContextType::count)];

	u32 m_presentInterval            = 1;
	u32 m_desiredPresentInterval     = m_presentInterval;

	GfxPresentMode m_desiredPresentMode   = GfxPresentMode::Fifo;
	GfxPresentMode m_requestedPresentMode = GfxPresentMode::Fifo;
	u32 m_desiredSwapChainImageCount = 2;

	VkPhysicalDevicePresentId2FeaturesKHR    m_presentId2Features    = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_2_FEATURES_KHR};
	VkPhysicalDevicePresentTimingFeaturesEXT m_presentTimingFeatures = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_TIMING_FEATURES_EXT};
	bool m_surfaceCapabilities2 = false;
	bool                  m_swapChainPresentId   = false;
	VkPresentStageFlagsEXT m_swapChainTimingStage = 0;
	bool                   m_swapChainRelativePresent = false;
	u64                    m_minPresentDurationNs = 0;
	u64                    m_swapChainFirstPresentId = 1;
	u64                    m_nextPresentId  = 1;
	u64                    m_lastPresentId  = 0;
	static constexpr u32   PresentTimingPollSize = 16;
	static constexpr u32   InitialPresentTimingQueueSize = 64;
	static constexpr u32   MaxPresentTimingQueueSize = 512;
	u32                    m_presentTimingQueueSize = InitialPresentTimingQueueSize;
	u32                    m_timedPresentsOutstanding = 0;
	VkTimeDomainKHR m_presentTimeDomain   = VK_TIME_DOMAIN_MAX_ENUM_KHR;
	u64             m_presentTimeDomainId = 0;
	u64             m_presentTimeDomainsCounter = ~0ull;
	u64             m_timingPropertiesCounter   = ~0ull;
	s64             m_presentDomainToSteadyNs   = 0;
	u32             m_framesSincePresentCalibration = 0;
	bool            m_presentDomainCalibrated       = false;
	GfxDisplayTiming m_displayTiming;
	u64             m_loggedRefreshNs         = 0;
	VkTimeDomainKHR m_loggedPresentTimeDomain = VK_TIME_DOMAIN_MAX_ENUM_KHR;
	DynamicArray<GfxPresentTiming> m_presentTimings;
	void createPresentTiming();
	bool reservePresentTimingSlot();
	void pollPresentTimings();
	void refreshPresentTimeDomain(u64 domainsCounter);
	u64  presentTimeToSteadyNs(u64 time) const;

	Window*             m_window = nullptr;
	WindowEventListener m_resizeEvents;

	GfxScreenshotCallback m_pendingScreenshotCallback = nullptr;
	void*                 m_pendingScreenshotUserData = nullptr;
	struct PendingScreenshot
	{
		VkDeviceMemory memory = VK_NULL_HANDLE;
		VkBuffer buffer = VK_NULL_HANDLE;
		void* mapped = nullptr;
		bool nonCoherent = false;
		Tuple2u size = {};
		GfxFormat format = GfxFormat_Unknown;
		GfxContext* context = nullptr;
		bool active = false;
	};

	PendingScreenshot m_pendingScreenshot;

	struct SupportedExtensions
	{
		bool AMD_negative_viewport_height         = false;
		bool AMD_shader_explicit_vertex_parameter = false;
		bool EXT_descriptor_indexing              = false;
		bool EXT_sample_locations                 = false;
		bool KHR_buffer_device_address            = false;
		bool KHR_deferred_host_operations         = false;
		bool KHR_maintenance1                     = false;
		bool KHR_pipeline_binary                  = false;
		bool KHR_pipeline_library                 = false;
		bool KHR_ray_tracing                      = false;
		bool KHR_ray_query                        = false;
		bool NV_framebuffer_mixed_samples         = false;
		bool NV_geometry_shader_passthrough       = false;
		bool NV_mesh_shader                       = false;
		bool KHR_portability_subset               = false;
		bool EXT_swapchain_colorspace             = false;
		bool EXT_hdr_metadata                     = false;
		bool KHR_present_id2                      = false;
		bool EXT_present_timing                   = false;
	} m_supportedExtensions;

	GfxOutputMode m_outputMode              = GfxOutputMode::SDR;
	GfxOutputMode m_desiredOutputMode       = GfxOutputMode::SDR;
	float         m_hdrMaxLuminanceNits     = 1000.0f;
	float         m_hdrMaxFrameAverageNits  = 400.0f;
	void          applyHdrMetadata();

	bool m_useNegativeViewport = false;
};

struct ClearParamsVK
{
	bool      clearColor        = false;
	bool      clearDepthStencil = false;
	ColorRGBA color             = ColorRGBA::Black();
	float     depth             = 1.0f;
	u32       stencil           = 0;

	VkClearValue getClearColor() const
	{
		VkClearValue result;
		result.color.float32[0] = color.r;
		result.color.float32[1] = color.g;
		result.color.float32[2] = color.b;
		result.color.float32[3] = color.a;
		return result;
	}

	VkClearValue getClearDepthStencil() const
	{
		VkClearValue result;
		result.depthStencil.depth   = depth;
		result.depthStencil.stencil = stencil;
		return result;
	}
};

class GfxContext : public GfxRefCount
{
public:

	RUSH_DISALLOW_COPY_AND_ASSIGN(GfxContext)

	enum
	{
		MaxTextures        = 64,
		MaxStorageImages   = 64,
		MaxVertexStreams   = 8,
		MaxConstantBuffers = 4,
		MaxStorageBuffers  = 64,
		MaxDescriptorSets  = GfxShaderBindingDesc::MaxDescriptorSets,
		MaxAccelerationStructures = 1, // TODO: support binding multiple RTASes
	};

	GfxContext(GfxDevice* device, GfxContextType contextType = GfxContextType::Graphics);
	~GfxContext();

	void setName(const char* name) { m_name = name; }

	void beginBuild();
	void endBuild();
	void submit(VkQueue queue, VkSemaphore timelineSemaphore = VK_NULL_HANDLE, u64 timelineValue = 0,
	    VkSemaphore binarySemaphore = VK_NULL_HANDLE);
	void split();
	void addDependency(VkSemaphore waitSemaphore, VkPipelineStageFlags waitDstStageMask);

	// TODO: buffer barriers!
	VkImageLayout addImageBarrier(VkImage image, VkImageLayout nextLayout, VkImageLayout currentLayout,
	    VkImageSubresourceRange* subresourceRange = nullptr, bool force = false);
	void addBufferBarrier(GfxBuffer h, VkAccessFlagBits srcAccess, VkAccessFlagBits dstAccess,
	    VkPipelineStageFlagBits srcStage, VkPipelineStageFlagBits dstStage);
	void flushBarriers();
	void transitionDescriptorSetImages(DescriptorSetVK& ds, bool rebound);

	void beginRenderPass(const GfxPassDesc& desc);
	void endRenderPass();
	void resolveImage(GfxTextureArg src, GfxTextureArg dst);

	void applyState();
	void writeDefaultDescriptorSet(PipelineBaseVK& pipelineBase, const GfxDescriptorSetDesc& desc, VkDescriptorSet targetSet);

	VkFence             m_fence                = VK_NULL_HANDLE;
	VkCommandBuffer     m_commandBuffer        = VK_NULL_HANDLE;
	VkDescriptorSet     m_currentDescriptorSet = VK_NULL_HANDLE;
	VkPipelineBindPoint m_currentBindPoint     = VK_PIPELINE_BIND_POINT_MAX_ENUM;

	bool        m_isActive = false;
	const char* m_name     = "";

	// Bumped by commands that do GPU work: boundaries with nothing between them share a timestamp
	u64             m_workSerial         = 0;
	u64             m_lastBoundarySerial = ~0ull;
	u32             m_lastBoundary       = GfxTimingInvalidIndex;
	u64             m_lastBoundaryFrame  = ~0ull;
	u64             m_timingFrame        = ~0ull; // frame that holds this command buffer's begin timestamp
	u32             m_timingBeginQuery   = GfxTimingInvalidIndex;
	bool            m_passScope          = false;
	bool            m_passLabel          = false;

	// Debug labels, closed at the end of each command buffer and reopened in the next
	DynamicArray<String> m_labels;
	void beginLabel(const char* name);
	void endLabel();

	enum DirtyStateFlag
	{
		DirtyStateFlag_RenderPipeline         = 1 << 0,
		DirtyStateFlag_ComputePipeline        = 1 << 1,
		DirtyStateFlag_VertexBuffer           = 1 << 2,
		DirtyStateFlag_IndexBuffer            = 1 << 3,
		DirtyStateFlag_Texture                = 1 << 4,
		DirtyStateFlag_Sampler                = 1 << 8,
		DirtyStateFlag_ConstantBuffer         = 1 << 9,
		DirtyStateFlag_StorageImage           = 1 << 10,
		DirtyStateFlag_StorageBuffer          = 1 << 11,
		DirtyStateFlag_AccelerationStructure  = 1 << 12,
		DirtyStateFlag_ConstantBufferOffset   = 1 << 13,
		DirtyStateFlag_DescriptorSet          = 1 << 14,

		DirtyStateFlag_Descriptors = DirtyStateFlag_ConstantBuffer | DirtyStateFlag_Texture | DirtyStateFlag_Sampler |
		                             DirtyStateFlag_StorageImage | DirtyStateFlag_StorageBuffer |
		                             DirtyStateFlag_ConstantBufferOffset | DirtyStateFlag_AccelerationStructure,
		DirtyStateFlag_Pipeline = DirtyStateFlag_RenderPipeline | DirtyStateFlag_ComputePipeline,
	};

	u32 m_dirtyState = 0xFFFFFFFF;

	struct PendingState
	{
		GfxRenderPipeline        renderPipeline;
		GfxComputePipeline       computePipeline;
		GfxRayTracingPipeline    rayTracingPipeline;
		GfxBuffer                vertexBuffer[MaxVertexStreams];
		GfxBuffer                indexBuffer;
		GfxBuffer                constantBuffers[MaxConstantBuffers];
		GfxTexture               textures[MaxTextures];
		GfxSampler               samplers[MaxTextures];
		GfxTexture               storageImages[MaxStorageImages];
		GfxBuffer                storageBuffers[MaxStorageBuffers];
		GfxAccelerationStructure accelerationStructure;
		u32                      constantBufferOffsets[MaxConstantBuffers] = {};
		u32                      vertexBufferOffsets[MaxVertexStreams]     = {};
		u32                      indexBufferOffset                         = 0;
		GfxFormat                indexBufferFormat                         = GfxFormat_Unknown;
		GfxDescriptorSet         descriptorSets[MaxDescriptorSets]         = {};

		// Unique IDs of the resources above: a handle can be reused while it is still bound here
		u32 pipelineId                            = 0;
		u32 vertexBufferIds[MaxVertexStreams]     = {};
		u32 indexBufferId                         = 0;
		u32 constantBufferIds[MaxConstantBuffers] = {};
		u32 textureIds[MaxTextures]               = {};
		u32 samplerIds[MaxTextures]               = {};
		u32 storageImageIds[MaxStorageImages]     = {};
		u32 storageBufferIds[MaxStorageBuffers]   = {};
		u32 accelerationStructureId               = 0;
	} m_pending;

	VkPipeline m_activePipeline = VK_NULL_HANDLE;

	struct DefaultSetTemplateData
	{
		VkDescriptorBufferInfo     constantBuffers[MaxConstantBuffers];
		VkDescriptorImageInfo      samplers[MaxTextures];
		VkDescriptorImageInfo      textures[MaxTextures];
		VkDescriptorImageInfo      storageImages[MaxStorageImages];
		VkDescriptorBufferInfo     storageBuffers[MaxStorageBuffers];
		VkBufferView               texelBuffers[MaxStorageBuffers];
		VkAccelerationStructureKHR accelerationStructures[MaxAccelerationStructures];
	} m_defaultSetData;

	// bitmasks of m_defaultSetData entries that don't need refilling
	u64 m_validSamplerMask          = 0;
	u64 m_validTextureMask          = 0;
	u64 m_validStorageImageMask     = 0;
	u64 m_defaultSetDataGeneration  = 0;
	u32 m_defaultSetDataStorageImageCount = 0;
	u64 m_checkedImageLayoutChanges = ~0ull;

	VkDescriptorSetLayout m_currentDescriptorSetLayout = VK_NULL_HANDLE;
	VkBuffer              m_currentDescriptorSetConstantBuffers[MaxConstantBuffers] = {};
	VkDeviceSize          m_currentDescriptorSetConstantBufferRanges[MaxConstantBuffers] = {};

	ClearParamsVK m_pendingClear;
	bool          m_isRenderPassActive = false;

	VkFramebuffer m_currentFrameBuffer = VK_NULL_HANDLE;
	VkRenderPass  m_currentRenderPass  = VK_NULL_HANDLE;
	GfxPassDesc   m_currentRenderPassDesc;
	u32           m_currentColorAttachmentCount = 0;
	u32           m_currentColorSampleCount = 0;
	u32           m_currentDepthSampleCount = 0;

	VkRect2D m_currentRenderRect = {};

	VkSemaphore m_completionSemaphore    = VK_NULL_HANDLE;
	bool        m_useCompletionSemaphore = false;

	DynamicArray<VkSemaphore>          m_waitSemaphores;
	DynamicArray<VkPipelineStageFlags> m_waitDstStageMasks;

	GfxContextType m_type = GfxContextType::Graphics;

	u32 m_lastUsedFrame = ~0u;

	struct PendingBarriers
	{
		u32                                 srcStageMask    = 0; // VkPipelineStageFlagBits
		u32                                 dstStageMask    = 0; // VkPipelineStageFlagBits
		u32                                 dependencyFlags = 0;
		DynamicArray<VkImageMemoryBarrier>  imageBarriers;
		DynamicArray<VkBufferMemoryBarrier> bufferBarriers;
	} m_pendingBarriers;

	struct BufferCopyCommand
	{
		VkBuffer     srcBuffer;
		VkBuffer     dstBuffer;
		VkBufferCopy region;
	};

	DynamicArray<BufferCopyCommand> m_pendingBufferUploads;
	DynamicArray<BufferCopyCommand> m_openBufferUpdates;

	GfxDevice* m_device = nullptr;
	VkDevice m_vulkanDevice = VK_NULL_HANDLE;
};


void Gfx_vkBufferMemoryBarrier(GfxContext* ctx, GfxBuffer h, VkAccessFlagBits srcAccess, VkAccessFlagBits dstAccess,
    VkPipelineStageFlagBits srcStage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
    VkPipelineStageFlagBits dstStage = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT);

void Gfx_vkExecutionBarrier(GfxContext* ctx, VkPipelineStageFlagBits srcStage, VkPipelineStageFlagBits dstStage);

void Gfx_vkFlushMappedBuffer(GfxBuffer h);
void Gfx_vkFlushBarriers(GfxContext* ctx);

VkFormat Gfx_vkConvertFormat(GfxFormat format);

const char* toString(VkResult value);

}

#endif
