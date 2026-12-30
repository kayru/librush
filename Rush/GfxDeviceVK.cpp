#include "GfxDeviceVK.h"

#if RUSH_RENDER_API == RUSH_RENDER_API_VK

#include "UtilLog.h"
#include "UtilString.h"
#include "Window.h"
#include "UtilImage.h"

#include <algorithm>
#include <bit>
#include <string>
#include <variant>

#if defined(RUSH_PLATFORM_WINDOWS)
#include <Windows.h> // GetModuleHandle(), QueryPerformanceCounter()
#else
#include <time.h>
#endif

#if defined(RUSH_PLATFORM_MAC)
#include <vulkan/vulkan_metal.h>
#include "WindowApple.h"
#endif

#include <stdlib.h>
#include <string.h>

namespace Rush
{

static_assert(sizeof(GfxRayTracingInstanceDesc) == sizeof(VkAccelerationStructureInstanceKHR));
static_assert(u32(GfxRayTracingInstanceFlags::TriangleCullDisable) == VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR);
static_assert(u32(GfxRayTracingInstanceFlags::TriangleFlipFacing) == VK_GEOMETRY_INSTANCE_TRIANGLE_FLIP_FACING_BIT_KHR);
static_assert(u32(GfxRayTracingInstanceFlags::ForceOpaque) == VK_GEOMETRY_INSTANCE_FORCE_OPAQUE_BIT_KHR);
static_assert(u32(GfxRayTracingInstanceFlags::ForceNonOpaque) == VK_GEOMETRY_INSTANCE_FORCE_NO_OPAQUE_BIT_KHR);

class GfxDevice;
class GfxContext;

static GfxDevice*  g_device       = nullptr;
static GfxContext* g_context      = nullptr;
static VkDevice    g_vulkanDevice = VK_NULL_HANDLE;
static VkAllocationCallbacks* g_allocationCallbacks = nullptr;

static PFN_vkDebugMarkerSetObjectTagEXT      vkDebugMarkerSetObjectTag         = VK_NULL_HANDLE;
static PFN_vkDebugMarkerSetObjectNameEXT     vkDebugMarkerSetObjectName        = VK_NULL_HANDLE;
static PFN_vkGetPhysicalDeviceProperties2KHR vkGetPhysicalDeviceProperties2KHR = VK_NULL_HANDLE;

#if defined(RUSH_PLATFORM_MAC)
static PFN_vkCreateMetalSurfaceEXT              vkCreateMetalSurfaceEXT             = VK_NULL_HANDLE;
// TODO: use MVK extensions to tweak its configuration
// static PFN_vkGetMoltenVKConfigurationMVK        vkGetMoltenVKConfigurationMVK       = VK_NULL_HANDLE;
// static PFN_vkSetMoltenVKConfigurationMVK        vkSetMoltenVKConfigurationMVK       = VK_NULL_HANDLE;
// static PFN_vkGetPhysicalDeviceMetalFeaturesMVK  vkGetPhysicalDeviceMetalFeaturesMVK = VK_NULL_HANDLE;
#endif

#if defined(_WIN32) && defined(_M_X64)
#define RUSH_PIPELINE_KEY_WRAPPER 1
extern "C" VkResult GetPipelineKeyKHR(VkDevice device, const VkPipelineCreateInfoKHR* info, VkPipelineBinaryKeyKHR* key,
    PFN_vkGetPipelineKeyKHR function); // GfxDeviceVKWin64.asm
#else
#define RUSH_PIPELINE_KEY_WRAPPER 0
#endif

#define V(x)                                                                                                           \
	{                                                                                                                  \
		auto s = x;                                                                                                    \
		RUSH_UNUSED(s);                                                                                                \
		RUSH_ASSERT_MSG(s == VK_SUCCESS, #x " returned code %d (%s)", s, toString(s));                                 \
	}

inline void* offsetPtr(void* p, size_t offset) { return static_cast<char*>(p) + offset; }

static GfxContext* allocateContext(GfxContextType type, const char* name);
static GfxContext* getUploadContext();
static u32         aspectFlagsFromFormat(GfxFormat format);

template <typename HandleType, typename ObjectType, typename PoolHandleType, typename ObjectTypeDeduced>
GfxOwn<HandleType> retainResourceT(ResourcePool<ObjectType, PoolHandleType>& pool, ObjectTypeDeduced&& object)
{
	RUSH_ASSERT(object.getId() != 0);
	auto handle = pool.push(std::forward<ObjectType>(object));
	pool[handle].addReference();
	return GfxDevice::makeOwn(HandleType(handle));
}

template <typename HandleType, typename ObjectType, typename ObjectTypeDeduced>
GfxOwn<HandleType> retainResource(ResourcePool<ObjectType, HandleType>& pool, ObjectTypeDeduced&& object)
{
	return retainResourceT<HandleType>(pool, std::forward<ObjectType>(object));
}

template <typename HandleType, typename ObjectType, typename PoolHandleType>
void releaseResource(ResourcePool<ObjectType, PoolHandleType>& pool, HandleType handle)
{
	if (!handle.valid())
		return;

	auto& t = pool[handle];
	if (t.removeReference() > 1)
		return;

	t.destroy();
	++g_device->m_resourceGeneration;

	pool.remove(handle);
}

template <typename ObjectType, typename HandleType>
static u32 getUniqueId(const ResourcePool<ObjectType, HandleType>& pool, HandleType handle)
{
	return handle.valid() ? pool[handle].getId() : 0;
}

static DynamicArray<VkSurfaceFormatKHR> enumerateSurfaceFormats(VkPhysicalDevice physicalDevice, VkSurfaceKHR surface)
{
	u32 count = 0;

	V(vkGetPhysicalDeviceSurfaceFormatsKHR(physicalDevice, surface, &count, nullptr));
	DynamicArray<VkSurfaceFormatKHR> enumerated(count);

	V(vkGetPhysicalDeviceSurfaceFormatsKHR(physicalDevice, surface, &count, enumerated.data()));

	return enumerated;
}

static DynamicArray<VkLayerProperties> enumarateInstanceLayers()
{
	u32 count = 0;

	V(vkEnumerateInstanceLayerProperties(&count, nullptr));
	DynamicArray<VkLayerProperties> enumerated(count);

	V(vkEnumerateInstanceLayerProperties(&count, enumerated.data()));

	return enumerated;
}

static DynamicArray<VkExtensionProperties> enumerateInstanceExtensions()
{
	u32 count = 0;

	V(vkEnumerateInstanceExtensionProperties(nullptr, &count, nullptr));
	DynamicArray<VkExtensionProperties> enumerated(count);

	V(vkEnumerateInstanceExtensionProperties(nullptr, &count, enumerated.data()));

	return enumerated;
}

static DynamicArray<VkExtensionProperties> enumerateDeviceExtensions(VkPhysicalDevice physicalDevice)
{
	u32 count = 0;

	V(vkEnumerateDeviceExtensionProperties(physicalDevice, nullptr, &count, nullptr));
	DynamicArray<VkExtensionProperties> enumerated(count);

	V(vkEnumerateDeviceExtensionProperties(physicalDevice, nullptr, &count, enumerated.data()));

	return enumerated;
}

static void debugRegister(u64 p, VkObjectType objectType, const char* name)
{
	if (vkSetDebugUtilsObjectNameEXT)
	{
		VkDebugUtilsObjectNameInfoEXT nameInfo = {VK_STRUCTURE_TYPE_DEBUG_UTILS_OBJECT_NAME_INFO_EXT};

		nameInfo.objectHandle = p;
		nameInfo.objectType   = objectType;
		nameInfo.pObjectName  = name;

		vkSetDebugUtilsObjectNameEXT(g_vulkanDevice, &nameInfo);
	}

	if (vkDebugMarkerSetObjectNameEXT)
	{
		VkDebugMarkerObjectNameInfoEXT nameInfo = {VK_STRUCTURE_TYPE_DEBUG_MARKER_OBJECT_NAME_INFO_EXT};

		nameInfo.object      = p;
		nameInfo.objectType  = (VkDebugReportObjectTypeEXT)objectType;
		nameInfo.pObjectName = name;

		vkDebugMarkerSetObjectNameEXT(g_vulkanDevice, &nameInfo);
	}
}

static void debugRegister(VkImage p, const char* name) { debugRegister((u64)p, VK_OBJECT_TYPE_IMAGE, name); }
static void debugRegister(VkBuffer p, const char* name) { debugRegister((u64)p, VK_OBJECT_TYPE_BUFFER, name); }
static void debugRegister(VkFence p, const char* name) { debugRegister((u64)p, VK_OBJECT_TYPE_FENCE, name); }
static void debugRegister(VkSemaphore p, const char* name) { debugRegister((u64)p, VK_OBJECT_TYPE_SEMAPHORE, name); }


VKAPI_ATTR VkBool32 VKAPI_CALL debugMessengerCallback(VkDebugUtilsMessageSeverityFlagBitsEXT severityFlags,
    VkDebugUtilsMessageTypeFlagsEXT types, const VkDebugUtilsMessengerCallbackDataEXT* data, void* userData)
{
	enum Severity
	{
		Severity_Ignore,
		Severity_Message,
		Severity_Warning,
		Severity_Error,
	};

	const char* id      = data->pMessageIdName ? data->pMessageIdName : "";
	const char* message = data->pMessage ? data->pMessage : "";

	Severity severity = Severity_Ignore;
	if (severityFlags & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT)
	{
		severity = Severity_Error;
	}
	else if (severityFlags & VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT)
	{
		severity = Severity_Warning;
	}
	else if (severityFlags & VK_DEBUG_UTILS_MESSAGE_SEVERITY_INFO_BIT_EXT)
	{
		severity = Severity_Message;
	}

	// Unread vertex attributes and stage outputs: shared formats and shaders, harmless
	if (strstr(id, "Shader-OutputNotConsumed"))
	{
		severity = Severity_Ignore;
	}

	switch (severity)
	{
	default:
	case Severity_Ignore: break;
	case Severity_Message: RUSH_LOG("Vulkan debug: [%s] %s", id, message); break;
	case Severity_Warning: RUSH_LOG_WARNING("Vulkan debug: [%s] %s", id, message); break;
	case Severity_Error: RUSH_LOG_ERROR("Vulkan debug: [%s] %s", id, message); break;
	}

	return VK_FALSE;
}

static VkImageLayout convertImageLayout(GfxResourceState state)
{
	switch (state)
	{
	default:
	case GfxResourceState_Undefined: return VK_IMAGE_LAYOUT_UNDEFINED;
	case GfxResourceState_General: return VK_IMAGE_LAYOUT_GENERAL;
	case GfxResourceState_RenderTarget: return VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
	case GfxResourceState_DepthStencilTarget: return VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
	case GfxResourceState_DepthStencilTargetReadOnly: return VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
	case GfxResourceState_ShaderRead: return VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
	case GfxResourceState_TransferSrc: return VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
	case GfxResourceState_TransferDst: return VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
	case GfxResourceState_Preinitialized: return VK_IMAGE_LAYOUT_PREINITIALIZED;
	case GfxResourceState_Present: return VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
	case GfxResourceState_SharedPresent: return VK_IMAGE_LAYOUT_SHARED_PRESENT_KHR;
	}
}

static VkCompareOp convertCompareFunc(GfxCompareFunc compareFunc)
{
	switch (compareFunc)
	{
	case GfxCompareFunc::Less: return VK_COMPARE_OP_LESS;
	case GfxCompareFunc::Equal: return VK_COMPARE_OP_EQUAL;
	case GfxCompareFunc::LessEqual: return VK_COMPARE_OP_LESS_OR_EQUAL;
	case GfxCompareFunc::Greater: return VK_COMPARE_OP_GREATER;
	case GfxCompareFunc::NotEqual: return VK_COMPARE_OP_NOT_EQUAL;
	case GfxCompareFunc::GreaterEqual: return VK_COMPARE_OP_GREATER_OR_EQUAL;
	case GfxCompareFunc::Always: return VK_COMPARE_OP_ALWAYS;
	case GfxCompareFunc::Never: return VK_COMPARE_OP_NEVER;
	default: RUSH_LOG_ERROR("Unexpected compare function"); return VK_COMPARE_OP_NEVER;
	}
}

static VkFilter convertFilter(GfxTextureFilter filter)
{
	switch (filter)
	{
	case GfxTextureFilter::Point: return VK_FILTER_NEAREST;
	case GfxTextureFilter::Linear: return VK_FILTER_LINEAR;
	default: RUSH_LOG_ERROR("Unexpected filter"); return VK_FILTER_NEAREST;
	}
}

static VkSamplerMipmapMode convertMipmapMode(GfxTextureFilter mip)
{
	switch (mip)
	{
	case GfxTextureFilter::Point: return VK_SAMPLER_MIPMAP_MODE_NEAREST;
	case GfxTextureFilter::Linear: return VK_SAMPLER_MIPMAP_MODE_LINEAR;
	default: RUSH_LOG_ERROR("Unexpected mipmap mode"); return VK_SAMPLER_MIPMAP_MODE_NEAREST;
	}
}

static VkSamplerAddressMode convertSamplerAddressMode(GfxTextureWrap mode)
{
	switch (mode)
	{
	case GfxTextureWrap::Wrap: return VK_SAMPLER_ADDRESS_MODE_REPEAT;
	case GfxTextureWrap::Mirror: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
	case GfxTextureWrap::Clamp: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
	default: RUSH_LOG_ERROR("Unexpected wrap mode"); return VK_SAMPLER_ADDRESS_MODE_REPEAT;
	}
}

static VkBlendFactor convertBlendParam(GfxBlendParam blendParam)
{
	switch (blendParam)
	{
	default: RUSH_LOG_ERROR("Unexpected blend factor"); return VK_BLEND_FACTOR_ZERO;
	case GfxBlendParam::Zero: return VK_BLEND_FACTOR_ZERO;
	case GfxBlendParam::One: return VK_BLEND_FACTOR_ONE;
	case GfxBlendParam::SrcColor: return VK_BLEND_FACTOR_SRC_COLOR;
	case GfxBlendParam::InvSrcColor: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
	case GfxBlendParam::SrcAlpha: return VK_BLEND_FACTOR_SRC_ALPHA;
	case GfxBlendParam::InvSrcAlpha: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
	case GfxBlendParam::DestAlpha: return VK_BLEND_FACTOR_DST_ALPHA;
	case GfxBlendParam::InvDestAlpha: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
	case GfxBlendParam::DestColor: return VK_BLEND_FACTOR_DST_COLOR;
	case GfxBlendParam::InvDestColor: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
	case GfxBlendParam::Src1Color: return VK_BLEND_FACTOR_SRC1_COLOR;
	case GfxBlendParam::InvSrc1Color: return VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR;
	case GfxBlendParam::Src1Alpha: return VK_BLEND_FACTOR_SRC1_ALPHA;
	case GfxBlendParam::InvSrc1Alpha: return VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA;
	}
}

static VkBlendOp convertBlendOp(GfxBlendOp blendOp)
{
	switch (blendOp)
	{
	default: RUSH_LOG_ERROR("Unexpected blend operation"); return VK_BLEND_OP_ADD;
	case GfxBlendOp::Add: return VK_BLEND_OP_ADD;
	case GfxBlendOp::Subtract: return VK_BLEND_OP_SUBTRACT;
	case GfxBlendOp::RevSubtract: return VK_BLEND_OP_REVERSE_SUBTRACT;
	case GfxBlendOp::Min: return VK_BLEND_OP_MIN;
	case GfxBlendOp::Max: return VK_BLEND_OP_MAX;
	}
}

static VkPrimitiveTopology convertPrimitiveType(GfxPrimitive primitiveType)
{
	switch (primitiveType)
	{
	default: RUSH_LOG_ERROR("Unexpected primitive type"); return VK_PRIMITIVE_TOPOLOGY_MAX_ENUM;
	case GfxPrimitive::PointList: return VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
	case GfxPrimitive::LineList: return VK_PRIMITIVE_TOPOLOGY_LINE_LIST;
	case GfxPrimitive::LineStrip: return VK_PRIMITIVE_TOPOLOGY_LINE_STRIP;
	case GfxPrimitive::TriangleList: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
	case GfxPrimitive::TriangleStrip: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
	}
}

static VkSampleCountFlagBits convertSampleCount(u32 samples)
{
	switch (samples)
	{
	default: RUSH_LOG_ERROR("Unexpected sample count"); return VK_SAMPLE_COUNT_1_BIT;
	case 1: return VK_SAMPLE_COUNT_1_BIT;
	case 2: return VK_SAMPLE_COUNT_2_BIT;
	case 4: return VK_SAMPLE_COUNT_4_BIT;
	case 8: return VK_SAMPLE_COUNT_8_BIT;
	case 16: return VK_SAMPLE_COUNT_16_BIT;
	case 32: return VK_SAMPLE_COUNT_32_BIT;
	case 64: return VK_SAMPLE_COUNT_64_BIT;
	};
}

static VkPresentModeKHR toVkPresentMode(GfxPresentMode mode)
{
	switch (mode)
	{
	case GfxPresentMode::FifoRelaxed: return VK_PRESENT_MODE_FIFO_RELAXED_KHR;
	case GfxPresentMode::Mailbox: return VK_PRESENT_MODE_MAILBOX_KHR;
	case GfxPresentMode::Immediate: return VK_PRESENT_MODE_IMMEDIATE_KHR;
	default: return VK_PRESENT_MODE_FIFO_KHR;
	}
}

static GfxPresentMode fromVkPresentMode(VkPresentModeKHR mode)
{
	switch (mode)
	{
	case VK_PRESENT_MODE_FIFO_RELAXED_KHR: return GfxPresentMode::FifoRelaxed;
	case VK_PRESENT_MODE_MAILBOX_KHR: return GfxPresentMode::Mailbox;
	case VK_PRESENT_MODE_IMMEDIATE_KHR: return GfxPresentMode::Immediate;
	default: return GfxPresentMode::Fifo;
	}
}

static VkFormat convertFormat(GfxFormat format)
{
	switch (format)
	{
	case GfxFormat_Unknown: return VK_FORMAT_UNDEFINED;
	case GfxFormat_R8_Unorm: return VK_FORMAT_R8_UNORM;
	case GfxFormat_RG8_Unorm: return VK_FORMAT_R8G8_UNORM;
	case GfxFormat_R16_Float: return VK_FORMAT_R16_SFLOAT;
	case GfxFormat_R16_Uint: return VK_FORMAT_R16_UINT;
	case GfxFormat_RG16_Float: return VK_FORMAT_R16G16_SFLOAT;
	case GfxFormat_RGBA16_Float: return VK_FORMAT_R16G16B16A16_SFLOAT;
	case GfxFormat_RGBA16_Unorm: return VK_FORMAT_R16G16B16A16_UNORM;
	case GfxFormat_RGBA32_Float: return VK_FORMAT_R32G32B32A32_SFLOAT;
	case GfxFormat_RGB32_Float: return VK_FORMAT_R32G32B32_SFLOAT;
	case GfxFormat_BGRA8_Unorm: return VK_FORMAT_B8G8R8A8_UNORM;
	case GfxFormat_RGBA8_Unorm: return VK_FORMAT_R8G8B8A8_UNORM;
	case GfxFormat_BGRA8_sRGB: return VK_FORMAT_B8G8R8A8_SRGB;
	case GfxFormat_RGBA8_sRGB: return VK_FORMAT_R8G8B8A8_SRGB;
	case GfxFormat_RGB10A2_Unorm: return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
	case GfxFormat_D32_Float_S8_Uint: return VK_FORMAT_D32_SFLOAT_S8_UINT;
	case GfxFormat_D24_Unorm_S8_Uint:
		// return VK_FORMAT_D24_UNORM_S8_UINT;
		return VK_FORMAT_D32_SFLOAT_S8_UINT; // TODO: detect VK_FORMAT_D24_UNORM_S8_UINT support
	case GfxFormat_D32_Float: return VK_FORMAT_D32_SFLOAT;
	case GfxFormat_R32_Float: return VK_FORMAT_R32_SFLOAT;
	case GfxFormat_R32_Uint: return VK_FORMAT_R32_UINT;
	case GfxFormat_BC1_Unorm: return VK_FORMAT_BC1_RGBA_UNORM_BLOCK;
	case GfxFormat_BC1_Unorm_sRGB: return VK_FORMAT_BC1_RGBA_SRGB_BLOCK;
	case GfxFormat_BC2_Unorm: return VK_FORMAT_BC2_UNORM_BLOCK;
	case GfxFormat_BC2_Unorm_sRGB: return VK_FORMAT_BC2_SRGB_BLOCK;
	case GfxFormat_BC3_Unorm: return VK_FORMAT_BC3_UNORM_BLOCK;
	case GfxFormat_BC3_Unorm_sRGB: return VK_FORMAT_BC3_SRGB_BLOCK;
	case GfxFormat_BC4_Unorm: return VK_FORMAT_BC4_UNORM_BLOCK;
	case GfxFormat_BC5_Unorm: return VK_FORMAT_BC5_UNORM_BLOCK;
	case GfxFormat_BC6H_SFloat: return VK_FORMAT_BC6H_SFLOAT_BLOCK;
	case GfxFormat_BC6H_UFloat: return VK_FORMAT_BC6H_UFLOAT_BLOCK;
	case GfxFormat_BC7_Unorm: return VK_FORMAT_BC7_UNORM_BLOCK;
	case GfxFormat_BC7_Unorm_sRGB: return VK_FORMAT_BC7_SRGB_BLOCK;
	default: RUSH_LOG_ERROR("Unsupported format: %d", (int)format); return VK_FORMAT_UNDEFINED;
	}
}

VkFormat Gfx_vkConvertFormat(GfxFormat format) { return convertFormat(format); }

static VkShaderStageFlags convertStageFlags(GfxStageFlags flags)
{
	VkShaderStageFlags res = VkShaderStageFlags(0);

	if (!!(flags & GfxStageFlags::Vertex))
	{
		res |= VK_SHADER_STAGE_VERTEX_BIT;
	}
	if (!!(flags & GfxStageFlags::Geometry))
	{
		res |= VK_SHADER_STAGE_GEOMETRY_BIT;
	}
	if (!!(flags & GfxStageFlags::Pixel))
	{
		res |= VK_SHADER_STAGE_FRAGMENT_BIT;
	}
	if (!!(flags & GfxStageFlags::Hull))
	{
		res |= VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT;
	}
	if (!!(flags & GfxStageFlags::Domain))
	{
		res |= VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT;
	}
	if (!!(flags & GfxStageFlags::Compute))
	{
		res |= VK_SHADER_STAGE_COMPUTE_BIT;
	}
	if (!!(flags & GfxStageFlags::Mesh))
	{
		res |= VK_SHADER_STAGE_TASK_BIT_NV | VK_SHADER_STAGE_MESH_BIT_NV;
	}
	if (!!(flags & GfxStageFlags::RayTracing))
	{
		res |= VK_SHADER_STAGE_RAYGEN_BIT_KHR | VK_SHADER_STAGE_ANY_HIT_BIT_KHR | VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR |
		       VK_SHADER_STAGE_MISS_BIT_KHR | VK_SHADER_STAGE_INTERSECTION_BIT_KHR | VK_SHADER_STAGE_CALLABLE_BIT_KHR;
	}
	return res;
}

static bool isLayerSupported(const DynamicArray<VkLayerProperties>& layers, const char* name)
{
	for (const auto& it : layers)
	{
		if (!strcmp(it.layerName, name))
		{
			return true;
		}
	}
	return false;
}

static bool isExtensionSupported(const DynamicArray<VkExtensionProperties>& extensions, const char* name)
{
	for (const auto& it : extensions)
	{
		if (!strcmp(it.extensionName, name))
		{
			return true;
		}
	}
	return false;
}

static bool enableLayer(DynamicArray<const char*>& layers, const DynamicArray<VkLayerProperties>& availableLayers,
    const char* name, bool required = false)
{
	if (isLayerSupported(availableLayers, name))
	{
		layers.push_back(name);
		return true;
	}
	else if (required)
	{
		RUSH_LOG_ERROR("Required Vulkan layer '%s' is not supported.", name);
	}

	return false;
}

static bool enableExtension(DynamicArray<const char*>& extensions,
    const DynamicArray<VkExtensionProperties>& availableExtensions, const char* name, bool required = false)
{
	for (const char* it : extensions)
	{
		if (!strcmp(it, name))
		{
			return true;
		}
	}

	if (isExtensionSupported(availableExtensions, name))
	{
		extensions.push_back(name);
		return true;
	}
	else if (required)
	{
		RUSH_LOG_ERROR("Required Vulkan extension '%s' is not supported.", name);
	}

	return false;
}

inline void validateBufferUse(const BufferVK& buffer, bool allowTransientBuffers)
{
	if (!!(buffer.desc.flags & GfxBufferFlags::Transient))
	{
		RUSH_ASSERT(allowTransientBuffers);
		RUSH_ASSERT_MSG(buffer.lastUpdateFrame == g_device->m_frameCount,
		    "Trying to use stale buffer. Temporary buffers must be updated/filled and used on the same frame.");
	}
}

struct TransientMemoryBlockVK : MemoryBlockVK
{
	MemoryAllocatorVK* allocator = nullptr;
};

struct DestructionQueueVK
{
	RUSH_DISALLOW_COPY_AND_ASSIGN(DestructionQueueVK);

	DestructionQueueVK() = default;
	~DestructionQueueVK() { RUSH_ASSERT(items.empty()); }

	using Item = std::variant<VkPipeline, VkPipelineLayout, VkDeviceMemory, VkBuffer, VkImage, VkImageView, VkBufferView, VkSampler,
	    VkAccelerationStructureKHR, VkQueryPool, VkSemaphore, TransientMemoryBlockVK, DeviceAllocationVK, GfxContext*,
	    DescriptorPoolVK*>;

	DynamicArray<Item> items;

	template <typename T> void push(T val)
	{
		items.push(val);
	}

	void flush(GfxDevice* device);
};

GfxDevice::GfxDevice(Window* window, const GfxConfig& cfg)
	: GfxRefCount(1)
	, m_cfg(cfg)
    , m_window(window)
{
	const bool useSwapChain = !cfg.headless;

#if defined(RUSH_PLATFORM_MAC)
	// TODO: use MVK extensions to tweak its configuration
	// Negative viewport does not work correctly on Intel GPU Macs.
	// This can be worked around by simply using the Metal native coordinate system
	// (i.e. not doing the double flip).
	setenv("MVK_CONFIG_SHADER_CONVERSION_FLIP_VERTEX_Y", "0", 1);
	const bool needNegativeViewport = false;
#else
	const bool needNegativeViewport = true;
#endif

	VkResult volkInitResult = volkInitialize();
	if (volkInitResult != VK_SUCCESS)
	{
		RUSH_LOG_FATAL("Failed to initialize Vulkan loader");
	}

	g_device = this;

	if (m_window)
	{
		m_window->retain();
	}

	auto enumeratedInstanceLayers     = enumarateInstanceLayers();
	auto enumeratedInstanceExtensions = enumerateInstanceExtensions();

	DynamicArray<const char*> enabledInstanceLayers;
	DynamicArray<const char*> enabledInstanceExtensions;

	if (useSwapChain)
	{
		enableExtension(enabledInstanceExtensions, enumeratedInstanceExtensions, VK_KHR_SURFACE_EXTENSION_NAME, true);

#if defined(RUSH_PLATFORM_WINDOWS)
		enableExtension(enabledInstanceExtensions, enumeratedInstanceExtensions, VK_KHR_WIN32_SURFACE_EXTENSION_NAME, true);
#elif defined(RUSH_PLATFORM_LINUX)
		enableExtension(enabledInstanceExtensions, enumeratedInstanceExtensions, VK_KHR_XCB_SURFACE_EXTENSION_NAME, true);
#elif defined(RUSH_PLATFORM_MAC)
		enableExtension(enabledInstanceExtensions, enumeratedInstanceExtensions, VK_EXT_METAL_SURFACE_EXTENSION_NAME, true);
		//enableExtension(enabledInstanceExtensions, enumeratedInstanceExtensions, VK_MVK_MOLTENVK_EXTENSION_NAME, true);
#else
		RUSH_LOG_FATAL("Vulkan surface extension is not implemented for this platform");
#endif
	}

	bool enablePortability = false;
#if defined(RUSH_PLATFORM_MAC)
	enablePortability = enableExtension(enabledInstanceExtensions, enumeratedInstanceExtensions,
	    VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME, false);
#endif

	if (cfg.debug)
	{
		enableLayer(enabledInstanceLayers, enumeratedInstanceLayers, "VK_LAYER_KHRONOS_validation", false);
	}

	// Command buffer labels for capture and profiling tools in every build; validation messages
	const bool debugUtils =
	    enableExtension(enabledInstanceExtensions, enumeratedInstanceExtensions, VK_EXT_DEBUG_UTILS_EXTENSION_NAME, false);

	enableExtension(enabledInstanceExtensions, enumeratedInstanceExtensions, "VK_KHR_get_physical_device_properties2");
	m_supportedExtensions.EXT_swapchain_colorspace = useSwapChain
	    && enableExtension(enabledInstanceExtensions, enumeratedInstanceExtensions, VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME, false);
	m_surfaceCapabilities2 = useSwapChain
	    && enableExtension(enabledInstanceExtensions, enumeratedInstanceExtensions, VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME, false);

	for (const char* name : cfg.vulkanExtensions)
	{
		enableExtension(enabledInstanceExtensions, enumeratedInstanceExtensions, name);
	}

	VkApplicationInfo appInfo = {VK_STRUCTURE_TYPE_APPLICATION_INFO};
	appInfo.pApplicationName  = "Rush";
	appInfo.pEngineName       = "Rush";
	appInfo.apiVersion        = VK_HEADER_VERSION_COMPLETE;

	VkInstanceCreateInfo instanceCreateInfo    = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
	instanceCreateInfo.pApplicationInfo        = &appInfo;
	if (enablePortability)
	{
		instanceCreateInfo.flags |= VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR;
	}
	instanceCreateInfo.enabledLayerCount       = (u32)enabledInstanceLayers.size();
	instanceCreateInfo.ppEnabledLayerNames     = enabledInstanceLayers.data();
	instanceCreateInfo.enabledExtensionCount   = (u32)enabledInstanceExtensions.size();
	instanceCreateInfo.ppEnabledExtensionNames = enabledInstanceExtensions.data();
	V(vkCreateInstance(&instanceCreateInfo, g_allocationCallbacks, &m_vulkanInstance));

	volkLoadInstance(m_vulkanInstance);

	vkGetPhysicalDeviceProperties2KHR = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2KHR>(
	    vkGetInstanceProcAddr(m_vulkanInstance, "vkGetPhysicalDeviceProperties2KHR"));

#if defined(RUSH_PLATFORM_MAC)
	vkCreateMetalSurfaceEXT = reinterpret_cast<PFN_vkCreateMetalSurfaceEXT>(
		vkGetInstanceProcAddr(m_vulkanInstance, "vkCreateMetalSurfaceEXT"));
#endif

	if (cfg.debug && debugUtils)
	{
		VkDebugUtilsMessengerCreateInfoEXT messengerInfo = {VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT};
		messengerInfo.messageSeverity =
		    VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT;
		messengerInfo.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT |
		                            VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
		                            VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
		messengerInfo.pfnUserCallback = &debugMessengerCallback;
		V(vkCreateDebugUtilsMessengerEXT(m_vulkanInstance, &messengerInfo, g_allocationCallbacks, &m_debugMessenger));
	}

	u32 gpuCount = 0;

	V(vkEnumeratePhysicalDevices(m_vulkanInstance, &gpuCount, nullptr));
	RUSH_ASSERT(gpuCount);

	m_physicalDevices.resize(gpuCount);
	V(vkEnumeratePhysicalDevices(m_vulkanInstance, &gpuCount, m_physicalDevices.data()));

	auto physicalDeviceRank = [](VkPhysicalDevice physicalDevice)
	{
		VkPhysicalDeviceProperties props;
		vkGetPhysicalDeviceProperties(physicalDevice, &props);
		switch (props.deviceType)
		{
		case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU: return 0;
		case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU: return 1;
		case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU: return 2;
		default: return 3;
		}
	};
	m_physicalDevice = m_physicalDevices[0];
	for (VkPhysicalDevice physicalDevice : m_physicalDevices)
	{
		if (physicalDeviceRank(physicalDevice) < physicalDeviceRank(m_physicalDevice))
		{
			m_physicalDevice = physicalDevice;
		}
	}

	enum VendorID
	{
		VendorID_AMD    = 0x1002,
		VendorID_NVIDIA = 0x10DE,
		VendorID_Intel  = 0x8086,
	};

	memset(&m_physicalDeviceProps, 0, sizeof(m_physicalDeviceProps));
	vkGetPhysicalDeviceProperties(m_physicalDevice, &m_physicalDeviceProps);

	auto enumeratedDeviceExtensions = enumerateDeviceExtensions(m_physicalDevice);

	if (isExtensionSupported(enumeratedDeviceExtensions, VK_NV_MESH_SHADER_EXTENSION_NAME))
	{
		m_physicalDeviceFeatures2.pNext = &m_nvMeshShaderFeatures;
		m_nvMeshShaderFeatures.pNext = &m_physicalDeviceDescriptorIndexingFeatures;
	}
	else
	{
		m_physicalDeviceFeatures2.pNext = &m_physicalDeviceDescriptorIndexingFeatures;
	}
	m_physicalDeviceDescriptorIndexingFeatures.pNext = &m_bufferDeviceAddressFeatures;
	m_bufferDeviceAddressFeatures.pNext = &m_scalarBlockLayoutFeatures;
	m_scalarBlockLayoutFeatures.pNext = &m_shaderDrawParametersFeatures;
	m_shaderDrawParametersFeatures.pNext = &m_timelineSemaphoreFeatures;
	m_timelineSemaphoreFeatures.pNext = &m_hostQueryResetFeatures;
	m_hostQueryResetFeatures.pNext = nullptr;

	const bool vulkan13 = VK_API_VERSION_MAJOR(m_physicalDeviceProps.apiVersion) > 1
		|| VK_API_VERSION_MINOR(m_physicalDeviceProps.apiVersion) >= 3;
	if (vulkan13)
	{
		m_hostQueryResetFeatures.pNext = &m_synchronization2Features;
	}

	vkGetPhysicalDeviceFeatures2(m_physicalDevice, &m_physicalDeviceFeatures2);
	RUSH_ASSERT(m_physicalDeviceFeatures2.features.shaderClipDistance);
	RUSH_ASSERT(m_timelineSemaphoreFeatures.timelineSemaphore);

	u32 queueCount = 0;

	vkGetPhysicalDeviceQueueFamilyProperties(m_physicalDevice, &queueCount, nullptr);
	RUSH_ASSERT(queueCount >= 1);

	m_queueProps.resize(queueCount);
	vkGetPhysicalDeviceQueueFamilyProperties(m_physicalDevice, &queueCount, m_queueProps.data());
	RUSH_ASSERT(queueCount >= 1);

	const u32 invalidIndex       = 0xFFFFFFFF;
	u32       graphicsQueueIndex = invalidIndex;
	u32       computeQueueIndex  = invalidIndex;
	u32       transferQueueIndex = invalidIndex;

	for (u32 queueIt = 0; queueIt < queueCount; queueIt++)
	{
		if ((m_queueProps[queueIt].queueFlags & VK_QUEUE_GRAPHICS_BIT) && graphicsQueueIndex == invalidIndex)
		{
			graphicsQueueIndex = queueIt;
			continue;
		}

		if ((m_queueProps[queueIt].queueFlags & VK_QUEUE_COMPUTE_BIT) && computeQueueIndex == invalidIndex)
		{
			computeQueueIndex = queueIt;
			continue;
		}

		#if 0 // transfer queue disabled until it is properly synchronized
		if ((m_queueProps[queueIt].queueFlags & VK_QUEUE_TRANSFER_BIT) && transferQueueIndex == invalidIndex)
		{
			transferQueueIndex = queueIt;
			continue;
		}
		#endif
	}

	RUSH_ASSERT(graphicsQueueIndex != invalidIndex);

	float queuePriorities[] = {0.0f};

	DynamicArray<VkDeviceQueueCreateInfo> queueCreateInfos;
	queueCreateInfos.reserve(queueCount);

	{
		m_graphicsQueueIndex = graphicsQueueIndex;

		VkDeviceQueueCreateInfo info = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};

		info.queueFamilyIndex = graphicsQueueIndex;
		info.queueCount       = 1;
		info.pQueuePriorities = queuePriorities;

		queueCreateInfos.push_back(info);
	}

	if (computeQueueIndex != invalidIndex)
	{
		m_computeQueueIndex = computeQueueIndex;

		VkDeviceQueueCreateInfo info = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};

		info.queueFamilyIndex = computeQueueIndex;
		info.queueCount       = 1;
		info.pQueuePriorities = queuePriorities;

		queueCreateInfos.push_back(info);
	}

	if (transferQueueIndex != invalidIndex)
	{
		m_transferQueueIndex = transferQueueIndex;

		VkDeviceQueueCreateInfo info = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};

		info.queueFamilyIndex = transferQueueIndex;
		info.queueCount       = 1;
		info.pQueuePriorities = queuePriorities;

		queueCreateInfos.push_back(info);
	}

	DynamicArray<const char*> enabledDeviceExtensions;

	auto enableDeviceExtension = [&](const char* name, bool required = false) {
		return enableExtension(enabledDeviceExtensions, enumeratedDeviceExtensions, name, required);
	};

	if (useSwapChain)
	{
		enableDeviceExtension(VK_KHR_SWAPCHAIN_EXTENSION_NAME, true);
	}

	m_supportedExtensions.KHR_portability_subset = enableDeviceExtension(VK_KHR_PORTABILITY_SUBSET_EXTENSION_NAME, false);

	m_supportedExtensions.NV_geometry_shader_passthrough =
	    enableDeviceExtension(VK_NV_GEOMETRY_SHADER_PASSTHROUGH_EXTENSION_NAME, false);
	m_supportedExtensions.AMD_shader_explicit_vertex_parameter =
	    enableDeviceExtension(VK_AMD_SHADER_EXPLICIT_VERTEX_PARAMETER_EXTENSION_NAME, false);

	m_supportedExtensions.EXT_descriptor_indexing = enableDeviceExtension(VK_EXT_DESCRIPTOR_INDEXING_EXTENSION_NAME, false);
	m_supportedExtensions.KHR_deferred_host_operations = enableDeviceExtension(VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME, false);
	m_supportedExtensions.KHR_pipeline_library = enableDeviceExtension(VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME, false);
	m_supportedExtensions.KHR_buffer_device_address = enableDeviceExtension(VK_KHR_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME, false);

	if (enableDeviceExtension(VK_KHR_GET_MEMORY_REQUIREMENTS_2_EXTENSION_NAME, false))
	{
		m_supportedExtensions.KHR_ray_tracing = enableDeviceExtension(VK_KHR_RAY_TRACING_PIPELINE_EXTENSION_NAME, false)
			&& enableDeviceExtension(VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME, false)
			&& enableDeviceExtension(VK_KHR_SPIRV_1_4_EXTENSION_NAME, false)
			&& enableDeviceExtension(VK_KHR_SHADER_FLOAT_CONTROLS_EXTENSION_NAME, false);

		m_supportedExtensions.KHR_ray_query = m_supportedExtensions.KHR_ray_tracing && enableDeviceExtension(VK_KHR_RAY_QUERY_EXTENSION_NAME, false);
	}

	m_supportedExtensions.NV_mesh_shader = enableDeviceExtension(VK_NV_MESH_SHADER_EXTENSION_NAME);

	m_supportedExtensions.NV_framebuffer_mixed_samples =
	    enableDeviceExtension(VK_NV_FRAMEBUFFER_MIXED_SAMPLES_EXTENSION_NAME);
	m_supportedExtensions.EXT_sample_locations = enableDeviceExtension(VK_EXT_SAMPLE_LOCATIONS_EXTENSION_NAME);

	m_supportedExtensions.KHR_maintenance1 = enableDeviceExtension(VK_KHR_MAINTENANCE1_EXTENSION_NAME, false);
	m_supportedExtensions.EXT_hdr_metadata = useSwapChain && enableDeviceExtension(VK_EXT_HDR_METADATA_EXTENSION_NAME, false);

	const bool calibratedTimestampsKHR = enableDeviceExtension(VK_KHR_CALIBRATED_TIMESTAMPS_EXTENSION_NAME, false);
	const bool calibratedTimestampsEXT =
	    !calibratedTimestampsKHR && enableDeviceExtension(VK_EXT_CALIBRATED_TIMESTAMPS_EXTENSION_NAME, false);

	if (useSwapChain && m_surfaceCapabilities2 && isExtensionSupported(enumeratedDeviceExtensions, VK_KHR_PRESENT_ID_2_EXTENSION_NAME))
	{
		const bool timing = calibratedTimestampsKHR && isExtensionSupported(enumeratedDeviceExtensions, VK_EXT_PRESENT_TIMING_EXTENSION_NAME);

		VkPhysicalDeviceFeatures2 query = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
		query.pNext                = &m_presentId2Features;
		m_presentId2Features.pNext = timing ? &m_presentTimingFeatures : nullptr;
		vkGetPhysicalDeviceFeatures2(m_physicalDevice, &query);

		m_supportedExtensions.KHR_present_id2 = m_presentId2Features.presentId2 && enableDeviceExtension(VK_KHR_PRESENT_ID_2_EXTENSION_NAME);
		m_supportedExtensions.EXT_present_timing = m_supportedExtensions.KHR_present_id2 && timing && m_presentTimingFeatures.presentTiming
			&& enableDeviceExtension(VK_EXT_PRESENT_TIMING_EXTENSION_NAME);
	}

	void* physicalDeviceProps2Next = nullptr;

	if (m_supportedExtensions.KHR_ray_tracing)
	{
		m_accelerationStructureProps.pNext = physicalDeviceProps2Next;
		physicalDeviceProps2Next = &m_accelerationStructureProps;

		m_rayTracingPipelineProps.pNext = physicalDeviceProps2Next;
		physicalDeviceProps2Next = &m_rayTracingPipelineProps;
	}

	if (m_supportedExtensions.NV_mesh_shader)
	{
		m_nvMeshShaderProps.pNext = physicalDeviceProps2Next;
		physicalDeviceProps2Next  = &m_nvMeshShaderProps;
	}

	m_descriptorIndexingProperties.pNext = physicalDeviceProps2Next;
	physicalDeviceProps2Next = &m_descriptorIndexingProperties;

	enableDeviceExtension(VK_EXT_SHADER_SUBGROUP_BALLOT_EXTENSION_NAME);
	enableDeviceExtension(VK_EXT_SHADER_SUBGROUP_VOTE_EXTENSION_NAME);

	VkPhysicalDeviceSubgroupProperties subgroupProperties = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES };
	subgroupProperties.pNext                              = physicalDeviceProps2Next;
	physicalDeviceProps2Next                              = &subgroupProperties;

	VkPhysicalDevicePipelineBinaryPropertiesKHR pipelineBinaryProperties = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_BINARY_PROPERTIES_KHR};
	VkPhysicalDeviceDriverProperties driverProperties = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
	const bool pipelineBinary = vulkan13
		&& isExtensionSupported(enumeratedDeviceExtensions, VK_KHR_MAINTENANCE_5_EXTENSION_NAME)
		&& isExtensionSupported(enumeratedDeviceExtensions, VK_KHR_PIPELINE_BINARY_EXTENSION_NAME);
	if (pipelineBinary)
	{
		driverProperties.pNext         = physicalDeviceProps2Next;
		pipelineBinaryProperties.pNext = &driverProperties;
		physicalDeviceProps2Next       = &pipelineBinaryProperties;
	}

	if (vkGetPhysicalDeviceProperties2KHR)
	{
		m_physicalDeviceProps2.pNext = physicalDeviceProps2Next;
		vkGetPhysicalDeviceProperties2KHR(m_physicalDevice, &m_physicalDeviceProps2);
	}

	// Validation layers up to 1.4.370 give graphics pipelines with different blend or depth states the same key
	m_supportedExtensions.KHR_pipeline_binary = pipelineBinary && !cfg.debug
		&& (RUSH_PIPELINE_KEY_WRAPPER || driverProperties.driverID != VK_DRIVER_ID_NVIDIA_PROPRIETARY)
		&& !pipelineBinaryProperties.pipelineBinaryPrefersInternalCache
		&& enableDeviceExtension(VK_KHR_MAINTENANCE_5_EXTENSION_NAME)
		&& enableDeviceExtension(VK_KHR_PIPELINE_BINARY_EXTENSION_NAME);

	if (!m_supportedExtensions.KHR_maintenance1)
	{
		m_supportedExtensions.AMD_negative_viewport_height =
		    enableDeviceExtension("VK_AMD_negative_viewport_height", false);
	}

	bool debugMerkersAvailable = enableDeviceExtension(VK_EXT_DEBUG_MARKER_EXTENSION_NAME, false);

	for (const char* name : cfg.vulkanExtensions)
	{
		if (!isExtensionSupported(enumeratedInstanceExtensions, name))
		{
			enableDeviceExtension(name, true);
		}
	}

	// Explicitly turn off certain features
	m_physicalDeviceFeatures2.features.robustBufferAccess = VK_FALSE;
	m_bufferDeviceAddressFeatures.bufferDeviceAddressCaptureReplay = VK_FALSE;
	m_bufferDeviceAddressFeatures.bufferDeviceAddressMultiDevice = VK_FALSE;

	if (m_supportedExtensions.KHR_ray_tracing)
	{
		m_physicalDeviceRayTracingPipelineFeatures.rayTracingPipeline = VK_TRUE;
		m_physicalDeviceRayTracingPipelineFeatures.pNext = m_physicalDeviceFeatures2.pNext;
		m_physicalDeviceFeatures2.pNext = &m_physicalDeviceRayTracingPipelineFeatures;

		m_physicalDeviceAccelerationStructureFeatures.accelerationStructure = VK_TRUE;
		m_physicalDeviceAccelerationStructureFeatures.pNext = m_physicalDeviceFeatures2.pNext;
		m_physicalDeviceFeatures2.pNext = &m_physicalDeviceAccelerationStructureFeatures;
	}

	if (m_supportedExtensions.KHR_ray_query)
	{
		m_physicalDeviceRayQueryFeatures.rayQuery = VK_TRUE;
		m_physicalDeviceRayQueryFeatures.pNext = m_physicalDeviceFeatures2.pNext;
		m_physicalDeviceFeatures2.pNext = &m_physicalDeviceRayQueryFeatures;
	}

	m_timelineSemaphoreFeatures.timelineSemaphore = VK_TRUE;
	// Break the query-phase chain link before re-inserting at head
	m_shaderDrawParametersFeatures.pNext = nullptr;
	m_timelineSemaphoreFeatures.pNext = m_physicalDeviceFeatures2.pNext;
	m_physicalDeviceFeatures2.pNext = &m_timelineSemaphoreFeatures;

	// Supported values stay as queried
	m_hostQueryResetFeatures.pNext = m_physicalDeviceFeatures2.pNext;
	m_physicalDeviceFeatures2.pNext = &m_hostQueryResetFeatures;
	if (vulkan13)
	{
		m_synchronization2Features.pNext = m_physicalDeviceFeatures2.pNext;
		m_physicalDeviceFeatures2.pNext = &m_synchronization2Features;
	}

	if (m_supportedExtensions.KHR_present_id2)
	{
		m_presentId2Features.pNext      = m_physicalDeviceFeatures2.pNext;
		m_physicalDeviceFeatures2.pNext = &m_presentId2Features;
	}

	if (m_supportedExtensions.EXT_present_timing)
	{
		m_presentTimingFeatures.presentAtAbsoluteTime = VK_FALSE;
		m_presentTimingFeatures.pNext   = m_physicalDeviceFeatures2.pNext;
		m_physicalDeviceFeatures2.pNext = &m_presentTimingFeatures;
	}

	VkPhysicalDeviceMaintenance5FeaturesKHR maintenance5Features = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_5_FEATURES_KHR};
	VkPhysicalDevicePipelineBinaryFeaturesKHR pipelineBinaryFeatures = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_BINARY_FEATURES_KHR};
	if (m_supportedExtensions.KHR_pipeline_binary)
	{
		maintenance5Features.maintenance5       = VK_TRUE;
		maintenance5Features.pNext              = &pipelineBinaryFeatures;
		pipelineBinaryFeatures.pipelineBinaries = VK_TRUE;
		pipelineBinaryFeatures.pNext            = m_physicalDeviceFeatures2.pNext;
		m_physicalDeviceFeatures2.pNext         = &maintenance5Features;
	}

	VkDeviceCreateInfo deviceCreateInfo      = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
	deviceCreateInfo.queueCreateInfoCount    = (u32)queueCreateInfos.size();
	deviceCreateInfo.pQueueCreateInfos       = queueCreateInfos.data();
	// Device layers are deprecated: the instance's layers (validation) cover the device
	deviceCreateInfo.enabledExtensionCount   = (u32)enabledDeviceExtensions.size();
	deviceCreateInfo.ppEnabledExtensionNames = enabledDeviceExtensions.data();
	deviceCreateInfo.pNext = &m_physicalDeviceFeatures2;

	V(vkCreateDevice(m_physicalDevice, &deviceCreateInfo, g_allocationCallbacks, &m_vulkanDevice));
	g_vulkanDevice = m_vulkanDevice;

	volkLoadDevice(m_vulkanDevice);

	if (debugMerkersAvailable)
	{
		vkDebugMarkerSetObjectTag =
		    (PFN_vkDebugMarkerSetObjectTagEXT)vkGetDeviceProcAddr(m_vulkanDevice, "vkDebugMarkerSetObjectTagEXT");
		vkDebugMarkerSetObjectName =
		    (PFN_vkDebugMarkerSetObjectNameEXT)vkGetDeviceProcAddr(m_vulkanDevice, "vkDebugMarkerSetObjectNameEXT");
	}

	vkGetDeviceQueue(m_vulkanDevice, graphicsQueueIndex, 0, &m_graphicsQueue);
	RUSH_ASSERT(m_graphicsQueue);

	if (m_computeQueueIndex != invalidIndex)
	{
		vkGetDeviceQueue(m_vulkanDevice, m_computeQueueIndex, 0, &m_computeQueue);
		if (m_physicalDeviceProps.vendorID == VendorID_NVIDIA && m_computeQueue)
		{
			// Workaround for NVIDIA compute queue creation.
			// Compute work on graphics queue is broken without this.
			vkQueueWaitIdle(m_computeQueue);
		}
		RUSH_ASSERT(m_computeQueue);
	}

	if (m_transferQueueIndex != invalidIndex)
	{
		vkGetDeviceQueue(m_vulkanDevice, m_transferQueueIndex, 0, &m_transferQueue);
		RUSH_ASSERT(m_transferQueue);
	}

	// Memory types

	memset(&m_deviceMemoryProps, 0, sizeof(m_deviceMemoryProps));
	vkGetPhysicalDeviceMemoryProperties(m_physicalDevice, &m_deviceMemoryProps);
	m_memoryTraits.resize(m_deviceMemoryProps.memoryTypeCount);
	for (u32 i = 0; i < m_deviceMemoryProps.memoryTypeCount; ++i)
	{
		u32 bits               = m_deviceMemoryProps.memoryTypes[i].propertyFlags;
		m_memoryTraits[i].bits = bits;
	}

	


	// Swap chain

	m_desiredSwapChainImageCount = cfg.minimizeLatency ? 1 : 2;
	m_desiredOutputMode = cfg.outputMode;
	m_desiredPresentInterval = cfg.presentInterval;
	m_desiredPresentMode     = cfg.presentInterval != 0 ? GfxPresentMode::Fifo : GfxPresentMode::Immediate;
	if (useSwapChain)
	{
		createSwapChain();
	}
	if (m_frameData.empty())
	{
		m_frameData.resize(1);
	}

	// Command pool

	{
		VkCommandPoolCreateInfo cmdPoolInfo = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
		cmdPoolInfo.queueFamilyIndex        = graphicsQueueIndex;
		cmdPoolInfo.flags                   = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;

		V(vkCreateCommandPool(m_vulkanDevice, &cmdPoolInfo, g_allocationCallbacks, &m_graphicsCommandPool));
	}

	if (m_computeQueueIndex != invalidIndex)
	{
		VkCommandPoolCreateInfo cmdPoolInfo = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
		cmdPoolInfo.queueFamilyIndex        = computeQueueIndex;
		cmdPoolInfo.flags                   = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;

		V(vkCreateCommandPool(m_vulkanDevice, &cmdPoolInfo, g_allocationCallbacks, &m_computeCommandPool));
	}

	if (m_transferQueueIndex != invalidIndex)
	{
		VkCommandPoolCreateInfo cmdPoolInfo = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
		cmdPoolInfo.queueFamilyIndex        = transferQueueIndex;
		cmdPoolInfo.flags                   = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;

		V(vkCreateCommandPool(m_vulkanDevice, &cmdPoolInfo, g_allocationCallbacks, &m_transferCommandPool));
	}

	// Timeline semaphores for progress tracking

	{
		VkSemaphoreTypeCreateInfo timelineInfo = {VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
		timelineInfo.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
		timelineInfo.initialValue  = 0;

		VkSemaphoreCreateInfo semaphoreInfo = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
		semaphoreInfo.pNext = &timelineInfo;

		V(vkCreateSemaphore(m_vulkanDevice, &semaphoreInfo, g_allocationCallbacks, &m_progressSemaphore));
	}

	m_pendingDestructionQueue = UniquePtr<DestructionQueueVK>(new DestructionQueueVK);

	m_pendingDestructionQueue = UniquePtr<DestructionQueueVK>(new DestructionQueueVK);

	// Pipeline cache

	VkPipelineCacheCreateInfo pipelineCacheCreateInfo = {VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
	V(vkCreatePipelineCache(m_vulkanDevice, &pipelineCacheCreateInfo, g_allocationCallbacks, &m_pipelineCache));


	m_hostQueryReset   = !!m_hostQueryResetFeatures.hostQueryReset;
	m_synchronization2 = vulkan13 && !!m_synchronization2Features.synchronization2;
	m_timestampPeriod  = double(m_physicalDeviceProps.limits.timestampPeriod);
	m_timestampValidBits[u32(GfxContextType::Graphics)] = m_queueProps[graphicsQueueIndex].timestampValidBits;
	if (computeQueueIndex != invalidIndex)
	{
		m_timestampValidBits[u32(GfxContextType::Compute)] = m_queueProps[computeQueueIndex].timestampValidBits;
	}
	if (transferQueueIndex != invalidIndex)
	{
		m_timestampValidBits[u32(GfxContextType::Transfer)] = m_queueProps[transferQueueIndex].timestampValidBits;
	}

	if (calibratedTimestampsKHR || calibratedTimestampsEXT)
	{
		PFN_vkGetPhysicalDeviceCalibrateableTimeDomainsKHR getTimeDomains = calibratedTimestampsKHR
		    ? vkGetPhysicalDeviceCalibrateableTimeDomainsKHR
		    : vkGetPhysicalDeviceCalibrateableTimeDomainsEXT;
		m_getCalibratedTimestamps = calibratedTimestampsKHR ? vkGetCalibratedTimestampsKHR : vkGetCalibratedTimestampsEXT;

		DynamicArray<VkTimeDomainKHR> domains;
		u32 domainCount = 0;
		if (getTimeDomains && getTimeDomains(m_physicalDevice, &domainCount, nullptr) == VK_SUCCESS)
		{
			domains.resize(domainCount);
			getTimeDomains(m_physicalDevice, &domainCount, domains.data());
		}

		auto hasDomain = [&](VkTimeDomainKHR domain) {
			return std::find(domains.begin(), domains.end(), domain) != domains.end();
		};

		// Host clocks readable next to std::chrono::steady_clock, best first
		const VkTimeDomainKHR hostDomains[] = {
#if defined(RUSH_PLATFORM_WINDOWS)
		    VK_TIME_DOMAIN_QUERY_PERFORMANCE_COUNTER_KHR,
#else
		    VK_TIME_DOMAIN_CLOCK_MONOTONIC_KHR,
		    VK_TIME_DOMAIN_CLOCK_MONOTONIC_RAW_KHR,
#endif
		};
		if (hasDomain(VK_TIME_DOMAIN_DEVICE_KHR))
		{
			for (VkTimeDomainKHR domain : hostDomains)
			{
				if (hasDomain(domain))
				{
					m_hostTimeDomain = domain;
					break;
				}
			}
		}
		if (m_hostTimeDomain == VK_TIME_DOMAIN_DEVICE_KHR)
		{
			m_getCalibratedTimestamps = nullptr;
		}
	}

	m_caps.timestamps = m_timestampValidBits[u32(GfxContextType::Graphics)] != 0 && m_timestampPeriod > 0.0;
	m_caps.timestampsAsyncCompute = m_caps.timestamps && computeQueueIndex != invalidIndex
	    && m_timestampValidBits[u32(GfxContextType::Compute)] != 0;
	m_caps.timestampPeriodNs = m_timestampPeriod;
	m_timing.setTimestampsSupported(m_caps.timestamps);
	m_timing.setLevel(cfg.timingLevel);
	if (m_caps.timestamps)
	{
		calibrateTimestamps();
	}
	m_caps.timestampsCalibrated = m_clockCalibrated;

	RUSH_LOG("GPU timing: timestamps %s (%u valid bits, %.3f ns period), calibrated %s, host query reset %s, synchronization2 %s",
	    m_caps.timestamps ? "yes" : "no", m_timestampValidBits[u32(GfxContextType::Graphics)], m_timestampPeriod,
	    m_clockCalibrated ? "yes" : "no", m_hostQueryReset ? "yes" : "no", m_synchronization2 ? "yes" : "no");

	m_transientLocalAllocator.init(false);
	m_transientHostAllocator.init(true);

	m_currentFrame = &m_frameData[m_frameDataIndex];

	// Setup resize event notifications

	m_resizeEvents.mask = WindowEventMask_Resize;
	m_resizeEvents.setOwner(window);

	// Done!

	if (needNegativeViewport && (m_supportedExtensions.AMD_negative_viewport_height || m_supportedExtensions.KHR_maintenance1))
	{
		m_useNegativeViewport = true;
	}
	else
	{
		m_useNegativeViewport = false;
	}

	if(needNegativeViewport && !m_useNegativeViewport)
	{
		RUSH_LOG_FATAL("Negative viewport height is required for Vulkan renderer, but it is not supported on this system.");
	}

	m_caps.shaderTypeMask |= 1 << GfxShaderSourceType_SPV;
	m_caps.compute                 = true;
	m_caps.instancing              = true;
	m_caps.drawIndirect            = true;
	m_caps.dispatchIndirect        = true;
	m_caps.pushConstants           = true;
	m_caps.shaderInt16             = !!m_physicalDeviceFeatures2.features.shaderInt16;
	m_caps.shaderInt64             = !!m_physicalDeviceFeatures2.features.shaderInt64;
	m_caps.asyncCompute            = m_computeQueueIndex != invalidIndex;
	m_caps.constantBufferAlignment = u32(m_physicalDeviceProps.limits.minUniformBufferOffsetAlignment);

	m_caps.descriptorIndexing = 
		!!m_physicalDeviceDescriptorIndexingFeatures.descriptorBindingVariableDescriptorCount &&
		!!m_physicalDeviceDescriptorIndexingFeatures.shaderSampledImageArrayNonUniformIndexing;
	m_caps.scalarBlockLayout = !!m_scalarBlockLayoutFeatures.scalarBlockLayout;
	m_caps.dualSourceBlend   = !!m_physicalDeviceFeatures2.features.dualSrcBlend;

	const u32 requiredSubgroupOperations = VK_SUBGROUP_FEATURE_BASIC_BIT | VK_SUBGROUP_FEATURE_VOTE_BIT |
	                                       VK_SUBGROUP_FEATURE_ARITHMETIC_BIT | VK_SUBGROUP_FEATURE_BALLOT_BIT |
	                                       VK_SUBGROUP_FEATURE_SHUFFLE_BIT | VK_SUBGROUP_FEATURE_SHUFFLE_RELATIVE_BIT;

	m_caps.shaderWaveIntrinsics =
	    (subgroupProperties.supportedOperations & requiredSubgroupOperations) == requiredSubgroupOperations &&
	    !!(subgroupProperties.supportedStages & VK_SHADER_STAGE_COMPUTE_BIT);

	// m_caps.sampleLocations = m_supportedExtensions.EXT_sample_locations; // implementation WIP

	m_caps.explicitVertexParameterAMD = m_supportedExtensions.AMD_shader_explicit_vertex_parameter;

	m_caps.rayTracingPipeline = m_supportedExtensions.KHR_ray_tracing;
	m_caps.rayTracingInline   = m_supportedExtensions.KHR_ray_query;
	m_caps.rayTracing         = m_caps.rayTracingPipeline || m_caps.rayTracingInline;

	m_caps.geometryShaderPassthroughNV = m_supportedExtensions.NV_geometry_shader_passthrough;
	m_caps.mixedSamplesNV              = m_supportedExtensions.NV_framebuffer_mixed_samples;
	m_caps.meshShaderNV                = m_supportedExtensions.NV_mesh_shader && m_nvMeshShaderFeatures.meshShader;

	if (m_caps.rayTracingPipeline)
	{
		m_caps.rtShaderHandleSize = m_rayTracingPipelineProps.shaderGroupHandleSize;
		m_caps.rtSbtMaxStride     = m_rayTracingPipelineProps.maxShaderGroupStride;
		m_caps.rtSbtAlignment     = m_rayTracingPipelineProps.shaderGroupBaseAlignment;
	}

	m_caps.colorSampleCounts = m_physicalDeviceProps.limits.framebufferColorSampleCounts;
	m_caps.depthSampleCounts = m_physicalDeviceProps.limits.framebufferDepthSampleCounts;

	if (subgroupProperties.subgroupSize)
	{
		m_caps.threadGroupSize = subgroupProperties.subgroupSize;
	}
	else
	{
		// Guess some sensible default

		switch (m_physicalDeviceProps.vendorID)
		{
		case VendorID_NVIDIA: m_caps.threadGroupSize = 32; break;
		case VendorID_AMD: m_caps.threadGroupSize = 64; break;
		default:
			m_caps.threadGroupSize = 64;
			break;
		}
	}

	m_caps.apiName = "Vulkan";
	m_caps.adapterName = StringView(m_physicalDeviceProps.deviceName, strlen(m_physicalDeviceProps.deviceName));

	const u32 driver = m_physicalDeviceProps.driverVersion;
	int length = 0;
	if (m_physicalDeviceProps.vendorID == VendorID_NVIDIA)
	{
		length = snprintf(m_driverVersion, sizeof(m_driverVersion), "%u.%u.%u.%u", driver >> 22, (driver >> 14) & 0xFF, (driver >> 6) & 0xFF, driver & 0x3F);
	}
#if defined(RUSH_PLATFORM_WINDOWS)
	else if (m_physicalDeviceProps.vendorID == 0x8086)
	{
		length = snprintf(m_driverVersion, sizeof(m_driverVersion), "%u.%u", driver >> 14, driver & 0x3FFF);
	}
#endif
	else
	{
		length = snprintf(m_driverVersion, sizeof(m_driverVersion), "%u.%u.%u", VK_API_VERSION_MAJOR(driver), VK_API_VERSION_MINOR(driver),
			VK_API_VERSION_PATCH(driver));
	}

	m_caps.driverVersion = StringView(m_driverVersion, size_t(length));
}

static void extendDescriptorPool(GfxDevice::FrameData* frameData)
{
	if (frameData->availableDescriptorPools.empty())
	{
		// TODO: create separate pools based on different descriptor set layouts to save on descriptor memory
		const u32                               maxSets = 1024;
		DescriptorPoolVK::DescriptorsPerSetDesc desc;
		desc.dynamicUniformBuffers  = 4;
		desc.samplers               = 8;
		desc.sampledImages          = 16;
		desc.storageImages          = 8;
		desc.storageBuffers         = 16;
		desc.storageTexelBuffers    = 16;
		if (g_device->m_caps.rayTracing)
		{
			desc.accelerationStructures = 1;
		}
		else
		{
			desc.accelerationStructures = 0;
		}

		DescriptorPoolVK newPool(g_vulkanDevice, desc, maxSets);

		frameData->descriptorPools.push_back(std::move(newPool));
	}
	else
	{
		frameData->descriptorPools.push_back(std::move(frameData->availableDescriptorPools.back()));
		frameData->availableDescriptorPools.pop_back();
	}

	frameData->currentDescriptorPool = frameData->descriptorPools.back().m_descriptorPool;
}

template <typename T> void enqueueDestroy(T x) { g_device->m_pendingDestructionQueue->push(x); }

GfxDevice::~GfxDevice()
{
	m_resizeEvents.setOwner(nullptr);

	if (m_window)
	{
		m_window->release();
	}
	m_window = nullptr;

	// Synchronize to GPU

	V(vkQueueWaitIdle(m_graphicsQueue));
	if (m_computeQueue)
	{
		V(vkQueueWaitIdle(m_computeQueue));
	}
	if (m_transferQueue)
	{
		V(vkQueueWaitIdle(m_transferQueue));
	}

	V(vkDeviceWaitIdle(m_vulkanDevice));

	// Release everything

	m_resources.pipelineArchives.reset();
	m_resources.queryPools.reset();
	m_resources.accelerationStructures.reset();
	m_resources.rayTracingPipelines.reset();
	m_resources.renderPipelines.reset();
	m_resources.computePipelines.reset();
	m_resources.shaders.reset();
	m_resources.buffers.reset();
	m_resources.descriptorSets.reset();
	m_resources.textures.reset();
	m_resources.samplers.reset();

	for (auto& it : m_defaultSetTemplates)
	{
		vkDestroyDescriptorUpdateTemplate(m_vulkanDevice, it.second, g_allocationCallbacks);
	}

	for (auto& it : m_descriptorSetLayouts)
	{
		vkDestroyDescriptorSetLayout(m_vulkanDevice, it.second, g_allocationCallbacks);
	}

	for (auto& epoch : m_destructionEpochs)
	{
		epoch.queue->flush(this);
	}
	m_destructionEpochs.clear();

	m_pendingDestructionQueue->flush(this);

	for (VkQueryPool pool : m_queryBlocks)
	{
		vkDestroyQueryPool(m_vulkanDevice, pool, g_allocationCallbacks);
	}

	for (FrameData& it : m_frameData)
	{
		it.descriptorPools.clear();
		it.availableDescriptorPools.clear();

		if (it.presentCompleteSemaphore)
		{
			vkDestroySemaphore(m_vulkanDevice, it.presentCompleteSemaphore, g_allocationCallbacks);
		}
	}

	for (auto& contextPool : m_freeContexts)
	{
		for (GfxContext* p : contextPool)
		{
			Gfx_Release(p);
		}
	}

	m_frameData.clear();

	m_transientLocalAllocator.releaseBlocks(true);
	m_transientHostAllocator.releaseBlocks(true);
	m_deviceMemory.release();

	for (auto& it : m_renderPasses)
	{
		vkDestroyRenderPass(m_vulkanDevice, it.second, g_allocationCallbacks);
	}

	for (auto& it : m_frameBuffers)
	{
		vkDestroyFramebuffer(m_vulkanDevice, it.second, g_allocationCallbacks);
	}

	vkDestroyPipelineCache(m_vulkanDevice, m_pipelineCache, g_allocationCallbacks);

	vkDestroySemaphore(m_vulkanDevice, m_progressSemaphore, g_allocationCallbacks);

	for (VkSemaphore semaphore : m_renderCompleteSemaphores)
	{
		vkDestroySemaphore(m_vulkanDevice, semaphore, g_allocationCallbacks);
	}

	if (m_swapChain)
	{
		vkDestroySwapchainKHR(m_vulkanDevice, m_swapChain, g_allocationCallbacks);
	}
	vkDestroyCommandPool(m_vulkanDevice, m_graphicsCommandPool, g_allocationCallbacks);
	if (m_computeCommandPool)
	{
		vkDestroyCommandPool(m_vulkanDevice, m_computeCommandPool, g_allocationCallbacks);
	}
	if (m_transferCommandPool)
	{
		vkDestroyCommandPool(m_vulkanDevice, m_transferCommandPool, g_allocationCallbacks);
	}

	for (VkSemaphore x : m_semaphorePool)
	{
		vkDestroySemaphore(m_vulkanDevice, x, g_allocationCallbacks);
	}
	m_semaphorePool.clear();

	if (m_swapChainSurface)
	{
		vkDestroySurfaceKHR(m_vulkanInstance, m_swapChainSurface, g_allocationCallbacks);
	}
	vkDestroyDevice(m_vulkanDevice, g_allocationCallbacks);

	if (m_debugMessenger)
	{
		vkDestroyDebugUtilsMessengerEXT(m_vulkanInstance, m_debugMessenger, g_allocationCallbacks);
	}

	vkDestroyInstance(m_vulkanInstance, g_allocationCallbacks);
}

static VkRenderPass createRenderPassFromConfig(const GfxRenderTargetDesc& rtConfig)
{
	GfxDevice::RenderPassKey key = {};

	key.flags              = GfxPassFlags::None;
	key.depthStencilFormat = rtConfig.depthFormat;

	const u32 sampleCount = rtConfig.sampleCount > 0 ? rtConfig.sampleCount : 1;
	key.colorSampleCount = sampleCount;
	key.depthSampleCount = sampleCount;

	u32 colorTargetCount = rtConfig.getColorTargetCount();
	for (u32 i = 0; i < colorTargetCount; ++i)
	{
		key.colorFormats[i] = rtConfig.colorFormats[i];
	}

	std::lock_guard lock(g_device->m_pipelineObjectMutex);

	auto existingPass = g_device->m_renderPasses.find(key);
	if (existingPass != g_device->m_renderPasses.end())
	{
		return existingPass->second;
	}

	VkAttachmentDescription attachmentDesc[1 + GfxPassDesc::MaxTargets] = {};
	u32                     attachmentCount                             = 0;

	VkAttachmentReference depthAttachmentReference = {};
	const bool hasDepth = rtConfig.depthFormat != GfxFormat_Unknown;

	if (hasDepth)
	{
		auto& attachment = attachmentDesc[attachmentCount];

		attachment.samples        = convertSampleCount(sampleCount);
		attachment.loadOp         = VK_ATTACHMENT_LOAD_OP_LOAD;
		attachment.storeOp        = VK_ATTACHMENT_STORE_OP_STORE;
		attachment.stencilLoadOp  = VK_ATTACHMENT_LOAD_OP_LOAD;
		attachment.stencilStoreOp = VK_ATTACHMENT_STORE_OP_STORE;
		attachment.initialLayout  = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
		attachment.finalLayout    = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
		attachment.format         = convertFormat(rtConfig.depthFormat);

		depthAttachmentReference.attachment = attachmentCount;
		depthAttachmentReference.layout     = attachment.initialLayout;

		attachmentCount++;
	}

	VkAttachmentReference colorAttachmentReferences[GfxPassDesc::MaxTargets] = {};
	for (u32 i = 0; i < colorTargetCount; ++i)
	{
		auto& attachment = attachmentDesc[attachmentCount];

		attachment.format         = convertFormat(rtConfig.colorFormats[i]);
		attachment.samples        = convertSampleCount(sampleCount);
		attachment.loadOp         = VK_ATTACHMENT_LOAD_OP_LOAD;
		attachment.storeOp        = VK_ATTACHMENT_STORE_OP_STORE;
		attachment.stencilLoadOp  = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
		attachment.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
		attachment.initialLayout  = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
		attachment.finalLayout    = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

		colorAttachmentReferences[i].attachment = attachmentCount;
		colorAttachmentReferences[i].layout     = attachment.initialLayout;

		attachmentCount++;
	}

	VkSubpassDescription subpassDesc    = {};
	subpassDesc.pipelineBindPoint       = VK_PIPELINE_BIND_POINT_GRAPHICS;
	subpassDesc.colorAttachmentCount    = colorTargetCount;
	subpassDesc.pColorAttachments       = colorAttachmentReferences;
	subpassDesc.pDepthStencilAttachment = hasDepth ? &depthAttachmentReference : nullptr;

	VkRenderPassCreateInfo renderPassCreateInfo = {VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
	renderPassCreateInfo.attachmentCount        = attachmentCount;
	renderPassCreateInfo.pAttachments           = attachmentDesc;
	renderPassCreateInfo.subpassCount           = 1;
	renderPassCreateInfo.pSubpasses             = &subpassDesc;

	VkRenderPass renderPass = VK_NULL_HANDLE;
	V(vkCreateRenderPass(g_vulkanDevice, &renderPassCreateInfo, g_allocationCallbacks, &renderPass));

	g_device->m_renderPasses.insert(std::make_pair(key, renderPass));

	return renderPass;
}

VkRenderPass GfxDevice::createRenderPass(const GfxPassDesc& desc)
{
	RenderPassKey key = {};

	key.flags              = desc.flags;
	key.depthStencilFormat = g_device->m_resources.textures[desc.depth].desc.format;
	key.depthSampleCount   = g_device->m_resources.textures[desc.depth].desc.samples;

	u32 colorTargetCount = 0;
	for (u32 i = 0; i < GfxPassDesc::MaxTargets; ++i)
	{
		if (desc.color[i].valid())
		{
			colorTargetCount++;
			key.colorFormats[i] = g_device->m_resources.textures[desc.color[i]].desc.format;
			u32 sampleCount     = g_device->m_resources.textures[desc.color[i]].desc.samples;
			RUSH_ASSERT(key.colorSampleCount == 0 || key.colorSampleCount == sampleCount);
			key.colorSampleCount = sampleCount;
		}
		else
		{
			break;
		}
	}

	if (key.depthSampleCount == 0 && key.colorSampleCount != 0)
		key.depthSampleCount = key.colorSampleCount;
	if (key.depthSampleCount != 0 && key.colorSampleCount == 0)
		key.colorSampleCount = key.depthSampleCount;
	if (key.colorSampleCount == 0)
		key.colorSampleCount = 1;
	if (key.depthSampleCount == 0)
		key.depthSampleCount = 1;

	std::lock_guard lock(m_pipelineObjectMutex);

	auto existingPass = m_renderPasses.find(key);
	if (existingPass != m_renderPasses.end())
	{
		return existingPass->second;
	}

	bool discardColor      = !!(desc.flags & GfxPassFlags::DiscardColor);
	bool clearColor        = !!(desc.flags & GfxPassFlags::ClearColor);
	bool clearDepthStencil = !!(desc.flags & GfxPassFlags::ClearDepthStencil);

	VkAttachmentDescription attachmentDesc[1 + GfxPassDesc::MaxTargets] = {};
	u32                     attachmentCount                             = 0;

	VkAttachmentReference depthAttachmentReference = {};

	if (desc.depth.valid())
	{
		auto& attachment = attachmentDesc[attachmentCount];

		const auto& textureDesc = g_device->m_resources.textures[desc.depth].desc;

		attachment.samples        = convertSampleCount(textureDesc.samples);
		attachment.loadOp         = clearDepthStencil ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
		attachment.storeOp        = VK_ATTACHMENT_STORE_OP_STORE;
		attachment.stencilLoadOp  = clearDepthStencil ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
		attachment.stencilStoreOp = VK_ATTACHMENT_STORE_OP_STORE;
		attachment.initialLayout  = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
		attachment.finalLayout    = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
		attachment.format         = convertFormat(textureDesc.format);

		depthAttachmentReference.attachment = attachmentCount;
		depthAttachmentReference.layout     = attachment.initialLayout;

		attachmentCount++;
	}

	VkAttachmentReference colorAttachmentReferences[GfxPassDesc::MaxTargets] = {};
	for (u32 i = 0; i < colorTargetCount; ++i)
	{
		auto& attachment = attachmentDesc[attachmentCount];

		const auto& textureDesc = g_device->m_resources.textures[desc.color[i]].desc;

		attachment.format  = convertFormat(textureDesc.format);
		attachment.samples = convertSampleCount(textureDesc.samples);
		if (discardColor)
		{
			attachment.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
		}
		else if (clearColor)
		{
			attachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
		}
		else
		{
			attachment.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
		}
		attachment.storeOp        = VK_ATTACHMENT_STORE_OP_STORE;
		attachment.stencilLoadOp  = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
		attachment.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
		attachment.initialLayout  = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
		attachment.finalLayout    = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

		colorAttachmentReferences[i].attachment = attachmentCount;
		colorAttachmentReferences[i].layout     = attachment.initialLayout;

		attachmentCount++;
	}

	VkSubpassDescription subpassDesc    = {};
	subpassDesc.pipelineBindPoint       = VK_PIPELINE_BIND_POINT_GRAPHICS;
	subpassDesc.colorAttachmentCount    = colorTargetCount;
	subpassDesc.pColorAttachments       = colorAttachmentReferences;
	subpassDesc.pDepthStencilAttachment = desc.depth.valid() ? &depthAttachmentReference : nullptr;

	VkRenderPassCreateInfo renderPassCreateInfo = {VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
	renderPassCreateInfo.attachmentCount        = attachmentCount;
	renderPassCreateInfo.pAttachments           = attachmentDesc;
	renderPassCreateInfo.subpassCount           = 1;
	renderPassCreateInfo.pSubpasses             = &subpassDesc;

	// setup done
	VkRenderPass renderPass = VK_NULL_HANDLE;

	V(vkCreateRenderPass(m_vulkanDevice, &renderPassCreateInfo, g_allocationCallbacks, &renderPass));

	m_renderPasses.insert(std::make_pair(key, renderPass));

	return renderPass;
}

VkFramebuffer GfxDevice::createFrameBuffer(const GfxPassDesc& desc, VkRenderPass renderPass)
{
	FrameBufferKey key = {};

	key.renderPass    = renderPass;
	key.depthBufferId = g_device->m_resources.textures[desc.depth].getId();
	for (u32 i = 0; i < GfxPassDesc::MaxTargets; ++i)
	{
		if (desc.color[i].valid())
		{
			key.colorBufferId[i] = g_device->m_resources.textures[desc.color[i]].getId();
		}
		else
		{
			break;
		}
	}

	auto existingFrameBuffer = m_frameBuffers.find(key);
	if (existingFrameBuffer != m_frameBuffers.end())
	{
		return existingFrameBuffer->second;
	}

	u32 width  = UINT32_MAX;
	u32 height = UINT32_MAX;

	u32         attachmentCount = 0;
	VkImageView frameBufferAttachments[1 + GfxPassDesc::MaxTargets];

	if (desc.depth.valid())
	{
		TextureVK& texture                      = g_device->m_resources.textures[desc.depth];
		width                                   = min(width, texture.desc.width);
		height                                  = min(height, texture.desc.height);
		frameBufferAttachments[attachmentCount] = texture.depthStencilImageView;
		attachmentCount++;
	}

	for (u32 i = 0; i < GfxPassDesc::MaxTargets; ++i)
	{
		if (desc.color[i].valid())
		{
			TextureVK& texture                      = g_device->m_resources.textures[desc.color[i]];
			width                                   = min(width, texture.desc.width);
			height                                  = min(height, texture.desc.height);
			frameBufferAttachments[attachmentCount] = texture.imageView;
			attachmentCount++;
		}
		else
		{
			break;
		}
	}

	RUSH_ASSERT(attachmentCount);

	VkFramebufferCreateInfo frameBufferCreateInfo = {VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};

	frameBufferCreateInfo.renderPass      = renderPass;
	frameBufferCreateInfo.attachmentCount = attachmentCount;
	frameBufferCreateInfo.pAttachments    = frameBufferAttachments;
	frameBufferCreateInfo.width           = width;
	frameBufferCreateInfo.height          = height;
	frameBufferCreateInfo.layers          = 1;

	// setup done

	VkFramebuffer frameBuffer = VK_NULL_HANDLE;

	V(vkCreateFramebuffer(m_vulkanDevice, &frameBufferCreateInfo, g_allocationCallbacks, &frameBuffer));

	m_frameBuffers.insert(std::make_pair(key, frameBuffer));

	return frameBuffer;
}

void GfxDevice::createSwapChain()
{
	RUSH_ASSERT_MSG(!m_cfg.headless, "GfxDevice::createSwapChain called in headless mode.");
	RUSH_ASSERT(!m_backBufferAcquired);

	if (m_surfaceLost)
	{
		V(vkQueueWaitIdle(m_graphicsQueue));
		vkDestroySwapchainKHR(m_vulkanDevice, m_swapChain, g_allocationCallbacks);
		vkDestroySurfaceKHR(m_vulkanInstance, m_swapChainSurface, g_allocationCallbacks);
		m_swapChain        = VK_NULL_HANDLE;
		m_swapChainSurface = VK_NULL_HANDLE;
		m_surfaceLost      = false;
	}

	if (!m_swapChainSurface)
	{
#if defined(RUSH_PLATFORM_WINDOWS)
		VkWin32SurfaceCreateInfoKHR surfaceCreateInfo = {VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR};
		surfaceCreateInfo.hinstance                   = (HINSTANCE)GetModuleHandle(nullptr);
		surfaceCreateInfo.hwnd                        = HWND(m_window->nativeHandle());
		V(vkCreateWin32SurfaceKHR(m_vulkanInstance, &surfaceCreateInfo, g_allocationCallbacks, &m_swapChainSurface));
#elif defined(RUSH_PLATFORM_LINUX)
		VkXcbSurfaceCreateInfoKHR surfaceCreateInfo = {VK_STRUCTURE_TYPE_XCB_SURFACE_CREATE_INFO_KHR};
		surfaceCreateInfo.connection                = (xcb_connection_t*)m_window->nativeConnection();
		surfaceCreateInfo.window                    = (xcb_window_t)(uintptr_t(m_window->nativeHandle()) & 0xFFFFFFFF);
		V(vkCreateXcbSurfaceKHR(m_vulkanInstance, &surfaceCreateInfo, g_allocationCallbacks, &m_swapChainSurface));
#elif defined(RUSH_PLATFORM_MAC)
		VkMetalSurfaceCreateInfoEXT surfaceCreateInfo = {VK_STRUCTURE_TYPE_METAL_SURFACE_CREATE_INFO_EXT};
		surfaceCreateInfo.pLayer                      = static_cast<WindowMac*>(m_window)->getMetalLayer();
		V(vkCreateMetalSurfaceEXT(m_vulkanInstance, &surfaceCreateInfo, g_allocationCallbacks, &m_swapChainSurface));
#else
		RUSH_LOG_FATAL("GfxDevice::createSwapChain() is not implemented");
#endif
	}

	VkBool32 graphicsQueueSupportsPresent = false;

	vkGetPhysicalDeviceSurfaceSupportKHR(
	    m_physicalDevice, m_graphicsQueueIndex, m_swapChainSurface, &graphicsQueueSupportsPresent);

	RUSH_ASSERT(graphicsQueueSupportsPresent); // TODO: support configurations when this is not the case

	VkSurfaceCapabilitiesKHR surfCaps = {};
	V(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(m_physicalDevice, m_swapChainSurface, &surfCaps));

	auto enumeratedSurfaceFormats = enumerateSurfaceFormats(m_physicalDevice, m_swapChainSurface);

	const size_t none = enumeratedSurfaceFormats.size();
	size_t sdrIndex = none;
	size_t hdr10Index = none;
	size_t scrgbIndex = none;
	for (size_t i = 0; i < enumeratedSurfaceFormats.size(); ++i)
	{
		const VkSurfaceFormatKHR& it = enumeratedSurfaceFormats[i];
		if (sdrIndex == none && (it.format == VK_FORMAT_R8G8B8A8_UNORM || it.format == VK_FORMAT_B8G8R8A8_UNORM)
		    && it.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR)
		{
			sdrIndex = i;
		}
		if (hdr10Index == none && it.format == VK_FORMAT_A2B10G10R10_UNORM_PACK32
		    && it.colorSpace == VK_COLOR_SPACE_HDR10_ST2084_EXT)
		{
			hdr10Index = i;
		}
		if (scrgbIndex == none && it.format == VK_FORMAT_R16G16B16A16_SFLOAT
		    && it.colorSpace == VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT)
		{
			scrgbIndex = i;
		}
	}
	for (size_t i = 0; i < enumeratedSurfaceFormats.size() && sdrIndex == none; ++i)
	{
		const VkFormat format = enumeratedSurfaceFormats[i].format;
		if (format == VK_FORMAT_R8G8B8A8_UNORM || format == VK_FORMAT_B8G8R8A8_UNORM)
		{
			sdrIndex = i;
		}
	}
	if (sdrIndex == none)
	{
		RUSH_LOG_FATAL("Surface supports neither RGBA8 nor BGRA8 UNORM swap chain formats");
	}
	m_caps.hdrOutputSupported = hdr10Index != none || scrgbIndex != none;

	size_t preferredFormatIndex = sdrIndex;
	GfxOutputMode outputMode = GfxOutputMode::SDR;
	if (m_desiredOutputMode != GfxOutputMode::SDR)
	{
		const bool preferScrgb = m_desiredOutputMode == GfxOutputMode::ScRGB;
		if (preferScrgb ? scrgbIndex != none : hdr10Index == none && scrgbIndex != none)
		{
			preferredFormatIndex = scrgbIndex;
			outputMode = GfxOutputMode::ScRGB;
		}
		else if (hdr10Index != none)
		{
			preferredFormatIndex = hdr10Index;
			outputMode = GfxOutputMode::HDR10;
		}
	}
	if (outputMode != m_desiredOutputMode)
	{
		RUSH_LOG("Output mode %u unavailable on this surface, using %u", u32(m_desiredOutputMode), u32(outputMode));
	}
	m_outputMode = outputMode;
	m_desiredOutputMode = outputMode;
	m_caps.outputMode = outputMode;
	m_caps.displayHeadroom = 0.0f;

	const VkFormat        swapChainColorFormat = enumeratedSurfaceFormats[preferredFormatIndex].format;
	const VkColorSpaceKHR swapChainColorSpace  = enumeratedSurfaceFormats[preferredFormatIndex].colorSpace;
	GfxFormat swapChainFormat = GfxFormat_RGBA8_Unorm;
	switch (swapChainColorFormat)
	{
	case VK_FORMAT_B8G8R8A8_UNORM: swapChainFormat = GfxFormat_BGRA8_Unorm; break;
	case VK_FORMAT_A2B10G10R10_UNORM_PACK32: swapChainFormat = GfxFormat_RGB10A2_Unorm; break;
	case VK_FORMAT_R16G16B16A16_SFLOAT: swapChainFormat = GfxFormat_RGBA16_Float; break;
	default: break;
	}

	// Back buffer passes need these even while no swap chain exists
	m_caps.backBufferDesc.colorFormats[0] = swapChainFormat;
	m_caps.backBufferDesc.depthFormat     = m_cfg.backBufferDepth ? GfxFormat_D32_Float_S8_Uint : GfxFormat_Unknown;

	VkExtent2D extent = surfCaps.currentExtent;
	if (extent.width == 0xFFFFFFFF)
	{
		// The swap chain sets the surface size
		const Tuple2i framebufferSize = m_window->getFramebufferSize();
		extent.width  = clamp(u32(max(framebufferSize.x, 0)), surfCaps.minImageExtent.width, surfCaps.maxImageExtent.width);
		extent.height = clamp(u32(max(framebufferSize.y, 0)), surfCaps.minImageExtent.height, surfCaps.maxImageExtent.height);
	}
	if (extent.width == 0 || extent.height == 0)
	{
		// Minimized: nothing can be presented until the surface has an area again
		m_swapChainValid = false;
		return;
	}

	V(vkQueueWaitIdle(m_graphicsQueue));

	m_swapChainExtent = extent;

	u32 presentModeCount = 0;
	V(vkGetPhysicalDeviceSurfacePresentModesKHR(m_physicalDevice, m_swapChainSurface, &presentModeCount, nullptr));

	m_availablePresentModes.resize(presentModeCount);
	V(vkGetPhysicalDeviceSurfacePresentModesKHR(
	    m_physicalDevice, m_swapChainSurface, &presentModeCount, m_availablePresentModes.data()));

	auto presentModeSupported = [&](VkPresentModeKHR mode) {
		return std::find(m_availablePresentModes.begin(), m_availablePresentModes.end(), mode) !=
		       m_availablePresentModes.end();
	};

	m_caps.presentModes = 0;
	for (u32 mode = 0; mode < u32(GfxPresentMode::count); ++mode)
	{
		if (presentModeSupported(toVkPresentMode(GfxPresentMode(mode))))
		{
			m_caps.presentModes |= 1u << mode;
		}
	}

	VkPresentModeKHR pendingPresentMode = VK_PRESENT_MODE_FIFO_KHR;
	if (presentModeSupported(toVkPresentMode(m_desiredPresentMode)))
	{
		pendingPresentMode = toVkPresentMode(m_desiredPresentMode);
	}
	else if (!Gfx_IsPresentModeSynced(m_desiredPresentMode))
	{
		for (const VkPresentModeKHR mode :
		    {VK_PRESENT_MODE_IMMEDIATE_KHR, VK_PRESENT_MODE_FIFO_RELAXED_KHR, VK_PRESENT_MODE_MAILBOX_KHR})
		{
			if (presentModeSupported(mode))
			{
				pendingPresentMode = mode;
				break;
			}
		}
	}

	m_requestedPresentMode = m_desiredPresentMode;

	RUSH_ASSERT(presentModeSupported(pendingPresentMode));

	u32 desiredSwapChainImageCount = max<u32>(m_desiredSwapChainImageCount, surfCaps.minImageCount);
	if (surfCaps.maxImageCount != 0)
	{
		desiredSwapChainImageCount = min<u32>(desiredSwapChainImageCount, surfCaps.maxImageCount);
	}

	// Screenshots copy from the back buffer
	m_swapChainCopySupported = (surfCaps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) != 0;

	VkCompositeAlphaFlagBitsKHR compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
	if (!(surfCaps.supportedCompositeAlpha & compositeAlpha))
	{
		// Exactly one bit is chosen: the lowest supported one
		compositeAlpha = VkCompositeAlphaFlagBitsKHR(
		    surfCaps.supportedCompositeAlpha & (~surfCaps.supportedCompositeAlpha + 1));
	}

	m_swapChainPresentId   = false;
	m_swapChainTimingStage = 0;
	m_swapChainRelativePresent = false;

	if (m_supportedExtensions.KHR_present_id2)
	{
		VkPhysicalDeviceSurfaceInfo2KHR       surfaceInfo = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SURFACE_INFO_2_KHR};
		VkSurfaceCapabilities2KHR             caps2       = {VK_STRUCTURE_TYPE_SURFACE_CAPABILITIES_2_KHR};
		VkSurfaceCapabilitiesPresentId2KHR    id2         = {VK_STRUCTURE_TYPE_SURFACE_CAPABILITIES_PRESENT_ID_2_KHR};
		VkPresentTimingSurfaceCapabilitiesEXT timing      = {VK_STRUCTURE_TYPE_PRESENT_TIMING_SURFACE_CAPABILITIES_EXT};
		surfaceInfo.surface = m_swapChainSurface;
		caps2.pNext         = &id2;
		id2.pNext           = m_supportedExtensions.EXT_present_timing ? &timing : nullptr;

		if (vkGetPhysicalDeviceSurfaceCapabilities2KHR(m_physicalDevice, &surfaceInfo, &caps2) == VK_SUCCESS)
		{
			m_swapChainPresentId = id2.presentId2Supported;
			if (m_swapChainPresentId && m_supportedExtensions.EXT_present_timing && timing.presentTimingSupported)
			{
				for (const VkPresentStageFlagBitsEXT stage : {VK_PRESENT_STAGE_IMAGE_FIRST_PIXEL_OUT_BIT_EXT,
				         VK_PRESENT_STAGE_IMAGE_FIRST_PIXEL_VISIBLE_BIT_EXT, VK_PRESENT_STAGE_REQUEST_DEQUEUED_BIT_EXT,
				         VK_PRESENT_STAGE_QUEUE_OPERATIONS_END_BIT_EXT})
				{
					if (timing.presentStageQueries & stage)
					{
						m_swapChainTimingStage = stage;
						break;
					}
				}

				m_swapChainRelativePresent = m_swapChainTimingStage && m_presentTimingFeatures.presentAtRelativeTime && timing.presentAtRelativeTimeSupported
					&& (pendingPresentMode == VK_PRESENT_MODE_FIFO_KHR || pendingPresentMode == VK_PRESENT_MODE_FIFO_RELAXED_KHR);
			}
		}
	}

	VkSwapchainCreateInfoKHR swapChainCreateInfo = {VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
	swapChainCreateInfo.flags = (m_swapChainPresentId ? VK_SWAPCHAIN_CREATE_PRESENT_ID_2_BIT_KHR : 0)
		| (m_swapChainTimingStage ? VK_SWAPCHAIN_CREATE_PRESENT_TIMING_BIT_EXT : 0);
	swapChainCreateInfo.surface                  = m_swapChainSurface;
	swapChainCreateInfo.minImageCount            = desiredSwapChainImageCount;
	swapChainCreateInfo.imageFormat              = swapChainColorFormat;
	swapChainCreateInfo.imageColorSpace          = swapChainColorSpace;
	swapChainCreateInfo.imageExtent              = m_swapChainExtent;
	swapChainCreateInfo.imageUsage =
	    VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | (m_swapChainCopySupported ? VK_IMAGE_USAGE_TRANSFER_SRC_BIT : 0);
	swapChainCreateInfo.preTransform =
	    (surfCaps.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR) ? VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR
	                                                                          : surfCaps.currentTransform;
	swapChainCreateInfo.imageArrayLayers      = 1;
	swapChainCreateInfo.imageSharingMode      = VK_SHARING_MODE_EXCLUSIVE;
	swapChainCreateInfo.queueFamilyIndexCount = 0;
	swapChainCreateInfo.pQueueFamilyIndices   = nullptr;
	swapChainCreateInfo.presentMode           = pendingPresentMode;
	swapChainCreateInfo.oldSwapchain          = m_swapChain;
	swapChainCreateInfo.clipped               = true;
	swapChainCreateInfo.compositeAlpha        = compositeAlpha;

	m_depthBufferTexture.reset();
	if (m_cfg.backBufferDepth)
	{
		const GfxTextureDesc depthBufferDesc = GfxTextureDesc::make2D(m_swapChainExtent.width, m_swapChainExtent.height,
		    m_caps.backBufferDesc.depthFormat, GfxUsageFlags::DepthStencil);
		m_depthBufferTexture = retainResource(m_resources.textures, TextureVK::create(depthBufferDesc, nullptr, 0, nullptr));
	}

	auto oldSwapChain = m_swapChain;

	V(vkCreateSwapchainKHR(m_vulkanDevice, &swapChainCreateInfo, g_allocationCallbacks, &m_swapChain));

	if (oldSwapChain)
	{
		vkDestroySwapchainKHR(m_vulkanDevice, oldSwapChain, g_allocationCallbacks);
	}
	applyHdrMetadata();
	createPresentTiming();

	u32 swapChainImageCount = 0;
	V(vkGetSwapchainImagesKHR(m_vulkanDevice, m_swapChain, &swapChainImageCount, nullptr));

	// The queue is idle, so no acquire semaphore has a pending wait. The count can change (e.g. present mode).
	for (auto& it : m_frameData)
	{
		if (it.presentCompleteSemaphore)
		{
			if (it.presentCompleteSemaphoreWaited)
			{
				freeSemaphore(it.presentCompleteSemaphore);
			}
			else
			{
				vkDestroySemaphore(m_vulkanDevice, it.presentCompleteSemaphore, g_allocationCallbacks);
			}
			it.presentCompleteSemaphore = VK_NULL_HANDLE;
		}
		it.presentCompleteSemaphoreWaited = false;
	}

	m_frameData.resize(swapChainImageCount);
	m_frameDataIndex = min<u32>(m_frameDataIndex, swapChainImageCount - 1);
	m_currentFrame   = &m_frameData[m_frameDataIndex];

	m_swapChainImages.resize(swapChainImageCount);

	// The queue is idle, so no present still waits on the old ones
	for (VkSemaphore semaphore : m_renderCompleteSemaphores)
	{
		vkDestroySemaphore(m_vulkanDevice, semaphore, g_allocationCallbacks);
	}
	m_renderCompleteSemaphores.resize(swapChainImageCount);
	for (VkSemaphore& semaphore : m_renderCompleteSemaphores)
	{
		VkSemaphoreCreateInfo semaphoreCreateInfo = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
		V(vkCreateSemaphore(m_vulkanDevice, &semaphoreCreateInfo, g_allocationCallbacks, &semaphore));
		debugRegister(semaphore, "RenderCompleteSemaphore");
	}

	for (auto& it : m_swapChainTextures)
	{
		it.reset();
	}
	m_swapChainTextures.resize(swapChainImageCount);

	V(vkGetSwapchainImagesKHR(m_vulkanDevice, m_swapChain, &swapChainImageCount, m_swapChainImages.data()));

	for (u32 i = 0; i < swapChainImageCount; ++i)
	{
		GfxTextureDesc textureDesc = GfxTextureDesc::make2D(
		    m_swapChainExtent.width, m_swapChainExtent.height, swapChainFormat, GfxUsageFlags::RenderTarget);
		m_swapChainTextures[i] =
		    retainResource(m_resources.textures, TextureVK::create(textureDesc, m_swapChainImages[i], VK_IMAGE_LAYOUT_UNDEFINED));
	}

	m_presentInterval      = m_desiredPresentInterval;
	m_swapChainPresentMode = pendingPresentMode;

	m_swapChainValid      = true;
	m_swapChainSuboptimal = false;
}

void GfxDevice::applyHdrMetadata()
{
	if (!m_swapChain || m_outputMode != GfxOutputMode::HDR10 || !m_supportedExtensions.EXT_hdr_metadata || !vkSetHdrMetadataEXT)
	{
		return;
	}
	VkHdrMetadataEXT metadata            = {VK_STRUCTURE_TYPE_HDR_METADATA_EXT};
	metadata.displayPrimaryRed           = {0.708f, 0.292f};
	metadata.displayPrimaryGreen         = {0.170f, 0.797f};
	metadata.displayPrimaryBlue          = {0.131f, 0.046f};
	metadata.whitePoint                  = {0.3127f, 0.3290f};
	metadata.maxLuminance                = m_hdrMaxLuminanceNits;
	metadata.minLuminance                = 0.001f;
	metadata.maxContentLightLevel        = m_hdrMaxLuminanceNits;
	metadata.maxFrameAverageLightLevel   = m_hdrMaxFrameAverageNits;
	vkSetHdrMetadataEXT(m_vulkanDevice, 1, &m_swapChain, &metadata);
}

bool GfxDevice::acquireBackBuffer()
{
	if (m_backBufferAcquired)
	{
		return true;
	}
	if (m_cfg.headless || m_skipPresent || !m_swapChainValid)
	{
		return false;
	}

	VkSemaphore presentCompleteSemaphore = allocSemaphore();

	u32       nextSwapChainIndex = ~0u;
	const u64 waitBegin          = Timer::nowNs();
	VkResult  result             = vkAcquireNextImageKHR(
        m_vulkanDevice, m_swapChain, UINT64_MAX, presentCompleteSemaphore, VK_NULL_HANDLE, &nextSwapChainIndex);
	Gfx_RecordDisplayWait(m_stats, waitBegin, Timer::nowNs());

	if (result == VK_ERROR_OUT_OF_DATE_KHR || result == VK_ERROR_SURFACE_LOST_KHR)
	{
		// Recreating resizes m_frameData, which this frame is recording into, so the next frame does it
		freeSemaphore(presentCompleteSemaphore);
		m_swapChainValid = false;
		m_surfaceLost    = result == VK_ERROR_SURFACE_LOST_KHR;
		return false;
	}
	if (result != VK_SUCCESS && result != VK_SUBOPTIMAL_KHR)
	{
		RUSH_LOG_FATAL("vkAcquireNextImageKHR returned code %d (%s)", result, toString(result));
	}

	if (m_currentFrame->presentCompleteSemaphore)
	{
		RUSH_ASSERT(m_currentFrame->presentCompleteSemaphoreWaited);
		freeSemaphore(m_currentFrame->presentCompleteSemaphore);
	}
	m_currentFrame->presentCompleteSemaphore       = presentCompleteSemaphore;
	m_currentFrame->presentCompleteSemaphoreWaited = false;

	// Presented anyway, then recreated
	m_swapChainSuboptimal = result == VK_SUBOPTIMAL_KHR;
	m_swapChainIndex      = nextSwapChainIndex;
	m_backBufferAcquired  = true;
	return true;
}

GfxTexture GfxDevice::backBufferTexture()
{
	if (acquireBackBuffer())
	{
		return m_swapChainTextures[m_swapChainIndex].get();
	}
	m_offscreenBackBufferUsed = true;

	const u32 width  = max<u32>(m_swapChainExtent.width, 1);
	const u32 height = max<u32>(m_swapChainExtent.height, 1);
	const GfxFormat format = m_caps.backBufferDesc.colorFormats[0];

	const GfxTextureDesc* current =
	    m_offscreenBackBuffer.valid() ? &m_resources.textures[m_offscreenBackBuffer.get()].desc : nullptr;
	if (!current || current->width != width || current->height != height || current->format != format)
	{
		m_offscreenBackBuffer = retainResource(m_resources.textures,
		    TextureVK::create(GfxTextureDesc::make2D(width, height, format, GfxUsageFlags::RenderTarget | GfxUsageFlags::TransferSrc), nullptr, 0, nullptr));
	}
	if (m_cfg.backBufferDepth && !m_depthBufferTexture.valid())
	{
		m_depthBufferTexture = retainResource(m_resources.textures,
		    TextureVK::create(GfxTextureDesc::make2D(width, height, m_caps.backBufferDesc.depthFormat, GfxUsageFlags::DepthStencil),
		        nullptr, 0, nullptr));
	}
	return m_offscreenBackBuffer.get();
}

GfxDevice::FrameData::FrameData() {}

static void sealDestructionEpoch(GfxDevice* device, u64 progressValue)
{
	if (device->m_pendingDestructionQueue->items.empty())
	{
		return;
	}
	DestructionEpoch epoch;
	epoch.progressId = GfxProgressId{progressValue};
	epoch.queue = std::move(device->m_pendingDestructionQueue);
	device->m_destructionEpochs.push_back(std::move(epoch));
	device->m_pendingDestructionQueue = UniquePtr<DestructionQueueVK>(new DestructionQueueVK);
}

static void drainCompletedDestructionEpochs(GfxDevice* device)
{
	if (device->m_destructionEpochs.empty())
	{
		return;
	}

	u64 counterValue = 0;
	V(vkGetSemaphoreCounterValue(device->m_vulkanDevice, device->m_progressSemaphore, &counterValue));

	u32 completedCount = 0;
	for (auto& epoch : device->m_destructionEpochs)
	{
		if (counterValue >= epoch.progressId.value)
		{
			epoch.queue->flush(device);
			++completedCount;
		}
		else
		{
			break;
		}
	}

	if (completedCount > 0)
	{
		const u32 remaining = u32(device->m_destructionEpochs.size()) - completedCount;
		for (u32 i = 0; i < remaining; ++i)
		{
			device->m_destructionEpochs[i] = std::move(device->m_destructionEpochs[i + completedCount]);
		}
		device->m_destructionEpochs.resize(remaining);
	}
}

inline void recycleContext(GfxContext* context)
{
	GfxContext* temp = allocateContext(context->m_type, "Recycled");

	std::swap(context->m_commandBuffer, temp->m_commandBuffer);
	std::swap(context->m_fence, temp->m_fence);

	enqueueDestroy(temp);
}

void GfxDevice::beginFrame()
{
	RUSH_ASSERT(!m_backBufferAcquired);

	m_skipPresent             = false;
	m_offscreenBackBufferUsed = false;
	if (!m_cfg.headless && !m_swapChainValid)
	{
		createSwapChain();
	}

	m_frameDataIndex          = (m_frameDataIndex + 1) % u32(m_frameData.size());
	m_currentFrame             = &m_frameData[m_frameDataIndex];
	m_currentFrame->frameIndex = g_device->m_frameCount;

	if (m_currentFrame->lastPresentProgressId)
	{
		const u64 waitBegin = Timer::nowNs();
		Gfx_QueryProgress(m_currentFrame->lastPresentProgressId, GfxProgressFlags::Wait);
		Gfx_RecordDisplayWait(m_stats, waitBegin, Timer::nowNs());
		m_currentFrame->lastPresentProgressId = {};
		m_currentFrame->lastGraphicsFence = VK_NULL_HANDLE;
	}
	else if (m_currentFrame->lastGraphicsFence)
	{
		V(vkWaitForFences(g_vulkanDevice, 1, &m_currentFrame->lastGraphicsFence, true, UINT64_MAX));
		m_currentFrame->lastGraphicsFence = VK_NULL_HANDLE;
	}

	drainCompletedDestructionEpochs(this);

	for (auto& it : m_currentFrame->descriptorPools)
	{
		it.reset();
		m_currentFrame->availableDescriptorPools.push_back(std::move(it));
	}
	m_currentFrame->descriptorPools.clear();

	extendDescriptorPool(m_currentFrame);
}

void GfxDevice::endFrame() 
{
	// Full blocks return to their allocator once the GPU is done with this frame
	for (MemoryAllocatorVK* allocator : {&m_transientLocalAllocator, &m_transientHostAllocator})
	{
		for (const MemoryBlockVK& block : allocator->m_fullBlocks)
		{
			m_pendingDestructionQueue->push(TransientMemoryBlockVK{block, allocator});
		}
		allocator->m_fullBlocks.clear();

		for (size_t i = 0; i < allocator->m_availableBlocks.size(); ++i)
		{
			MemoryBlockVK& block = allocator->m_availableBlocks[i];
			if (++block.idleFrames > MemoryAllocatorVK::m_maxIdleFrames)
			{
				allocator->freeBlock(block, false);
				allocator->m_availableBlocks.remove(i);
				break;
			}
		}
	}
}

u32 GfxDevice::memoryTypeFromProperties(u32 memoryTypeBits, VkFlags requiredFlags, VkFlags incompatibleFlags)
{
	static_assert(VK_MAX_MEMORY_TYPES == 32,
	    "VK_MAX_MEMORY_TYPES is expected to be 32 to match VkMemoryRequirements::memoryTypeBits");
	for (u32 i = 0; i < m_deviceMemoryProps.memoryTypeCount; i++)
	{
		const VkMemoryPropertyFlags flags = m_deviceMemoryProps.memoryTypes[i].propertyFlags;
		if (((memoryTypeBits >> i) & 1) && !(flags & incompatibleFlags) && (flags & requiredFlags) == requiredFlags)
		{
			return i;
		}
	}

	return 0xFFFFFFFF;
}

// CPU-written staging and transient data. Coherent, so writes need no flush.
u32 GfxDevice::uploadMemoryType(u32 memoryTypeBits)
{
	const VkFlags coherent = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
	const VkFlags cached   = VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
	const VkFlags local    = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;

	const struct
	{
		VkFlags required;
		VkFlags incompatible;
	} preferences[] = {
	    {coherent | cached | local, 0},
	    {coherent | cached, local},
	    {coherent | cached, 0},
	    {coherent | local, 0},
	    {coherent, 0},
	};

	for (const auto& preference : preferences)
	{
		const u32 type = memoryTypeFromProperties(memoryTypeBits, preference.required, preference.incompatible);
		if (type != 0xFFFFFFFF)
		{
			return type;
		}
	}

	return 0xFFFFFFFF;
}

// CPU readback wants cached memory: uncached (write-combined, or VRAM through
// the BAR) reads crawl. Cached but not coherent must be invalidated before reads.
u32 GfxDevice::readbackMemoryType(u32 memoryTypeBits, bool* outNonCoherent)
{
	const VkFlags visible  = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
	const VkFlags coherent = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
	const VkFlags cached   = VK_MEMORY_PROPERTY_HOST_CACHED_BIT;

	for (const VkFlags required : {visible | cached | coherent, visible | cached, visible | coherent})
	{
		const u32 type = memoryTypeFromProperties(memoryTypeBits, required);
		if (type != 0xFFFFFFFF)
		{
			*outNonCoherent = !(m_deviceMemoryProps.memoryTypes[type].propertyFlags & coherent);
			return type;
		}
	}

	*outNonCoherent = false;
	return 0xFFFFFFFF;
}

void MemoryAllocatorVK::init(bool hostVisible)
{
	RUSH_ASSERT(m_availableBlocks.empty() && m_fullBlocks.empty());
	m_hostVisible = hostVisible;
}

MemoryBlockVK MemoryAllocatorVK::alloc(u64 size, u64 alignment)
{
	for (;;)
	{
		if (m_availableBlocks.empty())
		{
			u64 blockSize = max<u64>(size, m_defaultBlockSize);
			addBlock(allocBlock(blockSize));
		}

		MemoryBlockVK& currentBlock  = m_availableBlocks.back();
		u64            alignedOffset = alignCeilingPow2(currentBlock.offset, alignment);

		if (alignedOffset + size > currentBlock.size)
		{
			m_fullBlocks.push_back(currentBlock);
			m_availableBlocks.pop_back();
			continue;
		}

		MemoryBlockVK result;

		result.memory       = currentBlock.memory;
		result.offset       = alignedOffset;
		result.size         = size;
		result.buffer       = currentBlock.buffer;
		result.mappedBuffer = offsetPtr(currentBlock.mappedBuffer, (size_t)alignedOffset);
		result.deviceAddress = currentBlock.deviceAddress + alignedOffset;

		currentBlock.offset     = alignedOffset + size;
		currentBlock.idleFrames = 0;

		return result;
	}
}

void MemoryAllocatorVK::addBlock(const MemoryBlockVK& block)
{
	RUSH_ASSERT(block.offset == 0);
	RUSH_ASSERT(block.memory != VK_NULL_HANDLE);
	RUSH_ASSERT(block.buffer != VK_NULL_HANDLE);
	m_availableBlocks.push_back(block);
}

void MemoryAllocatorVK::releaseBlocks(bool immediate)
{
	for (MemoryBlockVK& block : m_fullBlocks)
	{
		freeBlock(block, immediate);
	}

	for (MemoryBlockVK& block : m_availableBlocks)
	{
		freeBlock(block, immediate);
	}

	m_fullBlocks.clear();
	m_availableBlocks.clear();
}

MemoryBlockVK MemoryAllocatorVK::allocBlock(u64 blockSize)
{
	MemoryBlockVK block = {};
	block.size          = blockSize;

	VkBufferCreateInfo bufferCreateInfo = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
	bufferCreateInfo.usage              = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
	                         VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT |
	                         VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
	                         VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
	                         VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT;

	const bool needDeviceAddress = g_device->m_bufferDeviceAddressFeatures.bufferDeviceAddress;
	VkMemoryAllocateFlagsInfo allocFlags = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO };
	if (needDeviceAddress)
	{
		allocFlags.flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT;
		bufferCreateInfo.usage |= VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
	}

	if (g_device->m_supportedExtensions.KHR_ray_tracing)
	{
		bufferCreateInfo.usage |= VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR;
	}

	bufferCreateInfo.size = blockSize;

	V(vkCreateBuffer(g_vulkanDevice, &bufferCreateInfo, g_allocationCallbacks, &block.buffer));

	VkMemoryRequirements memoryReq = {};
	vkGetBufferMemoryRequirements(g_vulkanDevice, block.buffer, &memoryReq);

	VkMemoryAllocateInfo allocInfo = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
	allocInfo.pNext = &allocFlags;
	allocInfo.allocationSize       = memoryReq.size;
	allocInfo.memoryTypeIndex      = m_hostVisible
	                                     ? g_device->uploadMemoryType(memoryReq.memoryTypeBits)
	                                     : g_device->memoryTypeFromProperties(
	                                           memoryReq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
	RUSH_ASSERT(allocInfo.memoryTypeIndex != 0xFFFFFFFF);

	V(vkAllocateMemory(g_vulkanDevice, &allocInfo, g_allocationCallbacks, &block.memory));
	V(vkBindBufferMemory(g_vulkanDevice, block.buffer, block.memory, 0));

	if (needDeviceAddress)
	{
		VkBufferDeviceAddressInfo deviceAddressInfo = { VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO };
		deviceAddressInfo.buffer = block.buffer;
		block.deviceAddress = vkGetBufferDeviceAddressKHR(g_vulkanDevice, &deviceAddressInfo);
	}
	else
	{
		block.deviceAddress = 0;
	}

	if (m_hostVisible)
	{
		V(vkMapMemory(g_vulkanDevice, block.memory, 0, blockSize, 0, &block.mappedBuffer));
	}

	return block;
}

void MemoryAllocatorVK::freeBlock(MemoryBlockVK block, bool immediate)
{
	if (m_hostVisible)
	{
		vkUnmapMemory(g_vulkanDevice, block.memory);
	}

	if (immediate)
	{
		vkDestroyBuffer(g_vulkanDevice, block.buffer, g_allocationCallbacks);
		vkFreeMemory(g_vulkanDevice, block.memory, g_allocationCallbacks);
	}
	else
	{
		enqueueDestroy(block.buffer);
		enqueueDestroy(block.memory);
	}
}

DeviceAllocationVK DeviceMemoryVK::allocate(const Request& request)
{
	RUSH_ASSERT(request.memoryType < VK_MAX_MEMORY_TYPES);
	const VkMemoryType& type = g_device->m_deviceMemoryProps.memoryTypes[request.memoryType];
	const bool nonCoherent   = (type.propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) &&
	                         !(type.propertyFlags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
	// Non-coherent ranges are flushed and invalidated whole atoms at a time
	const u64 atom = nonCoherent ? g_device->m_physicalDeviceProps.limits.nonCoherentAtomSize : 1;
	RUSH_ASSERT(std::has_single_bit(atom) && std::has_single_bit(u64(request.requirements.alignment)));
	const auto alignUp = [](u64 x, u64 alignment) { return (x + alignment - 1) & ~(alignment - 1); };

	DeviceAllocationVK result;
	result.size = alignUp(request.requirements.size, atom);
	if (request.dedicated || result.size > MaxBlockSize / 2)
	{
		result.memory = allocateMemory(request, result.size, &result.mapped);
		return result;
	}

	const u32           poolIndex = request.memoryType * 2 + u32(request.kind);
	std::vector<Block>& pool      = m_pools[poolIndex];
	const u64           alignment = max<u64>(request.requirements.alignment, atom);
	result.pool                   = poolIndex;
	for (Block& block : pool)
	{
		result.range = block.ranges.allocate(result.size, alignment);
		if (result.range.valid())
		{
			result.memory = block.memory;
			result.offset = result.range.offset;
			result.mapped = block.mapped ? block.mapped + result.offset : nullptr;
			return result;
		}
	}

	// Blocks grow from 1/8 of the maximum, so small apps reserve little
	const u64 heapSize     = g_device->m_deviceMemoryProps.memoryHeaps[type.heapIndex].size;
	const u64 maxBlockSize = min(MaxBlockSize, heapSize / 8);
	const u64 growthSize   = maxBlockSize >> (3 - min<size_t>(pool.size(), 3));
	const u64 blockSize    = alignUp(max(min(maxBlockSize, max(growthSize, std::bit_ceil(result.size))), result.size), atom);

	Request blockRequest   = request;
	blockRequest.dedicated = false;
	Block& block           = pool.emplace_back();
	block.memory           = allocateMemory(blockRequest, blockSize, &block.mapped);
	block.ranges.reset(blockSize);

	result.range  = block.ranges.allocate(result.size, alignment);
	result.memory = block.memory;
	result.offset = result.range.offset;
	result.mapped = block.mapped ? block.mapped + result.offset : nullptr;
	RUSH_ASSERT(result.range.valid());
	return result;
}

void DeviceMemoryVK::free(const DeviceAllocationVK& allocation)
{
	if (allocation.pool == ~0u)
	{
		freeMemory(allocation.memory, allocation.mapped);
		return;
	}

	std::vector<Block>& pool = m_pools[allocation.pool];
	const auto it = std::find_if(pool.begin(), pool.end(), [&](const Block& b) { return b.memory == allocation.memory; });
	RUSH_ASSERT(it != pool.end());
	it->ranges.free(allocation.range);
	if (it->ranges.freeSize() != it->ranges.size())
	{
		return;
	}

	// Keep one empty block per pool, so resources created every frame do not reallocate blocks
	for (const Block& other : pool)
	{
		if (&other != &*it && other.ranges.freeSize() == other.ranges.size())
		{
			freeMemory(it->memory, it->mapped);
			pool.erase(it);
			return;
		}
	}
}

void DeviceMemoryVK::release()
{
	for (std::vector<Block>& pool : m_pools)
	{
		for (const Block& block : pool)
		{
			freeMemory(block.memory, block.mapped);
		}
		pool.clear();
	}
}

VkDeviceMemory DeviceMemoryVK::allocateMemory(const Request& request, u64 size, u8** outMapped)
{
	VkMemoryDedicatedAllocateInfo dedicatedInfo = {VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
	dedicatedInfo.image                         = request.image;
	dedicatedInfo.buffer                        = request.buffer;

	VkMemoryAllocateFlagsInfo flagsInfo = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO};
	flagsInfo.pNext                     = request.dedicated ? &dedicatedInfo : nullptr;
	if (request.kind == Kind::Buffer && g_device->m_bufferDeviceAddressFeatures.bufferDeviceAddress)
	{
		flagsInfo.flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT;
	}

	VkMemoryAllocateInfo allocInfo = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
	allocInfo.pNext                = &flagsInfo;
	allocInfo.allocationSize       = size;
	allocInfo.memoryTypeIndex      = request.memoryType;

	VkDeviceMemory memory = VK_NULL_HANDLE;
	V(vkAllocateMemory(g_vulkanDevice, &allocInfo, g_allocationCallbacks, &memory));

	*outMapped = nullptr;
	if (g_device->m_deviceMemoryProps.memoryTypes[request.memoryType].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)
	{
		void* mapped = nullptr;
		V(vkMapMemory(g_vulkanDevice, memory, 0, VK_WHOLE_SIZE, 0, &mapped));
		*outMapped = static_cast<u8*>(mapped);
	}
	return memory;
}

void DeviceMemoryVK::freeMemory(VkDeviceMemory memory, u8* mapped)
{
	if (mapped)
	{
		vkUnmapMemory(g_vulkanDevice, memory);
	}
	vkFreeMemory(g_vulkanDevice, memory, g_allocationCallbacks);
}

// Allocates memory for a buffer or an image and binds it
template <typename ChooseType>
static DeviceAllocationVK allocateAndBind(VkBuffer buffer, VkImage image, ChooseType&& chooseType)
{
	VkMemoryDedicatedRequirements dedicated = {VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS};
	VkMemoryRequirements2         reqs      = {VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2, &dedicated};

	DeviceMemoryVK::Request request;
	request.buffer = buffer;
	request.image  = image;
	if (image)
	{
		VkImageMemoryRequirementsInfo2 info = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_REQUIREMENTS_INFO_2};
		info.image                          = image;
		vkGetImageMemoryRequirements2(g_vulkanDevice, &info, &reqs);
		request.kind = DeviceMemoryVK::Kind::Image;
	}
	else
	{
		VkBufferMemoryRequirementsInfo2 info = {VK_STRUCTURE_TYPE_BUFFER_MEMORY_REQUIREMENTS_INFO_2};
		info.buffer                          = buffer;
		vkGetBufferMemoryRequirements2(g_vulkanDevice, &info, &reqs);
		request.kind = DeviceMemoryVK::Kind::Buffer;
	}
	request.requirements = reqs.memoryRequirements;
	request.memoryType   = chooseType(reqs.memoryRequirements.memoryTypeBits);
	request.dedicated    = dedicated.requiresDedicatedAllocation || dedicated.prefersDedicatedAllocation;

	const DeviceAllocationVK allocation = g_device->m_deviceMemory.allocate(request);
	if (image)
	{
		V(vkBindImageMemory(g_vulkanDevice, image, allocation.memory, allocation.offset));
	}
	else
	{
		V(vkBindBufferMemory(g_vulkanDevice, buffer, allocation.memory, allocation.offset));
	}
	return allocation;
}

inline VkCommandPool getCommandPoolByContextType(GfxDevice* device, GfxContextType contextType)
{
	switch (contextType)
	{
	default: return VK_NULL_HANDLE;
	case GfxContextType::Graphics: return device->m_graphicsCommandPool;
	case GfxContextType::Compute: return device->m_computeCommandPool;
	case GfxContextType::Transfer: return device->m_transferCommandPool;
	}
}

GfxContext::GfxContext(GfxDevice* device, GfxContextType contextType)
    : m_type(contextType)
    , m_device(device)
    , m_vulkanDevice(device->m_vulkanDevice)
{
	VkCommandPool commandPool = getCommandPoolByContextType(m_device, contextType);

	RUSH_ASSERT(m_vulkanDevice);
	RUSH_ASSERT(commandPool);

	memset(&m_currentRenderRect, 0, sizeof(m_currentRenderRect));
	memset(&m_pending.constantBufferOffsets, 0, sizeof(m_pending.constantBufferOffsets));

	VkFenceCreateInfo fenceCreateInfo = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
	fenceCreateInfo.flags             = VK_FENCE_CREATE_SIGNALED_BIT;
	vkCreateFence(m_vulkanDevice, &fenceCreateInfo, g_allocationCallbacks, &m_fence);
	debugRegister(m_fence, "GfxContext::m_fence");

	VkCommandBufferAllocateInfo allocateInfo = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
	allocateInfo.commandPool                 = commandPool;
	allocateInfo.level                       = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
	allocateInfo.commandBufferCount          = 1;

	V(vkAllocateCommandBuffers(m_vulkanDevice, &allocateInfo, &m_commandBuffer));

	VkSemaphoreCreateInfo semaphoreCreateInfo = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
	V(vkCreateSemaphore(m_vulkanDevice, &semaphoreCreateInfo, g_allocationCallbacks, &m_completionSemaphore));
	debugRegister(m_completionSemaphore, "GfxContext::m_completionSemaphore");
}

GfxContext::~GfxContext()
{
	V(vkWaitForFences(m_vulkanDevice, 1, &m_fence, true, UINT64_MAX));

	VkCommandPool commandPool = getCommandPoolByContextType(m_device, m_type);

	RUSH_ASSERT(!m_isActive);
	vkFreeCommandBuffers(m_vulkanDevice, commandPool, 1, &m_commandBuffer);

	vkDestroyFence(m_vulkanDevice, m_fence, g_allocationCallbacks);
	vkDestroySemaphore(m_vulkanDevice, m_completionSemaphore, g_allocationCallbacks);
}

static void cmdBeginLabel(VkCommandBuffer commandBuffer, const char* name)
{
	if (vkCmdBeginDebugUtilsLabelEXT)
	{
		VkDebugUtilsLabelEXT label = {VK_STRUCTURE_TYPE_DEBUG_UTILS_LABEL_EXT};
		label.pLabelName           = name;
		vkCmdBeginDebugUtilsLabelEXT(commandBuffer, &label);
	}
}

static void cmdEndLabel(VkCommandBuffer commandBuffer)
{
	if (vkCmdEndDebugUtilsLabelEXT)
	{
		vkCmdEndDebugUtilsLabelEXT(commandBuffer);
	}
}

void GfxContext::beginLabel(const char* name)
{
	m_labels.push_back(String(name ? name : ""));
	if (m_isActive)
	{
		cmdBeginLabel(m_commandBuffer, m_labels.back().c_str());
	}
}

void GfxContext::endLabel()
{
	RUSH_ASSERT_MSG(!m_labels.empty(), "Gfx_PopMarker without a matching Gfx_PushMarker");
	if (m_labels.empty())
	{
		return;
	}
	if (m_isActive)
	{
		cmdEndLabel(m_commandBuffer);
	}
	m_labels.pop_back();
}

void GfxContext::beginBuild()
{
	RUSH_ASSERT(!m_isActive);

	m_isActive = true;

	m_lastUsedFrame = m_device->m_frameCount;

	V(vkWaitForFences(m_vulkanDevice, 1, &m_fence, true, UINT64_MAX));
	V(vkResetFences(m_vulkanDevice, 1, &m_fence));

	VkCommandBufferBeginInfo beginInfo = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
	V(vkBeginCommandBuffer(m_commandBuffer, &beginInfo));

	m_timingFrame      = ~0ull;
	m_timingBeginQuery = GfxTimingInvalidIndex;
	if (const GfxDevice::TimingFrame* frame = m_device->timingFrame())
	{
		m_timingBeginQuery = m_device->writeTimestamp(this);
		m_timingFrame      = frame->frame;
	}

	for (const String& label : m_labels)
	{
		cmdBeginLabel(m_commandBuffer, label.c_str());
	}

	m_activePipeline     = VK_NULL_HANDLE;
	m_dirtyState         = 0xFFFFFFFF;
	m_isRenderPassActive = false;

	m_currentDescriptorSet       = VK_NULL_HANDLE;
	m_currentDescriptorSetLayout = VK_NULL_HANDLE;

	m_currentFrameBuffer          = VK_NULL_HANDLE;
	m_currentRenderPass           = VK_NULL_HANDLE;
	m_currentColorAttachmentCount = 0;

	m_waitSemaphores.clear();
	m_waitDstStageMasks.clear();

	m_useCompletionSemaphore = false;
}

void GfxContext::endBuild()
{
	flushBarriers();

	// A fence wait makes device writes available but not visible to the host:
	// CPU reads of mapped memory after it need this barrier (Vulkan spec, fences).
	VkMemoryBarrier hostReadBarrier = {VK_STRUCTURE_TYPE_MEMORY_BARRIER};
	hostReadBarrier.srcAccessMask   = VK_ACCESS_MEMORY_WRITE_BIT;
	hostReadBarrier.dstAccessMask   = VK_ACCESS_HOST_READ_BIT;
	vkCmdPipelineBarrier(m_commandBuffer, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1,
	    &hostReadBarrier, 0, nullptr, 0, nullptr);

	RUSH_ASSERT(m_isActive);

	for (size_t i = 0; i < m_labels.size(); ++i)
	{
		cmdEndLabel(m_commandBuffer);
	}

	if (m_timingBeginQuery != GfxTimingInvalidIndex)
	{
		GfxDevice::TimingFrame* frame = m_device->timingFrame();
		RUSH_ASSERT_MSG(frame && frame->frame == m_timingFrame, "Command buffer recorded across frames");
		if (frame && frame->frame == m_timingFrame)
		{
			GfxDevice::TimingCommandBuffer record;
			record.beginQuery = m_timingBeginQuery;
			record.endQuery   = m_device->writeTimestamp(this);
			record.queue      = m_type;
			frame->commandBuffers.push_back(record);
		}
		m_timingBeginQuery = GfxTimingInvalidIndex;
	}

	m_isActive = false;

	V(vkEndCommandBuffer(m_commandBuffer));

	m_pending = PendingState();
}

void GfxContext::addDependency(VkSemaphore waitSemaphore, VkPipelineStageFlags waitDstStageMask)
{
	RUSH_ASSERT(waitSemaphore != VK_NULL_HANDLE);

	m_waitSemaphores.push_back(waitSemaphore);
	m_waitDstStageMasks.push_back(waitDstStageMask);
}

void GfxContext::split()
{
	RUSH_ASSERT_MSG(m_type == GfxContextType::Graphics, "Splitting only implemented for graphics contexts.");

	endBuild();

	const u64 progressValue = m_device->m_nextProgressId++;
	submit(m_device->m_graphicsQueue, m_device->m_progressSemaphore, progressValue);
	sealDestructionEpoch(m_device, progressValue);
	drainCompletedDestructionEpochs(m_device);

	recycleContext(this);

	beginBuild();
}

void GfxContext::submit(VkQueue queue, VkSemaphore timelineSemaphore, u64 timelineValue, VkSemaphore binarySemaphore)
{
	RUSH_ASSERT_MSG(m_openBufferUpdates.empty(), "Submitting with a Gfx_BeginUpdateBuffer not yet ended");

	if (!m_pendingBufferUploads.empty())
	{
		GfxContext* uploadContext = getUploadContext();
		for (const BufferCopyCommand& cmd : m_pendingBufferUploads)
		{
			vkCmdCopyBuffer(uploadContext->m_commandBuffer, cmd.srcBuffer, cmd.dstBuffer, 1, &cmd.region);
		}
		m_device->flushUploadContext(this);
		m_pendingBufferUploads.clear();
	}

	DynamicArray<VkSemaphore> signalSemaphores;
	if (m_useCompletionSemaphore)
	{
		signalSemaphores.push_back(m_completionSemaphore);
	}
	if (timelineSemaphore != VK_NULL_HANDLE)
	{
		signalSemaphores.push_back(timelineSemaphore);
	}
	if (binarySemaphore != VK_NULL_HANDLE)
	{
		signalSemaphores.push_back(binarySemaphore);
	}

	VkTimelineSemaphoreSubmitInfo timelineInfo = {VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO};

	DynamicArray<u64> waitValues(m_waitSemaphores.size(), 0);
	DynamicArray<u64> signalValues;
	if (m_useCompletionSemaphore)
	{
		signalValues.push_back(0);
	}
	if (timelineSemaphore != VK_NULL_HANDLE)
	{
		signalValues.push_back(timelineValue);
	}
	if (binarySemaphore != VK_NULL_HANDLE)
	{
		signalValues.push_back(0);
	}

	timelineInfo.waitSemaphoreValueCount   = (u32)waitValues.size();
	timelineInfo.pWaitSemaphoreValues      = waitValues.data();
	timelineInfo.signalSemaphoreValueCount = (u32)signalValues.size();
	timelineInfo.pSignalSemaphoreValues    = signalValues.data();

	VkSubmitInfo submitInfo = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
	submitInfo.pNext                = &timelineInfo;
	submitInfo.waitSemaphoreCount   = (u32)m_waitSemaphores.size();
	submitInfo.pWaitSemaphores      = m_waitSemaphores.data();
	submitInfo.signalSemaphoreCount = (u32)signalSemaphores.size();
	submitInfo.pSignalSemaphores    = signalSemaphores.data();
	submitInfo.commandBufferCount   = 1;
	submitInfo.pCommandBuffers      = &m_commandBuffer;
	submitInfo.pWaitDstStageMask    = m_waitDstStageMasks.data();

	V(vkQueueSubmit(queue, 1, &submitInfo, m_fence));
}

static VkImageSubresourceRange fullSubresourceRange(const TextureVK& texture)
{
	return {texture.aspectFlags, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
}

static VkImageAspectFlags copyAspect(const TextureVK& texture)
{
	return (texture.aspectFlags & VK_IMAGE_ASPECT_DEPTH_BIT) ? VkImageAspectFlags(VK_IMAGE_ASPECT_DEPTH_BIT)
	                                                         : VkImageAspectFlags(texture.aspectFlags);
}

static Tuple3u mipExtent(const GfxTextureDesc& desc, u32 mip)
{
	const u32 depth = desc.type == TextureType::Tex3D ? max<u32>(1, desc.depth >> mip) : 1;
	return {max<u32>(1, desc.width >> mip), max<u32>(1, desc.height >> mip), depth};
}

static Tuple3u regionExtent(const GfxTextureDesc& desc, const GfxImageRegion& region)
{
	const Tuple3u size = region.size;
	return size.x == 0 && size.y == 0 && size.z == 0 ? mipExtent(desc, region.mipLevel) : size;
}

struct TexelBlock
{
	u32 side  = 1;
	u32 bytes = 0;
};

static TexelBlock texelBlock(GfxFormat format)
{
	const u32 bitsPerPixel = getBitsPerPixel(format);
	return isGfxFormatBlockCompressed(format) ? TexelBlock{4, 16 * bitsPerPixel / 8} : TexelBlock{1, bitsPerPixel / 8};
}

static u64 regionBytes(GfxFormat format, Tuple3u size)
{
	const TexelBlock block = texelBlock(format);
	return u64(divUp(size.x, block.side)) * block.bytes * divUp(size.y, block.side) * size.z;
}

static MemoryBlockVK allocTransferStaging(u64 size, u32 texelBytes)
{
	const u64 alignment = texelBytes % 4 == 0 ? texelBytes : 4;
	MemoryBlockVK block = g_device->m_transientHostAllocator.alloc(size + alignment, 16);
	const u64     skip  = alignCeiling(block.offset, alignment) - block.offset;
	block.offset += skip;
	block.mappedBuffer = offsetPtr(block.mappedBuffer, size_t(skip));
	block.size         = size;
	return block;
}

VkImageLayout GfxContext::addImageBarrier(VkImage image,
	VkImageLayout currentLayout, VkImageLayout nextLayout,
    VkImageSubresourceRange* subresourceRange, bool force)
{
	if (currentLayout == nextLayout && !force)
	{
		return nextLayout;
	}

	if (currentLayout != nextLayout)
	{
		++m_device->m_imageLayoutChanges;
	}

	for (const VkImageMemoryBarrier& imageBarrier : m_pendingBarriers.imageBarriers)
	{
		if (imageBarrier.image == image)
		{
			flushBarriers();
		}
	}

	VkImageSubresourceRange defaultSubresourceRange = {
	    VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};

	VkImageMemoryBarrier barrierDesc = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
	barrierDesc.srcAccessMask        = 0;
	barrierDesc.dstAccessMask        = 0;
	barrierDesc.oldLayout            = currentLayout;
	barrierDesc.newLayout            = nextLayout;
	barrierDesc.srcQueueFamilyIndex  = VK_QUEUE_FAMILY_IGNORED;
	barrierDesc.dstQueueFamilyIndex  = VK_QUEUE_FAMILY_IGNORED;
	barrierDesc.subresourceRange     = subresourceRange ? *subresourceRange : defaultSubresourceRange;
	barrierDesc.image                = image;

	// conservative default flags
	VkPipelineStageFlagBits srcStageMask = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
	VkPipelineStageFlagBits dstStageMask = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;

	// current layout

	// TODO: move layout->flags conversion into a function

	switch (currentLayout)
	{
	default: RUSH_LOG_ERROR("Unexpected layout"); break;
	case VK_IMAGE_LAYOUT_UNDEFINED:
		// nothing
		break;
	case VK_IMAGE_LAYOUT_PREINITIALIZED:
		barrierDesc.srcAccessMask |= VK_ACCESS_HOST_WRITE_BIT;
		srcStageMask = VK_PIPELINE_STAGE_HOST_BIT;
		break;
	case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:
		// Reads need no availability, only an execution dependency
		srcStageMask =
		    VkPipelineStageFlagBits(VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
		break;
	case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:
		barrierDesc.srcAccessMask |= VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
		srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
		break;
	case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL:
		srcStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT;
		break;
	case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL:
		barrierDesc.srcAccessMask |= VK_ACCESS_TRANSFER_WRITE_BIT;
		srcStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT;
		break;
	case VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL:
		barrierDesc.srcAccessMask |= VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
		srcStageMask = VkPipelineStageFlagBits(
		    VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT);
		break;
	case VK_IMAGE_LAYOUT_GENERAL:
		// Storage images, written from compute or fragment shaders
		barrierDesc.srcAccessMask |= VK_ACCESS_SHADER_WRITE_BIT;
		srcStageMask =
		    VkPipelineStageFlagBits(VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
		break;
	case VK_IMAGE_LAYOUT_PRESENT_SRC_KHR:
		// Ordered after presentation by the acquire semaphore, waited at this stage
		srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
		break;
	}

	switch (nextLayout)
	{
	default: RUSH_LOG_ERROR("Unexpected layout"); break;
	case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:
		barrierDesc.dstAccessMask |= VK_ACCESS_SHADER_READ_BIT;
		// TODO: vertex shader read?
		dstStageMask =
		    VkPipelineStageFlagBits(VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
		break;
	case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:
		// Read too: render passes load attachments (VK_ATTACHMENT_LOAD_OP_LOAD) and blend
		barrierDesc.dstAccessMask |= VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
		dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
		break;
	case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL:
		barrierDesc.dstAccessMask |= VK_ACCESS_TRANSFER_READ_BIT;
		dstStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT;
		break;
	case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL:
		barrierDesc.dstAccessMask |= VK_ACCESS_TRANSFER_WRITE_BIT;
		dstStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT;
		break;
	case VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL:
		barrierDesc.dstAccessMask |=
		    VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT;
		dstStageMask = VkPipelineStageFlagBits(
		    VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT);
		break;
	case VK_IMAGE_LAYOUT_GENERAL:
		barrierDesc.dstAccessMask |= VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
		dstStageMask =
		    VkPipelineStageFlagBits(VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
		break;
	case VK_IMAGE_LAYOUT_PRESENT_SRC_KHR:
		// Present waits on a semaphore signaled after all commands; nothing in the queue reads it
		dstStageMask = VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT;
		break;
	}

	if (m_type == GfxContextType::Transfer)
	{
		srcStageMask = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
		dstStageMask = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
	}

	m_pendingBarriers.srcStageMask |= srcStageMask;
	m_pendingBarriers.dstStageMask |= dstStageMask;
	m_pendingBarriers.imageBarriers.push_back(barrierDesc);

	return nextLayout;
}

void GfxContext::addBufferBarrier(GfxBuffer h, VkAccessFlagBits srcAccess, VkAccessFlagBits dstAccess,
    VkPipelineStageFlagBits srcStage, VkPipelineStageFlagBits dstStage)
{
	auto& buffer = m_device->m_resources.buffers[h];

	VkBufferMemoryBarrier barrierDesc = {VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
	barrierDesc.srcAccessMask         = srcAccess;
	barrierDesc.dstAccessMask         = dstAccess;
	barrierDesc.srcQueueFamilyIndex   = VK_QUEUE_FAMILY_IGNORED;
	barrierDesc.dstQueueFamilyIndex   = VK_QUEUE_FAMILY_IGNORED;
	barrierDesc.buffer                = buffer.info.buffer;
	barrierDesc.offset                = buffer.info.offset;
	barrierDesc.size                  = buffer.info.range;

	m_pendingBarriers.bufferBarriers.push_back(barrierDesc);

	m_pendingBarriers.srcStageMask |= srcStage;
	m_pendingBarriers.dstStageMask |= dstStage;
}

void GfxContext::flushBarriers()
{
	if (m_pendingBarriers.srcStageMask == 0 && m_pendingBarriers.dstStageMask == 0)
	{
		return;
	}

	vkCmdPipelineBarrier(m_commandBuffer, m_pendingBarriers.srcStageMask, m_pendingBarriers.dstStageMask,
	    0,          // dependency flags
	    0, nullptr, // memory barriers
	    u32(m_pendingBarriers.bufferBarriers.size()), m_pendingBarriers.bufferBarriers.data(),
	    u32(m_pendingBarriers.imageBarriers.size()), m_pendingBarriers.imageBarriers.data());

	m_pendingBarriers.imageBarriers.clear();
	m_pendingBarriers.bufferBarriers.clear();

	m_pendingBarriers.srcStageMask = 0;
	m_pendingBarriers.dstStageMask = 0;

	++m_workSerial;
}

void GfxContext::beginRenderPass(const GfxPassDesc& desc)
{
	RUSH_ASSERT(m_type == GfxContextType::Graphics);
	RUSH_ASSERT(!m_isRenderPassActive);
	RUSH_ASSERT(m_currentRenderPass == VK_NULL_HANDLE);

	m_pendingClear.color   = desc.clearColors[0];
	m_pendingClear.depth   = desc.clearDepth;
	m_pendingClear.stencil = desc.clearStencil;

	m_pendingClear.clearColor        = !!(desc.flags & GfxPassFlags::ClearColor);
	m_pendingClear.clearDepthStencil = !!(desc.flags & GfxPassFlags::ClearDepthStencil);

	m_currentRenderRect.extent.width  = UINT32_MAX;
	m_currentRenderRect.extent.height = UINT32_MAX;

	u32 depthSampleCount = 0;

	u32          clearValueCount = 0;
	VkClearValue clearValues[1 + GfxPassDesc::MaxTargets];
	if (desc.depth.valid())
	{
		TextureVK& texture                = m_device->m_resources.textures[desc.depth];
		depthSampleCount                  = texture.desc.samples;
		m_currentRenderRect.extent.width  = min(m_currentRenderRect.extent.width, texture.desc.width);
		m_currentRenderRect.extent.height = min(m_currentRenderRect.extent.height, texture.desc.height);

		VkImageSubresourceRange subresourceRange = fullSubresourceRange(texture);

		texture.currentLayout = addImageBarrier(
		    texture.image, texture.currentLayout, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, &subresourceRange);
		clearValues[clearValueCount] = m_pendingClear.getClearDepthStencil();
		++clearValueCount;
	}

	const bool shouldClearColor = !!(desc.flags & GfxPassFlags::ClearColor);

	u32 colorSampleCount = 0;

	for (u32 i = 0; i < GfxPassDesc::MaxTargets; ++i)
	{
		if (desc.color[i].valid())
		{
			TextureVK& texture = m_device->m_resources.textures[desc.color[i]];
			RUSH_ASSERT(colorSampleCount == 0 || colorSampleCount == texture.desc.samples);
			colorSampleCount                  = texture.desc.samples;
			m_currentRenderRect.extent.width  = min(m_currentRenderRect.extent.width, texture.desc.width);
			m_currentRenderRect.extent.height = min(m_currentRenderRect.extent.height, texture.desc.height);
			texture.currentLayout =
			    addImageBarrier(texture.image, texture.currentLayout, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
			if (shouldClearColor)
			{
				// Each attachment has its own clear color; using a single shared
				// value leaks attachment 0's color into every other target.
				VkClearValue clearValue      = {};
				clearValue.color.float32[0]  = desc.clearColors[i].r;
				clearValue.color.float32[1]  = desc.clearColors[i].g;
				clearValue.color.float32[2]  = desc.clearColors[i].b;
				clearValue.color.float32[3]  = desc.clearColors[i].a;
				clearValues[clearValueCount] = clearValue;
				++clearValueCount;
			}
		}
		else
		{
			break;
		}
	}

	if (depthSampleCount == 0 && colorSampleCount != 0)
		depthSampleCount = colorSampleCount;
	if (depthSampleCount != 0 && colorSampleCount == 0)
		colorSampleCount = depthSampleCount;
	if (colorSampleCount == 0)
		colorSampleCount = 1;
	if (depthSampleCount == 0)
		depthSampleCount = 1;

	VkRenderPassBeginInfo renderPassBeginInfo = {VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
	renderPassBeginInfo.renderPass            = m_device->createRenderPass(desc);
	renderPassBeginInfo.framebuffer           = m_device->createFrameBuffer(desc, renderPassBeginInfo.renderPass);
	renderPassBeginInfo.renderArea            = m_currentRenderRect;
	if (m_pendingClear.clearColor || m_pendingClear.clearDepthStencil)
	{
		renderPassBeginInfo.clearValueCount = clearValueCount;
		renderPassBeginInfo.pClearValues    = clearValues;
	}

	flushBarriers();

	vkCmdBeginRenderPass(m_commandBuffer, &renderPassBeginInfo, VK_SUBPASS_CONTENTS_INLINE);
	++m_workSerial;

	m_currentRenderPassDesc       = desc;
	m_currentRenderPassDesc.name  = nullptr; // the caller's string may not outlive Gfx_BeginPass
	m_currentRenderPass           = renderPassBeginInfo.renderPass;
	m_currentColorAttachmentCount = desc.getColorTargetCount();
	m_currentColorSampleCount     = colorSampleCount;
	m_currentDepthSampleCount     = depthSampleCount;

	m_isRenderPassActive = true;

	Gfx_SetViewport(this, Tuple2u{m_currentRenderRect.extent.width, m_currentRenderRect.extent.height});
	Gfx_SetScissorRect(this, Tuple2u{m_currentRenderRect.extent.width, m_currentRenderRect.extent.height});
}

void GfxContext::endRenderPass()
{
	RUSH_ASSERT(m_isRenderPassActive);
	vkCmdEndRenderPass(m_commandBuffer);
	m_isRenderPassActive = false;
	m_currentRenderPass  = VK_NULL_HANDLE;
}

void GfxContext::resolveImage(GfxTextureArg src, GfxTextureArg dst)
{
	TextureVK& srcTexture = m_device->m_resources.textures[src];
	TextureVK& dstTexture = m_device->m_resources.textures[dst];

	VkImageResolve region = {};
	region.srcSubresource = VkImageSubresourceLayers{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
	region.srcOffset      = VkOffset3D{0, 0, 0};
	region.dstSubresource = VkImageSubresourceLayers{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
	region.dstOffset      = VkOffset3D{0, 0, 0};
	region.extent         = VkExtent3D{srcTexture.desc.width, srcTexture.desc.height, srcTexture.desc.depth};

	VkImage       srcImage       = srcTexture.image;
	VkImageLayout srcImageLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;

	VkImage       dstImage       = dstTexture.image;
	VkImageLayout dstImageLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;

	VkImageSubresourceRange srcRange = fullSubresourceRange(srcTexture);
	VkImageSubresourceRange dstRange = fullSubresourceRange(dstTexture);

	srcTexture.currentLayout = addImageBarrier(srcTexture.image, srcTexture.currentLayout, srcImageLayout, &srcRange);
	dstTexture.currentLayout = addImageBarrier(dstTexture.image, dstTexture.currentLayout, dstImageLayout, &dstRange);

	flushBarriers();

	vkCmdResolveImage(m_commandBuffer, srcImage, srcImageLayout, dstImage, dstImageLayout, 1, &region);
	++m_workSerial;
}

// A texture bound as both a sampled image and a storage image must stay in
// VK_IMAGE_LAYOUT_GENERAL, since that is the only layout valid for both uses.
// Read-modify-write compute passes rely on this aliasing.
static bool isAlsoBoundAsStorageImage(GfxTexture texture, const GfxTexture* storageImages, u32 storageImageCount)
{
	for (u32 i = 0; i < storageImageCount; ++i)
	{
		if (storageImages[i] == texture)
		{
			return true;
		}
	}
	return false;
}

static void updateDescriptorSet(GfxDevice* device, VkDevice vulkanDevice, VkDescriptorSet targetSet, const GfxDescriptorSetDesc& desc,
    bool useDynamicUniformBuffers, bool allowTransientBuffers, const GfxBuffer* constantBuffers,
    const GfxSampler* samplers, const GfxTexture* textures, const GfxTexture* storageImages,
    const GfxBuffer* storageBuffers, const GfxAccelerationStructure* accelStructures)
{
	const u32 maxWriteDescriptorSetCount = 3 + desc.rwImages + desc.rwBuffers + desc.rwTypedBuffers + desc.accelerationStructures;

	InlineDynamicArray<VkWriteDescriptorSet,
	    3 + GfxContext::MaxStorageImages + GfxContext::MaxStorageBuffers + GfxContext::MaxAccelerationStructures>
	    writeDescriptorSets(maxWriteDescriptorSetCount);

	u32 writeDescriptorSetCount = 0;

	// fill descriptors

	u32 bindingIndex = 0;

	InlineDynamicArray<VkDescriptorBufferInfo, 16> pendingConstantBufferInfo(desc.constantBuffers);

	if (desc.constantBuffers)
	{
		RUSH_ASSERT(writeDescriptorSetCount < maxWriteDescriptorSetCount);

		VkWriteDescriptorSet& writeDescriptorSet = writeDescriptorSets[writeDescriptorSetCount++];

		writeDescriptorSet.sType           = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		writeDescriptorSet.pNext           = nullptr;
		writeDescriptorSet.dstSet          = targetSet;
		writeDescriptorSet.dstBinding      = bindingIndex;
		writeDescriptorSet.dstArrayElement = 0;
		writeDescriptorSet.descriptorCount = desc.constantBuffers;
		writeDescriptorSet.descriptorType =
		    useDynamicUniformBuffers ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC : VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
		writeDescriptorSet.pImageInfo       = nullptr;
		writeDescriptorSet.pBufferInfo      = pendingConstantBufferInfo.m_data;
		writeDescriptorSet.pTexelBufferView = nullptr;
		bindingIndex += writeDescriptorSet.descriptorCount;

		const VkDeviceSize maxBufferSize = device->m_physicalDeviceProps.limits.maxUniformBufferRange;
		for (u32 i = 0; i < desc.constantBuffers; ++i)
		{
			RUSH_ASSERT(constantBuffers[i].valid());

			BufferVK& buffer = device->m_resources.buffers[constantBuffers[i]];
			validateBufferUse(buffer, allowTransientBuffers);

			VkDescriptorBufferInfo& bufferInfo = pendingConstantBufferInfo[i];

			bufferInfo.buffer = buffer.info.buffer;
			bufferInfo.offset = useDynamicUniformBuffers ? 0 : buffer.info.offset; // added to the dynamic offset at bind time
			bufferInfo.range  = min(buffer.info.range, maxBufferSize);

			RUSH_ASSERT(bufferInfo.range != 0);
		}
	}

	const u32 maxImageInfoCount = desc.samplers + desc.textures + desc.rwImages;

	InlineDynamicArray<VkDescriptorImageInfo, 2 * GfxContext::MaxTextures + GfxContext::MaxStorageImages> imageInfos(
	    maxImageInfoCount);
	u32 imageInfoCount = 0;

	// Samplers

	if (desc.samplers)
	{
		RUSH_ASSERT(writeDescriptorSetCount < maxWriteDescriptorSetCount);
		VkWriteDescriptorSet& writeDescriptorSet = writeDescriptorSets[writeDescriptorSetCount++];

		writeDescriptorSet.sType            = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		writeDescriptorSet.pNext            = nullptr;
		writeDescriptorSet.dstSet           = targetSet;
		writeDescriptorSet.dstBinding       = bindingIndex;
		writeDescriptorSet.dstArrayElement  = 0;
		writeDescriptorSet.descriptorCount  = desc.samplers;
		writeDescriptorSet.descriptorType   = VK_DESCRIPTOR_TYPE_SAMPLER;
		writeDescriptorSet.pImageInfo       = &imageInfos[imageInfoCount];
		writeDescriptorSet.pBufferInfo      = nullptr;
		writeDescriptorSet.pTexelBufferView = nullptr;
		bindingIndex += writeDescriptorSet.descriptorCount;

		for (u32 i = 0; i < desc.samplers; ++i)
		{
			RUSH_ASSERT(samplers[i].valid());
			SamplerVK& sampler = device->m_resources.samplers[samplers[i]];

			RUSH_ASSERT(imageInfoCount < maxImageInfoCount);
			VkDescriptorImageInfo& imageInfo = imageInfos[imageInfoCount++];

			imageInfo.sampler     = sampler.native;
			imageInfo.imageView   = VK_NULL_HANDLE;
			imageInfo.imageLayout = VK_IMAGE_LAYOUT_UNDEFINED;
		}
	}

	// Textures (sampled images)

	if (desc.textures)
	{
		RUSH_ASSERT(writeDescriptorSetCount < maxWriteDescriptorSetCount);
		VkWriteDescriptorSet& writeDescriptorSet = writeDescriptorSets[writeDescriptorSetCount++];

		writeDescriptorSet.sType            = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		writeDescriptorSet.pNext            = nullptr;
		writeDescriptorSet.dstSet           = targetSet;
		writeDescriptorSet.dstBinding       = bindingIndex;
		writeDescriptorSet.dstArrayElement  = 0;
		writeDescriptorSet.descriptorCount  = desc.textures;
		writeDescriptorSet.descriptorType   = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
		writeDescriptorSet.pImageInfo       = &imageInfos[imageInfoCount];
		writeDescriptorSet.pBufferInfo      = nullptr;
		writeDescriptorSet.pTexelBufferView = nullptr;

		const bool isTextureArray = !!(desc.flags & GfxDescriptorSetFlags::TextureArray);
		bindingIndex += isTextureArray ? 1 : writeDescriptorSet.descriptorCount;

		for (u32 i = 0; i < desc.textures; ++i)
		{
			RUSH_ASSERT(textures[i].valid());
			TextureVK& texture = device->m_resources.textures[textures[i]];

			RUSH_ASSERT(imageInfoCount < maxImageInfoCount);
			VkDescriptorImageInfo& imageInfo = imageInfos[imageInfoCount++];

			imageInfo.sampler     = VK_NULL_HANDLE;
			imageInfo.imageView   = texture.imageView;
			imageInfo.imageLayout = isAlsoBoundAsStorageImage(textures[i], storageImages, desc.rwImages)
			                            ? VK_IMAGE_LAYOUT_GENERAL
			                            : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
		}
	}

	// RWTextures (storage images)

	for (u32 i = 0; i < desc.rwImages; ++i)
	{
		RUSH_ASSERT(storageImages[i].valid());

		RUSH_ASSERT(writeDescriptorSetCount < maxWriteDescriptorSetCount);
		VkWriteDescriptorSet& writeDescriptorSet = writeDescriptorSets[writeDescriptorSetCount++];

		writeDescriptorSet.sType            = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		writeDescriptorSet.pNext            = nullptr;
		writeDescriptorSet.dstSet           = targetSet;
		writeDescriptorSet.dstBinding       = bindingIndex;
		writeDescriptorSet.dstArrayElement  = 0;
		writeDescriptorSet.descriptorCount  = 1;
		writeDescriptorSet.descriptorType   = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
		writeDescriptorSet.pImageInfo       = &imageInfos[imageInfoCount];
		writeDescriptorSet.pBufferInfo      = nullptr;
		writeDescriptorSet.pTexelBufferView = nullptr;

		TextureVK& texture = device->m_resources.textures[storageImages[i]];

		RUSH_ASSERT(imageInfoCount < maxImageInfoCount);
		VkDescriptorImageInfo& imageInfo = imageInfos[imageInfoCount++];

		imageInfo.sampler     = VK_NULL_HANDLE;
		imageInfo.imageView   = texture.imageView;
		imageInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;

		bindingIndex += writeDescriptorSet.descriptorCount;
	}

	// RWBuffers (storage buffers)

	for (u32 i = 0; i < u32(desc.rwBuffers) + u32(desc.rwTypedBuffers); ++i)
	{
		RUSH_ASSERT(storageBuffers[i].valid());
		BufferVK& buffer = device->m_resources.buffers[storageBuffers[i]];
		validateBufferUse(buffer, allowTransientBuffers);

		RUSH_ASSERT(writeDescriptorSetCount < maxWriteDescriptorSetCount);
		VkWriteDescriptorSet& writeDescriptorSet = writeDescriptorSets[writeDescriptorSetCount++];

		writeDescriptorSet.sType           = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		writeDescriptorSet.pNext           = nullptr;
		writeDescriptorSet.dstSet          = targetSet;
		writeDescriptorSet.dstBinding      = bindingIndex;
		writeDescriptorSet.descriptorCount = 1;
		writeDescriptorSet.dstArrayElement = 0;

		if (i >= desc.rwBuffers)
		{
			RUSH_ASSERT(buffer.bufferView != VK_NULL_HANDLE);
			writeDescriptorSet.descriptorType   = VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER;
			writeDescriptorSet.pImageInfo       = nullptr;
			writeDescriptorSet.pBufferInfo      = nullptr;
			writeDescriptorSet.pTexelBufferView = &buffer.bufferView;
		}
		else
		{
			RUSH_ASSERT(buffer.info.buffer != VK_NULL_HANDLE);
			writeDescriptorSet.descriptorType   = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
			writeDescriptorSet.pImageInfo       = nullptr;
			writeDescriptorSet.pBufferInfo      = &buffer.info;
			writeDescriptorSet.pTexelBufferView = nullptr;
		}

		bindingIndex += writeDescriptorSet.descriptorCount;
	}

	// Acceleration structures

	InlineDynamicArray<VkAccelerationStructureKHR, 1> writeAccelStructures(desc.accelerationStructures);
	VkWriteDescriptorSetAccelerationStructureKHR writeDescriptorSetAccel;
	if (desc.accelerationStructures)
	{
		writeDescriptorSetAccel.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR;
		writeDescriptorSetAccel.pNext = nullptr;
		writeDescriptorSetAccel.accelerationStructureCount = desc.accelerationStructures;
		writeDescriptorSetAccel.pAccelerationStructures = writeAccelStructures.m_data;

		RUSH_ASSERT(writeDescriptorSetCount < maxWriteDescriptorSetCount);
		VkWriteDescriptorSet& writeDescriptorSet = writeDescriptorSets[writeDescriptorSetCount++];

		writeDescriptorSet.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		writeDescriptorSet.pNext = &writeDescriptorSetAccel;
		writeDescriptorSet.dstSet = targetSet;
		writeDescriptorSet.dstBinding = bindingIndex;
		writeDescriptorSet.dstArrayElement = 0;
		writeDescriptorSet.descriptorCount = desc.accelerationStructures;
		writeDescriptorSet.descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
		writeDescriptorSet.pImageInfo = nullptr;
		writeDescriptorSet.pBufferInfo = nullptr;
		writeDescriptorSet.pTexelBufferView = nullptr;
		bindingIndex += writeDescriptorSet.descriptorCount;

		for (u32 i = 0; i < desc.accelerationStructures; ++i)
		{
			RUSH_ASSERT(accelStructures[i].valid());
			AccelerationStructureVK& accel = device->m_resources.accelerationStructures[accelStructures[i]];
			writeAccelStructures[i] = accel.native;
		}
	}

	vkUpdateDescriptorSets(vulkanDevice, writeDescriptorSetCount, writeDescriptorSets.m_data, 0, nullptr);
}

VkDescriptorUpdateTemplate GfxDevice::getDefaultSetTemplate(VkDescriptorSetLayout layout, const GfxDescriptorSetDesc& desc)
{
	if (desc.flags != GfxDescriptorSetFlags::None || desc.isEmpty())
	{
		return VK_NULL_HANDLE;
	}

	std::lock_guard lock(m_pipelineObjectMutex);

	auto existing = m_defaultSetTemplates.find(layout);
	if (existing != m_defaultSetTemplates.end())
	{
		return existing->second;
	}

	using Data = GfxContext::DefaultSetTemplateData;

	StaticArray<VkDescriptorUpdateTemplateEntry, 7> entries;
	u32 binding = 0;
	auto addEntry = [&](u32 count, VkDescriptorType type, size_t offset, size_t stride)
	{
		if (count)
		{
			entries.pushBack({binding, 0, count, type, offset, stride});
			binding += count;
		}
	};

	addEntry(desc.constantBuffers, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, offsetof(Data, constantBuffers), sizeof(VkDescriptorBufferInfo));
	addEntry(desc.samplers, VK_DESCRIPTOR_TYPE_SAMPLER, offsetof(Data, samplers), sizeof(VkDescriptorImageInfo));
	addEntry(desc.textures, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, offsetof(Data, textures), sizeof(VkDescriptorImageInfo));
	addEntry(desc.rwImages, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, offsetof(Data, storageImages), sizeof(VkDescriptorImageInfo));
	addEntry(desc.rwBuffers, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, offsetof(Data, storageBuffers), sizeof(VkDescriptorBufferInfo));
	// texelBuffers is indexed by storage buffer slot
	addEntry(desc.rwTypedBuffers, VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER,
	    offsetof(Data, texelBuffers) + desc.rwBuffers * sizeof(VkBufferView), sizeof(VkBufferView));
	addEntry(desc.accelerationStructures, VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, offsetof(Data, accelerationStructures),
	    sizeof(VkAccelerationStructureKHR));

	VkDescriptorUpdateTemplateCreateInfo createInfo = {VK_STRUCTURE_TYPE_DESCRIPTOR_UPDATE_TEMPLATE_CREATE_INFO};
	createInfo.descriptorUpdateEntryCount = u32(entries.currentSize);
	createInfo.pDescriptorUpdateEntries   = entries.data;
	createInfo.templateType               = VK_DESCRIPTOR_UPDATE_TEMPLATE_TYPE_DESCRIPTOR_SET;
	createInfo.descriptorSetLayout        = layout;

	VkDescriptorUpdateTemplate result = VK_NULL_HANDLE;
	V(vkCreateDescriptorUpdateTemplate(m_vulkanDevice, &createInfo, g_allocationCallbacks, &result));
	m_defaultSetTemplates.insert(std::make_pair(layout, result));

	return result;
}

static u64 slotMask(u32 count)
{
	return count >= 64 ? ~0ull : (1ull << count) - 1;
}

void GfxContext::writeDefaultDescriptorSet(PipelineBaseVK& pipelineBase, const GfxDescriptorSetDesc& desc, VkDescriptorSet targetSet)
{
	if (pipelineBase.defaultSetTemplate == VK_NULL_HANDLE)
	{
		if (!desc.isEmpty())
		{
			updateDescriptorSet(m_device, m_vulkanDevice, targetSet, desc,
			    true, // use dynamic uniform buffers
			    true, // allow transient buffers
			    m_pending.constantBuffers, m_pending.samplers, m_pending.textures, m_pending.storageImages,
			    m_pending.storageBuffers, &m_pending.accelerationStructure);
		}
		return;
	}

	DefaultSetTemplateData& data = m_defaultSetData;
	auto&                   res  = m_device->m_resources;

	if (m_defaultSetDataGeneration != m_device->m_resourceGeneration)
	{
		m_defaultSetDataGeneration = m_device->m_resourceGeneration;
		m_validSamplerMask         = 0;
		m_validTextureMask         = 0;
		m_validStorageImageMask    = 0;
	}

	if (m_defaultSetDataStorageImageCount != desc.rwImages)
	{
		m_defaultSetDataStorageImageCount = desc.rwImages;
		m_validTextureMask                = 0; // texture entries use GENERAL layout if also bound as storage images
	}

	const VkDeviceSize maxBufferSize = m_device->m_physicalDeviceProps.limits.maxUniformBufferRange;
	for (u32 i = 0; i < desc.constantBuffers; ++i)
	{
		RUSH_ASSERT(m_pending.constantBuffers[i].valid());
		BufferVK& buffer = res.buffers[m_pending.constantBuffers[i]];
		validateBufferUse(buffer, true);
		data.constantBuffers[i] = {buffer.info.buffer, 0, min(buffer.info.range, maxBufferSize)};
	}

	const u64 samplerSlots = slotMask(desc.samplers);
	for (u64 stale = samplerSlots & ~m_validSamplerMask; stale; stale = clearLowestBit(stale))
	{
		const u32 i = bitScanForward64(stale);
		RUSH_ASSERT(m_pending.samplers[i].valid());
		data.samplers[i] = {res.samplers[m_pending.samplers[i]].native, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED};
	}
	m_validSamplerMask |= samplerSlots;

	const u64 textureSlots = slotMask(desc.textures);
	for (u64 stale = textureSlots & ~m_validTextureMask; stale; stale = clearLowestBit(stale))
	{
		const u32 i = bitScanForward64(stale);
		RUSH_ASSERT(m_pending.textures[i].valid());
		const VkImageLayout layout = isAlsoBoundAsStorageImage(m_pending.textures[i], m_pending.storageImages, desc.rwImages)
		    ? VK_IMAGE_LAYOUT_GENERAL
		    : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
		data.textures[i] = {VK_NULL_HANDLE, res.textures[m_pending.textures[i]].imageView, layout};
	}
	m_validTextureMask |= textureSlots;

	const u64 storageImageSlots = slotMask(desc.rwImages);
	for (u64 stale = storageImageSlots & ~m_validStorageImageMask; stale; stale = clearLowestBit(stale))
	{
		const u32 i = bitScanForward64(stale);
		RUSH_ASSERT(m_pending.storageImages[i].valid());
		data.storageImages[i] = {VK_NULL_HANDLE, res.textures[m_pending.storageImages[i]].imageView, VK_IMAGE_LAYOUT_GENERAL};
	}
	m_validStorageImageMask |= storageImageSlots;

	for (u32 i = 0; i < u32(desc.rwBuffers) + u32(desc.rwTypedBuffers); ++i)
	{
		RUSH_ASSERT(m_pending.storageBuffers[i].valid());
		BufferVK& buffer = res.buffers[m_pending.storageBuffers[i]];
		validateBufferUse(buffer, true);
		// no valid mask for buffers, they get renamed on update
		if (i < desc.rwBuffers)
		{
			RUSH_ASSERT(buffer.info.buffer != VK_NULL_HANDLE);
			data.storageBuffers[i] = buffer.info;
		}
		else
		{
			RUSH_ASSERT(buffer.bufferView != VK_NULL_HANDLE);
			data.texelBuffers[i] = buffer.bufferView;
		}
	}

	for (u32 i = 0; i < desc.accelerationStructures; ++i)
	{
		RUSH_ASSERT(m_pending.accelerationStructure.valid());
		data.accelerationStructures[i] = res.accelerationStructures[m_pending.accelerationStructure].native;
	}

	vkUpdateDescriptorSetWithTemplate(m_vulkanDevice, targetSet, pipelineBase.defaultSetTemplate, &data);
}

void GfxContext::applyState()
{
	if (m_dirtyState == 0)
	{
		return;
	}

	RUSH_ASSERT(m_pending.renderPipeline.valid() || m_pending.computePipeline.valid() || m_pending.rayTracingPipeline.valid());

	PipelineBaseVK& pipelineBase = m_pending.renderPipeline.valid()
		? static_cast<PipelineBaseVK&>(m_device->m_resources.renderPipelines[m_pending.renderPipeline])
		: m_pending.computePipeline.valid()
			? static_cast<PipelineBaseVK&>(m_device->m_resources.computePipelines[m_pending.computePipeline])
			: static_cast<PipelineBaseVK&>(m_device->m_resources.rayTracingPipelines[m_pending.rayTracingPipeline]);

	const GfxShaderBindingDesc& bindingDesc = pipelineBase.bindings;
	const GfxDescriptorSetDesc& descSet = pipelineBase.bindings.descriptorSets[0];
	if ((m_dirtyState & DirtyStateFlag_Pipeline) && bindingDesc.useDefaultDescriptorSet)
	{
		m_dirtyState |= DirtyStateFlag_Descriptors;
	}

	if (m_dirtyState & DirtyStateFlag_Pipeline)
	{
		m_currentBindPoint = VK_PIPELINE_BIND_POINT_MAX_ENUM;

		if (m_pending.renderPipeline.valid())
		{
			const RenderPipelineVK& rp = m_device->m_resources.renderPipelines[m_pending.renderPipeline];
			m_activePipeline = rp.pipeline;
			m_currentBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
		}
		else if (m_pending.computePipeline.valid())
		{
			const ComputePipelineVK& cp = m_device->m_resources.computePipelines[m_pending.computePipeline];
			m_activePipeline = cp.pipeline;
			m_currentBindPoint = VK_PIPELINE_BIND_POINT_COMPUTE;
		}
		else if (m_pending.rayTracingPipeline.valid())
		{
			m_activePipeline = m_device->m_resources.rayTracingPipelines[m_pending.rayTracingPipeline].pipeline;
			m_currentBindPoint = VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR;
		}

		vkCmdBindPipeline(m_commandBuffer, m_currentBindPoint, m_activePipeline);

		m_dirtyState &= ~DirtyStateFlag_Pipeline;
	}

	RUSH_ASSERT(m_currentBindPoint < VK_PIPELINE_BIND_POINT_MAX_ENUM);

	if ((m_dirtyState & DirtyStateFlag_VertexBuffer) && m_pending.renderPipeline.valid())
	{
		const RenderPipelineVK& rp = m_device->m_resources.renderPipelines[m_pending.renderPipeline];
		for (u32 i = 0; i < rp.vertexStreamCount; ++i)
		{
			RUSH_ASSERT(m_pending.vertexBuffer[i].valid());

			BufferVK& buffer = m_device->m_resources.buffers[m_pending.vertexBuffer[i]];
			validateBufferUse(buffer, true);

			const u32 expectedStride = rp.desc.vertexFormat.streamStride(i);
			if (rp.desc.vertexFormat.streamStepRate(i) == GfxVertexFormatDesc::StepRate::Constant)
			{
				RUSH_ASSERT_MSG(u64(m_pending.vertexBufferOffsets[i]) + expectedStride <= buffer.size,
					"Vertex buffer (%u bytes at offset %u) is too small for constant stream %u (%u bytes)",
					buffer.size, m_pending.vertexBufferOffsets[i], i, expectedStride);
			}
			else
			{
				RUSH_ASSERT_MSG(buffer.desc.stride == 0 || buffer.desc.stride == expectedStride,
					"Vertex buffer stride (%d) does not match pipeline vertex format stream stride (%d) for stream %d",
					buffer.desc.stride, expectedStride, i);
			}

			VkDeviceSize bufferOffset = buffer.info.offset + m_pending.vertexBufferOffsets[i];
			vkCmdBindVertexBuffers(m_commandBuffer, i, 1, &buffer.info.buffer, &bufferOffset);
		}

		m_dirtyState &= ~DirtyStateFlag_VertexBuffer;
	}

	if (m_pending.indexBuffer.valid() && (m_dirtyState & DirtyStateFlag_IndexBuffer) && m_pending.renderPipeline.valid())
	{
		BufferVK& buffer = m_device->m_resources.buffers[m_pending.indexBuffer];
		validateBufferUse(buffer, true);

		VkIndexType nativeFormat = VK_INDEX_TYPE_MAX_ENUM;
		switch (m_pending.indexBufferFormat)
		{
		default:
		case GfxFormat_Unknown:
			nativeFormat = buffer.desc.stride == 4 ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16;
			break;
		case GfxFormat_R16_Uint: nativeFormat = VK_INDEX_TYPE_UINT16; break;
		case GfxFormat_R32_Uint: nativeFormat = VK_INDEX_TYPE_UINT32; break;
		}

		VkDeviceSize offset = buffer.info.offset + m_pending.indexBufferOffset;
		vkCmdBindIndexBuffer(m_commandBuffer, buffer.info.buffer, offset, nativeFormat);

		m_dirtyState &= ~DirtyStateFlag_IndexBuffer;
	}

	VkDescriptorSet descriptorSets[MaxDescriptorSets];
	u32             descriptorSetMask = 0;

	const bool rebound = (m_dirtyState & DirtyStateFlag_DescriptorSet) != 0;
	if (rebound || m_checkedImageLayoutChanges != m_device->m_imageLayoutChanges)
	{
		const u32 firstDescriptorSet = bindingDesc.useDefaultDescriptorSet ? 1 : 0;
		for (u32 i = firstDescriptorSet; i < u32(pipelineBase.setLayouts.currentSize); ++i)
		{
			if (m_pending.descriptorSets[i].valid())
			{
				transitionDescriptorSetImages(m_device->m_resources.descriptorSets[m_pending.descriptorSets[i]], rebound);
			}
		}
		m_checkedImageLayoutChanges = m_device->m_imageLayoutChanges;
	}

	if (m_dirtyState & DirtyStateFlag_DescriptorSet)
	{
		const u32 firstDescriptorSet = bindingDesc.useDefaultDescriptorSet ? 1 : 0;
		static_assert(MaxDescriptorSets == GfxShaderBindingDesc::MaxDescriptorSets, "");
		for (u32 i = firstDescriptorSet; i < u32(pipelineBase.setLayouts.currentSize); ++i)
		{
			RUSH_ASSERT(m_pending.descriptorSets[i].valid());
			DescriptorSetVK& ds = m_device->m_resources.descriptorSets[m_pending.descriptorSets[i]];
			descriptorSetMask |= 1 << i;
			descriptorSets[i] = ds.native;
		}

		m_dirtyState &= ~DirtyStateFlag_DescriptorSet;
	}

	if ((m_dirtyState & DirtyStateFlag_ConstantBuffer) && !(m_dirtyState & ~(DirtyStateFlag_ConstantBuffer | DirtyStateFlag_ConstantBufferOffset))
	    && bindingDesc.useDefaultDescriptorSet && m_currentDescriptorSet != VK_NULL_HANDLE
	    && m_currentDescriptorSetLayout == pipelineBase.setLayouts[0])
	{
		const VkDeviceSize maxBufferSize = m_device->m_physicalDeviceProps.limits.maxUniformBufferRange;
		bool sameBuffers = true;
		for (u32 i = 0; i < descSet.constantBuffers && sameBuffers; ++i)
		{
			const BufferVK& buffer = m_device->m_resources.buffers[m_pending.constantBuffers[i]];
			sameBuffers = buffer.info.buffer == m_currentDescriptorSetConstantBuffers[i]
			    && min(buffer.info.range, maxBufferSize) == m_currentDescriptorSetConstantBufferRanges[i];
		}
		if (sameBuffers)
		{
			m_dirtyState = DirtyStateFlag_ConstantBufferOffset;
		}
	}

	if (m_dirtyState == DirtyStateFlag_ConstantBufferOffset)
	{
		RUSH_ASSERT_MSG(bindingDesc.useDefaultDescriptorSet,
		    "Constant buffer offsets only implemented for default descriptor set");
		descriptorSets[0] = m_currentDescriptorSet;
		descriptorSetMask |= 1;
		m_dirtyState &= ~DirtyStateFlag_ConstantBufferOffset;
	}

	if (m_dirtyState & DirtyStateFlag_Descriptors)
	{
		// Update default descriptor set

		// allocate descriptor set
		// assume the technique will be used many times and there will be a benefit from batching the allocations
		// todo: cache descriptors by descriptor set layout, not simply by technique

		for (u32 i = 0; i < descSet.textures; ++i)
		{
			RUSH_ASSERT(m_pending.textures[i].valid());
			TextureVK& texture = m_device->m_resources.textures[m_pending.textures[i]];
			// Go straight to GENERAL when this texture is also a storage image in
			// this set, otherwise the loop below would immediately transition again.
			const VkImageLayout targetLayout =
			    (descSet.rwImages && isAlsoBoundAsStorageImage(m_pending.textures[i], m_pending.storageImages, descSet.rwImages))
			        ? VK_IMAGE_LAYOUT_GENERAL
			        : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
			if (texture.currentLayout != targetLayout)
			{
				VkImageSubresourceRange subresourceRange = fullSubresourceRange(texture);
				texture.currentLayout =
				    addImageBarrier(texture.image, texture.currentLayout, targetLayout, &subresourceRange);
			}
		}

		for (u32 i = 0; i < descSet.rwImages; ++i)
		{
			RUSH_ASSERT(m_pending.storageImages[i].valid());
			TextureVK& texture = m_device->m_resources.textures[m_pending.storageImages[i]];
			texture.currentLayout =
			    addImageBarrier(texture.image, texture.currentLayout, VK_IMAGE_LAYOUT_GENERAL, nullptr, true);
		}

		if (pipelineBase.descriptorSetCacheFrame != m_device->m_frameCount)
		{
			pipelineBase.descriptorSetCache.clear();
			pipelineBase.descriptorSetCacheFrame = m_device->m_frameCount;
		}

		if (pipelineBase.descriptorSetCache.empty())
		{
			static const u32 cacheBatchSize = 16;

			VkDescriptorSet       cachedDescriptorSets[cacheBatchSize];
			VkDescriptorSetLayout setLayouts[cacheBatchSize];
			for (u32 i = 0; i < cacheBatchSize; ++i)
			{
				setLayouts[i] = pipelineBase.setLayouts[0]; // automatic/dynamic descriptor set is always in slot 0
			}

			VkResult                    allocResult = VK_RESULT_MAX_ENUM;
			VkDescriptorSetAllocateInfo allocInfo   = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
			allocInfo.descriptorSetCount            = cacheBatchSize;
			allocInfo.pSetLayouts                   = setLayouts;
			allocInfo.descriptorPool                = m_device->m_currentFrame->currentDescriptorPool;
			allocResult = vkAllocateDescriptorSets(m_vulkanDevice, &allocInfo, cachedDescriptorSets);
			if (allocResult == VK_ERROR_OUT_OF_POOL_MEMORY || allocResult == VK_ERROR_FRAGMENTED_POOL)
			{
				extendDescriptorPool(m_device->m_currentFrame);
				allocInfo.descriptorPool = m_device->m_currentFrame->currentDescriptorPool;
				allocResult              = vkAllocateDescriptorSets(m_vulkanDevice, &allocInfo, cachedDescriptorSets);
			}

			RUSH_ASSERT(allocResult == VK_SUCCESS);

			for (VkDescriptorSet it : cachedDescriptorSets)
			{
				pipelineBase.descriptorSetCache.push_back(it);
			}
		}

		m_currentDescriptorSet = pipelineBase.descriptorSetCache.back();
		pipelineBase.descriptorSetCache.pop_back();

		writeDefaultDescriptorSet(pipelineBase, descSet, m_currentDescriptorSet);

		m_currentDescriptorSetLayout = pipelineBase.setLayouts[0];
		const VkDeviceSize maxBufferSize = m_device->m_physicalDeviceProps.limits.maxUniformBufferRange;
		for (u32 i = 0; i < descSet.constantBuffers; ++i)
		{
			const BufferVK& buffer           = m_device->m_resources.buffers[m_pending.constantBuffers[i]];
			m_currentDescriptorSetConstantBuffers[i]      = buffer.info.buffer;
			m_currentDescriptorSetConstantBufferRanges[i] = min(buffer.info.range, maxBufferSize);
		}

		descriptorSets[0] = m_currentDescriptorSet;
		descriptorSetMask |= 1;
	}

	if (descriptorSetMask)
	{
		u32 first              = bitScanForward(descriptorSetMask);
		u32 count              = bitCount(descriptorSetMask);
		u32 dynamicOffsetCount = first == 0 ? descSet.constantBuffers : 0;

		u32 dynamicOffsets[MaxConstantBuffers];
		for (u32 i = 0; i < dynamicOffsetCount; ++i)
		{
			const BufferVK& buffer = m_device->m_resources.buffers[m_pending.constantBuffers[i]];
			dynamicOffsets[i]      = u32(buffer.info.offset) + m_pending.constantBufferOffsets[i];
		}

		vkCmdBindDescriptorSets(m_commandBuffer, m_currentBindPoint, pipelineBase.pipelineLayout, first, count,
		    &descriptorSets[first], dynamicOffsetCount, dynamicOffsets);
	}

	m_dirtyState = 0;
}

static GfxContext* allocateContext(GfxContextType type, const char* name)
{
	GfxContext* result = nullptr;

	auto& pool = g_device->m_freeContexts[u32(type)];

	if (pool.empty())
	{
		result = new GfxContext(g_device, type);
		Gfx_Retain(result);
	}
	else
	{
		result = pool.back();
		pool.pop_back();
	}

	result->setName(name);

	return result;
}

// device
GfxDevice* Gfx_CreateDevice(Window* window, const GfxConfig& cfg)
{
	RUSH_ASSERT(g_device == nullptr);
	GfxDevice* dev = new GfxDevice(window, cfg);
	RUSH_ASSERT(dev == g_device);

	return dev;
}

void Gfx_Release(GfxDevice* dev)
{
	if (dev->removeReference() > 1)
		return;

	dev->m_depthBufferTexture.reset();
	dev->m_offscreenBackBuffer.reset();
	for (auto& it : dev->m_swapChainTextures)
	{
		it.reset();
	}

	delete dev;

	g_device = nullptr;
}

static GfxContext* getUploadContext()
{
	if (g_device->m_currentUploadContext == nullptr)
	{
		GfxContextType contextType = g_device->m_transferQueue ? GfxContextType::Transfer : GfxContextType::Graphics;

		g_device->m_currentUploadContext = allocateContext(contextType, "Upload");
		g_device->m_currentUploadContext->beginBuild();
	}
	return g_device->m_currentUploadContext;
}

void GfxDevice::flushUploadContext(GfxContext* dependentContext, bool waitForCompletion)
{
	if (!m_currentUploadContext)
		return;

	m_currentUploadContext->endBuild();

	if (dependentContext)
	{
		m_currentUploadContext->m_useCompletionSemaphore = true;
		dependentContext->addDependency(
		    m_currentUploadContext->m_completionSemaphore, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
	}

	VkQueue queue = g_device->m_transferQueue ? g_device->m_transferQueue : g_device->m_graphicsQueue;

	m_currentUploadContext->submit(queue);

	enqueueDestroy(m_currentUploadContext);
	m_currentUploadContext = nullptr;

	if (waitForCompletion)
	{
		V(vkQueueWaitIdle(queue));
	}
}

void Gfx_BeginFrame()
{
	if (!g_device->m_cfg.headless
	    && (!g_device->m_resizeEvents.empty() || g_device->m_desiredPresentInterval != g_device->m_presentInterval
	        || g_device->m_desiredPresentMode != g_device->m_requestedPresentMode
	        || g_device->m_desiredOutputMode != g_device->m_outputMode))
	{
		// beginFrame recreates it
		g_device->m_swapChainValid = false;
		g_device->m_resizeEvents.clear();
	}

	if (g_device->m_frameCount == 0 && g_device->m_currentUploadContext)
	{
		// Upload initial data (before first frame)
		g_device->flushUploadContext(nullptr, true);
	}

	g_device->beginFrame();

	g_device->pollPresentTimings();
	g_device->pollTiming();
	g_device->m_timing.beginFrame(g_device->m_frameCount);

	recycleContext(g_context);

#if 0
	if (vkGetFenceStatus(g_vulkanDevice, g_context->m_fence) == VK_NOT_READY)
	{
		RUSH_LOG_ERROR("Allocated immediate context is still in used by GPU. This is likely a bug in command buffer management implementation.");
	}
#endif

	g_context->beginBuild();
}

void GfxDevice::captureScreenshot(VkSemaphore signalSemaphore)
{
	if (m_pendingScreenshot.active)
	{
		RUSH_LOG_ERROR("Screenshot capture already in progress");
		return;
	}

	const GfxTexture    sourceTexture = m_backBufferAcquired ? m_swapChainTextures[m_swapChainIndex].get() : m_offscreenBackBuffer.get();
	const TextureVK&    source        = m_resources.textures[sourceTexture];
	const VkImageLayout layout        = source.currentLayout;

	const u32    bytesPerPixel         = getBitsPerPixel(source.desc.format) / 8;
	const size_t screenshotSizeInBytes = size_t(bytesPerPixel) * source.desc.width * source.desc.height;

	VkDeviceMemory memory       = VK_NULL_HANDLE;
	VkBuffer       buffer       = VK_NULL_HANDLE;
	void*          mappedBuffer = nullptr;

	VkBufferCreateInfo bufferCreateInfo = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
	bufferCreateInfo.usage              = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
	bufferCreateInfo.size               = screenshotSizeInBytes;

	V(vkCreateBuffer(m_vulkanDevice, &bufferCreateInfo, g_allocationCallbacks, &buffer));

	VkMemoryRequirements memoryReq = {};
	vkGetBufferMemoryRequirements(m_vulkanDevice, buffer, &memoryReq);

	VkMemoryAllocateInfo allocInfo = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
	allocInfo.allocationSize       = memoryReq.size;
	bool nonCoherent               = false;
	allocInfo.memoryTypeIndex      = readbackMemoryType(memoryReq.memoryTypeBits, &nonCoherent);
	RUSH_ASSERT(allocInfo.memoryTypeIndex != 0xFFFFFFFF);

	V(vkAllocateMemory(m_vulkanDevice, &allocInfo, g_allocationCallbacks, &memory));
	V(vkBindBufferMemory(m_vulkanDevice, buffer, memory, 0));
	V(vkMapMemory(m_vulkanDevice, memory, 0, memoryReq.size, 0, &mappedBuffer));

	GfxContext* context = allocateContext(GfxContextType::Graphics, "Screenshot");
	context->beginBuild();

	context->addImageBarrier(source.image, layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);

	const GfxBuffer  stagingHandle    = m_resources.buffers.push(BufferVK{});
	BufferVK& stagingBuf = m_resources.buffers[stagingHandle];
	stagingBuf.info.buffer = buffer;

	GfxImageRegion region;
	Gfx_CopyTextureToBuffer(context, sourceTexture, region, stagingHandle);

	m_resources.buffers.remove(stagingHandle);

	context->addImageBarrier(source.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, layout);

	context->endBuild();
	// Last submit before present: its layout transitions must complete first
	context->submit(m_graphicsQueue, VK_NULL_HANDLE, 0, signalSemaphore);

	m_pendingScreenshot.memory = memory;
	m_pendingScreenshot.buffer = buffer;
	m_pendingScreenshot.mapped = mappedBuffer;
	m_pendingScreenshot.nonCoherent = nonCoherent;
	m_pendingScreenshot.size = {source.desc.width, source.desc.height};
	m_pendingScreenshot.format = source.desc.format;
	m_pendingScreenshot.context = context;
	m_pendingScreenshot.active = true;
}

void Gfx_EndFrame()
{
	RUSH_ASSERT(!g_context->m_isRenderPassActive);

	g_device->m_timing.closeOpenScopes(GfxContextType::Graphics, []() { return g_device->timingBoundary(g_context); });

	if (g_device->m_backBufferAcquired)
	{
		TextureVK& backBufferTexture =
		    g_device->m_resources.textures[g_device->m_swapChainTextures[g_device->m_swapChainIndex].get()];

		backBufferTexture.currentLayout = g_context->addImageBarrier(
		    backBufferTexture.image, backBufferTexture.currentLayout, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
	}

	g_context->endBuild();

	g_device->flushUploadContext(g_context);

	g_device->endFrame();
}

void Gfx_RequestScreenshot(GfxScreenshotCallback callback, void* userData)
{
	g_device->m_pendingScreenshotCallback = callback;
	g_device->m_pendingScreenshotUserData = userData;
}

GfxProgressId Gfx_Present()
{
	const bool presenting = g_device->m_backBufferAcquired;
	const VkSemaphore renderComplete =
	    presenting ? g_device->m_renderCompleteSemaphores[g_device->m_swapChainIndex] : VK_NULL_HANDLE;
	const bool screenshot = g_device->m_pendingScreenshotCallback
	    && (presenting ? g_device->m_swapChainCopySupported : g_device->m_offscreenBackBufferUsed);

	if (presenting)
	{
		GfxDevice::FrameData* currentFrame = g_device->m_currentFrame;
		if (currentFrame->presentCompleteSemaphore && !currentFrame->presentCompleteSemaphoreWaited)
		{
			g_context->addDependency(currentFrame->presentCompleteSemaphore,
			    VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
			currentFrame->presentCompleteSemaphoreWaited = true;
		}
	}

	const u64 progressValue = g_device->m_nextProgressId++;
	// Present waits for the last submit of the frame, which is the screenshot copy when one is taken
	g_context->submit(g_device->m_graphicsQueue, g_device->m_progressSemaphore, progressValue,
	    screenshot ? VK_NULL_HANDLE : renderComplete);
	sealDestructionEpoch(g_device, progressValue);

	g_device->m_currentFrame->lastGraphicsFence    = g_context->m_fence;
	g_device->m_currentFrame->lastPresentProgressId = GfxProgressId{progressValue};

	if (g_device->m_pendingScreenshotCallback)
	{
		if (screenshot)
		{
			g_device->captureScreenshot(renderComplete);
		}
		else if (g_device->m_cfg.headless || (presenting && !g_device->m_swapChainCopySupported))
		{
			RUSH_LOG_WARNING("Gfx_RequestScreenshot: the back buffer cannot be copied.");
			g_device->m_pendingScreenshotCallback = nullptr;
			g_device->m_pendingScreenshotUserData = nullptr;
		}
		// Otherwise kept for the next frame that draws to the back buffer
	}

	g_device->m_lastPresentId = 0;
	if (presenting)
	{
		VkPresentInfoKHR presentInfo   = {VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
		presentInfo.waitSemaphoreCount = 1;
		presentInfo.pWaitSemaphores    = &renderComplete;
		presentInfo.swapchainCount     = 1;
		presentInfo.pSwapchains        = &g_device->m_swapChain;
		presentInfo.pImageIndices      = &g_device->m_swapChainIndex;

		const u64 presentId = g_device->m_nextPresentId++;
		VkPresentId2KHR presentIds = {VK_STRUCTURE_TYPE_PRESENT_ID_2_KHR};
		presentIds.swapchainCount  = 1;
		presentIds.pPresentIds     = &presentId;
		VkPresentTimingInfoEXT timingInfo = {VK_STRUCTURE_TYPE_PRESENT_TIMING_INFO_EXT};
		timingInfo.presentStageQueries    = g_device->m_swapChainTimingStage;
		timingInfo.timeDomainId           = g_device->m_presentTimeDomainId;
		VkPresentTimingsInfoEXT timingsInfo = {VK_STRUCTURE_TYPE_PRESENT_TIMINGS_INFO_EXT};
		timingsInfo.swapchainCount          = 1;
		timingsInfo.pTimingInfos            = &timingInfo;
		if (g_device->m_swapChainPresentId)
		{
			presentInfo.pNext = &presentIds;
			const bool timed = g_device->reservePresentTimingSlot();
			const bool held  = g_device->m_caps.minPresentDuration && g_device->m_minPresentDurationNs != 0
				&& g_device->m_presentTimeDomain != VK_TIME_DOMAIN_MAX_ENUM_KHR;
			if (!timed)
			{
				timingInfo.presentStageQueries = 0;
			}

			if (held)
			{
				timingInfo.flags      = VK_PRESENT_TIMING_INFO_PRESENT_AT_RELATIVE_TIME_BIT_EXT | VK_PRESENT_TIMING_INFO_PRESENT_AT_NEAREST_REFRESH_CYCLE_BIT_EXT;
				timingInfo.targetTime = g_device->m_minPresentDurationNs;
				timingInfo.targetTimeDomainPresentStage = g_device->m_swapChainTimingStage;
			}

			if (timed || held)
			{
				presentIds.pNext = &timingsInfo;
			}
		}

		g_device->m_lastPresentId = presentId;

		const u64 waitBegin = Timer::nowNs();
		VkResult  result    = vkQueuePresentKHR(g_device->m_graphicsQueue, &presentInfo);
		Gfx_RecordDisplayWait(g_device->m_stats, waitBegin, Timer::nowNs());
		if (result != VK_SUCCESS && result != VK_SUBOPTIMAL_KHR && result != VK_ERROR_OUT_OF_DATE_KHR && result != VK_ERROR_SURFACE_LOST_KHR)
		{
			RUSH_LOG_FATAL("vkQueuePresentKHR returned code %d (%s)", result, toString(result));
		}
		if (result != VK_SUCCESS || g_device->m_swapChainSuboptimal)
		{
			g_device->m_swapChainValid = false;
			g_device->m_surfaceLost    = result == VK_ERROR_SURFACE_LOST_KHR;
		}
	}

	if (g_device->m_pendingScreenshot.active)
	{
		GfxDevice::PendingScreenshot& pending = g_device->m_pendingScreenshot;
		V(vkWaitForFences(g_vulkanDevice, 1, &pending.context->m_fence, true, UINT64_MAX));
		if (pending.nonCoherent)
		{
			VkMappedMemoryRange range = {VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
			range.memory              = pending.memory;
			range.size                = VK_WHOLE_SIZE;
			V(vkInvalidateMappedMemoryRanges(g_vulkanDevice, 1, &range));
		}

		if (g_device->m_pendingScreenshotCallback && pending.mapped)
		{
			const size_t pixelCount = static_cast<size_t>(pending.size.x) * pending.size.y;
			DynamicArray<ColorRGBA8> pixels(pixelCount);
			ImageView imageView;
			imageView.data = reinterpret_cast<const u8*>(pending.mapped);
			imageView.width = pending.size.x;
			imageView.height = pending.size.y;
			imageView.bytesPerRow = pending.size.x * getBitsPerPixel(pending.format) / 8;
			imageView.format = pending.format;
			convertToRGBA8(imageView, ArrayView<ColorRGBA8>(pixels));
			g_device->m_pendingScreenshotCallback(
			    pixels.data(),
			    pending.size,
			    g_device->m_pendingScreenshotUserData);
		}

		Gfx_Release(pending.context);
		pending.context = nullptr;

		vkUnmapMemory(g_vulkanDevice, pending.memory);
		vkDestroyBuffer(g_vulkanDevice, pending.buffer, g_allocationCallbacks);
		vkFreeMemory(g_vulkanDevice, pending.memory, g_allocationCallbacks);

		pending.memory = VK_NULL_HANDLE;
		pending.buffer = VK_NULL_HANDLE;
		pending.mapped = nullptr;
		pending.size = {};
		pending.active = false;

		g_device->m_pendingScreenshotCallback = nullptr;
		g_device->m_pendingScreenshotUserData = nullptr;
	}

	g_device->m_backBufferAcquired = false;

	if (GfxDevice::TimingFrame* frame = g_device->timingFrame())
	{
		frame->lastProgress = progressValue;
		g_device->m_timing.endFrame();
	}

	g_device->m_frameCount++;

	return GfxProgressId{progressValue};
}

void Gfx_SetMinPresentDuration(u64 ns) { g_device->m_minPresentDurationNs = ns; }

void Gfx_SetPresentInterval(u32 interval)
{
	g_device->m_desiredPresentInterval = interval;

	if (interval == 0 && Gfx_IsPresentModeSynced(g_device->m_desiredPresentMode))
	{
		g_device->m_desiredPresentMode = GfxPresentMode::Immediate;
	}
	else if (interval != 0 && !Gfx_IsPresentModeSynced(g_device->m_desiredPresentMode))
	{
		g_device->m_desiredPresentMode = GfxPresentMode::Fifo;
	}
}

void Gfx_SetPresentMode(GfxPresentMode mode)
{
	g_device->m_desiredPresentMode     = mode;
	g_device->m_desiredPresentInterval = Gfx_IsPresentModeSynced(mode) ? max(1u, g_device->m_desiredPresentInterval) : 0;
}

GfxPresentMode Gfx_GetPresentMode() { return fromVkPresentMode(g_device->m_swapChainPresentMode); }

void Gfx_SetOutputMode(GfxOutputMode mode) { g_device->m_desiredOutputMode = mode; }

void Gfx_SetHdrMetadata(float maxLuminanceNits, float maxFrameAverageNits)
{
	g_device->m_hdrMaxLuminanceNits    = maxLuminanceNits;
	g_device->m_hdrMaxFrameAverageNits = maxFrameAverageNits;
	g_device->applyHdrMetadata();
}

void Gfx_SkipPresent()
{
	RUSH_ASSERT_MSG(!g_device->m_backBufferAcquired, "Gfx_SkipPresent must precede the frame's first back buffer pass");
	g_device->m_skipPresent = true;
}

// Unsynced present modes (Gfx_SetPresentInterval(0)) do not block
bool Gfx_PresentWouldWait() { return false; }

u64 Gfx_GetLastPresentId() { return g_device->m_lastPresentId; }

u32 Gfx_GetPresentTimings(ArrayView<GfxPresentTiming> out)
{
	const u32 count = u32(min(out.size(), g_device->m_presentTimings.size()));
	std::copy_n(g_device->m_presentTimings.begin(), count, out.begin());
	g_device->m_presentTimings.remove(0, count);
	return count;
}

GfxDisplayTiming Gfx_GetDisplayTiming() { return g_device->m_displayTiming; }


GfxProgressId Gfx_Submit()
{
	g_device->flushUploadContext(g_context);

	if (!g_context->m_isActive)
	{
		return Gfx_GetPendingProgressId();
	}

	g_context->endBuild();

	const u64 progressValue = g_device->m_nextProgressId++;
	g_context->submit(g_device->m_graphicsQueue, g_device->m_progressSemaphore, progressValue);
	sealDestructionEpoch(g_device, progressValue);

	recycleContext(g_context);

	g_context->beginBuild();

	return GfxProgressId{progressValue};
}

GfxProgressId Gfx_GetPendingProgressId()
{
	return GfxProgressId{g_device->m_nextProgressId - 1};
}

GfxProgressStatus Gfx_QueryProgress(GfxProgressId id, GfxProgressFlags flags)
{
	if (id.value == 0)
	{
		return GfxProgressStatus::Complete;
	}

	if (!!(flags & GfxProgressFlags::Idle))
	{
		V(vkDeviceWaitIdle(g_vulkanDevice));
		drainCompletedDestructionEpochs(g_device);
		return GfxProgressStatus::Complete;
	}

	if (!!(flags & GfxProgressFlags::Wait))
	{
		VkSemaphoreWaitInfo waitInfo = {VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
		waitInfo.semaphoreCount = 1;
		waitInfo.pSemaphores    = &g_device->m_progressSemaphore;
		waitInfo.pValues        = &id.value;

		V(vkWaitSemaphores(g_vulkanDevice, &waitInfo, UINT64_MAX));
		drainCompletedDestructionEpochs(g_device);

		return GfxProgressStatus::Complete;
	}

	u64 counterValue = 0;
	V(vkGetSemaphoreCounterValue(g_vulkanDevice, g_device->m_progressSemaphore, &counterValue));

	return counterValue >= id.value ? GfxProgressStatus::Complete : GfxProgressStatus::Pending;
}

const GfxStats& Gfx_Stats() { return g_device->m_stats; }

void Gfx_ResetStats() { g_device->m_stats = GfxStats(); }


void GfxDevice::TimingFrame::reset()
{
	GfxTimingFrame::reset();
	lastProgress = 0;
	RUSH_ASSERT(queryBlocks.empty());
	boundaryQueries.clear();
	commandBuffers.clear();
}

u32 GfxDevice::writeTimestamp(GfxContext* ctx)
{
	TimingFrame* frame = timingFrame();
	if (!frame || !m_caps.timestamps)
	{
		return GfxTimingInvalidIndex;
	}
	RUSH_ASSERT_MSG(!ctx->m_isRenderPassActive, "Timestamps are never written inside render passes");

	const GfxContextType queue = ctx->m_type;
	if (m_timestampValidBits[u32(queue)] == 0 || (queue == GfxContextType::Transfer && !m_hostQueryReset))
	{
		// Transfer queues cannot reset queries in command buffers
		return GfxTimingInvalidIndex;
	}

	const u32 slot = Gfx_AllocateTimingSlots(frame->queryBlocks, m_freeQueryBlocks, QueryBlockSize, 1, [this]() {
		VkQueryPoolCreateInfo createInfo = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
		createInfo.queryType  = VK_QUERY_TYPE_TIMESTAMP;
		createInfo.queryCount = QueryBlockSize;
		VkQueryPool pool      = VK_NULL_HANDLE;
		if (m_queryBlocks.size() == MaxQueryBlocks
		    || vkCreateQueryPool(m_vulkanDevice, &createInfo, g_allocationCallbacks, &pool) != VK_SUCCESS)
		{
			return GfxTimingInvalidIndex;
		}
		if (m_hostQueryReset)
		{
			vkResetQueryPool(m_vulkanDevice, pool, 0, QueryBlockSize);
		}
		m_queryBlocks.push_back(pool);
		return u32(m_queryBlocks.size() - 1);
	});
	if (slot == GfxTimingInvalidIndex)
	{
		frame->status |= GfxTimingStatus::Overflow;
		return GfxTimingInvalidIndex;
	}

	const u32         local = slot % QueryBlockSize;
	const VkQueryPool pool  = m_queryBlocks[frame->queryBlocks[slot / QueryBlockSize].block];

	if (!m_hostQueryReset)
	{
		// Per query, so command buffers submitted out of recording order cannot reset each other's writes
		vkCmdResetQueryPool(ctx->m_commandBuffer, pool, local, 1);
	}

	// Written once all earlier work on the queue completes; never top of pipe, which overlaps earlier work
	if (m_synchronization2)
	{
		vkCmdWriteTimestamp2(ctx->m_commandBuffer, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, pool, local);
	}
	else
	{
		vkCmdWriteTimestamp(ctx->m_commandBuffer, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, pool, local);
	}

	return slot;
}

u32 GfxDevice::timingBoundary(GfxContext* ctx)
{
	TimingFrame* frame = timingFrame();
	RUSH_ASSERT(frame);

	if (ctx->m_lastBoundaryFrame == frame->frame && ctx->m_lastBoundarySerial == ctx->m_workSerial)
	{
		return ctx->m_lastBoundary;
	}

	const u32 boundary = frame->addBoundary(ctx->m_type);
	frame->boundaryQueries.push_back(writeTimestamp(ctx));

	ctx->m_lastBoundary       = boundary;
	ctx->m_lastBoundarySerial = ctx->m_workSerial;
	ctx->m_lastBoundaryFrame  = frame->frame;
	return boundary;
}

bool GfxDevice::scopesTimed(GfxContext* ctx) const
{
	return m_timing.scopesEnabled()
	    && (ctx == g_context || (ctx->m_type == GfxContextType::Compute && m_caps.timestampsAsyncCompute));
}

void GfxDevice::pollTiming()
{
	if (m_timing.pendingCount() == 0)
	{
		return;
	}

	u64 completed = 0;
	V(vkGetSemaphoreCounterValue(m_vulkanDevice, m_progressSemaphore, &completed));

	while (m_timing.pendingCount() != 0)
	{
		TimingFrame& frame = static_cast<TimingFrame&>(*m_timing.pending(0));
		if (completed < frame.lastProgress)
		{
			break;
		}
		resolveTimingFrame(frame);
		m_timing.completeOldest();
	}
}

static u64 readHostClockNs(VkTimeDomainKHR domain)
{
#if defined(RUSH_PLATFORM_WINDOWS)
	RUSH_ASSERT(domain == VK_TIME_DOMAIN_QUERY_PERFORMANCE_COUNTER_KHR);
	LARGE_INTEGER counter;
	QueryPerformanceCounter(&counter);
	return u64(counter.QuadPart);
#else
	timespec ts = {};
	clock_gettime(domain == VK_TIME_DOMAIN_CLOCK_MONOTONIC_RAW_KHR ? CLOCK_MONOTONIC_RAW : CLOCK_MONOTONIC, &ts);
	return u64(ts.tv_sec) * 1'000'000'000ull + u64(ts.tv_nsec);
#endif
}

// Host clock values to ns; QueryPerformanceCounter values are ticks
static u64 hostClockToNs(u64 value)
{
#if defined(RUSH_PLATFORM_WINDOWS)
	static const u64 frequency = []() {
		LARGE_INTEGER result;
		QueryPerformanceFrequency(&result);
		return u64(result.QuadPart);
	}();
	return (value / frequency) * 1'000'000'000ull + ((value % frequency) * 1'000'000'000ull) / frequency;
#else
	return value;
#endif
}

namespace
{

#if defined(RUSH_PLATFORM_WINDOWS)
constexpr VkTimeDomainKHR kPresentHostDomain = VK_TIME_DOMAIN_QUERY_PERFORMANCE_COUNTER_KHR;
#else
constexpr VkTimeDomainKHR kPresentHostDomain = VK_TIME_DOMAIN_CLOCK_MONOTONIC_KHR;
#endif
constexpr u32 kMaxQueuedPresentTimings = 64;

s64 hostToSteadyNs()
{
	const u64 before = hostClockToNs(readHostClockNs(kPresentHostDomain));
	const u64 steady = Timer::nowNs();
	const u64 after  = hostClockToNs(readHostClockNs(kPresentHostDomain));
	return s64(steady) - s64(before + (after - before) / 2);
}

GfxPresentStage toPresentStage(VkPresentStageFlagsEXT stage)
{
	switch (stage)
	{
	case VK_PRESENT_STAGE_QUEUE_OPERATIONS_END_BIT_EXT: return GfxPresentStage::QueueEnd;
	case VK_PRESENT_STAGE_REQUEST_DEQUEUED_BIT_EXT: return GfxPresentStage::Dequeued;
	case VK_PRESENT_STAGE_IMAGE_FIRST_PIXEL_OUT_BIT_EXT: return GfxPresentStage::FirstPixelOut;
	case VK_PRESENT_STAGE_IMAGE_FIRST_PIXEL_VISIBLE_BIT_EXT: return GfxPresentStage::FirstPixelVisible;
	default: return GfxPresentStage::None;
	}
}

const char* timeDomainName(VkTimeDomainKHR domain)
{
	switch (domain)
	{
	case VK_TIME_DOMAIN_DEVICE_KHR: return "device";
	case VK_TIME_DOMAIN_CLOCK_MONOTONIC_KHR: return "CLOCK_MONOTONIC";
	case VK_TIME_DOMAIN_CLOCK_MONOTONIC_RAW_KHR: return "CLOCK_MONOTONIC_RAW";
	case VK_TIME_DOMAIN_QUERY_PERFORMANCE_COUNTER_KHR: return "QueryPerformanceCounter";
	case VK_TIME_DOMAIN_PRESENT_STAGE_LOCAL_EXT: return "present stage local";
	case VK_TIME_DOMAIN_SWAPCHAIN_LOCAL_EXT: return "swap chain local";
	default: return "unknown";
	}
}

} // namespace

void GfxDevice::createPresentTiming()
{
	m_swapChainFirstPresentId   = m_nextPresentId;
	m_timedPresentsOutstanding  = 0;
	m_presentTimingQueueSize    = InitialPresentTimingQueueSize;
	m_presentTimeDomain         = VK_TIME_DOMAIN_MAX_ENUM_KHR;
	m_presentTimeDomainsCounter = ~0ull;
	m_timingPropertiesCounter   = ~0ull;
	m_displayTiming             = {};

	if (m_swapChainTimingStage && vkSetSwapchainPresentTimingQueueSizeEXT(m_vulkanDevice, m_swapChain, m_presentTimingQueueSize) != VK_SUCCESS)
	{
		RUSH_LOG_WARNING("vkSetSwapchainPresentTimingQueueSizeEXT failed: presents are not timed");
		m_swapChainTimingStage = 0;
	}

	m_caps.presentTimingStage = toPresentStage(m_swapChainTimingStage);
	m_caps.minPresentDuration = m_swapChainTimingStage && m_swapChainRelativePresent;
}

bool GfxDevice::reservePresentTimingSlot()
{
	if (!m_swapChainTimingStage)
	{
		return false;
	}

	if (m_timedPresentsOutstanding >= m_presentTimingQueueSize && m_presentTimingQueueSize < MaxPresentTimingQueueSize
		&& vkSetSwapchainPresentTimingQueueSizeEXT(m_vulkanDevice, m_swapChain, m_presentTimingQueueSize * 2) == VK_SUCCESS)
	{
		m_presentTimingQueueSize *= 2;
	}

	if (m_timedPresentsOutstanding >= m_presentTimingQueueSize)
	{
		return false;
	}

	++m_timedPresentsOutstanding;
	return true;
}

void GfxDevice::refreshPresentTimeDomain(u64 domainsCounter)
{
	VkSwapchainTimeDomainPropertiesEXT props = {VK_STRUCTURE_TYPE_SWAPCHAIN_TIME_DOMAIN_PROPERTIES_EXT};
	u64 counter = 0;
	if (vkGetSwapchainTimeDomainPropertiesEXT(m_vulkanDevice, m_swapChain, &props, &counter) != VK_SUCCESS || props.timeDomainCount == 0)
	{
		return;
	}

	DynamicArray<VkTimeDomainKHR> domains(props.timeDomainCount);
	DynamicArray<u64> ids(props.timeDomainCount);
	props.pTimeDomains   = domains.data();
	props.pTimeDomainIds = ids.data();
	if (vkGetSwapchainTimeDomainPropertiesEXT(m_vulkanDevice, m_swapChain, &props, &counter) != VK_SUCCESS)
	{
		return;
	}

	const VkTimeDomainKHR preferred[] = {kPresentHostDomain, VK_TIME_DOMAIN_SWAPCHAIN_LOCAL_EXT, VK_TIME_DOMAIN_PRESENT_STAGE_LOCAL_EXT};
	m_presentTimeDomain = VK_TIME_DOMAIN_MAX_ENUM_KHR;
	for (const VkTimeDomainKHR want : preferred)
	{
		for (u32 i = 0; i < props.timeDomainCount && m_presentTimeDomain == VK_TIME_DOMAIN_MAX_ENUM_KHR; ++i)
		{
			if (domains[i] == want && (want == kPresentHostDomain || m_getCalibratedTimestamps))
			{
				m_presentTimeDomain   = want;
				m_presentTimeDomainId = ids[i];
			}
		}
	}

	m_presentTimeDomainsCounter     = domainsCounter;
	m_presentDomainCalibrated       = false;
	m_framesSincePresentCalibration = 0;
	if (m_presentTimeDomain != m_loggedPresentTimeDomain)
	{
		m_loggedPresentTimeDomain = m_presentTimeDomain;
		RUSH_LOG("Present timing: %s at %s", timeDomainName(m_presentTimeDomain), m_caps.presentTimingStage == GfxPresentStage::FirstPixelOut ? "first pixel out"
			: m_caps.presentTimingStage == GfxPresentStage::FirstPixelVisible ? "first pixel visible"
			: m_caps.presentTimingStage == GfxPresentStage::Dequeued ? "dequeue" : "queue end");
	}
}

u64 GfxDevice::presentTimeToSteadyNs(u64 time) const
{
	if (m_presentTimeDomain == kPresentHostDomain)
	{
		return u64(s64(hostClockToNs(time)) + hostToSteadyNs());
	}

	return u64(s64(time) + m_presentDomainToSteadyNs);
}

void GfxDevice::pollPresentTimings()
{
	if (!m_swapChainTimingStage || !m_swapChainValid)
	{
		return;
	}

	VkPresentStageTimeEXT       stages[PresentTimingPollSize] = {};
	VkPastPresentationTimingEXT timings[PresentTimingPollSize];
	for (u32 i = 0; i < PresentTimingPollSize; ++i)
	{
		timings[i]                   = {VK_STRUCTURE_TYPE_PAST_PRESENTATION_TIMING_EXT};
		timings[i].presentStageCount = 1;
		timings[i].pPresentStages    = &stages[i];
	}

	VkPastPresentationTimingInfoEXT info = {VK_STRUCTURE_TYPE_PAST_PRESENTATION_TIMING_INFO_EXT};
	info.swapchain = m_swapChain;
	info.flags     = VK_PAST_PRESENTATION_TIMING_ALLOW_OUT_OF_ORDER_RESULTS_BIT_EXT;

	VkPastPresentationTimingPropertiesEXT props = {VK_STRUCTURE_TYPE_PAST_PRESENTATION_TIMING_PROPERTIES_EXT};
	props.presentationTimingCount = PresentTimingPollSize;
	props.pPresentationTimings    = timings;

	const VkResult result = vkGetPastPresentationTimingEXT(m_vulkanDevice, &info, &props);
	if (result != VK_SUCCESS && result != VK_INCOMPLETE)
	{
		return;
	}

	if (props.timingPropertiesCounter != m_timingPropertiesCounter)
	{
		VkSwapchainTimingPropertiesEXT timing = {VK_STRUCTURE_TYPE_SWAPCHAIN_TIMING_PROPERTIES_EXT};
		u64 counter = 0;
		if (vkGetSwapchainTimingPropertiesEXT(m_vulkanDevice, m_swapChain, &timing, &counter) == VK_SUCCESS)
		{
			m_timingPropertiesCounter = props.timingPropertiesCounter;
			m_displayTiming.refreshNs = timing.refreshDuration;
			m_displayTiming.variableRefresh = timing.refreshInterval == UINT64_MAX;
			const u64 change = max(m_displayTiming.refreshNs, m_loggedRefreshNs) - min(m_displayTiming.refreshNs, m_loggedRefreshNs);
			if (change * 200 > m_loggedRefreshNs)
			{
				m_loggedRefreshNs = m_displayTiming.refreshNs;
				RUSH_LOG("Display refresh: %.3f ms%s", double(timing.refreshDuration) * 1e-6, m_displayTiming.variableRefresh ? " (variable)" : "");
			}
		}
	}

	if (props.timeDomainsCounter != m_presentTimeDomainsCounter)
	{
		refreshPresentTimeDomain(props.timeDomainsCounter);
	}

	if (m_presentTimeDomain != VK_TIME_DOMAIN_MAX_ENUM_KHR && m_presentTimeDomain != kPresentHostDomain && (!m_presentDomainCalibrated || ++m_framesSincePresentCalibration >= 60))
	{
		VkSwapchainCalibratedTimestampInfoEXT swapchainInfo = {VK_STRUCTURE_TYPE_SWAPCHAIN_CALIBRATED_TIMESTAMP_INFO_EXT};
		swapchainInfo.swapchain    = m_swapChain;
		swapchainInfo.presentStage = m_swapChainTimingStage;
		swapchainInfo.timeDomainId = m_presentTimeDomainId;

		VkCalibratedTimestampInfoKHR infos[2] = {{VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_KHR}, {VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_KHR}};
		infos[0].pNext      = &swapchainInfo;
		infos[0].timeDomain = m_presentTimeDomain;
		infos[1].timeDomain = kPresentHostDomain;

		u64 stamps[2] = {};
		u64 deviation = 0;
		if (m_getCalibratedTimestamps(m_vulkanDevice, 2, infos, stamps, &deviation) == VK_SUCCESS)
		{
			m_presentDomainToSteadyNs       = s64(hostClockToNs(stamps[1])) + hostToSteadyNs() - s64(stamps[0]);
			m_framesSincePresentCalibration = 0;
			m_presentDomainCalibrated       = true;
		}
		else if (!m_presentDomainCalibrated && m_framesSincePresentCalibration++ == 0)
		{
			RUSH_LOG_WARNING("Present timing: the %s clock cannot be calibrated", timeDomainName(m_presentTimeDomain));
		}
	}

	for (u32 i = 0; i < props.presentationTimingCount; ++i)
	{
		const VkPastPresentationTimingEXT& t = timings[i];
		m_timedPresentsOutstanding -= t.reportComplete && m_timedPresentsOutstanding > 0 ? 1 : 0;
		GfxPresentTiming report;
		report.presentId = t.presentId;

		const bool known = t.timeDomain == m_presentTimeDomain && t.timeDomainId == m_presentTimeDomainId
			&& (m_presentTimeDomain == kPresentHostDomain || m_presentDomainCalibrated);
		if (known && t.presentStageCount == 1 && stages[i].stage == m_swapChainTimingStage && stages[i].time != 0)
		{
			report.presentedNs = presentTimeToSteadyNs(stages[i].time);
			report.stage       = m_caps.presentTimingStage;
		}

		if (m_presentTimings.size() >= kMaxQueuedPresentTimings)
		{
			m_presentTimings.remove(0, 1);
		}

		m_presentTimings.push_back(report);
	}
}

bool GfxDevice::calibrateTimestamps()
{
	if (!m_getCalibratedTimestamps)
	{
		return false;
	}

	VkCalibratedTimestampInfoKHR infos[2] = {
	    {VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_KHR}, {VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_KHR}};
	infos[0].timeDomain = VK_TIME_DOMAIN_DEVICE_KHR;
	infos[1].timeDomain = m_hostTimeDomain;

	u64  best[2]       = {};
	u64  bestDeviation = ~0ull;
	for (u32 i = 0; i < 16; ++i)
	{
		u64 timestamps[2] = {};
		u64 deviation     = 0;
		if (m_getCalibratedTimestamps(m_vulkanDevice, 2, infos, timestamps, &deviation) == VK_SUCCESS
		    && deviation < bestDeviation)
		{
			bestDeviation = deviation;
			best[0]       = timestamps[0];
			best[1]       = timestamps[1];
		}
	}
	if (bestDeviation == ~0ull)
	{
		m_clockCalibrated = false;
		return false;
	}

	const u64 hostBefore = hostClockToNs(readHostClockNs(m_hostTimeDomain));
	const u64 steadyNow  = Timer::nowNs();
	const u64 hostAfter  = hostClockToNs(readHostClockNs(m_hostTimeDomain));
	const s64 hostToSteady = s64(steadyNow) - s64(hostBefore + (hostAfter - hostBefore) / 2);

	m_clockGpu               = best[0];
	m_clockCpuNs             = u64(s64(hostClockToNs(best[1])) + hostToSteady);
	m_clockCalibrated        = true;
	m_framesSinceCalibration = 0;
	return true;
}

void GfxDevice::resolveTimingFrame(TimingFrame& frame)
{
	const u64 observedNs = Timer::nowNs();

	DynamicArray<u64> values(frame.queryBlocks.size() * QueryBlockSize, GfxTimingInvalidTime);
	DynamicArray<u64> results;
	for (u32 ordinal = 0; ordinal < u32(frame.queryBlocks.size()); ++ordinal)
	{
		const u32         used = frame.queryBlocks[ordinal].used;
		const VkQueryPool pool = m_queryBlocks[frame.queryBlocks[ordinal].block];
		if (used)
		{
			// Never waits: the frame's work is complete, and unavailable queries stay invalid
			results.resize(used * 2);
			const VkResult result = vkGetQueryPoolResults(m_vulkanDevice, pool, 0, used, used * 2 * sizeof(u64),
			    results.data(), 2 * sizeof(u64), VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
			if (result == VK_SUCCESS || result == VK_NOT_READY)
			{
				for (u32 i = 0; i < used; ++i)
				{
					if (results[2 * i + 1] != 0)
					{
						values[ordinal * QueryBlockSize + i] = results[2 * i];
					}
				}
			}
			if (m_hostQueryReset)
			{
				vkResetQueryPool(m_vulkanDevice, pool, 0, used);
			}
		}
		m_freeQueryBlocks.push_back(frame.queryBlocks[ordinal].block);
	}
	frame.queryBlocks.clear();

	auto value = [&](u32 query) { return query == GfxTimingInvalidIndex ? GfxTimingInvalidTime : values[query]; };

	if (m_getCalibratedTimestamps && (!m_clockCalibrated || ++m_framesSinceCalibration >= 60))
	{
		calibrateTimestamps();
	}

	const u32 graphicsBits = m_timestampValidBits[u32(GfxContextType::Graphics)];
	if (!m_clockCalibrated)
	{
		// The CPU sees completion after the last GPU end: the tightest such pairing is the best estimate
		u64 lastEnd = GfxTimingInvalidTime;
		for (const TimingCommandBuffer& it : frame.commandBuffers)
		{
			const u64 end = value(it.endQuery);
			if (end != GfxTimingInvalidTime && it.queue == GfxContextType::Graphics
			    && (lastEnd == GfxTimingInvalidTime || Gfx_TimestampDelta(end, lastEnd, graphicsBits) > 0))
			{
				lastEnd = end;
			}
		}
		if (lastEnd != GfxTimingInvalidTime)
		{
			const s64 predicted = s64(m_clockCpuNs)
			    + s64(double(Gfx_TimestampDelta(lastEnd, m_clockGpu, graphicsBits)) * m_timestampPeriod);
			if (!m_clockEstimated || s64(observedNs) < predicted)
			{
				m_clockGpu       = lastEnd;
				m_clockCpuNs     = observedNs;
				m_clockEstimated = true;
			}
		}
		frame.status |= GfxTimingStatus::Uncalibrated;
	}

	auto toNs = [&](u64 ticks, u32 validBits) {
		return u64(s64(m_clockCpuNs) + s64(double(Gfx_TimestampDelta(ticks, m_clockGpu, validBits)) * m_timestampPeriod));
	};
	const bool clockValid = m_clockCalibrated || m_clockEstimated;

	for (const TimingCommandBuffer& it : frame.commandBuffers)
	{
		const u64 begin = value(it.beginQuery);
		const u64 end   = value(it.endQuery);
		const u32 bits  = m_timestampValidBits[u32(it.queue)];
		if (!clockValid || begin == GfxTimingInvalidTime || end == GfxTimingInvalidTime
		    || Gfx_TimestampDelta(end, begin, bits) < 0)
		{
			frame.status |= GfxTimingStatus::Invalid;
			continue;
		}
		frame.intervals[u32(it.queue)].push_back({toNs(begin, bits), toNs(end, bits)});
	}

	frame.boundaryNs.resize(frame.boundaryCount(), GfxTimingInvalidTime);
	for (u32 i = 0; i < frame.boundaryCount(); ++i)
	{
		const u64 ticks = value(frame.boundaryQueries[i]);
		if (clockValid && ticks != GfxTimingInvalidTime)
		{
			frame.boundaryNs[i] = toNs(ticks, m_timestampValidBits[u32(frame.boundaryQueues[i])]);
		}
	}
}

void Gfx_SetTimingLevel(GfxTimingLevel level) { g_device->m_timing.setLevel(level); }

GfxTimingLevel Gfx_GetTimingLevel() { return g_device->m_timing.nextLevel(); }

u64 Gfx_GetFrameIndex() { return g_device->m_frameCount; }

bool Gfx_GetFrameTimes(GfxFrameTimes& out)
{
	g_device->pollTiming();
	return g_device->m_timing.getFrameTimes(out);
}

// vertex format

static VkFormat convertFormat(const GfxVertexFormatDesc::Element& vertexElement)
{
	switch (vertexElement.type)
	{
	case GfxVertexFormatDesc::DataType::Float1: return VK_FORMAT_R32_SFLOAT;
	case GfxVertexFormatDesc::DataType::Float2: return VK_FORMAT_R32G32_SFLOAT;
	case GfxVertexFormatDesc::DataType::Float3: return VK_FORMAT_R32G32B32_SFLOAT;
	case GfxVertexFormatDesc::DataType::Float4: return VK_FORMAT_R32G32B32A32_SFLOAT;
	case GfxVertexFormatDesc::DataType::Color: return VK_FORMAT_R8G8B8A8_UNORM;
	case GfxVertexFormatDesc::DataType::UByte4N: return VK_FORMAT_R8G8B8A8_UNORM;
	case GfxVertexFormatDesc::DataType::UInt: return VK_FORMAT_R32_UINT;
	case GfxVertexFormatDesc::DataType::Short2N: return VK_FORMAT_R16G16_SNORM;
	default: RUSH_LOG_ERROR("Unsupported vertex element format type"); return VK_FORMAT_UNDEFINED;
	}
}


static VkShaderModule createShaderModule(VkDevice device, const GfxShaderSource& code)
{
	VkShaderModule result = VK_NULL_HANDLE;

	if (code.empty())
	{
		return result;
	}

	VkShaderModuleCreateInfo moduleCreateInfo = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
	moduleCreateInfo.codeSize = code.size();
	moduleCreateInfo.pCode = (const u32*)code.data();

	V(vkCreateShaderModule(device, &moduleCreateInfo, g_allocationCallbacks, &result));
	return result;
}

static ShaderVK createShader(VkDevice device, const GfxShaderSource& code)
{
	ShaderVK result;

	result.entry = code.entry;
	result.module = createShaderModule(device, code);

	return result;
}

// vertex shader

GfxOwn<GfxVertexShader> Gfx_CreateVertexShader(const GfxShaderSource& code)
{
	RUSH_ASSERT(code.type == GfxShaderSourceType_SPV);

	ShaderVK res = createShader(g_vulkanDevice, code);

	if (res.module)
	{
		return retainResourceT<GfxVertexShader>(g_device->m_resources.shaders, res);
	}
	else
	{
		return InvalidResourceHandle();
	}
}


// pixel shader

GfxOwn<GfxPixelShader> Gfx_CreatePixelShader(const GfxShaderSource& code)
{
	RUSH_ASSERT(code.type == GfxShaderSourceType_SPV);

	ShaderVK res = createShader(g_vulkanDevice, code);

	if (res.module)
	{
		return retainResourceT<GfxPixelShader>(g_device->m_resources.shaders, res);
	}
	else
	{
		return InvalidResourceHandle();
	}
}


// geometry shader

GfxOwn<GfxGeometryShader> Gfx_CreateGeometryShader(const GfxShaderSource& code)
{
	RUSH_ASSERT(code.type == GfxShaderSourceType_SPV);

	ShaderVK res = createShader(g_vulkanDevice, code);

	if (res.module)
	{
		return retainResourceT<GfxGeometryShader>(g_device->m_resources.shaders, res);
	}
	else
	{
		return InvalidResourceHandle();
	}
}


// compute shader

GfxOwn<GfxComputeShader> Gfx_CreateComputeShader(const GfxShaderSource& code)
{
	RUSH_ASSERT(code.type == GfxShaderSourceType_SPV);

	ShaderVK res = createShader(g_vulkanDevice, code);

	if (res.module)
	{
		return retainResourceT<GfxComputeShader>(g_device->m_resources.shaders, res);
	}
	else
	{
		return InvalidResourceHandle();
	}
}


// mesh shader

GfxOwn<GfxMeshShader> Gfx_CreateMeshShader(const GfxShaderSource& code)
{
	RUSH_ASSERT(code.type == GfxShaderSourceType_SPV);

	ShaderVK res = createShader(g_vulkanDevice, code);

	if (res.module)
	{
		return retainResourceT<GfxMeshShader>(g_device->m_resources.shaders, res);
	}
	else
	{
		return InvalidResourceHandle();
	}
}


// descriptor set

inline u32 getBindingSlotCount(const GfxDescriptorSetDesc& desc)
{
	const bool isTextureArray = !!(desc.flags & GfxDescriptorSetFlags::TextureArray);

	return desc.constantBuffers
		+ desc.samplers
		+ (isTextureArray ? 1 : desc.textures)
		+ desc.rwImages
		+ desc.rwBuffers
		+ desc.rwTypedBuffers
		+ desc.accelerationStructures;
}

VkDescriptorSetLayout GfxDevice::createDescriptorSetLayout(
    const GfxDescriptorSetDesc& desc, u32 resourceStageFlags, bool useDynamicUniformBuffers)
{
	DescriptorSetLayoutKey key;
	key.desc                     = desc;
	key.resourceStageFlags       = resourceStageFlags;
	key.useDynamicUniformBuffers = useDynamicUniformBuffers;

	std::lock_guard lock(m_pipelineObjectMutex);

	auto existing = m_descriptorSetLayouts.find(key);
	if (existing != m_descriptorSetLayouts.end())
	{
		return existing->second;
	}

	DynamicArray<VkDescriptorBindingFlags> layoutBindingsFlags;
	DynamicArray<VkDescriptorSetLayoutBinding> layoutBindings;

	VkDescriptorSetLayoutCreateInfo descriptorSetLayoutCreateInfo = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };

	u32 bindingSlot = 0;

	for (u32 i = 0; i < desc.constantBuffers; ++i)
	{
		VkDescriptorSetLayoutBinding layoutBinding = {};
		layoutBinding.binding                      = bindingSlot++;
		layoutBinding.descriptorType =
		    useDynamicUniformBuffers ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC : VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
		layoutBinding.descriptorCount = 1;
		layoutBinding.stageFlags      = resourceStageFlags;
		layoutBindings.push_back(layoutBinding);
		layoutBindingsFlags.push_back(0);
	}

	for (u32 i = 0; i < desc.samplers; ++i)
	{
		VkDescriptorSetLayoutBinding layoutBinding = {};
		layoutBinding.binding                      = bindingSlot++;
		layoutBinding.descriptorType               = VK_DESCRIPTOR_TYPE_SAMPLER;
		layoutBinding.descriptorCount              = 1;
		layoutBinding.stageFlags                   = resourceStageFlags;
		layoutBindings.push_back(layoutBinding);
		layoutBindingsFlags.push_back(0);
	}

	const bool isTextureArray = !!(desc.flags & GfxDescriptorSetFlags::TextureArray);
	const bool isVariableDescriptorCount = !!(desc.flags & GfxDescriptorSetFlags::VariableDescriptorCount);
	RUSH_ASSERT(!isVariableDescriptorCount || g_device->m_caps.descriptorIndexing);

	for (u32 i = 0; i < (isTextureArray ? 1u : desc.textures); ++i)
	{
		VkDescriptorSetLayoutBinding layoutBinding = {};
		layoutBinding.binding                      = bindingSlot++;
		layoutBinding.descriptorType               = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;

		if (isTextureArray && isVariableDescriptorCount)
		{
			layoutBinding.descriptorCount = 0xFFFF; // arbitrary large number
			layoutBindingsFlags.push_back(VK_DESCRIPTOR_BINDING_VARIABLE_DESCRIPTOR_COUNT_BIT);
		}
		else if (isTextureArray)
		{
			layoutBinding.descriptorCount = desc.textures;
			layoutBindingsFlags.push_back(0);
		}
		else
		{
			layoutBinding.descriptorCount = 1;
			layoutBindingsFlags.push_back(0);
		}

		layoutBinding.stageFlags = resourceStageFlags;
		layoutBindings.push_back(layoutBinding);
	}

	for (u32 i = 0; i < desc.rwImages; ++i)
	{
		VkDescriptorSetLayoutBinding layoutBinding = {};
		layoutBinding.binding                      = bindingSlot++;
		layoutBinding.descriptorType               = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
		layoutBinding.descriptorCount              = 1;
		layoutBinding.stageFlags                   = resourceStageFlags;
		layoutBindings.push_back(layoutBinding);
		layoutBindingsFlags.push_back(0);
	}

	for (u32 i = 0; i < u32(desc.rwBuffers) + desc.rwTypedBuffers; ++i)
	{
		const bool isTyped = i >= desc.rwBuffers;

		VkDescriptorSetLayoutBinding layoutBinding = {};
		layoutBinding.binding                      = bindingSlot++;
		layoutBinding.descriptorType =
		    isTyped ? VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
		layoutBinding.descriptorCount = 1;
		layoutBinding.stageFlags      = resourceStageFlags;
		layoutBindings.push_back(layoutBinding);
		layoutBindingsFlags.push_back(0);
	}

	for (u32 i = 0; i < desc.accelerationStructures; ++i)
	{
		VkDescriptorSetLayoutBinding layoutBinding = {};
		layoutBinding.binding = bindingSlot++;
		layoutBinding.descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
		layoutBinding.descriptorCount = 1;
		layoutBinding.stageFlags = resourceStageFlags;
		layoutBindings.push_back(layoutBinding);
		layoutBindingsFlags.push_back(0);
	}

	RUSH_ASSERT(layoutBindings.size() == layoutBindingsFlags.size());
	RUSH_ASSERT(bindingSlot == layoutBindings.size());
	RUSH_ASSERT(bindingSlot == getBindingSlotCount(desc));

	descriptorSetLayoutCreateInfo.bindingCount = (u32)layoutBindings.size();
	descriptorSetLayoutCreateInfo.pBindings    = layoutBindings.data();

	VkDescriptorSetLayoutBindingFlagsCreateInfo flagsCreateInfo = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO };
	flagsCreateInfo.bindingCount = descriptorSetLayoutCreateInfo.bindingCount;
	flagsCreateInfo.pBindingFlags = layoutBindingsFlags.data();

	descriptorSetLayoutCreateInfo.pNext = &flagsCreateInfo;

	VkDescriptorSetLayout res = VK_NULL_HANDLE;
	V(vkCreateDescriptorSetLayout(g_vulkanDevice, &descriptorSetLayoutCreateInfo, g_allocationCallbacks, &res));

	m_descriptorSetLayouts.insert(std::make_pair(key, res));

	return res;
}

VkSemaphore GfxDevice::allocSemaphore()
{
	VkSemaphore result = VK_NULL_HANDLE;
	if (m_semaphorePool.empty())
	{
		VkSemaphoreCreateInfo semaphoreCreateInfo = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
		V(vkCreateSemaphore(m_vulkanDevice, &semaphoreCreateInfo, g_allocationCallbacks, &result));
		debugRegister(result, "PooledSemaphore");
	}
	else
	{
		result = m_semaphorePool.back();
		m_semaphorePool.pop_back();
	}

	return result;
}

void GfxDevice::freeSemaphore(VkSemaphore x)
{
	m_semaphorePool.push(x);
}

DescriptorSetLayoutArray GfxDevice::createDescriptorSetLayouts(
    const GfxShaderBindingDesc& desc, u32 resourceStageFlags)
{
	// FIXME: support pipelines without a default descriptor set.
	RUSH_ASSERT_MSG(desc.useDefaultDescriptorSet, "Pipelines without default descriptor set are not implemented");
	const GfxDescriptorSetDesc& descSet = desc.descriptorSets[0];

	static_assert(GfxShaderBindingDesc::MaxDescriptorSets == GfxContext::MaxDescriptorSets, "");
	DescriptorSetLayoutArray setLayouts;
	setLayouts.pushBack(createDescriptorSetLayout(descSet, resourceStageFlags, true));

	for (u32 i = 1; i < GfxContext::MaxDescriptorSets; ++i)
	{
		if (desc.descriptorSets[i].isEmpty())
			break;
		u32 setStageFlags = convertStageFlags(desc.descriptorSets[i].stageFlags);
		setLayouts.pushBack(createDescriptorSetLayout(desc.descriptorSets[i], setStageFlags, false));
	}

	return setLayouts;
}

static DescriptorPoolVK::DescriptorsPerSetDesc makeDescriptorPoolDesc(const GfxDescriptorSetDesc& desc)
{
	DescriptorPoolVK::DescriptorsPerSetDesc poolDesc;
	poolDesc.staticUniformBuffers   = desc.constantBuffers;
	poolDesc.sampledImages          = desc.textures;
	poolDesc.samplers               = desc.samplers;
	poolDesc.storageImages          = desc.rwImages;
	poolDesc.storageBuffers         = desc.rwBuffers;
	poolDesc.storageTexelBuffers    = desc.rwTypedBuffers;
	poolDesc.accelerationStructures = desc.accelerationStructures;
	return poolDesc;
}

GfxOwn<GfxDescriptorSet> Gfx_CreateDescriptorSet(const GfxDescriptorSetDesc& desc)
{
	RUSH_ASSERT(!desc.isEmpty());

	DescriptorSetVK res;

	res.desc = desc;

	res.layout = g_device->createDescriptorSetLayout(desc, convertStageFlags(desc.stageFlags), false);

	// TODO: cache pools and reuse them for different sets
	res.pool = new DescriptorPoolVK(g_vulkanDevice, makeDescriptorPoolDesc(desc), 1);

	return retainResource(g_device->m_resources.descriptorSets, res);
}


void Gfx_SetDescriptors(GfxContext* rc, u32 index, GfxDescriptorSetArg h)
{
	rc->m_pending.descriptorSets[index] = h;
	rc->m_dirtyState |= GfxContext::DirtyStateFlag_DescriptorSet;
}

void Gfx_UpdateDescriptorSet(GfxDescriptorSetArg d,
    const GfxBuffer*                             constantBuffers,
    const GfxSampler*                            samplers,
    const GfxTexture*                            textures,
    const GfxTexture*                            storageImages,
    const GfxBuffer*                             storageBuffers,
    const GfxAccelerationStructure*              accelStructures
)
{
	DescriptorSetVK& ds = g_device->m_resources.descriptorSets[d];
	if (ds.native)
	{
		enqueueDestroy(ds.pool);
		const GfxDescriptorSetDesc& desc = ds.desc;

		ds.pool = new DescriptorPoolVK(g_vulkanDevice, makeDescriptorPoolDesc(desc), 1);
	}


	VkDescriptorSetAllocateInfo allocInfo = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
	allocInfo.descriptorSetCount          = 1;
	allocInfo.pSetLayouts                 = &ds.layout;
	allocInfo.descriptorPool              = ds.pool->m_descriptorPool;

	VkDescriptorSetVariableDescriptorCountAllocateInfo variableDescriptorCountAllocateInfo = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_VARIABLE_DESCRIPTOR_COUNT_ALLOCATE_INFO };
	u32 textureDescriptorCount = 0;
	if (!!(ds.desc.flags & GfxDescriptorSetFlags::VariableDescriptorCount)
		&& !!(ds.desc.flags & GfxDescriptorSetFlags::TextureArray))
	{
		textureDescriptorCount = ds.desc.textures;
		variableDescriptorCountAllocateInfo.descriptorSetCount = 1;
		variableDescriptorCountAllocateInfo.pDescriptorCounts = &textureDescriptorCount;
		allocInfo.pNext = &variableDescriptorCountAllocateInfo;
	}

	VkResult allocResult = vkAllocateDescriptorSets(ds.pool->m_vulkanDevice, &allocInfo, &ds.native);
	if (allocResult == VK_ERROR_OUT_OF_POOL_MEMORY || allocResult == VK_ERROR_FRAGMENTED_POOL)
	{
		enqueueDestroy(ds.pool);
		const GfxDescriptorSetDesc& desc = ds.desc;

		ds.pool = new DescriptorPoolVK(g_vulkanDevice, makeDescriptorPoolDesc(desc), 1);

		allocInfo.descriptorPool = ds.pool->m_descriptorPool;
		allocResult              = vkAllocateDescriptorSets(ds.pool->m_vulkanDevice, &allocInfo, &ds.native);
	}
	RUSH_ASSERT(allocResult == VK_SUCCESS);

	updateDescriptorSet(g_device, g_vulkanDevice, ds.native, ds.desc,
	    false, // useDynamicUniformBuffers
	    false, // allowTransientBuffers
	    constantBuffers, samplers, textures, storageImages, storageBuffers,
	    accelStructures
	);

	ds.textures.resize(ds.desc.textures);
	for (u32 i = 0; i < ds.desc.textures; ++i)
	{
		ds.textures[i].retain(textures[i]);
	}

	ds.storageImages.resize(ds.desc.rwImages);
	for (u32 i = 0; i < ds.desc.rwImages; ++i)
	{
		ds.storageImages[i].retain(storageImages[i]);
	}
}

void GfxContext::transitionDescriptorSetImages(DescriptorSetVK& ds, bool rebound)
{
	for (const GfxRef<GfxTexture>& ref : ds.textures)
	{
		TextureVK& texture = m_device->m_resources.textures[ref.get()];
		VkImageLayout targetLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
		for (const GfxRef<GfxTexture>& storageImage : ds.storageImages)
		{
			if (storageImage == ref)
			{
				targetLayout = VK_IMAGE_LAYOUT_GENERAL;
			}
		}

		if (texture.currentLayout != targetLayout)
		{
			VkImageSubresourceRange subresourceRange = {texture.aspectFlags, 0, texture.desc.mips, 0, 1};
			texture.currentLayout =
			    addImageBarrier(texture.image, texture.currentLayout, targetLayout, &subresourceRange);
		}
	}

	for (const GfxRef<GfxTexture>& ref : ds.storageImages)
	{
		TextureVK& texture = m_device->m_resources.textures[ref.get()];
		texture.currentLayout =
		    addImageBarrier(texture.image, texture.currentLayout, VK_IMAGE_LAYOUT_GENERAL, nullptr, rebound);
	}
}

void DescriptorSetVK::destroy()
{
	textures.clear();
	storageImages.clear();
	if (pool)
	{
		enqueueDestroy(pool);
		pool = nullptr;
	}
}

// pipeline creation helpers

static VkSpecializationInfo* copySpecializationInfo(
    u32 constantCount, const GfxSpecializationConstant* constants,
    const void* data, u32 dataSize)
{
	if (!data)
	{
		return nullptr;
	}

	const size_t entriesSize = sizeof(VkSpecializationMapEntry) * constantCount;
	auto* entries = static_cast<VkSpecializationMapEntry*>(allocateBytes(entriesSize));
	for (u32 i = 0; i < constantCount; ++i)
	{
		entries[i].constantID = constants[i].id;
		entries[i].offset     = constants[i].offset;
		entries[i].size       = size_t(constants[i].size);
	}

	void* dataCopy = allocateBytes(dataSize);
	memcpy(dataCopy, data, dataSize);

	auto* info = static_cast<VkSpecializationInfo*>(allocateBytes(sizeof(VkSpecializationInfo)));
	info->mapEntryCount = constantCount;
	info->pMapEntries   = entries;
	info->dataSize      = dataSize;
	info->pData         = dataCopy;

	return info;
}

static void destroySpecializationInfo(VkSpecializationInfo* info)
{
	if (info)
	{
		deallocateBytes(const_cast<void*>(info->pData));
		deallocateBytes(const_cast<VkSpecializationMapEntry*>(info->pMapEntries));
		deallocateBytes(info);
	}
}

static VkPipelineLayout createPipelineLayoutForBindings(
    const GfxShaderBindingDesc& bindings,
    u32 resourceStageFlags,
    DescriptorSetLayoutArray& outSetLayouts)
{
	const GfxDescriptorSetDesc& descSet = bindings.descriptorSets[0];
	if (bindings.useDefaultDescriptorSet)
	{
		RUSH_ASSERT(descSet.constantBuffers <= GfxContext::MaxConstantBuffers);
		RUSH_ASSERT(descSet.samplers <= GfxContext::MaxTextures);
		RUSH_ASSERT(descSet.textures <= GfxContext::MaxTextures);
		RUSH_ASSERT(descSet.rwImages <= GfxContext::MaxStorageImages);
		RUSH_ASSERT(descSet.rwTypedBuffers + descSet.rwBuffers <= GfxContext::MaxStorageBuffers);
		RUSH_ASSERT(descSet.accelerationStructures <= GfxContext::MaxAccelerationStructures);
	}

	outSetLayouts = g_device->createDescriptorSetLayouts(bindings, resourceStageFlags);

	VkPipelineLayoutCreateInfo layoutCreateInfo = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
	layoutCreateInfo.setLayoutCount             = u32(outSetLayouts.size());
	layoutCreateInfo.pSetLayouts                = outSetLayouts.data;

	VkPushConstantRange pushConstantRange = {};
	if (bindings.pushConstantSize)
	{
		pushConstantRange.offset     = 0;
		pushConstantRange.size       = bindings.pushConstantSize;
		pushConstantRange.stageFlags = convertStageFlags(bindings.pushConstantStageFlags);
		layoutCreateInfo.pPushConstantRanges    = &pushConstantRange;
		layoutCreateInfo.pushConstantRangeCount = 1;
	}

	VkPipelineLayout pipelineLayout = VK_NULL_HANDLE;
	V(vkCreatePipelineLayout(g_vulkanDevice, &layoutCreateInfo, g_allocationCallbacks, &pipelineLayout));

	return pipelineLayout;
}

// pipeline archive

struct PipelineArchiveHeader
{
	u32 version = 2;
	u8  globalKey[VK_MAX_PIPELINE_BINARY_KEY_SIZE_KHR] = {};

	bool operator==(const PipelineArchiveHeader&) const = default;
};

struct ArchivedBinaryHeader
{
	u32 keySize  = 0;
	u8  key[VK_MAX_PIPELINE_BINARY_KEY_SIZE_KHR] = {};
	u32 dataSize = 0;
};

struct ArchivedPipelineHeader
{
	u32 keySize     = 0;
	u8  key[VK_MAX_PIPELINE_BINARY_KEY_SIZE_KHR] = {};
	u32 binaryCount = 0; // u32 indices of the binaries follow
};

template <typename T>
static void appendBytes(DynamicArray<u8>& output, const T* data, size_t count)
{
	const u8* bytes = reinterpret_cast<const u8*>(data);
	output.append(bytes, bytes + count * sizeof(T));
}

template <typename T>
static T readBytes(ArrayView<const u8> data, size_t& pos)
{
	T result;
	memcpy(&result, data.data() + pos, sizeof(T));
	pos += sizeof(T);
	return result;
}

static std::string keyString(const u8* key, u32 size) { return std::string(reinterpret_cast<const char*>(key), size); }

static PipelineArchiveHeader makePipelineArchiveHeader()
{
	PipelineArchiveHeader header;
	VkPipelineBinaryKeyKHR key = {VK_STRUCTURE_TYPE_PIPELINE_BINARY_KEY_KHR};
#if RUSH_PIPELINE_KEY_WRAPPER
	V(GetPipelineKeyKHR(g_vulkanDevice, nullptr, &key, vkGetPipelineKeyKHR));
#else
	V(vkGetPipelineKeyKHR(g_vulkanDevice, nullptr, &key));
#endif
	memcpy(header.globalKey, key.key, key.keySize);
	return header;
}

GfxOwn<GfxPipelineArchive> Gfx_CreatePipelineArchive(ArrayView<const u8> data)
{
	if (!g_device->m_supportedExtensions.KHR_pipeline_binary)
	{
		return {};
	}

	PipelineArchiveVK result;
	size_t            pos = 0;
	if (data.size() > sizeof(PipelineArchiveHeader) && readBytes<PipelineArchiveHeader>(data, pos) == makePipelineArchiveHeader())
	{
		DynamicArray<PipelineArchiveVK::Binary*> binaries(readBytes<u32>(data, pos));
		for (PipelineArchiveVK::Binary*& it : binaries)
		{
			const ArchivedBinaryHeader header = readBytes<ArchivedBinaryHeader>(data, pos);
			PipelineArchiveVK::Binary& binary = result.binaries[keyString(header.key, header.keySize)];
			binary.key.keySize = header.keySize;
			memcpy(binary.key.key, header.key, header.keySize);
			DynamicArray<u8> bytes;
			bytes.append(data.data() + pos, data.data() + pos + header.dataSize);
			binary.data = std::make_shared<const DynamicArray<u8>>(std::move(bytes));
			pos += header.dataSize;
			it = &binary;
		}

		while (pos != data.size())
		{
			const ArchivedPipelineHeader header   = readBytes<ArchivedPipelineHeader>(data, pos);
			PipelineArchiveVK::Pipeline& pipeline = result.pipelines[keyString(header.key, header.keySize)];
			for (u32 i = 0; i < header.binaryCount; ++i)
			{
				pipeline.binaries.push_back(binaries[readBytes<u32>(data, pos)]);
			}
		}
	}

	return retainResource(g_device->m_resources.pipelineArchives, result);
}

static DynamicArray<u8> writePipelineArchive(const PipelineArchiveHeader& header, const PipelineArchiveVK& archive, bool createdOnly)
{
	std::unordered_map<const PipelineArchiveVK::Binary*, u32> indices;
	DynamicArray<u8> binaries;
	DynamicArray<u8> pipelines;
	for (const auto& [key, pipeline] : archive.pipelines)
	{
		if (createdOnly && !pipeline.created)
		{
			continue;
		}

		ArchivedPipelineHeader pipelineHeader = {u32(key.size())};
		memcpy(pipelineHeader.key, key.data(), key.size());
		pipelineHeader.binaryCount = u32(pipeline.binaries.size());
		appendBytes(pipelines, &pipelineHeader, 1);
		for (const PipelineArchiveVK::Binary* binary : pipeline.binaries)
		{
			const auto [it, added] = indices.try_emplace(binary, u32(indices.size()));
			appendBytes(pipelines, &it->second, 1);
			if (added)
			{
				ArchivedBinaryHeader binaryHeader = {binary->key.keySize};
				memcpy(binaryHeader.key, binary->key.key, binary->key.keySize);
				binaryHeader.dataSize = u32(binary->data->size());
				appendBytes(binaries, &binaryHeader, 1);
				appendBytes(binaries, binary->data->data(), binary->data->size());
			}
		}
	}

	DynamicArray<u8> result;
	const u32        binaryCount = u32(indices.size());
	appendBytes(result, &header, 1);
	appendBytes(result, &binaryCount, 1);
	appendBytes(result, binaries.data(), binaries.size());
	appendBytes(result, pipelines.data(), pipelines.size());
	return result;
}

DynamicArray<u8> Gfx_GetPipelineArchiveData(GfxPipelineArchiveArg h, u64 maxSize)
{
	DynamicArray<u8> data;
	if (!h.valid())
	{
		return data;
	}

	const PipelineArchiveHeader header  = makePipelineArchiveHeader();
	PipelineArchiveVK&          archive = g_device->m_resources.pipelineArchives[h];
	std::lock_guard lock(g_device->m_pipelineArchiveMutex);
	if (archive.dirty)
	{
		data = writePipelineArchive(header, archive, false);
		if (data.size() > maxSize)
		{
			data = writePipelineArchive(header, archive, true);
		}

		archive.dirty = false;
	}

	return data;
}

void PipelineArchiveVK::destroy()
{
	RUSH_ASSERT(m_refs == 0);

	pipelines.clear();
	binaries.clear();
}

static DynamicArray<PipelineArchiveVK::Binary> capturePipelineBinaries(VkPipeline pipeline)
{
	VkPipelineBinaryCreateInfoKHR createInfo = {VK_STRUCTURE_TYPE_PIPELINE_BINARY_CREATE_INFO_KHR};
	createInfo.pipeline                      = pipeline;
	VkPipelineBinaryHandlesInfoKHR handles   = {VK_STRUCTURE_TYPE_PIPELINE_BINARY_HANDLES_INFO_KHR};
	V(vkCreatePipelineBinariesKHR(g_vulkanDevice, &createInfo, g_allocationCallbacks, &handles));
	DynamicArray<VkPipelineBinaryKHR> binaries(handles.pipelineBinaryCount);
	handles.pPipelineBinaries = binaries.data();
	const bool created        = vkCreatePipelineBinariesKHR(g_vulkanDevice, &createInfo, g_allocationCallbacks, &handles) == VK_SUCCESS;

	DynamicArray<PipelineArchiveVK::Binary> result;
	for (VkPipelineBinaryKHR binary : binaries)
	{
		if (created)
		{
			VkPipelineBinaryDataInfoKHR dataInfo = {VK_STRUCTURE_TYPE_PIPELINE_BINARY_DATA_INFO_KHR};
			dataInfo.pipelineBinary              = binary;
			PipelineArchiveVK::Binary stored;
			size_t                    size = 0;
			V(vkGetPipelineBinaryDataKHR(g_vulkanDevice, &dataInfo, &stored.key, &size, nullptr));
			DynamicArray<u8> bytes(size);
			V(vkGetPipelineBinaryDataKHR(g_vulkanDevice, &dataInfo, &stored.key, &size, bytes.data()));
			stored.data = std::make_shared<const DynamicArray<u8>>(std::move(bytes));
			result.push_back(std::move(stored));
		}

		vkDestroyPipelineBinaryKHR(g_vulkanDevice, binary, g_allocationCallbacks);
	}

	VkReleaseCapturedPipelineDataInfoKHR releaseInfo = {VK_STRUCTURE_TYPE_RELEASE_CAPTURED_PIPELINE_DATA_INFO_KHR};
	releaseInfo.pipeline                             = pipeline;
	V(vkReleaseCapturedPipelineDataKHR(g_vulkanDevice, &releaseInfo, g_allocationCallbacks));

	return result;
}

template <typename CreateInfo, typename CreateFunction>
static VkPipeline createPipelineFromBinaries(CreateInfo info, const DynamicArray<PipelineArchiveVK::Binary>& stored, CreateFunction create)
{
	DynamicArray<VkPipelineBinaryKeyKHR>  keys;
	DynamicArray<VkPipelineBinaryDataKHR> datas;
	for (const PipelineArchiveVK::Binary& binary : stored)
	{
		keys.push_back(binary.key);
		datas.push_back({binary.data->size(), const_cast<u8*>(binary.data->data())});
	}

	const VkPipelineBinaryKeysAndDataKHR keysAndData = {u32(keys.size()), keys.data(), datas.data()};
	VkPipelineBinaryCreateInfoKHR binaryCreateInfo   = {VK_STRUCTURE_TYPE_PIPELINE_BINARY_CREATE_INFO_KHR};
	binaryCreateInfo.pKeysAndDataInfo                = &keysAndData;

	DynamicArray<VkPipelineBinaryKHR> binaries(keys.size());
	VkPipelineBinaryHandlesInfoKHR    handles = {VK_STRUCTURE_TYPE_PIPELINE_BINARY_HANDLES_INFO_KHR};
	handles.pipelineBinaryCount               = u32(binaries.size());
	handles.pPipelineBinaries                 = binaries.data();

	VkPipeline pipeline = VK_NULL_HANDLE;
	if (vkCreatePipelineBinariesKHR(g_vulkanDevice, &binaryCreateInfo, g_allocationCallbacks, &handles) == VK_SUCCESS)
	{
		VkPipelineBinaryInfoKHR binaryInfo = {VK_STRUCTURE_TYPE_PIPELINE_BINARY_INFO_KHR, info.pNext};
		binaryInfo.binaryCount             = handles.pipelineBinaryCount;
		binaryInfo.pPipelineBinaries       = handles.pPipelineBinaries;
		info.pNext                         = &binaryInfo;
		if (create(g_vulkanDevice, VK_NULL_HANDLE, 1, &info, g_allocationCallbacks, &pipeline) != VK_SUCCESS)
		{
			pipeline = VK_NULL_HANDLE;
		}
	}

	for (VkPipelineBinaryKHR binary : binaries)
	{
		vkDestroyPipelineBinaryKHR(g_vulkanDevice, binary, g_allocationCallbacks);
	}

	return pipeline;
}

template <typename CreateInfo, typename CreateFunction>
static VkPipeline createPipeline(CreateInfo& info, GfxPipelineArchive h, CreateFunction create)
{
	VkPipeline pipeline = VK_NULL_HANDLE;
	if (!h.valid())
	{
		V(create(g_vulkanDevice, g_device->m_pipelineCache, 1, &info, g_allocationCallbacks, &pipeline));
		return pipeline;
	}

	PipelineArchiveVK& archive = g_device->m_resources.pipelineArchives[h];

	const VkPipelineCreateInfoKHR keyInfo     = {VK_STRUCTURE_TYPE_PIPELINE_CREATE_INFO_KHR, &info};
	VkPipelineBinaryKeyKHR        pipelineKey = {VK_STRUCTURE_TYPE_PIPELINE_BINARY_KEY_KHR};
	V(vkGetPipelineKeyKHR(g_vulkanDevice, &keyInfo, &pipelineKey));
	const std::string key = keyString(pipelineKey.key, pipelineKey.keySize);

	DynamicArray<PipelineArchiveVK::Binary> stored;
	{
		std::lock_guard lock(g_device->m_pipelineArchiveMutex);
		if (auto it = archive.pipelines.find(key); it != archive.pipelines.end())
		{
			it->second.created = true;
			for (const PipelineArchiveVK::Binary* binary : it->second.binaries)
			{
				stored.push_back(*binary);
			}
		}
	}

	if (!stored.empty())
	{
		pipeline = createPipelineFromBinaries(info, stored, create);
		if (pipeline != VK_NULL_HANDLE)
		{
			return pipeline;
		}
	}

	VkPipelineCreateFlags2CreateInfoKHR flags = {VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO_KHR, info.pNext};
	flags.flags                               = info.flags | VK_PIPELINE_CREATE_2_CAPTURE_DATA_BIT_KHR;
	info.pNext                                = &flags;
	V(create(g_vulkanDevice, VK_NULL_HANDLE, 1, &info, g_allocationCallbacks, &pipeline));
	info.pNext = flags.pNext;

	DynamicArray<PipelineArchiveVK::Binary> binaries = capturePipelineBinaries(pipeline);
	if (!binaries.empty())
	{
		std::lock_guard lock(g_device->m_pipelineArchiveMutex);
		PipelineArchiveVK::Pipeline& added = archive.pipelines[key];
		added.binaries.clear();
		added.created = true;
		for (PipelineArchiveVK::Binary& binary : binaries)
		{
			// NVIDIA refuses binaries that another program compressed with its own dictionary
			PipelineArchiveVK::Binary& kept = archive.binaries[keyString(binary.key.key, binary.key.keySize)];
			if (!kept.data || !stored.empty())
			{
				kept = std::move(binary);
			}

			added.binaries.push_back(&kept);
		}

		archive.dirty = true;
	}

	return pipeline;
}

// render pipeline

GfxOwn<GfxRenderPipeline> Gfx_CreateRenderPipeline(const GfxRenderPipelineDesc& desc)
{
	RUSH_ASSERT(desc.vs.valid() || desc.ms.valid());

	RenderPipelineVK res;
	res.desc = desc;

	res.vs.retain(desc.vs);
	res.gs.retain(desc.gs);
	res.ps.retain(desc.ps);
	res.ms.retain(desc.ms);

	const GfxVertexFormatDesc& vertexFormat = desc.vertexFormat;
	for (u32 i = 0; i < u32(vertexFormat.elementCount()); ++i)
	{
		const auto& element = vertexFormat.element(i);
		res.vertexStreamCount = max<u32>(res.vertexStreamCount, element.stream + 1);
	}

	res.bindings = desc.bindings;

	// Specialization

	VkSpecializationInfo* specializationInfo = copySpecializationInfo(
	    desc.specializationConstantCount, desc.specializationConstants,
	    desc.specializationData, desc.specializationDataSize);

	// Shader stages

	DynamicArray<VkPipelineShaderStageCreateInfo> shaderStages;

	u32 resourceStageFlags = 0;

	if (desc.vs.valid())
	{
		VkPipelineShaderStageCreateInfo stageInfo = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
		stageInfo.stage                           = VK_SHADER_STAGE_VERTEX_BIT;
		stageInfo.module                          = g_device->m_resources.shaders[desc.vs].module;
		stageInfo.pName                           = g_device->m_resources.shaders[desc.vs].entry.c_str();
		stageInfo.pSpecializationInfo             = specializationInfo;

		shaderStages.push_back(stageInfo);
		resourceStageFlags |= VK_SHADER_STAGE_VERTEX_BIT;
	}

	if (desc.gs.valid())
	{
		VkPipelineShaderStageCreateInfo stageInfo = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
		stageInfo.stage                           = VK_SHADER_STAGE_GEOMETRY_BIT;
		stageInfo.module                          = g_device->m_resources.shaders[desc.gs].module;
		stageInfo.pName                           = g_device->m_resources.shaders[desc.gs].entry.c_str();
		stageInfo.pSpecializationInfo             = specializationInfo;

		shaderStages.push_back(stageInfo);
		resourceStageFlags |= VK_SHADER_STAGE_GEOMETRY_BIT;
	}

	if (desc.ps.valid())
	{
		VkPipelineShaderStageCreateInfo stageInfo = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
		stageInfo.stage                           = VK_SHADER_STAGE_FRAGMENT_BIT;
		stageInfo.module                          = g_device->m_resources.shaders[desc.ps].module;
		stageInfo.pName                           = g_device->m_resources.shaders[desc.ps].entry.c_str();
		stageInfo.pSpecializationInfo             = specializationInfo;

		shaderStages.push_back(stageInfo);
		resourceStageFlags |= VK_SHADER_STAGE_FRAGMENT_BIT;
	}

	if (desc.ms.valid())
	{
		RUSH_ASSERT_MSG(!desc.vs.valid(), "Vertex shader can't be used together with mesh shader.");
		RUSH_ASSERT_MSG(!desc.gs.valid(), "Geometry shader can't be used together with mesh shader.");

		VkPipelineShaderStageCreateInfo stageInfo = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
		stageInfo.stage                           = VK_SHADER_STAGE_MESH_BIT_NV;
		stageInfo.module                          = g_device->m_resources.shaders[desc.ms].module;
		stageInfo.pName                           = g_device->m_resources.shaders[desc.ms].entry.c_str();
		stageInfo.pSpecializationInfo             = specializationInfo;

		shaderStages.push_back(stageInfo);
		resourceStageFlags |= VK_SHADER_STAGE_MESH_BIT_NV | VK_SHADER_STAGE_TASK_BIT_NV;
	}

	// Pipeline layout

	res.setLayouts = {};
	res.pipelineLayout = createPipelineLayoutForBindings(desc.bindings, resourceStageFlags, res.setLayouts);
	res.defaultSetTemplate = g_device->getDefaultSetTemplate(res.setLayouts[0], desc.bindings.descriptorSets[0]);

	// Build VkGraphicsPipelineCreateInfo

	VkGraphicsPipelineCreateInfo createInfo = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
	createInfo.stageCount = u32(shaderStages.size());
	createInfo.pStages    = shaderStages.data();
	createInfo.layout     = res.pipelineLayout;

	// Vertex input

	constexpr u32 maxVertexAttributes = 32;
	VkVertexInputAttributeDescription vertexAttributes[maxVertexAttributes];
	u32 vertexAttributeCount = 0;

	// Build default attribute descriptions from vertex format
	for (u32 i = 0; i < u32(vertexFormat.elementCount()); ++i)
	{
		const auto& element = vertexFormat.element(i);
		RUSH_ASSERT(vertexAttributeCount < maxVertexAttributes);
		vertexAttributes[vertexAttributeCount].binding  = element.stream;
		vertexAttributes[vertexAttributeCount].location = i;
		vertexAttributes[vertexAttributeCount].format   = convertFormat(element);
		vertexAttributes[vertexAttributeCount].offset   = element.offset;
		vertexAttributeCount++;
	}

	VkPipelineVertexInputStateCreateInfo vi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
	createInfo.pVertexInputState            = &vi;

	if (vertexAttributeCount > 0 && desc.vs.valid())
	{
		const ShaderVK& vertexShader = g_device->m_resources.shaders[res.vs.get()];

		if (vertexShader.inputMappings.empty())
		{
			vi.vertexAttributeDescriptionCount = vertexAttributeCount;
			vi.pVertexAttributeDescriptions    = vertexAttributes;
		}
		else
		{
			VkVertexInputAttributeDescription remappedAttributes[maxVertexAttributes];
			u32 remappedCount = 0;

			for (const auto& inputMapping : vertexShader.inputMappings)
			{
				u32  elementIndex = 0;
				bool inputFound   = false;
				for (const auto& element : vertexFormat)
				{
					if (element.semantic == inputMapping.semantic && element.index == inputMapping.semanticIndex)
					{
						RUSH_ASSERT(remappedCount < maxVertexAttributes);

						VkVertexInputAttributeDescription& attrib = remappedAttributes[remappedCount];
						attrib                                    = vertexAttributes[elementIndex];
						attrib.location                           = inputMapping.location;
						inputFound                                = true;
						remappedCount++;
						break;
					}
					elementIndex++;
				}
				if (!inputFound)
				{
					RUSH_LOG_ERROR("Vertex shader input '%s%d' not found in vertex format declaration.",
					    toString(inputMapping.semantic), inputMapping.semanticIndex);
				}
			}

			vi.vertexAttributeDescriptionCount = remappedCount;
			vi.pVertexAttributeDescriptions    = remappedAttributes;
		}
	}

	VkVertexInputBindingDescription vd[GfxVertexFormatDesc::MaxStreams] = {};
	vi.vertexBindingDescriptionCount = 0;
	vi.pVertexBindingDescriptions    = vd;

	for (u32 i = 0; i < res.vertexStreamCount; ++i)
	{
		const GfxVertexFormatDesc::StepRate stepRate = vertexFormat.streamStepRate(i);
		vd[i].binding   = i;
		vd[i].stride    = stepRate == GfxVertexFormatDesc::StepRate::Constant ? 0 : vertexFormat.streamStride(i);
		vd[i].inputRate = stepRate == GfxVertexFormatDesc::StepRate::Instance ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX;
		vi.vertexBindingDescriptionCount++;
	}

	// Input assembly

	VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
	createInfo.pInputAssemblyState            = &ia;
	ia.topology                               = convertPrimitiveType(desc.primitive);
	ia.primitiveRestartEnable                 = false;

	// Viewport (dynamic)

	VkPipelineViewportStateCreateInfo vp = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
	createInfo.pViewportState            = &vp;
	vp.viewportCount                     = 1;
	vp.pViewports                        = nullptr;
	vp.scissorCount                      = 1;
	vp.pScissors                         = nullptr;

	// Rasterizer

	const GfxRasterizerDesc& rasterizerDesc = desc.rasterizer;

	VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
	createInfo.pRasterizationState            = &rs;
	rs.depthClampEnable                       = false;
	rs.rasterizerDiscardEnable                = false;
	rs.polygonMode = rasterizerDesc.fillMode == GfxFillMode::Solid ? VK_POLYGON_MODE_FILL : VK_POLYGON_MODE_LINE;
	rs.cullMode    = rasterizerDesc.cullMode == GfxCullMode::None ? VK_CULL_MODE_NONE
	                                                              : VkCullModeFlagBits(rasterizerDesc.cullFace);
	// Unculled pipelines keep the default winding, so front-facing means the same as when culled
	rs.frontFace   = rasterizerDesc.cullMode == GfxCullMode::CW ? VK_FRONT_FACE_CLOCKWISE : VK_FRONT_FACE_COUNTER_CLOCKWISE;
	rs.depthBiasEnable         = rasterizerDesc.depthBias != 0 || rasterizerDesc.depthBiasSlopeScale != 0;
	rs.depthBiasConstantFactor = rasterizerDesc.depthBias;
	rs.depthBiasClamp          = 0.0f;
	rs.depthBiasSlopeFactor    = rasterizerDesc.depthBiasSlopeScale;
	rs.lineWidth               = 1.0f;

	// Multisample

	const u32 sampleCount = desc.renderTarget.sampleCount > 0 ? desc.renderTarget.sampleCount : 1;

	VkPipelineMultisampleStateCreateInfo msState = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
	createInfo.pMultisampleState = &msState;
	msState.rasterizationSamples = convertSampleCount(sampleCount);
	msState.sampleShadingEnable  = false;
	msState.minSampleShading     = 0.0f;
	msState.pSampleMask          = nullptr;
	msState.alphaToCoverageEnable = false;
	msState.alphaToOneEnable     = false;

	// Depth stencil

	const GfxDepthStencilDesc& depthStencilDesc = desc.depthStencil;

	VkPipelineDepthStencilStateCreateInfo ds = {VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
	createInfo.pDepthStencilState            = &ds;
	ds.depthTestEnable                       = depthStencilDesc.enable;
	ds.depthWriteEnable                      = depthStencilDesc.writeEnable;
	ds.depthCompareOp                        = convertCompareFunc(depthStencilDesc.compareFunc);
	ds.depthBoundsTestEnable                 = false;
	ds.stencilTestEnable                     = false;
	ds.back.failOp                           = VK_STENCIL_OP_KEEP;
	ds.back.passOp                           = VK_STENCIL_OP_KEEP;
	ds.back.compareOp                        = VK_COMPARE_OP_ALWAYS;
	ds.front                                 = ds.back;
	ds.minDepthBounds                        = 0.0f;
	ds.maxDepthBounds                        = 1.0f;

	// Color blend

	VkPipelineColorBlendStateCreateInfo cb = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
	createInfo.pColorBlendState            = &cb;
	VkPipelineColorBlendAttachmentState colorAttachments[GfxPassDesc::MaxTargets] = {};

	const u32 colorTargetCount = desc.renderTarget.getColorTargetCount();
	for (u32 i = 0; i < colorTargetCount; ++i)
	{
		const GfxBlendStateDesc& blendDesc = desc.blend[i];
		colorAttachments[i].blendEnable         = blendDesc.enable;
		colorAttachments[i].colorBlendOp        = convertBlendOp(blendDesc.op);
		colorAttachments[i].srcColorBlendFactor = convertBlendParam(blendDesc.src);
		colorAttachments[i].dstColorBlendFactor = convertBlendParam(blendDesc.dst);
		if (blendDesc.alphaSeparate)
		{
			colorAttachments[i].alphaBlendOp        = convertBlendOp(blendDesc.alphaOp);
			colorAttachments[i].srcAlphaBlendFactor = convertBlendParam(blendDesc.alphaSrc);
			colorAttachments[i].dstAlphaBlendFactor = convertBlendParam(blendDesc.alphaDst);
		}
		else
		{
			colorAttachments[i].alphaBlendOp        = convertBlendOp(blendDesc.op);
			colorAttachments[i].srcAlphaBlendFactor = convertBlendParam(blendDesc.src);
			colorAttachments[i].dstAlphaBlendFactor = convertBlendParam(blendDesc.dst);
		}
		colorAttachments[i].colorWriteMask = 0xF;
	}

	cb.attachmentCount = colorTargetCount;
	cb.pAttachments    = colorAttachments;

	// Dynamic state

	VkPipelineDynamicStateCreateInfo dyn = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
	createInfo.pDynamicState             = &dyn;

	StaticArray<VkDynamicState, 3> dynamicStates;
	dynamicStates.pushBack(VK_DYNAMIC_STATE_VIEWPORT);
	dynamicStates.pushBack(VK_DYNAMIC_STATE_SCISSOR);
	if (g_device->m_caps.sampleLocations)
	{
		dynamicStates.pushBack(VK_DYNAMIC_STATE_SAMPLE_LOCATIONS_EXT);
	}
	dyn.dynamicStateCount = u32(dynamicStates.currentSize);
	dyn.pDynamicStates    = dynamicStates.data;

	// Render pass

	VkRenderPass renderPass = createRenderPassFromConfig(desc.renderTarget);
	createInfo.renderPass = renderPass;
	createInfo.subpass    = 0;

	// Create pipeline

	res.pipeline = createPipeline(createInfo, desc.archive, vkCreateGraphicsPipelines);
	RUSH_ASSERT(res.pipeline);

	// Cleanup temporaries

	destroySpecializationInfo(specializationInfo);

	return retainResource(g_device->m_resources.renderPipelines, res);
}

void RenderPipelineVK::destroy()
{
	RUSH_ASSERT(m_refs == 0);

	vs.reset();
	gs.reset();
	ps.reset();
	ms.reset();

	enqueueDestroy(pipeline);
	enqueueDestroy(pipelineLayout);
}

// compute pipeline

GfxOwn<GfxComputePipeline> Gfx_CreateComputePipeline(const GfxComputePipelineDesc& desc)
{
	RUSH_ASSERT(desc.cs.valid());

	ComputePipelineVK res;
	res.desc = desc;
	res.cs.retain(desc.cs);
	res.workGroupSize = desc.workGroupSize;
	res.bindings = desc.bindings;

	// Specialization

	VkSpecializationInfo* specializationInfo = copySpecializationInfo(
	    desc.specializationConstantCount, desc.specializationConstants,
	    desc.specializationData, desc.specializationDataSize);

	VkPipelineShaderStageCreateInfo stageInfo = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
	stageInfo.stage                           = VK_SHADER_STAGE_COMPUTE_BIT;
	stageInfo.module                          = g_device->m_resources.shaders[desc.cs].module;
	stageInfo.pName                           = g_device->m_resources.shaders[desc.cs].entry.c_str();
	stageInfo.pSpecializationInfo             = specializationInfo;

	// Pipeline layout

	const u32 resourceStageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
	res.setLayouts = {};
	res.pipelineLayout = createPipelineLayoutForBindings(desc.bindings, resourceStageFlags, res.setLayouts);
	res.defaultSetTemplate = g_device->getDefaultSetTemplate(res.setLayouts[0], desc.bindings.descriptorSets[0]);

	// Create compute pipeline

	VkComputePipelineCreateInfo createInfo = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
	createInfo.stage  = stageInfo;
	createInfo.layout = res.pipelineLayout;

	res.pipeline = createPipeline(createInfo, desc.archive, vkCreateComputePipelines);
	RUSH_ASSERT(res.pipeline);

	destroySpecializationInfo(specializationInfo);

	return retainResource(g_device->m_resources.computePipelines, res);
}

void ComputePipelineVK::destroy()
{
	RUSH_ASSERT(m_refs == 0);

	cs.reset();

	enqueueDestroy(pipeline);
	enqueueDestroy(pipelineLayout);
}


// texture

static u32 aspectFlagsFromFormat(GfxFormat format)
{
	u32 aspectFlags = 0;

	if (getGfxFormatComponent(format) & GfxFormatComponent_Stencil)
	{
		aspectFlags |= VK_IMAGE_ASPECT_STENCIL_BIT;
	}

	if (getGfxFormatComponent(format) & GfxFormatComponent_Depth)
	{
		aspectFlags |= VK_IMAGE_ASPECT_DEPTH_BIT;
	}

	if (getGfxFormatComponent(format) & GfxFormatComponent_RGBA)
	{
		aspectFlags |= VK_IMAGE_ASPECT_COLOR_BIT;
	}

	return aspectFlags;
}

inline VkImageViewType getDefaultImageViewType(TextureType type)
{
	switch (type)
	{
	default: return VK_IMAGE_VIEW_TYPE_MAX_ENUM;
	case TextureType::Tex1D: return VK_IMAGE_VIEW_TYPE_1D;
	case TextureType::Tex1DArray: return VK_IMAGE_VIEW_TYPE_1D_ARRAY;
	case TextureType::Tex2D: return VK_IMAGE_VIEW_TYPE_2D;
	case TextureType::Tex2DArray: return VK_IMAGE_VIEW_TYPE_2D_ARRAY;
	case TextureType::Tex3D: return VK_IMAGE_VIEW_TYPE_3D;
	case TextureType::TexCube: return VK_IMAGE_VIEW_TYPE_CUBE;
	case TextureType::TexCubeArray: return VK_IMAGE_VIEW_TYPE_CUBE_ARRAY;
	}
}

inline u32 getTextureArrayLayerCount(const GfxTextureDesc& desc)
{
	switch (desc.type)
	{
	default: RUSH_LOG_ERROR("Unsupported texture type"); return 0;
	case TextureType::Tex1D:
	case TextureType::Tex1DArray:
	case TextureType::Tex2D:
	case TextureType::Tex2DArray: return desc.depth;
	case TextureType::TexCube:
	case TextureType::TexCubeArray: return desc.depth * 6;
	case TextureType::Tex3D: return 1;
	}
}

static void poisonTexture(TextureVK& texture)
{
	const GfxTextureDesc& desc   = texture.desc;
	const u32             layers = getTextureArrayLayerCount(desc);
	const Tuple3u         size   = mipExtent(desc, 0);

	const MemoryBlockVK staging =
	    allocTransferStaging(regionBytes(desc.format, {size.x, size.y, 1}), texelBlock(desc.format).bytes);
	memset(staging.mappedBuffer, GfxPoisonByte, size_t(staging.size));

	DynamicArray<VkBufferImageCopy> copies;
	for (u32 mip = 0; mip < desc.mips; ++mip)
	{
		const Tuple3u extent = mipExtent(desc, mip);
		for (u32 layer = 0; layer < layers; ++layer)
		{
			for (u32 z = 0; z < extent.z; ++z)
			{
				VkBufferImageCopy copy = {};
				copy.bufferOffset      = staging.offset;
				copy.imageSubresource  = {VK_IMAGE_ASPECT_COLOR_BIT, mip, layer, 1};
				copy.imageOffset       = {0, 0, s32(z)};
				copy.imageExtent       = {extent.x, extent.y, 1};
				copies.emplace(copy);
			}
		}
	}

	GfxContext*             uploadContext = getUploadContext();
	VkImageSubresourceRange range         = fullSubresourceRange(texture);
	uploadContext->addImageBarrier(texture.image, texture.currentLayout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &range);
	uploadContext->flushBarriers();
	vkCmdCopyBufferToImage(uploadContext->m_commandBuffer, staging.buffer, texture.image,
	    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, u32(copies.size()), copies.data());

	const VkImageLayout layout = !!(desc.usage & GfxUsageFlags::ShaderResource) ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
	                                                                           : VK_IMAGE_LAYOUT_GENERAL;
	texture.currentLayout =
	    uploadContext->addImageBarrier(texture.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, layout, &range);
}

TextureVK TextureVK::create(const GfxTextureDesc& desc, const GfxTextureData* data, u32 count, const void* pixels)
{
	const bool isDepthBuffer  = !!(desc.usage & GfxUsageFlags::DepthStencil);
	const bool isRenderTarget = !!(desc.usage & GfxUsageFlags::RenderTarget);
	const bool isStorageImage = !!(desc.usage & GfxUsageFlags::StorageImage);

	RUSH_ASSERT(!isDepthBuffer || (getGfxFormatComponent(desc.format) & GfxFormatComponent_Depth));
	RUSH_ASSERT(data || isDepthBuffer || isRenderTarget || isStorageImage || !!(desc.usage & GfxUsageFlags::TransferDst));
	RUSH_ASSERT(desc.type == TextureType::Tex2D || desc.type == TextureType::TexCube || desc.type == TextureType::Tex3D);
	RUSH_ASSERT(desc.mips != 0);
	RUSH_ASSERT(desc.width != 0);
	RUSH_ASSERT(desc.height != 0);
	RUSH_ASSERT(desc.depth != 0);
	RUSH_ASSERT(desc.usage != GfxUsageFlags::None);

	TextureVK res;
	res.desc          = desc;
	res.currentLayout = VK_IMAGE_LAYOUT_UNDEFINED;

	VkImageCreateInfo imageCreateInfo = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};

	switch (desc.type)
	{
	default: RUSH_LOG_ERROR("Unsupported texture type");
	case TextureType::Tex1D:
	case TextureType::Tex1DArray:
		imageCreateInfo.imageType   = VK_IMAGE_TYPE_1D;
		imageCreateInfo.arrayLayers = desc.depth;
		break;
	case TextureType::Tex2D:
	case TextureType::Tex2DArray:
		imageCreateInfo.imageType   = VK_IMAGE_TYPE_2D;
		imageCreateInfo.arrayLayers = desc.depth;
		break;
	case TextureType::TexCube:
	case TextureType::TexCubeArray:
		imageCreateInfo.imageType   = VK_IMAGE_TYPE_2D;
		imageCreateInfo.arrayLayers = desc.depth * 6;
		imageCreateInfo.flags |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
		break;
	case TextureType::Tex3D:
		imageCreateInfo.imageType   = VK_IMAGE_TYPE_3D;
		imageCreateInfo.arrayLayers = 1;
		break;
	}

	imageCreateInfo.format        = convertFormat(desc.format);
	imageCreateInfo.extent.width  = desc.width;
	imageCreateInfo.extent.height = desc.height;
	imageCreateInfo.extent.depth  = desc.depth;
	imageCreateInfo.mipLevels     = desc.mips;
	imageCreateInfo.samples       = convertSampleCount(desc.samples);
	imageCreateInfo.tiling        = VK_IMAGE_TILING_OPTIMAL;

	GfxFormat viewFormat = desc.format;

	if (!!(desc.usage & GfxUsageFlags::DepthStencil))
	{
		imageCreateInfo.usage |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
	}

	if (!!(desc.usage & GfxUsageFlags::ShaderResource))
	{
		imageCreateInfo.usage |= VK_IMAGE_USAGE_SAMPLED_BIT;
		switch (desc.format)
		{
		case GfxFormat_D32_Float:
			// viewFormat = GfxFormat_R32_Float;
			break;
		case GfxFormat_D24_Unorm_S8_Uint:
		case GfxFormat_D24_Unorm_X8:
		case GfxFormat_D32_Float_S8_Uint: RUSH_LOG_ERROR("Unsupported resource format"); break;
		default:
			// nothing
			break;
		}
	}

	if (!!(desc.usage & GfxUsageFlags::RenderTarget))
	{
		imageCreateInfo.usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
	}

	if (!!(desc.usage & GfxUsageFlags::StorageImage))
	{
		imageCreateInfo.usage |= VK_IMAGE_USAGE_STORAGE_BIT;
	}

	if (!!(desc.usage & GfxUsageFlags::TransferSrc))
	{
		imageCreateInfo.usage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
	}

	if (!!(desc.usage & GfxUsageFlags::TransferDst))
	{
		imageCreateInfo.usage |= VK_IMAGE_USAGE_TRANSFER_DST_BIT;
	}

	const bool poison = !data && g_device->m_cfg.poisonResources && desc.samples <= 1 && !isGfxFormatDepth(desc.format)
	                    && !isGfxFormatStencil(desc.format);
	if (data || poison)
	{
		imageCreateInfo.usage |= VK_IMAGE_USAGE_TRANSFER_DST_BIT;
	}

	imageCreateInfo.initialLayout = res.currentLayout;

	V(vkCreateImage(g_vulkanDevice, &imageCreateInfo, g_allocationCallbacks, &res.image));
	if (g_device->m_cfg.debug && desc.debugName)
	{
		debugRegister(res.image, desc.debugName);
	}

	res.ownsImage = true;

	res.allocation = allocateAndBind(VK_NULL_HANDLE, res.image, [](u32 memoryTypeBits)
	    { return g_device->memoryTypeFromProperties(memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT); });

	res.aspectFlags = aspectFlagsFromFormat(desc.format);

	VkImageViewCreateInfo imageViewCreateInfo = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};

	imageViewCreateInfo.viewType   = getDefaultImageViewType(desc.type);
	imageViewCreateInfo.format     = convertFormat(viewFormat);
	imageViewCreateInfo.components = {
	    VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_G, VK_COMPONENT_SWIZZLE_B, VK_COMPONENT_SWIZZLE_A};
	imageViewCreateInfo.subresourceRange = {res.aspectFlags, 0, desc.mips, 0, imageCreateInfo.arrayLayers};
	imageViewCreateInfo.image            = res.image;

	V(vkCreateImageView(g_vulkanDevice, &imageViewCreateInfo, g_allocationCallbacks, &res.imageView));

	if (!!(desc.usage & GfxUsageFlags::DepthStencil))
	{
		VkImageViewCreateInfo depthViewCreateInfo = imageViewCreateInfo;
		depthViewCreateInfo.format                = imageCreateInfo.format;
		V(vkCreateImageView(g_vulkanDevice, &depthViewCreateInfo, g_allocationCallbacks, &res.depthStencilImageView));
	}

	if (data)
	{
		GfxContext* uploadContext = getUploadContext();

		VkImageSubresourceRange subresourceRange = {
		    VK_IMAGE_ASPECT_COLOR_BIT, 0, desc.mips, 0, imageCreateInfo.arrayLayers};
		uploadContext->addImageBarrier(
		    res.image, res.currentLayout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &subresourceRange);
		uploadContext->flushBarriers();

		size_t stagingBufferSize = 0;

		for (u32 i = 0; i < count; ++i)
		{
			const u32 mipLevel  = data[i].mip;
			const u32 mipWidth  = data[i].width ? data[i].width : max<u32>(1, (desc.width >> mipLevel));
			const u32 mipHeight = data[i].height ? data[i].height : max<u32>(1, (desc.height >> mipLevel));
			const u32 mipDepth  = data[i].depth ? data[i].depth
				: desc.type == TextureType::Tex3D ? max<u32>(1, (desc.depth >> mipLevel)) : 1;

			stagingBufferSize += size_t(regionBytes(desc.format, {mipWidth, mipHeight, mipDepth}));
		}

		MemoryBlockVK stagingBlock = g_device->m_transientHostAllocator.alloc(stagingBufferSize, 16);

		size_t stagingImageOffset = stagingBlock.offset;
		u8*    stagingImagePixels = (u8*)stagingBlock.mappedBuffer;

		for (u32 i = 0; i < count; ++i)
		{
			const u32 mipLevel  = data[i].mip;
			const u32 mipWidth  = data[i].width ? data[i].width : max<u32>(1, (desc.width >> mipLevel));
			const u32 mipHeight = data[i].height ? data[i].height : max<u32>(1, (desc.height >> mipLevel));
			const u32 mipDepth  = data[i].depth ? data[i].depth
				: desc.type == TextureType::Tex3D ? max<u32>(1, (desc.depth >> mipLevel)) : 1;

			const size_t levelSize = size_t(regionBytes(desc.format, {mipWidth, mipHeight, mipDepth}));

			const u8* srcPixels = data[i].texels(pixels);
			RUSH_ASSERT(srcPixels);

			memcpy(stagingImagePixels, srcPixels, levelSize);

			VkBufferImageCopy bufferImageCopy;
			bufferImageCopy.bufferOffset      = stagingImageOffset;
			bufferImageCopy.bufferRowLength   = 0;
			bufferImageCopy.bufferImageHeight = 0;
			bufferImageCopy.imageSubresource =
			    VkImageSubresourceLayers{VK_IMAGE_ASPECT_COLOR_BIT, mipLevel, data[i].slice, 1};
			bufferImageCopy.imageOffset = VkOffset3D{0, 0, 0};
			bufferImageCopy.imageExtent = VkExtent3D{mipWidth, mipHeight, mipDepth};

			vkCmdCopyBufferToImage(uploadContext->m_commandBuffer, stagingBlock.buffer, res.image,
			    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bufferImageCopy);

			stagingImagePixels += levelSize;
			stagingImageOffset += levelSize;
		}

		res.currentLayout = uploadContext->addImageBarrier(res.image,
			VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
			VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
			&subresourceRange);
	}
	else if (poison)
	{
		poisonTexture(res);
	}

	return res;
}

TextureVK TextureVK::create(const GfxTextureDesc& desc, VkImage image, VkImageLayout initialLayout)
{
	RUSH_ASSERT(desc.type == TextureType::Tex2D);

	TextureVK res;

	res.desc = desc;

	res.image     = image;
	res.ownsImage = false;

	res.currentLayout = initialLayout;

	const u32 aspectFlags = aspectFlagsFromFormat(desc.format);
	res.aspectFlags       = aspectFlags;

	VkImageViewCreateInfo viewCreateInfo = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
	viewCreateInfo.image                 = res.image;
	viewCreateInfo.format                = convertFormat(desc.format);
	viewCreateInfo.components            = {
        VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_G, VK_COMPONENT_SWIZZLE_B, VK_COMPONENT_SWIZZLE_A};
	viewCreateInfo.subresourceRange = {aspectFlags, 0, desc.mips, 0, 1};
	viewCreateInfo.viewType         = VK_IMAGE_VIEW_TYPE_2D;

	V(vkCreateImageView(g_vulkanDevice, &viewCreateInfo, g_allocationCallbacks, &res.imageView));

	return res;
}

GfxOwn<GfxTexture> Gfx_CreateTexture(
    const GfxTextureDesc& desc, const GfxTextureData* data, u32 count, const void* pixels)
{
	return retainResource(g_device->m_resources.textures, TextureVK::create(desc, data, count, pixels));
}

const GfxTextureDesc& Gfx_GetTextureDesc(GfxTextureArg h)
{
	if (h.valid())
	{
		return g_device->m_resources.textures[h].desc;
	}
	else
	{
		static const GfxTextureDesc desc = GfxTextureDesc::make2D(1, 1, GfxFormat_Unknown);
		return desc;
	}
}

void TextureVK::destroy()
{
	RUSH_ASSERT(m_refs == 0);

	if (imageView)
	{
		enqueueDestroy(imageView);
		imageView = VK_NULL_HANDLE;
	}

	if (depthStencilImageView)
	{
		enqueueDestroy(depthStencilImageView);
		depthStencilImageView = VK_NULL_HANDLE;
	}

	if (image && ownsImage)
	{
		enqueueDestroy(image);
		image = VK_NULL_HANDLE;
	}

	if (allocation.memory)
	{
		enqueueDestroy(allocation);
		allocation = {};
	}
}


// sampler state
GfxOwn<GfxSampler> Gfx_CreateSamplerState(const GfxSamplerDesc& desc)
{
	SamplerVK res;

	res.desc = desc;

	VkSamplerCreateInfo samplerCreateInfo = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
	samplerCreateInfo.magFilter           = convertFilter(desc.filterMag);
	samplerCreateInfo.minFilter           = convertFilter(desc.filterMin);
	samplerCreateInfo.mipmapMode          = convertMipmapMode(desc.filterMip);
	samplerCreateInfo.addressModeU        = convertSamplerAddressMode(desc.wrapU);
	samplerCreateInfo.addressModeV        = convertSamplerAddressMode(desc.wrapV);
	samplerCreateInfo.addressModeW        = convertSamplerAddressMode(desc.wrapW);
	samplerCreateInfo.mipLodBias          = desc.mipLodBias;
	samplerCreateInfo.anisotropyEnable    = desc.anisotropy > 1.0f;
	samplerCreateInfo.maxAnisotropy = min(desc.anisotropy, g_device->m_physicalDeviceProps.limits.maxSamplerAnisotropy);
	samplerCreateInfo.compareOp     = convertCompareFunc(desc.compareFunc);
	samplerCreateInfo.compareEnable = desc.compareEnable;
	samplerCreateInfo.minLod        = 0.0f;
	samplerCreateInfo.maxLod        = FLT_MAX;
	samplerCreateInfo.borderColor   = VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE;
	samplerCreateInfo.unnormalizedCoordinates = false;

	V(vkCreateSampler(g_vulkanDevice, &samplerCreateInfo, g_allocationCallbacks, &res.native));

	return retainResource(g_device->m_resources.samplers, res);
}

void SamplerVK::destroy()
{
	RUSH_ASSERT(m_refs == 0);
	enqueueDestroy(native);
}


static VkBufferCreateInfo makeBufferCreateInfo(const GfxBufferDesc& desc)
{
	VkBufferCreateInfo bufferCreateInfo = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};

	if (!!(desc.flags & GfxBufferFlags::Vertex))
	{
		bufferCreateInfo.usage |= VK_BUFFER_USAGE_VERTEX_BUFFER_BIT;
	}

	if (!!(desc.flags & GfxBufferFlags::Index))
	{
		bufferCreateInfo.usage |= VK_BUFFER_USAGE_INDEX_BUFFER_BIT;
	}

	if (!!(desc.flags & GfxBufferFlags::Constant))
	{
		bufferCreateInfo.usage |= VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;
	}

	if (!!(desc.flags & GfxBufferFlags::Storage))
	{
		bufferCreateInfo.usage |= VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
		if (desc.format != GfxFormat_Unknown)
		{
			bufferCreateInfo.usage |=
			    VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT;
		}
	}

	if (!!(desc.flags & GfxBufferFlags::Texel))
	{
		bufferCreateInfo.usage |= VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT;
	}

	if (!!(desc.flags & GfxBufferFlags::IndirectArgs))
	{
		bufferCreateInfo.usage = VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
	}

	if (!!(desc.flags & GfxBufferFlags::RayTracing))
	{
		bufferCreateInfo.usage |= VK_BUFFER_USAGE_SHADER_BINDING_TABLE_BIT_KHR
			| VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR
			| VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR;
	}

	bufferCreateInfo.size = desc.count * desc.stride;

	return bufferCreateInfo;
}

// buffers

static BufferVK createBuffer(const GfxBufferDesc& desc, const void* data)
{
	BufferVK res;

	res.desc = desc;

	VkBufferCreateInfo bufferCreateInfo = makeBufferCreateInfo(desc);

	// Always allow buffers to be copied to and from
	bufferCreateInfo.usage |= VK_BUFFER_USAGE_TRANSFER_DST_BIT;
	bufferCreateInfo.usage |= VK_BUFFER_USAGE_TRANSFER_SRC_BIT;

	if (g_device->m_supportedExtensions.KHR_ray_tracing)
	{
		// Any buffer can be used as input for acceleration structure builds
		bufferCreateInfo.usage |= VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR;
	}


	const bool isStatic = !(desc.flags & GfxBufferFlags::Transient);

	const bool needDeviceAddress = g_device->m_bufferDeviceAddressFeatures.bufferDeviceAddress;
	if (needDeviceAddress)
	{
		bufferCreateInfo.usage |= VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
	}

	if (data || isStatic)
	{
		V(vkCreateBuffer(g_vulkanDevice, &bufferCreateInfo, g_allocationCallbacks, &res.info.buffer));
		if (g_device->m_cfg.debug && desc.debugName)
		{
			debugRegister(res.info.buffer, desc.debugName);
		}

		res.ownsBuffer = true;

		res.size        = (u32)bufferCreateInfo.size;
		res.info.offset = 0;
		res.info.range  = bufferCreateInfo.size;
	}

	// Host-visible memory is coherent, except for CPU readback (invalidated in Gfx_MapBuffer)
	auto chooseMemoryType = [&](u32 memoryTypeBits)
	{
		if (!desc.hostVisible)
		{
			return g_device->memoryTypeFromProperties(memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
		}
		if (!!(desc.flags & GfxBufferFlags::CpuRead))
		{
			return g_device->readbackMemoryType(memoryTypeBits, &res.mappedNonCoherent);
		}
		return g_device->memoryTypeFromProperties(
		    memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
	};

	if (data || isStatic)
	{
		res.allocation = allocateAndBind(res.info.buffer, VK_NULL_HANDLE, chooseMemoryType);
		RUSH_ASSERT(!desc.hostVisible || res.allocation.mapped);
	}

	if (data)
	{
		MemoryBlockVK stagingBlock = g_device->m_transientHostAllocator.alloc(bufferCreateInfo.size, 16);

		memcpy(stagingBlock.mappedBuffer, data, bufferCreateInfo.size);

		GfxContext*  uploadContext = getUploadContext();
		VkBufferCopy region        = {};
		region.srcOffset           = stagingBlock.offset;
		region.dstOffset           = 0;
		region.size                = bufferCreateInfo.size;
		vkCmdCopyBuffer(uploadContext->m_commandBuffer, stagingBlock.buffer, res.info.buffer, 1, &region);

		res.lastUpdateFrame = g_device->m_frameCount;
	}
	else if (isStatic && g_device->m_cfg.poisonResources && res.info.range != 0)
	{
		if (res.allocation.mapped && !res.mappedNonCoherent)
		{
			memset(res.allocation.mapped, GfxPoisonByte, size_t(res.info.range));
		}
		else
		{
			const u32 bits = GfxPoisonByte * 0x01010101u;
			vkCmdFillBuffer(getUploadContext()->m_commandBuffer, res.info.buffer, 0, VK_WHOLE_SIZE, bits);
		}
	}

	if (needDeviceAddress && res.allocation.memory)
	{
		VkBufferDeviceAddressInfo deviceAddressInfo = { VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO };
		deviceAddressInfo.buffer = res.info.buffer;
		res.deviceAddress = vkGetBufferDeviceAddressKHR(g_vulkanDevice, &deviceAddressInfo);
	}
	else
	{
		res.deviceAddress = 0;
	}

	if (desc.format != GfxFormat_Unknown && !!(desc.flags & GfxBufferFlags::Storage) && (data || isStatic))
	{
		VkBufferViewCreateInfo bufferViewCreateInfo = {VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO};
		bufferViewCreateInfo.buffer                 = res.info.buffer;
		bufferViewCreateInfo.format                 = convertFormat(desc.format);
		bufferViewCreateInfo.offset                 = res.info.offset;
		bufferViewCreateInfo.range                  = res.info.range;
		V(vkCreateBufferView(g_vulkanDevice, &bufferViewCreateInfo, g_allocationCallbacks, &res.bufferView));
	}

	return res;
}

GfxOwn<GfxBuffer> Gfx_CreateBuffer(const GfxBufferDesc& desc, const void* data)
{
	return retainResource(g_device->m_resources.buffers, createBuffer(desc, data));
}

void Gfx_vkFlushBarriers(GfxContext* ctx) { ctx->flushBarriers(); }

void Gfx_FlushBarriers(GfxContext* ctx)
{
	ctx->flushBarriers();
}
void Gfx_AddFullPipelineBarrier(GfxContext* ctx)
{
	Gfx_FlushBarriers(ctx);

	VkMemoryBarrier barrier = {VK_STRUCTURE_TYPE_MEMORY_BARRIER};

	barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
	barrier.dstAccessMask = VK_ACCESS_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_UNIFORM_READ_BIT |
	                        VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT |
	                        VK_ACCESS_TRANSFER_WRITE_BIT;

	// Attachment and vertex input accesses are not valid on compute and transfer queues
	if (ctx->m_type == GfxContextType::Graphics)
	{
		barrier.srcAccessMask |= VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
		barrier.dstAccessMask |= VK_ACCESS_INDEX_READ_BIT | VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT |
		                         VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT;
	}

	if (g_device->m_supportedExtensions.KHR_ray_tracing && ctx->m_type != GfxContextType::Transfer)
	{
		barrier.srcAccessMask |= VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
		barrier.dstAccessMask |= VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR | VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
	}

	vkCmdPipelineBarrier(ctx->m_commandBuffer, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
	    0, 1, &barrier, 0, nullptr, 0, nullptr);
	++ctx->m_workSerial;
}

void Gfx_vkExecutionBarrier(GfxContext* ctx, VkPipelineStageFlagBits srcStage, VkPipelineStageFlagBits dstStage)
{
	ctx->m_pendingBarriers.srcStageMask |= srcStage;
	ctx->m_pendingBarriers.dstStageMask |= dstStage;
}

void Gfx_vkBufferMemoryBarrier(GfxContext* ctx, GfxBuffer h, VkAccessFlagBits srcAccess, VkAccessFlagBits dstAccess,
    VkPipelineStageFlagBits srcStage, VkPipelineStageFlagBits dstStage)
{
	ctx->addBufferBarrier(h, srcAccess, dstAccess, srcStage, dstStage);
}

static VkMappedMemoryRange mappedRange(const BufferVK& buffer)
{
	VkMappedMemoryRange range = {VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
	range.memory              = buffer.allocation.memory;
	range.offset              = buffer.allocation.offset;
	range.size                = buffer.allocation.size;
	return range;
}

void Gfx_vkFlushMappedBuffer(GfxBuffer h)
{
	const BufferVK& buffer = g_device->m_resources.buffers[h];
	RUSH_ASSERT(buffer.allocation.mapped);
	if (buffer.mappedNonCoherent)
	{
		const VkMappedMemoryRange range = mappedRange(buffer);
		V(vkFlushMappedMemoryRanges(g_vulkanDevice, 1, &range));
	}
}

GfxMappedBuffer Gfx_MapBuffer(GfxBufferArg vb, u32 offset, u32 size)
{
	const auto& desc = g_device->m_resources.buffers[vb].desc;

	RUSH_ASSERT_MSG(!(desc.flags & GfxBufferFlags::Transient),
	    "Transient buffers can't be mapped, as their memory is frequently recycled.");

	RUSH_ASSERT(offset == 0 && size == 0);
	RUSH_ASSERT(desc.hostVisible);

	BufferVK& buffer = g_device->m_resources.buffers[vb];
	if (buffer.mappedNonCoherent)
	{
		const VkMappedMemoryRange range = mappedRange(buffer);
		V(vkInvalidateMappedMemoryRanges(g_vulkanDevice, 1, &range));
	}

	GfxMappedBuffer result;
	result.data   = buffer.allocation.mapped;
	result.size   = desc.stride * desc.count;
	result.handle = vb;

	return result;
}

void Gfx_UnmapBuffer(GfxMappedBuffer&)
{
	// nothing to do
}

template <size_t N> static bool isBoundInSlots(const GfxBuffer (&slots)[N], GfxBuffer h)
{
	bool result = false;
	for (GfxBuffer bound : slots)
	{
		result |= bound == h;
	}
	return result;
}

static void markDirtyIfBound(GfxContext* rc, GfxBuffer h)
{
	if (isBoundInSlots(rc->m_pending.vertexBuffer, h))
	{
		rc->m_dirtyState |= GfxContext::DirtyStateFlag_VertexBuffer;
	}

	if (rc->m_pending.indexBuffer == h)
	{
		rc->m_dirtyState |= GfxContext::DirtyStateFlag_IndexBuffer;
	}

	if (isBoundInSlots(rc->m_pending.storageBuffers, h))
	{
		rc->m_dirtyState |= GfxContext::DirtyStateFlag_StorageBuffer;
	}

	if (isBoundInSlots(rc->m_pending.constantBuffers, h))
	{
		rc->m_dirtyState |= GfxContext::DirtyStateFlag_ConstantBuffer;
	}
}

static VkDeviceSize getBufferAlignmentRequirements(GfxBufferFlags flags)
{
	VkDeviceSize alignment = 16;

	if (!!(flags & GfxBufferFlags::Vertex))
	{
		alignment = 16; // What's a sensible alignment?
	}

	if (!!(flags & GfxBufferFlags::Index))
	{
		alignment = 16; // What's a sensible alignment?
	}

	if (!!(flags & GfxBufferFlags::Constant))
	{
		alignment = max(alignment, g_device->m_physicalDeviceProps.limits.minUniformBufferOffsetAlignment);
	}

	if (!!(flags & GfxBufferFlags::Storage))
	{
		alignment = max(alignment, g_device->m_physicalDeviceProps.limits.minStorageBufferOffsetAlignment);
	}

	if (!!(flags & GfxBufferFlags::Texel))
	{
		alignment = max(alignment, g_device->m_physicalDeviceProps.limits.minTexelBufferOffsetAlignment);
	}

	if (!!(flags & GfxBufferFlags::IndirectArgs))
	{
		alignment = max(alignment, g_device->m_physicalDeviceProps.limits.minStorageBufferOffsetAlignment);
	}

	if (!!(flags & GfxBufferFlags::RayTracing))
	{
		alignment = max(alignment, VkDeviceSize(256));
	}

	return alignment;
}

void Gfx_UpdateBuffer(GfxContext* rc, GfxBufferArg h, const void* data, u32 size)
{
	RUSH_ASSERT(data);

	void* mappedBuffer = Gfx_BeginUpdateBuffer(rc, h, size);
	memcpy(mappedBuffer, data, size);
	Gfx_EndUpdateBuffer(rc, h);
}

void* Gfx_BeginUpdateBuffer(GfxContext* rc, GfxBufferArg h, u32 size)
{
	if (!h.valid())
	{
		return nullptr;
	}

	BufferVK& buffer = g_device->m_resources.buffers[h];
	markDirtyIfBound(rc, h);

	RUSH_ASSERT_MSG(!!(buffer.desc.flags & GfxBufferFlags::Transient),
	    "Only temporary buffers can be dynamically updated/renamed.");

	buffer.lastUpdateFrame = g_device->m_frameCount;

	const VkDeviceSize alignment = getBufferAlignmentRequirements(buffer.desc.flags);

	size = alignCeilingPow2(size, u32(alignment));

	// Rename device local buffer
	{
		if (buffer.bufferView)
		{
			enqueueDestroy(buffer.bufferView);
		}

		if (buffer.info.buffer && buffer.ownsBuffer)
		{
			enqueueDestroy(buffer.info.buffer);
		}

		if (buffer.allocation.memory)
		{
			enqueueDestroy(buffer.allocation);
			buffer.allocation = {};
		}

		MemoryBlockVK block = g_device->m_transientLocalAllocator.alloc(size, alignment);

		buffer.ownsBuffer  = false;
		buffer.info.buffer = block.buffer;
		buffer.info.offset = block.offset;
		buffer.info.range  = size;
		buffer.deviceAddress = block.deviceAddress;

		if (buffer.desc.format != GfxFormat_Unknown && !!(buffer.desc.flags & GfxBufferFlags::Storage))
		{
			VkBufferViewCreateInfo bufferViewCreateInfo = {VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO};
			bufferViewCreateInfo.buffer                 = buffer.info.buffer;
			bufferViewCreateInfo.format                 = convertFormat(buffer.desc.format);
			bufferViewCreateInfo.offset                 = buffer.info.offset;
			bufferViewCreateInfo.range                  = buffer.info.range;
			V(vkCreateBufferView(g_vulkanDevice, &bufferViewCreateInfo, g_allocationCallbacks, &buffer.bufferView));
		}
	}

	VkMemoryRequirements memoryReq = {};
	memoryReq.alignment            = alignment;
	memoryReq.size                 = size;

	MemoryBlockVK block = g_device->m_transientHostAllocator.alloc(memoryReq.size, memoryReq.alignment);
	RUSH_ASSERT(block.buffer);
	RUSH_ASSERT(block.mappedBuffer);

	VkBufferCopy region = {};
	region.srcOffset    = block.offset;
	region.dstOffset    = buffer.info.offset;
	region.size         = size;

	GfxContext::BufferCopyCommand cmd;
	cmd.srcBuffer = block.buffer;
	cmd.dstBuffer = buffer.info.buffer;
	cmd.region    = region;

	rc->m_openBufferUpdates.push_back(cmd);

	return block.mappedBuffer;
}

void Gfx_EndUpdateBuffer(GfxContext* rc, GfxBufferArg h)
{
	if (!h.valid())
	{
		return;
	}

	const BufferVK& buffer = g_device->m_resources.buffers[h];

	auto& open = rc->m_openBufferUpdates;
	u32   index = u32(open.size());
	for (u32 i = 0; i < u32(open.size()); ++i)
	{
		if (open[i].dstBuffer == buffer.info.buffer && open[i].region.dstOffset == buffer.info.offset)
		{
			index = i;
			break;
		}
	}

	RUSH_ASSERT_MSG(index < open.size(), "Gfx_EndUpdateBuffer without a matching Gfx_BeginUpdateBuffer");
	if (index == open.size())
	{
		return;
	}

	const GfxContext::BufferCopyCommand cmd = open[index];
	open.remove(index);

	if (!rc->m_pendingBufferUploads.empty())
	{
		auto& lastCmd = rc->m_pendingBufferUploads.back();
		if (cmd.srcBuffer == lastCmd.srcBuffer && cmd.dstBuffer == lastCmd.dstBuffer &&
		    cmd.region.srcOffset == (lastCmd.region.srcOffset + lastCmd.region.size) &&
		    cmd.region.dstOffset == (lastCmd.region.dstOffset + lastCmd.region.size))
		{
			lastCmd.region.size += cmd.region.size;
			return;
		}
	}

	rc->m_pendingBufferUploads.push_back(cmd);
}

u64 Gfx_GetBufferAddress(GfxBufferArg h)
{
	BufferVK& buffer = g_device->m_resources.buffers[h];
	return buffer.deviceAddress;
}


// context

GfxContext* Gfx_BeginAsyncCompute(GfxContext* parentContext)
{
	RUSH_ASSERT_MSG(parentContext->m_type == GfxContextType::Graphics,
	    "Kicking async compute is only implemented on graphics contexts.");

	g_device->flushUploadContext(parentContext);

	GfxContext* asyncContext = allocateContext(GfxContextType::Compute, "Compute");

#if 0
	if (vkGetFenceStatus(g_vulkanDevice, asyncContext->m_fence) == VK_NOT_READY)
	{
		RUSH_LOG_ERROR("Allocated async compute context is still in used by GPU. This is likely a bug in command buffer management implementation.");
	}
#endif

	asyncContext->beginBuild();

	// Compute queue must wait using a compute-capable stage mask.
	asyncContext->addDependency(parentContext->m_completionSemaphore, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);

	parentContext->m_useCompletionSemaphore = true;
	parentContext->split();

	return asyncContext;
}

void Gfx_EndAsyncCompute(GfxContext* parentContext, GfxContext* asyncContext)
{
	RUSH_ASSERT_MSG(parentContext->m_type == GfxContextType::Graphics,
	    "Waiting for async compute is only implemented on graphics contexts.");

	g_device->m_timing.closeOpenScopes(
	    GfxContextType::Compute, [asyncContext]() { return g_device->timingBoundary(asyncContext); });

	asyncContext->m_useCompletionSemaphore = true;
	asyncContext->endBuild();

	asyncContext->submit(g_device->m_computeQueue);

	parentContext->split();

	parentContext->addDependency(asyncContext->m_completionSemaphore, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);

	enqueueDestroy(asyncContext);
}

GfxContext* Gfx_AcquireContext()
{
	if (g_context == nullptr)
	{
		g_context         = new GfxContext(g_device, GfxContextType::Graphics);
		g_context->m_refs = 1;
		g_context->setName("Immediate");
	}
	else
	{
		Gfx_Retain(g_context);
	}
	return g_context;
}

void Gfx_Release(GfxContext* rc)
{
	if (rc->removeReference() > 1)
	{
		return;
	}

	if (rc == g_context)
	{
		g_context = nullptr;
	}

	delete rc;
}

void Gfx_SetViewport(GfxContext* rc, const GfxViewport& viewport)
{
	RUSH_ASSERT(rc->m_isRenderPassActive);

	VkViewport vp = {};

	vp.x        = viewport.x;
	vp.y        = viewport.y;
	vp.width    = viewport.w;
	vp.height   = viewport.h;
	vp.minDepth = viewport.depthMin;
	vp.maxDepth = viewport.depthMax;

	if (g_device->m_useNegativeViewport)
	{
		if (g_device->m_supportedExtensions.KHR_maintenance1)
		{
			vp.y = viewport.y + viewport.h;
		}
		vp.height = -vp.height;
	}

	vkCmdSetViewport(rc->m_commandBuffer, 0, 1, &vp);
}

void Gfx_SetScissorRect(GfxContext* rc, const GfxRect& rect)
{
	// Offsets must be non-negative; an empty or inverted rect becomes zero-sized
	const s32 left   = max(rect.left, 0);
	const s32 top    = max(rect.top, 0);
	const s32 right  = max(rect.right, left);
	const s32 bottom = max(rect.bottom, top);

	VkRect2D scissor      = {};
	scissor.offset.x      = left;
	scissor.offset.y      = top;
	scissor.extent.width  = u32(right - left);
	scissor.extent.height = u32(bottom - top);

	vkCmdSetScissor(rc->m_commandBuffer, 0, 1, &scissor);
}

void Gfx_SetRenderPipeline(GfxContext* rc, GfxRenderPipelineArg h)
{
	const u32 id = getUniqueId<RenderPipelineVK, GfxRenderPipeline>(g_device->m_resources.renderPipelines, h);
	if (rc->m_pending.pipelineId == id)
	{
		return;
	}
	rc->m_pending.pipelineId = id;
	rc->m_pending.rayTracingPipeline = {};
	rc->m_pending.computePipeline = {};
	rc->m_pending.renderPipeline = h;
	rc->m_dirtyState |= GfxContext::DirtyStateFlag_RenderPipeline
	                  |  GfxContext::DirtyStateFlag_VertexBuffer
	                  |  GfxContext::DirtyStateFlag_IndexBuffer
	                  |  GfxContext::DirtyStateFlag_Descriptors
	                  |  GfxContext::DirtyStateFlag_DescriptorSet;
}

void Gfx_SetComputePipeline(GfxContext* rc, GfxComputePipelineArg h)
{
	const u32 id = getUniqueId<ComputePipelineVK, GfxComputePipeline>(g_device->m_resources.computePipelines, h);
	if (rc->m_pending.pipelineId == id)
	{
		return;
	}
	rc->m_pending.pipelineId = id;
	rc->m_pending.rayTracingPipeline = {};
	rc->m_pending.renderPipeline = {};
	rc->m_pending.computePipeline = h;
	rc->m_dirtyState |= GfxContext::DirtyStateFlag_ComputePipeline
	                  |  GfxContext::DirtyStateFlag_Descriptors
	                  |  GfxContext::DirtyStateFlag_DescriptorSet;
}

void Gfx_SetIndexStream(GfxContext* rc, u32 offset, GfxFormat format, GfxBufferArg h)
{
	const u32 id = getUniqueId<BufferVK, GfxBuffer>(g_device->m_resources.buffers, h);
	if (rc->m_pending.indexBufferId != id || rc->m_pending.indexBufferFormat != format ||
	    rc->m_pending.indexBufferOffset != offset)
	{
		RUSH_ASSERT(format == GfxFormat_R16_Uint || format == GfxFormat_R32_Uint || format == GfxFormat_Unknown);
		rc->m_pending.indexBuffer = h;
		rc->m_pending.indexBufferId = id;
		rc->m_pending.indexBufferOffset = offset;
		rc->m_pending.indexBufferFormat = format;
		rc->m_dirtyState |= GfxContext::DirtyStateFlag_IndexBuffer;
	}
}

void Gfx_SetVertexStream(GfxContext* rc, u32 idx, u32 offset, GfxBufferArg h)
{
	RUSH_ASSERT(idx < GfxContext::MaxVertexStreams);

	const u32 id = getUniqueId<BufferVK, GfxBuffer>(g_device->m_resources.buffers, h);
	if (rc->m_pending.vertexBufferIds[idx] != id || rc->m_pending.vertexBufferOffsets[idx] != offset)
	{
		rc->m_pending.vertexBuffer[idx] = h;
		rc->m_pending.vertexBufferIds[idx] = id;
		rc->m_dirtyState |= GfxContext::DirtyStateFlag_VertexBuffer;

		if (h.valid())
		{
			rc->m_pending.vertexBufferOffsets[idx] = offset;
		}
		else
		{
			rc->m_pending.vertexBufferOffsets[idx] = 0;
		}
	}
}

void Gfx_SetStorageImage(GfxContext* rc, u32 idx, GfxTextureArg h)
{
	RUSH_ASSERT(idx < RUSH_COUNTOF(GfxContext::m_pending.storageImages));

	const u32 id = getUniqueId<TextureVK, GfxTexture>(g_device->m_resources.textures, h);
	if (rc->m_pending.storageImageIds[idx] != id)
	{
		if (h.valid())
		{
			const auto& desc = g_device->m_resources.textures[h].desc;
			RUSH_ASSERT(!!(desc.usage & GfxUsageFlags::StorageImage));
		}

		rc->m_pending.storageImages[idx] = h;
		rc->m_pending.storageImageIds[idx] = id;
		rc->m_dirtyState |= GfxContext::DirtyStateFlag_StorageImage;
		rc->m_validStorageImageMask &= ~(1ull << idx);
		rc->m_validTextureMask = 0; // texture entries use GENERAL layout if also bound as storage images
	}
}

void Gfx_SetStorageBuffer(GfxContext* rc, u32 idx, GfxBufferArg h)
{
	RUSH_ASSERT(idx < RUSH_COUNTOF(GfxContext::m_pending.storageBuffers));

	const u32 id = getUniqueId<BufferVK, GfxBuffer>(g_device->m_resources.buffers, h);
	if (rc->m_pending.storageBufferIds[idx] != id)
	{
		rc->m_pending.storageBuffers[idx] = h;
		rc->m_pending.storageBufferIds[idx] = id;
		rc->m_dirtyState |= GfxContext::DirtyStateFlag_StorageBuffer;
	}
}

void Gfx_UseResources(GfxContext*, const GfxResidencySet&, GfxResourceUsage)
{
	// No-op on Vulkan: buffer device addresses don't require explicit residency tracking.
}

void Gfx_SetTexture(GfxContext* rc, u32 idx, GfxTextureArg h)
{
	RUSH_ASSERT(idx < RUSH_COUNTOF(GfxContext::m_pending.textures));

	const u32 id = getUniqueId<TextureVK, GfxTexture>(g_device->m_resources.textures, h);
	if (rc->m_pending.textureIds[idx] != id)
	{
		rc->m_pending.textures[idx] = h;
		rc->m_pending.textureIds[idx] = id;
		rc->m_dirtyState |= GfxContext::DirtyStateFlag_Texture;
		rc->m_validTextureMask &= ~(1ull << idx);
	}
}

void Gfx_SetSampler(GfxContext* rc, u32 idx, GfxSamplerArg h)
{
	RUSH_ASSERT(idx < RUSH_COUNTOF(GfxContext::m_pending.samplers));

	const u32 id = getUniqueId<SamplerVK, GfxSampler>(g_device->m_resources.samplers, h);
	if (rc->m_pending.samplerIds[idx] != id)
	{
		rc->m_pending.samplers[idx] = h;
		rc->m_pending.samplerIds[idx] = id;
		rc->m_dirtyState |= GfxContext::DirtyStateFlag_Sampler;
		rc->m_validSamplerMask &= ~(1ull << idx);
	}
}

void Gfx_SetConstantBuffer(GfxContext* rc, u32 index, GfxBufferArg h, size_t offset)
{
	RUSH_ASSERT(index < GfxContext::MaxConstantBuffers);
	RUSH_ASSERT(index < RUSH_COUNTOF(GfxContext::m_pending.constantBuffers));

	const u32 id = getUniqueId<BufferVK, GfxBuffer>(g_device->m_resources.buffers, h);
	if (rc->m_pending.constantBufferIds[index] != id)
	{
		rc->m_dirtyState |= GfxContext::DirtyStateFlag_ConstantBuffer | GfxContext::DirtyStateFlag_ConstantBufferOffset;
		rc->m_pending.constantBufferOffsets[index] = u32(offset);
		rc->m_pending.constantBuffers[index]       = h;
		rc->m_pending.constantBufferIds[index]     = id;
	}
	else if (rc->m_pending.constantBufferOffsets[index] != offset)
	{
		rc->m_pending.constantBufferOffsets[index] = u32(offset);
		rc->m_dirtyState |= GfxContext::DirtyStateFlag_ConstantBufferOffset;
	}
}

void Gfx_AddImageBarrier(
    GfxContext* rc, GfxTextureArg textureHandle, GfxResourceState desiredState, GfxSubresourceRange* subresourceRange)
{
	auto& texture = g_device->m_resources.textures[textureHandle];

	VkImageLayout desiredLayout = convertImageLayout(desiredState);

	VkImageSubresourceRange subresourceRangeVk = {
	    aspectFlagsFromFormat(texture.desc.format), 0, texture.desc.mips, 0, getTextureArrayLayerCount(texture.desc)};

	if (subresourceRange)
	{
		// FIXME: support explicit subresource ranges.
		RUSH_LOG_ERROR("Gfx_AddImageBarrier with subresource range is not implemented");
		return;
	}

	texture.currentLayout =
	    rc->addImageBarrier(texture.image, texture.currentLayout, desiredLayout, &subresourceRangeVk);
}

void Gfx_BeginPass(GfxContext* rc, const GfxPassDesc& desc)
{
	RUSH_ASSERT_MSG(!rc->m_isRenderPassActive, "Gfx_BeginPass inside a render pass");

	rc->m_passLabel = desc.name != nullptr;
	if (rc->m_passLabel)
	{
		rc->beginLabel(desc.name);
	}

	GfxTimingCollector& timing = g_device->m_timing;
	rc->m_passScope = desc.name && desc.timed && timing.scopesEnabled() && rc == g_context;
	if (rc->m_passScope)
	{
		timing.beginScope(GfxContextType::Graphics, desc.name, [rc]() { Gfx_AddFullPipelineBarrier(rc); },
		    [rc]() { return g_device->timingBoundary(rc); });
	}

	rc->m_dirtyState = 0xFFFFFFFF;

	if (!desc.depth.valid() && !desc.color[0].valid())
	{
		RUSH_ASSERT_MSG(!g_device->m_cfg.headless, "Headless mode has no back buffer. Bind explicit render targets.");

		const GfxTexture swapChainTexture = g_device->backBufferTexture();

		if (g_device->m_backBufferAcquired)
		{
			GfxDevice::FrameData* currentFrame = g_device->m_currentFrame;
			if (!currentFrame->presentCompleteSemaphoreWaited)
			{
				rc->addDependency(currentFrame->presentCompleteSemaphore, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
				currentFrame->presentCompleteSemaphoreWaited = true;
			}
		}

		GfxPassDesc backBufferPassDesc = desc;
		backBufferPassDesc.depth       = g_device->m_depthBufferTexture.get();
		backBufferPassDesc.color[0]    = swapChainTexture;

		rc->beginRenderPass(backBufferPassDesc);
	}
	else
	{
		rc->beginRenderPass(desc);
	}
}

void Gfx_EndPass(GfxContext* rc)
{
	rc->endRenderPass();

	if (rc->m_passScope)
	{
		rc->m_passScope = false;
		g_device->m_timing.popScope(GfxContextType::Graphics, g_device->timingBoundary(rc));
	}
	if (rc->m_passLabel)
	{
		rc->m_passLabel = false;
		rc->endLabel();
	}
}

const GfxPassDesc* Gfx_GetCurrentPassDesc(GfxContext* rc)
{
	return rc->m_isRenderPassActive ? &rc->m_currentRenderPassDesc : nullptr;
}



void Gfx_ResolveImage(GfxContext* rc, GfxTextureArg src, GfxTextureArg dst) { rc->resolveImage(src, dst); }

GfxImageCopyInfo Gfx_GetImageCopyInfo(GfxFormat format, Tuple3u size)
{
	const TexelBlock block = texelBlock(format);
	GfxImageCopyInfo info;
	info.bytesPerRow = divUp(size.x, block.side) * block.bytes;
	info.rowCount    = divUp(size.y, block.side);
	return info;
}

GfxImageCopyInfo Gfx_CopyTextureToBuffer(
    GfxContext*           ctx,
    GfxTextureArg         src,
    const GfxImageRegion& srcRegion,
    GfxBufferArg          dst,
    u64                   dstOffset)
{
	RUSH_ASSERT(!ctx->m_isRenderPassActive);

	const TextureVK& srcTex  = g_device->m_resources.textures[src];
	const BufferVK&  dstBuf  = g_device->m_resources.buffers[dst];

	const Tuple3u copySize = regionExtent(srcTex.desc, srcRegion);

	const GfxImageCopyInfo info = Gfx_GetImageCopyInfo(srcTex.desc.format, copySize);

	VkBufferImageCopy region;
	region.bufferOffset      = dstBuf.info.offset + dstOffset;
	region.bufferRowLength   = 0;
	region.bufferImageHeight = 0;
	region.imageSubresource  = VkImageSubresourceLayers{
	    copyAspect(srcTex), srcRegion.mipLevel, srcRegion.arrayLayer, 1};
	region.imageOffset = VkOffset3D{
	    static_cast<s32>(srcRegion.offset.x),
	    static_cast<s32>(srcRegion.offset.y),
	    static_cast<s32>(srcRegion.offset.z)};
	region.imageExtent = VkExtent3D{copySize.x, copySize.y, copySize.z};

	ctx->flushBarriers();

	vkCmdCopyImageToBuffer(
	    ctx->m_commandBuffer, srcTex.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
	    dstBuf.info.buffer, 1, &region);
	++ctx->m_workSerial;

	return info;
}

static bool hasTransferUsage(const GfxTextureDesc& desc, GfxUsageFlags usage, const char* call)
{
	if (!(desc.usage & usage))
	{
		RUSH_LOG_ERROR("%s: texture '%s' has no %s usage", call, desc.debugName ? desc.debugName : "<unnamed>",
		    usage == GfxUsageFlags::TransferDst ? "TransferDst" : "TransferSrc");
		return false;
	}
	return true;
}

static u64 bufferRange(const BufferVK& buffer, u64 offset, u64 size, const char* call)
{
	validateBufferUse(buffer, true);
	const u64 length = buffer.info.range;
	const u64 result = size ? size : (offset < length ? length - offset : 0);
	if (offset > length || result > length - offset || result == 0)
	{
		RUSH_LOG_ERROR("%s: range %llu+%llu outside buffer '%s' of %llu bytes", call, (unsigned long long)offset,
		    (unsigned long long)size, buffer.desc.debugName ? buffer.desc.debugName : "<unnamed>",
		    (unsigned long long)length);
		return 0;
	}
	return result;
}

static void transitionForTransfer(GfxContext* ctx, TextureVK& texture, VkImageLayout layout)
{
	VkImageSubresourceRange range = fullSubresourceRange(texture);
	const bool force = layout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
	texture.currentLayout = ctx->addImageBarrier(texture.image, texture.currentLayout, layout, &range, force);
	ctx->flushBarriers();
}

void Gfx_FillBuffer(GfxContext* ctx, GfxBufferArg h, u64 offset, u64 size, u32 value)
{
	RUSH_ASSERT(!ctx->m_isRenderPassActive);
	const BufferVK& buffer = g_device->m_resources.buffers[h];
	const u64       range  = bufferRange(buffer, offset, size, "Gfx_FillBuffer");
	if (range == 0)
	{
		return;
	}

	RUSH_ASSERT(offset % 4 == 0 && range % 4 == 0);
	ctx->flushBarriers();
	vkCmdFillBuffer(ctx->m_commandBuffer, buffer.info.buffer, buffer.info.offset + offset, range, value);
	++ctx->m_workSerial;
}

void Gfx_CopyBuffer(GfxContext* ctx, GfxBufferArg src, u64 srcOffset, GfxBufferArg dst, u64 dstOffset, u64 size)
{
	RUSH_ASSERT(!ctx->m_isRenderPassActive);
	const BufferVK& srcBuffer = g_device->m_resources.buffers[src];
	const BufferVK& dstBuffer = g_device->m_resources.buffers[dst];
	const u64       range     = bufferRange(srcBuffer, srcOffset, size, "Gfx_CopyBuffer");
	if (range == 0 || bufferRange(dstBuffer, dstOffset, range, "Gfx_CopyBuffer") == 0)
	{
		return;
	}

	if (GfxBuffer(src) == GfxBuffer(dst) && srcOffset < dstOffset + range && dstOffset < srcOffset + range)
	{
		RUSH_LOG_ERROR("Gfx_CopyBuffer: source and destination ranges overlap");
		return;
	}

	VkBufferCopy region = {};
	region.srcOffset    = srcBuffer.info.offset + srcOffset;
	region.dstOffset    = dstBuffer.info.offset + dstOffset;
	region.size         = range;
	ctx->flushBarriers();
	vkCmdCopyBuffer(ctx->m_commandBuffer, srcBuffer.info.buffer, dstBuffer.info.buffer, 1, &region);
	++ctx->m_workSerial;
}

void Gfx_WriteBuffer(GfxContext* ctx, GfxBufferArg h, u64 offset, const void* data, u64 size)
{
	RUSH_ASSERT(!ctx->m_isRenderPassActive);
	const BufferVK& buffer = g_device->m_resources.buffers[h];
	if (!!(buffer.desc.flags & GfxBufferFlags::Transient))
	{
		RUSH_LOG_ERROR("Gfx_WriteBuffer: buffer '%s' is Transient", buffer.desc.debugName ? buffer.desc.debugName : "<unnamed>");
		return;
	}

	if (size == 0 || bufferRange(buffer, offset, size, "Gfx_WriteBuffer") == 0)
	{
		return;
	}

	const MemoryBlockVK staging = g_device->m_transientHostAllocator.alloc(size, 16);
	memcpy(staging.mappedBuffer, data, size_t(size));

	VkBufferCopy region = {};
	region.srcOffset    = staging.offset;
	region.dstOffset    = buffer.info.offset + offset;
	region.size         = size;
	ctx->flushBarriers();
	vkCmdCopyBuffer(ctx->m_commandBuffer, staging.buffer, buffer.info.buffer, 1, &region);
	++ctx->m_workSerial;
}

void Gfx_ClearTexture(GfxContext* ctx, GfxTextureArg h, const GfxClearValue& value)
{
	RUSH_ASSERT(!ctx->m_isRenderPassActive && ctx->m_type != GfxContextType::Transfer);
	TextureVK& texture = g_device->m_resources.textures[h];
	if (!hasTransferUsage(texture.desc, GfxUsageFlags::TransferDst, "Gfx_ClearTexture"))
	{
		return;
	}

	if (isGfxFormatBlockCompressed(texture.desc.format))
	{
		RUSH_LOG_ERROR("Gfx_ClearTexture: compressed formats cannot be cleared");
		return;
	}

	transitionForTransfer(ctx, texture, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
	const VkImageSubresourceRange range = fullSubresourceRange(texture);
	if (texture.aspectFlags & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT))
	{
		const VkClearDepthStencilValue clear = {value.depth, value.stencil};
		vkCmdClearDepthStencilImage(
		    ctx->m_commandBuffer, texture.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &clear, 1, &range);
	}
	else
	{
		VkClearColorValue clear;
		memcpy(clear.uint32, value.color, sizeof(value.color));
		vkCmdClearColorImage(ctx->m_commandBuffer, texture.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &clear, 1, &range);
	}
	++ctx->m_workSerial;
}

void Gfx_CopyTexture(GfxContext* ctx, GfxTextureArg src, const GfxImageRegion& srcRegion, GfxTextureArg dst,
    const GfxImageRegion& dstRegion)
{
	RUSH_ASSERT(!ctx->m_isRenderPassActive);
	if (GfxTexture(src) == GfxTexture(dst))
	{
		RUSH_LOG_ERROR("Gfx_CopyTexture: source and destination are the same texture");
		return;
	}

	TextureVK& srcTexture = g_device->m_resources.textures[src];
	TextureVK& dstTexture = g_device->m_resources.textures[dst];
	if (!hasTransferUsage(srcTexture.desc, GfxUsageFlags::TransferSrc, "Gfx_CopyTexture")
	    || !hasTransferUsage(dstTexture.desc, GfxUsageFlags::TransferDst, "Gfx_CopyTexture"))
	{
		return;
	}

	const Tuple3u size = regionExtent(srcTexture.desc, srcRegion);
	transitionForTransfer(ctx, srcTexture, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
	transitionForTransfer(ctx, dstTexture, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);

	VkImageCopy region    = {};
	region.srcSubresource = {srcTexture.aspectFlags, srcRegion.mipLevel, srcRegion.arrayLayer, 1};
	region.srcOffset      = {s32(srcRegion.offset.x), s32(srcRegion.offset.y), s32(srcRegion.offset.z)};
	region.dstSubresource = {dstTexture.aspectFlags, dstRegion.mipLevel, dstRegion.arrayLayer, 1};
	region.dstOffset      = {s32(dstRegion.offset.x), s32(dstRegion.offset.y), s32(dstRegion.offset.z)};
	region.extent         = {size.x, size.y, size.z};
	vkCmdCopyImage(ctx->m_commandBuffer, srcTexture.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dstTexture.image,
	    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
	++ctx->m_workSerial;
}

void Gfx_UpdateTexture(GfxContext* ctx, GfxTextureArg h, const GfxImageRegion& region, const void* texels, u32 bytesPerRow)
{
	RUSH_ASSERT(!ctx->m_isRenderPassActive);
	TextureVK& texture = g_device->m_resources.textures[h];
	if (!hasTransferUsage(texture.desc, GfxUsageFlags::TransferDst, "Gfx_UpdateTexture"))
	{
		return;
	}

	const Tuple3u    size     = regionExtent(texture.desc, region);
	const TexelBlock block    = texelBlock(texture.desc.format);
	const u32        rowBytes = divUp(size.x, block.side) * block.bytes;
	const u32        rows     = divUp(size.y, block.side) * size.z;
	const u32        srcPitch = bytesPerRow ? bytesPerRow : rowBytes;

	const MemoryBlockVK staging = allocTransferStaging(u64(rowBytes) * rows, block.bytes);
	for (u32 row = 0; row < rows; ++row)
	{
		memcpy(offsetPtr(staging.mappedBuffer, size_t(row) * rowBytes),
		    static_cast<const u8*>(texels) + size_t(row) * srcPitch, rowBytes);
	}

	transitionForTransfer(ctx, texture, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);

	VkBufferImageCopy copy = {};
	copy.bufferOffset      = staging.offset;
	copy.imageSubresource  = {copyAspect(texture), region.mipLevel, region.arrayLayer, 1};
	copy.imageOffset       = {s32(region.offset.x), s32(region.offset.y), s32(region.offset.z)};
	copy.imageExtent       = {size.x, size.y, size.z};
	vkCmdCopyBufferToImage(ctx->m_commandBuffer, staging.buffer, texture.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
	++ctx->m_workSerial;
}

void Gfx_Dispatch(GfxContext* rc, u32 sizeX, u32 sizeY, u32 sizeZ)
{
	Gfx_Dispatch(rc, sizeX, sizeY, sizeZ, nullptr, 0);
}

void Gfx_Dispatch(GfxContext* rc, u32 sizeX, u32 sizeY, u32 sizeZ, const void* pushConstants, u32 pushConstantsSize)
{
	rc->applyState();

	if (pushConstants)
	{
		RUSH_ASSERT(rc->m_pending.computePipeline.valid());
		const ComputePipelineVK& cp = g_device->m_resources.computePipelines[rc->m_pending.computePipeline];
		RUSH_ASSERT(cp.desc.bindings.pushConstantSize == pushConstantsSize);
		vkCmdPushConstants(rc->m_commandBuffer, cp.pipelineLayout,
		    convertStageFlags(cp.bindings.pushConstantStageFlags), 0,
		    pushConstantsSize, pushConstants);
	}

	rc->flushBarriers();

	vkCmdDispatch(rc->m_commandBuffer, sizeX, sizeY, sizeZ);
	++rc->m_workSerial;
}

void Gfx_DispatchIndirect(
    GfxContext* rc, GfxBufferArg argsBuffer, size_t argsBufferOffset, const void* pushConstants, u32 pushConstantsSize)
{
	rc->applyState();

	if (pushConstants)
	{
		RUSH_ASSERT(rc->m_pending.computePipeline.valid());
		const ComputePipelineVK& cp = g_device->m_resources.computePipelines[rc->m_pending.computePipeline];
		RUSH_ASSERT(cp.desc.bindings.pushConstantSize == pushConstantsSize);
		vkCmdPushConstants(rc->m_commandBuffer, cp.pipelineLayout,
		    convertStageFlags(cp.bindings.pushConstantStageFlags), 0,
		    pushConstantsSize, pushConstants);
	}

	const auto& buffer = g_device->m_resources.buffers[argsBuffer];

	rc->flushBarriers();

	// TODO: insert buffer barrier (VK_ACCESS_INDIRECT_COMMAND_READ_BIT)
	vkCmdDispatchIndirect(rc->m_commandBuffer, buffer.info.buffer, buffer.info.offset + argsBufferOffset);
	++rc->m_workSerial;
}

inline u32 computeTriangleCount(GfxPrimitive primitiveType, u32 vertexCount)
{
	switch (primitiveType)
	{
	case GfxPrimitive::TriangleList: return vertexCount / 3;
	case GfxPrimitive::TriangleStrip: return max(vertexCount, 2u) - 2;
	default: return 0; ;
	}
}

void Gfx_Draw(GfxContext* rc, u32 firstVertex, u32 vertexCount)
{
	RUSH_ASSERT(rc->m_isRenderPassActive);
	rc->applyState();

	rc->flushBarriers();

	vkCmdDraw(rc->m_commandBuffer, vertexCount, 1, firstVertex, 0);

	g_device->m_stats.drawCalls++;
	g_device->m_stats.vertices += vertexCount;

	if (rc->m_pending.renderPipeline.valid())
	{
		const RenderPipelineVK& rp = g_device->m_resources.renderPipelines[rc->m_pending.renderPipeline];
		g_device->m_stats.triangles += computeTriangleCount(rp.desc.primitive, vertexCount);
	}
}

static void drawIndexed(GfxContext* rc, u32 indexCount, u32 firstIndex, u32 baseVertex, u32 vertexCount,
    u32 instanceCount, u32 instanceOffset, const void* pushConstants, u32 pushConstantsSize)
{
	RUSH_ASSERT(rc->m_isRenderPassActive);
	rc->applyState();

	if (pushConstants)
	{
		RUSH_ASSERT(rc->m_pending.renderPipeline.valid());
		const RenderPipelineVK& rp = g_device->m_resources.renderPipelines[rc->m_pending.renderPipeline];
		RUSH_ASSERT(rp.desc.bindings.pushConstantSize == pushConstantsSize);
		vkCmdPushConstants(rc->m_commandBuffer, rp.pipelineLayout,
		    convertStageFlags(rp.bindings.pushConstantStageFlags), 0,
		    pushConstantsSize, pushConstants);
	}

	rc->flushBarriers();

	vkCmdDrawIndexed(rc->m_commandBuffer, indexCount, instanceCount, firstIndex, baseVertex, instanceOffset);

	g_device->m_stats.drawCalls++;
	g_device->m_stats.vertices += indexCount * instanceCount;

	if (rc->m_pending.renderPipeline.valid())
	{
		const RenderPipelineVK& rp = g_device->m_resources.renderPipelines[rc->m_pending.renderPipeline];
		g_device->m_stats.triangles += computeTriangleCount(rp.desc.primitive, indexCount) * instanceCount;
	}
}

void Gfx_DrawIndexed(GfxContext* rc, u32 indexCount, u32 firstIndex, u32 baseVertex, u32 vertexCount,
    const void* pushConstants, u32 pushConstantsSize)
{
	drawIndexed(rc, indexCount, firstIndex, baseVertex, vertexCount, 1, 0, pushConstants, pushConstantsSize);
}

void Gfx_DrawIndexed(GfxContext* rc, u32 indexCount, u32 firstIndex, u32 baseVertex, u32 vertexCount)
{
	drawIndexed(rc, indexCount, firstIndex, baseVertex, vertexCount, 1, 0, nullptr, 0);
}

void Gfx_DrawIndexedInstanced(GfxContext* rc, u32 indexCount, u32 firstIndex, u32 baseVertex, u32 vertexCount,
    u32 instanceCount, u32 instanceOffset)
{
	drawIndexed(rc, indexCount, firstIndex, baseVertex, vertexCount, instanceCount, instanceOffset, nullptr, 0);
}

void Gfx_DrawIndexedIndirect(GfxContext* rc, GfxBufferArg argsBuffer, size_t argsBufferOffset, u32 drawCount)
{
	RUSH_ASSERT(rc->m_isRenderPassActive);
	rc->applyState();

	const auto& buffer = g_device->m_resources.buffers[argsBuffer];

	rc->flushBarriers();

	// TODO: insert buffer barrier (VK_ACCESS_INDIRECT_COMMAND_READ_BIT)
	vkCmdDrawIndexedIndirect(
	    rc->m_commandBuffer, buffer.info.buffer, buffer.info.offset + argsBufferOffset, drawCount, buffer.desc.stride);

	g_device->m_stats.drawCalls++;
}

void Gfx_DrawMesh(GfxContext* rc, u32 taskCount, u32 firstTask, const void* pushConstants, u32 pushConstantsSize)
{
	RUSH_ASSERT(rc->m_isRenderPassActive);

	rc->applyState();
	rc->flushBarriers();

	if (pushConstants)
	{
		RUSH_ASSERT(rc->m_pending.renderPipeline.valid());
		const RenderPipelineVK& rp = g_device->m_resources.renderPipelines[rc->m_pending.renderPipeline];
		RUSH_ASSERT(rp.desc.bindings.pushConstantSize == pushConstantsSize);
		vkCmdPushConstants(rc->m_commandBuffer, rp.pipelineLayout,
		    convertStageFlags(rp.bindings.pushConstantStageFlags), 0,
		    pushConstantsSize, pushConstants);
	}

	vkCmdDrawMeshTasksNV(rc->m_commandBuffer, taskCount, firstTask);

	g_device->m_stats.drawCalls++;
}

void Gfx_PushMarker(GfxContext* rc, const char* marker) { rc->beginLabel(marker); }

void Gfx_PopMarker(GfxContext* rc) { rc->endLabel(); }

void Gfx_BeginScope(GfxContext* rc, const char* name)
{
	RUSH_ASSERT_MSG(!rc->m_isRenderPassActive, "Gfx_BeginScope inside a render pass");

	if (g_device->scopesTimed(rc))
	{
		g_device->m_timing.beginScope(rc->m_type, name, [rc]() { Gfx_AddFullPipelineBarrier(rc); },
		    [rc]() { return g_device->timingBoundary(rc); });
	}

	rc->beginLabel(name);
}

void Gfx_EndScope(GfxContext* rc)
{
	RUSH_ASSERT_MSG(!rc->m_isRenderPassActive, "Gfx_EndScope inside a render pass");

	rc->endLabel();

	if (g_device->scopesTimed(rc))
	{
		g_device->m_timing.popScope(rc->m_type, g_device->timingBoundary(rc));
	}
}

void Gfx_Retain(GfxDevice* dev) { dev->addReference(); }

void Gfx_Retain(GfxContext* rc) { rc->addReference(); }

#define RUSH_GFX_RETAIN_IMPL(descType, handleType, memberName) \
	void Gfx_Retain(handleType h)                                                                                       \
	{                                                                                                                  \
		GfxRefCount& r = g_device->m_resources.memberName[h];                                                          \
		RUSH_ASSERT_MSG(r.m_refs != 0, "Gfx_Retain on a destroyed resource");                                          \
		r.addReference();                                                                                              \
	}
RUSH_GFX_RESOURCE_LIST(RUSH_GFX_RETAIN_IMPL)
#undef RUSH_GFX_RETAIN_IMPL

#define RUSH_GFX_RELEASE_IMPL(descType, handleType, memberName) \
	void Gfx_Release(handleType h) { releaseResource(g_device->m_resources.memberName, h); }
RUSH_GFX_RESOURCE_LIST(RUSH_GFX_RELEASE_IMPL)
#undef RUSH_GFX_RELEASE_IMPL

void ShaderVK::destroy()
{
	RUSH_ASSERT(m_refs == 0);
	// TODO: queue-up destruction
	vkDestroyShaderModule(g_vulkanDevice, module, g_allocationCallbacks);
}

void BufferVK::destroy()
{
	RUSH_ASSERT(m_refs == 0);

	if (info.buffer && ownsBuffer)
	{
		enqueueDestroy(info.buffer);
		info.buffer = VK_NULL_HANDLE;
	}

	if (allocation.memory)
	{
		enqueueDestroy(allocation);
		allocation = {};
	}

	if (bufferView)
	{
		enqueueDestroy(bufferView);
		bufferView = VK_NULL_HANDLE;
	}
}

const GfxCapability& Gfx_GetCapability() { return g_device->m_caps; }


void DestructionQueueVK::flush(GfxDevice* device)
{
	struct DestructionDispatcher
	{
		GfxDevice* device;
		VkDevice   vulkanDevice;
		DestructionDispatcher(GfxDevice* in_device) : device(in_device), vulkanDevice(in_device->m_vulkanDevice) 
		{
			RUSH_ASSERT(device != nullptr);
			RUSH_ASSERT(vulkanDevice != VK_NULL_HANDLE);
		}

		// Vulkan objects
		void operator()(VkPipeline x) { vkDestroyPipeline(vulkanDevice, x, g_allocationCallbacks); };
		void operator()(VkPipelineLayout x) { vkDestroyPipelineLayout(vulkanDevice, x, g_allocationCallbacks); };
		void operator()(VkSampler x) { vkDestroySampler(vulkanDevice, x, g_allocationCallbacks); };
		void operator()(VkDeviceMemory x) { vkFreeMemory(vulkanDevice, x, g_allocationCallbacks); };
		void operator()(VkBuffer x) { vkDestroyBuffer(vulkanDevice, x, g_allocationCallbacks); };
		void operator()(VkImage x) { vkDestroyImage(vulkanDevice, x, g_allocationCallbacks); };
		void operator()(VkImageView x) { vkDestroyImageView(vulkanDevice, x, g_allocationCallbacks); };
		void operator()(VkBufferView x) { vkDestroyBufferView(vulkanDevice, x, g_allocationCallbacks); };
		void operator()(VkSemaphore x) { vkDestroySemaphore(vulkanDevice, x, g_allocationCallbacks); };
		void operator()(VkAccelerationStructureKHR x)
		{
			vkDestroyAccelerationStructureKHR(vulkanDevice, x, g_allocationCallbacks);
		};
		void operator()(VkQueryPool x) { vkDestroyQueryPool(vulkanDevice, x, g_allocationCallbacks); };

		// Custom objects
		void operator()(GfxContext* x) { device->m_freeContexts[u32(x->m_type)].push_back(x); };
		void operator()(DescriptorPoolVK* x) { delete x; };
		void operator()(const DeviceAllocationVK& x) { device->m_deviceMemory.free(x); };
		void operator()(TransientMemoryBlockVK& x)
		{
			x.offset = 0;
			x.allocator->addBlock(x);
		};
	} dispatcher(device);

	for (DestructionQueueVK::Item& item : items)
	{
		std::visit(dispatcher, item);
	}
	items.clear();
}

const char* toString(VkResult value)
{
	switch (value)
	{
	default: return "UNKNOWN";
	case VK_SUCCESS: return "VK_SUCCESS";
	case VK_NOT_READY: return "VK_NOT_READY";
	case VK_TIMEOUT: return "VK_TIMEOUT";
	case VK_EVENT_SET: return "VK_EVENT_SET";
	case VK_EVENT_RESET: return "VK_EVENT_RESET";
	case VK_INCOMPLETE: return "VK_INCOMPLETE";
	case VK_ERROR_OUT_OF_HOST_MEMORY: return "VK_ERROR_OUT_OF_HOST_MEMORY";
	case VK_ERROR_OUT_OF_DEVICE_MEMORY: return "VK_ERROR_OUT_OF_DEVICE_MEMORY";
	case VK_ERROR_INITIALIZATION_FAILED: return "VK_ERROR_INITIALIZATION_FAILED";
	case VK_ERROR_DEVICE_LOST: return "VK_ERROR_DEVICE_LOST";
	case VK_ERROR_MEMORY_MAP_FAILED: return "VK_ERROR_MEMORY_MAP_FAILED";
	case VK_ERROR_LAYER_NOT_PRESENT: return "VK_ERROR_LAYER_NOT_PRESENT";
	case VK_ERROR_EXTENSION_NOT_PRESENT: return "VK_ERROR_EXTENSION_NOT_PRESENT";
	case VK_ERROR_FEATURE_NOT_PRESENT: return "VK_ERROR_FEATURE_NOT_PRESENT";
	case VK_ERROR_INCOMPATIBLE_DRIVER: return "VK_ERROR_INCOMPATIBLE_DRIVER";
	case VK_ERROR_TOO_MANY_OBJECTS: return "VK_ERROR_TOO_MANY_OBJECTS";
	case VK_ERROR_FORMAT_NOT_SUPPORTED: return "VK_ERROR_FORMAT_NOT_SUPPORTED";
	case VK_ERROR_FRAGMENTED_POOL: return "VK_ERROR_FRAGMENTED_POOL";
	case VK_ERROR_OUT_OF_POOL_MEMORY: return "VK_ERROR_OUT_OF_POOL_MEMORY";
	case VK_ERROR_INVALID_EXTERNAL_HANDLE: return "VK_ERROR_INVALID_EXTERNAL_HANDLE";
	case VK_ERROR_SURFACE_LOST_KHR: return "VK_ERROR_SURFACE_LOST_KHR";
	case VK_ERROR_NATIVE_WINDOW_IN_USE_KHR: return "VK_ERROR_NATIVE_WINDOW_IN_USE_KHR";
	case VK_SUBOPTIMAL_KHR: return "VK_SUBOPTIMAL_KHR";
	case VK_ERROR_OUT_OF_DATE_KHR: return "VK_ERROR_OUT_OF_DATE_KHR";
	case VK_ERROR_INCOMPATIBLE_DISPLAY_KHR: return "VK_ERROR_INCOMPATIBLE_DISPLAY_KHR";
	case VK_ERROR_VALIDATION_FAILED_EXT: return "VK_ERROR_VALIDATION_FAILED_EXT";
	case VK_ERROR_INVALID_SHADER_NV: return "VK_ERROR_INVALID_SHADER_NV";
	case VK_ERROR_FRAGMENTATION_EXT: return "VK_ERROR_FRAGMENTATION_EXT";
	case VK_ERROR_NOT_PERMITTED_EXT: return "VK_ERROR_NOT_PERMITTED_EXT";
	}
}

DescriptorPoolVK::DescriptorPoolVK(VkDevice vulkanDevice, const DescriptorsPerSetDesc& desc, u32 maxSets)
: m_vulkanDevice(vulkanDevice)
{
	VkDescriptorPoolCreateInfo descriptorPoolCreateInfo = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
	descriptorPoolCreateInfo.maxSets                    = maxSets;

	StaticArray<VkDescriptorPoolSize, 16> poolSizes;

	if (desc.staticUniformBuffers)
		poolSizes.pushBack({VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, desc.staticUniformBuffers * maxSets});
	if (desc.dynamicUniformBuffers)
		poolSizes.pushBack({VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, desc.dynamicUniformBuffers * maxSets});
	if (desc.samplers)
		poolSizes.pushBack({VK_DESCRIPTOR_TYPE_SAMPLER, desc.samplers * maxSets});
	if (desc.sampledImages)
		poolSizes.pushBack({VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, desc.sampledImages * maxSets});
	if (desc.storageImages)
		poolSizes.pushBack({VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, desc.storageImages * maxSets});
	if (desc.storageBuffers)
		poolSizes.pushBack({VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, desc.storageBuffers * maxSets});
	if (desc.storageTexelBuffers)
		poolSizes.pushBack({VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER, desc.storageTexelBuffers * maxSets});
	if (desc.accelerationStructures)
		poolSizes.pushBack({VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, desc.accelerationStructures * maxSets});

	descriptorPoolCreateInfo.poolSizeCount = u32(poolSizes.currentSize);
	descriptorPoolCreateInfo.pPoolSizes    = poolSizes.data;

	V(vkCreateDescriptorPool(vulkanDevice, &descriptorPoolCreateInfo, g_allocationCallbacks, &m_descriptorPool));
}

DescriptorPoolVK::DescriptorPoolVK(DescriptorPoolVK&& other) noexcept
: m_vulkanDevice(other.m_vulkanDevice), m_descriptorPool(other.m_descriptorPool)
{
	other.m_descriptorPool = VK_NULL_HANDLE;
}

DescriptorPoolVK::~DescriptorPoolVK()
{
	if (m_vulkanDevice != VK_NULL_HANDLE && m_descriptorPool != VK_NULL_HANDLE)
	{
		vkDestroyDescriptorPool(m_vulkanDevice, m_descriptorPool, g_allocationCallbacks);
	}
}

void DescriptorPoolVK::reset() { V(vkResetDescriptorPool(m_vulkanDevice, m_descriptorPool, 0)); }

// ray tracing

GfxOwn<GfxRayTracingPipeline> Gfx_CreateRayTracingPipeline(const GfxRayTracingPipelineDesc& desc)
{
	RayTracingPipelineVK result;

	result.maxRecursionDepth = desc.maxRecursionDepth;
	result.bindings          = desc.bindings;

	const GfxDescriptorSetDesc& descSet = desc.bindings.descriptorSets[0];
	// FIXME: support binding multiple acceleration structures.
	RUSH_ASSERT_MSG(
		descSet.accelerationStructures <= 1, "Binding multiple acceleration structures is not implemented");

	// shader modules

	RUSH_ASSERT_MSG(!desc.rayGen.empty(), "Ray generation shader must always be provided");

	result.rayGen     = createShaderModule(g_vulkanDevice, desc.rayGen);
	result.miss       = createShaderModule(g_vulkanDevice, desc.miss);
	result.closestHit = createShaderModule(g_vulkanDevice, desc.closestHit);
	result.anyHit     = createShaderModule(g_vulkanDevice, desc.anyHit);

	// set layouts

	const u32 resourceStageFlags = convertStageFlags(GfxStageFlags::RayTracing);
	result.setLayouts            = g_device->createDescriptorSetLayouts(desc.bindings, resourceStageFlags);
	result.defaultSetTemplate    = g_device->getDefaultSetTemplate(result.setLayouts[0], desc.bindings.descriptorSets[0]);

	// pipeline layout

	VkPipelineLayoutCreateInfo pipelineLayoutCreateInfo = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
	pipelineLayoutCreateInfo.setLayoutCount             = u32(result.setLayouts.size());
	pipelineLayoutCreateInfo.pSetLayouts                = result.setLayouts.data;

	V(vkCreatePipelineLayout(g_vulkanDevice, &pipelineLayoutCreateInfo, nullptr, &result.pipelineLayout));

	// ray tracing pipeline

	const u32 shaderGroupBaseAlignment = g_device->m_rayTracingPipelineProps.shaderGroupBaseAlignment;

	const u32            handleSize = g_device->m_rayTracingPipelineProps.shaderGroupHandleSize;
	static constexpr u32 MaxShaders = 4; // raygen + miss + chs + ahs
	StaticArray<VkPipelineShaderStageCreateInfo, MaxShaders>     shaderStages;
	StaticArray<VkRayTracingShaderGroupCreateInfoKHR, MaxShaders> shaderGroups;

	u32 raygenGroupIndex = 0;
	u32 missGroupIndex = 0;
	u32 hitGroupIndex = 0;

	u32 sbtBufferSize = 0;

	if (result.rayGen != VK_NULL_HANDLE)
	{
		result.rayGenOffset = sbtBufferSize;

		VkRayTracingShaderGroupCreateInfoKHR group = {VK_STRUCTURE_TYPE_RAY_TRACING_SHADER_GROUP_CREATE_INFO_KHR};
		group.type                                = VK_RAY_TRACING_SHADER_GROUP_TYPE_GENERAL_KHR;

		group.generalShader      = u32(shaderStages.size());
		group.closestHitShader   = VK_SHADER_UNUSED_KHR;
		group.anyHitShader       = VK_SHADER_UNUSED_KHR;
		group.intersectionShader = VK_SHADER_UNUSED_KHR;

		raygenGroupIndex = (u32)shaderGroups.size();
		shaderGroups.pushBack(group);

		VkPipelineShaderStageCreateInfo stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
		stage.stage                           = VK_SHADER_STAGE_RAYGEN_BIT_KHR;
		stage.module                          = result.rayGen;
		stage.pName                           = "main";

		shaderStages.pushBack(stage);

		const u32 raygenShaderCount = 1;
		sbtBufferSize = alignCeilingPow2(sbtBufferSize + handleSize * raygenShaderCount, shaderGroupBaseAlignment);
	}

	if (result.miss != VK_NULL_HANDLE)
	{
		result.missOffset = sbtBufferSize;

		VkRayTracingShaderGroupCreateInfoKHR group = {VK_STRUCTURE_TYPE_RAY_TRACING_SHADER_GROUP_CREATE_INFO_KHR};
		group.type                                = VK_RAY_TRACING_SHADER_GROUP_TYPE_GENERAL_KHR;

		group.generalShader      = u32(shaderStages.size());
		group.closestHitShader   = VK_SHADER_UNUSED_KHR;
		group.anyHitShader       = VK_SHADER_UNUSED_KHR;
		group.intersectionShader = VK_SHADER_UNUSED_KHR;

		missGroupIndex = (u32)shaderGroups.size();
		shaderGroups.pushBack(group);

		VkPipelineShaderStageCreateInfo stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
		stage.stage                           = VK_SHADER_STAGE_MISS_BIT_KHR;
		stage.module                          = result.miss;
		stage.pName                           = "main";

		shaderStages.pushBack(stage);

		const u32 missShaderCount = 1;
		sbtBufferSize = alignCeilingPow2(sbtBufferSize + handleSize * missShaderCount, shaderGroupBaseAlignment);
	}

	const bool hasHitGroup = result.closestHit != VK_NULL_HANDLE || result.anyHit != VK_NULL_HANDLE;
	if (hasHitGroup)
	{
		result.hitGroupOffset = sbtBufferSize;

		VkRayTracingShaderGroupCreateInfoKHR group = {VK_STRUCTURE_TYPE_RAY_TRACING_SHADER_GROUP_CREATE_INFO_KHR};
		group.type                                = VK_RAY_TRACING_SHADER_GROUP_TYPE_TRIANGLES_HIT_GROUP_KHR;

		group.generalShader      = VK_SHADER_UNUSED_KHR;
		group.closestHitShader   = VK_SHADER_UNUSED_KHR;
		group.anyHitShader       = VK_SHADER_UNUSED_KHR;
		group.intersectionShader = VK_SHADER_UNUSED_KHR;

		if (result.closestHit != VK_NULL_HANDLE)
		{
			group.closestHitShader = u32(shaderStages.size());

			VkPipelineShaderStageCreateInfo stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
			stage.stage                           = VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR;
			stage.module                          = result.closestHit;
			stage.pName                           = "main";
			shaderStages.pushBack(stage);
		}

		if (result.anyHit != VK_NULL_HANDLE)
		{
			group.anyHitShader = u32(shaderStages.size());

			VkPipelineShaderStageCreateInfo stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
			stage.stage                           = VK_SHADER_STAGE_ANY_HIT_BIT_KHR;
			stage.module                          = result.anyHit;
			stage.pName                           = "main";
			shaderStages.pushBack(stage);
		}

		hitGroupIndex = (u32)shaderGroups.size();
		shaderGroups.pushBack(group);

		const u32 hitShaderCount = 1;
		sbtBufferSize = alignCeilingPow2(sbtBufferSize + handleSize * hitShaderCount, shaderGroupBaseAlignment);
	}

	VkRayTracingPipelineCreateInfoKHR createInfo = {VK_STRUCTURE_TYPE_RAY_TRACING_PIPELINE_CREATE_INFO_KHR};

	createInfo.stageCount = u32(shaderStages.size());
	createInfo.pStages    = shaderStages.data;

	createInfo.groupCount = u32(shaderGroups.size());
	createInfo.pGroups    = shaderGroups.data;

	createInfo.maxPipelineRayRecursionDepth = desc.maxRecursionDepth;

	createInfo.layout = result.pipelineLayout;

	V(vkCreateRayTracingPipelinesKHR(
		g_vulkanDevice,
		VK_NULL_HANDLE, // deferredOperation
		g_device->m_pipelineCache,
		1, &createInfo, // createInfoCount, pCreateInfos
		g_allocationCallbacks,
		&result.pipeline));

	result.shaderHandles.resize(sbtBufferSize);

	if (result.rayGen != VK_NULL_HANDLE)
	{
		V(vkGetRayTracingShaderGroupHandlesKHR(g_vulkanDevice, result.pipeline, raygenGroupIndex, 1, handleSize,
		    result.shaderHandles.data() + result.rayGenOffset));
	}

	if (result.miss != VK_NULL_HANDLE)
	{
		V(vkGetRayTracingShaderGroupHandlesKHR(g_vulkanDevice, result.pipeline, missGroupIndex, 1, handleSize,
		    result.shaderHandles.data() + result.missOffset));
	}

	if (hasHitGroup)
	{
		V(vkGetRayTracingShaderGroupHandlesKHR(g_vulkanDevice, result.pipeline, hitGroupIndex, 1, handleSize,
		    result.shaderHandles.data() + result.hitGroupOffset));
	}

	return retainResource(g_device->m_resources.rayTracingPipelines, result);
}

const u8* Gfx_GetRayTracingShaderHandle(GfxRayTracingPipelineArg h, GfxRayTracingShaderType type, u32 index)
{
	const RayTracingPipelineVK& pipeline = g_device->m_resources.rayTracingPipelines[h];
	const u32 stride = Gfx_GetCapability().rtShaderHandleSize;
	switch (type)
	{
	case GfxRayTracingShaderType::RayGen: return &pipeline.shaderHandles[pipeline.rayGenOffset + index * stride];
	case GfxRayTracingShaderType::Miss: return &pipeline.shaderHandles[pipeline.missOffset + index * stride];
	case GfxRayTracingShaderType::HitGroup: return &pipeline.shaderHandles[pipeline.hitGroupOffset + index * stride];
	default: RUSH_LOG_ERROR("Unexpected shader type"); return nullptr;
	}
}

static VkAccelerationStructureBuildSizesInfoKHR getBuildSizeInfo(
	VkAccelerationStructureBuildTypeKHR buildType,
	const VkAccelerationStructureBuildGeometryInfoKHR* buildInfo,
	u32* maxPrimitives)
{
	VkAccelerationStructureBuildSizesInfoKHR sizeInfo = { VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR };
	vkGetAccelerationStructureBuildSizesKHR(g_vulkanDevice, buildType, buildInfo, maxPrimitives, &sizeInfo);
	return sizeInfo;
}

GfxOwn<GfxAccelerationStructure> Gfx_CreateAccelerationStructure(const GfxAccelerationStructureDesc& desc)
{
	AccelerationStructureVK result;
	result.type = desc.type;

	if (desc.type == GfxAccelerationStructureType::BottomLevel)
	{
		result.buildInfo.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;

		result.nativeGeometries.resize(desc.geometryCount);
		result.rangeInfos.resize(desc.geometryCount);
		result.primitiveCounts.resize(desc.geometryCount);

		for (u32 i = 0; i < desc.geometryCount; ++i)
		{
			const GfxRayTracingGeometryDesc& geometryDesc = desc.geometries[i];

			const BufferVK& vertexBufferVK = g_device->m_resources.buffers[geometryDesc.vertexBuffer];
			const BufferVK& indexBufferVK  = g_device->m_resources.buffers[geometryDesc.indexBuffer];

			RUSH_ASSERT(geometryDesc.type == GfxRayTracingGeometryType::Triangles);
			RUSH_ASSERT(
			    geometryDesc.indexFormat == GfxFormat_R32_Uint || geometryDesc.indexFormat == GfxFormat_R16_Uint);

			VkAccelerationStructureGeometryKHR& geometry = result.nativeGeometries[i];
			geometry = { VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR };

			geometry.geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
			geometry.flags        = geometryDesc.isOpaque ? VK_GEOMETRY_OPAQUE_BIT_KHR : 0;

			VkAccelerationStructureGeometryTrianglesDataKHR triangles = { VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR };
			triangles.vertexData.deviceAddress = vertexBufferVK.deviceAddress + geometryDesc.vertexBufferOffset;
			triangles.vertexStride = geometryDesc.vertexStride;
			triangles.vertexFormat = Gfx_vkConvertFormat(geometryDesc.vertexFormat);
			triangles.maxVertex = geometryDesc.vertexCount - 1;

			triangles.indexData.deviceAddress = indexBufferVK.deviceAddress + geometryDesc.indexBufferOffset;
			triangles.indexType =
			    geometryDesc.indexFormat == GfxFormat_R32_Uint ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16;

			if (geometryDesc.transformBuffer.valid())
			{
				const BufferVK& transformBufferVK = g_device->m_resources.buffers[geometryDesc.transformBuffer];
				triangles.transformData.deviceAddress = transformBufferVK.deviceAddress + geometryDesc.transformBufferOffset;
			}
			else
			{
				triangles.transformData.deviceAddress = 0;
			}

			geometry.geometry.triangles = triangles;

			VkAccelerationStructureBuildRangeInfoKHR rangeInfo = {};
			rangeInfo.primitiveCount = geometryDesc.indexCount / 3;
			rangeInfo.primitiveOffset = 0;
			rangeInfo.firstVertex = 0;
			rangeInfo.transformOffset = 0;

			result.rangeInfos[i] = rangeInfo;

			result.primitiveCounts[i] = rangeInfo.primitiveCount;
		}

		RUSH_ASSERT(desc.geometryCount == result.nativeGeometries.size());
		RUSH_ASSERT(desc.geometryCount == result.rangeInfos.size());
	}
	else if (desc.type == GfxAccelerationStructureType::TopLevel)
	{
		result.buildInfo.type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;

		VkAccelerationStructureGeometryInstancesDataKHR instances = { VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR };
		instances.arrayOfPointers    = VK_FALSE;
		instances.data.deviceAddress = 0; // will be filled later

		VkAccelerationStructureGeometryKHR geometry = { VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR };
		geometry.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
		geometry.geometry.instances = instances;
		result.nativeGeometries.push_back(geometry);

		VkAccelerationStructureBuildRangeInfoKHR rangeInfo = {};
		rangeInfo.primitiveCount = desc.instanceCount;
		result.rangeInfos.push(rangeInfo);

		result.primitiveCounts.push(rangeInfo.primitiveCount);
	}
	else
	{
		RUSH_LOG_ERROR("Unexpected acceleration structure type");
	}

	result.instanceCount = desc.instanceCount;

	result.buildInfo.geometryCount = u32(result.nativeGeometries.size());
	result.buildInfo.pGeometries   = result.nativeGeometries.data();

	result.buildInfo.flags         = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
	result.buildInfo.mode          = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;

	result.buildSize = getBuildSizeInfo(VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &result.buildInfo, result.primitiveCounts.data());

	GfxBufferDesc bufferDesc(GfxBufferFlags::RayTracing, (u32)result.buildSize.accelerationStructureSize, 1);
	result.buffer = createBuffer(bufferDesc, nullptr);

	result.createInfo.buffer = result.buffer.info.buffer;
	result.createInfo.offset = result.buffer.info.offset;
	result.createInfo.size   = result.buffer.info.range;

	result.createInfo.type = result.buildInfo.type;

	V(vkCreateAccelerationStructureKHR(g_vulkanDevice, &result.createInfo, g_allocationCallbacks, &result.native));

	VkAccelerationStructureDeviceAddressInfoKHR deviceAddressInfo = { VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR };
	deviceAddressInfo.accelerationStructure = result.native;
	result.deviceAddress = vkGetAccelerationStructureDeviceAddressKHR(g_vulkanDevice, &deviceAddressInfo);

	return retainResource(g_device->m_resources.accelerationStructures, result);
}

u64 Gfx_GetAccelerationStructureHandle(GfxAccelerationStructureArg h) 
{
	AccelerationStructureVK& accel = g_device->m_resources.accelerationStructures[h];
	return accel.deviceAddress;
}

void Gfx_BuildAccelerationStructure(GfxContext* ctx, GfxAccelerationStructureArg h, GfxBufferArg instanceBuffer)
{
	// TODO: batch acceleration structure builds / updates

	AccelerationStructureVK& accel = g_device->m_resources.accelerationStructures[h];

	VkAccelerationStructureBuildGeometryInfoKHR buildInfo = accel.buildInfo;

	RUSH_ASSERT(accel.native != VK_NULL_HANDLE);

	VkDescriptorBufferInfo instanceBufferInfo = {};

	if (accel.type == GfxAccelerationStructureType::TopLevel && instanceBuffer.valid())
	{
		instanceBufferInfo = g_device->m_resources.buffers[instanceBuffer].info;
	}

	if (accel.type == GfxAccelerationStructureType::TopLevel)
	{
		RUSH_ASSERT(accel.nativeGeometries.size() == 1);

		BufferVK& instanceBufferVK = g_device->m_resources.buffers[instanceBuffer];

		VkAccelerationStructureGeometryInstancesDataKHR& instances = accel.nativeGeometries[0].geometry.instances;
		instances.arrayOfPointers = VK_FALSE;
		instances.data.deviceAddress = instanceBufferVK.deviceAddress;
	}

	buildInfo.srcAccelerationStructure = VK_NULL_HANDLE;
	buildInfo.dstAccelerationStructure = accel.native;

	const u32          scratchAlignment = 256; // TODO: what should the alignment be?
	MemoryAllocatorVK& scratchAllocator = g_device->m_transientLocalAllocator;
	MemoryBlockVK      scratchBlock     = scratchAllocator.alloc(accel.buildSize.buildScratchSize, scratchAlignment);

	buildInfo.scratchData.deviceAddress = scratchBlock.deviceAddress;

	RUSH_ASSERT(!accel.rangeInfos.empty());
	const VkAccelerationStructureBuildRangeInfoKHR* rangeInfos[1] = { accel.rangeInfos.data() };

	vkCmdBuildAccelerationStructuresKHR(ctx->m_commandBuffer, 1, &buildInfo, rangeInfos);
	++ctx->m_workSerial;
}


void RayTracingPipelineVK::destroy() 
{
	systemSbt.destroy();

	if (rayGen != VK_NULL_HANDLE)
	{
		vkDestroyShaderModule(g_vulkanDevice, rayGen, g_allocationCallbacks);
		rayGen = VK_NULL_HANDLE;
	}

	if (closestHit != VK_NULL_HANDLE)
	{
		vkDestroyShaderModule(g_vulkanDevice, closestHit, g_allocationCallbacks);
		closestHit = VK_NULL_HANDLE;
	}

	if (anyHit != VK_NULL_HANDLE)
	{
		vkDestroyShaderModule(g_vulkanDevice, anyHit, g_allocationCallbacks);
		anyHit = VK_NULL_HANDLE;
	}

	if (miss != VK_NULL_HANDLE)
	{
		vkDestroyShaderModule(g_vulkanDevice, miss, g_allocationCallbacks);
		miss = VK_NULL_HANDLE;
	}

	enqueueDestroy(pipeline);

	vkDestroyPipelineLayout(g_vulkanDevice, pipelineLayout, g_allocationCallbacks);
}

void Gfx_SetAccelerationStructure(GfxContext* ctx, u32 idx, GfxAccelerationStructureArg h)
{
	RUSH_ASSERT_MSG(idx == 0, "Only one acceleration structure is supported in the default descriptor set");
	const u32 id = getUniqueId<AccelerationStructureVK, GfxAccelerationStructure>(g_device->m_resources.accelerationStructures, h);
	if (ctx->m_pending.accelerationStructureId != id)
	{
		ctx->m_pending.accelerationStructure = h;
		ctx->m_pending.accelerationStructureId = id;
		ctx->m_dirtyState |= GfxContext::DirtyStateFlag_AccelerationStructure;
	}
}

void Gfx_TraceRays(GfxContext* ctx, GfxRayTracingPipelineArg pipelineHandle,
    GfxBufferArg hitGroups, u32 width, u32 height, u32 depth)
{
	const u32 id = getUniqueId<RayTracingPipelineVK, GfxRayTracingPipeline>(g_device->m_resources.rayTracingPipelines, pipelineHandle);
	if (ctx->m_pending.pipelineId != id)
	{
		ctx->m_pending.pipelineId = id;
		ctx->m_pending.renderPipeline = {};
		ctx->m_pending.computePipeline = {};
		ctx->m_pending.rayTracingPipeline = pipelineHandle;
		ctx->m_dirtyState |= GfxContext::DirtyStateFlag_Pipeline;
	}

	ctx->applyState();

	ctx->flushBarriers();

	// TODO: get offsets from pipeline metadata

	//const u32 sbtRaygenOffset = 0 * g_device->m_rayTracingProps.shaderGroupHandleSize;
	//const u32 sbtMissOffset   = 1 * g_device->m_rayTracingProps.shaderGroupHandleSize;
	const u32 sbtMissStride   = 0; // only single shader is supported

	RayTracingPipelineVK& pipeline = g_device->m_resources.rayTracingPipelines[pipelineHandle];
	if (!pipeline.systemSbt.info.buffer)
	{
		const GfxBufferDesc bufferDesc(GfxBufferFlags::RayTracing, u32(pipeline.shaderHandles.size()), 1);
		pipeline.systemSbt = createBuffer(bufferDesc, pipeline.shaderHandles.data());
	}
	RUSH_ASSERT(pipeline.systemSbt.deviceAddress);

	BufferVK& sbtBuffer = pipeline.systemSbt;
	BufferVK& hitGroupBuffer = g_device->m_resources.buffers[hitGroups];

	const u64 sbtDeviceAddressBase = sbtBuffer.deviceAddress + sbtBuffer.info.offset;
	const u64 shaderGroupHandleSize = g_device->m_rayTracingPipelineProps.shaderGroupHandleSize;

	// Disable hit group indexing if SBT contains just one entry
	const u32 hitGroupStride = hitGroupBuffer.desc.count == 1 ? 0 : hitGroupBuffer.desc.stride;

	VkStridedDeviceAddressRegionKHR sbtRayGen = {};
	sbtRayGen.deviceAddress = sbtDeviceAddressBase + pipeline.rayGenOffset;
	sbtRayGen.stride = shaderGroupHandleSize;
	sbtRayGen.size = shaderGroupHandleSize; // just one shader handle

	VkStridedDeviceAddressRegionKHR sbtMiss = {};
	sbtMiss.deviceAddress = sbtDeviceAddressBase + pipeline.missOffset;
	sbtMiss.stride = sbtMissStride;
	sbtMiss.size = shaderGroupHandleSize; // just one shader handle

	VkStridedDeviceAddressRegionKHR sbtHitGroup = {};
	sbtHitGroup.deviceAddress = hitGroupBuffer.deviceAddress + hitGroupBuffer.info.offset;
	sbtHitGroup.stride = hitGroupStride;
	sbtHitGroup.size = hitGroupStride ? hitGroupStride * hitGroupBuffer.desc.count : shaderGroupHandleSize;

	VkStridedDeviceAddressRegionKHR sbtCallable = {};
	sbtCallable.deviceAddress = 0;
	sbtCallable.stride = 0;
	sbtCallable.size = 0;

	vkCmdTraceRaysKHR(ctx->m_commandBuffer,
	    &sbtRayGen,
		&sbtMiss,
		&sbtHitGroup,
		&sbtCallable, // callable
	    width, height, depth);
	++ctx->m_workSerial;
}

void AccelerationStructureVK::destroy()
{
	if (native != VK_NULL_HANDLE)
	{
		enqueueDestroy(native);
		native = VK_NULL_HANDLE;
	}

	buffer.destroy();
}

void QueryPoolVK::destroy()
{
	if (native != VK_NULL_HANDLE)
	{
		enqueueDestroy(native);
		native = VK_NULL_HANDLE;
	}
}

static QueryPoolVK createQueryPool(const GfxQueryPoolDesc& desc)
{ 
	QueryPoolVK res;

	res.desc = desc;

	VkQueryPoolCreateInfo info = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
	info.queryCount            = desc.count;
	info.queryType             = VK_QUERY_TYPE_MAX_ENUM;
	switch (desc.type)
	{
	case GfxQueryType::Occlusion: info.queryType = VK_QUERY_TYPE_OCCLUSION; break;
	case GfxQueryType::Timestamp: info.queryType = VK_QUERY_TYPE_TIMESTAMP; break;
	default: RUSH_LOG_ERROR("Unexpected query type"); break;
	}

	V(vkCreateQueryPool(g_vulkanDevice, &info, g_allocationCallbacks, &res.native));

	return res;
}

GfxOwn<GfxQueryPool> Gfx_CreateQueryPool(const GfxQueryPoolDesc& desc)
{
	return retainResource(g_device->m_resources.queryPools, createQueryPool(desc));
}


void Gfx_ResetQuery(GfxContext* ctx, GfxQueryPool pool, u32 index, u32 count)
{
	vkCmdResetQueryPool(ctx->m_commandBuffer, g_device->m_resources.queryPools[pool].native, index, count);
}

void Gfx_BeginQuery(GfxContext* ctx, GfxQueryPool pool, u32 index, GfxQueryControlFlags flags)
{
	vkCmdBeginQuery(ctx->m_commandBuffer, g_device->m_resources.queryPools[pool].native, index, VkQueryControlFlags(flags));
}

void Gfx_EndQuery(GfxContext* ctx, GfxQueryPool pool, u32 index)
{
	vkCmdEndQuery(ctx->m_commandBuffer, g_device->m_resources.queryPools[pool].native, index);
}

bool Gfx_GetQueryResults(
    GfxQueryPool pool, u32 index, u32 count, size_t dataSize, void* outData, u32 stride, GfxQueryResultFlags flags)
{
	VkResult res = vkGetQueryPoolResults(g_vulkanDevice, g_device->m_resources.queryPools[pool].native, index, count, dataSize,
	    outData, VkDeviceSize(stride), VkQueryResultFlags(flags));
	return res == VK_SUCCESS;
}

} // namespace Rush

#undef V

#else  // RUSH_RENDER_API==RUSH_RENDER_API_VK
char _VKRenderDevice_cpp; // suppress linker warning
#endif // RUSH_RENDER_API==RUSH_RENDER_API_VK
