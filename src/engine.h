#pragma once
#include <array>
#include <vector>

#include <vulkan/vk_enum_string_helper.h>
#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>
#include <VkBootstrap.h>
#include <chrono>

#include "imgui.h"
#include "backends/imgui_impl_sdl3.h"
#include "backends/imgui_impl_vulkan.h"

#include "geometry.h"
#include "util.h"
#include "allocator.h"
#include "camera.h"

enum class GpuPass : uint32_t {
	Frame, Tlas, Depth, GBuffer, SelectionScore, SelectionPick, OrcaClear,
	SparseTrace, OrcaDownrez,
	Downrez0, Downrez1, Downrez2, Downrez3, Downrez4, Downrez5, Downrez6,
	SharcResolve, Reconstruction, Dlss, Post, DebugBlit, ImGui, Count
};

constexpr uint32_t GPU_PASS_COUNT = static_cast<uint32_t>(GpuPass::Count);
constexpr uint32_t GPU_TIMESTAMP_COUNT = GPU_PASS_COUNT * 2;
static_assert(HASHMAP_MAX_LOD - HASHMAP_MIN_LOD == 7);

struct FrameResources {
	VkCommandPool _commandPool{ VK_NULL_HANDLE };
	VkCommandBuffer _commandBuffer{ VK_NULL_HANDLE };
	VkQueryPool _timestampPool{ VK_NULL_HANDLE };
	std::array<bool, GPU_PASS_COUNT> _timedPasses{};
	bool _timestampsPending{ false };

	//Probably want to configure a more complex synchronization system, given we could probably run frames more in parallel
	//Subject to profiling
	VkSemaphore _swapChainSemaphore{ VK_NULL_HANDLE }; //Wait to perform rendering operations on the GPU until the swap chain semaphore is signalled
	VkFence _renderFence{ VK_NULL_HANDLE }; //Wait to record the command buffer until the fence is signalled
	AllocatedBuffer _sharcConfigBuffer;

	AllocatedBuffer _cameraBuffer{};

	//buffers for sparse pixel paths, each frame has its own buffer
	AllocatedBuffer _sparsePixelBuffer{};
	// for scorePass and pickPass communication (selection.slang)
	AllocatedBuffer _selectionStateBuffer{};
	AllocatedBuffer _firstBounceBuffer{};

};

struct FrameImages {
	//Given we're not accumulating, I think we ought to move a lot of the images here

	AllocatedImage _radianceScoreImage{};
	AllocatedImage _albedoEmissionImage{};
	AllocatedImage _metallicTransmissionIorImage{};
	AllocatedImage _linearDepthImage{};
	AllocatedImage _normalRoughnessImage{};
	AllocatedImage _motionVectorImage{};
	AllocatedImage _hardwareDepthImage{};
	AllocatedImage _postImage{};

	//TBD
	AllocatedImage _diffuseAlbedoImage{};
	AllocatedImage _specularAlbedoImage{};
	AllocatedImage _specHitDistImage{};
	AllocatedImage _dlssOutputImage{};

	VkImageViewCreateInfo _radianceScoreImageInfo{};
	VkImageViewCreateInfo _albedoEmissionImageInfo{};
	VkImageViewCreateInfo _metallicTransmissionIorImageInfo{};
	VkImageViewCreateInfo _linearDepthImageInfo{};
	VkImageViewCreateInfo _normalRoughnessImageInfo{};
	VkImageViewCreateInfo _motionVectorImageInfo{};
	VkImageViewCreateInfo _hardwareDepthImageInfo{};
	VkImageViewCreateInfo _postImageInfo{};

	VkImageViewCreateInfo _diffuseAlbedoImageInfo{};
	VkImageViewCreateInfo _specularAlbedoImageInfo{};
	VkImageViewCreateInfo _specHitDistImageInfo{};
	VkImageViewCreateInfo _dlssOutputImageInfo{};
};

struct VkbData {
	vkb::Instance instance;
	vkb::Device device;
	vkb::PhysicalDevice physicalDevice;
	vkb::Swapchain swapChain;
};

struct DeviceProperties {
	VkPhysicalDeviceProperties2 properties{ .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2 };
	VkPhysicalDeviceRayTracingPipelinePropertiesKHR rtProperties{ .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_PROPERTIES_KHR };
	VkPhysicalDeviceAccelerationStructurePropertiesKHR asProperties{ .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_PROPERTIES_KHR };
	VkPhysicalDeviceDescriptorHeapPropertiesEXT dhProperties{ .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_HEAP_PROPERTIES_EXT };
};

constexpr int WIDTH = 1920;
constexpr int HEIGHT = 1080;

constexpr int MAX_SWAPCHAIN_SIZE = 4;
constexpr int FRAMES_IN_FLIGHT = 3;
constexpr int FRAME_IMAGE_SETS = FRAMES_IN_FLIGHT - 1;

//DLSS images also serve as the g-buffer for ORCA
//0: radiance image
//1: diffuse-albedo
//2: specular-albedo (+packed transmissiveness and IOR)
//3: normal-roughness
//4: view-depth
//5: motion vectors
//6: specular hit distance
//7: dlss output
//8: ORCA albedo (+metallic?)
//9: TODO: post

constexpr uint32_t RASTER_GBUFFER_SIZE = 5;

constexpr std::array FRAME_IMAGE_FORMATS = {
	VK_FORMAT_R32G32B32A32_SFLOAT, //Radiance, Score
	VK_FORMAT_R16G16B16A16_SFLOAT, //Albedo-Emission
	VK_FORMAT_R8G8B8A8_UNORM, //Metallic, Transmission, IOR
	VK_FORMAT_R32_SFLOAT, //Depth (for position reconstruction)
	VK_FORMAT_R16G16B16A16_SFLOAT, //Normal-roughness
	VK_FORMAT_R16G16_SFLOAT, //Motion vectors
	VK_FORMAT_D32_SFLOAT, //hardware depth

	VK_FORMAT_R8G8B8A8_UNORM, //Diffuse albedo
	VK_FORMAT_R8G8B8A8_UNORM, //Specular albedo
	VK_FORMAT_R16_SFLOAT, //Specular hit distance
	VK_FORMAT_R16G16B16A16_SFLOAT //DLSS Output image
	//Other images here
};

constexpr int ENGINE_IMAGES = FRAME_IMAGE_FORMATS.size() * FRAME_IMAGE_SETS;
constexpr int HDR_IMAGES = 1;
constexpr int N_IMAGE_DESCRIPTORS = 4096;
constexpr int N_SAMPLER_DESCRIPTORS = 256;

constexpr int MAX_BOUNCES = 10;

//FOR DLSS
constexpr const char *PROJECT_ID = "9b0b45b1-6bdf-4aa8-a558-12cbd89a45a5";
constexpr const char *PROJECT_VERSION = "0.1.0";

struct NVSDK_NGX_Parameter;
struct NVSDK_NGX_Handle;

enum EngineDebugView : uint8_t {
	PATHTRACED, DIFFUSE_ALBEDO, SPECULAR_ALBEDO, NORMALS, DEPTH, ORCA_ALBEDO
};

class Engine {
private:
	bool _loaded{ false };

	VkExtent2D _windowExtent{ WIDTH, HEIGHT };

	//Vulkan handles
	VkInstance _instance;
	VkPhysicalDevice _physicalDevice;
	VkDevice _device;
	VkSurfaceKHR _surface;

	VkSwapchainKHR _swapChain;
	VkExtent2D _swapChainExtent;
	VkFormat _swapChainImageFormat;
	std::vector<VkImage> _swapChainImages;
	std::vector<VkImageView> _swapChainImageViews;
	std::vector<VkImageViewCreateInfo> _swapChainImageViewCreateInfos;

	VkQueue _queue;
	uint32_t _queueFamilyIdx;

	//TODO: Consider adding more command pools
	VkCommandPool _immCommandPool;
	VkCommandBuffer _immCommandBuffer;

	VkPipeline _pipelineDepth;
	VkPipeline _pipelineRaster;

	VkPipeline _pipelineSelectionScore;
	VkPipeline _pipelineSelectionPick;

	VkPipeline _pipelinePathtracer;
	VkPipeline _pipelineSharcUpdate;
	VkPipeline _pipelineDownrez;
	VkPipeline _pipelineResolve;
	VkPipeline _pipelinePost;

	VkbData _vkbData;

	//VMA Allocator
	Allocator _allocator;

	//Synchronization resources
	std::vector<FrameResources> _frameResources;
	std::vector<VkSemaphore> _renderCompleteSemaphores;
	VkFence _immFence; //Fence to avoid overwriting the immediate command buffer

	//Other handles
	SDL_Window *_window{ nullptr };

	//Tables that manage and store Vulkan function pointers
	vkb::DispatchTable _dispatchTable;
	vkb::InstanceDispatchTable _instanceDispatchTable;

	//Cached Vulkan physical device properties
	DeviceProperties _deviceProperties;

	//Descriptor heap information (only 1 resource heap and 1 sampler heap can be bound at once)
	HeapLayout _samplerHeapLayout;
	AllocatedBuffer _samplerHeap;

	HeapLayout _imageHeapLayout;
	AllocatedBuffer _imageHeap;

	bool _showGui{ true };
	ImGuiIO *_io{ nullptr };
	Camera _camera{};
	CameraData _cameraData{}; //Persists across frames so prevViewProj carries last frame's matrix
	Camera _cameraBeforeDriving{};
	bool _driving{ false };
	bool _wasDriving{ false };
	int _drivingUpdateFrames{ 0 };
	float _drivingElevation{ 0.3f };
	glm::vec3 _drivingPosition{ 0.f };
	float _drivingScale{ 80.f };
	glm::vec3 _drivingEuler{ 0.f, 180.f, 0.f }; // Initial model orientation
	glm::vec3 _drivingCameraOffset{ 0.f, 2.6f, 5.4f };
	float _drivingHeading{ 0.f };
	float _drivingSpeed{ 0.f };
	float _drivingTurnSpeed{ 0.f };
	float _drivingMaxSpeed{ 10.f };
	float _drivingMaxTurnSpeed{ 120.f };

	EngineDebugView _debugView{ EngineDebugView::PATHTRACED };

	//Vulkan raytracing objects
	Scene _scene{};

	PushConstantsPathtracer _pcpt{};
	SceneData _sceneData{};
	AllocatedBuffer _sceneDataBuffer;

	//IBL
	bool _hdrLoaded{ false };
	AllocatedImage _hdrImage{};
	VkImageViewCreateInfo _hdrImageViewCreateInfo;

	//For the shader binding table
	VkStridedDeviceAddressRegionKHR _rayGenerationRegion{};
	VkStridedDeviceAddressRegionKHR _missRegion{};
	VkStridedDeviceAddressRegionKHR _hitRegion{};
	VkStridedDeviceAddressRegionKHR _callRegion{};

	AllocatedBuffer _sbtBuffer;
	AllocatedBuffer _sharcUpdateSbtBuffer;
	VkStridedDeviceAddressRegionKHR _sharcUpdateRayGenerationRegion{};
	VkStridedDeviceAddressRegionKHR _sharcUpdateMissRegion{};
	VkStridedDeviceAddressRegionKHR _sharcUpdateHitRegion{};
	VkStridedDeviceAddressRegionKHR _sharcUpdateCallRegion{};

	AllocatedImage _radianceImage;
	VkImageViewCreateInfo _radianceImageViewCreateInfo;

	AllocatedBuffer _envAliasTable;

	//For DLSS
	NVSDK_NGX_Parameter *_ngxParams{ nullptr };
	NVSDK_NGX_Handle *_ngxRrHandle{ nullptr };

	//Binding an empty legacy descriptor set takes the command buffer out of descriptor heap mode, which NGX needs to write its output
	VkDescriptorSetLayout _ngxEmptySetLayout{ VK_NULL_HANDLE };
	VkPipelineLayout _ngxEmptyPipelineLayout{ VK_NULL_HANDLE };
	VkDescriptorPool _ngxEmptyPool{ VK_NULL_HANDLE };
	VkDescriptorSet _ngxEmptySet{ VK_NULL_HANDLE };
	VkExtent2D _renderExtent{};
	bool _rrAvailable{ false };
	bool _dlssEnabled{ false };
	bool _debugNoCache{ false };
	bool _debugNoJitter{ false };
	bool _rrReset{ false };


	std::array<FrameImages, FRAME_IMAGE_SETS> _frameImages;

	//GPU hash maps
	std::vector<HashMap> _hashMaps;

	//Timings
	std::chrono::steady_clock::time_point _start;
	long long _prev{ 0ll };
	double _elapsed{ 0.0 };
	std::chrono::steady_clock::time_point _gpuTimingWindowStart{};
	std::array<double, GPU_PASS_COUNT> _gpuTimingSumsMs{};
	std::array<uint64_t, GPU_PASS_COUNT> _gpuTimingSamples{};
	uint64_t _gpuTimestampMask{ 0 };
	double _gpuTimestampPeriodMs{ 0.0 };

	// SHaRC cache. Same entry count in every buffer; hash keys are 8 bytes and the
	// other two records are 16. Cleared to zero, which is an empty hash slot.
	AllocatedBuffer _sharcHashEntries;
	AllocatedBuffer _sharcAccumulation;
	AllocatedBuffer _sharcResolved;
	AllocatedBuffer _sharcLockBuffer; // One uint32_t per hash entry; 0 = unlocked.
	
	glm::vec3 _sharcCameraPositionPrev{ 0.f };
	bool _sharcCameraInitialized{ false };
	VkSemaphore _sharcSemaphore{ VK_NULL_HANDLE };
	bool _sharcSemaphoreWait{ false };

	float _sharcSceneScale{ 50.f };
	bool _sharcEnabled{ true };
	bool _sharcHeatmap{ false };
	bool _hashMapHeatMap{ false };
	uint32_t _sharcAccumulationFrameNum{ 8 };
	uint32_t _sharcStaleFrameNumMax{ 64 };

	// specular heuristics toggles
	bool  _selSpecularHeuristics{ true };
	bool  _selBalancing{ true };
	float _selThresholdRate{ 1.0f / 16.0f };
	float _selMirrorMaxRate{ 1.0f };
	float _selRoughnessMax{ 0.4f };
	bool  _selDebugView{ false };

	//Deletion queue to handle object destruction
	//TODO: VkGuide, from which I got this implementation, mentioned a better way to do it, so that's something I might want to look into
	DeletionQueue _deletionQueue;

	void initWindow();
	void initVulkan();

	void createSwapChain(int width, int height);
	void destroySwapChain();
	void initSwapChainDescriptors();

	void createFrameImages();
	void destroyFrameImages();
	void initFrameImageDescriptors();

	void initCommandResources();
	void initSyncStructures();
	void initGpuTimings();
	void collectGpuTimings(FrameResources &frame);
	void beginGpuPass(VkCommandBuffer commandBuffer, GpuPass pass);
	void endGpuPass(VkCommandBuffer commandBuffer, GpuPass pass);

	void createDLSSFeature();
	void destroyDLSSFeature();
	void updateRenderExtent();

	void initDescriptorHeaps();

	void loadHdrImage(const std::string &path);

	void writeSceneDescriptors();
	void writeImageDescriptor(uint32_t slot, const VkImageViewCreateInfo &viewInfo, VkDescriptorType type, VkImageLayout layout);

	void initImgui();

	void loadScene(const std::string &file);

	void initPipelinePathtracer();
	void initPipelineUpdate();
	void initPipelineDownrez();
	void initPipelineResolve();
	void initPipelineRaster();
	void initPipelinePost();
	void initPipelineSelection();

	void createSharcBuffers();
	void updateSharc(VkCommandBuffer commandBuffer);
	void resolveSharc(VkCommandBuffer commandBuffer);
	void downrezHashMap(VkCommandBuffer commandBuffer, HashMap& hashmap);
	void updateSelection(VkCommandBuffer commandBuffer);

	void createSparsePixelBuffers();

	void initGPUHashMaps();

	void drawImgui(VkCommandBuffer commandBuffer, VkImageView targetImageView);
	void rasterize(VkCommandBuffer commandBuffer, EngineStateFlags flags);
	void draw();
	void updateDriving(float deltaSeconds);

	void resize();

	uint32_t _totalFrames{ 0 };
	uint32_t _frameNum{ 0 };
	bool _resize{ false };
	bool _minimized{ false };
	uint32_t _sparsePixelCount = 0;

	//Helpers
	inline FrameResources &getCurrFrame() { return _frameResources[_totalFrames % FRAMES_IN_FLIGHT]; }

public:
	void init();
	void run();
	void cleanup();

	Engine() = default;

	//Prevent copy-construction and assignment
	Engine(const Engine &) = delete;
	Engine & operator=(const Engine &) = delete;
};

inline Engine *loadedEngine{ nullptr };
