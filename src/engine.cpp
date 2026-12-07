#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/quaternion.hpp>
#include <stb_image.h>
#include <stb_image_write.h>
#include <tiny_gltf.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <vk_mem_alloc.h>
#include <cstddef>
#include <cmath>
#include <format>

#ifdef AQUARIUS_DLSS
#include <nvsdk_ngx_vk.h>
#include <nvsdk_ngx_helpers_vk.h>
#include <nvsdk_ngx_helpers_dlssd_vk.h>
// NGX_DLSSD_GET_OPTIMAL_SETTINGS is in this header. The rest of the header
// declares D3D entry points; those types are only used as pointers, so
// incomplete declarations are enough where the D3D headers are absent.
#ifndef _WIN32
struct ID3D11Resource;
struct ID3D11DeviceContext;
struct ID3D12Resource;
struct ID3D12GraphicsCommandList;
#endif
#include <nvsdk_ngx_helpers_dlssd_d3d.h>
#endif

#define DEBUG_LABELS 1

#include "engine.h"
#include "init.h"
#include "loader.h"
#include "pushconstants.h"
#include "aliastable.h"

static_assert(sizeof(glm::vec3) == 12, "SHaRC push constants assume a packed vec3");
static_assert(sizeof(SharcConfig) == 16);
static_assert(offsetof(SharcConfig, sceneScale) == 4);
static_assert(offsetof(SharcConfig, radianceScale) == 8);
static_assert(offsetof(SharcConfig, padding) == 12);
static_assert(offsetof(PushDataSharc, pathtracer) == 0);
static_assert(offsetof(PushConstantsResolve, hashEntriesAddress) == 40);
static_assert(offsetof(PushConstantsResolve, accumulationAddress) == 48);
static_assert(offsetof(PushConstantsResolve, resolvedAddress) == 56);
static_assert(offsetof(PushConstantsResolve, capacity) == 64);
static_assert(offsetof(PushConstantsResolve, frameIndex) == 80);
static_assert(sizeof(DownrezLayer) == 16);
static_assert(offsetof(DownrezLayer, list) == 8);
static_assert(sizeof(PushConstantsDownrez) == 24);
static_assert(offsetof(PushConstantsDownrez, currLayer) == 8);
static_assert(offsetof(PushConstantsDownrez, nextLayer) == 16);
static_assert(offsetof(PushConstantsSelection, firstBounce) == 24);
static_assert(offsetof(PushConstantsSelection, imageSize) == 32);
static_assert(offsetof(PushConstantsSelection, budget) == 44);
static_assert(offsetof(PushConstantsSelection, imageSet) == 68);
static_assert(offsetof(PushConstantsSelection, fastNoise) == 72);
static_assert(sizeof(PushConstantsSelection) == 80);
static_assert(sizeof(SparsePixel) == 4);
static_assert(offsetof(SparsePixelList, pixels) == 4);
static_assert(sizeof(SparsePixelList) == 4 + 4 * SPARSE_PIXEL_CAPACITY);

#ifdef AQUARIUS_DLSS
constexpr NVSDK_NGX_PerfQuality_Value perfQuality = NVSDK_NGX_PerfQuality_Value_DLAA;
#endif

#define MODEL_NUMBER 1

//Helpers to, uh, help us set up the descriptors for the shaders
static VkDescriptorSetAndBindingMappingEXT heapMapping(uint32_t binding, uint32_t set, VkSpirvResourceTypeFlagsEXT mask, 
	VkDeviceSize heapOffset, VkDeviceSize heapArrayStride) {

	VkDescriptorSetAndBindingMappingEXT mapping{ .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_AND_BINDING_MAPPING_EXT };
	mapping.descriptorSet = set;
	mapping.firstBinding = binding;
	mapping.bindingCount = 1;
	mapping.resourceMask = mask;
	mapping.source = VK_DESCRIPTOR_MAPPING_SOURCE_HEAP_WITH_CONSTANT_OFFSET_EXT;
	mapping.sourceData.constantOffset.heapOffset = heapOffset;
	mapping.sourceData.constantOffset.heapArrayStride = heapArrayStride; //Declares the stride between elements in a descriptor array (the declaration in the shader completes the declaration as an array
	return mapping;
}

static VkDescriptorSetAndBindingMappingEXT pushAddressMapping(uint32_t binding, uint32_t set, VkSpirvResourceTypeFlagsEXT mask, uint32_t pushOffset) {
	VkDescriptorSetAndBindingMappingEXT mapping{ .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_AND_BINDING_MAPPING_EXT };
	mapping.descriptorSet = set;
	mapping.firstBinding = binding;
	mapping.bindingCount = 1; 
	mapping.resourceMask = mask;
	mapping.source = VK_DESCRIPTOR_MAPPING_SOURCE_PUSH_ADDRESS_EXT; //Address sourced from a push constant
	mapping.sourceData.pushAddressOffset = pushOffset; //Within the push constant, address found at this offset
	return mapping;
}

static VkDescriptorSetAndBindingMappingEXT frameImageMapping(uint32_t binding, uint32_t set, VkSpirvResourceTypeFlagsEXT mask, VkDeviceSize pushOffset, VkDeviceSize heapOffset, VkDeviceSize heapArrayStride) {
	VkDescriptorSetAndBindingMappingEXT mapping{ .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_AND_BINDING_MAPPING_EXT };
	mapping.descriptorSet = set;
	mapping.firstBinding = binding;
	mapping.bindingCount = 1;
	mapping.resourceMask = mask;
	mapping.source = VK_DESCRIPTOR_MAPPING_SOURCE_HEAP_WITH_PUSH_INDEX_EXT;
	mapping.sourceData.pushIndex.pushOffset = pushOffset;
	mapping.sourceData.pushIndex.heapOffset = heapOffset;
	mapping.sourceData.pushIndex.heapIndexStride = FRAME_IMAGE_FORMATS.size() * heapArrayStride;
	mapping.sourceData.pushIndex.heapArrayStride = heapArrayStride; //Declares the stride between elements in a descriptor array (the declaration in the shader completes the declaration as an array
	return mapping;
}

void Engine::initWindow() {
	SDL_Init(SDL_INIT_VIDEO);

	SDL_WindowFlags windowFlags = static_cast<SDL_WindowFlags>(SDL_WINDOW_VULKAN | SDL_WINDOW_RESIZABLE);

	_window = SDL_CreateWindow("Aquarius Engine", _windowExtent.width, _windowExtent.height, windowFlags);
}

void Engine::initVulkan() {
	//Lambda for validating VkBootstrap calls
	//&& denotes a forwarding/universal reference, which can bind to anything (l or r value)
	const auto vkbCheck = [](auto &&result, const std::string_view op) {
			if (!result) {
				std::string errorMsg = std::format("{} failed: {}", op, result.error().message());
				for (const std::string &reason : result.detailed_failure_reasons()) {
					errorMsg += "\n " + reason;
				}
				throw std::runtime_error(errorMsg);
			}

			return result.value();
		};

	vkb::SystemInfo systemInfo =
		vkbCheck(vkb::SystemInfo::get_system_info(), "Querying Vulkan system info");

	vkb::InstanceBuilder builder = vkb::InstanceBuilder()
		.set_app_name("Aquarius Engine")
		.set_engine_name("Aquarius Engine")
		.require_api_version(1, 4, 0)
#if _DEBUG
		.request_validation_layers()
		.set_debug_callback(debugCallback)
#endif
#if DEBUG_LABELS
		.enable_extension(VK_EXT_DEBUG_UTILS_EXTENSION_NAME)
#endif
		;

	_vkbData.instance = vkbCheck(builder.build(), "Creating Vulkan instance");
	_instance = _vkbData.instance.instance;
	_instanceDispatchTable = _vkbData.instance.make_table();

	vkb::PhysicalDeviceSelector selector{ _vkbData.instance };

	SDL_Vulkan_CreateSurface(_window, _instance, nullptr, &_surface);

	{
		const std::array requiredExtensions{
			VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME,
			VK_KHR_SWAPCHAIN_EXTENSION_NAME,
			VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME,
			VK_KHR_RAY_TRACING_PIPELINE_EXTENSION_NAME,
			VK_KHR_RAY_QUERY_EXTENSION_NAME,
			VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME,
			VK_EXT_DESCRIPTOR_HEAP_EXTENSION_NAME,
			VK_EXT_RAY_TRACING_INVOCATION_REORDER_EXTENSION_NAME
		};

		// The post pass writes the swapchain from a compute shader. Linux surfaces
		// expose B8G8R8A8_UNORM, which has no SPIR-V storage format, so the write
		// has to be unformatted.
		VkPhysicalDeviceFeatures features10{};
		features10.shaderStorageImageWriteWithoutFormat = VK_TRUE;
		features10.shaderInt64 = VK_TRUE; //SHaRC hash keys are uint64
		features10.shaderInt16 = VK_TRUE;

		VkPhysicalDeviceVulkan11Features features11{ .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES };
		features11.storageBuffer16BitAccess = true; //Allows us to access our half-precision octahedral-projected normals and tangents
		features11.uniformAndStorageBuffer16BitAccess = true; //SHaRC resolved records store float16 radiance
		features11.storagePushConstant16 = true;
		features11.shaderDrawParameters = true;

		VkPhysicalDeviceVulkan12Features features12{ .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES };
		features12.bufferDeviceAddress = true;
		features12.descriptorIndexing = true;
		features12.shaderFloat16 = true;
		features12.shaderInt8 = true;
		features12.runtimeDescriptorArray = true; //Allows shaders to use an arrays of resources whose size is not fixed at compile time
		features12.descriptorBindingSampledImageUpdateAfterBind = true;
		features12.descriptorBindingPartiallyBound = true;
		features12.descriptorBindingVariableDescriptorCount = true;
		features12.scalarBlockLayout = true; //So we can have proper striding in shaders

		VkPhysicalDeviceVulkan13Features features13{ .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES };
		features13.dynamicRendering = true;
		features13.synchronization2 = true;

		//I was curious as to why features and extensions had to be queried separately.
		//My main takaway was that vendors can support extensions while not supporting all their features

		VkPhysicalDeviceRayTracingPipelineFeaturesKHR featuresRayTracingPipeline = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_FEATURES_KHR };
		featuresRayTracingPipeline.rayTracingPipeline = true;

		VkPhysicalDeviceAccelerationStructureFeaturesKHR featuresAccelerationStructures = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR };
		featuresAccelerationStructures.accelerationStructure = true;

		VkPhysicalDeviceRayQueryFeaturesKHR featuresRayQuery = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR };
		featuresRayQuery.rayQuery = true;

		VkPhysicalDeviceDescriptorHeapFeaturesEXT featuresDescriptorHeap = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_HEAP_FEATURES_EXT };
		featuresDescriptorHeap.descriptorHeap = true;

		VkPhysicalDeviceRayTracingInvocationReorderFeaturesEXT featuresReorder = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_INVOCATION_REORDER_FEATURES_EXT };
		featuresReorder.rayTracingInvocationReorder = true;

		selector.set_surface(_surface)
			.set_minimum_version(1, 4)
			.prefer_gpu_device_type(vkb::PreferredDeviceType::discrete)
			.add_required_extensions(requiredExtensions.size(), requiredExtensions.data())
			.set_required_features(features10)
			.set_required_features_11(features11)
			.set_required_features_12(features12)
			.set_required_features_13(features13)
			.add_required_extension_features(featuresRayTracingPipeline)
			.add_required_extension_features(featuresAccelerationStructures)
			.add_required_extension_features(featuresDescriptorHeap)
			.add_required_extension_features(featuresRayQuery)
			.add_required_extension_features(featuresReorder);

		const auto physicalDevices = vkbCheck(selector.select_devices(), "Selecting physical device");

		//TODO: Add additional checks to physical device selection

		if (physicalDevices.size() == 0) throw std::runtime_error("No compatible Vulkan devices were found!");

		_vkbData.physicalDevice = physicalDevices[0];
		_physicalDevice = _vkbData.physicalDevice.physical_device;
	}

#ifdef AQUARIUS_DLSS
	//Query NGX extensions for DLSS
	NVSDK_NGX_FeatureDiscoveryInfo ngxInfo{};
	ngxInfo.SDKVersion = NVSDK_NGX_Version_API;
	ngxInfo.FeatureID = NVSDK_NGX_Feature_RayReconstruction;
	ngxInfo.Identifier.IdentifierType = NVSDK_NGX_Application_Identifier_Type_Project_Id;
	ngxInfo.Identifier.v.ProjectDesc = { PROJECT_ID, NVSDK_NGX_ENGINE_TYPE_CUSTOM, PROJECT_VERSION };
	ngxInfo.ApplicationDataPath = L"./build/ngx";

	uint32_t ngxExtensionCount = 0;
	VkExtensionProperties *ngxExtensionProperties = nullptr;

	NVSDK_NGX_Result ngxResult = NVSDK_NGX_VULKAN_GetFeatureDeviceExtensionRequirements(_instance, _physicalDevice, &ngxInfo, 
		&ngxExtensionCount, &ngxExtensionProperties);
	std::vector<const char*> ngxExtensionNames;
	for (uint32_t i = 0; i < ngxExtensionCount; ++i) {
		ngxExtensionNames.push_back(ngxExtensionProperties[i].extensionName);
	}
	_vkbData.physicalDevice.enable_extensions_if_present(ngxExtensionNames);
#endif

	{
		_deviceProperties.properties.pNext = &_deviceProperties.rtProperties;
		_deviceProperties.rtProperties.pNext = &_deviceProperties.asProperties;
		_deviceProperties.asProperties.pNext = &_deviceProperties.dhProperties;
		vkGetPhysicalDeviceProperties2(_physicalDevice, &_deviceProperties.properties);
	}

	//Create the logical device and queues
	//TODO: Consider moving compute and present to their own queues
	{
		_vkbData.device = vkbCheck(vkb::DeviceBuilder(_vkbData.physicalDevice).build(), "Creating Vulkan logical device");
		_device = _vkbData.device.device;

		_dispatchTable = _vkbData.device.make_table();

		_queue = vkbCheck(_vkbData.device.get_queue(vkb::QueueType::graphics), "Getting graphics queue");
		_queueFamilyIdx = vkbCheck(_vkbData.device.get_queue_index(vkb::QueueType::graphics), "Getting graphics queue family");


		const uint32_t presentQueueFamilyIdx = vkbCheck(_vkbData.device.get_queue_index(vkb::QueueType::present), "Getting present queue family");

		if (!(_vkbData.device.queue_families[_queueFamilyIdx].queueFlags & VK_QUEUE_COMPUTE_BIT)) throw std::runtime_error("Selected queue family doesn't support compute!");
		if(presentQueueFamilyIdx != _queueFamilyIdx) throw std::runtime_error("Selected queue family doesn't support present!");
	}

#ifdef AQUARIUS_DLSS
	NVSDK_NGX_CHECK(NVSDK_NGX_VULKAN_Init_with_ProjectID(PROJECT_ID, NVSDK_NGX_ENGINE_TYPE_CUSTOM, PROJECT_VERSION, L"./build/ngx",
		_instance, _physicalDevice, _device, vkGetInstanceProcAddr, vkGetDeviceProcAddr));
	bool paramsLoaded = NVSDK_NGX_SUCCEED(NVSDK_NGX_VULKAN_GetCapabilityParameters(&_ngxParams));

	int denoisingAvailable = 0;
	NVSDK_NGX_CHECK(_ngxParams->Get(NVSDK_NGX_Parameter_SuperSamplingDenoising_Available, &denoisingAvailable));

	_rrAvailable = static_cast<bool>(denoisingAvailable);

	if (denoisingAvailable) {
		//TODO: Enable ray reconstruction
		_rrAvailable = true;
	}
	else if (!denoisingAvailable) {
		//TODO: Add more debug messages here
		std::cout << "DLSS Denoising unavailable on this device!" << std::endl;

		int needsUpdatedDriver = 0;
		NVSDK_NGX_Result resultUpdatedDriver = _ngxParams->Get(NVSDK_NGX_Parameter_SuperSampling_NeedsUpdatedDriver, &needsUpdatedDriver);

		int minDriverVersionMajor, minDriverVersionMinor = 0;

		NVSDK_NGX_Result ResultMinDriverVersionMajor = _ngxParams->Get(NVSDK_NGX_Parameter_SuperSampling_MinDriverVersionMajor, &minDriverVersionMajor);
		NVSDK_NGX_Result ResultMinDriverVersionMinor = _ngxParams->Get(NVSDK_NGX_Parameter_SuperSampling_MinDriverVersionMinor, &minDriverVersionMinor);

		//TODO: Clean this up
		if (NVSDK_NGX_SUCCEED(resultUpdatedDriver) && needsUpdatedDriver) {
			std::cout << "Outdated driver!" << std::endl;

			if (NVSDK_NGX_SUCCEED(ResultMinDriverVersionMajor) && NVSDK_NGX_SUCCEED(ResultMinDriverVersionMinor)) {
				std::cout << "Mininimum driver version required: " << minDriverVersionMajor << "." << minDriverVersionMinor << std::endl;
			}
		}
	}

	if (paramsLoaded) _deletionQueue.push([this]() {
		NVSDK_NGX_VULKAN_DestroyParameters(_ngxParams);
		NVSDK_NGX_VULKAN_Shutdown1(_device);
		});

	{
		VkDescriptorSetLayoutCreateInfo setLayoutInfo{ .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
		VK_CHECK(vkCreateDescriptorSetLayout(_device, &setLayoutInfo, nullptr, &_ngxEmptySetLayout));

		VkPipelineLayoutCreateInfo pipelineLayoutInfo{ .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
		pipelineLayoutInfo.setLayoutCount = 1;
		pipelineLayoutInfo.pSetLayouts = &_ngxEmptySetLayout;
		VK_CHECK(vkCreatePipelineLayout(_device, &pipelineLayoutInfo, nullptr, &_ngxEmptyPipelineLayout));

		VkDescriptorPoolSize poolSize{ VK_DESCRIPTOR_TYPE_SAMPLER, 1 };
		VkDescriptorPoolCreateInfo poolInfo{ .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
		poolInfo.maxSets = 1;
		poolInfo.poolSizeCount = 1;
		poolInfo.pPoolSizes = &poolSize;
		VK_CHECK(vkCreateDescriptorPool(_device, &poolInfo, nullptr, &_ngxEmptyPool));

		VkDescriptorSetAllocateInfo setAllocInfo{ .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
		setAllocInfo.descriptorPool = _ngxEmptyPool;
		setAllocInfo.descriptorSetCount = 1;
		setAllocInfo.pSetLayouts = &_ngxEmptySetLayout;
		VK_CHECK(vkAllocateDescriptorSets(_device, &setAllocInfo, &_ngxEmptySet));

		_deletionQueue.push([this]() {
			vkDestroyDescriptorPool(_device, _ngxEmptyPool, nullptr);
			vkDestroyPipelineLayout(_device, _ngxEmptyPipelineLayout, nullptr);
			vkDestroyDescriptorSetLayout(_device, _ngxEmptySetLayout, nullptr);
			});
	}
#endif
}

void Engine::createSwapChain(int width, int height) {
	const auto vkbCheck = [](auto &&result, const std::string_view op) {
		if (!result) {
			std::string errorMsg = std::format("{} failed: {}", op, result.error().message());
			for (const std::string &reason : result.detailed_failure_reasons()) {
				errorMsg += "\n " + reason;
			}
			throw std::runtime_error(errorMsg);
		}

		return result.value();
		};

	vkb::SwapchainBuilder swapChainBuilder = vkb::SwapchainBuilder(_vkbData.device)
		.set_desired_extent(width, height)
		// set_desired_format inserts at the front, so RGBA is tried first and
		// BGRA is the fallback. Windows surfaces usually have RGBA; this NVIDIA
		// Linux surface only has BGRA.
		.set_desired_format({ VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR })
		.set_desired_format({ VK_FORMAT_R8G8B8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR }) //self gamma correction
		.add_image_usage_flags(VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT) //We want to write to the swap chain images with the compute pass
		.set_desired_present_mode(VK_PRESENT_MODE_MAILBOX_KHR);

	_vkbData.swapChain = vkbCheck(swapChainBuilder.build(), "Creating Vulkan swap chain");

	_swapChain = _vkbData.swapChain.swapchain;

	_swapChainImageFormat = _vkbData.swapChain.image_format;
	_swapChainExtent = { 
		.width = _vkbData.swapChain.extent.width, 
		.height = _vkbData.swapChain.extent.height
		};

	_swapChainImages = vkbCheck(_vkbData.swapChain.get_images(), "Getting swap chain images");

	if (_swapChainImages.size() > MAX_SWAPCHAIN_SIZE) throw std::runtime_error("Swapchain maximum size exceeded!");

	for (VkImage &swapChainImage : _swapChainImages) {
		VkImageViewCreateInfo info{};
		info.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
		info.pNext = nullptr;
		info.image = swapChainImage;
		info.viewType = VK_IMAGE_VIEW_TYPE_2D;
		info.format = _swapChainImageFormat;
		info.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		info.subresourceRange.baseMipLevel = 0;
		info.subresourceRange.levelCount = 1;
		info.subresourceRange.baseArrayLayer = 0;
		info.subresourceRange.layerCount = 1;

		VkImageView view;
		VK_CHECK(vkCreateImageView(_device, &info, nullptr, &view));
		_swapChainImageViews.push_back(view);
		_swapChainImageViewCreateInfos.push_back(info);
	}

	VkFormatProperties3 props3{ .sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_3 };
	VkFormatProperties2 props2{ .sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2, .pNext = &props3 };
	vkGetPhysicalDeviceFormatProperties2(_physicalDevice, _swapChainImageFormat, &props2);
	const bool unorm8 = _swapChainImageFormat == VK_FORMAT_R8G8B8A8_UNORM || _swapChainImageFormat == VK_FORMAT_B8G8R8A8_UNORM;
	const VkFormatFeatureFlags2 storageWrite = VK_FORMAT_FEATURE_2_STORAGE_IMAGE_BIT | VK_FORMAT_FEATURE_2_STORAGE_WRITE_WITHOUT_FORMAT_BIT;
	if (!unorm8 || (props3.optimalTilingFeatures & storageWrite) != storageWrite)
		throw std::runtime_error("Swapchain format is not an 8-bit UNORM format with storage support!");
}

void Engine::initSwapChainDescriptors() {
	for (int i = 0; i < _swapChainImageViewCreateInfos.size(); ++i) {
		writeImageDescriptor(ENGINE_IMAGES + i, _swapChainImageViewCreateInfos[i], 
			VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_IMAGE_LAYOUT_GENERAL);
	}
	_allocator.flush(_imageHeap);
}

void Engine::createFrameImages() {
	VkExtent3D extent = VkExtent3D(_renderExtent.width, _renderExtent.height, 1);
	VkExtent3D swapChainExtent = VkExtent3D(_swapChainExtent.width, _swapChainExtent.height, 1);

	VkImageUsageFlags debugViewUsage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
	VkImageUsageFlags gbufferUsage = debugViewUsage | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;

	for (auto &frame : _frameImages) {
		frame._radianceImage = _allocator.createImage(extent, FRAME_IMAGE_FORMATS[0], gbufferUsage, false, &frame._radianceImageInfo);
		frame._albedoEmissionImage = _allocator.createImage(extent, FRAME_IMAGE_FORMATS[1], gbufferUsage, false, &frame._albedoEmissionImageInfo);
		frame._metallicTransmissionIorImage = _allocator.createImage(extent, FRAME_IMAGE_FORMATS[2], gbufferUsage, false, &frame._metallicTransmissionIorImageInfo);
		frame._linearDepthImage = _allocator.createImage(extent, FRAME_IMAGE_FORMATS[3], gbufferUsage, false, &frame._linearDepthImageInfo);
		frame._normalRoughnessImage = _allocator.createImage(extent, FRAME_IMAGE_FORMATS[4], gbufferUsage, false, &frame._normalRoughnessImageInfo);
		frame._motionVectorImage = _allocator.createImage(extent, FRAME_IMAGE_FORMATS[5], gbufferUsage, false, &frame._motionVectorImageInfo);
		frame._hardwareDepthImage = _allocator.createImage(extent, FRAME_IMAGE_FORMATS[6], VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, false, &frame._hardwareDepthImageInfo);

		//DLSS Images (Okay I mean, I guess the motion vector image is also a DLSS image but...uh...hey look, I don't have to explain myself to you!)
		frame._diffuseAlbedoImage = _allocator.createImage(extent, FRAME_IMAGE_FORMATS[7], debugViewUsage, false, &frame._diffuseAlbedoImageInfo);
		frame._specularAlbedoImage = _allocator.createImage(extent, FRAME_IMAGE_FORMATS[8], debugViewUsage, false, &frame._specularAlbedoImageInfo);
		frame._specHitDistImage = _allocator.createImage(extent, FRAME_IMAGE_FORMATS[9], VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, false, &frame._specHitDistImageInfo);
		frame._dlssOutputImage = _allocator.createImage(swapChainExtent, FRAME_IMAGE_FORMATS[10], VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, false, &frame._dlssOutputImageInfo);
		frame._scoreImage = _allocator.createImage(extent, FRAME_IMAGE_FORMATS[11], VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, false, &frame._scoreImageInfo);

		//TODO: Initialize other images...
	}

	_allocator.immediateSubmit([&](VkCommandBuffer commandBuffer) {
		for (auto &frame : _frameImages) {
			for (VkImage image : { frame._radianceImage.image, frame._albedoEmissionImage.image, frame._metallicTransmissionIorImage.image,
				frame._linearDepthImage.image, frame._normalRoughnessImage.image, frame._motionVectorImage.image,
				frame._diffuseAlbedoImage.image, frame._specularAlbedoImage.image, frame._specHitDistImage.image, frame._dlssOutputImage.image, frame._scoreImage.image /*Add other images here*/}) {
				util::transitionImageLayout(commandBuffer, image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
			}
		}
		});
}

void Engine::destroyFrameImages() {
	for (auto &frame : _frameImages) {
		_allocator.destroyImage(frame._radianceImage);
		_allocator.destroyImage(frame._albedoEmissionImage);
		_allocator.destroyImage(frame._metallicTransmissionIorImage);
		_allocator.destroyImage(frame._linearDepthImage);
		_allocator.destroyImage(frame._normalRoughnessImage);
		_allocator.destroyImage(frame._motionVectorImage);
		_allocator.destroyImage(frame._hardwareDepthImage);

		_allocator.destroyImage(frame._diffuseAlbedoImage);
		_allocator.destroyImage(frame._specularAlbedoImage);
		_allocator.destroyImage(frame._specHitDistImage);
		_allocator.destroyImage(frame._dlssOutputImage);
		_allocator.destroyImage(frame._scoreImage);
	}
}

void Engine::initFrameImageDescriptors() {
	//Each frame image set occupies FRAME_IMAGE_FORMATS.size() consecutive slots, in FRAME_IMAGE_FORMATS order
	for (uint32_t i = 0; i < FRAME_IMAGE_SETS; ++i) {
		FrameImages &frame = _frameImages[i];
		const uint32_t base = i * static_cast<uint32_t>(FRAME_IMAGE_FORMATS.size());

		writeImageDescriptor(base + 0, frame._radianceImageInfo, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_IMAGE_LAYOUT_GENERAL);
		writeImageDescriptor(base + 1, frame._albedoEmissionImageInfo, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, VK_IMAGE_LAYOUT_GENERAL);
		writeImageDescriptor(base + 2, frame._metallicTransmissionIorImageInfo, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, VK_IMAGE_LAYOUT_GENERAL);
		writeImageDescriptor(base + 3, frame._linearDepthImageInfo, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, VK_IMAGE_LAYOUT_GENERAL);
		writeImageDescriptor(base + 4, frame._normalRoughnessImageInfo, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, VK_IMAGE_LAYOUT_GENERAL);
		writeImageDescriptor(base + 5, frame._motionVectorImageInfo, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, VK_IMAGE_LAYOUT_GENERAL);
		writeImageDescriptor(base + 6, frame._hardwareDepthImageInfo, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL);
		writeImageDescriptor(base + 7, frame._diffuseAlbedoImageInfo, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_IMAGE_LAYOUT_GENERAL);
		writeImageDescriptor(base + 8, frame._specularAlbedoImageInfo, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_IMAGE_LAYOUT_GENERAL);
		writeImageDescriptor(base + 9, frame._specHitDistImageInfo, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_IMAGE_LAYOUT_GENERAL);
		writeImageDescriptor(base + 10, frame._dlssOutputImageInfo, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_IMAGE_LAYOUT_GENERAL);
		writeImageDescriptor(base + 11, frame._scoreImageInfo, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_IMAGE_LAYOUT_GENERAL);
	}
	_allocator.flush(_imageHeap);
}

void Engine::initCommandResources() {
	VkCommandPoolCreateInfo commandPoolInfo{};

	commandPoolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
	commandPoolInfo.pNext = nullptr;
	commandPoolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
	commandPoolInfo.queueFamilyIndex = _queueFamilyIdx;

	//Initialize command pools and buffers for each frame in flight
	_frameResources.reserve(FRAMES_IN_FLIGHT);
	for (int i = 0; i < FRAMES_IN_FLIGHT; ++i) {
		_frameResources.push_back({});
		
		VK_CHECK(vkCreateCommandPool(_device, &commandPoolInfo, nullptr, &_frameResources[i]._commandPool));

		VkCommandBufferAllocateInfo commandBufferAllocInfo = init::commandBufferAllocateInfo(_frameResources[i]._commandPool, 1);
		VK_CHECK(vkAllocateCommandBuffers(_device, &commandBufferAllocInfo, &_frameResources[i]._commandBuffer));	}

	//Initialize the immediate command pool and buffer for the engine
	VK_CHECK(vkCreateCommandPool(_device, &commandPoolInfo, nullptr, &_immCommandPool));

	VkCommandBufferAllocateInfo immCommandBufferAllocInfo = init::commandBufferAllocateInfo(_immCommandPool, 1);
	VK_CHECK(vkAllocateCommandBuffers(_device, &immCommandBufferAllocInfo, &_immCommandBuffer));

	_deletionQueue.push([this]() { 
		for (auto &frame : _frameResources) vkDestroyCommandPool(_device, frame._commandPool, nullptr);
		vkDestroyCommandPool(_device, _immCommandPool, nullptr);
		});
}

void Engine::initSyncStructures() {
	VkFenceCreateInfo fenceCreateInfo = init::fenceCreateInfo(VK_FENCE_CREATE_SIGNALED_BIT); //Pre-signal fence so we don't deadlock immediately
	VkSemaphoreCreateInfo semaphoreCreateInfo = init::semaphoreCreateInfo();

	for (auto &frame : _frameResources) {
		VK_CHECK(vkCreateFence(_device, &fenceCreateInfo, nullptr, &frame._renderFence));
		VK_CHECK(vkCreateSemaphore(_device, &semaphoreCreateInfo, nullptr, &frame._swapChainSemaphore));

		//Host-visible so the camera can be rewritten every frame; per-frame so we never overwrite data a frame in flight is reading
		frame._cameraBuffer = _allocator.createBuffer(sizeof(CameraData), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VMA_MEMORY_USAGE_CPU_TO_GPU);
	}

	//Render complete semaphores are signalled when the rendering operations are done and the image is ready to present
	//Numbered by swap chain image because the semaphore is unsignalled when we get handed the swap chain image
	for (int i = 0; i < MAX_SWAPCHAIN_SIZE; ++i) {
		VkSemaphore semaphore;
		VK_CHECK(vkCreateSemaphore(_device, &semaphoreCreateInfo, nullptr, &semaphore));
		_renderCompleteSemaphores.push_back(semaphore);
	}

	VK_CHECK(vkCreateFence(_device, &fenceCreateInfo, nullptr, &_immFence));
	VK_CHECK(vkCreateSemaphore(_device, &semaphoreCreateInfo, nullptr, &_sharcSemaphore));

	_deletionQueue.push([this]() {
		for (auto &frame : _frameResources) {
			vkDestroyFence(_device, frame._renderFence, nullptr);
			vkDestroySemaphore(_device, frame._swapChainSemaphore, nullptr);
			_allocator.destroyBuffer(frame._cameraBuffer);
		}

		for (VkSemaphore semaphore : _renderCompleteSemaphores) {
			vkDestroySemaphore(_device, semaphore, nullptr);
		}

		vkDestroyFence(_device, _immFence, nullptr);
		vkDestroySemaphore(_device, _sharcSemaphore, nullptr);
		});
}

//Gonna leave it to me elsewhere to guard calls to this and destroyDLSSFeature() w/ checks that rr is available...
void Engine::createDLSSFeature() {
#ifdef AQUARIUS_DLSS
	NVSDK_NGX_DLSSD_Create_Params params{};
	params.InDenoiseMode = NVSDK_NGX_DLSS_Denoise_Mode_DLUnified;
	params.InRoughnessMode = NVSDK_NGX_DLSS_Roughness_Mode_Packed;
	params.InUseHWDepth = NVSDK_NGX_DLSS_Depth_Type_HW; //Rasterized depth
	params.InWidth = _renderExtent.width;
	params.InHeight = _renderExtent.height;
	params.InTargetWidth = _swapChainExtent.width;
	params.InTargetHeight = _swapChainExtent.height;
	params.InPerfQualityValue = perfQuality;
	params.InFeatureCreateFlags = NVSDK_NGX_DLSS_Feature_Flags_IsHDR | NVSDK_NGX_DLSS_Feature_Flags_MVLowRes;

	_allocator.immediateSubmit([&](VkCommandBuffer commandBuffer) {
		NVSDK_NGX_CHECK(NGX_VULKAN_CREATE_DLSSD_EXT1(_device, commandBuffer, 1, 1, &_ngxRrHandle, _ngxParams, &params));
		});
#endif
}

void Engine::destroyDLSSFeature() {
#ifdef AQUARIUS_DLSS
	vkDeviceWaitIdle(_device);

	if (_ngxRrHandle) NVSDK_NGX_VULKAN_ReleaseFeature(_ngxRrHandle);
	_ngxRrHandle = nullptr;
#endif
}

void Engine::updateRenderExtent() {
#ifdef AQUARIUS_DLSS
	uint32_t optWidth, optHeight, minWidth, minHeight, maxWidth, maxHeight = 0;
	float sharpness = 0.f;

	NGX_DLSSD_GET_OPTIMAL_SETTINGS(_ngxParams, _vkbData.swapChain.extent.width, _vkbData.swapChain.extent.height, perfQuality,
		&optWidth, &optHeight, &maxWidth, &maxHeight, &minWidth, &minHeight, &sharpness);
	_renderExtent.width = optWidth;
	_renderExtent.height = optHeight;
	//_renderExtent.width = _vkbData.swapChain.extent.width;
	//_renderExtent.height = _vkbData.swapChain.extent.height;
#else
	_renderExtent = _swapChainExtent;
#endif

#if _DEBUG
	std::cout << "Render Extent: (" << _renderExtent.width << ", " << _renderExtent.height << ")" << std::endl;
	std::cout << "Swapchain Extent: (" << _swapChainExtent.width << ", " << _swapChainExtent.height << ")" << std::endl;
#endif
}

void Engine::initDescriptorHeaps() {
	const auto &dh = _deviceProperties.dhProperties;

	{
		const size_t slotCount = N_IMAGE_DESCRIPTORS;
		_imageHeapLayout.stride = util::alignUp(dh.imageDescriptorSize, dh.imageDescriptorAlignment);
		_imageHeapLayout.reservedOffset = util::alignUp(slotCount * _imageHeapLayout.stride, std::max(dh.imageDescriptorAlignment, dh.bufferDescriptorAlignment));
		_imageHeapLayout.reservedSize = dh.minResourceHeapReservedRange;
		_imageHeapLayout.size = _imageHeapLayout.reservedOffset + _imageHeapLayout.reservedSize;

		if (_imageHeapLayout.size > dh.maxResourceHeapSize) throw std::runtime_error("Image heap exceeds maxResourceHeapSize!");

		_imageHeap = _allocator.createBuffer(_imageHeapLayout.size, VK_BUFFER_USAGE_DESCRIPTOR_HEAP_BIT_EXT,
			VMA_MEMORY_USAGE_CPU_TO_GPU, true, dh.resourceHeapAlignment);
	}

	{
		const size_t samplerCount = N_SAMPLER_DESCRIPTORS;
		_samplerHeapLayout.stride = util::alignUp(dh.samplerDescriptorSize, dh.samplerDescriptorAlignment);
		_samplerHeapLayout.reservedOffset = samplerCount * _samplerHeapLayout.stride;
		_samplerHeapLayout.reservedSize = dh.minSamplerHeapReservedRange;
		_samplerHeapLayout.size = _samplerHeapLayout.reservedOffset + _samplerHeapLayout.reservedSize;

		if (_samplerHeapLayout.size > dh.maxSamplerHeapSize) throw std::runtime_error("Sampler heap exceeds maxSamplerHeapSize!");

		_samplerHeap = _allocator.createBuffer(_samplerHeapLayout.size, VK_BUFFER_USAGE_DESCRIPTOR_HEAP_BIT_EXT,
			VMA_MEMORY_USAGE_CPU_TO_GPU, true, dh.samplerHeapAlignment);
	}

	//Default sampler, in case a glTF has sampler = -1 for some texture
	VkSamplerCreateInfo defaultSamplerInfo{ .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
	defaultSamplerInfo.magFilter = VK_FILTER_LINEAR;
	defaultSamplerInfo.minFilter = VK_FILTER_LINEAR;
	defaultSamplerInfo.maxLod = VK_LOD_CLAMP_NONE;
	
	VkHostAddressRangeEXT defaultRange{};
	defaultRange.address = _samplerHeap.info.pMappedData;
	defaultRange.size = dh.samplerDescriptorSize;
	VK_CHECK(_dispatchTable.writeSamplerDescriptorsEXT(1, &defaultSamplerInfo, &defaultRange));
	_allocator.flush(_samplerHeap);

	_deletionQueue.push([this]() {
		_allocator.destroyBuffer(_imageHeap);
		_allocator.destroyBuffer(_samplerHeap);
		});
}

void Engine::loadHdrImage(const std::string &path) {

	//Load the hdr using stb
	int width, height, numChannels;
	float *data = stbi_loadf(path.c_str(), &width, &height, &numChannels, 4);

	if (!data) {
		std::cout << "Failed to load hdr: " << path << std::endl;
		return;
	}
	if (_hdrLoaded) {
		vkDeviceWaitIdle(_device);
		_allocator.destroyImage(_hdrImage);
	} 

	VkExtent3D extent;
	extent.width = width;
	extent.height = height;
	extent.depth = 1;
	_hdrImage = _allocator.createImage(data, extent, VK_FORMAT_R32G32B32A32_SFLOAT, VK_IMAGE_USAGE_SAMPLED_BIT, false, &_hdrImageViewCreateInfo, 4 * sizeof(float));
	
	std::vector<double> weights;
	weights.reserve(width * height);
	for (int i = 0; i < width * height; ++i) {
		//The texture gets squished at the poles
		double rowWeight = glm::sin((static_cast<double>(i / width) + .5f) / static_cast<double>(height) * PI);
		weights.push_back(rowWeight * glm::length(glm::vec3(data[4 * i], data[4 * i + 1], data[4 * i + 2])));
	}
	std::vector<float>pdf;
	std::vector<AliasTableEntry> envAliasTable = buildAliasTable(weights, pdf, &_sceneData.totalEnvWeight);

	if (_envAliasTable.loaded) _allocator.destroyBuffer(_envAliasTable);
	_envAliasTable = _allocator.uploadBuffer(envAliasTable.data(), envAliasTable.size() * sizeof(AliasTableEntry), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VMA_MEMORY_USAGE_GPU_ONLY);
	_sceneData.envAliasTable = _envAliasTable.address;
	if (_sceneDataBuffer.loaded) _allocator.destroyBuffer(_sceneDataBuffer);
	_sceneDataBuffer = _allocator.uploadBuffer(&_sceneData, sizeof(SceneData), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, VMA_MEMORY_USAGE_GPU_ONLY);

	_hdrLoaded = true;
	stbi_image_free(data);
	writeImageDescriptor(ENGINE_IMAGES + MAX_SWAPCHAIN_SIZE, _hdrImageViewCreateInfo, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
	_allocator.flush(_imageHeap);
}

void Engine::writeSceneDescriptors() {
	const auto &dh = _deviceProperties.dhProperties;

	if (_scene.images.size() > N_IMAGE_DESCRIPTORS - ENGINE_IMAGES - MAX_SWAPCHAIN_SIZE - HDR_IMAGES) throw std::runtime_error("Number of images in scene exceeds maximum!");
	if (_scene.samplerCreateInfos.size() > N_SAMPLER_DESCRIPTORS - 1) throw std::runtime_error("Number of samplers in scene exceeds maximum!");

	for (size_t i = 0; i < _scene.images.size(); ++i) {
		writeImageDescriptor(ENGINE_IMAGES + HDR_IMAGES + MAX_SWAPCHAIN_SIZE + i, _scene.imageViewCreateInfos[i], VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
	}
	_allocator.flush(_imageHeap);

	if (!_scene.samplerCreateInfos.empty()) {
		std::vector<VkHostAddressRangeEXT> hostAddressRanges;
		hostAddressRanges.reserve(_scene.samplerCreateInfos.size());
		for (int i = 0; i < _scene.samplerCreateInfos.size(); ++i) {
			VkHostAddressRangeEXT hostAddressRange{};
			hostAddressRange.address = reinterpret_cast<char *>(_samplerHeap.info.pMappedData) + (1 + i) * _samplerHeapLayout.stride;
			hostAddressRange.size = dh.samplerDescriptorSize;

			hostAddressRanges.push_back(hostAddressRange);
		}
		VK_CHECK(_dispatchTable.writeSamplerDescriptorsEXT(_scene.samplerCreateInfos.size(), _scene.samplerCreateInfos.data(), hostAddressRanges.data()));
		_allocator.flush(_samplerHeap);
	}
}

void Engine::writeImageDescriptor(uint32_t slot, const VkImageViewCreateInfo &viewInfo, VkDescriptorType type, VkImageLayout layout) {
	VkImageDescriptorInfoEXT imageDescriptorInfo{ .sType = VK_STRUCTURE_TYPE_IMAGE_DESCRIPTOR_INFO_EXT };
	imageDescriptorInfo.pView = &viewInfo;
	imageDescriptorInfo.layout = layout;

	VkResourceDescriptorInfoEXT resourceDescriptorInfo{ .sType = VK_STRUCTURE_TYPE_RESOURCE_DESCRIPTOR_INFO_EXT };
	resourceDescriptorInfo.type = type;
	resourceDescriptorInfo.data.pImage = &imageDescriptorInfo;

	VkHostAddressRangeEXT hostAddressRange{};
	hostAddressRange.address = reinterpret_cast<char *>(_imageHeap.info.pMappedData) + slot * _imageHeapLayout.stride;
	hostAddressRange.size = _deviceProperties.dhProperties.imageDescriptorSize;

	VK_CHECK(_dispatchTable.writeResourceDescriptorsEXT(1, &resourceDescriptorInfo, &hostAddressRange));
}

void Engine::loadScene(const std::string &file) {
	vkDeviceWaitIdle(_device);

	if (_sceneDataBuffer.loaded) _allocator.destroyBuffer(_sceneDataBuffer);

	if (_scene.loaded) loader::destroyScene(_device, _allocator, _scene, _dispatchTable);

	//TODO: Reset scene descriptors?

	_scene = loader::loadScene(_device, _allocator, file, _deviceProperties, _dispatchTable);

	//Set up scene data struct
	if (_sceneDataBuffer.loaded) _allocator.destroyBuffer(_sceneDataBuffer);
	_sceneData.deviceSubMeshes = _scene.subMeshBuffer.address;
	_sceneData.materials = _scene.materialBuffer.address;
	_sceneData.lightAliasTable = _scene.lightStrengthAliasTable.address;
	_sceneData.lightTriangles = _scene.lightTriangles.address;
	_sceneData.totalLightWeight = _scene.totalLightWeight;
	_sceneData.nLights = _scene.nLights;
	_sceneDataBuffer = _allocator.uploadBuffer(&_sceneData, sizeof(SceneData), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, VMA_MEMORY_USAGE_GPU_ONLY);

	writeSceneDescriptors();
}

void Engine::initPipelinePathtracer() {
	//Initialize Vulkan raytracing objects

	VkShaderModule modulePathtracer = util::loadShaderModule("./build/shaders/pathtracer.spv", _device);

	VkDeviceSize imageStride = _imageHeapLayout.stride;
	constexpr uint32_t imageSetOffset = offsetof(PushDataSharc, pathtracer) + offsetof(PushConstantsPathtracer, imageSet);

	//Create the bindings for the resources
	std::array mappings = {
		//Set 0 is for SHaRC
		frameImageMapping(0, 0, VK_SPIRV_RESOURCE_TYPE_READ_WRITE_IMAGE_BIT_EXT, imageSetOffset, 0 * imageStride, imageStride), //Radiance-score
		heapMapping(1, 0, VK_SPIRV_RESOURCE_TYPE_SAMPLED_IMAGE_BIT_EXT, (ENGINE_IMAGES + MAX_SWAPCHAIN_SIZE + HDR_IMAGES) * imageStride, imageStride), //Scene images
		heapMapping(2, 0, VK_SPIRV_RESOURCE_TYPE_SAMPLER_BIT_EXT, 0, _samplerHeapLayout.stride), //Samplers
		pushAddressMapping(3, 0, VK_SPIRV_RESOURCE_TYPE_ACCELERATION_STRUCTURE_BIT_EXT, offsetof(PushDataSharc, pathtracer) + offsetof(PushConstantsPathtracer, tlas)), //Tlas
		heapMapping(4, 0, VK_SPIRV_RESOURCE_TYPE_SAMPLED_IMAGE_BIT_EXT, (ENGINE_IMAGES + MAX_SWAPCHAIN_SIZE) * imageStride, imageStride), //Hdr image
		pushAddressMapping(5, 0, VK_SPIRV_RESOURCE_TYPE_READ_WRITE_STORAGE_BUFFER_BIT_EXT, offsetof(PushDataSharc, hashEntriesAddress)),
		pushAddressMapping(6, 0, VK_SPIRV_RESOURCE_TYPE_READ_WRITE_STORAGE_BUFFER_BIT_EXT, offsetof(PushDataSharc, accumulationAddress)),
		pushAddressMapping(7, 0, VK_SPIRV_RESOURCE_TYPE_READ_WRITE_STORAGE_BUFFER_BIT_EXT, offsetof(PushDataSharc, resolvedAddress)),
		pushAddressMapping(8, 0, VK_SPIRV_RESOURCE_TYPE_READ_ONLY_STORAGE_BUFFER_BIT_EXT, offsetof(PushDataSharc, configAddress)),
		pushAddressMapping(9, 0, VK_SPIRV_RESOURCE_TYPE_READ_WRITE_STORAGE_BUFFER_BIT_EXT, offsetof(PushDataSharc, lockAddress)),
		frameImageMapping(0, 1, VK_SPIRV_RESOURCE_TYPE_SAMPLED_IMAGE_BIT_EXT, imageSetOffset, 1 * imageStride, imageStride), //Albedo-emission
		frameImageMapping(1, 1, VK_SPIRV_RESOURCE_TYPE_SAMPLED_IMAGE_BIT_EXT, imageSetOffset, 2 * imageStride, imageStride), //Metallic, transmission, IOR
		frameImageMapping(2, 1, VK_SPIRV_RESOURCE_TYPE_SAMPLED_IMAGE_BIT_EXT, imageSetOffset, 3 * imageStride, imageStride), //Linear depth
		frameImageMapping(3, 1, VK_SPIRV_RESOURCE_TYPE_SAMPLED_IMAGE_BIT_EXT, imageSetOffset, 4 * imageStride, imageStride), //Normal/roughness
		frameImageMapping(4, 1, VK_SPIRV_RESOURCE_TYPE_SAMPLED_IMAGE_BIT_EXT, imageSetOffset, 5 * imageStride, imageStride), //Motion vectors
		frameImageMapping(5, 1, VK_SPIRV_RESOURCE_TYPE_READ_WRITE_IMAGE_BIT_EXT, imageSetOffset, 7 * imageStride, imageStride), //Diffuse albedo
		frameImageMapping(6, 1, VK_SPIRV_RESOURCE_TYPE_READ_WRITE_IMAGE_BIT_EXT, imageSetOffset, 8 * imageStride, imageStride), //Specular albedo
		frameImageMapping(7, 1, VK_SPIRV_RESOURCE_TYPE_READ_WRITE_IMAGE_BIT_EXT, imageSetOffset, 9 * imageStride, imageStride), //Specular hit distance
		pushAddressMapping(0, 2, VK_SPIRV_RESOURCE_TYPE_UNIFORM_BUFFER_BIT_EXT, offsetof(PushDataSharc, pathtracer) + offsetof(PushConstantsPathtracer, hashMap)), //Hash map
	};

	VkShaderDescriptorSetAndBindingMappingInfoEXT mappingInfo{ .sType = VK_STRUCTURE_TYPE_SHADER_DESCRIPTOR_SET_AND_BINDING_MAPPING_INFO_EXT };
	mappingInfo.mappingCount = static_cast<uint32_t>(mappings.size());
	mappingInfo.pMappings = mappings.data();

	//Lambda that defines a shader stage
	auto stageInfo = [&](VkShaderStageFlagBits flag, const char *entry) {
		VkPipelineShaderStageCreateInfo info{ .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO };
		info.pNext = &mappingInfo;
		info.stage = flag;
		info.module = modulePathtracer;
		info.pName = entry;
		return info;
		};

	std::array stages = {
		stageInfo(VK_SHADER_STAGE_RAYGEN_BIT_KHR, "rayGeneration"),
		stageInfo(VK_SHADER_STAGE_MISS_BIT_KHR, "miss"),
		stageInfo(VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR, "closestHit"),
		stageInfo(VK_SHADER_STAGE_ANY_HIT_BIT_KHR, "anyHit")
		};

	//A VkRayTracingShaderGroupTypeKHR bundles together related ray tracing shader stages
	auto group = [](VkRayTracingShaderGroupTypeKHR type, uint32_t general, uint32_t closestHit, uint32_t anyHit) {
		VkRayTracingShaderGroupCreateInfoKHR info{ .sType = VK_STRUCTURE_TYPE_RAY_TRACING_SHADER_GROUP_CREATE_INFO_KHR };
		info.type = type;
		info.generalShader = general;
		info.closestHitShader = closestHit;
		info.anyHitShader = anyHit;
		info.intersectionShader = VK_SHADER_UNUSED_KHR; //Apparently this is for custom procedural geometry/non-triangular primitives...
		return info;
		};

	//General is for standalone shaders that don't directly participate in a geometry hit/miss lookup
	//Triangle hit is pretty true to the name.
	std::array groups = {
		group(VK_RAY_TRACING_SHADER_GROUP_TYPE_GENERAL_KHR, 0, VK_SHADER_UNUSED_KHR, VK_SHADER_UNUSED_KHR), //Set the ray generation shader
		group(VK_RAY_TRACING_SHADER_GROUP_TYPE_GENERAL_KHR, 1, VK_SHADER_UNUSED_KHR, VK_SHADER_UNUSED_KHR), //Set the miss shader
		group(VK_RAY_TRACING_SHADER_GROUP_TYPE_TRIANGLES_HIT_GROUP_KHR, VK_SHADER_UNUSED_KHR, 2, VK_SHADER_UNUSED_KHR), //Set the closest and any hit shaders
	};

	VkPipelineCreateFlags2CreateInfo flags{.sType = VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO};
	flags.flags = VK_PIPELINE_CREATE_2_DESCRIPTOR_HEAP_BIT_EXT;

	VkRayTracingPipelineCreateInfoKHR pipelineInfo{ .sType = VK_STRUCTURE_TYPE_RAY_TRACING_PIPELINE_CREATE_INFO_KHR };
	pipelineInfo.pNext = &flags;
	pipelineInfo.stageCount = stages.size();
	pipelineInfo.pStages = stages.data();
	pipelineInfo.groupCount = groups.size();
	pipelineInfo.pGroups = groups.data();
	pipelineInfo.maxPipelineRayRecursionDepth = 2;
	pipelineInfo.layout = VK_NULL_HANDLE; //We're using descriptor heaps

	VK_CHECK(_dispatchTable.createRayTracingPipelinesKHR(VK_NULL_HANDLE, VK_NULL_HANDLE, 1, &pipelineInfo, nullptr, &_pipelinePathtracer));

	vkDestroyShaderModule(_device, modulePathtracer, nullptr);

	_deletionQueue.push([this]() {vkDestroyPipeline(_device, _pipelinePathtracer, nullptr); });

	//Create the shader binding table
	auto &rt = _deviceProperties.rtProperties;
	uint32_t handleSize = rt.shaderGroupHandleSize;
	VkDeviceSize handleStride = util::alignUp(handleSize, rt.shaderGroupHandleAlignment);

	_rayGenerationRegion.stride = util::alignUp(handleStride, rt.shaderGroupBaseAlignment);
	_rayGenerationRegion.size = _rayGenerationRegion.stride;

	_missRegion.stride = handleStride;
	_missRegion.size = util::alignUp(handleStride, rt.shaderGroupBaseAlignment);

	_hitRegion.stride = handleStride;
	_hitRegion.size = util::alignUp(handleStride, rt.shaderGroupBaseAlignment);

	std::vector<uint8_t> handles(groups.size() * handleSize);
	VK_CHECK(_dispatchTable.getRayTracingShaderGroupHandlesKHR(_pipelinePathtracer, 0, groups.size(), handles.size(), handles.data()));

	_sbtBuffer = _allocator.createBuffer(_rayGenerationRegion.size + _missRegion.size + _hitRegion.size + _callRegion.size,
		VK_BUFFER_USAGE_SHADER_BINDING_TABLE_BIT_KHR, VMA_MEMORY_USAGE_CPU_TO_GPU, true, rt.shaderGroupBaseAlignment);

	//Write the handles into the shader binding table
	//Shaders hold records (handles and data), where handles reference groups (bundled shaders called together)
	uint8_t *sbt = reinterpret_cast<uint8_t *> (_sbtBuffer.info.pMappedData);
	memcpy(sbt, handles.data() + 0 * handleSize, handleSize);
	memcpy(sbt + _rayGenerationRegion.size, handles.data() + 1 * handleSize, handleSize);
	memcpy(sbt + _rayGenerationRegion.size + _missRegion.size, handles.data() + 2 * handleSize, handleSize);
	_allocator.flush(_sbtBuffer);

	_rayGenerationRegion.deviceAddress = _sbtBuffer.address;
	_missRegion.deviceAddress = _sbtBuffer.address + _rayGenerationRegion.size;
	_hitRegion.deviceAddress = _sbtBuffer.address + _rayGenerationRegion.size + _missRegion.size;
	_deletionQueue.push([this]() { _allocator.destroyBuffer(_sbtBuffer); });
}

void Engine::initPipelineUpdate() {
	//Initialize Vulkan raytracing objects

	VkShaderModule moduleUpdate = util::loadShaderModule("./build/shaders/sparse.spv", _device);

	VkDeviceSize imageStride = _imageHeapLayout.stride;
	constexpr uint32_t imageSetOffset = offsetof(PushDataSharc, pathtracer) + offsetof(PushConstantsPathtracer, imageSet);

	//Create the bindings for the resources
	std::array mappings = {
		frameImageMapping(0, 0, VK_SPIRV_RESOURCE_TYPE_READ_WRITE_IMAGE_BIT_EXT, imageSetOffset, 0 * imageStride, imageStride), //Radiance-score
		heapMapping(1, 0, VK_SPIRV_RESOURCE_TYPE_SAMPLED_IMAGE_BIT_EXT, (ENGINE_IMAGES + MAX_SWAPCHAIN_SIZE + HDR_IMAGES) * imageStride, imageStride), //Scene images
		heapMapping(2, 0, VK_SPIRV_RESOURCE_TYPE_SAMPLER_BIT_EXT, 0, _samplerHeapLayout.stride), //Samplers
		pushAddressMapping(3, 0, VK_SPIRV_RESOURCE_TYPE_ACCELERATION_STRUCTURE_BIT_EXT, offsetof(PushDataSharc, pathtracer) + offsetof(PushConstantsPathtracer, tlas)), //Tlas
		heapMapping(4, 0, VK_SPIRV_RESOURCE_TYPE_SAMPLED_IMAGE_BIT_EXT, (ENGINE_IMAGES + MAX_SWAPCHAIN_SIZE) * imageStride, imageStride), //Hdr image
		pushAddressMapping(5, 0, VK_SPIRV_RESOURCE_TYPE_READ_WRITE_STORAGE_BUFFER_BIT_EXT, offsetof(PushDataSharc, hashEntriesAddress)),
		pushAddressMapping(6, 0, VK_SPIRV_RESOURCE_TYPE_READ_WRITE_STORAGE_BUFFER_BIT_EXT, offsetof(PushDataSharc, accumulationAddress)),
		pushAddressMapping(7, 0, VK_SPIRV_RESOURCE_TYPE_READ_WRITE_STORAGE_BUFFER_BIT_EXT, offsetof(PushDataSharc, resolvedAddress)),
		pushAddressMapping(8, 0, VK_SPIRV_RESOURCE_TYPE_READ_ONLY_STORAGE_BUFFER_BIT_EXT, offsetof(PushDataSharc, configAddress)),
		pushAddressMapping(9, 0, VK_SPIRV_RESOURCE_TYPE_READ_WRITE_STORAGE_BUFFER_BIT_EXT, offsetof(PushDataSharc, lockAddress)),
		frameImageMapping(0, 1, VK_SPIRV_RESOURCE_TYPE_SAMPLED_IMAGE_BIT_EXT, imageSetOffset, 1 * imageStride, imageStride), //Albedo-emission
		frameImageMapping(1, 1, VK_SPIRV_RESOURCE_TYPE_SAMPLED_IMAGE_BIT_EXT, imageSetOffset, 2 * imageStride, imageStride), //Metallic, transmission, IOR
		frameImageMapping(2, 1, VK_SPIRV_RESOURCE_TYPE_SAMPLED_IMAGE_BIT_EXT, imageSetOffset, 3 * imageStride, imageStride), //Linear depth
		frameImageMapping(3, 1, VK_SPIRV_RESOURCE_TYPE_SAMPLED_IMAGE_BIT_EXT, imageSetOffset, 4 * imageStride, imageStride), //Normal/roughness
		frameImageMapping(4, 1, VK_SPIRV_RESOURCE_TYPE_SAMPLED_IMAGE_BIT_EXT, imageSetOffset, 5 * imageStride, imageStride), //Motion vectors
	};

	VkShaderDescriptorSetAndBindingMappingInfoEXT mappingInfo{ .sType = VK_STRUCTURE_TYPE_SHADER_DESCRIPTOR_SET_AND_BINDING_MAPPING_INFO_EXT };
	mappingInfo.mappingCount = static_cast<uint32_t>(mappings.size());
	mappingInfo.pMappings = mappings.data();

	//Lambda that defines a shader stage
	auto stageInfo = [&](VkShaderStageFlagBits flag, const char *entry) {
		VkPipelineShaderStageCreateInfo info{ .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO };
		info.pNext = &mappingInfo;
		info.stage = flag;
		info.module = moduleUpdate;
		info.pName = entry;
		return info;
		};

	std::array stages = {
		stageInfo(VK_SHADER_STAGE_RAYGEN_BIT_KHR, "rayGeneration"),
		stageInfo(VK_SHADER_STAGE_MISS_BIT_KHR, "miss"),
		stageInfo(VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR, "closestHit"),
		stageInfo(VK_SHADER_STAGE_ANY_HIT_BIT_KHR, "anyHit")
		};

	//A VkRayTracingShaderGroupTypeKHR bundles together related ray tracing shader stages
	auto group = [](VkRayTracingShaderGroupTypeKHR type, uint32_t general, uint32_t closestHit, uint32_t anyHit) {
		VkRayTracingShaderGroupCreateInfoKHR info{ .sType = VK_STRUCTURE_TYPE_RAY_TRACING_SHADER_GROUP_CREATE_INFO_KHR };
		info.type = type;
		info.generalShader = general;
		info.closestHitShader = closestHit;
		info.anyHitShader = anyHit;
		info.intersectionShader = VK_SHADER_UNUSED_KHR; //Apparently this is for custom procedural geometry/non-triangular primitives...
		return info;
		};

	//General is for standalone shaders that don't directly participate in a geometry hit/miss lookup
	//Triangle hit is pretty true to the name.
	std::array groups = {
		group(VK_RAY_TRACING_SHADER_GROUP_TYPE_GENERAL_KHR, 0, VK_SHADER_UNUSED_KHR, VK_SHADER_UNUSED_KHR), //Set the ray generation shader
		group(VK_RAY_TRACING_SHADER_GROUP_TYPE_GENERAL_KHR, 1, VK_SHADER_UNUSED_KHR, VK_SHADER_UNUSED_KHR), //Set the miss shader
		group(VK_RAY_TRACING_SHADER_GROUP_TYPE_TRIANGLES_HIT_GROUP_KHR, VK_SHADER_UNUSED_KHR, 2, VK_SHADER_UNUSED_KHR), //Set the closest and any hit shaders
	};

	VkPipelineCreateFlags2CreateInfo flags{.sType = VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO};
	flags.flags = VK_PIPELINE_CREATE_2_DESCRIPTOR_HEAP_BIT_EXT;

	VkRayTracingPipelineCreateInfoKHR pipelineInfo{ .sType = VK_STRUCTURE_TYPE_RAY_TRACING_PIPELINE_CREATE_INFO_KHR };
	pipelineInfo.pNext = &flags;
	pipelineInfo.stageCount = stages.size();
	pipelineInfo.pStages = stages.data();
	pipelineInfo.groupCount = groups.size();
	pipelineInfo.pGroups = groups.data();
	pipelineInfo.maxPipelineRayRecursionDepth = 2;
	pipelineInfo.layout = VK_NULL_HANDLE; //We're using descriptor heaps

	VK_CHECK(_dispatchTable.createRayTracingPipelinesKHR(VK_NULL_HANDLE, VK_NULL_HANDLE, 1, &pipelineInfo, nullptr, &_pipelineSharcUpdate));

	vkDestroyShaderModule(_device, moduleUpdate, nullptr);

	_deletionQueue.push([this]() {vkDestroyPipeline(_device, _pipelineSharcUpdate, nullptr); });

	//Create the shader binding table
	auto &rt = _deviceProperties.rtProperties;
	uint32_t handleSize = rt.shaderGroupHandleSize;
	VkDeviceSize handleStride = util::alignUp(handleSize, rt.shaderGroupHandleAlignment);

	_sharcUpdateRayGenerationRegion.stride = util::alignUp(handleStride, rt.shaderGroupBaseAlignment);
	_sharcUpdateRayGenerationRegion.size = _sharcUpdateRayGenerationRegion.stride;

	_sharcUpdateMissRegion.stride = handleStride;
	_sharcUpdateMissRegion.size = util::alignUp(handleStride, rt.shaderGroupBaseAlignment);

	_sharcUpdateHitRegion.stride = handleStride;
	_sharcUpdateHitRegion.size = util::alignUp(handleStride, rt.shaderGroupBaseAlignment);

	std::vector<uint8_t> handles(groups.size() * handleSize);
	VK_CHECK(_dispatchTable.getRayTracingShaderGroupHandlesKHR(_pipelineSharcUpdate, 0, groups.size(), handles.size(), handles.data()));

	_sharcUpdateSbtBuffer = _allocator.createBuffer(_sharcUpdateRayGenerationRegion.size + _sharcUpdateMissRegion.size + _sharcUpdateHitRegion.size + _sharcUpdateCallRegion.size,
		VK_BUFFER_USAGE_SHADER_BINDING_TABLE_BIT_KHR, VMA_MEMORY_USAGE_CPU_TO_GPU, true, rt.shaderGroupBaseAlignment);

	//Write the handles into the shader binding table
	//Shaders hold records (handles and data), where handles reference groups (bundled shaders called together)
	uint8_t *sbt = reinterpret_cast<uint8_t *> (_sharcUpdateSbtBuffer.info.pMappedData);
	memcpy(sbt, handles.data() + 0 * handleSize, handleSize);
	memcpy(sbt + _sharcUpdateRayGenerationRegion.size, handles.data() + 1 * handleSize, handleSize);
	memcpy(sbt + _sharcUpdateRayGenerationRegion.size + _sharcUpdateMissRegion.size, handles.data() + 2 * handleSize, handleSize);
	_allocator.flush(_sharcUpdateSbtBuffer);

	_sharcUpdateRayGenerationRegion.deviceAddress = _sharcUpdateSbtBuffer.address;
	_sharcUpdateMissRegion.deviceAddress = _sharcUpdateSbtBuffer.address + _sharcUpdateRayGenerationRegion.size;
	_sharcUpdateHitRegion.deviceAddress = _sharcUpdateSbtBuffer.address + _sharcUpdateRayGenerationRegion.size + _sharcUpdateMissRegion.size;
	_deletionQueue.push([this]() { _allocator.destroyBuffer(_sharcUpdateSbtBuffer); });
}

void Engine::createSharcBuffers() {
	const VkBufferUsageFlags usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
	_sharcHashEntries = _allocator.createBuffer(VkDeviceSize(SHARC_CAPACITY) * 8, usage, VMA_MEMORY_USAGE_GPU_ONLY, false);
	_sharcAccumulation = _allocator.createBuffer(VkDeviceSize(SHARC_CAPACITY) * 16, usage, VMA_MEMORY_USAGE_GPU_ONLY, false);
	_sharcResolved = _allocator.createBuffer(VkDeviceSize(SHARC_CAPACITY) * 16, usage, VMA_MEMORY_USAGE_GPU_ONLY, false);
	_sharcLockBuffer = _allocator.createBuffer(VkDeviceSize(SHARC_CAPACITY) * sizeof(uint32_t), usage, VMA_MEMORY_USAGE_GPU_ONLY, false);
	for (auto &frame : _frameResources) {
		frame._sharcConfigBuffer = _allocator.createBuffer(sizeof(SharcConfig), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VMA_MEMORY_USAGE_CPU_TO_GPU);
	}

	_deletionQueue.push([this]() {
		_allocator.destroyBuffer(_sharcHashEntries);
		_allocator.destroyBuffer(_sharcAccumulation);
		_allocator.destroyBuffer(_sharcResolved);
		_allocator.destroyBuffer(_sharcLockBuffer);
		for (auto &frame : _frameResources) _allocator.destroyBuffer(frame._sharcConfigBuffer);
		});

	// Hash key 0 is an empty slot. Zeroed accumulation and resolved records match.
	_allocator.immediateSubmit([&](VkCommandBuffer commandBuffer) {
		vkCmdFillBuffer(commandBuffer, _sharcHashEntries.buffer, 0, VK_WHOLE_SIZE, 0);
		vkCmdFillBuffer(commandBuffer, _sharcAccumulation.buffer, 0, VK_WHOLE_SIZE, 0);
		vkCmdFillBuffer(commandBuffer, _sharcResolved.buffer, 0, VK_WHOLE_SIZE, 0);
		vkCmdFillBuffer(commandBuffer, _sharcLockBuffer.buffer, 0, VK_WHOLE_SIZE, 0);

		// Make the initial clears visible to the first update/resolve dispatches.
		VkMemoryBarrier2 barrier{ .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2 };
		barrier.srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
		barrier.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
		barrier.dstStageMask = VK_PIPELINE_STAGE_2_RAY_TRACING_SHADER_BIT_KHR | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
		barrier.dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
		VkDependencyInfo dependency{ .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO };
		dependency.memoryBarrierCount = 1;
		dependency.pMemoryBarriers = &barrier;
		vkCmdPipelineBarrier2(commandBuffer, &dependency);
		});
}

void Engine::updateSharc(VkCommandBuffer commandBuffer) {
#if DEBUG_LABELS
	VkDebugUtilsLabelEXT depthLabel{ .sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_LABEL_EXT };
	depthLabel.pLabelName = "Sparse pass";

	_dispatchTable.cmdBeginDebugUtilsLabelEXT(commandBuffer, &depthLabel);
#endif
	auto &configBuffer = getCurrFrame()._sharcConfigBuffer;

	PushDataSharc push{};
	push.pathtracer = _pcpt;
	push.hashEntriesAddress = _sharcHashEntries.address;
	push.accumulationAddress = _sharcAccumulation.address;
	push.resolvedAddress = _sharcResolved.address;
	push.configAddress = configBuffer.address;
	push.lockAddress = _sharcLockBuffer.address;

	vkCmdBindPipeline(commandBuffer, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR, _pipelineSharcUpdate);
	VkPushDataInfoEXT pushData{ .sType = VK_STRUCTURE_TYPE_PUSH_DATA_INFO_EXT };
	pushData.data = { &push, sizeof(push) };
	_dispatchTable.cmdPushDataEXT(commandBuffer, &pushData);

	// Sparse pathtracing dispatch (OLD)
	// _dispatchTable.cmdTraceRaysKHR(commandBuffer, &_sharcUpdateRayGenerationRegion, &_sharcUpdateMissRegion, &_sharcUpdateHitRegion, &_sharcUpdateCallRegion,
	// 	(_renderExtent.width + SHARC_UPDATE_TILE_SIZE - 1) / SHARC_UPDATE_TILE_SIZE,
	// 	(_renderExtent.height + SHARC_UPDATE_TILE_SIZE - 1) / SHARC_UPDATE_TILE_SIZE, 1);

	// Sparse pathtracing dispatch (NEW, with selection.slang)
	assert(_pcpt.firstBounce != 0 && _pcpt.sparsePixels != 0);
	uint32_t maxSparse = std::min<uint32_t>(_renderExtent.width * _renderExtent.height, SPARSE_PIXEL_CAPACITY);
	_dispatchTable.cmdTraceRaysKHR(commandBuffer, &_sharcUpdateRayGenerationRegion, &_sharcUpdateMissRegion, &_sharcUpdateHitRegion, &_sharcUpdateCallRegion,
		maxSparse, 1, 1);

#if DEBUG_LABELS
	_dispatchTable.cmdEndDebugUtilsLabelEXT(commandBuffer);
#endif
}

void Engine::initPipelineResolve() {
	VkShaderModule moduleResolve = util::loadShaderModule("./build/shaders/resolve.spv", _device);

	std::array mappings = {
		pushAddressMapping(0, 0, VK_SPIRV_RESOURCE_TYPE_READ_WRITE_STORAGE_BUFFER_BIT_EXT, offsetof(PushConstantsResolve, hashEntriesAddress)),
		pushAddressMapping(1, 0, VK_SPIRV_RESOURCE_TYPE_READ_WRITE_STORAGE_BUFFER_BIT_EXT, offsetof(PushConstantsResolve, accumulationAddress)),
		pushAddressMapping(2, 0, VK_SPIRV_RESOURCE_TYPE_READ_WRITE_STORAGE_BUFFER_BIT_EXT, offsetof(PushConstantsResolve, resolvedAddress))
	};

	VkShaderDescriptorSetAndBindingMappingInfoEXT mappingInfo{ .sType = VK_STRUCTURE_TYPE_SHADER_DESCRIPTOR_SET_AND_BINDING_MAPPING_INFO_EXT };
	mappingInfo.mappingCount = static_cast<uint32_t>(mappings.size());
	mappingInfo.pMappings = mappings.data();

	VkPipelineCreateFlags2CreateInfo flags{ .sType = VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO };
	flags.flags = VK_PIPELINE_CREATE_2_DESCRIPTOR_HEAP_BIT_EXT;

	VkPipelineShaderStageCreateInfo shaderStage{ .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO };
	shaderStage.pNext = &mappingInfo;
	shaderStage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
	shaderStage.module = moduleResolve;
	shaderStage.pName = "main";

	VkComputePipelineCreateInfo pipelineInfo{ .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO };
	pipelineInfo.pNext = &flags;
	pipelineInfo.stage = shaderStage;
	pipelineInfo.layout = VK_NULL_HANDLE;

	VK_CHECK(vkCreateComputePipelines(_device, VK_NULL_HANDLE, 1, &pipelineInfo, nullptr, &_pipelineResolve));

	vkDestroyShaderModule(_device, moduleResolve, nullptr);

	_deletionQueue.push([this]() { vkDestroyPipeline(_device, _pipelineResolve, nullptr); });
}

void Engine::initPipelineDownrez() {
	VkShaderModule moduleDownrez = util::loadShaderModule("./build/shaders/downrez.spv", _device);

	// downrez.slang takes device pointers in the push constant, so it has no descriptor bindings.
	VkShaderDescriptorSetAndBindingMappingInfoEXT mappingInfo{ .sType = VK_STRUCTURE_TYPE_SHADER_DESCRIPTOR_SET_AND_BINDING_MAPPING_INFO_EXT };
	mappingInfo.mappingCount = 0;
	mappingInfo.pMappings = nullptr;

	VkPipelineCreateFlags2CreateInfo flags{ .sType = VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO };
	flags.flags = VK_PIPELINE_CREATE_2_DESCRIPTOR_HEAP_BIT_EXT;

	VkPipelineShaderStageCreateInfo shaderStage{ .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO };
	shaderStage.pNext = &mappingInfo;
	shaderStage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
	shaderStage.module = moduleDownrez;
	shaderStage.pName = "main";

	VkComputePipelineCreateInfo pipelineInfo{ .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO };
	pipelineInfo.pNext = &flags;
	pipelineInfo.stage = shaderStage;
	pipelineInfo.layout = VK_NULL_HANDLE;

	VK_CHECK(vkCreateComputePipelines(_device, VK_NULL_HANDLE, 1, &pipelineInfo, nullptr, &_pipelineDownrez));

	vkDestroyShaderModule(_device, moduleDownrez, nullptr);

	_deletionQueue.push([this]() { vkDestroyPipeline(_device, _pipelineDownrez, nullptr); });
}

void Engine::downrezHashMap(VkCommandBuffer commandBuffer, HashMap& hashmap) {
	constexpr size_t bufferCount = 7;
#if DEBUG_LABELS
	VkDebugUtilsLabelEXT depthLabel{ .sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_LABEL_EXT };
	depthLabel.pLabelName = "Hash map downrez";

	_dispatchTable.cmdBeginDebugUtilsLabelEXT(commandBuffer, &depthLabel);
#endif

	const std::array<VkBuffer, bufferCount> buffers = {
		hashmap.radianceBuffer.buffer,
		hashmap.countBuffer.buffer,
		hashmap.childAddressBuffer.buffer,
		hashmap.downrezLists[0].buffer,
		hashmap.downrezLists[1].buffer,
		hashmap.downrezLayerBuffers[0].buffer,
		hashmap.downrezLayerBuffers[1].buffer,
	};

	// updateSharc may have written the hash map, and each dispatch appends the next
	// coarser layer. The following pass has to see those writes.
	auto barrier = [&](VkPipelineStageFlags2 srcStage, VkAccessFlags2 srcAccess,
		VkPipelineStageFlags2 dstStage, VkAccessFlags2 dstAccess) {
			std::array<VkBufferMemoryBarrier2, bufferCount> barriers{};
			for (size_t i = 0; i < buffers.size(); ++i) {
				barriers[i].sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2;
				barriers[i].srcStageMask = srcStage;
				barriers[i].srcAccessMask = srcAccess;
				barriers[i].dstStageMask = dstStage;
				barriers[i].dstAccessMask = dstAccess;
				barriers[i].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
				barriers[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
				barriers[i].buffer = buffers[i];
				barriers[i].size = VK_WHOLE_SIZE;
			}

			VkDependencyInfo dependency{ .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO };
			dependency.bufferMemoryBarrierCount = static_cast<uint32_t>(barriers.size());
			dependency.pBufferMemoryBarriers = barriers.data();
			vkCmdPipelineBarrier2(commandBuffer, &dependency);
		};

	vkCmdBindPipeline(commandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE, _pipelineDownrez);

	// Layer 0 holds the finest LOD. Ping-pong until those voxels have been folded up to MAX_LOD.
	uint32_t curr = 0;
	for (int lod = HASHMAP_MIN_LOD; lod < HASHMAP_MAX_LOD; ++lod) {
		const uint32_t next = curr ^ 1u;

		barrier(
			VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_RAY_TRACING_SHADER_BIT_KHR,
			VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
			VK_PIPELINE_STAGE_2_TRANSFER_BIT,
			VK_ACCESS_2_TRANSFER_WRITE_BIT);

		// The shader comment: the next layer's counter is zeroed before the dispatch.
		vkCmdFillBuffer(commandBuffer, hashmap.downrezLayerBuffers[next].buffer, offsetof(DownrezLayer, size), sizeof(uint32_t), 0);

		barrier(
			VK_PIPELINE_STAGE_2_TRANSFER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_RAY_TRACING_SHADER_BIT_KHR,
			VK_ACCESS_2_TRANSFER_WRITE_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
			VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
			VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);

		PushConstantsDownrez pc{};
		pc.hashMap = hashmap.hashMapUniformBuffer.address;
		pc.currLayer = hashmap.downrezLayerBuffers[curr].address;
		pc.nextLayer = hashmap.downrezLayerBuffers[next].address;

		VkPushDataInfoEXT pushData{ .sType = VK_STRUCTURE_TYPE_PUSH_DATA_INFO_EXT };
		pushData.offset = 0;
		pushData.data = { &pc, sizeof(pc) };
		_dispatchTable.cmdPushDataEXT(commandBuffer, &pushData);

		// The layer length lives on the GPU, so launch the full list and let the shader discard the tail.
		const uint32_t groups = (static_cast<uint32_t>(LIST_SIZE) + DOWNREZ_BLOCK_SIZE - 1) / DOWNREZ_BLOCK_SIZE;
		vkCmdDispatch(commandBuffer, groups, 1, 1);

		curr = next;
	}

	barrier(
		VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
		VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
		VK_PIPELINE_STAGE_2_RAY_TRACING_SHADER_BIT_KHR | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
		VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);

#if DEBUG_LABELS
	_dispatchTable.cmdEndDebugUtilsLabelEXT(commandBuffer);
#endif
}

void Engine::resolveSharc(VkCommandBuffer commandBuffer) {
#if DEBUG_LABELS
	VkDebugUtilsLabelEXT depthLabel{ .sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_LABEL_EXT };
	depthLabel.pLabelName = "SHaRC Resolve Pass";

	_dispatchTable.cmdBeginDebugUtilsLabelEXT(commandBuffer, &depthLabel);
#endif

	const glm::vec3 cameraPosition = _cameraData.camPos;
	if (!_sharcCameraInitialized) {
		_sharcCameraPositionPrev = cameraPosition;
		_sharcCameraInitialized = true;
	}

	const std::array<VkBuffer, 3> cacheBuffers = {
		_sharcHashEntries.buffer,
		_sharcAccumulation.buffer,
		_sharcResolved.buffer
	};

	// Update (ray tracing) writes the cache before this dispatch. The render pass
	// reads the resolved records afterwards. Both sides are still stubs, so the
	// barriers are what keeps those passes ordered once they land in this buffer.
	auto cacheDependency = [&](VkPipelineStageFlags2 srcStage, VkAccessFlags2 srcAccess,
		VkPipelineStageFlags2 dstStage, VkAccessFlags2 dstAccess) {
			std::array<VkBufferMemoryBarrier2, 3> barriers{};
			for (size_t i = 0; i < cacheBuffers.size(); ++i) {
				barriers[i].sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2;
				barriers[i].srcStageMask = srcStage;
				barriers[i].srcAccessMask = srcAccess;
				barriers[i].dstStageMask = dstStage;
				barriers[i].dstAccessMask = dstAccess;
				barriers[i].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
				barriers[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
				barriers[i].buffer = cacheBuffers[i];
				barriers[i].size = VK_WHOLE_SIZE;
			}

			VkDependencyInfo dependency{ .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO };
			dependency.bufferMemoryBarrierCount = static_cast<uint32_t>(barriers.size());
			dependency.pBufferMemoryBarriers = barriers.data();
			vkCmdPipelineBarrier2(commandBuffer, &dependency);
		};

	cacheDependency(
		VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_RAY_TRACING_SHADER_BIT_KHR,
		VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
		VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
		VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);

	PushConstantsResolve pc{};
	pc.cameraPosition = cameraPosition;
	pc.logarithmBase = SHARC_LOGARITHM_BASE;
	pc.sceneScale = _sharcSceneScale;
	pc.levelBias = SHARC_LEVEL_BIAS;
	pc.cameraPositionPrev = _sharcCameraPositionPrev;
	pc.radianceScale = SHARC_RADIANCE_SCALE;
	pc.hashEntriesAddress = _sharcHashEntries.address;
	pc.accumulationAddress = _sharcAccumulation.address;
	pc.resolvedAddress = _sharcResolved.address;
	pc.capacity = SHARC_CAPACITY;
	pc.accumulationFrameNum = _sharcAccumulationFrameNum;
	pc.responsiveFrameNum = _sharcAccumulationFrameNum;
	pc.staleFrameNumMax = _sharcStaleFrameNumMax;
	pc.frameIndex = _totalFrames;

	vkCmdBindPipeline(commandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE, _pipelineResolve);

	VkPushDataInfoEXT pushData{ .sType = VK_STRUCTURE_TYPE_PUSH_DATA_INFO_EXT };
	pushData.offset = 0;
	pushData.data = { &pc, sizeof(PushConstantsResolve) };
	_dispatchTable.cmdPushDataEXT(commandBuffer, &pushData);

	const uint32_t groups = (SHARC_CAPACITY + SHARC_RESOLVE_BLOCK_SIZE - 1) / SHARC_RESOLVE_BLOCK_SIZE;
	vkCmdDispatch(commandBuffer, groups, 1, 1);

	cacheDependency(
		VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
		VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
		VK_PIPELINE_STAGE_2_RAY_TRACING_SHADER_BIT_KHR | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
		VK_ACCESS_2_SHADER_STORAGE_READ_BIT);

	_sharcCameraPositionPrev = cameraPosition;

#if DEBUG_LABELS
	_dispatchTable.cmdEndDebugUtilsLabelEXT(commandBuffer);
#endif
}

void Engine::initPipelineRaster() {
	VkDeviceSize imageStride = _imageHeapLayout.stride;

	//BUILD THE DEPTH PREPASS PIPELINE
	//A lot of this involves configuring all of the various fixed pipeline stages
	VkShaderModule moduleDepth = util::loadShaderModule("./build/shaders/depth.spv", _device);

	std::vector<VkPipelineShaderStageCreateInfo> shaderStagesDepth = {
		init::pipelineShaderStageCreateInfo(VK_SHADER_STAGE_VERTEX_BIT, moduleDepth, "vertMain"), //Fragment skipped because we're just writing depth
	};

	//Tell Vulkan how to interpret the geometry data into primitives
	VkPipelineInputAssemblyStateCreateInfo inputAssembly{.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
	inputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
	
	//Tell Vulkan how to rasterize
	VkPipelineRasterizationStateCreateInfo rasterizer{.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
	rasterizer.polygonMode = VK_POLYGON_MODE_FILL;
	rasterizer.lineWidth = 1.f;
	rasterizer.cullMode = VK_CULL_MODE_NONE;
	rasterizer.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;

	//Disable MSAA
	VkPipelineMultisampleStateCreateInfo multisampling{ .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
	multisampling.sampleShadingEnable = VK_FALSE;
	multisampling.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
	multisampling.minSampleShading = 1.0f;
	multisampling.pSampleMask = nullptr;
	multisampling.alphaToCoverageEnable = VK_FALSE;
	multisampling.alphaToOneEnable = VK_FALSE;

	//Ordinarily we'd create a pipeline layout, but that changes with the use of descriptor heaps

	VkPipelineCreateFlags2CreateInfo flags{ .sType = VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO };
	flags.flags = VK_PIPELINE_CREATE_2_DESCRIPTOR_HEAP_BIT_EXT;

	//Configure the depth stencil (basically, depth testing info)
	VkPipelineDepthStencilStateCreateInfo depthStencil{ .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO };
	depthStencil.depthTestEnable = VK_TRUE;
	depthStencil.depthWriteEnable = VK_TRUE;
	depthStencil.depthCompareOp = VK_COMPARE_OP_LESS_OR_EQUAL;
	depthStencil.depthBoundsTestEnable = VK_FALSE;
	depthStencil.stencilTestEnable = VK_FALSE;
	depthStencil.front = {};
	depthStencil.back = {};
	depthStencil.minDepthBounds = 0.f;
	depthStencil.maxDepthBounds = 1.f;

	//No color attachments for the depth prepass
	VkPipelineRenderingCreateInfo renderInfo{ .sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO };
	renderInfo.pNext = &flags;
	renderInfo.colorAttachmentCount = 0;
	renderInfo.pColorAttachmentFormats = nullptr;

	renderInfo.depthAttachmentFormat = VK_FORMAT_D32_SFLOAT;

	//Required to pass this in, but we aren't using it, so we'll leave it blank
	VkPipelineVertexInputStateCreateInfo vertexInputInfo{ .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };

	//We will dynamically set the viewport and scissor
	VkPipelineViewportStateCreateInfo viewportState{ .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
	viewportState.viewportCount = 1;
	viewportState.scissorCount = 1;

	std::array state = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
	VkPipelineDynamicStateCreateInfo dynamicInfo{ .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
	dynamicInfo.dynamicStateCount = state.size();
	dynamicInfo.pDynamicStates = state.data();

	VkGraphicsPipelineCreateInfo depthPipelineInfo{ .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
	depthPipelineInfo.pNext = &renderInfo;
	depthPipelineInfo.stageCount = shaderStagesDepth.size();
	depthPipelineInfo.pStages = shaderStagesDepth.data();
	depthPipelineInfo.pVertexInputState = &vertexInputInfo;
	depthPipelineInfo.pInputAssemblyState = &inputAssembly;
	depthPipelineInfo.pViewportState = &viewportState;
	depthPipelineInfo.pRasterizationState = &rasterizer;
	depthPipelineInfo.pMultisampleState = &multisampling;
	depthPipelineInfo.pDepthStencilState = &depthStencil;
	depthPipelineInfo.layout = nullptr; //Using descriptor heaps, so we don't use a pipeline layout
	depthPipelineInfo.pColorBlendState = nullptr;
	depthPipelineInfo.pDynamicState = &dynamicInfo;

	//Call vkBuildGraphicsPipelines
	//TODO: Probably not something worth thinking about too much, but I wonder if it'd be more efficient to build both pipelines at once...
	VK_CHECK(vkCreateGraphicsPipelines(_device, VK_NULL_HANDLE, 1, &depthPipelineInfo, nullptr, &_pipelineDepth));

	//Clean up after yourself, kiddos
	vkDestroyShaderModule(_device, moduleDepth, nullptr);
	
	//Since building pipelines is synchronous, we can reuse the structs

	//Add in the color attachment info for the raster (Gbuffer) pass
	VkFormat colorAttachmentFormat = VK_FORMAT_R8G8B8A8_UNORM;

	std::array colorAttachmentFormats = {
		FRAME_IMAGE_FORMATS[1], //Albedo-emission
		FRAME_IMAGE_FORMATS[2], //Metallic, emission, IOR
		FRAME_IMAGE_FORMATS[3], //Linear depth
		FRAME_IMAGE_FORMATS[4], //Normal-roughness
		FRAME_IMAGE_FORMATS[5], //Motion vectors
	};

	renderInfo.colorAttachmentCount = colorAttachmentFormats.size();
	renderInfo.pColorAttachmentFormats = colorAttachmentFormats.data();

	//Specify color blending here, as we didn't need to for the depth prepress
	VkPipelineColorBlendAttachmentState colorBlendAttachment{};
	colorBlendAttachment.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
	colorBlendAttachment.blendEnable = VK_FALSE;

	std::array<VkPipelineColorBlendAttachmentState, colorAttachmentFormats.size()> colorBlendAttachments;
	colorBlendAttachments.fill(colorBlendAttachment);

	VkPipelineColorBlendStateCreateInfo colorBlending{.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
	colorBlending.logicOpEnable = VK_FALSE; //Don't use bitwise color blending operations
	colorBlending.logicOp = VK_LOGIC_OP_COPY;
	colorBlending.attachmentCount = colorBlendAttachments.size();
	colorBlending.pAttachments = colorBlendAttachments.data();

	//Disable writing for the depth stencil
	depthStencil.depthWriteEnable = VK_FALSE;

	//BUILD THE MAIN RASTER (GBUFFER) PIPELINE
	VkShaderModule moduleRaster = util::loadShaderModule("./build/shaders/raster.spv", _device);

	std::vector<VkPipelineShaderStageCreateInfo> shaderStagesRaster = {
		init::pipelineShaderStageCreateInfo(VK_SHADER_STAGE_VERTEX_BIT, moduleRaster, "vertMain"),
		init::pipelineShaderStageCreateInfo(VK_SHADER_STAGE_FRAGMENT_BIT, moduleRaster, "fragMain")
	};

	//TODO: Might have to change this for per frame resources
	//Fun fact: since there are only 2 heaps at a time, Vulkan works out which heap a binding comes from by the type
	std::array mappingsRaster = {
		heapMapping(0, 0, VK_SPIRV_RESOURCE_TYPE_READ_WRITE_IMAGE_BIT_EXT, 0 * imageStride, imageStride),
		heapMapping(1, 0, VK_SPIRV_RESOURCE_TYPE_SAMPLED_IMAGE_BIT_EXT, (ENGINE_IMAGES + MAX_SWAPCHAIN_SIZE + HDR_IMAGES) * imageStride, imageStride),
		heapMapping(2, 0, VK_SPIRV_RESOURCE_TYPE_SAMPLER_BIT_EXT, 0, _samplerHeapLayout.stride)
	};

	VkShaderDescriptorSetAndBindingMappingInfoEXT mappingInfo{ .sType = VK_STRUCTURE_TYPE_SHADER_DESCRIPTOR_SET_AND_BINDING_MAPPING_INFO_EXT };
	mappingInfo.mappingCount = mappingsRaster.size();
	mappingInfo.pMappings = mappingsRaster.data();

	//Point the raster pass to the info it needs for the bindings
	shaderStagesRaster[1].pNext = &mappingInfo;
	
	VkGraphicsPipelineCreateInfo rasterPipelineInfo{.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
	rasterPipelineInfo.pNext = &renderInfo;
	rasterPipelineInfo.stageCount = shaderStagesRaster.size();
	rasterPipelineInfo.pStages = shaderStagesRaster.data();
	rasterPipelineInfo.pVertexInputState = &vertexInputInfo;
	rasterPipelineInfo.pInputAssemblyState = &inputAssembly;
	rasterPipelineInfo.pViewportState = &viewportState;
	rasterPipelineInfo.pRasterizationState = &rasterizer;
	rasterPipelineInfo.pMultisampleState = &multisampling;
	rasterPipelineInfo.pDepthStencilState = &depthStencil;
	rasterPipelineInfo.layout = nullptr; //Using descriptor heaps, so we don't use a pipeline layout
	rasterPipelineInfo.pColorBlendState = &colorBlending;
	rasterPipelineInfo.pDynamicState = &dynamicInfo;

	VK_CHECK(vkCreateGraphicsPipelines(_device, VK_NULL_HANDLE, 1, &rasterPipelineInfo, nullptr, &_pipelineRaster));

	vkDestroyShaderModule(_device, moduleRaster, nullptr);

	_deletionQueue.push([this]() {
		vkDestroyPipeline(_device, _pipelineDepth, nullptr);
		vkDestroyPipeline(_device, _pipelineRaster, nullptr);
		});
}

void Engine::initPipelinePost() {
	VkShaderModule modulePost = util::loadShaderModule("./build/shaders/post.spv", _device);

	VkDeviceSize imageStride = _imageHeapLayout.stride;

	std::array mappings = {
	frameImageMapping(0, 0, VK_SPIRV_RESOURCE_TYPE_READ_WRITE_IMAGE_BIT_EXT, offsetof(PushConstantsPost, imageSet), 0 * imageStride, imageStride), //Radiance-score
	heapMapping(1, 0, VK_SPIRV_RESOURCE_TYPE_READ_WRITE_IMAGE_BIT_EXT, ENGINE_IMAGES * imageStride, imageStride)
	};

	VkShaderDescriptorSetAndBindingMappingInfoEXT mappingInfo{ .sType = VK_STRUCTURE_TYPE_SHADER_DESCRIPTOR_SET_AND_BINDING_MAPPING_INFO_EXT };
	mappingInfo.mappingCount = mappings.size();
	mappingInfo.pMappings = mappings.data();

	VkPipelineCreateFlags2CreateInfo flags{ .sType = VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO };
	flags.flags = VK_PIPELINE_CREATE_2_DESCRIPTOR_HEAP_BIT_EXT;

	VkPipelineShaderStageCreateInfo shaderStage{ .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO };
	shaderStage.pNext = &mappingInfo;
	shaderStage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
	shaderStage.module = modulePost;
	shaderStage.pName = "main";

	VkComputePipelineCreateInfo pipelineInfo{ .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO };
	pipelineInfo.pNext = &flags;
	pipelineInfo.stage = shaderStage;
	pipelineInfo.layout = VK_NULL_HANDLE;

	VK_CHECK(vkCreateComputePipelines(_device, VK_NULL_HANDLE, 1, &pipelineInfo, nullptr, &_pipelinePost));

	vkDestroyShaderModule(_device, modulePost, nullptr);

	_deletionQueue.push([this]() {vkDestroyPipeline(_device, _pipelinePost, nullptr); });
}

void Engine::initPipelineSelection() {
	VkShaderModule module = util::loadShaderModule("./build/shaders/selection.spv", _device);

	VkDeviceSize imageStride = _imageHeapLayout.stride;
	constexpr uint32_t imageSetOffset = offsetof(PushConstantsSelection, imageSet);

	std::array mappings = {
		frameImageMapping(0, 0, VK_SPIRV_RESOURCE_TYPE_READ_WRITE_IMAGE_BIT_EXT, imageSetOffset, 11 * imageStride, imageStride), // score
		frameImageMapping(1, 0, VK_SPIRV_RESOURCE_TYPE_SAMPLED_IMAGE_BIT_EXT,    imageSetOffset, 1 * imageStride, imageStride), // albedo-emission
		frameImageMapping(2, 0, VK_SPIRV_RESOURCE_TYPE_SAMPLED_IMAGE_BIT_EXT,    imageSetOffset, 2 * imageStride, imageStride), // metallic transmission ior
		frameImageMapping(3, 0, VK_SPIRV_RESOURCE_TYPE_SAMPLED_IMAGE_BIT_EXT,    imageSetOffset, 3 * imageStride, imageStride), // linear dpeth
		frameImageMapping(4, 0, VK_SPIRV_RESOURCE_TYPE_SAMPLED_IMAGE_BIT_EXT,    imageSetOffset, 4 * imageStride, imageStride), // nor / roughess
	};

	VkShaderDescriptorSetAndBindingMappingInfoEXT mappingInfo{ .sType = VK_STRUCTURE_TYPE_SHADER_DESCRIPTOR_SET_AND_BINDING_MAPPING_INFO_EXT };
	mappingInfo.mappingCount = mappings.size();
	mappingInfo.pMappings = mappings.data();

	VkPipelineCreateFlags2CreateInfo flags{ .sType = VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO };
	flags.flags = VK_PIPELINE_CREATE_2_DESCRIPTOR_HEAP_BIT_EXT;

	VkPipelineShaderStageCreateInfo shaderStage{ .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO };
	shaderStage.pNext = &mappingInfo;
	shaderStage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
	shaderStage.module = module;

	VkComputePipelineCreateInfo pipelineInfo{ .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO };
	pipelineInfo.pNext = &flags;
	pipelineInfo.layout = VK_NULL_HANDLE;

	shaderStage.pName = "scorePass";
	pipelineInfo.stage = shaderStage;
	VK_CHECK(vkCreateComputePipelines(_device, VK_NULL_HANDLE, 1, &pipelineInfo, nullptr, &_pipelineSelectionScore));

	shaderStage.pName = "pickPass";
	pipelineInfo.stage = shaderStage;
	VK_CHECK(vkCreateComputePipelines(_device, VK_NULL_HANDLE, 1, &pipelineInfo, nullptr, &_pipelineSelectionPick));

	vkDestroyShaderModule(_device, module, nullptr);

	_deletionQueue.push([this]() {
		vkDestroyPipeline(_device, _pipelineSelectionScore, nullptr);
		vkDestroyPipeline(_device, _pipelineSelectionPick, nullptr);
	});
}

void Engine::updateSelection(VkCommandBuffer commandBuffer) {
	auto &frame = getCurrFrame();

#if DEBUG_LABELS
	VkDebugUtilsLabelEXT depthLabel{ .sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_LABEL_EXT };
	depthLabel.pLabelName = "Selection passes";

	_dispatchTable.cmdBeginDebugUtilsLabelEXT(commandBuffer, &depthLabel);
#endif

	// memory barrier before reset in case prev frame is still using the buffers
	{
		VkMemoryBarrier2 barrier{ .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2 };
		barrier.srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_RAY_TRACING_SHADER_BIT_KHR;
		barrier.srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
		barrier.dstStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
		barrier.dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
		VkDependencyInfo dep{ .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO };
		dep.memoryBarrierCount = 1;
		dep.pMemoryBarriers = &barrier;
		vkCmdPipelineBarrier2(commandBuffer, &dep);
	}

	// reset score total & list count
	vkCmdFillBuffer(commandBuffer, frame._selectionStateBuffer.buffer, 0, sizeof(SelectionState), 0);
	vkCmdFillBuffer(commandBuffer, frame._sparsePixelBuffer.buffer, offsetof(SparsePixelList, count), sizeof(uint32_t), 0);

	// fills visible to pass A
	{
		VkMemoryBarrier2 barrier{ .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2 };
		barrier.srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
		barrier.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
		barrier.dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
		barrier.dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
		VkDependencyInfo dep{ .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO };
		dep.memoryBarrierCount = 1;
		dep.pMemoryBarriers = &barrier;
		vkCmdPipelineBarrier2(commandBuffer, &dep);
	}

	// filling push constants (used for both passes)
	PushConstantsSelection pc{};
	pc.cam = frame._cameraBuffer.address;
	pc.state = frame._selectionStateBuffer.address;
	pc.sparsePixels = frame._sparsePixelBuffer.address;
	pc.imageSize[0] = _renderExtent.width;
	pc.imageSize[1] = _renderExtent.height;
	pc.frameNum = _totalFrames;
	pc.imageSet = _totalFrames % FRAME_IMAGE_SETS;
	pc.budget = float(_renderExtent.width * _renderExtent.height) / 16.f;
	pc.firstBounce = frame._firstBounceBuffer.address;

	pc.applySpecularHeuristics = _selSpecularHeuristics ? 1u : 0u;
	pc.applyBalancing = _selBalancing ? 1u : 0u;
	pc.thresholdRate = _selThresholdRate;
	pc.mirrorMaxRate = _selMirrorMaxRate;
	pc.roughnessMaxToConsider = _selRoughnessMax;
	pc.fastNoise = _fastNoiseBuffer.address;

	VkPushDataInfoEXT pushData{ .sType = VK_STRUCTURE_TYPE_PUSH_DATA_INFO_EXT };
	pushData.offset = 0;
	pushData.data = { &pc, sizeof(pc) };

	const uint32_t groupsX = (_renderExtent.width + 7) / 8;
	const uint32_t groupsY = (_renderExtent.height + 7) / 8;

	// dispatch pass A (score + sum)
	vkCmdBindPipeline(commandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE, _pipelineSelectionScore);
	_dispatchTable.cmdPushDataEXT(commandBuffer, &pushData);
	vkCmdDispatch(commandBuffer, groupsX, groupsY, 1);

	// pass A results visible to pass B
	{
		VkMemoryBarrier2 barrier{ .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2 };	
		barrier.srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
		barrier.srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
		barrier.dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
		barrier.dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;

		VkDependencyInfo dep{ .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO };
		dep.memoryBarrierCount = 1;
		dep.pMemoryBarriers = &barrier;
		vkCmdPipelineBarrier2(commandBuffer, &dep);
	}

	// dispatch pass B (balance, pixel picking, write)
	vkCmdBindPipeline(commandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE, _pipelineSelectionPick);
	_dispatchTable.cmdPushDataEXT(commandBuffer, &pushData);
	vkCmdDispatch(commandBuffer, groupsX, groupsY, 1);

	// sparsepixelbuffer visible to path tracer
	{
		VkMemoryBarrier2 barrier{ .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2 };
		barrier.srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
		barrier.srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
		barrier.dstStageMask = VK_PIPELINE_STAGE_2_RAY_TRACING_SHADER_BIT_KHR | VK_PIPELINE_STAGE_2_HOST_BIT;
		barrier.dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_HOST_READ_BIT;

		VkDependencyInfo dep{ .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO };
		dep.memoryBarrierCount = 1;
		dep.pMemoryBarriers = &barrier;
		vkCmdPipelineBarrier2(commandBuffer, &dep);
	}

#if DEBUG_LABELS
	_dispatchTable.cmdEndDebugUtilsLabelEXT(commandBuffer);
#endif
}

void Engine::initGPUHashMaps() {
	for (int i = 0; i < FRAMES_IN_FLIGHT; ++i) _hashMaps.emplace_back(_allocator);

	_deletionQueue.push([=]() {
		for (auto &hashMap : _hashMaps) hashMap.destroy(_allocator);
		_hashMaps.clear();
	});
}

// FAST noise for pixel picking
void Engine::loadFastNoise() {
	constexpr int DIMENSION = 128;
	constexpr int NUM_SLICES = 32;
	std::vector<uint8_t> noise(DIMENSION * DIMENSION * NUM_SLICES);

	for (int i = 0; i < NUM_SLICES; ++i) {
		std::string path = "./assets/fastnoise/real_uniform_gauss1_0_exp0101_separate05_" + std::to_string(i) + ".png";
		int width, height, channels;
		stbi_uc *pixel = stbi_load(path.c_str(), &width, &height, &channels, 4);

		if (!pixel || width != DIMENSION || height != DIMENSION) {
			throw std::runtime_error("bad fast noise");
		}
		for (int j = 0; j < DIMENSION * DIMENSION; ++j) {
			noise[i * DIMENSION * DIMENSION + j] = pixel[j * 4];
		}
		stbi_image_free(pixel); 
	}

	_fastNoiseBuffer = _allocator.uploadBuffer(noise.data(), noise.size(), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VMA_MEMORY_USAGE_GPU_ONLY, false);
	_deletionQueue.push([this]() {
		_allocator.destroyBuffer(_fastNoiseBuffer);
	});
}

void Engine::createSparsePixelBuffers() {
	for (auto& frame : _frameResources) {
		frame._sparsePixelBuffer = _allocator.createBuffer(sizeof(SparsePixelList), 
			VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, VMA_MEMORY_USAGE_CPU_TO_GPU, true);
		
		memset(frame._sparsePixelBuffer.info.pMappedData, 0, sizeof(SparsePixelList));
		_allocator.flush(frame._sparsePixelBuffer);

		frame._selectionStateBuffer = _allocator.createBuffer(sizeof(SelectionState),
			VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, VMA_MEMORY_USAGE_CPU_TO_GPU, true);
		memset(frame._selectionStateBuffer.info.pMappedData, 0, sizeof(SelectionState));
		_allocator.flush(frame._selectionStateBuffer);

		frame._firstBounceBuffer = _allocator.createBuffer(sizeof(FirstBounce) * SPARSE_PIXEL_CAPACITY,
			VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VMA_MEMORY_USAGE_GPU_ONLY);
	}

	_deletionQueue.push([this]() {
		for (auto& frame : _frameResources) {
			_allocator.destroyBuffer(frame._sparsePixelBuffer);
			_allocator.destroyBuffer(frame._selectionStateBuffer);
			_allocator.destroyBuffer(frame._firstBounceBuffer);
		};
	});
}

void Engine::initImgui() {
	ImGui::CreateContext();

	ImGui_ImplSDL3_InitForVulkan(_window);
	ImGui_ImplVulkan_InitInfo imGuiInfo{};
	imGuiInfo.Instance = _instance;
	imGuiInfo.PhysicalDevice = _physicalDevice;
	imGuiInfo.Device = _device;
	imGuiInfo.Queue = _queue;
	imGuiInfo.QueueFamily = _queueFamilyIdx;
	imGuiInfo.DescriptorPool = VK_NULL_HANDLE; //Thank you, Nathan
	imGuiInfo.DescriptorPoolSize = IMGUI_IMPL_VULKAN_MINIMUM_SAMPLED_IMAGE_POOL_SIZE;
	imGuiInfo.MinImageCount = 3;
	imGuiInfo.ImageCount = _swapChainImages.size();
	imGuiInfo.UseDynamicRendering = true;

	imGuiInfo.PipelineInfoMain.PipelineRenderingCreateInfo = { .sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO };
	imGuiInfo.PipelineInfoMain.PipelineRenderingCreateInfo.colorAttachmentCount = 1;
	imGuiInfo.PipelineInfoMain.PipelineRenderingCreateInfo.pColorAttachmentFormats = &_swapChainImageFormat;

	imGuiInfo.PipelineInfoMain.MSAASamples = VK_SAMPLE_COUNT_1_BIT;

	ImGui_ImplVulkan_Init(&imGuiInfo);

	_io = &ImGui::GetIO();

	_deletionQueue.push([this]() {
		ImGui_ImplVulkan_Shutdown();
		ImGui_ImplSDL3_Shutdown();
		ImGui::DestroyContext();
		});
}

namespace {

float halfToFloat(uint16_t h) {
	const uint32_t sign = uint32_t(h >> 15) & 1u;
	uint32_t exp = (h >> 10) & 0x1fu;
	uint32_t mant = h & 0x3ffu;
	uint32_t bits;
	if (exp == 0) {
		if (mant == 0) {
			bits = sign << 31;
		} else {
			exp = 127 - 15 + 1;
			while ((mant & 0x400u) == 0) {
				mant <<= 1;
				--exp;
			}
			mant &= 0x3ffu;
			bits = (sign << 31) | (exp << 23) | (mant << 13);
		}
	} else if (exp == 31) {
		bits = (sign << 31) | (0xffu << 23) | (mant << 13);
	} else {
		bits = (sign << 31) | ((exp + (127 - 15)) << 23) | (mant << 13);
	}
	float out;
	std::memcpy(&out, &bits, sizeof(out));
	return out;
}

uint8_t toU8(float x) {
	return static_cast<uint8_t>(std::clamp(x, 0.f, 1.f) * 255.f + 0.5f);
}

uint32_t texelBytes(VkFormat format) {
	switch (format) {
	case VK_FORMAT_R16G16B16A16_SFLOAT: return 8;
	case VK_FORMAT_R8G8B8A8_UNORM: return 4;
	case VK_FORMAT_R32_SFLOAT: return 4;
	case VK_FORMAT_R16G16_SFLOAT: return 4;
	case VK_FORMAT_R16_SFLOAT: return 2;
	default: return 0;
	}
}

} // namespace

void Engine::recordGBufferReadback(VkCommandBuffer commandBuffer) {
	auto &frameImages = _frameImages[_totalFrames % FRAME_IMAGE_SETS];
	const std::array<std::pair<const AllocatedImage *, GBufferVis>, 8> sources = {{
		{ &frameImages._albedoEmissionImage, GBufferVis::FloatColor },
		{ &frameImages._metallicTransmissionIorImage, GBufferVis::Unorm },
		{ &frameImages._linearDepthImage, GBufferVis::Scalar },
		{ &frameImages._normalRoughnessImage, GBufferVis::Normal },
		{ &frameImages._motionVectorImage, GBufferVis::Motion },
		{ &frameImages._diffuseAlbedoImage, GBufferVis::Unorm },
		{ &frameImages._specularAlbedoImage, GBufferVis::Unorm },
		{ &frameImages._specHitDistImage, GBufferVis::Scalar },
	}};
	const char *names[] = {
		"albedo_emission", "metallic_transmission_ior", "depth", "normal_roughness",
		"motion_vectors", "diffuse_albedo", "specular_albedo", "specular_hit_distance",
	};

	_gbufferSlices.clear();
	VkDeviceSize cursor = 0;
	for (size_t i = 0; i < sources.size(); ++i) {
		const AllocatedImage &image = *sources[i].first;
		const uint32_t bpp = texelBytes(image.imageFormat);
		if (bpp == 0 || image.imageExtent.width == 0 || image.imageExtent.height == 0) continue;

		const uint32_t rowBytes = (image.imageExtent.width * bpp + 3u) & ~3u;
		GBufferSlice slice{};
		slice.name = names[i];
		slice.image = image.image;
		slice.format = image.imageFormat;
		slice.offset = cursor;
		slice.width = image.imageExtent.width;
		slice.height = image.imageExtent.height;
		slice.rowBytes = rowBytes;
		slice.vis = sources[i].second;
		_gbufferSlices.push_back(slice);
		cursor += VkDeviceSize(rowBytes) * image.imageExtent.height;
		cursor = (cursor + 15u) & ~VkDeviceSize(15);
	}
	if (_gbufferSlices.empty()) return;

	if (_gbufferReadback.loaded) _allocator.destroyBuffer(_gbufferReadback);
	_gbufferReadback = _allocator.createBuffer(cursor, VK_BUFFER_USAGE_TRANSFER_DST_BIT, VMA_MEMORY_USAGE_GPU_TO_CPU, true);

	for (size_t i = 0; i < _gbufferSlices.size(); ++i) {
		const GBufferSlice &slice = _gbufferSlices[i];

		VkImageMemoryBarrier2 toCopy{ .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2 };
		toCopy.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
		toCopy.srcAccessMask = VK_ACCESS_2_SHADER_WRITE_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
		toCopy.dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
		toCopy.dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT;
		toCopy.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
		toCopy.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
		toCopy.image = slice.image;
		toCopy.subresourceRange = init::imageSubresourceRange(VK_IMAGE_ASPECT_COLOR_BIT);
		VkDependencyInfo toCopyDep{ .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO };
		toCopyDep.imageMemoryBarrierCount = 1;
		toCopyDep.pImageMemoryBarriers = &toCopy;
		vkCmdPipelineBarrier2(commandBuffer, &toCopyDep);

		VkBufferImageCopy region{};
		region.bufferOffset = slice.offset;
		region.bufferRowLength = slice.rowBytes / texelBytes(slice.format);
		region.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
		region.imageExtent = { slice.width, slice.height, 1 };
		vkCmdCopyImageToBuffer(commandBuffer, slice.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, _gbufferReadback.buffer, 1, &region);

		VkImageMemoryBarrier2 toGeneral = toCopy;
		toGeneral.srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
		toGeneral.srcAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT;
		toGeneral.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
		toGeneral.dstAccessMask = VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT;
		toGeneral.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
		toGeneral.newLayout = VK_IMAGE_LAYOUT_GENERAL;
		VkDependencyInfo toGeneralDep{ .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO };
		toGeneralDep.imageMemoryBarrierCount = 1;
		toGeneralDep.pImageMemoryBarriers = &toGeneral;
		vkCmdPipelineBarrier2(commandBuffer, &toGeneralDep);
	}
}

void Engine::writeGBufferImages() {
	if (!_gbufferReadback.loaded || _gbufferSlices.empty()) {
		_gbufferSaveStatus = "G-buffer save failed: nothing to copy";
		return;
	}

	_allocator.invalidate(_gbufferReadback);
	const auto *bytes = static_cast<const uint8_t *>(_gbufferReadback.info.pMappedData);
	std::filesystem::create_directories("gbuffer");

	std::vector<uint8_t> rgba;
	int written = 0;
	for (const GBufferSlice &slice : _gbufferSlices) {
		rgba.assign(size_t(slice.width) * slice.height * 4, 255);

		auto pixel = [&](uint32_t x, uint32_t y) {
			return bytes + slice.offset + VkDeviceSize(y) * slice.rowBytes + VkDeviceSize(x) * texelBytes(slice.format);
		};

		if (slice.vis == GBufferVis::Scalar) {
			float peak = 0.f;
			for (uint32_t y = 0; y < slice.height; ++y) {
				for (uint32_t x = 0; x < slice.width; ++x) {
					const uint8_t *p = pixel(x, y);
					float v = 0.f;
					if (slice.format == VK_FORMAT_R32_SFLOAT) std::memcpy(&v, p, sizeof(v));
					else v = halfToFloat(*reinterpret_cast<const uint16_t *>(p));
					if (std::isfinite(v) && v > 0.f && v < 65000.f) peak = std::max(peak, v);
				}
			}
			const float scale = peak > 0.f ? 1.f / peak : 0.f;
			for (uint32_t y = 0; y < slice.height; ++y) {
				for (uint32_t x = 0; x < slice.width; ++x) {
					const uint8_t *p = pixel(x, y);
					float v = 0.f;
					if (slice.format == VK_FORMAT_R32_SFLOAT) std::memcpy(&v, p, sizeof(v));
					else v = halfToFloat(*reinterpret_cast<const uint16_t *>(p));
					const uint8_t c = (std::isfinite(v) && v < 65000.f) ? toU8(v * scale) : 255;
					uint8_t *dst = rgba.data() + (size_t(y) * slice.width + x) * 4;
					dst[0] = dst[1] = dst[2] = c;
				}
			}
		} else {
			for (uint32_t y = 0; y < slice.height; ++y) {
				for (uint32_t x = 0; x < slice.width; ++x) {
					const uint8_t *p = pixel(x, y);
					uint8_t *dst = rgba.data() + (size_t(y) * slice.width + x) * 4;
					if (slice.vis == GBufferVis::Unorm) {
						dst[0] = p[0];
						dst[1] = p[1];
						dst[2] = p[2];
						dst[3] = 255;
					} else if (slice.vis == GBufferVis::FloatColor || slice.vis == GBufferVis::Normal) {
						float r = halfToFloat(*reinterpret_cast<const uint16_t *>(p));
						float g = halfToFloat(*reinterpret_cast<const uint16_t *>(p + 2));
						float b = halfToFloat(*reinterpret_cast<const uint16_t *>(p + 4));
						if (slice.vis == GBufferVis::Normal) {
							r = r * 0.5f + 0.5f;
							g = g * 0.5f + 0.5f;
							b = b * 0.5f + 0.5f;
						}
						dst[0] = toU8(r);
						dst[1] = toU8(g);
						dst[2] = toU8(b);
					} else {
						const float mx = halfToFloat(*reinterpret_cast<const uint16_t *>(p));
						const float my = halfToFloat(*reinterpret_cast<const uint16_t *>(p + 2));
						dst[0] = toU8(mx * float(slice.width) + 0.5f);
						dst[1] = toU8(my * float(slice.height) + 0.5f);
						dst[2] = 0;
					}
				}
			}
		}

		const std::string path = std::format("gbuffer/{}.png", slice.name);
		if (stbi_write_png(path.c_str(), int(slice.width), int(slice.height), 4, rgba.data(), int(slice.width) * 4)) ++written;
	}

	_allocator.destroyBuffer(_gbufferReadback);
	_gbufferSlices.clear();
	_gbufferSaveStatus = std::format("Wrote {} G-buffer images to ./gbuffer/", written);
	std::cout << _gbufferSaveStatus << std::endl;
}

void Engine::drawImgui(VkCommandBuffer commandBuffer, VkImageView targetImageView) {
	//mouseOverImGuiWindow = io->WantCaptureMouse;

	ImGui_ImplVulkan_NewFrame();
	ImGui_ImplSDL3_NewFrame();
	ImGui::NewFrame();

	bool show_demo_window = true;
	bool show_another_window = false;
	ImVec4 clear_color = ImVec4(0.45f, 0.55f, 0.60f, 1.00f);
	static float f = 0.0f;
	static int counter = 0;

	ImGui::Begin("Aquarius Engine Analytics", nullptr, ImGuiWindowFlags_AlwaysAutoResize);

	ImGui::Text("Application average %.3f ms/frame (%.1f FPS)", 1000.0f / ImGui::GetIO().Framerate, ImGui::GetIO().Framerate);

	float budget = float(_renderExtent.width * _renderExtent.height) / 16.f;
	ImGui::Text("Sparse pixels: %u / %.0f budget (%.1f%%)", _sparsePixelCount, budget, 100.f * _sparsePixelCount / budget);

	//Debug view to make sure the DLSS/GBuffer images are appearing properly
	std::vector<const char *> debugViewOptions = {"Pathtraced", "Diffuse Albedo", "Specular Albedo", "Normals", "Depth", "ORCA Albedo"};
	const char *selected = debugViewOptions[static_cast<int>(_debugView)];

	if (ImGui::BeginCombo("Debug view", selected)) {
		for (uint8_t i = 0; i < debugViewOptions.size(); ++i) {
			bool isSelected = selected == debugViewOptions[i];
			if (ImGui::Selectable(debugViewOptions[i], isSelected)) selected = debugViewOptions[i];

			isSelected = selected == debugViewOptions[i];
			if (isSelected) _debugView = static_cast<EngineDebugView>(i);
		}
		ImGui::EndCombo();
	}

	if (ImGui::Button("Save G-buffer")) _saveGBuffer = true;
	ImGui::SetItemTooltip("Write every G-buffer target to ./gbuffer/ as a PNG");
	if (!_gbufferSaveStatus.empty()) ImGui::TextUnformatted(_gbufferSaveStatus.c_str());

	int maxBounces = _pcpt.maxBounces;
	ImGui::SliderInt("Max bounces", &maxBounces, 1, 20);
	if (maxBounces != _pcpt.maxBounces) _frameNum = 0;
	_pcpt.maxBounces = maxBounces;

	//float focusDist = _pcpt.focusDist;
	//ImGui::SliderFloat("Focus distance", &focusDist, 1.f, 20.f);
	//if (focusDist != _pcpt.focusDist) _frameNum = 0;
	//_pcpt.focusDist = focusDist;

	//float lensRadius = _pcpt.lensRadius;
	//ImGui::SliderFloat("Lens radius", &lensRadius, 0.f, 1.f);
	//if (lensRadius != _pcpt.lensRadius) _frameNum = 0;
	//_pcpt.lensRadius = lensRadius;

	ImGui::Checkbox("Enable DLSS", &_dlssEnabled);
	if (ImGui::CollapsingHeader("DLSS debug")) {
		ImGui::Checkbox("Drop ORCA tail", &_debugNoCache);
		ImGui::SetItemTooltip("Path tracer output skips the cached radiance");
		ImGui::Checkbox("Zero jitter", &_debugNoJitter);
		ImGui::SetItemTooltip("Raster, camera rays and DLSS all get a (0, 0) sub-pixel jitter");
	}

	if (ImGui::CollapsingHeader("Pixel selection heuristics", ImGuiTreeNodeFlags_DefaultOpen)) {
		if (ImGui::Checkbox("Specular heuristics", &_selSpecularHeuristics)) _frameNum = 0;
		ImGui::SetItemTooltip("Off = every pixel gets the uniform threshold rate");

		if (ImGui::Checkbox("Budget balancing", &_selBalancing)) _frameNum = 0;
		ImGui::SetItemTooltip("Off = skip rescaling scores to the budget (debug)");

		ImGui::Checkbox("Show picked pixels", &_selDebugView);
		ImGui::SetItemTooltip("Green = picked for the sparse pass, black = not picked");

		ImGui::BeginDisabled(!_selSpecularHeuristics);
		if (ImGui::SliderFloat("Threshold rate", &_selThresholdRate, 0.f, 1.f, "%.4f")) _frameNum = 0;
		if (ImGui::SliderFloat("Mirror max rate", &_selMirrorMaxRate, 0.f, 1.f)) _frameNum = 0;
		if (ImGui::SliderFloat("Roughness max", &_selRoughnessMax, 0.01f, 1.f)) _frameNum = 0;
		ImGui::EndDisabled();
	}

	if (ImGui::Checkbox("SHaRC enabled", &_sharcEnabled)) _frameNum = 0;
	if (ImGui::Checkbox("SHaRC bounce heat map", &_sharcHeatmap)) _frameNum = 0;
	if (ImGui::Checkbox("GPU hash map heat map", &_hashMapHeatMap)) _frameNum = 0;
	if (ImGui::SliderInt("Heat map LOD level", &_pcpt.heatMapLod, HASHMAP_MIN_LOD, HASHMAP_MAX_LOD)) _frameNum = 0;


	int accumulationFrames = static_cast<int>(_sharcAccumulationFrameNum);
	ImGui::SliderInt("SHaRC accumulation frames", &accumulationFrames, 1, 128);
	if (static_cast<uint32_t>(accumulationFrames) != _sharcAccumulationFrameNum) _frameNum = 0;
	_sharcAccumulationFrameNum = static_cast<uint32_t>(accumulationFrames);

	int staleFrames = static_cast<int>(_sharcStaleFrameNumMax);
	ImGui::SliderInt("SHaRC stale frames", &staleFrames, 8, 256);
	if (static_cast<uint32_t>(staleFrames) != _sharcStaleFrameNumMax) _frameNum = 0;
	_sharcStaleFrameNumMax = static_cast<uint32_t>(staleFrames);

	if (ImGui::SliderFloat("SHaRC scene scale", &_sharcSceneScale, 1.f, 200.f)) _frameNum = 0;

	if (ImGui::CollapsingHeader("Demo Car", ImGuiTreeNodeFlags_DefaultOpen)) {
		const bool available = _scene.drivingRoot >= 0 && _scene.drivingFirstInstance < _scene.instances.size();
		ImGui::BeginDisabled(!available);
		ImGui::Checkbox("Driving mode", &_driving);
		ImGui::EndDisabled();
		if (!available) ImGui::TextWrapped("Need a non-emissive car at models/car.glb");
		ImGui::DragFloat("Car Y elevation", &_drivingElevation, .01f);
		ImGui::DragFloat("Car scale", &_drivingScale, .1f, .0001f, 1000.f, "%.4f", ImGuiSliderFlags_AlwaysClamp);
		ImGui::DragFloat3("Car Euler rotation (deg)", &_drivingEuler.x, .1f);
		ImGui::DragFloat("Max speed", &_drivingMaxSpeed, .01f, 0.f, 1000.f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		ImGui::DragFloat("Max turn speed (deg/s)", &_drivingMaxTurnSpeed, .1f, 0.f, 360.f, "%.1f", ImGuiSliderFlags_AlwaysClamp);
		ImGui::DragFloat3("Follow camera offset", &_drivingCameraOffset.x, .01f);
		ImGui::TextUnformatted("W: accelerate / S: brake / A,D: steer / F1: toggle UI");
	}

	ImGui::BeginDisabled(_driving);
	float theta = _camera.getTheta();
	ImGui::InputFloat("Theta", &theta);

	float phi = _camera.getPhi();
	ImGui::InputFloat("Phi", &phi);

	glm::vec3 origin = _camera.getOrigin();
	ImGui::InputFloat3("Origin", reinterpret_cast<float *>(&origin));

	_camera.setCamera(origin, theta, phi);
	ImGui::EndDisabled();

	ImGui::End();
	ImGui::Render();

	VkRenderingAttachmentInfo colorAttachmentInfo = init::renderingAttachmentInfo(targetImageView, nullptr, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
	VkRenderingInfo renderingInfo = init::renderingInfo(_swapChainExtent, &colorAttachmentInfo, nullptr);
	
	vkCmdBeginRendering(commandBuffer, &renderingInfo);
	ImGui_ImplVulkan_RenderDrawData(ImGui::GetDrawData(), commandBuffer);
	vkCmdEndRendering(commandBuffer);
}

static float halton(uint32_t i, uint32_t b) {
	float f = 1.f;
	float r = 0.f;
	while (i) {
		f /= b;
		r += f * (i % b);
		i /= b;
	}
	return r;
}

void Engine::rasterize(VkCommandBuffer commandBuffer, EngineStateFlags flags) {
	VkViewport viewport{};
	viewport.x = 0;
	viewport.y = static_cast<float>(_renderExtent.height);
	viewport.width = static_cast<float>(_renderExtent.width);
	viewport.height = -static_cast<float>(_renderExtent.height);
	viewport.minDepth = 0;
	viewport.maxDepth = 1;

	VkRect2D scissor{};
	scissor.offset.x = 0;
	scissor.offset.y = 0;
	scissor.extent.width = _renderExtent.width;
	scissor.extent.height = _renderExtent.height;

	FrameResources &currFrame = getCurrFrame();
	FrameImages &frameImages = _frameImages[_totalFrames % FRAME_IMAGE_SETS];

#if DEBUG_LABELS
	VkDebugUtilsLabelEXT depthLabel{ .sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_LABEL_EXT };
	depthLabel.pLabelName = "Depth pass";

	_dispatchTable.cmdBeginDebugUtilsLabelEXT(commandBuffer, &depthLabel);
#endif

	//Shift last frame's view-projection into prev, compute the new one, and upload to this frame's buffer
	_camera.toCameraData(_cameraData, float(_renderExtent.width) / float(_renderExtent.height));

	//TODO: understand this better
	float scale = float(_swapChainExtent.width) / float(_renderExtent.width);
	uint32_t phases = std::max(32u, static_cast<uint32_t>(8.f * scale * scale));
	uint32_t idx = _totalFrames % phases + 1;
	// Share only the jitter actually applied by rasterization with all camera-ray consumers.
	const bool jitterActive = !_debugNoJitter && (flags & EngineStateFlags::RAY_RECONSTRUCTION) != 0;
	_cameraData.jitter = jitterActive ? glm::vec2(halton(idx, 2) - .5f, halton(idx, 3) - .5f) : glm::vec2(0.f);
	_cameraData.clipJitter = (glm::vec2(2.f) * _cameraData.jitter) / glm::vec2(float(_renderExtent.width), -float(_renderExtent.height));

	memcpy(currFrame._cameraBuffer.info.pMappedData, &_cameraData, sizeof(CameraData));
	_allocator.flush(currFrame._cameraBuffer);

	vkCmdBindPipeline(commandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, _pipelineDepth);

	//Recall: memory barriers guarantee that the destination stages occur after the source stages, and that the source operations are visible to the destination accesses
	VkImageMemoryBarrier2 preDepthBarrier{ .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2 };
	preDepthBarrier.srcStageMask = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT; //Early is before the frag shader, where late is after
	preDepthBarrier.srcAccessMask = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT; //This isn't terribly important here therefore, by the above note
	preDepthBarrier.dstStageMask = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT;
	preDepthBarrier.dstAccessMask = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
	preDepthBarrier.image = frameImages._hardwareDepthImage.image;
	preDepthBarrier.subresourceRange = init::imageSubresourceRange(VK_IMAGE_ASPECT_DEPTH_BIT);
	preDepthBarrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED; //TODO: See about optimizing this?
	preDepthBarrier.newLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
	VkDependencyInfo preDepthDependency{ .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO };
	preDepthDependency.imageMemoryBarrierCount = 1;
	preDepthDependency.pImageMemoryBarriers = &preDepthBarrier;
	vkCmdPipelineBarrier2(commandBuffer, &preDepthDependency);

	VkRenderingAttachmentInfo depthAttachment = init::depthAttachmentInfo(frameImages._hardwareDepthImage.imageView);

	//Clear the depth image
	VkRenderingInfo depthRenderInfo{.sType = VK_STRUCTURE_TYPE_RENDERING_INFO};
	depthRenderInfo.renderArea = { { 0, 0 }, _renderExtent };
	depthRenderInfo.layerCount = 1;
	depthRenderInfo.colorAttachmentCount = 0;
	depthRenderInfo.pColorAttachments = nullptr;
	depthRenderInfo.pDepthAttachment = &depthAttachment;

	vkCmdBeginRendering(commandBuffer, &depthRenderInfo);
	vkCmdSetViewport(commandBuffer, 0, 1, &viewport);
	vkCmdSetScissor(commandBuffer, 0, 1, &scissor);

	//Perform depth draw loop
	//Maybe add a helper for scene that takes in a lambda...?
	VkDeviceAddress prevInstanceBuffer = _scene.instanceBuffers[(_totalFrames + FRAMES_IN_FLIGHT) % (FRAMES_IN_FLIGHT + 1)].address;
	VkDeviceAddress currInstanceBuffer = _scene.instanceBuffers[_totalFrames % (FRAMES_IN_FLIGHT + 1)].address;

	//Perform raster draw loop
	for (uint32_t instanceIdx = 0; instanceIdx < _scene.instances.size(); ++instanceIdx) {
		if (_scene.drivingRoot >= 0 && instanceIdx >= _scene.drivingFirstInstance && !_scene.drivingVisible) continue;
		const auto &instance = _scene.instances[instanceIdx];
		const auto &mesh = _scene.meshes[instance.mesh];

		for (const auto &subMesh : mesh.subMeshes) {
			vkCmdBindIndexBuffer(commandBuffer, subMesh.indexBuffer.buffer, 0, VK_INDEX_TYPE_UINT32);

			DepthPushConstants pc{};
			pc.cam = currFrame._cameraBuffer.address;
			pc.instanceIdx = instanceIdx;
			pc.posBuffer = subMesh.posBuffer.address;
			pc.instances = currInstanceBuffer;
			pc.flags = flags;

			VkPushDataInfoEXT pushData{ .sType = VK_STRUCTURE_TYPE_PUSH_DATA_INFO_EXT };
			pushData.offset = 0;
			pushData.data = { &pc, sizeof(pc) };

			_dispatchTable.cmdPushDataEXT(commandBuffer, &pushData);

			vkCmdDrawIndexed(commandBuffer, subMesh.indexCount, 1, 0, 0, 0);
		}
	}

	vkCmdEndRendering(commandBuffer);

#if DEBUG_LABELS
	_dispatchTable.cmdEndDebugUtilsLabelEXT(commandBuffer);

	VkDebugUtilsLabelEXT gBufferLabel{ .sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_LABEL_EXT };
	gBufferLabel.pLabelName = "GBuffer pass";

	_dispatchTable.cmdBeginDebugUtilsLabelEXT(commandBuffer, &gBufferLabel);
#endif

	vkCmdBindPipeline(commandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, _pipelineRaster);

	//We gotta set a barrier to make sure the depth pass has written the depth before we depth test
	VkImageMemoryBarrier2 preRasterDepthBarrier{ .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2 };
	preRasterDepthBarrier.srcStageMask = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
	preRasterDepthBarrier.srcAccessMask = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
	preRasterDepthBarrier.dstStageMask = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
	preRasterDepthBarrier.dstAccessMask = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
	preRasterDepthBarrier.image = frameImages._hardwareDepthImage.image;
	preRasterDepthBarrier.subresourceRange = init::imageSubresourceRange(VK_IMAGE_ASPECT_DEPTH_BIT);
	preRasterDepthBarrier.oldLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
	preRasterDepthBarrier.newLayout = VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL;

	//Set a barrier to make sure the gbuffer is not in use
	VkImageMemoryBarrier2 preRasterAttachmentBarrier{ .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2 };
	preRasterAttachmentBarrier.srcStageMask = VK_PIPELINE_STAGE_2_RAY_TRACING_SHADER_BIT_KHR | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT; //Wait on the ray tracing and compute shaders because that's when they're used
	preRasterAttachmentBarrier.srcAccessMask = VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT; //Again, this shouldn't be terribly important
	preRasterAttachmentBarrier.dstStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
	preRasterAttachmentBarrier.dstAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
	preRasterAttachmentBarrier.subresourceRange = init::imageSubresourceRange(VK_IMAGE_ASPECT_COLOR_BIT);
	preRasterAttachmentBarrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	preRasterAttachmentBarrier.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

	std::array<VkImageMemoryBarrier2, RASTER_GBUFFER_SIZE + 1> preRasterAttachmentBarriers;
	preRasterAttachmentBarriers.fill(preRasterAttachmentBarrier);

	preRasterAttachmentBarriers[0].image = frameImages._albedoEmissionImage.image;
	preRasterAttachmentBarriers[1].image = frameImages._metallicTransmissionIorImage.image;
	preRasterAttachmentBarriers[2].image = frameImages._linearDepthImage.image;
	preRasterAttachmentBarriers[3].image = frameImages._normalRoughnessImage.image;
	preRasterAttachmentBarriers[4].image = frameImages._motionVectorImage.image;

	preRasterAttachmentBarriers[RASTER_GBUFFER_SIZE] = preRasterDepthBarrier;

	VkDependencyInfo preRasterDependency{ .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO };
	preRasterDependency.imageMemoryBarrierCount = preRasterAttachmentBarriers.size();
	preRasterDependency.pImageMemoryBarriers = preRasterAttachmentBarriers.data();

	vkCmdPipelineBarrier2(commandBuffer, &preRasterDependency);

	VkRenderingAttachmentInfo rasterDepthAttachment = init::depthAttachmentInfo(frameImages._hardwareDepthImage.imageView, VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL,
		VK_ATTACHMENT_LOAD_OP_LOAD, VK_ATTACHMENT_STORE_OP_NONE);

	//Clear to zero so pixels no geometry covers don't keep last frame's data
	//Might have to do something different for the depth...
	VkClearValue gbufferClear{};

	std::array colorAttachmentInfos = {
		init::renderingAttachmentInfo(frameImages._albedoEmissionImage.imageView, &gbufferClear, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL),
		init::renderingAttachmentInfo(frameImages._metallicTransmissionIorImage.imageView, &gbufferClear, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL),
		init::renderingAttachmentInfo(frameImages._linearDepthImage.imageView, &gbufferClear, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL),
		init::renderingAttachmentInfo(frameImages._normalRoughnessImage.imageView, &gbufferClear, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL),
		init::renderingAttachmentInfo(frameImages._motionVectorImage.imageView, &gbufferClear, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL),
	};

	VkRenderingInfo rasterRenderInfo{ .sType = VK_STRUCTURE_TYPE_RENDERING_INFO };
	rasterRenderInfo.renderArea = { { 0, 0 }, _renderExtent };
	rasterRenderInfo.layerCount = 1;
	rasterRenderInfo.colorAttachmentCount = colorAttachmentInfos.size();
	rasterRenderInfo.pColorAttachments = colorAttachmentInfos.data();
	rasterRenderInfo.pDepthAttachment = &rasterDepthAttachment;

	vkCmdBeginRendering(commandBuffer, &rasterRenderInfo);
	vkCmdSetViewport(commandBuffer, 0, 1, &viewport);
	vkCmdSetScissor(commandBuffer, 0, 1, &scissor);

	//Perform raster draw loop
	for (uint32_t instanceIdx = 0; instanceIdx < _scene.instances.size(); ++instanceIdx) {
		if (_scene.drivingRoot >= 0 && instanceIdx >= _scene.drivingFirstInstance && !_scene.drivingVisible) continue;
		const auto &instance = _scene.instances[instanceIdx];
		const auto &mesh = _scene.meshes[instance.mesh];

		for (const auto &subMesh : mesh.subMeshes) {
			vkCmdBindIndexBuffer(commandBuffer, subMesh.indexBuffer.buffer, 0, VK_INDEX_TYPE_UINT32);

			RasterPushConstants pc{};
			pc.cam = currFrame._cameraBuffer.address;
			pc.instanceIdx = instanceIdx;
			pc.posBuffer = subMesh.posBuffer.address;
			pc.vertBuffer = subMesh.vertexBuffer.address;
			pc.instances = currInstanceBuffer;
			pc.prevInstances = prevInstanceBuffer;
			pc.materialIdx = subMesh.materialIdx;
			pc.materials = _scene.materialBuffer.address;
			pc.flags = flags;

			VkPushDataInfoEXT pushData{ .sType = VK_STRUCTURE_TYPE_PUSH_DATA_INFO_EXT };
			pushData.offset = 0;
			pushData.data = { &pc, sizeof(pc) };

			_dispatchTable.cmdPushDataEXT(commandBuffer, &pushData);

			vkCmdDrawIndexed(commandBuffer, subMesh.indexCount, 1, 0, 0, 0);
		}
	}

	vkCmdEndRendering(commandBuffer);

	//Record a dependency to make the outputs visible to the later passes

	//Set a barrier to make sure the gbuffer is not in use
	//Sort of the reverse of the barrier from earlier
	VkImageMemoryBarrier2 postRasterAttachmentBarrier{ .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2 };
	postRasterAttachmentBarrier.srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
	postRasterAttachmentBarrier.srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
	postRasterAttachmentBarrier.dstStageMask = VK_PIPELINE_STAGE_2_RAY_TRACING_SHADER_BIT_KHR | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
	postRasterAttachmentBarrier.dstAccessMask = VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT;
	postRasterAttachmentBarrier.subresourceRange = init::imageSubresourceRange(VK_IMAGE_ASPECT_COLOR_BIT);
	postRasterAttachmentBarrier.oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
	postRasterAttachmentBarrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;

	std::array<VkImageMemoryBarrier2, RASTER_GBUFFER_SIZE> postRasterAttachmentBarriers;
	postRasterAttachmentBarriers.fill(postRasterAttachmentBarrier);

	postRasterAttachmentBarriers[0].image = frameImages._albedoEmissionImage.image;
	postRasterAttachmentBarriers[1].image = frameImages._metallicTransmissionIorImage.image;
	postRasterAttachmentBarriers[2].image = frameImages._linearDepthImage.image;
	postRasterAttachmentBarriers[3].image = frameImages._normalRoughnessImage.image;
	postRasterAttachmentBarriers[4].image = frameImages._motionVectorImage.image;

	VkDependencyInfo postRasterDependency{ .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO };
	postRasterDependency.imageMemoryBarrierCount = postRasterAttachmentBarriers.size();
	postRasterDependency.pImageMemoryBarriers = postRasterAttachmentBarriers.data();

	vkCmdPipelineBarrier2(commandBuffer, &postRasterDependency);

#if DEBUG_LABELS
	_dispatchTable.cmdEndDebugUtilsLabelEXT(commandBuffer);
#endif
}

void Engine::updateDriving(float deltaSeconds) {
	if (_scene.drivingRoot < 0) return;
	if (_driving != _wasDriving) {
		if (_driving) {
			_cameraBeforeDriving = _camera;
			_drivingPosition = glm::vec3(0.f, _drivingElevation, 0.f);
			_drivingHeading = 0.f;
		} else {
			_camera = _cameraBeforeDriving;
		}
		_drivingSpeed = _drivingTurnSpeed = 0.f;
		_wasDriving = _driving;
		_drivingUpdateFrames = FRAMES_IN_FLIGHT + 1;
		_rrReset = true;
	}
	_scene.drivingVisible = _driving;
	if (!_driving) return;

	
	constexpr float acceleration = 4.f;
	constexpr float turnAcceleration = 180.f;
	float dt = glm::clamp(deltaSeconds, 0.f, .1f);
	const bool focused = (SDL_GetWindowFlags(_window) & SDL_WINDOW_INPUT_FOCUS) != 0;
	if (!focused) dt = 0.f;
	const bool *keys = SDL_GetKeyboardState(nullptr);
	const bool acceptInput = focused && (!_showGui || !_io->WantCaptureKeyboard);
	float power = acceptInput ? float(keys[SDL_SCANCODE_W]) - float(keys[SDL_SCANCODE_S]) : 0.f;
	float steering = acceptInput ? float(keys[SDL_SCANCODE_A]) - float(keys[SDL_SCANCODE_D]) : 0.f;

	// clamped acceleration
	_drivingSpeed = glm::clamp(_drivingSpeed + power * acceleration * dt, 0.f, _drivingMaxSpeed);

	//clamped turning
	float speedFactor = glm::clamp(_drivingSpeed / _drivingMaxSpeed, 0.f, 1.f);
	float targetTurnSpeed = steering * _drivingMaxTurnSpeed * speedFactor;
	_drivingTurnSpeed += glm::clamp(targetTurnSpeed - _drivingTurnSpeed, -turnAcceleration * dt, turnAcceleration * dt);
	_drivingTurnSpeed = glm::clamp(_drivingTurnSpeed, -_drivingMaxTurnSpeed, _drivingMaxTurnSpeed);
	_drivingHeading = std::remainder(_drivingHeading + glm::radians(_drivingTurnSpeed) * dt, 2.f * PI);
	glm::quat heading = glm::angleAxis(_drivingHeading, glm::vec3(0.f, 1.f, 0.f));

	// calculate new position
	_drivingPosition += heading * glm::vec3(0.f, 0.f, -_drivingSpeed * dt);
	_drivingPosition.y = _drivingElevation;

	Node &car = _scene.nodes[_scene.drivingRoot];
	car.trans = _drivingPosition;
	car.rot = heading * glm::quat(glm::radians(_drivingEuler));
	car.scale = glm::vec3(_drivingScale);
	// update camera
	_camera.follow(_drivingPosition, heading * _drivingCameraOffset);
}

void Engine::draw() {
	FrameResources &currFrame = getCurrFrame();

	VK_CHECK(vkWaitForFences(_device, 1, &currFrame._renderFence, true, 1000000000)); //Wait for 1 fence (the fence of the current frame) for up to 1 second

	//Set flags
	uint32_t flags = 0;
	if (_sharcEnabled) flags |= SHARC;
	if (_sharcHeatmap) flags |= SHARC_HEATMAP;
	if (_hashMapHeatMap) flags |= EngineStateFlags::GPU_HASH_MAP_HEAT_MAP;
	bool rrActive = false;
#ifdef AQUARIUS_DLSS
	rrActive = _ngxRrHandle && _dlssEnabled && !_sharcHeatmap && !_hashMapHeatMap && _debugView == EngineDebugView::PATHTRACED;
#endif
	if (rrActive) flags |= EngineStateFlags::RAY_RECONSTRUCTION;
	if (_debugNoCache) flags |= EngineStateFlags::DEBUG_NO_CACHE;
	if (_selDebugView) flags |= EngineStateFlags::SELECTION_DEBUG;

	_pcpt.flags = static_cast<EngineStateFlags>(flags);

	
	_allocator.invalidate(currFrame._sparsePixelBuffer, offsetof(SparsePixelList, count), sizeof(uint32_t));
	_sparsePixelCount = static_cast<SparsePixelList *>(currFrame._sparsePixelBuffer.info.pMappedData)->count;
	
	//Get image from swapchain
	uint32_t swapChainImageIndex;

	VkResult result = vkAcquireNextImageKHR(_device, _swapChain, 1000000000, currFrame._swapChainSemaphore, nullptr, &swapChainImageIndex); //Signals the swapchain semaphore when complete

	if (result == VK_ERROR_OUT_OF_DATE_KHR || result == VK_SUBOPTIMAL_KHR) { //Swapchain is out of date due to needing to be resized
		_resize = true;
		return;
	}

	VK_CHECK(vkResetFences(_device, 1, &currFrame._renderFence));
	
	VkCommandBuffer commandBuffer = currFrame._commandBuffer;

	VK_CHECK(vkResetCommandBuffer(commandBuffer, 0));

	//Since we're re-recording every frame
	VkCommandBufferBeginInfo beginInfo = init::commandBufferBeginInfo(VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT);
	VK_CHECK(vkBeginCommandBuffer(commandBuffer, &beginInfo));

	//Bind our descriptor heaps
	//TODO: Consider caching?
	VkBindHeapInfoEXT imageHeapBind{ .sType = VK_STRUCTURE_TYPE_BIND_HEAP_INFO_EXT };
	imageHeapBind.heapRange = { _imageHeap.address, _imageHeapLayout.size };
	imageHeapBind.reservedRangeOffset = _imageHeapLayout.reservedOffset;
	imageHeapBind.reservedRangeSize = _imageHeapLayout.reservedSize;
	_dispatchTable.cmdBindResourceHeapEXT(commandBuffer, &imageHeapBind);

	VkBindHeapInfoEXT samplerHeapBind{ .sType = VK_STRUCTURE_TYPE_BIND_HEAP_INFO_EXT };
	samplerHeapBind.heapRange = { _samplerHeap.address, _samplerHeapLayout.size };
	samplerHeapBind.reservedRangeOffset = _samplerHeapLayout.reservedOffset;
	samplerHeapBind.reservedRangeSize = _samplerHeapLayout.reservedSize;
	_dispatchTable.cmdBindSamplerHeapEXT(commandBuffer, &samplerHeapBind);

	//Call the pathtracer
	if (_camera.wasDirty()) _frameNum = 0; //Reset the frame if the camera's view or rotation changed

	auto now = std::chrono::steady_clock::now();
	auto time = std::chrono::duration<float>(now - _start).count();
	auto microseconds = std::chrono::duration_cast<std::chrono::microseconds>(now.time_since_epoch()).count();
	_elapsed = _prev == 0 ? 1000.0 / 60.0 : static_cast<double>(microseconds - _prev) / 1000.0;
	_prev = microseconds;

	updateDriving(static_cast<float>(_elapsed / 1000.0));
	if (_scene.animated || _driving || _drivingUpdateFrames > 0) {
		_frameNum = 0;
		if (_drivingUpdateFrames > 0) --_drivingUpdateFrames;

		uint32_t frameIdx = _totalFrames % (FRAMES_IN_FLIGHT + 1);

		loader::updateScene(_device, _allocator, _scene, _dispatchTable, time, _totalFrames);

		//Rebuild the TLAS
		VkAccelerationStructureGeometryKHR tlasGeometry = _scene.tlas.geometry;
		tlasGeometry.geometry.instances.data.deviceAddress = _scene.instanceBuffers[frameIdx].address;

		VkAccelerationStructureBuildGeometryInfoKHR tlasBuildInfo = _scene.tlas.buildInfo;
		tlasBuildInfo.pGeometries = &tlasGeometry;

		uint32_t instanceCount = _scene.instanceNodes.size();

		VkAccelerationStructureBuildRangeInfoKHR tlasRange{};
		tlasRange.primitiveCount = instanceCount;

#if DEBUG_LABELS
		VkDebugUtilsLabelEXT depthLabel{ .sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_LABEL_EXT };
		depthLabel.pLabelName = "TLAS Rebuild";

		_dispatchTable.cmdBeginDebugUtilsLabelEXT(commandBuffer, &depthLabel);
#endif

		//The TLAS and its scratch buffer are shared by every frame in flight
		VkMemoryBarrier2 preBuildBarrier{ .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2 };
		preBuildBarrier.srcStageMask = VK_PIPELINE_STAGE_2_RAY_TRACING_SHADER_BIT_KHR | VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR;
		preBuildBarrier.srcAccessMask = VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR | VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
		preBuildBarrier.dstStageMask = VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR;
		preBuildBarrier.dstAccessMask = VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR | VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
		VkDependencyInfo preBuildDependency{ .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO };
		preBuildDependency.memoryBarrierCount = 1;
		preBuildDependency.pMemoryBarriers = &preBuildBarrier;
		vkCmdPipelineBarrier2(commandBuffer, &preBuildDependency);

		const VkAccelerationStructureBuildRangeInfoKHR *pTlasRange = &tlasRange;
		_dispatchTable.cmdBuildAccelerationStructuresKHR(commandBuffer, 1, &tlasBuildInfo, &pTlasRange);

		VkMemoryBarrier2 barrier{ .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2 };
		barrier.srcStageMask = VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR;
		barrier.srcAccessMask = VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
		barrier.dstStageMask = VK_PIPELINE_STAGE_2_RAY_TRACING_SHADER_BIT_KHR;
		barrier.dstAccessMask = VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR;
		VkDependencyInfo dependency{ .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO };
		dependency.memoryBarrierCount = 1;
		dependency.pMemoryBarriers = &barrier;

		vkCmdPipelineBarrier2(commandBuffer, &dependency);

#if DEBUG_LABELS
		_dispatchTable.cmdEndDebugUtilsLabelEXT(commandBuffer);
#endif
	}
	_frameNum = 0;

	rasterize(commandBuffer, _pcpt.flags);
	updateSelection(commandBuffer); // pixel picking

#if DEBUG_LABELS
	VkDebugUtilsLabelEXT hashClearLabel{ .sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_LABEL_EXT };
	hashClearLabel.pLabelName = "Hash map clear";

	_dispatchTable.cmdBeginDebugUtilsLabelEXT(commandBuffer, &hashClearLabel);
#endif

	// Previous frame's trace may still be touching these shared buffers
	VkMemoryBarrier2 preClear{ .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2 };
	preClear.srcStageMask = VK_PIPELINE_STAGE_2_RAY_TRACING_SHADER_BIT_KHR;
	preClear.srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
	preClear.dstStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
	preClear.dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;

	VkDependencyInfo preDep{ .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO };
	preDep.memoryBarrierCount = 1;
	preDep.pMemoryBarriers = &preClear;

	vkCmdPipelineBarrier2(commandBuffer, &preDep);

	auto &hashMap = _hashMaps[_totalFrames % FRAMES_IN_FLIGHT];
	//Clear GPU Hash table (ORCA reset cache)
	vkCmdFillBuffer(commandBuffer, hashMap.checkSumBuffer.buffer, 0, VK_WHOLE_SIZE, ~0u);
	vkCmdFillBuffer(commandBuffer, hashMap.radianceBuffer.buffer, 0, VK_WHOLE_SIZE, 0);
	vkCmdFillBuffer(commandBuffer, hashMap.countBuffer.buffer, 0, VK_WHOLE_SIZE, 0);
	vkCmdFillBuffer(commandBuffer, hashMap.childAddressBuffer.buffer, 0, VK_WHOLE_SIZE, ~0u);

	// reseting downrezLayerBuffers b/c every frame, the hashmap is clear and every voxel is allocated again 
	vkCmdFillBuffer(commandBuffer, hashMap.downrezLayerBuffers[0].buffer, offsetof(DownrezLayer, size), sizeof(uint32_t), 0); 

	//Post barrier
	VkMemoryBarrier2 postClear{ .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2 };
	postClear.srcStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
	postClear.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
	postClear.dstStageMask = VK_PIPELINE_STAGE_2_RAY_TRACING_SHADER_BIT_KHR;
	postClear.dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;

	VkDependencyInfo postDep{ .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO };
	postDep.memoryBarrierCount = 1;
	postDep.pMemoryBarriers = &postClear;

	vkCmdPipelineBarrier2(commandBuffer, &postDep);

#if DEBUG_LABELS
	_dispatchTable.cmdEndDebugUtilsLabelEXT(commandBuffer);
#endif

	_pcpt.cam = getCurrFrame()._cameraBuffer.address;
	_pcpt.frameNum = _frameNum;
	_pcpt.tlas = _scene.tlas.address;
	_pcpt.sceneData = _sceneDataBuffer.address;
	_pcpt.totalFrames = _totalFrames;
	_pcpt.hashMap = hashMap.hashMapUniformBuffer.address;
	_pcpt.sparsePixels = getCurrFrame()._sparsePixelBuffer.address;
	_pcpt.firstBounce = getCurrFrame()._firstBounceBuffer.address;
	_pcpt.imageSet = _totalFrames % FRAME_IMAGE_SETS;

	SharcConfig config{};
	config.sceneScale = _sharcSceneScale;
	auto &configBuffer = getCurrFrame()._sharcConfigBuffer;
	memcpy(configBuffer.info.pMappedData, &config, sizeof(config));
	_allocator.flush(configBuffer);

	updateSharc(commandBuffer);
	downrezHashMap(commandBuffer, hashMap);
	if (_sharcEnabled) resolveSharc(commandBuffer);

#if DEBUG_LABELS
	VkDebugUtilsLabelEXT pathtraceLabel{ .sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_LABEL_EXT };
	pathtraceLabel.pLabelName = "Pathtrace";

	_dispatchTable.cmdBeginDebugUtilsLabelEXT(commandBuffer, &pathtraceLabel);
#endif

	vkCmdBindPipeline(commandBuffer, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR, _pipelinePathtracer);

	PushDataSharc pushPt{};
	pushPt.pathtracer = _pcpt;
	pushPt.hashEntriesAddress = _sharcHashEntries.address;
	pushPt.accumulationAddress = _sharcAccumulation.address;
	pushPt.resolvedAddress = _sharcResolved.address;
	pushPt.configAddress = getCurrFrame()._sharcConfigBuffer.address;
	pushPt.lockAddress = _sharcLockBuffer.address;

	VkPushDataInfoEXT pushDataPt{ .sType = VK_STRUCTURE_TYPE_PUSH_DATA_INFO_EXT };
	pushDataPt.offset = 0;
	pushDataPt.data = { &pushPt, sizeof(pushPt)};
	
	//Sparse pass
	_dispatchTable.cmdPushDataEXT(commandBuffer, &pushDataPt);
	_dispatchTable.cmdTraceRaysKHR(commandBuffer, &_rayGenerationRegion, &_missRegion, &_hitRegion, &_callRegion, _renderExtent.width, _renderExtent.height, 1);

#if DEBUG_LABELS
	_dispatchTable.cmdEndDebugUtilsLabelEXT(commandBuffer);
#endif

	VkImage swapChainImage = _swapChainImages[swapChainImageIndex];
	VkImageLayout swapChainLayout;

	if (_debugView == EngineDebugView::PATHTRACED) {

		//If DLSS RR is enabled, then do that here
#ifdef AQUARIUS_DLSS
		if (rrActive) {
			auto &frameImages = _frameImages[_totalFrames % FRAME_IMAGE_SETS];

#if DEBUG_LABELS
			VkDebugUtilsLabelEXT dlssLabel{ .sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_LABEL_EXT };
			dlssLabel.pLabelName = "DLSS Ray Reconstruction";

			_dispatchTable.cmdBeginDebugUtilsLabelEXT(commandBuffer, &dlssLabel);
#endif

			//Set up a barrier to ensure the radiance image (and accompanying guides) have been properly written to and their changes are visible
			//TODO: Investigate to see if we can tune this barrier
			VkMemoryBarrier2 preNgxBarrier{ .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2 };
			preNgxBarrier.srcStageMask = VK_PIPELINE_STAGE_2_RAY_TRACING_SHADER_BIT_KHR;
			preNgxBarrier.srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
			preNgxBarrier.dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
			preNgxBarrier.dstAccessMask = VK_ACCESS_2_SHADER_READ_BIT;
			VkDependencyInfo preNgxDependency{ .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO };
			preNgxDependency.memoryBarrierCount = 1;
			preNgxDependency.pMemoryBarriers = &preNgxBarrier;

			vkCmdPipelineBarrier2(commandBuffer, &preNgxDependency);

			auto res = [](const AllocatedImage &img, VkImageAspectFlags aspect, bool rw) {
				return NVSDK_NGX_Create_ImageView_Resource_VK(img.imageView, img.image, { aspect, 0, 1, 0, 1 },
					img.imageFormat, img.imageExtent.width, img.imageExtent.height, rw);
				};

			auto color = res(frameImages._radianceImage, VK_IMAGE_ASPECT_COLOR_BIT, false);
			auto out = res(frameImages._dlssOutputImage, VK_IMAGE_ASPECT_COLOR_BIT, true);
			auto depth = res(frameImages._hardwareDepthImage, VK_IMAGE_ASPECT_DEPTH_BIT, false);
			auto mv = res(frameImages._motionVectorImage, VK_IMAGE_ASPECT_COLOR_BIT, false);
			auto nrm = res(frameImages._normalRoughnessImage, VK_IMAGE_ASPECT_COLOR_BIT, false);
			auto diff = res(frameImages._diffuseAlbedoImage, VK_IMAGE_ASPECT_COLOR_BIT, false);
			auto spec = res(frameImages._specularAlbedoImage, VK_IMAGE_ASPECT_COLOR_BIT, false);
			auto shd = res(frameImages._specHitDistImage, VK_IMAGE_ASPECT_COLOR_BIT, false);

			glm::mat4 view = _camera.getView();
			glm::mat4 proj = _camera.getProj(float(_renderExtent.width) / float(_renderExtent.height));

			NVSDK_NGX_VK_DLSSD_Eval_Params e{};
			e.pInColor = &color;  
			e.pInOutput = &out;  
			e.pInDepth = &depth;  
			e.pInMotionVectors = &mv;
			e.pInNormals = &nrm;  
			e.pInDiffuseAlbedo = &diff;  
			e.pInSpecularAlbedo = &spec;  
			e.pInSpecularHitDistance = &shd;
			e.pInWorldToViewMatrix = glm::value_ptr(view);   // no transpose
			e.pInViewToClipMatrix = glm::value_ptr(proj);
			e.InJitterOffsetX = _cameraData.jitter.x;
			e.InJitterOffsetY = _cameraData.jitter.y;
			e.InMVScaleX = float(_renderExtent.width);
			e.InMVScaleY = -float(_renderExtent.height);
			e.InRenderSubrectDimensions = { _renderExtent.width, _renderExtent.height };
			e.InReset = static_cast<int>(_rrReset);
			if (_rrReset) _rrReset = false;
			e.InFrameTimeDeltaInMsec = static_cast<float>(_elapsed);

			vkCmdBindDescriptorSets(commandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE, _ngxEmptyPipelineLayout, 0, 1, &_ngxEmptySet, 0, nullptr);
			NVSDK_NGX_CHECK(NGX_VULKAN_EVALUATE_DLSSD_EXT(commandBuffer, _ngxRrHandle, _ngxParams, &e));
			_rrReset = false;

			VkImageMemoryBarrier2 postNgxBarrier{ .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2 };
			postNgxBarrier.srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
			postNgxBarrier.srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
			postNgxBarrier.dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
			postNgxBarrier.dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_READ_BIT;
			postNgxBarrier.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
			postNgxBarrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
			postNgxBarrier.image = frameImages._dlssOutputImage.image;
			postNgxBarrier.subresourceRange = init::imageSubresourceRange(VK_IMAGE_ASPECT_COLOR_BIT);
			VkDependencyInfo postNgxDependency{ .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO };
			postNgxDependency.imageMemoryBarrierCount = 1;
			postNgxDependency.pImageMemoryBarriers = &postNgxBarrier;
			vkCmdPipelineBarrier2(commandBuffer, &postNgxDependency);

			_dispatchTable.cmdBindResourceHeapEXT(commandBuffer, &imageHeapBind);
			_dispatchTable.cmdBindSamplerHeapEXT(commandBuffer, &samplerHeapBind);

#if DEBUG_LABELS
			_dispatchTable.cmdEndDebugUtilsLabelEXT(commandBuffer);
#endif
		}
#endif

#if DEBUG_LABELS
		VkDebugUtilsLabelEXT postLabel{ .sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_LABEL_EXT };
		postLabel.pLabelName = "Post";

		_dispatchTable.cmdBeginDebugUtilsLabelEXT(commandBuffer, &postLabel);
#endif

		//Now do the post pass
		//Transition the swap chain image layout for writing from the post process compute
		util::transitionImageLayout(commandBuffer, swapChainImage, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
			VK_PIPELINE_STAGE_2_NONE, VK_ACCESS_2_NONE, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT);
		swapChainLayout = VK_IMAGE_LAYOUT_GENERAL;

		//Call the post process
		PushConstantsPost pcp{};
		pcp.outputImageIdx = swapChainImageIndex;
		// Storage writes map shader component 0 onto the format's first channel.
		// For B8G8R8A8 that channel is blue, so the post shader swaps R and B.
		pcp.swapRedBlue = _swapChainImageFormat == VK_FORMAT_B8G8R8A8_UNORM ? 1 : 0;
		pcp.flags = static_cast<EngineStateFlags>(flags);
		pcp.imageSet = _totalFrames % FRAME_IMAGE_SETS; //Read the radiance the pathtracer wrote this frame

		vkCmdBindPipeline(commandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE, _pipelinePost);
		VkPushDataInfoEXT pushDataPost{ .sType = VK_STRUCTURE_TYPE_PUSH_DATA_INFO_EXT };
		pushDataPost.offset = 0;
		pushDataPost.data = { &pcp, sizeof(PushConstantsPost) };
		_dispatchTable.cmdPushDataEXT(commandBuffer, &pushDataPost);
		vkCmdDispatch(commandBuffer, (_swapChainExtent.width + 15) / 16, (_swapChainExtent.height + 15) / 16, 1);

#if DEBUG_LABELS
		_dispatchTable.cmdEndDebugUtilsLabelEXT(commandBuffer);
#endif
	}
	else { //This conditional is rather...distended lol
#if DEBUG_LABELS
		VkDebugUtilsLabelEXT debugViewLabel{ .sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_LABEL_EXT };
		debugViewLabel.pLabelName = "Debug view blit";

		_dispatchTable.cmdBeginDebugUtilsLabelEXT(commandBuffer, &debugViewLabel);
#endif

		//Blit the selected g-buffer image straight into the swap chain
		const AllocatedImage *debugImage = nullptr;
		auto &frameImages = _frameImages[_totalFrames % FRAME_IMAGE_SETS];
		switch (_debugView) {
		case EngineDebugView::DIFFUSE_ALBEDO: debugImage = &frameImages._diffuseAlbedoImage; break;
		case EngineDebugView::SPECULAR_ALBEDO: debugImage = &frameImages._specularAlbedoImage; break;
		case EngineDebugView::NORMALS: debugImage = &frameImages._normalRoughnessImage; break;
		case EngineDebugView::DEPTH: debugImage = &frameImages._linearDepthImage; break;
		case EngineDebugView::ORCA_ALBEDO: debugImage = &frameImages._albedoEmissionImage; break;
		default: break;
		}

		util::transitionImageLayout(commandBuffer, swapChainImage, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
		swapChainLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;

		VkImageSubresourceRange clearRange = init::imageSubresourceRange(VK_IMAGE_ASPECT_COLOR_BIT);
		VkClearColorValue clearValue = { { 0.f, 0.f, 0.f, 1.f } };
		vkCmdClearColorImage(commandBuffer, swapChainImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &clearValue, 1, &clearRange);

		util::transitionImageLayout(commandBuffer, debugImage->image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);

		VkImageBlit2 blitRegion{ .sType = VK_STRUCTURE_TYPE_IMAGE_BLIT_2 };
		blitRegion.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
		blitRegion.srcOffsets[1] = { static_cast<int32_t>(_renderExtent.width), static_cast<int32_t>(_renderExtent.height), 1 };
		blitRegion.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
		blitRegion.dstOffsets[1] = { static_cast<int32_t>(_swapChainExtent.width), static_cast<int32_t>(_swapChainExtent.height), 1 };

		VkBlitImageInfo2 blitInfo{ .sType = VK_STRUCTURE_TYPE_BLIT_IMAGE_INFO_2 };
		blitInfo.srcImage = debugImage->image;
		blitInfo.srcImageLayout = VK_IMAGE_LAYOUT_GENERAL;
		blitInfo.dstImage = swapChainImage;
		blitInfo.dstImageLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
		blitInfo.regionCount = 1;
		blitInfo.pRegions = &blitRegion;
		blitInfo.filter = VK_FILTER_NEAREST; //Linear filtering isn't guaranteed for R32_SFLOAT (depth)

		vkCmdBlitImage2(commandBuffer, &blitInfo);

#if DEBUG_LABELS
		_dispatchTable.cmdEndDebugUtilsLabelEXT(commandBuffer);
#endif
	}

	if (_showGui) {
#if DEBUG_LABELS
		VkDebugUtilsLabelEXT imguiLabel{ .sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_LABEL_EXT };
		imguiLabel.pLabelName = "ImGui";

		_dispatchTable.cmdBeginDebugUtilsLabelEXT(commandBuffer, &imguiLabel);
#endif

		util::transitionImageLayout(commandBuffer, swapChainImage, swapChainLayout, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, 
			VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT);

		drawImgui(commandBuffer, _swapChainImageViews[swapChainImageIndex]);

		//Transition image for presentation
		util::transitionImageLayout(commandBuffer, swapChainImage, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);

#if DEBUG_LABELS
		_dispatchTable.cmdEndDebugUtilsLabelEXT(commandBuffer);
#endif
	}
	else {
		util::transitionImageLayout(commandBuffer, swapChainImage, swapChainLayout, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
	}

	const bool saveGBuffer = _saveGBuffer;
	if (saveGBuffer) {
		_saveGBuffer = false;
		recordGBufferReadback(commandBuffer);
	}

	VK_CHECK(vkEndCommandBuffer(commandBuffer));

	VkCommandBufferSubmitInfo commandBufferSubmitInfo = init::commandBufferSubmitInfo(commandBuffer);

	// The cache is one buffer shared by every frame in flight. The semaphore chains
	// this frame's resolve and ray tracing behind the previous frame's.
	const VkPipelineStageFlags2 sharcStages = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_RAY_TRACING_SHADER_BIT_KHR;
	std::array<VkSemaphoreSubmitInfo, 2> waits = {
		init::semaphoreSubmitInfo(VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, currFrame._swapChainSemaphore),
		init::semaphoreSubmitInfo(sharcStages, _sharcSemaphore)
	};
	std::array<VkSemaphoreSubmitInfo, 2> signals = {
		init::semaphoreSubmitInfo(VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, _renderCompleteSemaphores[swapChainImageIndex]),
		init::semaphoreSubmitInfo(sharcStages, _sharcSemaphore)
	};
	const uint32_t waitCount = _sharcSemaphoreWait ? 2u : 1u;

	//Submit
	VkSubmitInfo2 submit = init::submitInfo(&commandBufferSubmitInfo, signals.data(), waits.data(), signals.size(), waitCount);
	VK_CHECK(vkQueueSubmit2(_queue, 1, &submit, currFrame._renderFence));
	_sharcSemaphoreWait = true;

	if (saveGBuffer) {
		VK_CHECK(vkWaitForFences(_device, 1, &currFrame._renderFence, true, 10000000000));
		writeGBufferImages();
	}

	//TODO: Present
	VkPresentInfoKHR presentInfo{};
	presentInfo.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
	presentInfo.pNext = nullptr;
	presentInfo.swapchainCount = 1;
	presentInfo.pSwapchains = &_swapChain;
	presentInfo.pWaitSemaphores = &_renderCompleteSemaphores[swapChainImageIndex];
	presentInfo.waitSemaphoreCount = 1;

	presentInfo.pImageIndices = &swapChainImageIndex;

	result = vkQueuePresentKHR(_queue, &presentInfo);
	if (result == VK_ERROR_OUT_OF_DATE_KHR || result == VK_SUBOPTIMAL_KHR) {
		_resize = true;
		return;
	}
	++_totalFrames;
	++_frameNum;
}

void Engine::resize() {
	int width, height;
	SDL_GetWindowSizeInPixels(_window, &width, &height);

	if (width == 0 || height == 0) return;

	_windowExtent = VkExtent2D(width, height);

	vkDeviceWaitIdle(_device);

	//Destroy and recreate the swap chain
	destroySwapChain();
	createSwapChain(width, height);
	initSwapChainDescriptors();

	//Destroy and recreate the radiance image
	updateRenderExtent();

	if (_rrAvailable) {
		destroyDLSSFeature();
		createDLSSFeature();
	}

	destroyFrameImages();
	createFrameImages();
	initFrameImageDescriptors();

	_frameNum = 0;
	_resize = false;
}

void Engine::destroySwapChain() {
	for (auto swapChainImageView : _swapChainImageViews) vkDestroyImageView(_device, swapChainImageView, nullptr);
	_swapChainImages.clear();
	_swapChainImageViews.clear();
	_swapChainImageViewCreateInfos.clear();

	vkDestroySwapchainKHR(_device, _swapChain, nullptr);
}

void Engine::init() {
	initWindow();
	initVulkan();
	createSwapChain(WIDTH, HEIGHT);

	_allocator.init(_instance, _physicalDevice, _device);

	initCommandResources();
	initSyncStructures();

	_allocator.setCommandInfo(_queue, _immCommandBuffer, _immFence);

	updateRenderExtent();
	if (_rrAvailable) createDLSSFeature();
	createFrameImages();
	initDescriptorHeaps();

	loadHdrImage("./hdrs/kloofendal_48d_partly_cloudy_puresky_4k.hdr");
	initSwapChainDescriptors();
	initFrameImageDescriptors();

	_loaded = true;

	//Load default scene
	std::string path = "./models/volcanic_obsidian_chamber.glb";
	loadScene(path);

	createSharcBuffers();
	initGPUHashMaps();
	createSparsePixelBuffers();
	loadFastNoise();

	initPipelinePathtracer();
	initPipelineRaster();
	initPipelineUpdate();
	initPipelineDownrez();
	initPipelineResolve();
	initPipelinePost();
	initPipelineSelection();

	initImgui();

	_camera.toCameraData(_cameraData, float(_renderExtent.width) / float(_renderExtent.height));

	_start = std::chrono::steady_clock::now();
}

void Engine::run() {
	SDL_Event e;

	bool quit = false;

	while (!quit) {

		//Handle events
		while (SDL_PollEvent(&e) != 0) {
			ImGui_ImplSDL3_ProcessEvent(&e);

			if (e.type == SDL_EVENT_QUIT) quit = true;

			if (e.type == SDL_EVENT_WINDOW_MINIMIZED) _minimized = true;

			if (e.type == SDL_EVENT_WINDOW_RESTORED) _minimized = false;

			if (e.type == SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED) _resize = true;

			if (e.type == SDL_EVENT_KEY_DOWN && !e.key.repeat && e.key.key == SDLK_F1) _showGui = !_showGui;

			//TODO: Handle camera movement
			if (!_driving && !_io->WantCaptureMouse) {
				_camera.processEvent(e);
			}
		}

		if (_minimized) {
			_prev = 0;
			SDL_Delay(10);
			continue;
		}

		if (_resize) resize();

		draw();
	}
}

void Engine::cleanup() {
	if (_loaded) {
		vkDeviceWaitIdle(_device);

		if (_sceneDataBuffer.loaded) _allocator.destroyBuffer(_sceneDataBuffer);
		if (_scene.loaded) loader::destroyScene(_device, _allocator, _scene, _dispatchTable);

		if (_envAliasTable.loaded) _allocator.destroyBuffer(_envAliasTable);
		if (_gbufferReadback.loaded) _allocator.destroyBuffer(_gbufferReadback);

		destroySwapChain();
		destroyFrameImages();
		if (_rrAvailable) destroyDLSSFeature();
		if (_hdrLoaded) _allocator.destroyImage(_hdrImage);

		_deletionQueue.flush();

		_allocator.cleanup();

		SDL_Vulkan_DestroySurface(_instance, _surface, nullptr);
		SDL_DestroyWindow(_window);

		vkb::destroy_device(_vkbData.device);
		vkb::destroy_instance(_vkbData.instance); //Handles debug messenger destruction
	}

	_loaded = false;
}