#ifdef DXE_OPENXR

#include "Precomp.h"
#include "OpenXRSystem.h"
#include "Engine.h"
#include "Packages/Engine/UViewport.h"
#include "Packages/Engine/Actors/Pawn/UPlayerPawn.h"
#include "Packages/Extension/Windows/TabGroup/URootWindow.h"
#include "RenderDevice/Vulkan/VulkanRenderDevice.h"
#include "Utils/Logger.h"
#include <dxwidgets/window/window.h>
#include <SDL3/SDL_system.h>
#include <cmath>
#include <cstring>
#include <algorithm>

#define XR_CHECK(call, msg) \
	do { \
		XrResult _res = (call); \
		if (XR_FAILED(_res)) { \
			LogMessage(std::string("OpenXR ERROR: ") + (msg) + " (XrResult=" + std::to_string((int)_res) + ")"); \
			return false; \
		} \
	} while (0)

OpenXRSystem& OpenXRSystem::Get()
{
	static OpenXRSystem instance;
	return instance;
}

bool OpenXRSystem::InitLoaderAndInstance()
{
	if (Instance != XR_NULL_HANDLE)
		return true;

	JNIEnv* env = (JNIEnv*)SDL_GetAndroidJNIEnv();
	jobject activity = (jobject)SDL_GetAndroidActivity();
	if (!env || !activity)
	{
		LogMessage("OpenXR ERROR: SDL_GetAndroidJNIEnv / SDL_GetAndroidActivity returned null");
		return false;
	}
	JavaVM* vm = nullptr;
	env->GetJavaVM(&vm);
	if (!vm)
	{
		LogMessage("OpenXR ERROR: GetJavaVM failed");
		return false;
	}

	PFN_xrInitializeLoaderKHR pfnInitLoader = nullptr;
	XR_CHECK(xrGetInstanceProcAddr(XR_NULL_HANDLE, "xrInitializeLoaderKHR", (PFN_xrVoidFunction*)&pfnInitLoader),
		"xrGetInstanceProcAddr(xrInitializeLoaderKHR)");

	XrLoaderInitInfoAndroidKHR loaderInit = { XR_TYPE_LOADER_INIT_INFO_ANDROID_KHR };
	loaderInit.applicationVM = vm;
	loaderInit.applicationContext = activity;
	XR_CHECK(pfnInitLoader((const XrLoaderInitInfoBaseHeaderKHR*)&loaderInit), "xrInitializeLoaderKHR");

	const char* extensions[] = {
		XR_KHR_ANDROID_CREATE_INSTANCE_EXTENSION_NAME,
		XR_KHR_VULKAN_ENABLE2_EXTENSION_NAME,
	};

	XrInstanceCreateInfoAndroidKHR androidCreateInfo = { XR_TYPE_INSTANCE_CREATE_INFO_ANDROID_KHR };
	androidCreateInfo.applicationVM = vm;
	androidCreateInfo.applicationActivity = activity;

	XrInstanceCreateInfo createInfo = { XR_TYPE_INSTANCE_CREATE_INFO };
	createInfo.next = &androidCreateInfo;
	std::strncpy(createInfo.applicationInfo.applicationName, "Deus Ex VR", XR_MAX_APPLICATION_NAME_SIZE - 1);
	createInfo.applicationInfo.applicationVersion = 1;
	std::strncpy(createInfo.applicationInfo.engineName, "DXEngine", XR_MAX_ENGINE_NAME_SIZE - 1);
	createInfo.applicationInfo.engineVersion = 1;
	createInfo.applicationInfo.apiVersion = XR_API_VERSION_1_0;
	createInfo.enabledExtensionCount = (uint32_t)(sizeof(extensions) / sizeof(extensions[0]));
	createInfo.enabledExtensionNames = extensions;

	XR_CHECK(xrCreateInstance(&createInfo, &Instance), "xrCreateInstance");

	XrInstanceProperties instProps = { XR_TYPE_INSTANCE_PROPERTIES };
	if (XR_SUCCEEDED(xrGetInstanceProperties(Instance, &instProps)))
	{
		LogMessage(std::string("OpenXR runtime: ") + instProps.runtimeName);
	}

	XrSystemGetInfo systemInfo = { XR_TYPE_SYSTEM_GET_INFO };
	systemInfo.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
	XR_CHECK(xrGetSystem(Instance, &systemInfo, &SystemId), "xrGetSystem");

	XrSystemProperties sysProps = { XR_TYPE_SYSTEM_PROPERTIES };
	if (XR_SUCCEEDED(xrGetSystemProperties(Instance, SystemId, &sysProps)))
	{
		LogMessage(std::string("OpenXR system: ") + sysProps.systemName +
			" (max swapchain " + std::to_string(sysProps.graphicsProperties.maxSwapchainImageWidth) +
			"x" + std::to_string(sysProps.graphicsProperties.maxSwapchainImageHeight) + ")");
	}

	XR_CHECK(xrGetInstanceProcAddr(Instance, "xrGetVulkanGraphicsRequirements2KHR", (PFN_xrVoidFunction*)&pfnGetVulkanGraphicsRequirements2KHR), "pfnGetVulkanGraphicsRequirements2KHR");
	XR_CHECK(xrGetInstanceProcAddr(Instance, "xrCreateVulkanInstanceKHR", (PFN_xrVoidFunction*)&pfnCreateVulkanInstanceKHR), "pfnCreateVulkanInstanceKHR");
	XR_CHECK(xrGetInstanceProcAddr(Instance, "xrGetVulkanGraphicsDevice2KHR", (PFN_xrVoidFunction*)&pfnGetVulkanGraphicsDevice2KHR), "pfnGetVulkanGraphicsDevice2KHR");
	XR_CHECK(xrGetInstanceProcAddr(Instance, "xrCreateVulkanDeviceKHR", (PFN_xrVoidFunction*)&pfnCreateVulkanDeviceKHR), "pfnCreateVulkanDeviceKHR");

	XrGraphicsRequirementsVulkan2KHR reqs = { XR_TYPE_GRAPHICS_REQUIREMENTS_VULKAN2_KHR };
	XR_CHECK(pfnGetVulkanGraphicsRequirements2KHR(Instance, SystemId, &reqs), "xrGetVulkanGraphicsRequirements2KHR");

	// Install DXGPU Vulkan creation hooks so OpenXR creates both VkInstance and VkDevice
	VulkanInstance::CreateInstanceHook = [this](const VkInstanceCreateInfo* vkCreateInfo, VkInstance* outInstance) -> VkResult {
		XrVulkanInstanceCreateInfoKHR xrVkInfo = { XR_TYPE_VULKAN_INSTANCE_CREATE_INFO_KHR };
		xrVkInfo.systemId = SystemId;
		xrVkInfo.createFlags = 0;
		xrVkInfo.pfnGetInstanceProcAddr = vkGetInstanceProcAddr;
		xrVkInfo.vulkanCreateInfo = vkCreateInfo;
		xrVkInfo.vulkanAllocator = nullptr;
		VkResult vkRes = VK_ERROR_INITIALIZATION_FAILED;
		XrResult xrRes = pfnCreateVulkanInstanceKHR(Instance, &xrVkInfo, outInstance, &vkRes);
		if (XR_FAILED(xrRes))
		{
			LogMessage("OpenXR ERROR: xrCreateVulkanInstanceKHR failed (" + std::to_string((int)xrRes) + ")");
			return vkRes != VK_SUCCESS ? vkRes : VK_ERROR_INITIALIZATION_FAILED;
		}
		return vkRes;
	};

	VulkanDevice::CreateDeviceHook = [this](VkInstance vkInst, VkPhysicalDevice physDev, const VkDeviceCreateInfo* vkCreateInfo, VkDevice* outDevice) -> VkResult {
		XrVulkanGraphicsDeviceGetInfoKHR getInfo = { XR_TYPE_VULKAN_GRAPHICS_DEVICE_GET_INFO_KHR };
		getInfo.systemId = SystemId;
		getInfo.vulkanInstance = vkInst;
		VkPhysicalDevice xrPhysDev = VK_NULL_HANDLE;
		XrResult xrGet = pfnGetVulkanGraphicsDevice2KHR(Instance, &getInfo, &xrPhysDev);
		if (XR_SUCCEEDED(xrGet) && xrPhysDev != VK_NULL_HANDLE)
			physDev = xrPhysDev;

		XrVulkanDeviceCreateInfoKHR xrDevInfo = { XR_TYPE_VULKAN_DEVICE_CREATE_INFO_KHR };
		xrDevInfo.systemId = SystemId;
		xrDevInfo.createFlags = 0;
		xrDevInfo.pfnGetInstanceProcAddr = vkGetInstanceProcAddr;
		xrDevInfo.vulkanPhysicalDevice = physDev;
		xrDevInfo.vulkanCreateInfo = vkCreateInfo;
		xrDevInfo.vulkanAllocator = nullptr;
		VkResult vkRes = VK_ERROR_INITIALIZATION_FAILED;
		XrResult xrRes = pfnCreateVulkanDeviceKHR(Instance, &xrDevInfo, outDevice, &vkRes);
		if (XR_FAILED(xrRes))
		{
			LogMessage("OpenXR ERROR: xrCreateVulkanDeviceKHR failed (" + std::to_string((int)xrRes) + ")");
			return vkRes != VK_SUCCESS ? vkRes : VK_ERROR_INITIALIZATION_FAILED;
		}
		return vkRes;
	};

	LogMessage("OpenXR: loader, instance, and Vulkan hooks ready");
	return true;
}

bool OpenXRSystem::InitSession(VulkanRenderDevice* renderer)
{
	if (Instance == XR_NULL_HANDLE || !renderer || !renderer->Device)
		return false;

	CachedVkDevice = renderer->Device->device;

	XrGraphicsBindingVulkan2KHR binding = { XR_TYPE_GRAPHICS_BINDING_VULKAN2_KHR };
	binding.instance = renderer->Device->Instance->Instance;
	binding.physicalDevice = renderer->Device->PhysicalDevice.Device;
	binding.device = renderer->Device->device;
	binding.queueFamilyIndex = (uint32_t)renderer->Device->GraphicsFamily;
	binding.queueIndex = 0;

	XrSessionCreateInfo sessionInfo = { XR_TYPE_SESSION_CREATE_INFO };
	sessionInfo.next = &binding;
	sessionInfo.systemId = SystemId;
	XR_CHECK(xrCreateSession(Instance, &sessionInfo, &Session), "xrCreateSession");

	// Reference spaces: LOCAL for 6DoF head tracking, VIEW for head-locked HUD quad
	XrReferenceSpaceCreateInfo spaceInfo = { XR_TYPE_REFERENCE_SPACE_CREATE_INFO };
	spaceInfo.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
	spaceInfo.poseInReferenceSpace.orientation = { 0, 0, 0, 1 };
	spaceInfo.poseInReferenceSpace.position = { 0, 0, 0 };
	XR_CHECK(xrCreateReferenceSpace(Session, &spaceInfo, &LocalSpace), "xrCreateReferenceSpace(LOCAL)");

	spaceInfo.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
	XR_CHECK(xrCreateReferenceSpace(Session, &spaceInfo, &ViewSpace), "xrCreateReferenceSpace(VIEW)");

	// Query stereo view configuration
	uint32_t viewCount = 0;
	XR_CHECK(xrEnumerateViewConfigurationViews(Instance, SystemId, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 0, &viewCount, nullptr),
		"xrEnumerateViewConfigurationViews(count)");
	if (viewCount < 2)
	{
		LogMessage("OpenXR ERROR: stereo viewCount < 2");
		return false;
	}
	ViewConfigs[0] = { XR_TYPE_VIEW_CONFIGURATION_VIEW };
	ViewConfigs[1] = { XR_TYPE_VIEW_CONFIGURATION_VIEW };
	uint32_t outCount = 2;
	XR_CHECK(xrEnumerateViewConfigurationViews(Instance, SystemId, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 2, &outCount, ViewConfigs),
		"xrEnumerateViewConfigurationViews");

	// Prefer R8G8B8A8_SRGB on Meta Quest so the OpenXR compositor applies
	// accurate color/gamma without washing out dark scenes.
	uint32_t formatCount = 0;
	XR_CHECK(xrEnumerateSwapchainFormats(Session, 0, &formatCount, nullptr), "xrEnumerateSwapchainFormats(count)");
	std::vector<int64_t> formats(formatCount);
	XR_CHECK(xrEnumerateSwapchainFormats(Session, formatCount, &formatCount, formats.data()), "xrEnumerateSwapchainFormats");

	SwapchainFormat = (VkFormat)formats[0];
	for (int64_t fmt : formats)
	{
		if (fmt == VK_FORMAT_R8G8B8A8_SRGB)
		{
			SwapchainFormat = VK_FORMAT_R8G8B8A8_SRGB;
			break;
		}
	}

	// Create Present render pass & pipelines targeting SwapchainFormat
	renderer->RenderPasses->CreatePresentRenderPass(SwapchainFormat);
	renderer->RenderPasses->CreatePresentPipeline();
	VkRenderPass presentRP = renderer->RenderPasses->Present.RenderPass->renderPass;

	// Scale Quest 3 recommended eye size to 75% (~1548x1656) for locked 72/90 fps
	int eyeW = std::max(640, (int)(ViewConfigs[0].recommendedImageRectWidth * 0.75f) & ~7);
	int eyeH = std::max(640, (int)(ViewConfigs[0].recommendedImageRectHeight * 0.75f) & ~7);
	LogMessage("OpenXR: eye swapchains " + std::to_string(eyeW) + "x" + std::to_string(eyeH) +
		" (recommended " + std::to_string(ViewConfigs[0].recommendedImageRectWidth) + "x" +
		std::to_string(ViewConfigs[0].recommendedImageRectHeight) + "), format=" + std::to_string((int)SwapchainFormat));

	for (int i = 0; i < 2; i++)
	{
		if (!CreateSwapchain(renderer, EyeSwapchains[i], eyeW, eyeH, SwapchainFormat, presentRP))
			return false;
	}

	// Match eyeW x eyeH so SceneTextures is never recreated mid-frame
	if (!CreateSwapchain(renderer, HudSwapchain, eyeW, eyeH, SwapchainFormat, presentRP))
		return false;

	CreateActions();

	LogMessage("OpenXR: session, swapchains, and actions initialized");
	return true;
}

bool OpenXRSystem::CreateSwapchain(VulkanRenderDevice* renderer, OpenXRSwapchain& sc, int width, int height, VkFormat format, VkRenderPass renderPass)
{
	sc.Width = width;
	sc.Height = height;
	sc.Format = format;

	XrSwapchainCreateInfo scInfo = { XR_TYPE_SWAPCHAIN_CREATE_INFO };
	scInfo.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
	scInfo.format = (int64_t)format;
	scInfo.sampleCount = 1;
	scInfo.width = (uint32_t)width;
	scInfo.height = (uint32_t)height;
	scInfo.faceCount = 1;
	scInfo.arraySize = 1;
	scInfo.mipCount = 1;
	XR_CHECK(xrCreateSwapchain(Session, &scInfo, &sc.Handle), "xrCreateSwapchain");

	uint32_t imgCount = 0;
	XR_CHECK(xrEnumerateSwapchainImages(sc.Handle, 0, &imgCount, nullptr), "xrEnumerateSwapchainImages(count)");
	std::vector<XrSwapchainImageVulkan2KHR> xrImages(imgCount, { XR_TYPE_SWAPCHAIN_IMAGE_VULKAN2_KHR });
	XR_CHECK(xrEnumerateSwapchainImages(sc.Handle, imgCount, &imgCount, (XrSwapchainImageBaseHeader*)xrImages.data()), "xrEnumerateSwapchainImages");

	VkDevice dev = renderer->Device->device;
	sc.Images.resize(imgCount);
	sc.ImageViews.resize(imgCount);
	sc.Framebuffers.resize(imgCount);

	for (uint32_t i = 0; i < imgCount; i++)
	{
		sc.Images[i] = xrImages[i].image;

		VkImageViewCreateInfo viewInfo = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
		viewInfo.image = sc.Images[i];
		viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
		viewInfo.format = format;
		viewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		viewInfo.subresourceRange.baseMipLevel = 0;
		viewInfo.subresourceRange.levelCount = 1;
		viewInfo.subresourceRange.baseArrayLayer = 0;
		viewInfo.subresourceRange.layerCount = 1;
		if (vkCreateImageView(dev, &viewInfo, nullptr, &sc.ImageViews[i]) != VK_SUCCESS)
		{
			LogMessage("OpenXR ERROR: vkCreateImageView failed for swapchain image");
			return false;
		}

		VkFramebufferCreateInfo fbInfo = { VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO };
		fbInfo.renderPass = renderPass;
		fbInfo.attachmentCount = 1;
		fbInfo.pAttachments = &sc.ImageViews[i];
		fbInfo.width = (uint32_t)width;
		fbInfo.height = (uint32_t)height;
		fbInfo.layers = 1;
		if (vkCreateFramebuffer(dev, &fbInfo, nullptr, &sc.Framebuffers[i]) != VK_SUCCESS)
		{
			LogMessage("OpenXR ERROR: vkCreateFramebuffer failed for swapchain image");
			return false;
		}
	}
	return true;
}

void OpenXRSystem::DestroySwapchain(VkDevice device, OpenXRSwapchain& sc)
{
	if (device != VK_NULL_HANDLE)
	{
		for (VkFramebuffer fb : sc.Framebuffers)
			if (fb != VK_NULL_HANDLE) vkDestroyFramebuffer(device, fb, nullptr);
		for (VkImageView iv : sc.ImageViews)
			if (iv != VK_NULL_HANDLE) vkDestroyImageView(device, iv, nullptr);
	}
	sc.Framebuffers.clear();
	sc.ImageViews.clear();
	sc.Images.clear();
	if (sc.Handle != XR_NULL_HANDLE)
	{
		xrDestroySwapchain(sc.Handle);
		sc.Handle = XR_NULL_HANDLE;
	}
}

bool OpenXRSystem::CreateActions()
{
	XrActionSetCreateInfo setInfo = { XR_TYPE_ACTION_SET_CREATE_INFO };
	std::strcpy(setInfo.actionSetName, "gameplay");
	std::strcpy(setInfo.localizedActionSetName, "Gameplay");
	setInfo.priority = 0;
	XR_CHECK(xrCreateActionSet(Instance, &setInfo, &ActionSet), "xrCreateActionSet");

	auto makeAction = [&](const char* name, XrActionType type, XrAction& out) -> bool {
		XrActionCreateInfo info = { XR_TYPE_ACTION_CREATE_INFO };
		std::strncpy(info.actionName, name, XR_MAX_ACTION_NAME_SIZE - 1);
		std::strncpy(info.localizedActionName, name, XR_MAX_LOCALIZED_ACTION_NAME_SIZE - 1);
		info.actionType = type;
		return XR_SUCCEEDED(xrCreateAction(ActionSet, &info, &out));
	};

	if (!makeAction("move_stick", XR_ACTION_TYPE_VECTOR2F_INPUT, MoveStickAction) ||
		!makeAction("turn_stick", XR_ACTION_TYPE_VECTOR2F_INPUT, TurnStickAction) ||
		!makeAction("left_trigger", XR_ACTION_TYPE_FLOAT_INPUT, LeftTriggerAction) ||
		!makeAction("right_trigger", XR_ACTION_TYPE_FLOAT_INPUT, RightTriggerAction) ||
		!makeAction("left_grip", XR_ACTION_TYPE_FLOAT_INPUT, LeftGripAction) ||
		!makeAction("right_grip", XR_ACTION_TYPE_FLOAT_INPUT, RightGripAction) ||
		!makeAction("btn_a", XR_ACTION_TYPE_BOOLEAN_INPUT, ButtonAAction) ||
		!makeAction("btn_b", XR_ACTION_TYPE_BOOLEAN_INPUT, ButtonBAction) ||
		!makeAction("btn_x", XR_ACTION_TYPE_BOOLEAN_INPUT, ButtonXAction) ||
		!makeAction("btn_y", XR_ACTION_TYPE_BOOLEAN_INPUT, ButtonYAction) ||
		!makeAction("left_thumb_click", XR_ACTION_TYPE_BOOLEAN_INPUT, LeftThumbClickAction) ||
		!makeAction("right_thumb_click", XR_ACTION_TYPE_BOOLEAN_INPUT, RightThumbClickAction) ||
		!makeAction("menu_btn", XR_ACTION_TYPE_BOOLEAN_INPUT, MenuButtonAction) ||
		!makeAction("right_aim_pose", XR_ACTION_TYPE_POSE_INPUT, RightAimPoseAction))
	{
		LogMessage("OpenXR WARNING: failed to create one or more actions");
		return false;
	}

	auto path = [&](const char* s) -> XrPath {
		XrPath p = XR_NULL_PATH;
		xrStringToPath(Instance, s, &p);
		return p;
	};

	XrActionSuggestedBinding bindings[] = {
		{ MoveStickAction,      path("/user/hand/left/input/thumbstick") },
		{ TurnStickAction,      path("/user/hand/right/input/thumbstick") },
		{ LeftTriggerAction,    path("/user/hand/left/input/trigger/value") },
		{ RightTriggerAction,   path("/user/hand/right/input/trigger/value") },
		{ LeftGripAction,       path("/user/hand/left/input/squeeze/value") },
		{ RightGripAction,      path("/user/hand/right/input/squeeze/value") },
		{ ButtonAAction,        path("/user/hand/right/input/a/click") },
		{ ButtonBAction,        path("/user/hand/right/input/b/click") },
		{ ButtonXAction,        path("/user/hand/left/input/x/click") },
		{ ButtonYAction,        path("/user/hand/left/input/y/click") },
		{ LeftThumbClickAction, path("/user/hand/left/input/thumbstick/click") },
		{ RightThumbClickAction,path("/user/hand/right/input/thumbstick/click") },
		{ MenuButtonAction,     path("/user/hand/left/input/menu/click") },
		{ RightAimPoseAction,   path("/user/hand/right/input/aim/pose") },
	};

	XrInteractionProfileSuggestedBinding suggested = { XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING };
	suggested.interactionProfile = path("/interaction_profiles/oculus/touch_controller");
	suggested.suggestedBindings = bindings;
	suggested.countSuggestedBindings = (uint32_t)(sizeof(bindings) / sizeof(bindings[0]));
	XR_CHECK(xrSuggestInteractionProfileBindings(Instance, &suggested), "xrSuggestInteractionProfileBindings(oculus/touch)");

	XrSessionActionSetsAttachInfo attachInfo = { XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO };
	attachInfo.countActionSets = 1;
	attachInfo.actionSets = &ActionSet;
	XR_CHECK(xrAttachSessionActionSets(Session, &attachInfo), "xrAttachSessionActionSets");

	XrActionSpaceCreateInfo aimSpaceInfo = { XR_TYPE_ACTION_SPACE_CREATE_INFO };
	aimSpaceInfo.action = RightAimPoseAction;
	aimSpaceInfo.poseInActionSpace.orientation = { 0.0f, 0.0f, 0.0f, 1.0f };
	aimSpaceInfo.poseInActionSpace.position = { 0.0f, 0.0f, 0.0f };
	XR_CHECK(xrCreateActionSpace(Session, &aimSpaceInfo, &RightAimSpace), "xrCreateActionSpace(right_aim_pose)");

	ActionsReady = true;
	LogMessage("OpenXR: Oculus Touch controller actions attached");
	return true;
}

void OpenXRSystem::PollEvents()
{
	if (Instance == XR_NULL_HANDLE)
		return;

	XrEventDataBuffer ev = { XR_TYPE_EVENT_DATA_BUFFER };
	while (xrPollEvent(Instance, &ev) == XR_SUCCESS)
	{
		if (ev.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED)
		{
			auto* sc = reinterpret_cast<XrEventDataSessionStateChanged*>(&ev);
			SessionState = sc->state;
			LogMessage("OpenXR: session state -> " + std::to_string((int)SessionState));
			if (SessionState == XR_SESSION_STATE_READY)
			{
				XrSessionBeginInfo beginInfo = { XR_TYPE_SESSION_BEGIN_INFO };
				beginInfo.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
				if (XR_SUCCEEDED(xrBeginSession(Session, &beginInfo)))
					SessionRunning = true;
			}
			else if (SessionState == XR_SESSION_STATE_STOPPING)
			{
				SessionRunning = false;
				xrEndSession(Session);
			}
			else if (SessionState == XR_SESSION_STATE_EXITING || SessionState == XR_SESSION_STATE_LOSS_PENDING)
			{
				SessionRunning = false;
				ExitRequested = true;
			}
		}
		ev = { XR_TYPE_EVENT_DATA_BUFFER };
	}
}

void OpenXRSystem::PollActions(Engine* engine)
{
	if (!ActionsReady || SessionState != XR_SESSION_STATE_FOCUSED)
		return;

	XrActiveActionSet activeSet = {};
	activeSet.actionSet = ActionSet;
	XrActionsSyncInfo syncInfo = { XR_TYPE_ACTIONS_SYNC_INFO };
	syncInfo.countActiveActionSets = 1;
	syncInfo.activeActionSets = &activeSet;
	if (XR_FAILED(xrSyncActions(Session, &syncInfo)))
		return;

	DisplayBackend* backend = DisplayBackend::Get();
	if (!backend)
		return;

	auto getVec2 = [&](XrAction act, float& x, float& y) {
		XrActionStateGetInfo gi = { XR_TYPE_ACTION_STATE_GET_INFO };
		gi.action = act;
		XrActionStateVector2f st = { XR_TYPE_ACTION_STATE_VECTOR2F };
		if (XR_SUCCEEDED(xrGetActionStateVector2f(Session, &gi, &st)) && st.isActive)
		{
			x = st.currentState.x;
			y = st.currentState.y;
		}
		else
		{
			x = y = 0.0f;
		}
	};
	auto getFloat = [&](XrAction act) -> float {
		XrActionStateGetInfo gi = { XR_TYPE_ACTION_STATE_GET_INFO };
		gi.action = act;
		XrActionStateFloat st = { XR_TYPE_ACTION_STATE_FLOAT };
		if (XR_SUCCEEDED(xrGetActionStateFloat(Session, &gi, &st)) && st.isActive)
			return st.currentState;
		return 0.0f;
	};
	auto getBool = [&](XrAction act) -> bool {
		XrActionStateGetInfo gi = { XR_TYPE_ACTION_STATE_GET_INFO };
		gi.action = act;
		XrActionStateBoolean st = { XR_TYPE_ACTION_STATE_BOOLEAN };
		if (XR_SUCCEEDED(xrGetActionStateBoolean(Session, &gi, &st)) && st.isActive)
			return st.currentState == XR_TRUE;
		return false;
	};

	float lx = 0, ly = 0, rx = 0, ry = 0;
	getVec2(MoveStickAction, lx, ly);
	getVec2(TurnStickAction, rx, ry);

	float lTrig = getFloat(LeftTriggerAction);
	float rTrig = getFloat(RightTriggerAction);
	float lGrip = getFloat(LeftGripAction);
	float rGrip = getFloat(RightGripAction);
	bool btnA = getBool(ButtonAAction);
	bool btnB = getBool(ButtonBAction);
	bool btnX = getBool(ButtonXAction);
	bool btnY = getBool(ButtonYAction);
	bool lClick = getBool(LeftThumbClickAction);
	bool rClick = getBool(RightThumbClickAction);
	bool menuBtn = getBool(MenuButtonAction);

	// GamepadAxis expects right/down positive; OpenXR thumbstick is right/up positive
	backend->SimulateGamepadAxis(GamepadAxis::LeftX, lx);
	backend->SimulateGamepadAxis(GamepadAxis::LeftY, -ly);
	backend->SimulateGamepadAxis(GamepadAxis::RightX, rx);
	backend->SimulateGamepadAxis(GamepadAxis::RightY, -ry);
	backend->SimulateGamepadAxis(GamepadAxis::LeftTrigger, lTrig);
	backend->SimulateGamepadAxis(GamepadAxis::RightTrigger, rTrig);

	backend->SimulateGamepadButton(GamepadButton::LeftShoulder, lGrip > 0.5f);
	backend->SimulateGamepadButton(GamepadButton::RightShoulder, rGrip > 0.5f);
	backend->SimulateGamepadButton(GamepadButton::A, btnA);
	backend->SimulateGamepadButton(GamepadButton::B, btnB);
	backend->SimulateGamepadButton(GamepadButton::X, btnX);
	backend->SimulateGamepadButton(GamepadButton::Y, btnY);
	backend->SimulateGamepadButton(GamepadButton::LeftStick, lClick);
	backend->SimulateGamepadButton(GamepadButton::RightStick, rClick);
	backend->SimulateGamepadButton(GamepadButton::Start, menuBtn);

	if (RightAimSpace != XR_NULL_HANDLE && FrameState.predictedDisplayTime > 0)
	{
		XrSpaceLocation loc = { XR_TYPE_SPACE_LOCATION };
		if (XR_SUCCEEDED(xrLocateSpace(RightAimSpace, LocalSpace, FrameState.predictedDisplayTime, &loc)) &&
			(loc.locationFlags & (XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_POSITION_VALID_BIT)) ==
			(XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_POSITION_VALID_BIT))
		{
			RightAimPose = loc.pose;
			RightAimValid = true;
		}
		else
		{
			RightAimValid = false;
		}
	}

	// Direct Touch controller -> Engine input (zero SDL virtual joystick dependency,
	// works immediately with stock Deus Ex User.ini in both UI menus and gameplay)
	if (engine)
	{
		const bool uiOpen = engine->dxRootWindow && engine->dxRootWindow->IsKeyboardGrabbed();
		const Point zeroPos(0.0, 0.0);

		auto sendKey = [&](EInputKey key, bool down, bool& prev) {
			if (down && !prev) engine->OnWindowKeyDown(key);
			else if (!down && prev) engine->OnWindowKeyUp(key);
			prev = down;
		};
		auto sendMouse = [&](EInputKey key, bool down, bool& prev) {
			if (down && !prev) engine->OnWindowMouseDown(zeroPos, key);
			else if (!down && prev) engine->OnWindowMouseUp(zeroPos, key);
			prev = down;
		};

		// Release held movement keys if we just opened a menu
		if (uiOpen && !PrevUiOpen)
		{
			sendKey(IK_W, false, PrevMoveFwd);
			sendKey(IK_S, false, PrevMoveBack);
			sendKey(IK_A, false, PrevMoveLeft);
			sendKey(IK_D, false, PrevMoveRight);
			CursorRemX = CursorRemY = SmoothTurnRem = 0.0f;
		}
		PrevUiOpen = uiOpen;

		// Left Menu button always acts as Escape (skip intro / toggle Main Menu)
		sendKey(IK_Escape, menuBtn, PrevMenuDown);

		bool rTrigDown = rTrig > 0.5f;
		bool lTrigDown = lTrig > 0.5f;
		bool lGripDown = lGrip > 0.5f;
		bool rGripDown = rGrip > 0.5f;

		if (uiOpen)
		{
			InGameplay = false;

			// 6DoF Right-Hand Laser Pointer onto the world-locked Menu Quad
			bool laserHit = false;
			if (RightAimValid && MenuPoseCaptured && engine->dxRootWindow)
			{
				const auto& aq = RightAimPose.orientation;
				vec3 rayDir(
					-2.0f * (aq.x * aq.z + aq.w * aq.y),
					-2.0f * (aq.y * aq.z - aq.w * aq.x),
					-(1.0f - 2.0f * (aq.x * aq.x + aq.y * aq.y)));
				vec3 rayOrig(RightAimPose.position.x, RightAimPose.position.y, RightAimPose.position.z);
				vec3 quadCenter(MenuQuadPose.position.x, MenuQuadPose.position.y, MenuQuadPose.position.z);
				float cy = std::cos(MenuQuadYaw), sy = std::sin(MenuQuadYaw);
				vec3 qRight(cy, 0.0f, -sy);
				vec3 qUp(0.0f, 1.0f, 0.0f);
				vec3 qNormal(sy, 0.0f, cy);

				float denom = dot(rayDir, qNormal);
				if (denom < -1e-4f)
				{
					float t = dot(quadCenter - rayOrig, qNormal) / denom;
					if (t > 0.05f && t < 10.0f)
					{
						vec3 rel = (rayOrig + rayDir * t) - quadCenter;
						float u = dot(rel, qRight) / std::max(MenuQuadW, 0.1f) + 0.5f;
						float v = 0.5f - dot(rel, qUp) / std::max(MenuQuadH, 0.1f);
						if (u >= 0.0f && u <= 1.0f && v >= 0.0f && v <= 1.0f)
						{
							engine->dxRootWindow->SetRootCursorPos(
								u * engine->dxRootWindow->Width(),
								v * engine->dxRootWindow->Height());
							laserHit = true;
						}
					}
				}
			}

			// Thumbstick cursor fallback when not pointing at the quad (or if user pushes stick)
			float cx = (std::abs(rx) + std::abs(ry) > std::abs(lx) + std::abs(ly)) ? rx : lx;
			float cy = (std::abs(rx) + std::abs(ry) > std::abs(lx) + std::abs(ly)) ? -ry : -ly;
			float mag = std::sqrt(cx * cx + cy * cy);
			if (!laserHit && mag > 0.15f)
			{
				float scaled = (mag - 0.15f) / 0.85f;
				scaled = scaled * scaled; // fine control near center
				float speed = 14.0f;      // pixels per frame (~1000 px/s at 72Hz)
				CursorRemX += (cx / mag) * scaled * speed;
				CursorRemY += (cy / mag) * scaled * speed;
				int dx = (int)CursorRemX;
				int dy = (int)CursorRemY;
				CursorRemX -= dx;
				CursorRemY -= dy;
				if (dx != 0 || dy != 0)
					engine->OnWindowRawMouseMove(dx, dy);
			}
			else
			{
				CursorRemX = CursorRemY = 0.0f;
			}

			// A or Right Trigger -> Left Click; X or Left Trigger -> Right Click
			sendMouse(IK_LeftMouse, btnA || rTrigDown, PrevADown);
			sendMouse(IK_RightMouse, btnX || lTrigDown, PrevXDown);
			// B or Y -> Escape (back out of menus)
			sendKey(IK_Escape, btnB || btnY, PrevBDown);
			// Grips -> scroll up/down
			if (lGripDown && !PrevLGripDown) engine->OnWindowMouseWheel(zeroPos, IK_MouseWheelUp);
			if (rGripDown && !PrevRGripDown) engine->OnWindowMouseWheel(zeroPos, IK_MouseWheelDown);
			// Right Stick Click (R3) -> recenter the world-locked menu panel in front of you
			if (rClick && !PrevRClickDown) MenuPoseCaptured = false;

			PrevLGripDown = lGripDown;
			PrevRGripDown = rGripDown;
			PrevRightTriggerDown = rTrigDown;
			PrevLeftTriggerDown = lTrigDown;
			PrevYDown = btnY;
			PrevLClickDown = lClick;
			PrevRClickDown = rClick;
		}
		else
		{
			UPlayerPawn* player = engine->viewport ? engine->viewport->Actor() : nullptr;
			bool camNearPlayer = player && !player->ViewTarget() &&
				length(engine->CameraLocation - player->Location()) < 140.0f;

			if (camNearPlayer)
			{
				if (!InGameplay || !BodyYawInitialized)
				{
					VrBodyYawUE = player->ViewRotation().Yaw;
					BodyYawInitialized = true;
				}
				InGameplay = true;
			}
			else
			{
				InGameplay = false;
				BodyYawInitialized = false;
			}

			// Right Stick Click (R3) toggles Snap Turn (30 deg) <-> Smooth Turn
			if (rClick && !PrevRClickDown)
			{
				SnapTurnEnabled = !SnapTurnEnabled;
				LogMessage(std::string("OpenXR: turning mode -> ") + (SnapTurnEnabled ? "Snap (30 deg)" : "Smooth"));
			}
			PrevRClickDown = rClick;

			if (player && InGameplay)
			{
				if (SnapTurnEnabled)
				{
					if (!SnapTurnLatched && std::abs(rx) > 0.65f)
					{
						// 30 degrees in UE1 rotator units (65536 / 12 = 5461)
						VrBodyYawUE += (rx > 0.0f ? 5461 : -5461);
						SnapTurnLatched = true;
					}
					else if (SnapTurnLatched && std::abs(rx) < 0.30f)
					{
						SnapTurnLatched = false;
					}
				}
				else
				{
					if (std::abs(rx) > 0.18f)
					{
						float s = (std::abs(rx) - 0.18f) / 0.82f;
						float sign = rx >= 0.0f ? 1.0f : -1.0f;
						SmoothTurnRem += sign * s * s * 355.0f;
						int dyaw = (int)SmoothTurnRem;
						SmoothTurnRem -= dyaw;
						VrBodyYawUE += dyaw;
					}
					else
					{
						SmoothTurnRem = 0.0f;
					}
				}
			}

			// Compute HMD yaw in UE1 local space
			const auto& q = Views[0].pose.orientation;
			float fx_xr = -2.0f * (q.x * q.z + q.w * q.y);
			float fz_xr = -(1.0f - 2.0f * (q.x * q.x + q.y * q.y));
			float hmdYawRad = std::atan2(fx_xr, -fz_xr);

			// 6DoF Right-Hand Aiming: decouple weapon/frob aim from head gaze!
			float aimYawRad = 0.0f;
			if (player && InGameplay)
			{
				if (RightAimValid)
				{
					const auto& aq = RightAimPose.orientation;
					float afx_xr = -2.0f * (aq.x * aq.z + aq.w * aq.y);
					float afy_xr = -2.0f * (aq.y * aq.z - aq.w * aq.x);
					float afz_xr = -(1.0f - 2.0f * (aq.x * aq.x + aq.y * aq.y));
					// Map OpenXR -> UE1: X = -Z_xr, Y = X_xr, Z = Y_xr
					vec3 aimLocal(-afz_xr, afx_xr, afy_xr);
					aimYawRad = std::atan2(aimLocal.y, aimLocal.x);
					float horiz = std::sqrt(aimLocal.x * aimLocal.x + aimLocal.y * aimLocal.y);
					float aimPitchRad = std::atan2(aimLocal.z, std::max(horiz, 1e-6f));
					const float radToUE = 32768.0f / 3.14159265359f;
					player->ViewRotation().Yaw = VrBodyYawUE + (int)std::lround(aimYawRad * radToUE);
					player->ViewRotation().Pitch = clamp((int)std::lround(aimPitchRad * radToUE), -15000, 15000);
				}
				else
				{
					player->ViewRotation().Yaw = VrBodyYawUE;
				}
			}

			// Head-directed movement relative to player's current ViewRotation (which is VrBodyYawUE + aimYaw)
			float moveDeltaRad = hmdYawRad - aimYawRad;
			float ch = std::cos(moveDeltaRad), sh = std::sin(moveDeltaRad);
			float pawnFwd   = ly * ch - lx * sh;
			float pawnRight = ly * sh + lx * ch;

			sendKey(IK_W, pawnFwd > 0.25f, PrevMoveFwd);
			sendKey(IK_S, pawnFwd < -0.25f, PrevMoveBack);
			sendKey(IK_D, pawnRight > 0.25f, PrevMoveRight);
			sendKey(IK_A, pawnRight < -0.25f, PrevMoveLeft);

			// Right Stick Up/Down -> Prev / Next belt item
			bool beltUp = ry > 0.70f;
			bool beltDown = ry < -0.70f;
			if (beltUp && !PrevBeltUp) engine->OnWindowMouseWheel(zeroPos, IK_MouseWheelUp);
			if (beltDown && !PrevBeltDown) engine->OnWindowMouseWheel(zeroPos, IK_MouseWheelDown);
			PrevBeltUp = beltUp;
			PrevBeltDown = beltDown;

			// B -> Escape (skips intro / opens Main Menu)
			sendKey(IK_Escape, btnB, PrevBDown);
			// A -> Space (Jump / skip)
			sendKey(IK_Space, btnA, PrevADown);
			// X -> I (Inventory)
			sendKey(IK_I, btnX, PrevXDown);
			// Y -> G (Goals / Notes)
			sendKey(IK_G, btnY, PrevYDown);
			// Left Stick Click (L3) -> C (Crouch)
			sendKey(IK_C, lClick, PrevLClickDown);
			// Right Trigger -> Fire (Left Mouse), Left Trigger -> Use/Interact (Right Mouse)
			sendMouse(IK_LeftMouse, rTrigDown, PrevRightTriggerDown);
			sendMouse(IK_RightMouse, lTrigDown, PrevLeftTriggerDown);
			// Right Grip -> R (Reload), Left Grip -> F12 (Augmentation Light / Flashlight)
			sendKey(IK_R, rGripDown, PrevRGripDown);
			sendKey(IK_F12, lGripDown, PrevLGripDown);
		}
	}
}

bool OpenXRSystem::BeginFrame(Engine* engine)
{
	PollEvents();
	if (!SessionRunning || Session == XR_NULL_HANDLE)
		return false;

	if (engine && SessionState == XR_SESSION_STATE_FOCUSED)
		engine->GameWindowActive = true;

	FrameState = { XR_TYPE_FRAME_STATE };
	XrFrameWaitInfo waitInfo = { XR_TYPE_FRAME_WAIT_INFO };
	if (XR_FAILED(xrWaitFrame(Session, &waitInfo, &FrameState)))
		return false;

	XrFrameBeginInfo beginInfo = { XR_TYPE_FRAME_BEGIN_INFO };
	if (XR_FAILED(xrBeginFrame(Session, &beginInfo)))
		return false;
	FrameBegun = true;

	PollActions(engine);

	if (FrameState.shouldRender == XR_TRUE)
	{
		Views[0] = { XR_TYPE_VIEW };
		Views[1] = { XR_TYPE_VIEW };
		XrViewLocateInfo locateInfo = { XR_TYPE_VIEW_LOCATE_INFO };
		locateInfo.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
		locateInfo.displayTime = FrameState.predictedDisplayTime;
		locateInfo.space = LocalSpace;
		XrViewState viewState = { XR_TYPE_VIEW_STATE };
		uint32_t viewCount = 2;
		xrLocateViews(Session, &locateInfo, &viewState, 2, &viewCount, Views);
	}
	return true;
}

bool OpenXRSystem::AcquireEye(int eye, VkImage& outImage, VkFramebuffer& outFB, int& outW, int& outH)
{
	if (eye < 0 || eye > 1 || EyeSwapchains[eye].Handle == XR_NULL_HANDLE)
		return false;
	auto& sc = EyeSwapchains[eye];
	XrSwapchainImageAcquireInfo acq = { XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO };
	if (XR_FAILED(xrAcquireSwapchainImage(sc.Handle, &acq, &sc.AcquiredIndex)))
		return false;
	XrSwapchainImageWaitInfo waitInfo = { XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO };
	waitInfo.timeout = XR_INFINITE_DURATION;
	if (XR_FAILED(xrWaitSwapchainImage(sc.Handle, &waitInfo)))
		return false;
	sc.Acquired = true;
	outImage = sc.Images[sc.AcquiredIndex];
	outFB = sc.Framebuffers[sc.AcquiredIndex];
	outW = sc.Width;
	outH = sc.Height;
	return true;
}

void OpenXRSystem::ReleaseEye(int eye)
{
	if (eye < 0 || eye > 1 || !EyeSwapchains[eye].Acquired)
		return;
	XrSwapchainImageReleaseInfo rel = { XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO };
	xrReleaseSwapchainImage(EyeSwapchains[eye].Handle, &rel);
	EyeSwapchains[eye].Acquired = false;
}

bool OpenXRSystem::AcquireHud(VkImage& outImage, VkFramebuffer& outFB, int& outW, int& outH)
{
	if (HudSwapchain.Handle == XR_NULL_HANDLE)
		return false;
	auto& sc = HudSwapchain;
	XrSwapchainImageAcquireInfo acq = { XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO };
	if (XR_FAILED(xrAcquireSwapchainImage(sc.Handle, &acq, &sc.AcquiredIndex)))
		return false;
	XrSwapchainImageWaitInfo waitInfo = { XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO };
	waitInfo.timeout = XR_INFINITE_DURATION;
	if (XR_FAILED(xrWaitSwapchainImage(sc.Handle, &waitInfo)))
		return false;
	sc.Acquired = true;
	outImage = sc.Images[sc.AcquiredIndex];
	outFB = sc.Framebuffers[sc.AcquiredIndex];
	outW = sc.Width;
	outH = sc.Height;
	return true;
}

void OpenXRSystem::ReleaseHud()
{
	if (!HudSwapchain.Acquired)
		return;
	XrSwapchainImageReleaseInfo rel = { XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO };
	xrReleaseSwapchainImage(HudSwapchain.Handle, &rel);
	HudSwapchain.Acquired = false;
}

void OpenXRSystem::EndFrame(bool renderedEyes, bool renderedHud, bool hudOpaque, bool menuWorldLocked)
{
	if (!FrameBegun)
		return;

	const XrCompositionLayerBaseHeader* layers[2] = {};
	uint32_t layerCount = 0;

	XrCompositionLayerProjection projLayer = { XR_TYPE_COMPOSITION_LAYER_PROJECTION };
	XrCompositionLayerProjectionView projViews[2] = {};
	if (renderedEyes && FrameState.shouldRender == XR_TRUE)
	{
		for (int i = 0; i < 2; i++)
		{
			projViews[i] = { XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW };
			projViews[i].pose = Views[i].pose;
			projViews[i].fov = Views[i].fov;
			projViews[i].subImage.swapchain = EyeSwapchains[i].Handle;
			projViews[i].subImage.imageRect.offset = { 0, 0 };
			projViews[i].subImage.imageRect.extent = { EyeSwapchains[i].Width, EyeSwapchains[i].Height };
		}
		projLayer.space = LocalSpace;
		projLayer.viewCount = 2;
		projLayer.views = projViews;
		layers[layerCount++] = (const XrCompositionLayerBaseHeader*)&projLayer;
	}

	XrCompositionLayerQuad hudLayer = { XR_TYPE_COMPOSITION_LAYER_QUAD };
	if (renderedHud && FrameState.shouldRender == XR_TRUE)
	{
		hudLayer.layerFlags = hudOpaque
			? 0
			: (XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT | XR_COMPOSITION_LAYER_UNPREMULTIPLIED_ALPHA_BIT);
		hudLayer.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
		hudLayer.subImage.swapchain = HudSwapchain.Handle;
		hudLayer.subImage.imageRect.offset = { 0, 0 };
		hudLayer.subImage.imageRect.extent = { HudSwapchain.Width, HudSwapchain.Height };
		float hudW = 1.45f;
		float hudH = hudW * ((float)HudSwapchain.Height / (float)std::max(HudSwapchain.Width, 1));
		MenuQuadW = hudW;
		MenuQuadH = hudH;
		hudLayer.size = { hudW, hudH };

		if (menuWorldLocked)
		{
			if (!MenuPoseCaptured)
			{
				// Anchor menu 1.45m in front of the user's current yaw in LocalSpace
				const auto& q = Views[0].pose.orientation;
				float fx = -2.0f * (q.x * q.z + q.w * q.y);
				float fz = -(1.0f - 2.0f * (q.x * q.x + q.y * q.y));
				float len = std::sqrt(fx * fx + fz * fz);
				if (len < 1e-4f) { fx = 0.0f; fz = -1.0f; } else { fx /= len; fz /= len; }
				float yaw = std::atan2(-fx, -fz);
				MenuQuadYaw = yaw;
				MenuQuadPose.orientation = { 0.0f, std::sin(yaw * 0.5f), 0.0f, std::cos(yaw * 0.5f) };
				MenuQuadPose.position = {
					0.5f * (Views[0].pose.position.x + Views[1].pose.position.x) + fx * 1.45f,
					0.5f * (Views[0].pose.position.y + Views[1].pose.position.y) - 0.03f,
					0.5f * (Views[0].pose.position.z + Views[1].pose.position.z) + fz * 1.45f
				};
				MenuPoseCaptured = true;
			}
			hudLayer.space = LocalSpace;
			hudLayer.pose = MenuQuadPose;
		}
		else
		{
			MenuPoseCaptured = false;
			hudLayer.space = ViewSpace;
			hudLayer.pose.orientation = { 0.0f, 0.0f, 0.0f, 1.0f };
			hudLayer.pose.position = { 0.0f, -0.02f, -1.35f };
		}
		layers[layerCount++] = (const XrCompositionLayerBaseHeader*)&hudLayer;
	}
	else
	{
		MenuPoseCaptured = false;
	}

	XrFrameEndInfo endInfo = { XR_TYPE_FRAME_END_INFO };
	endInfo.displayTime = FrameState.predictedDisplayTime;
	endInfo.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
	endInfo.layerCount = layerCount;
	endInfo.layers = layers;
	xrEndFrame(Session, &endInfo);
	FrameBegun = false;
}

void OpenXRSystem::PoseToUE1Coords(const XrPosef& pose, int baseYawUE, vec3& outOffsetWorldUU, Coords& outCamToWorld, Rotator& outRot)
{
	// 1 meter = 52.5 Unreal units.
	// OpenXR: +X right, +Y up, -Z forward.
	// UE1:    +X forward, +Y right, +Z up.
	const float uuPerMeter = 52.5f;
	vec3 offsetLocal(-pose.position.z * uuPerMeter, pose.position.x * uuPerMeter, pose.position.y * uuPerMeter);

	const float qx = pose.orientation.x;
	const float qy = pose.orientation.y;
	const float qz = pose.orientation.z;
	const float qw = pose.orientation.w;

	// Rotate OpenXR local basis (+X right, +Y up, -Z forward) by orientation quaternion q
	vec3 r_xr(
		1.0f - 2.0f * (qy * qy + qz * qz),
		2.0f * (qx * qy + qw * qz),
		2.0f * (qx * qz - qw * qy));
	vec3 u_xr(
		2.0f * (qx * qy - qw * qz),
		1.0f - 2.0f * (qx * qx + qz * qz),
		2.0f * (qy * qz + qw * qx));
	vec3 f_xr(
		-2.0f * (qx * qz + qw * qy),
		-2.0f * (qy * qz - qw * qx),
		-(1.0f - 2.0f * (qx * qx + qy * qy)));

	// Map OpenXR (x,y,z) -> UE1 (-z, x, y)
	vec3 fLocal(-f_xr.z, f_xr.x, f_xr.y);
	vec3 rLocal(-r_xr.z, r_xr.x, r_xr.y);
	vec3 uLocal(-u_xr.z, u_xr.x, u_xr.y);

	// Rotate horizontally by player's base yaw (UE1 +Yaw turns +X toward +Y)
	float baseYawRad = baseYawUE * (3.14159265359f / 32768.0f);
	float cy = std::cos(baseYawRad), sy = std::sin(baseYawRad);
	auto rotYaw = [&](const vec3& v) -> vec3 {
		return vec3(v.x * cy - v.y * sy, v.x * sy + v.y * cy, v.z);
	};

	outOffsetWorldUU = rotYaw(offsetLocal);

	// Camera-to-world Coords: XAxis=Forward, YAxis=Right, ZAxis=Up
	outCamToWorld.Origin = vec3(0.0f);
	outCamToWorld.XAxis = normalize(rotYaw(fLocal));
	outCamToWorld.YAxis = normalize(rotYaw(rLocal));
	outCamToWorld.ZAxis = normalize(rotYaw(uLocal));

	// Also provide approximate Rotator for any UE1 code that inspects engine->CameraRotation
	const float radToUE = 32768.0f / 3.14159265359f;
	float yawRad = std::atan2(outCamToWorld.XAxis.y, outCamToWorld.XAxis.x);
	float horiz = std::sqrt(outCamToWorld.XAxis.x * outCamToWorld.XAxis.x + outCamToWorld.XAxis.y * outCamToWorld.XAxis.y);
	float pitchRad = std::atan2(outCamToWorld.XAxis.z, std::max(horiz, 1e-6f));
	outRot.Yaw = (int)std::lround(yawRad * radToUE);
	outRot.Pitch = (int)std::lround(pitchRad * radToUE);
	outRot.Roll = 0;
}

void OpenXRSystem::Shutdown()
{
	if (CachedVkDevice != VK_NULL_HANDLE)
		vkDeviceWaitIdle(CachedVkDevice);

	DestroySwapchain(CachedVkDevice, EyeSwapchains[0]);
	DestroySwapchain(CachedVkDevice, EyeSwapchains[1]);
	DestroySwapchain(CachedVkDevice, HudSwapchain);

	if (RightAimSpace != XR_NULL_HANDLE) { xrDestroySpace(RightAimSpace); RightAimSpace = XR_NULL_HANDLE; }
	if (ActionSet != XR_NULL_HANDLE) { xrDestroyActionSet(ActionSet); ActionSet = XR_NULL_HANDLE; }
	if (LocalSpace != XR_NULL_HANDLE) { xrDestroySpace(LocalSpace); LocalSpace = XR_NULL_HANDLE; }
	if (ViewSpace != XR_NULL_HANDLE) { xrDestroySpace(ViewSpace); ViewSpace = XR_NULL_HANDLE; }
	if (Session != XR_NULL_HANDLE) { xrDestroySession(Session); Session = XR_NULL_HANDLE; }
	if (Instance != XR_NULL_HANDLE) { xrDestroyInstance(Instance); Instance = XR_NULL_HANDLE; }

	VulkanInstance::CreateInstanceHook = nullptr;
	VulkanDevice::CreateDeviceHook = nullptr;
	SessionRunning = false;
	FrameBegun = false;
	ActionsReady = false;
	CachedVkDevice = VK_NULL_HANDLE;
}

#endif // DXE_OPENXR
