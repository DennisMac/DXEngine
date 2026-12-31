#ifdef DXE_OPENXR

#include "OpenXRSystem.h"
#include "Collision/TopLevel/CollisionHit.h"
#include "Engine.h"
#include "Package/PackageManager.h"
#include "Packages/DeusEx/UDeusExPlayer.h"
#include "Packages/Engine/Actors/Inventory/UInventory.h"
#include "Packages/Engine/Actors/Pawn/UPlayerPawn.h"
#include "Packages/Engine/Resources/Level/ULevel.h"
#include "Packages/Engine/Resources/UFont.h"
#include "Packages/Engine/UCanvas.h"
#include "Packages/Engine/UViewport.h"
#include "Packages/Extension/Windows/TabGroup/URootWindow.h"
#include "Precomp.h"
#include "Render/RenderSubsystem.h"
#include "RenderDevice/Vulkan/VulkanRenderDevice.h"
#include "Utils/Logger.h"
#include "VM/ScriptCall.h"
#include <SDL3/SDL_system.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <dxwidgets/window/window.h>
#include <fstream>
#include <sstream>

#define XR_CHECK(call, msg)                                                    \
  do {                                                                         \
    XrResult _res = (call);                                                    \
    if (XR_FAILED(_res)) {                                                     \
      LogMessage(std::string("OpenXR ERROR: ") + (msg) +                       \
                 " (XrResult=" + std::to_string((int)_res) + ")");             \
      return false;                                                            \
    }                                                                          \
  } while (0)

OpenXRSystem &OpenXRSystem::Get() {
  static OpenXRSystem instance;
  return instance;
}

bool OpenXRSystem::InitLoaderAndInstance() {
  if (Instance != XR_NULL_HANDLE)
    return true;

  JNIEnv *env = (JNIEnv *)SDL_GetAndroidJNIEnv();
  jobject activity = (jobject)SDL_GetAndroidActivity();
  if (!env || !activity) {
    LogMessage("OpenXR ERROR: SDL_GetAndroidJNIEnv / SDL_GetAndroidActivity "
               "returned null");
    return false;
  }
  JavaVM *vm = nullptr;
  env->GetJavaVM(&vm);
  if (!vm) {
    LogMessage("OpenXR ERROR: GetJavaVM failed");
    return false;
  }

  PFN_xrInitializeLoaderKHR pfnInitLoader = nullptr;
  XR_CHECK(xrGetInstanceProcAddr(XR_NULL_HANDLE, "xrInitializeLoaderKHR",
                                 (PFN_xrVoidFunction *)&pfnInitLoader),
           "xrGetInstanceProcAddr(xrInitializeLoaderKHR)");

  XrLoaderInitInfoAndroidKHR loaderInit = {
      XR_TYPE_LOADER_INIT_INFO_ANDROID_KHR};
  loaderInit.applicationVM = vm;
  loaderInit.applicationContext = activity;
  XR_CHECK(pfnInitLoader((const XrLoaderInitInfoBaseHeaderKHR *)&loaderInit),
           "xrInitializeLoaderKHR");

  const char *extensions[] = {
      XR_KHR_ANDROID_CREATE_INSTANCE_EXTENSION_NAME,
      XR_KHR_VULKAN_ENABLE2_EXTENSION_NAME,
  };

  XrInstanceCreateInfoAndroidKHR androidCreateInfo = {
      XR_TYPE_INSTANCE_CREATE_INFO_ANDROID_KHR};
  androidCreateInfo.applicationVM = vm;
  androidCreateInfo.applicationActivity = activity;

  XrInstanceCreateInfo createInfo = {XR_TYPE_INSTANCE_CREATE_INFO};
  createInfo.next = &androidCreateInfo;
  std::strncpy(createInfo.applicationInfo.applicationName, "Deus Ex VR",
               XR_MAX_APPLICATION_NAME_SIZE - 1);
  createInfo.applicationInfo.applicationVersion = 1;
  std::strncpy(createInfo.applicationInfo.engineName, "DXEngine",
               XR_MAX_ENGINE_NAME_SIZE - 1);
  createInfo.applicationInfo.engineVersion = 1;
  createInfo.applicationInfo.apiVersion = XR_API_VERSION_1_0;
  createInfo.enabledExtensionCount =
      (uint32_t)(sizeof(extensions) / sizeof(extensions[0]));
  createInfo.enabledExtensionNames = extensions;

  XR_CHECK(xrCreateInstance(&createInfo, &Instance), "xrCreateInstance");

  XrInstanceProperties instProps = {XR_TYPE_INSTANCE_PROPERTIES};
  if (XR_SUCCEEDED(xrGetInstanceProperties(Instance, &instProps))) {
    LogMessage(std::string("OpenXR runtime: ") + instProps.runtimeName);
  }

  XrSystemGetInfo systemInfo = {XR_TYPE_SYSTEM_GET_INFO};
  systemInfo.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
  XR_CHECK(xrGetSystem(Instance, &systemInfo, &SystemId), "xrGetSystem");

  XrSystemProperties sysProps = {XR_TYPE_SYSTEM_PROPERTIES};
  if (XR_SUCCEEDED(xrGetSystemProperties(Instance, SystemId, &sysProps))) {
    LogMessage(
        std::string("OpenXR system: ") + sysProps.systemName +
        " (max swapchain " +
        std::to_string(sysProps.graphicsProperties.maxSwapchainImageWidth) +
        "x" +
        std::to_string(sysProps.graphicsProperties.maxSwapchainImageHeight) +
        ")");
  }

  XR_CHECK(xrGetInstanceProcAddr(
               Instance, "xrGetVulkanGraphicsRequirements2KHR",
               (PFN_xrVoidFunction *)&pfnGetVulkanGraphicsRequirements2KHR),
           "pfnGetVulkanGraphicsRequirements2KHR");
  XR_CHECK(
      xrGetInstanceProcAddr(Instance, "xrCreateVulkanInstanceKHR",
                            (PFN_xrVoidFunction *)&pfnCreateVulkanInstanceKHR),
      "pfnCreateVulkanInstanceKHR");
  XR_CHECK(xrGetInstanceProcAddr(
               Instance, "xrGetVulkanGraphicsDevice2KHR",
               (PFN_xrVoidFunction *)&pfnGetVulkanGraphicsDevice2KHR),
           "pfnGetVulkanGraphicsDevice2KHR");
  XR_CHECK(
      xrGetInstanceProcAddr(Instance, "xrCreateVulkanDeviceKHR",
                            (PFN_xrVoidFunction *)&pfnCreateVulkanDeviceKHR),
      "pfnCreateVulkanDeviceKHR");

  XrGraphicsRequirementsVulkan2KHR reqs = {
      XR_TYPE_GRAPHICS_REQUIREMENTS_VULKAN2_KHR};
  XR_CHECK(pfnGetVulkanGraphicsRequirements2KHR(Instance, SystemId, &reqs),
           "xrGetVulkanGraphicsRequirements2KHR");

  // Install DXGPU Vulkan creation hooks so OpenXR creates both VkInstance and
  // VkDevice
  VulkanInstance::CreateInstanceHook =
      [this](const VkInstanceCreateInfo *vkCreateInfo,
             VkInstance *outInstance) -> VkResult {
    XrVulkanInstanceCreateInfoKHR xrVkInfo = {
        XR_TYPE_VULKAN_INSTANCE_CREATE_INFO_KHR};
    xrVkInfo.systemId = SystemId;
    xrVkInfo.createFlags = 0;
    xrVkInfo.pfnGetInstanceProcAddr = vkGetInstanceProcAddr;
    xrVkInfo.vulkanCreateInfo = vkCreateInfo;
    xrVkInfo.vulkanAllocator = nullptr;
    VkResult vkRes = VK_ERROR_INITIALIZATION_FAILED;
    XrResult xrRes =
        pfnCreateVulkanInstanceKHR(Instance, &xrVkInfo, outInstance, &vkRes);
    if (XR_FAILED(xrRes)) {
      LogMessage("OpenXR ERROR: xrCreateVulkanInstanceKHR failed (" +
                 std::to_string((int)xrRes) + ")");
      return vkRes != VK_SUCCESS ? vkRes : VK_ERROR_INITIALIZATION_FAILED;
    }
    return vkRes;
  };

  VulkanDevice::CreateDeviceHook =
      [this](VkInstance vkInst, VkPhysicalDevice physDev,
             const VkDeviceCreateInfo *vkCreateInfo,
             VkDevice *outDevice) -> VkResult {
    XrVulkanGraphicsDeviceGetInfoKHR getInfo = {
        XR_TYPE_VULKAN_GRAPHICS_DEVICE_GET_INFO_KHR};
    getInfo.systemId = SystemId;
    getInfo.vulkanInstance = vkInst;
    VkPhysicalDevice xrPhysDev = VK_NULL_HANDLE;
    XrResult xrGet =
        pfnGetVulkanGraphicsDevice2KHR(Instance, &getInfo, &xrPhysDev);
    if (XR_SUCCEEDED(xrGet) && xrPhysDev != VK_NULL_HANDLE)
      physDev = xrPhysDev;

    XrVulkanDeviceCreateInfoKHR xrDevInfo = {
        XR_TYPE_VULKAN_DEVICE_CREATE_INFO_KHR};
    xrDevInfo.systemId = SystemId;
    xrDevInfo.createFlags = 0;
    xrDevInfo.pfnGetInstanceProcAddr = vkGetInstanceProcAddr;
    xrDevInfo.vulkanPhysicalDevice = physDev;
    xrDevInfo.vulkanCreateInfo = vkCreateInfo;
    xrDevInfo.vulkanAllocator = nullptr;
    VkResult vkRes = VK_ERROR_INITIALIZATION_FAILED;
    XrResult xrRes =
        pfnCreateVulkanDeviceKHR(Instance, &xrDevInfo, outDevice, &vkRes);
    if (XR_FAILED(xrRes)) {
      LogMessage("OpenXR ERROR: xrCreateVulkanDeviceKHR failed (" +
                 std::to_string((int)xrRes) + ")");
      return vkRes != VK_SUCCESS ? vkRes : VK_ERROR_INITIALIZATION_FAILED;
    }
    return vkRes;
  };

  LogMessage("OpenXR: loader, instance, and Vulkan hooks ready");
  return true;
}

bool OpenXRSystem::InitSession(VulkanRenderDevice *renderer) {
  if (Instance == XR_NULL_HANDLE || !renderer || !renderer->Device)
    return false;

  CachedVkDevice = renderer->Device->device;

  XrGraphicsBindingVulkan2KHR binding = {XR_TYPE_GRAPHICS_BINDING_VULKAN2_KHR};
  binding.instance = renderer->Device->Instance->Instance;
  binding.physicalDevice = renderer->Device->PhysicalDevice.Device;
  binding.device = renderer->Device->device;
  binding.queueFamilyIndex = (uint32_t)renderer->Device->GraphicsFamily;
  binding.queueIndex = 0;

  XrSessionCreateInfo sessionInfo = {XR_TYPE_SESSION_CREATE_INFO};
  sessionInfo.next = &binding;
  sessionInfo.systemId = SystemId;
  XR_CHECK(xrCreateSession(Instance, &sessionInfo, &Session),
           "xrCreateSession");

  // Reference spaces: LOCAL for 6DoF head tracking, VIEW for head-locked HUD
  // quad
  XrReferenceSpaceCreateInfo spaceInfo = {XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
  spaceInfo.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
  spaceInfo.poseInReferenceSpace.orientation = {0, 0, 0, 1};
  spaceInfo.poseInReferenceSpace.position = {0, 0, 0};
  XR_CHECK(xrCreateReferenceSpace(Session, &spaceInfo, &LocalSpace),
           "xrCreateReferenceSpace(LOCAL)");

  spaceInfo.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
  XR_CHECK(xrCreateReferenceSpace(Session, &spaceInfo, &ViewSpace),
           "xrCreateReferenceSpace(VIEW)");

  // Query stereo view configuration
  uint32_t viewCount = 0;
  XR_CHECK(xrEnumerateViewConfigurationViews(
               Instance, SystemId, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 0,
               &viewCount, nullptr),
           "xrEnumerateViewConfigurationViews(count)");
  if (viewCount < 2) {
    LogMessage("OpenXR ERROR: stereo viewCount < 2");
    return false;
  }
  ViewConfigs[0] = {XR_TYPE_VIEW_CONFIGURATION_VIEW};
  ViewConfigs[1] = {XR_TYPE_VIEW_CONFIGURATION_VIEW};
  uint32_t outCount = 2;
  XR_CHECK(xrEnumerateViewConfigurationViews(
               Instance, SystemId, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 2,
               &outCount, ViewConfigs),
           "xrEnumerateViewConfigurationViews");

  // Prefer R8G8B8A8_SRGB on Meta Quest so the OpenXR compositor applies
  // accurate color/gamma without washing out dark scenes.
  uint32_t formatCount = 0;
  XR_CHECK(xrEnumerateSwapchainFormats(Session, 0, &formatCount, nullptr),
           "xrEnumerateSwapchainFormats(count)");
  std::vector<int64_t> formats(formatCount);
  XR_CHECK(xrEnumerateSwapchainFormats(Session, formatCount, &formatCount,
                                       formats.data()),
           "xrEnumerateSwapchainFormats");

  SwapchainFormat = (VkFormat)formats[0];
  for (int64_t fmt : formats) {
    if (fmt == VK_FORMAT_R8G8B8A8_SRGB) {
      SwapchainFormat = VK_FORMAT_R8G8B8A8_SRGB;
      break;
    }
  }

  // Create Present render pass & pipelines targeting SwapchainFormat
  renderer->RenderPasses->CreatePresentRenderPass(SwapchainFormat);
  renderer->RenderPasses->CreatePresentPipeline();
  VkRenderPass presentRP =
      renderer->RenderPasses->Present.RenderPass->renderPass;

  // Quest 3 Adreno 740 handles 90% of recommended eye size (~1856x1984) cleanly
  int eyeW = std::max(
      640, (int)(ViewConfigs[0].recommendedImageRectWidth * 0.90f) & ~7);
  int eyeH = std::max(
      640, (int)(ViewConfigs[0].recommendedImageRectHeight * 0.90f) & ~7);
  LogMessage("OpenXR: eye swapchains " + std::to_string(eyeW) + "x" +
             std::to_string(eyeH) + " (recommended " +
             std::to_string(ViewConfigs[0].recommendedImageRectWidth) + "x" +
             std::to_string(ViewConfigs[0].recommendedImageRectHeight) +
             "), format=" + std::to_string((int)SwapchainFormat));

  for (int i = 0; i < 2; i++) {
    if (!CreateSwapchain(renderer, EyeSwapchains[i], eyeW, eyeH,
                         SwapchainFormat, presentRP))
      return false;
  }

  // Crisp exact-4:3 HUD swapchain (up to 1440x1080 -> 720x540 virtual at 2x
  // scale), always strictly preserving 4:3 even if eyeW < 1440 so the right
  // edge never crops!
  int hudW = std::min(1440, eyeW) & ~7;
  int hudH = std::min(1080, (hudW * 3) / 4) & ~7;
  hudW = std::min(hudW, (hudH * 4) / 3) & ~7;
  if (!CreateSwapchain(renderer, HudSwapchain, hudW, hudH, SwapchainFormat,
                       presentRP))
    return false;

  CreateActions();

  LogMessage("OpenXR: session, swapchains, and actions initialized");
  return true;
}

bool OpenXRSystem::CreateSwapchain(VulkanRenderDevice *renderer,
                                   OpenXRSwapchain &sc, int width, int height,
                                   VkFormat format, VkRenderPass renderPass) {
  sc.Width = width;
  sc.Height = height;
  sc.Format = format;

  XrSwapchainCreateInfo scInfo = {XR_TYPE_SWAPCHAIN_CREATE_INFO};
  scInfo.usageFlags =
      XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
  scInfo.format = (int64_t)format;
  scInfo.sampleCount = 1;
  scInfo.width = (uint32_t)width;
  scInfo.height = (uint32_t)height;
  scInfo.faceCount = 1;
  scInfo.arraySize = 1;
  scInfo.mipCount = 1;
  XR_CHECK(xrCreateSwapchain(Session, &scInfo, &sc.Handle),
           "xrCreateSwapchain");

  uint32_t imgCount = 0;
  XR_CHECK(xrEnumerateSwapchainImages(sc.Handle, 0, &imgCount, nullptr),
           "xrEnumerateSwapchainImages(count)");
  std::vector<XrSwapchainImageVulkan2KHR> xrImages(
      imgCount, {XR_TYPE_SWAPCHAIN_IMAGE_VULKAN2_KHR});
  XR_CHECK(
      xrEnumerateSwapchainImages(sc.Handle, imgCount, &imgCount,
                                 (XrSwapchainImageBaseHeader *)xrImages.data()),
      "xrEnumerateSwapchainImages");

  VkDevice dev = renderer->Device->device;
  sc.Images.resize(imgCount);
  sc.ImageViews.resize(imgCount);
  sc.Framebuffers.resize(imgCount);

  for (uint32_t i = 0; i < imgCount; i++) {
    sc.Images[i] = xrImages[i].image;

    VkImageViewCreateInfo viewInfo = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    viewInfo.image = sc.Images[i];
    viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
    viewInfo.format = format;
    viewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    viewInfo.subresourceRange.baseMipLevel = 0;
    viewInfo.subresourceRange.levelCount = 1;
    viewInfo.subresourceRange.baseArrayLayer = 0;
    viewInfo.subresourceRange.layerCount = 1;
    if (vkCreateImageView(dev, &viewInfo, nullptr, &sc.ImageViews[i]) !=
        VK_SUCCESS) {
      LogMessage("OpenXR ERROR: vkCreateImageView failed for swapchain image");
      return false;
    }

    VkFramebufferCreateInfo fbInfo = {
        VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
    fbInfo.renderPass = renderPass;
    fbInfo.attachmentCount = 1;
    fbInfo.pAttachments = &sc.ImageViews[i];
    fbInfo.width = (uint32_t)width;
    fbInfo.height = (uint32_t)height;
    fbInfo.layers = 1;
    if (vkCreateFramebuffer(dev, &fbInfo, nullptr, &sc.Framebuffers[i]) !=
        VK_SUCCESS) {
      LogMessage(
          "OpenXR ERROR: vkCreateFramebuffer failed for swapchain image");
      return false;
    }
  }
  return true;
}

void OpenXRSystem::DestroySwapchain(VkDevice device, OpenXRSwapchain &sc) {
  if (device != VK_NULL_HANDLE) {
    for (VkFramebuffer fb : sc.Framebuffers)
      if (fb != VK_NULL_HANDLE)
        vkDestroyFramebuffer(device, fb, nullptr);
    for (VkImageView iv : sc.ImageViews)
      if (iv != VK_NULL_HANDLE)
        vkDestroyImageView(device, iv, nullptr);
  }
  sc.Framebuffers.clear();
  sc.ImageViews.clear();
  sc.Images.clear();
  if (sc.Handle != XR_NULL_HANDLE) {
    xrDestroySwapchain(sc.Handle);
    sc.Handle = XR_NULL_HANDLE;
  }
}

bool OpenXRSystem::CreateActions() {
  XrActionSetCreateInfo setInfo = {XR_TYPE_ACTION_SET_CREATE_INFO};
  std::strcpy(setInfo.actionSetName, "gameplay");
  std::strcpy(setInfo.localizedActionSetName, "Gameplay");
  setInfo.priority = 0;
  XR_CHECK(xrCreateActionSet(Instance, &setInfo, &ActionSet),
           "xrCreateActionSet");

  auto makeAction = [&](const char *name, XrActionType type,
                        XrAction &out) -> bool {
    XrActionCreateInfo info = {XR_TYPE_ACTION_CREATE_INFO};
    std::strncpy(info.actionName, name, XR_MAX_ACTION_NAME_SIZE - 1);
    std::strncpy(info.localizedActionName, name,
                 XR_MAX_LOCALIZED_ACTION_NAME_SIZE - 1);
    info.actionType = type;
    return XR_SUCCEEDED(xrCreateAction(ActionSet, &info, &out));
  };

  if (!makeAction("move_stick", XR_ACTION_TYPE_VECTOR2F_INPUT,
                  MoveStickAction) ||
      !makeAction("turn_stick", XR_ACTION_TYPE_VECTOR2F_INPUT,
                  TurnStickAction) ||
      !makeAction("left_trigger", XR_ACTION_TYPE_FLOAT_INPUT,
                  LeftTriggerAction) ||
      !makeAction("right_trigger", XR_ACTION_TYPE_FLOAT_INPUT,
                  RightTriggerAction) ||
      !makeAction("left_grip", XR_ACTION_TYPE_FLOAT_INPUT, LeftGripAction) ||
      !makeAction("right_grip", XR_ACTION_TYPE_FLOAT_INPUT, RightGripAction) ||
      !makeAction("btn_a", XR_ACTION_TYPE_BOOLEAN_INPUT, ButtonAAction) ||
      !makeAction("btn_b", XR_ACTION_TYPE_BOOLEAN_INPUT, ButtonBAction) ||
      !makeAction("btn_x", XR_ACTION_TYPE_BOOLEAN_INPUT, ButtonXAction) ||
      !makeAction("btn_y", XR_ACTION_TYPE_BOOLEAN_INPUT, ButtonYAction) ||
      !makeAction("left_thumb_click", XR_ACTION_TYPE_BOOLEAN_INPUT,
                  LeftThumbClickAction) ||
      !makeAction("right_thumb_click", XR_ACTION_TYPE_BOOLEAN_INPUT,
                  RightThumbClickAction) ||
      !makeAction("menu_btn", XR_ACTION_TYPE_BOOLEAN_INPUT, MenuButtonAction) ||
      !makeAction("left_aim_pose", XR_ACTION_TYPE_POSE_INPUT,
                  LeftAimPoseAction) ||
      !makeAction("right_aim_pose", XR_ACTION_TYPE_POSE_INPUT,
                  RightAimPoseAction) ||
      !makeAction("left_haptic", XR_ACTION_TYPE_VIBRATION_OUTPUT,
                  LeftHapticAction) ||
      !makeAction("right_haptic", XR_ACTION_TYPE_VIBRATION_OUTPUT,
                  RightHapticAction)) {
    LogMessage("OpenXR WARNING: failed to create one or more actions");
    return false;
  }

  auto path = [&](const char *s) -> XrPath {
    XrPath p = XR_NULL_PATH;
    xrStringToPath(Instance, s, &p);
    return p;
  };

  XrActionSuggestedBinding bindings[] = {
      {MoveStickAction, path("/user/hand/left/input/thumbstick")},
      {TurnStickAction, path("/user/hand/right/input/thumbstick")},
      {LeftTriggerAction, path("/user/hand/left/input/trigger/value")},
      {RightTriggerAction, path("/user/hand/right/input/trigger/value")},
      {LeftGripAction, path("/user/hand/left/input/squeeze/value")},
      {RightGripAction, path("/user/hand/right/input/squeeze/value")},
      {ButtonAAction, path("/user/hand/right/input/a/click")},
      {ButtonBAction, path("/user/hand/right/input/b/click")},
      {ButtonXAction, path("/user/hand/left/input/x/click")},
      {ButtonYAction, path("/user/hand/left/input/y/click")},
      {LeftThumbClickAction, path("/user/hand/left/input/thumbstick/click")},
      {RightThumbClickAction, path("/user/hand/right/input/thumbstick/click")},
      {MenuButtonAction, path("/user/hand/left/input/menu/click")},
      {LeftAimPoseAction, path("/user/hand/left/input/aim/pose")},
      {RightAimPoseAction, path("/user/hand/right/input/aim/pose")},
      {LeftHapticAction, path("/user/hand/left/output/haptic")},
      {RightHapticAction, path("/user/hand/right/output/haptic")},
  };

  XrInteractionProfileSuggestedBinding suggested = {
      XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING};
  suggested.interactionProfile =
      path("/interaction_profiles/oculus/touch_controller");
  suggested.suggestedBindings = bindings;
  suggested.countSuggestedBindings =
      (uint32_t)(sizeof(bindings) / sizeof(bindings[0]));
  XR_CHECK(xrSuggestInteractionProfileBindings(Instance, &suggested),
           "xrSuggestInteractionProfileBindings(oculus/touch)");

  XrSessionActionSetsAttachInfo attachInfo = {
      XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO};
  attachInfo.countActionSets = 1;
  attachInfo.actionSets = &ActionSet;
  XR_CHECK(xrAttachSessionActionSets(Session, &attachInfo),
           "xrAttachSessionActionSets");

  XrActionSpaceCreateInfo aimSpaceInfo = {XR_TYPE_ACTION_SPACE_CREATE_INFO};
  aimSpaceInfo.action = RightAimPoseAction;
  aimSpaceInfo.poseInActionSpace.orientation = {0.0f, 0.0f, 0.0f, 1.0f};
  aimSpaceInfo.poseInActionSpace.position = {0.0f, 0.0f, 0.0f};
  XR_CHECK(xrCreateActionSpace(Session, &aimSpaceInfo, &RightAimSpace),
           "xrCreateActionSpace(right_aim_pose)");

  aimSpaceInfo.action = LeftAimPoseAction;
  XR_CHECK(xrCreateActionSpace(Session, &aimSpaceInfo, &LeftAimSpace),
           "xrCreateActionSpace(left_aim_pose)");

  ActionsReady = true;
  LogMessage("OpenXR: Oculus Touch controller actions attached");
  return true;
}

void OpenXRSystem::PollEvents() {
  if (Instance == XR_NULL_HANDLE)
    return;

  XrEventDataBuffer ev = {XR_TYPE_EVENT_DATA_BUFFER};
  while (xrPollEvent(Instance, &ev) == XR_SUCCESS) {
    if (ev.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
      auto *sc = reinterpret_cast<XrEventDataSessionStateChanged *>(&ev);
      SessionState = sc->state;
      LogMessage("OpenXR: session state -> " +
                 std::to_string((int)SessionState));
      if (SessionState == XR_SESSION_STATE_READY) {
        XrSessionBeginInfo beginInfo = {XR_TYPE_SESSION_BEGIN_INFO};
        beginInfo.primaryViewConfigurationType =
            XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
        if (XR_SUCCEEDED(xrBeginSession(Session, &beginInfo)))
          SessionRunning = true;
      } else if (SessionState == XR_SESSION_STATE_STOPPING) {
        SessionRunning = false;
        xrEndSession(Session);
      } else if (SessionState == XR_SESSION_STATE_EXITING ||
                 SessionState == XR_SESSION_STATE_LOSS_PENDING) {
        SessionRunning = false;
        ExitRequested = true;
      }
    }
    ev = {XR_TYPE_EVENT_DATA_BUFFER};
  }
}

void OpenXRSystem::PollActions(Engine *engine) {
  if (!ActionsReady || SessionState != XR_SESSION_STATE_FOCUSED)
    return;

  XrActiveActionSet activeSet = {};
  activeSet.actionSet = ActionSet;
  XrActionsSyncInfo syncInfo = {XR_TYPE_ACTIONS_SYNC_INFO};
  syncInfo.countActiveActionSets = 1;
  syncInfo.activeActionSets = &activeSet;
  if (XR_FAILED(xrSyncActions(Session, &syncInfo)))
    return;

  DisplayBackend *backend = DisplayBackend::Get();
  if (!backend)
    return;

  auto getVec2 = [&](XrAction act, float &x, float &y) {
    XrActionStateGetInfo gi = {XR_TYPE_ACTION_STATE_GET_INFO};
    gi.action = act;
    XrActionStateVector2f st = {XR_TYPE_ACTION_STATE_VECTOR2F};
    if (XR_SUCCEEDED(xrGetActionStateVector2f(Session, &gi, &st)) &&
        st.isActive) {
      x = st.currentState.x;
      y = st.currentState.y;
    } else {
      x = y = 0.0f;
    }
  };
  auto getFloat = [&](XrAction act) -> float {
    XrActionStateGetInfo gi = {XR_TYPE_ACTION_STATE_GET_INFO};
    gi.action = act;
    XrActionStateFloat st = {XR_TYPE_ACTION_STATE_FLOAT};
    if (XR_SUCCEEDED(xrGetActionStateFloat(Session, &gi, &st)) && st.isActive)
      return st.currentState;
    return 0.0f;
  };
  auto getBool = [&](XrAction act) -> bool {
    XrActionStateGetInfo gi = {XR_TYPE_ACTION_STATE_GET_INFO};
    gi.action = act;
    XrActionStateBoolean st = {XR_TYPE_ACTION_STATE_BOOLEAN};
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

  // Note: OpenXRSystem drives Engine directly below; do NOT also feed
  // DisplayBackend::SimulateGamepad* or GamepadInput will fire duplicate
  // bindings (e.g. GamepadButton::Y/B sending Escape and closing
  // Goals/Inventory).

  if (RightAimSpace != XR_NULL_HANDLE && FrameState.predictedDisplayTime > 0) {
    XrSpaceLocation loc = {XR_TYPE_SPACE_LOCATION};
    if (XR_SUCCEEDED(xrLocateSpace(RightAimSpace, LocalSpace,
                                   FrameState.predictedDisplayTime, &loc)) &&
        (loc.locationFlags & (XR_SPACE_LOCATION_ORIENTATION_VALID_BIT |
                              XR_SPACE_LOCATION_POSITION_VALID_BIT)) ==
            (XR_SPACE_LOCATION_ORIENTATION_VALID_BIT |
             XR_SPACE_LOCATION_POSITION_VALID_BIT)) {
      RightAimPose = loc.pose;
      RightAimValid = true;
    } else {
      RightAimValid = false;
    }
  }
  if (LeftAimSpace != XR_NULL_HANDLE && FrameState.predictedDisplayTime > 0) {
    XrSpaceLocation loc = {XR_TYPE_SPACE_LOCATION};
    if (XR_SUCCEEDED(xrLocateSpace(LeftAimSpace, LocalSpace,
                                   FrameState.predictedDisplayTime, &loc)) &&
        (loc.locationFlags & (XR_SPACE_LOCATION_ORIENTATION_VALID_BIT |
                              XR_SPACE_LOCATION_POSITION_VALID_BIT)) ==
            (XR_SPACE_LOCATION_ORIENTATION_VALID_BIT |
             XR_SPACE_LOCATION_POSITION_VALID_BIT)) {
      LeftAimPose = loc.pose;
      LeftAimValid = true;
    } else {
      LeftAimValid = false;
    }
  }

  // Direct Touch controller -> Engine input (zero SDL virtual joystick
  // dependency, works immediately with stock Deus Ex User.ini in both UI menus
  // and gameplay)
  if (engine) {
    const bool uiOpen =
        engine->dxRootWindow && engine->dxRootWindow->IsKeyboardGrabbed();
    const Point zeroPos(0.0, 0.0);

    auto sendKey = [&](EInputKey key, bool down, bool &prev) {
      if (down && !prev)
        engine->OnWindowKeyDown(key);
      else if (!down && prev)
        engine->OnWindowKeyUp(key);
      prev = down;
    };
    auto sendMouse = [&](EInputKey key, bool down, bool &prev) {
      if (down && !prev)
        engine->OnWindowMouseDown(zeroPos, key);
      else if (!down && prev)
        engine->OnWindowMouseUp(zeroPos, key);
      prev = down;
    };

    // Flush any queued one-shot key tap from the VR Control Palette
    if (PendingKeyFrames > 0) {
      if (PendingKeyFrames == 2)
        engine->OnWindowKeyDown((EInputKey)PendingKey);
      else if (PendingKeyFrames == 1)
        engine->OnWindowKeyUp((EInputKey)PendingKey);
      PendingKeyFrames--;
      if (PendingKeyFrames == 0)
        PendingKey = 0;
    }

    // Release held movement keys if we just opened a menu or palette
    if ((uiOpen || VrPaletteOpen) && !PrevUiOpen) {
      sendKey(IK_W, false, PrevMoveFwd);
      sendKey(IK_S, false, PrevMoveBack);
      sendKey(IK_A, false, PrevMoveLeft);
      sendKey(IK_D, false, PrevMoveRight);
      sendKey(IK_Shift, false, PrevWalkShiftDown);
      CursorRemX = CursorRemY = SmoothTurnRem = 0.0f;
    }
    PrevUiOpen = uiOpen || VrPaletteOpen;

    // Left Menu button always acts as Escape (skip intro / toggle Main Menu);
    // if the VR Control Palette is open, close it cleanly first.
    if (menuBtn && !PrevMenuDown && VrPaletteOpen)
      ClosePalette(engine);
    sendKey(IK_Escape, menuBtn, PrevMenuDown);

    bool rTrigDown = rTrig > 0.5f;
    bool lTrigDown = lTrig > 0.5f;
    bool lGripDown = lGrip > 0.5f;
    bool rGripDown = rGrip > 0.5f;

    if (VrPaletteOpen) {
      InGameplay = false;
      TwoHandAimActive = false;
      VrZoomActive = false;
      if (uiOpen) {
        // A game menu opened underneath (e.g. Inventory/Goals); close our
        // palette
        ClosePalette(engine);
      } else if (btnB && !PrevBDown) {
        PulseHaptics(true, 0.25f, 20000000LL);
        ClosePalette(engine);
      } else {
        bool domTrig = LeftHandedMode ? lTrigDown : rTrigDown;
        bool clickDown = btnA || domTrig;
        bool recenterDown = rClick && !PrevRClickDown;
        HandleOverlayInput(engine, lx, ly, rx, ry, clickDown, recenterDown);
      }

      PrevBDown = btnB;
      PrevADown = btnA || rTrigDown;
      PrevXDown = btnX;
      PrevYDown = btnY;
      PrevLGripDown = lGripDown;
      PrevRGripDown = rGripDown;
      PrevRightTriggerDown = rTrigDown;
      PrevLeftTriggerDown = lTrigDown;
      PrevLClickDown = lClick;
      PrevRClickDown = rClick;
    } else if (uiOpen) {
      InGameplay = false;
      TwoHandAimActive = false;
      VrZoomActive = false;

      // Y button toggles the VR Virtual Keyboard while any Deus Ex UI
      // menu/terminal is open
      if (btnY && !PrevYDown) {
        VrKeyboardOpen = !VrKeyboardOpen;
        PulseHaptics(false, 0.25f, 20000000LL);
      }

      // 6DoF Right-Hand Laser Pointer onto either the world-locked Menu Quad
      // or the perpendicular ViewSpace Conversation/Dialog Quad
      float hitU = 0.5f, hitV = 0.5f;
      bool laserHit = IntersectQuadUV(hitU, hitV);
      if (laserHit && engine->dxRootWindow) {
        OverlayCursorX = hitU * (float)HudSwapchain.Width;
        OverlayCursorY = hitV * (float)HudSwapchain.Height;
        engine->dxRootWindow->SetRootCursorPos(
            hitU * engine->dxRootWindow->Width(),
            hitV * engine->dxRootWindow->Height());
      }

      // Thumbstick cursor fallback when not pointing at the quad (or if user
      // pushes stick)
      float cx =
          (std::abs(rx) + std::abs(ry) > std::abs(lx) + std::abs(ly)) ? rx : lx;
      float cy = (std::abs(rx) + std::abs(ry) > std::abs(lx) + std::abs(ly))
                     ? -ry
                     : -ly;
      float mag = std::sqrt(cx * cx + cy * cy);
      if (!laserHit && mag > 0.15f) {
        float scaled = (mag - 0.15f) / 0.85f;
        scaled = scaled * scaled; // fine control near center
        float speed = 14.0f;      // pixels per frame (~1000 px/s at 72Hz)
        CursorRemX += (cx / mag) * scaled * speed;
        CursorRemY += (cy / mag) * scaled * speed;
        int dx = (int)CursorRemX;
        int dy = (int)CursorRemY;
        CursorRemX -= dx;
        CursorRemY -= dy;
        if (dx != 0 || dy != 0) {
          engine->OnWindowRawMouseMove(dx, dy);
          OverlayCursorX =
              clamp(OverlayCursorX + dx, 0.0f, (float)HudSwapchain.Width);
          OverlayCursorY =
              clamp(OverlayCursorY + dy, 0.0f, (float)HudSwapchain.Height);
        }
      } else {
        CursorRemX = CursorRemY = 0.0f;
      }

      // If Virtual Keyboard is open and cursor is over the keyboard region
      // (bottom ~45%), route trigger/A clicks to the keyboard instead of
      // clicking the UI behind it
      bool domTrig = LeftHandedMode ? lTrigDown : rTrigDown;
      bool offTrig = LeftHandedMode ? rTrigDown : lTrigDown;
      bool uiClick = btnA || domTrig;
      float kbTopPx = (530.0f / 960.0f) * (float)HudSwapchain.Height;
      bool overKeyboard = VrKeyboardOpen && OverlayCursorY >= kbTopPx;
      if (overKeyboard) {
        HandleOverlayInput(engine, lx, ly, rx, ry, uiClick,
                           rClick && !PrevRClickDown);
        sendMouse(IK_LeftMouse, false, PrevADown);
      } else {
        PrevOverlayClick = uiClick;
        // A or Dominant Trigger -> Left Click; X or Off-hand Trigger -> Right
        // Click
        if (uiClick && !PrevADown)
          PulseHaptics(!LeftHandedMode, 0.25f, 20000000LL);
        sendMouse(IK_LeftMouse, uiClick, PrevADown);
      }
      sendMouse(IK_RightMouse, btnX || offTrig, PrevXDown);
      // B -> Escape (back out of menus; also closes virtual keyboard)
      if (btnB && !PrevBDown && VrKeyboardOpen)
        VrKeyboardOpen = false;
      sendKey(IK_Escape, btnB, PrevBDown);
      // Grips -> scroll up/down
      if (lGripDown && !PrevLGripDown)
        engine->OnWindowMouseWheel(zeroPos, IK_MouseWheelUp);
      if (rGripDown && !PrevRGripDown)
        engine->OnWindowMouseWheel(zeroPos, IK_MouseWheelDown);
      // Right Stick Click (R3) -> recenter the world-locked menu panel in front
      // of you
      if (rClick && !PrevRClickDown)
        MenuPoseCaptured = false;

      PrevLGripDown = lGripDown;
      PrevRGripDown = rGripDown;
      PrevRightTriggerDown = rTrigDown;
      PrevLeftTriggerDown = lTrigDown;
      PrevYDown = btnY;
      PrevLClickDown = lClick;
      PrevRClickDown = rClick;
    } else {
      VrKeyboardOpen = false;
      UPlayerPawn *player =
          engine->viewport ? engine->viewport->Actor() : nullptr;
      bool camNearPlayer =
          player && !player->ViewTarget() &&
          length(engine->CameraLocation - player->Location()) < 140.0f;

      if (camNearPlayer) {
        if (!InGameplay || !BodyYawInitialized) {
          VrBodyYawUE = player->ViewRotation().Yaw;
          BodyYawInitialized = true;
        }
        InGameplay = true;
      } else {
        InGameplay = false;
        BodyYawInitialized = false;
      }

      // Right Stick Click (R3) toggles Snap Turn (30 deg) <-> Smooth Turn
      if (rClick && !PrevRClickDown) {
        SnapTurnEnabled = !SnapTurnEnabled;
        SaveSettings(engine);
        LogMessage(std::string("OpenXR: turning mode -> ") +
                   (SnapTurnEnabled ? "Snap (30 deg)" : "Smooth"));
      }
      PrevRClickDown = rClick;

      if (player && InGameplay) {
        if (SnapTurnEnabled) {
          if (!SnapTurnLatched && std::abs(rx) > 0.65f) {
            int snapUE =
                (int)std::lround((float)SnapTurnDeg * (65536.0f / 360.0f));
            VrBodyYawUE += (rx > 0.0f ? snapUE : -snapUE);
            SnapTurnLatched = true;
          } else if (SnapTurnLatched && std::abs(rx) < 0.30f) {
            SnapTurnLatched = false;
          }
        } else {
          if (std::abs(rx) > 0.18f) {
            float s = (std::abs(rx) - 0.18f) / 0.82f;
            float sign = rx >= 0.0f ? 1.0f : -1.0f;
            SmoothTurnRem += sign * s * s * 355.0f;
            int dyaw = (int)SmoothTurnRem;
            SmoothTurnRem -= dyaw;
            VrBodyYawUE += dyaw;
          } else {
            SmoothTurnRem = 0.0f;
          }
        }
      }

      // Compute HMD yaw and pitch in OpenXR local space
      const auto &q = Views[0].pose.orientation;
      float fx_xr = -2.0f * (q.x * q.z + q.w * q.y);
      float fy_xr = -2.0f * (q.y * q.z - q.w * q.x);
      float fz_xr = -(1.0f - 2.0f * (q.x * q.x + q.y * q.y));
      float hmdYawRad = std::atan2(fx_xr, -fz_xr);
      // Smooth VR ladder climb direction (replaces wrist/gun ViewRotation.Pitch on ladders):
      // Forward stick climbs UP unless head is looking steeply down (< -25 deg);
      // Backward stick always climbs DOWN.
      if (ly > 0.25f)
        VrLadderClimbDir = (fy_xr < -0.42f) ? -1.0f : 1.0f;
      else if (ly < -0.25f)
        VrLadderClimbDir = -1.0f;
      else
        VrLadderClimbDir = 0.0f;

      // Two-Handed Rifle Stabilization: when holding a rifle/shotgun/heavy
      // weapon and squeezing off-hand Grip within 10-55cm of the dominant hand,
      // aim along the two-hand vector
      auto isTwoHandedWeapon = [](const std::string &cls) -> bool {
        return cls == "WeaponRifle" || cls == "WeaponAssaultGun" ||
               cls == "WeaponAssaultShotgun" ||
               cls == "WeaponSawedOffShotgun" || cls == "WeaponGEPGun" ||
               cls == "WeaponPlasmaRifle" || cls == "WeaponFlamethrower" ||
               cls == "WeaponLAW";
      };
      bool offGripHeld = LeftHandedMode ? rGripDown : lGripDown;
      TwoHandAimActive = false;
      if (InGameplay && offGripHeld && LeftAimValid && RightAimValid &&
          isTwoHandedWeapon(ActiveWeaponClass)) {
        const XrPosef &domPose = LeftHandedMode ? LeftAimPose : RightAimPose;
        const XrPosef &offPose = LeftHandedMode ? RightAimPose : LeftAimPose;
        vec3 domPos(domPose.position.x, domPose.position.y, domPose.position.z);
        vec3 offPos(offPose.position.x, offPose.position.y, offPose.position.z);
        vec3 diff = offPos - domPos;
        float dist = length(diff);
        if (dist > 0.10f && dist < 0.55f) {
          // Build OpenXR orientation where -Z = normalize(offPos - domPos)
          vec3 zAxis =
              normalize(domPos - offPos); // +Z points backward from barrel
          const auto &dq = domPose.orientation;
          vec3 domUp(2.0f * (dq.x * dq.y - dq.w * dq.z),
                     1.0f - 2.0f * (dq.x * dq.x + dq.z * dq.z),
                     2.0f * (dq.y * dq.z + dq.w * dq.x));
          vec3 xAxis = cross(domUp, zAxis);
          if (length(xAxis) < 1e-4f)
            xAxis = vec3(1.0f, 0.0f, 0.0f);
          else
            xAxis = normalize(xAxis);
          vec3 yAxis = normalize(cross(zAxis, xAxis));

          // Convert 3x3 rotation matrix [xAxis, yAxis, zAxis] to quaternion (x,
          // y, z, w)
          float m00 = xAxis.x, m01 = yAxis.x, m02 = zAxis.x;
          float m10 = xAxis.y, m11 = yAxis.y, m12 = zAxis.y;
          float m20 = xAxis.z, m21 = yAxis.z, m22 = zAxis.z;
          float tr = m00 + m11 + m22;
          float qx, qy, qz, qw;
          if (tr > 0.0f) {
            float s = std::sqrt(tr + 1.0f) * 2.0f;
            qw = 0.25f * s;
            qx = (m21 - m12) / s;
            qy = (m02 - m20) / s;
            qz = (m10 - m01) / s;
          } else if (m00 > m11 && m00 > m22) {
            float s = std::sqrt(1.0f + m00 - m11 - m22) * 2.0f;
            qw = (m21 - m12) / s;
            qx = 0.25f * s;
            qy = (m01 + m10) / s;
            qz = (m02 + m20) / s;
          } else if (m11 > m22) {
            float s = std::sqrt(1.0f + m11 - m00 - m22) * 2.0f;
            qw = (m02 - m20) / s;
            qx = (m01 + m10) / s;
            qy = 0.25f * s;
            qz = (m12 + m21) / s;
          } else {
            float s = std::sqrt(1.0f + m22 - m00 - m11) * 2.0f;
            qw = (m10 - m01) / s;
            qx = (m02 + m20) / s;
            qy = (m12 + m21) / s;
            qz = 0.25f * s;
          }
          TwoHandAimPose.position = domPose.position;
          TwoHandAimPose.orientation = {qx, qy, qz, qw};
          TwoHandAimActive = true;
        }
      }
      if (TwoHandAimActive && !PrevTwoHandActive)
        PulseHaptics(LeftHandedMode, 0.25f, 22000000LL);
      PrevTwoHandActive = TwoHandAimActive;

      // 6DoF Right-Hand Aiming with exact 3D raycast convergence:
      // Trace from the tracked right hand so Frob/pickups and weapon shots from
      // the player's eye converge onto the exact 3D point the laser beam
      // touches!
      float aimYawRad = 0.0f;
      LastLaserValid = false;
      LastLaserOnActor = false;
      if (player && InGameplay) {
        if (HasRightAimPose()) {
          vec3 handOffset(0.0f);
          Coords handCoords;
          Rotator handRot;
          PoseToUE1Coords(GetRightAimPose(), VrBodyYawUE, handOffset,
                          handCoords, handRot);
          vec3 eyePos =
              player->Location() +
              vec3(0.0f, 0.0f, player->EyeHeight() + GetHeightOffsetUU());
          vec3 handStart = eyePos + handOffset;
          vec3 handDir = handCoords.XAxis;
          vec3 targetPoint = handStart + handDir * 2048.0f;

          if (engine->Level) {
            auto isValidTarget = [&](UActor *a) -> bool {
              if (!a || a == player || a->IsOwnedBy(player) ||
                  player->IsOwnedBy(a))
                return false;
              if (a->bHidden())
                return false;
              if (a->IsA("Trigger") || a->IsA("NavigationPoint") ||
                  a->IsA("ZoneInfo") || a->IsA("Info"))
                return false;
              return true;
            };

            // 1) Exact 0-extent trace: find nearest wall and nearest valid
            // visible actor
            float wallFrac = 1.0f;
            float actorFrac = 1.0f;
            UActor *hitActor = nullptr;
            for (const CollisionHit &h : engine->Level->Collision.Trace(
                     handStart, targetPoint, 0.0f, 0.0f, true, true, false)) {
              if (!h.Actor) {
                wallFrac = h.Fraction;
                break;
              }
              if (isValidTarget(h.Actor)) {
                actorFrac = h.Fraction;
                hitActor = h.Actor;
                break;
              }
            }

            if (hitActor && actorFrac <= wallFrac) {
              targetPoint = handStart + (targetPoint - handStart) * actorFrac;
              LastLaserOnActor = true;
            } else {
              if (wallFrac < 1.0f)
                targetPoint = handStart + (targetPoint - handStart) * wallFrac;

              // 2) Gentle 6 UU (~11cm) magnetism for small frobbable
              // pickups/props within reach (180 UU) before the wall so tiny
              // items lock on reliably
              vec3 frobEnd =
                  handStart +
                  handDir * std::min(length(targetPoint - handStart), 180.0f);
              for (const CollisionHit &h : engine->Level->Collision.Trace(
                       handStart, frobEnd, 6.0f, 6.0f, true, false, false)) {
                if (!isValidTarget(h.Actor))
                  continue;
                if (h.Actor->IsA("Inventory") ||
                    h.Actor->IsA("DeusExDecoration") ||
                    h.Actor->IsA("DeusExMover") ||
                    h.Actor->IsA("ScriptedPawn") ||
                    h.Actor->IsA("ElectronicDevices")) {
                  targetPoint = h.Actor->Location();
                  LastLaserOnActor = true;
                  break;
                }
              }
            }
          }
          LastLaserEnd = targetPoint;
          LastLaserValid = true;

          // Converge player's ViewRotation from eyePos onto targetPoint
          vec3 toTarget = targetPoint - eyePos;
          float dist = length(toTarget);
          vec3 aimWorld = (dist > 8.0f) ? (toTarget / dist) : handDir;

          // Convert world aim direction back into local yaw offset for movement
          // math
          float worldYawRad = std::atan2(aimWorld.y, aimWorld.x);
          float horiz =
              std::sqrt(aimWorld.x * aimWorld.x + aimWorld.y * aimWorld.y);
          float aimPitchRad = std::atan2(aimWorld.z, std::max(horiz, 1e-6f));
          const float radToUE = 32768.0f / 3.14159265359f;
          int targetYawUE = (int)std::lround(worldYawRad * radToUE);
          player->ViewRotation().Yaw = targetYawUE;
          player->ViewRotation().Pitch =
              clamp((int)std::lround(aimPitchRad * radToUE), -15000, 15000);

          float bodyYawRad = VrBodyYawUE * (3.14159265359f / 32768.0f);
          aimYawRad = worldYawRad - bodyYawRad;
        } else {
          player->ViewRotation().Yaw = VrBodyYawUE;
        }
      }

      // Head-directed movement relative to player's current ViewRotation (which
      // is VrBodyYawUE + aimYaw)
      float moveDeltaRad = hmdYawRad - aimYawRad;
      float ch = std::cos(moveDeltaRad), sh = std::sin(moveDeltaRad);
      float pawnFwd = ly * ch - lx * sh;
      float pawnRight = ly * sh + lx * ch;

      sendKey(IK_W, pawnFwd > 0.25f, PrevMoveFwd);
      sendKey(IK_S, pawnFwd < -0.25f, PrevMoveBack);
      sendKey(IK_D, pawnRight > 0.25f, PrevMoveRight);
      sendKey(IK_A, pawnRight < -0.25f, PrevMoveLeft);

      // Analog left-stick walk/run: partial tilt (< 65%) holds Shift (silent
      // walk), full tilt (>= 65%) releases Shift (run)
      float stickMag = std::sqrt(lx * lx + ly * ly);
      bool analogWalk = (stickMag > 0.25f && stickMag < 0.65f);
      sendKey(IK_Shift, analogWalk, PrevWalkShiftDown);

      // Right Stick Up/Down -> Prev / Next belt item
      bool beltUp = ry > 0.70f;
      bool beltDown = ry < -0.70f;
      if (beltUp && !PrevBeltUp) {
        engine->OnWindowMouseWheel(zeroPos, IK_MouseWheelUp);
        NotifyHudActivity(4.0f);
      }
      if (beltDown && !PrevBeltDown) {
        engine->OnWindowMouseWheel(zeroPos, IK_MouseWheelDown);
        NotifyHudActivity(4.0f);
      }
      PrevBeltUp = beltUp;
      PrevBeltDown = beltDown;

      // B -> Open VR Control Palette (Left Menu stays Escape / Main Menu)
      if (btnB && !PrevBDown) {
        PulseHaptics(true, 0.25f, 20000000LL);
        OpenPalette(engine);
      }
      PrevBDown = btnB;
      // A -> Space (Jump / skip)
      sendKey(IK_Space, btnA, PrevADown);
      // X -> I (Inventory), Y -> G (Goals / Notes) via clean one-shot tap so
      // the key is always released cleanly even after uiOpen transitions to
      // true on the next frame
      if (btnX && !PrevXDown)
        QueueKeyTap(IK_I);
      PrevXDown = btnX;
      if (btnY && !PrevYDown)
        QueueKeyTap(IK_G);
      PrevYDown = btnY;
      // Left Stick Click (L3) -> Toggle Crouch, combined with optional Physical
      // Crouch (ducking < -32cm)
      if (lClick && !PrevLClickDown) {
        CrouchToggled = !CrouchToggled;
        PulseHaptics(false, 0.20f, 18000000LL);
      }
      PrevLClickDown = lClick;
      if (PhysicalCrouchEnabled) {
        float headY = Views[0].pose.position.y;
        if (!PhysCrouching && headY < -0.32f)
          PhysCrouching = true;
        else if (PhysCrouching && headY > -0.26f)
          PhysCrouching = false;
      } else {
        PhysCrouching = false;
      }
      sendKey(IK_X, CrouchToggled || PhysCrouching, PrevCrouchKeyDown);

      // Damage haptics on both hands whenever player health drops; wake
      // Auto-Hide HUD on any health change
      if (player && InGameplay) {
        int hp = player->Health();
        if (PrevPlayerHealth >= 0 && hp != PrevPlayerHealth) {
          NotifyHudActivity(4.0f);
          if (hp < PrevPlayerHealth) {
            PulseHaptics(false, 0.90f, 150000000LL);
            PulseHaptics(true, 0.90f, 150000000LL);
          }
        }
        PrevPlayerHealth = hp;
      } else {
        PrevPlayerHealth = -1;
      }

      // Remember the exact weapon/tool currently in hand (by object name,
      // GC-safe) and wake Auto-Hide HUD whenever a new item is selected or a
      // Frob target is highlighted
      UDeusExPlayer *dxPlayer = UObject::TryCast<UDeusExPlayer>(player);
      if (dxPlayer) {
        UInventory *curHand = dxPlayer->inHandPending()
                                  ? dxPlayer->inHandPending()
                                  : dxPlayer->inHand();
        std::string curName = (curHand && !curHand->bDeleteMe())
                                  ? curHand->Name.ToString()
                                  : std::string();
        if (curName != PrevHudInHandName) {
          PrevHudInHandName = curName;
          NotifyHudActivity(4.0f);
        }
        if (dxPlayer->inHand() && !dxPlayer->inHand()->bDeleteMe())
          LastEquippedItemName = dxPlayer->inHand()->Name.ToString();
        if (dxPlayer->FrobTarget())
          NotifyHudActivity(0.8f);
      }
      if (HudAutoHide && engine->dxRootWindow) {
        for (UWindow *child = engine->dxRootWindow->firstChild(); child;
             child = child->nextSibling()) {
          if (child->bIsVisible() &&
              (child->IsA("ConWindowSpeech") ||
               child->IsA("HUDInfoLinkDisplay") ||
               child->IsA("HUDReceivedDisplay") ||
               child->IsA("HUDMissionStartTextDisplay"))) {
            NotifyHudActivity(1.5f);
            break;
          }
        }
      }

      // Native 4x VR Optical Zoom: raise a scoped weapon toward chin/HMD or
      // Binoculars toward eyes/HMD (avoids DeusExScopeView's nested 2D viewport
      // and hides the HUD while zoomed!)
      if (InGameplay && dxPlayer && dxPlayer->inHand() &&
          !dxPlayer->inHand()->bDeleteMe() && HasRightAimPose()) {
        UInventory *handItem = dxPlayer->inHand();
        const XrPosef &aimPose = GetRightAimPose();
        vec3 headPos(
            0.5f * (Views[0].pose.position.x + Views[1].pose.position.x),
            0.5f * (Views[0].pose.position.y + Views[1].pose.position.y),
            0.5f * (Views[0].pose.position.z + Views[1].pose.position.z));
        vec3 handPos(aimPose.position.x, aimPose.position.y,
                     aimPose.position.z);
        const auto &hq = Views[0].pose.orientation;
        vec3 headFwd(-2.0f * (hq.x * hq.z + hq.w * hq.y),
                     -2.0f * (hq.y * hq.z - hq.w * hq.x),
                     -(1.0f - 2.0f * (hq.x * hq.x + hq.y * hq.y)));
        const auto &aq = aimPose.orientation;
        vec3 handFwd(-2.0f * (aq.x * aq.z + aq.w * aq.y),
                     -2.0f * (aq.y * aq.z - aq.w * aq.x),
                     -(1.0f - 2.0f * (aq.x * aq.x + aq.y * aq.y)));

        vec3 chinPos = headPos + vec3(0.0f, -0.10f, 0.0f) + headFwd * 0.10f;
        float distToChin = length(handPos - chinPos);
        float distToEyes = length(handPos - headPos);
        float aimAlign = dot(handFwd, headFwd);

        bool isScopedWeapon =
            handItem->IsA("WeaponRifle") || handItem->IsA("WeaponMiniCrossbow");
        if (!isScopedWeapon && handItem->IsA("DeusExWeapon")) {
          PropertyDataOffset scopeOff =
              handItem->GetPropertyDataOffset("bHasScope");
          if (scopeOff.DataOffset < PropertyDataOffset::MissingBase)
            isScopedWeapon = (bool)handItem->BoolValue(scopeOff);
        }
        if (isScopedWeapon) {
          GestureBinocsActive = false;
          if (!GestureScopeActive && distToChin < 0.19f && aimAlign > 0.55f) {
            GestureScopeActive = true;
            PulseHaptics(!LeftHandedMode, 0.22f, 18000000LL);
          } else if (GestureScopeActive &&
                     (distToChin > 0.25f || aimAlign < 0.38f)) {
            GestureScopeActive = false;
            PulseHaptics(!LeftHandedMode, 0.15f, 15000000LL);
          }
        } else if (handItem->IsA("Binoculars")) {
          GestureScopeActive = false;
          float minEyeDist = distToEyes;
          if (LeftAimValid && RightAimValid) {
            vec3 lPos(LeftAimPose.position.x, LeftAimPose.position.y,
                      LeftAimPose.position.z);
            vec3 rPos(RightAimPose.position.x, RightAimPose.position.y,
                      RightAimPose.position.z);
            float avgBoth =
                0.5f * (length(lPos - headPos) + length(rPos - headPos));
            minEyeDist = std::min(minEyeDist, avgBoth);
          }
          if (!GestureBinocsActive && minEyeDist < 0.18f) {
            GestureBinocsActive = true;
            PulseHaptics(!LeftHandedMode, 0.22f, 18000000LL);
          } else if (GestureBinocsActive && minEyeDist > 0.24f) {
            GestureBinocsActive = false;
            PulseHaptics(!LeftHandedMode, 0.15f, 15000000LL);
          }
        } else {
          GestureScopeActive = false;
          GestureBinocsActive = false;
        }
      } else {
        GestureScopeActive = false;
        GestureBinocsActive = false;
      }
      VrZoomActive = GestureScopeActive || GestureBinocsActive;

      // Right Trigger -> Fire (Left Mouse)
      // Dominant Grip -> Use/Interact/Pick Up (Right Mouse), or if hand is
      // empty & not pointing at a frobbable target, re-equip the exact most
      // recent weapon/tool we held
      bool domRight = !LeftHandedMode;
      bool fireTrig = LeftHandedMode ? lTrigDown : rTrigDown;
      bool reloadTrig = LeftHandedMode ? rTrigDown : lTrigDown;
      bool pickupGrip = LeftHandedMode ? lGripDown : rGripDown;
      bool lightGrip = LeftHandedMode ? rGripDown : lGripDown;

      if (fireTrig && !PrevRightTriggerDown)
        PulseHaptics(domRight, 0.75f, 65000000LL);
      sendMouse(IK_LeftMouse, fireTrig, PrevRightTriggerDown);

      bool gripEquip = false;
      if (pickupGrip && !PrevRGripDown) {
        PulseHaptics(domRight, 0.35f, 30000000LL);
        bool carryingDeco = false;
        if (dxPlayer) {
          PropertyDataOffset decoOff =
              dxPlayer->GetPropertyDataOffset("CarriedDecoration");
          if (decoOff.DataOffset < PropertyDataOffset::MissingBase)
            carryingDeco = (dxPlayer->Value<UObject *>(decoOff) != nullptr);
        }
        if (dxPlayer && !carryingDeco && !dxPlayer->inHand() &&
            !dxPlayer->inHandPending() && !dxPlayer->FrobTarget() &&
            !LastLaserOnActor) {
          UInventory *found = nullptr;
          if (!LastEquippedItemName.empty()) {
            for (UInventory *inv = dxPlayer->Inventory(); inv;
                 inv = inv->Inventory()) {
              if (!inv->bDeleteMe() &&
                  inv->Name.ToString() == LastEquippedItemName) {
                found = inv;
                break;
              }
            }
          }
          if (found)
            CallEvent(dxPlayer, "PutInHand",
                      {ExpressionValue::ObjectValue(found)});
          else
            engine->OnWindowMouseWheel(zeroPos, IK_MouseWheelDown);
          gripEquip = true;
        }
      }
      if (gripEquip)
        PrevRGripDown = pickupGrip;
      else
        sendMouse(IK_RightMouse, pickupGrip, PrevRGripDown);
      // Off-hand Trigger -> ReloadWeapon (Semicolon)
      // Off-hand Grip -> F12 (Augmentation Light), unless gripping a two-handed
      // rifle foregrip
      if (reloadTrig && !PrevLeftTriggerDown)
        PulseHaptics(!domRight, 0.30f, 25000000LL);
      sendKey(IK_Semicolon, reloadTrig, PrevLeftTriggerDown);
      sendKey(IK_F12, TwoHandAimActive ? false : lightGrip, PrevLGripDown);
    }
  }
}

bool OpenXRSystem::BeginFrame(Engine *engine) {
  PollEvents();
  if (!SessionRunning || Session == XR_NULL_HANDLE)
    return false;

  if (engine && SessionState == XR_SESSION_STATE_FOCUSED)
    engine->GameWindowActive = true;

  if (engine && !SettingsLoaded)
    LoadSettings(engine);

  // Tick Auto-Hide HUD reveal timer using OpenXR display clock
  if (FrameState.predictedDisplayTime > 0) {
    if (LastFrameTimeNs > 0 &&
        FrameState.predictedDisplayTime > LastFrameTimeNs) {
      float dt = clamp(
          (float)((double)(FrameState.predictedDisplayTime - LastFrameTimeNs) *
                  1e-9),
          0.0f, 0.1f);
      if (HudRevealTimer > 0.0f)
        HudRevealTimer = std::max(0.0f, HudRevealTimer - dt);
      if (GestureCooldown > 0.0f)
        GestureCooldown = std::max(0.0f, GestureCooldown - dt);
    }
    LastFrameTimeNs = FrameState.predictedDisplayTime;
  }

  FrameState = {XR_TYPE_FRAME_STATE};
  XrFrameWaitInfo waitInfo = {XR_TYPE_FRAME_WAIT_INFO};
  if (XR_FAILED(xrWaitFrame(Session, &waitInfo, &FrameState)))
    return false;

  XrFrameBeginInfo beginInfo = {XR_TYPE_FRAME_BEGIN_INFO};
  if (XR_FAILED(xrBeginFrame(Session, &beginInfo)))
    return false;
  FrameBegun = true;

  PollActions(engine);

  // Periodic FPS telemetry (every 5s) for Quest 3 performance profiling
  FpsFrameCount++;
  if (FpsWindowStartNs == 0) {
    FpsWindowStartNs = FrameState.predictedDisplayTime;
    FpsFrameCount = 0;
  } else if (FrameState.predictedDisplayTime - FpsWindowStartNs >=
             5000000000LL) {
    double secs =
        (double)(FrameState.predictedDisplayTime - FpsWindowStartNs) * 1e-9;
    double fps = secs > 0.0 ? (double)FpsFrameCount / secs : 0.0;
    double ms = fps > 0.0 ? 1000.0 / fps : 0.0;
    char buf[128];
    std::snprintf(buf, sizeof(buf), "OpenXR perf: %.1f fps (%.1f ms) @ %dx%d",
                  fps, ms, GetEyeWidth(), GetEyeHeight());
    LogMessage(buf);
    FpsWindowStartNs = FrameState.predictedDisplayTime;
    FpsFrameCount = 0;
  }

  if (FrameState.shouldRender == XR_TRUE) {
    Views[0] = {XR_TYPE_VIEW};
    Views[1] = {XR_TYPE_VIEW};
    XrViewLocateInfo locateInfo = {XR_TYPE_VIEW_LOCATE_INFO};
    locateInfo.viewConfigurationType =
        XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
    locateInfo.displayTime = FrameState.predictedDisplayTime;
    locateInfo.space = LocalSpace;
    XrViewState viewState = {XR_TYPE_VIEW_STATE};
    uint32_t viewCount = 2;
    xrLocateViews(Session, &locateInfo, &viewState, 2, &viewCount, Views);
  }
  return true;
}

bool OpenXRSystem::AcquireEye(int eye, VkImage &outImage, VkFramebuffer &outFB,
                              int &outW, int &outH) {
  if (eye < 0 || eye > 1 || EyeSwapchains[eye].Handle == XR_NULL_HANDLE)
    return false;
  auto &sc = EyeSwapchains[eye];
  XrSwapchainImageAcquireInfo acq = {XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
  if (XR_FAILED(xrAcquireSwapchainImage(sc.Handle, &acq, &sc.AcquiredIndex)))
    return false;
  XrSwapchainImageWaitInfo waitInfo = {XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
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

void OpenXRSystem::ReleaseEye(int eye) {
  if (eye < 0 || eye > 1 || !EyeSwapchains[eye].Acquired)
    return;
  XrSwapchainImageReleaseInfo rel = {XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
  xrReleaseSwapchainImage(EyeSwapchains[eye].Handle, &rel);
  EyeSwapchains[eye].Acquired = false;
}

bool OpenXRSystem::AcquireHud(VkImage &outImage, VkFramebuffer &outFB,
                              int &outW, int &outH) {
  if (HudSwapchain.Handle == XR_NULL_HANDLE)
    return false;
  auto &sc = HudSwapchain;
  XrSwapchainImageAcquireInfo acq = {XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
  if (XR_FAILED(xrAcquireSwapchainImage(sc.Handle, &acq, &sc.AcquiredIndex)))
    return false;
  XrSwapchainImageWaitInfo waitInfo = {XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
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

void OpenXRSystem::ReleaseHud() {
  if (!HudSwapchain.Acquired)
    return;
  XrSwapchainImageReleaseInfo rel = {XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
  xrReleaseSwapchainImage(HudSwapchain.Handle, &rel);
  HudSwapchain.Acquired = false;
}

void OpenXRSystem::EndFrame(bool renderedEyes, bool renderedHud, bool hudOpaque,
                            bool menuWorldLocked) {
  if (!FrameBegun)
    return;

  const XrCompositionLayerBaseHeader *layers[2] = {};
  uint32_t layerCount = 0;

  XrCompositionLayerProjection projLayer = {
      XR_TYPE_COMPOSITION_LAYER_PROJECTION};
  XrCompositionLayerProjectionView projViews[2] = {};
  if (renderedEyes && FrameState.shouldRender == XR_TRUE) {
    for (int i = 0; i < 2; i++) {
      projViews[i] = {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW};
      projViews[i].pose = Views[i].pose;
      projViews[i].fov = Views[i].fov;
      projViews[i].subImage.swapchain = EyeSwapchains[i].Handle;
      projViews[i].subImage.imageRect.offset = {0, 0};
      projViews[i].subImage.imageRect.extent = {EyeSwapchains[i].Width,
                                                EyeSwapchains[i].Height};
    }
    projLayer.space = LocalSpace;
    projLayer.viewCount = 2;
    projLayer.views = projViews;
    layers[layerCount++] = (const XrCompositionLayerBaseHeader *)&projLayer;
  }

  XrCompositionLayerQuad hudLayer = {XR_TYPE_COMPOSITION_LAYER_QUAD};
  if (renderedHud && FrameState.shouldRender == XR_TRUE) {
    hudLayer.layerFlags =
        hudOpaque ? 0
                  : (XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT |
                     XR_COMPOSITION_LAYER_UNPREMULTIPLIED_ALPHA_BIT);
    hudLayer.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    hudLayer.subImage.swapchain = HudSwapchain.Handle;
    hudLayer.subImage.imageRect.offset = {0, 0};
    hudLayer.subImage.imageRect.extent = {HudSwapchain.Width,
                                          HudSwapchain.Height};
    float aspect =
        (float)HudSwapchain.Height / (float)std::max(HudSwapchain.Width, 1);

    if (menuWorldLocked) {
      // Crisp 4:3 reading panel at 8.0m (near-infinity vergence: <0.45 deg
      // disparity, zero double vision)
      MenuQuadW = 7.80f;
      MenuQuadH = MenuQuadW * aspect;
      hudLayer.size = {MenuQuadW, MenuQuadH};
      if (!MenuPoseCaptured) {
        // Anchor menu 8.0m in front of the user's current yaw in LocalSpace
        const auto &q = Views[0].pose.orientation;
        float fx = -2.0f * (q.x * q.z + q.w * q.y);
        float fz = -(1.0f - 2.0f * (q.x * q.x + q.y * q.y));
        float len = std::sqrt(fx * fx + fz * fz);
        if (len < 1e-4f) {
          fx = 0.0f;
          fz = -1.0f;
        } else {
          fx /= len;
          fz /= len;
        }
        float yaw = std::atan2(-fx, -fz);
        MenuQuadYaw = yaw;
        MenuQuadPose.orientation = {0.0f, std::sin(yaw * 0.5f), 0.0f,
                                    std::cos(yaw * 0.5f)};
        MenuQuadPose.position = {
            0.5f * (Views[0].pose.position.x + Views[1].pose.position.x) +
                fx * 8.0f,
            0.5f * (Views[0].pose.position.y + Views[1].pose.position.y) -
                0.15f,
            0.5f * (Views[0].pose.position.z + Views[1].pose.position.z) +
                fz * 8.0f};
        MenuPoseCaptured = true;
      }
      hudLayer.space = LocalSpace;
      hudLayer.pose = MenuQuadPose;
    } else {
      MenuPoseCaptured = false;
      // Compact 4:3 gameplay & conversation HUD at 8.0m (effortless
      // single-image fusion)
      float hudW = 5.90f;
      hudLayer.size = {hudW, hudW * aspect};
      hudLayer.space = ViewSpace;
      hudLayer.pose.orientation = {0.0f, 0.0f, 0.0f, 1.0f};
      hudLayer.pose.position = {0.0f, -0.15f, -8.0f};
    }
    layers[layerCount++] = (const XrCompositionLayerBaseHeader *)&hudLayer;
  } else {
    MenuPoseCaptured = false;
  }

  XrFrameEndInfo endInfo = {XR_TYPE_FRAME_END_INFO};
  endInfo.displayTime = FrameState.predictedDisplayTime;
  endInfo.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
  endInfo.layerCount = layerCount;
  endInfo.layers = layers;
  xrEndFrame(Session, &endInfo);
  FrameBegun = false;
}

void OpenXRSystem::PoseToUE1Coords(const XrPosef &pose, int baseYawUE,
                                   vec3 &outOffsetWorldUU,
                                   Coords &outCamToWorld, Rotator &outRot) {
  // 1 meter = 52.5 Unreal units.
  // OpenXR: +X right, +Y up, -Z forward.
  // UE1:    +X forward, +Y right, +Z up.
  const float uuPerMeter = 52.5f;
  vec3 offsetLocal(-pose.position.z * uuPerMeter, pose.position.x * uuPerMeter,
                   pose.position.y * uuPerMeter);

  const float qx = pose.orientation.x;
  const float qy = pose.orientation.y;
  const float qz = pose.orientation.z;
  const float qw = pose.orientation.w;

  // Rotate OpenXR local basis (+X right, +Y up, -Z forward) by orientation
  // quaternion q
  vec3 r_xr(1.0f - 2.0f * (qy * qy + qz * qz), 2.0f * (qx * qy + qw * qz),
            2.0f * (qx * qz - qw * qy));
  vec3 u_xr(2.0f * (qx * qy - qw * qz), 1.0f - 2.0f * (qx * qx + qz * qz),
            2.0f * (qy * qz + qw * qx));
  vec3 f_xr(-2.0f * (qx * qz + qw * qy), -2.0f * (qy * qz - qw * qx),
            -(1.0f - 2.0f * (qx * qx + qy * qy)));

  // Map OpenXR (x,y,z) -> UE1 (-z, x, y)
  vec3 fLocal(-f_xr.z, f_xr.x, f_xr.y);
  vec3 rLocal(-r_xr.z, r_xr.x, r_xr.y);
  vec3 uLocal(-u_xr.z, u_xr.x, u_xr.y);

  // Rotate horizontally by player's base yaw (UE1 +Yaw turns +X toward +Y)
  float baseYawRad = baseYawUE * (3.14159265359f / 32768.0f);
  float cy = std::cos(baseYawRad), sy = std::sin(baseYawRad);
  auto rotYaw = [&](const vec3 &v) -> vec3 {
    return vec3(v.x * cy - v.y * sy, v.x * sy + v.y * cy, v.z);
  };

  outOffsetWorldUU = rotYaw(offsetLocal);

  // Camera-to-world Coords: XAxis=Forward, YAxis=Right, ZAxis=Up
  outCamToWorld.Origin = vec3(0.0f);
  outCamToWorld.XAxis = normalize(rotYaw(fLocal));
  outCamToWorld.YAxis = normalize(rotYaw(rLocal));
  outCamToWorld.ZAxis = normalize(rotYaw(uLocal));

  // Also provide approximate Rotator for any UE1 code that inspects
  // engine->CameraRotation
  const float radToUE = 32768.0f / 3.14159265359f;
  float yawRad = std::atan2(outCamToWorld.XAxis.y, outCamToWorld.XAxis.x);
  float horiz = std::sqrt(outCamToWorld.XAxis.x * outCamToWorld.XAxis.x +
                          outCamToWorld.XAxis.y * outCamToWorld.XAxis.y);
  float pitchRad = std::atan2(outCamToWorld.XAxis.z, std::max(horiz, 1e-6f));
  outRot.Yaw = (int)std::lround(yawRad * radToUE);
  outRot.Pitch = (int)std::lround(pitchRad * radToUE);
  outRot.Roll = 0;
}

void OpenXRSystem::PulseHaptics(bool rightHand, float amplitude,
                                int64_t durationNs, float frequencyHz) {
  if (!ActionsReady || Session == XR_NULL_HANDLE ||
      SessionState != XR_SESSION_STATE_FOCUSED)
    return;
  XrAction act = rightHand ? RightHapticAction : LeftHapticAction;
  if (act == XR_NULL_HANDLE)
    return;
  XrHapticVibration vib = {XR_TYPE_HAPTIC_VIBRATION};
  vib.amplitude = clamp(amplitude, 0.0f, 1.0f);
  vib.duration = durationNs;
  vib.frequency = frequencyHz;
  XrHapticActionInfo info = {XR_TYPE_HAPTIC_ACTION_INFO};
  info.action = act;
  xrApplyHapticFeedback(Session, &info, (const XrHapticBaseHeader *)&vib);
}

namespace {
enum class VrActionKind {
  KeyTap,
  ToggleTurn,
  ToggleLeftHanded,
  TogglePhysicalCrouch,
  HudOpacityDown,
  HudOpacityUp,
  HudOpacityReset,
  HeightDown,
  HeightUp,
  HeightReset,
  Recenter,
  ToggleKeyboard,
  ToggleWeaponAlign,
  WeaponYawDown,
  WeaponYawUp,
  WeaponPitchDown,
  WeaponPitchUp,
  WeaponFwdDown,
  WeaponFwdUp,
  WeaponRightDown,
  WeaponRightUp,
  WeaponUpDown,
  WeaponUpUp,
  WeaponAlignReset,
  Close,
  CharKey,
  ShiftKey,
  BackSpaceKey,
  EnterKey,
  SpaceKey,
};

struct VrButton {
  float x, y, w, h;
  std::string label;
  std::string sub;
  VrActionKind kind;
  int keyCode = 0;
  char ch = 0;
  bool accent = false;
};

struct AugSlotInfo {
  std::string name;
  bool active = false;
  bool installed = false;
};

static std::array<AugSlotInfo, 10> ReadPlayerAugSlots(Engine *engine) {
  std::array<AugSlotInfo, 10> slots;
  for (int i = 0; i < 9; i++)
    slots[i].name = "Aug " + std::to_string(i + 1);
  slots[9].name = "Light";

  if (!engine || !engine->viewport)
    return slots;
  UDeusExPlayer *dxp =
      UObject::TryCast<UDeusExPlayer>(engine->viewport->Actor());
  if (!dxp)
    return slots;

  UObject *augMgr =
      dxp->Value<UObject *>(PropOffsets_DeusExPlayer.AugmentationSystem);
  if (!augMgr)
    return slots;

  UObject *aug =
      augMgr->Value<UObject *>(PropOffsets_AugmentationManager.FirstAug);
  int guard = 0;
  while (aug && guard++ < 64) {
    bool hasIt = (bool)aug->BoolValue(PropOffsets_Augmentation.bHasIt);
    int hk = aug->Value<int>(PropOffsets_Augmentation.HotKeyNum);
    if (hasIt && hk >= 3 && hk <= 12) {
      int idx = hk - 3;
      std::string nm = ScriptToUTF8(
          aug->Value<ScriptString>(PropOffsets_Augmentation.AugmentationName));
      if (!nm.empty()) {
        // Trim long suffix words like " Enhancement" so it fits crisply inside
        // the tile
        size_t pos = nm.find(" Enhancement");
        if (pos != std::string::npos)
          nm = nm.substr(0, pos);
        pos = nm.find(" Protection");
        if (pos != std::string::npos)
          nm = nm.substr(0, pos);
        pos = nm.find(" Resistance");
        if (pos != std::string::npos)
          nm = nm.substr(0, pos);
        pos = nm.find(" Defense");
        if (pos != std::string::npos)
          nm = nm.substr(0, pos);
        if (nm.size() > 11)
          nm = nm.substr(0, 11);
        slots[idx].name = nm;
      }
      slots[idx].installed = true;
      slots[idx].active =
          (bool)aug->BoolValue(PropOffsets_Augmentation.bIsActive);
    }
    aug = aug->Value<UObject *>(PropOffsets_Augmentation.Next);
  }
  return slots;
}

static std::vector<VrButton>
BuildPaletteButtons(bool snapTurn, int snapTurnDeg, float hudOpacity,
                    bool hudAutoHide, float heightOffsetM, bool leftHanded,
                    bool physCrouch, Engine *engine) {
  std::vector<VrButton> btns;
  auto add = [&](float x, float y, float w, float h, const std::string &label,
                 const std::string &sub, VrActionKind kind, int keyCode = 0,
                 bool accent = false) {
    VrButton b;
    b.x = x;
    b.y = y;
    b.w = w;
    b.h = h;
    b.label = label;
    b.sub = sub;
    b.kind = kind;
    b.keyCode = keyCode;
    b.accent = accent;
    btns.push_back(std::move(b));
  };

  // Header quick buttons (panel spans x=36..1244, y=26..934)
  add(444, 42, 134, 56, physCrouch ? "DUCK: ON" : "DUCK: OFF", "",
      VrActionKind::TogglePhysicalCrouch, 0, physCrouch);
  add(586, 42, 128, 56, leftHanded ? "HAND: L" : "HAND: R", "",
      VrActionKind::ToggleLeftHanded, 0, leftHanded);
  add(722, 42, 154, 56, "ALIGN GUN", "", VrActionKind::ToggleWeaponAlign, 0,
      false);
  add(884, 42, 154, 56, "KEYBOARD", "", VrActionKind::ToggleKeyboard, 0, false);
  add(1046, 42, 176, 56, "RESUME [B]", "", VrActionKind::Close, 0, true);

  // Row 1: AUGMENTATIONS (F3 - F12) — live installed names & active state
  // highlight!
  const int augKeys[10] = {IK_F3, IK_F4, IK_F5,  IK_F6,  IK_F7,
                           IK_F8, IK_F9, IK_F10, IK_F11, IK_F12};
  const char *augLabels[10] = {"F3", "F4", "F5",  "F6",  "F7",
                               "F8", "F9", "F10", "F11", "F12"};
  auto augSlots = ReadPlayerAugSlots(engine);
  for (int i = 0; i < 10; i++) {
    std::string topLbl = augSlots[i].active
                             ? (std::string(augLabels[i]) + " ON")
                             : std::string(augLabels[i]);
    add(58.0f + i * 117.4f, 172.0f, 107.0f, 88.0f, topLbl, augSlots[i].name,
        VrActionKind::KeyTap, augKeys[i], augSlots[i].active);
  }

  // Row 2: BELT SLOTS (1 - 0)
  const int beltKeys[10] = {IK_1, IK_2, IK_3, IK_4, IK_5,
                            IK_6, IK_7, IK_8, IK_9, IK_0};
  const char *beltLabels[10] = {"1", "2", "3", "4", "5",
                                "6", "7", "8", "9", "0"};
  for (int i = 0; i < 10; i++)
    add(58.0f + i * 117.4f, 326.0f, 107.0f, 84.0f, beltLabels[i], "Belt",
        VrActionKind::KeyTap, beltKeys[i]);

  // Row 3: WEAPONS & ITEMS (6 wide buttons)
  struct KeyItem {
    const char *label;
    const char *sub;
    int key;
  };
  const KeyItem row3[6] = {
      {"SWITCH AMMO", "'", IK_SingleQuote},
      {"TOGGLE SCOPE", "[", IK_LeftBracket},
      {"TOGGLE LASER", "]", IK_RightBracket},
      {"RELOAD", ";", IK_Semicolon},
      {"DROP ITEM", "Tab", IK_Tab},
      {"HOLSTER", "Bksp", IK_Backspace},
  };
  for (int i = 0; i < 6; i++)
    add(58.0f + i * 195.8f, 476.0f, 185.0f, 88.0f, row3[i].label, row3[i].sub,
        VrActionKind::KeyTap, row3[i].key);

  // Row 4: MOVEMENT & SCREENS (6 wide buttons)
  const KeyItem row4[6] = {
      {"WALK / RUN", "Caps", IK_CapsLock}, {"LEAN LEFT", "Q", IK_Q},
      {"LEAN RIGHT", "E", IK_E},           {"INVENTORY", "I", IK_I},
      {"GOALS / LOG", "G", IK_G},          {"MAIN MENU", "Esc", IK_Escape},
  };
  for (int i = 0; i < 6; i++)
    add(58.0f + i * 195.8f, 630.0f, 185.0f, 88.0f, row4[i].label, row4[i].sub,
        VrActionKind::KeyTap, row4[i].key);

  // Row 5: SAVES & VR SETTINGS
  add(58.0f, 784.0f, 152.0f, 92.0f, "Q-SAVE", "Num+", VrActionKind::KeyTap,
      IK_GreyPlus, true);
  add(218.0f, 784.0f, 152.0f, 92.0f, "Q-LOAD", "Num/", VrActionKind::KeyTap,
      IK_GreySlash, true);
  std::string turnLbl =
      snapTurn ? ("SNAP " + std::to_string(snapTurnDeg)) : "SMOOTH";
  add(378.0f, 784.0f, 180.0f, 92.0f, turnLbl, "Turn Mode",
      VrActionKind::ToggleTurn);
  int pct = (int)std::lround(hudOpacity * 100.0f);
  add(566.0f, 784.0f, 74.0f, 92.0f, "HUD-", "", VrActionKind::HudOpacityDown);
  add(646.0f, 784.0f, 114.0f, 92.0f,
      (hudAutoHide ? "AUTO " : "HUD ") + std::to_string(pct) + "%",
      hudAutoHide ? "Auto-Hide" : "Always On", VrActionKind::HudOpacityReset, 0,
      hudAutoHide);
  add(766.0f, 784.0f, 74.0f, 92.0f, "HUD+", "", VrActionKind::HudOpacityUp);
  int htCm = (int)std::lround(heightOffsetM * 100.0f);
  std::string htStr = (htCm >= 0 ? "+" : "") + std::to_string(htCm) + "cm";
  add(852.0f, 784.0f, 74.0f, 92.0f, "HT-", "", VrActionKind::HeightDown);
  add(932.0f, 784.0f, 128.0f, 92.0f, "HT " + htStr, "Reset",
      VrActionKind::HeightReset);
  add(1066.0f, 784.0f, 74.0f, 92.0f, "HT+", "", VrActionKind::HeightUp);
  add(1148.0f, 784.0f, 74.0f, 92.0f, "CTR", "R3", VrActionKind::Recenter);

  return btns;
}

static std::vector<VrButton> BuildKeyboardButtons(bool shift, bool inPalette) {
  std::vector<VrButton> btns;
  const float topY = 578.0f;
  const float keyH = 62.0f;
  const float gap = 8.0f;

  auto addRow = [&](int rowIdx, const char *chars, float startX, float keyW) {
    float y = topY + rowIdx * (keyH + gap);
    int len = (int)std::strlen(chars);
    for (int i = 0; i < len; i++) {
      char c = chars[i];
      if (shift && c >= 'a' && c <= 'z')
        c = (char)(c - 'a' + 'A');
      VrButton b;
      b.x = startX + i * (keyW + gap);
      b.y = y;
      b.w = keyW;
      b.h = keyH;
      b.label = std::string(1, c);
      b.kind = VrActionKind::CharKey;
      b.ch = c;
      btns.push_back(std::move(b));
    }
  };

  addRow(0, "1234567890-", 58.0f, 86.0f);
  {
    VrButton bk;
    bk.x = 58.0f + 11 * 94.0f;
    bk.y = topY;
    bk.w = 130.0f;
    bk.h = keyH;
    bk.label = "BKSP";
    bk.kind = VrActionKind::BackSpaceKey;
    bk.accent = true;
    btns.push_back(std::move(bk));
  }

  addRow(1, "qwertyuiop", 96.0f, 94.0f);
  {
    VrButton ent;
    ent.x = 96.0f + 10 * 102.0f;
    ent.y = topY + (keyH + gap);
    ent.w = 140.0f;
    ent.h = keyH;
    ent.label = "ENTER";
    ent.kind = VrActionKind::EnterKey;
    ent.accent = true;
    btns.push_back(std::move(ent));
  }

  addRow(2, "asdfghjkl", 142.0f, 96.0f);
  {
    VrButton sh;
    sh.x = 58.0f;
    sh.y = topY + 3 * (keyH + gap);
    sh.w = 152.0f;
    sh.h = keyH;
    sh.label = shift ? "SHIFT*" : "SHIFT";
    sh.kind = VrActionKind::ShiftKey;
    sh.accent = shift;
    btns.push_back(std::move(sh));
  }
  addRow(3, "zxcvbnm._", 220.0f, 96.0f);

  // Bottom row: Space + Hide Keyboard
  {
    float y = topY + 4 * (keyH + gap);
    VrButton sp;
    sp.x = 240.0f;
    sp.y = y;
    sp.w = 600.0f;
    sp.h = 56.0f;
    sp.label = "SPACE";
    sp.kind = VrActionKind::SpaceKey;
    btns.push_back(std::move(sp));

    VrButton cl;
    cl.x = 920.0f;
    cl.y = y;
    cl.w = 302.0f;
    cl.h = 56.0f;
    cl.label = inPalette ? "BACK TO PALETTE" : "HIDE KEYBOARD [Y]";
    cl.kind = VrActionKind::ToggleKeyboard;
    cl.accent = true;
    btns.push_back(std::move(cl));
  }
  return btns;
}

static std::string FmtVal(float v) {
  char buf[32];
  std::snprintf(buf, sizeof(buf), "%+.1f", v);
  return std::string(buf);
}

static std::vector<VrButton>
BuildWeaponAlignButtons(float yawDeg, float pitchDeg, float offFwd,
                        float offRight, float offUp) {
  // Compact upper panel (y=24..280) leaving the lower 70% of the view
  // completely open so you can hold up the pistol + laser sight right in front
  // of you while tuning!
  std::vector<VrButton> btns;
  auto add = [&](float x, float y, float w, float h, const std::string &label,
                 const std::string &sub, VrActionKind kind,
                 bool accent = false) {
    VrButton b;
    b.x = x;
    b.y = y;
    b.w = w;
    b.h = h;
    b.label = label;
    b.sub = sub;
    b.kind = kind;
    b.accent = accent;
    btns.push_back(std::move(b));
  };

  // Header buttons
  add(740, 38, 146, 52, "RESET", "", VrActionKind::WeaponAlignReset, false);
  add(898, 38, 152, 52, "PALETTE", "", VrActionKind::ToggleWeaponAlign, false);
  add(1062, 38, 160, 52, "DONE [B]", "", VrActionKind::Close, true);

  // 5 compact columns across (x=54..1226)
  struct AxisDef {
    const char *name;
    const char *unit;
    float val;
    VrActionKind dn;
    VrActionKind up;
  };
  const AxisDef axes[5] = {
      {"YAW (L/R)", "deg", yawDeg, VrActionKind::WeaponYawDown,
       VrActionKind::WeaponYawUp},
      {"PITCH", "deg", pitchDeg, VrActionKind::WeaponPitchDown,
       VrActionKind::WeaponPitchUp},
      {"FWD / BACK", "UU", offFwd, VrActionKind::WeaponFwdDown,
       VrActionKind::WeaponFwdUp},
      {"LEFT / RGT", "UU", offRight, VrActionKind::WeaponRightDown,
       VrActionKind::WeaponRightUp},
      {"UP / DOWN", "UU", offUp, VrActionKind::WeaponUpDown,
       VrActionKind::WeaponUpUp},
  };
  for (int i = 0; i < 5; i++) {
    float x = 54.0f + i * 236.0f;
    add(x, 182.0f, 96.0f, 72.0f, "-", axes[i].name, axes[i].dn, false);
    add(x + 104.0f, 182.0f, 122.0f, 72.0f, "+",
        FmtVal(axes[i].val) + " " + axes[i].unit, axes[i].up, true);
  }
  return btns;
}

static void DrawSolidRect(RenderSubsystem *render, float x, float y, float w,
                          float h, const vec4 &color) {
  static UnrealMipmap whiteMip;
  if (whiteMip.Data.empty()) {
    whiteMip.Width = 1;
    whiteMip.Height = 1;
    whiteMip.Data = {255, 255, 255, 255};
  }
  TextureInfo info;
  info.CacheID = 0x5652574849544531ULL;
  info.Format = TextureFormat::BGRA8;
  info.USize = 1;
  info.VSize = 1;
  info.NumMips = 1;
  info.Mips = &whiteMip;
  render->DrawTile(info, x, y, w, h, 0.0f, 0.0f, 1.0f, 1.0f, 1.0f, color,
                   vec4(0.0f), 0);
}

static void DrawRectBorder(RenderSubsystem *render, float x, float y, float w,
                           float h, const vec4 &c) {
  render->Draw2DLine(c, 0, vec3(x, y, 1.0f), vec3(x + w, y, 1.0f));
  render->Draw2DLine(c, 0, vec3(x + w, y, 1.0f), vec3(x + w, y + h, 1.0f));
  render->Draw2DLine(c, 0, vec3(x + w, y + h, 1.0f), vec3(x, y + h, 1.0f));
  render->Draw2DLine(c, 0, vec3(x, y + h, 1.0f), vec3(x, y, 1.0f));
}

static void MeasureScaledText(UFont *font, const std::string &text, float scale,
                              float &outW, float &outH) {
  outW = 0.0f;
  outH = 0.0f;
  if (!font)
    return;
  for (unsigned char c : text) {
    FontGlyph g = font->GetPageGlyph((char16_t)c);
    if (!g.Texture)
      g = font->GetPageGlyph((char16_t)' ');
    outW += g.USize * scale;
    outH = std::max(outH, g.VSize * scale);
  }
}

static void DrawScaledText(RenderSubsystem *render, UFont *font,
                           const std::string &text, float x, float y,
                           float scale, const vec4 &color, bool centered,
                           float maxWidth = 0.0f) {
  if (!font || text.empty())
    return;
  float w = 0.0f, h = 0.0f;
  MeasureScaledText(font, text, scale, w, h);
  if (maxWidth > 0.0f && w > maxWidth) {
    scale *= (maxWidth / w);
    MeasureScaledText(font, text, scale, w, h);
  }
  float curX = centered ? (x - w * 0.5f) : x;
  float curY = centered ? (y - h * 0.5f) : y;
  for (unsigned char c : text) {
    FontGlyph g = font->GetPageGlyph((char16_t)c);
    if (!g.Texture) {
      FontGlyph sp = font->GetPageGlyph((char16_t)' ');
      curX += sp.USize * scale;
      continue;
    }
    render->DrawTile(g.Texture, curX, curY, g.USize * scale, g.VSize * scale,
                     (float)g.StartU, (float)g.StartV, (float)g.USize,
                     (float)g.VSize, 1.0f, color, vec4(0.0f),
                     PF_NoSmooth | PF_Masked);
    curX += g.USize * scale;
  }
}
} // namespace

OpenXRSystem::VrWeaponAlign
OpenXRSystem::DefaultWeaponAlignFor(const std::string &className) {
  // Per-weapon calibrated VR alignments (YawDeg, PitchDeg, OffFwd, OffRight,
  // OffUp)
  if (className == "WeaponRifle")
    return {4.0f, -2.0f, 0.5f, -9.0f, -25.5f};
  // Calibrated Pistol / default alignment
  return {5.0f, -5.0f, 1.0f, 1.5f, -6.5f};
}

void OpenXRSystem::SetActiveWeaponClass(const std::string &className) {
  if (!className.empty())
    ActiveWeaponClass = className;
}

OpenXRSystem::VrWeaponAlign
OpenXRSystem::GetWeaponAlign(const std::string &className) const {
  auto it = WeaponAlignOverrides.find(className);
  if (it != WeaponAlignOverrides.end())
    return it->second;
  return DefaultWeaponAlignFor(className);
}

OpenXRSystem::VrWeaponAlign &OpenXRSystem::EditActiveWeaponAlign() {
  auto it = WeaponAlignOverrides.find(ActiveWeaponClass);
  if (it == WeaponAlignOverrides.end()) {
    auto res = WeaponAlignOverrides.emplace(
        ActiveWeaponClass, DefaultWeaponAlignFor(ActiveWeaponClass));
    return res.first->second;
  }
  return it->second;
}

void OpenXRSystem::NotifyHudActivity(float seconds) {
  if (seconds > HudRevealTimer)
    HudRevealTimer = seconds;
}

float OpenXRSystem::GetEffectiveHudOpacity(bool uiOrDialogOpen) const {
  if (uiOrDialogOpen || IsOverlayOpen())
    return 1.0f;
  if (VrZoomActive)
    return 0.0f;
  if (!HudAutoHide)
    return HudOpacity;
  if (HudRevealTimer <= 0.0f)
    return 0.0f;
  if (HudRevealTimer < 0.8f)
    return HudOpacity * (HudRevealTimer / 0.8f);
  return HudOpacity;
}

void OpenXRSystem::LoadSettings(Engine *engine) {
  SettingsLoaded = true;
  if (engine && engine->packages) {
    auto sysDir = engine->packages->GetSystemFolderPath();
    if (!sysDir.empty())
      SettingsPath = (sysDir / "vr-settings.ini").string();
  }
  if (SettingsPath.empty())
    SettingsPath = "/sdcard/Games/DeusEx/System/vr-settings.ini";

  std::ifstream in(SettingsPath);
  if (!in.is_open())
    return;

  std::string line;
  while (std::getline(in, line)) {
    if (line.empty() || line[0] == '#' || line[0] == ';')
      continue;
    size_t eq = line.find('=');
    if (eq == std::string::npos)
      continue;
    std::string k = line.substr(0, eq);
    std::string v = line.substr(eq + 1);
    try {
      if (k == "SnapTurn")
        SnapTurnEnabled = (std::stoi(v) != 0);
      else if (k == "SnapTurnDeg") {
        int deg = std::stoi(v);
        if (deg == 15 || deg == 30 || deg == 45)
          SnapTurnDeg = deg;
      } else if (k == "PhysicalCrouch")
        PhysicalCrouchEnabled = (std::stoi(v) != 0);
      else if (k == "HudOpacity")
        HudOpacity = clamp(std::stof(v), 0.15f, 1.00f);
      else if (k == "HudAutoHide")
        HudAutoHide = (std::stoi(v) != 0);
      else if (k == "HeightOffsetM")
        SeatedHeightOffsetM = clamp(std::stof(v), -0.40f, 0.60f);
      else if (k == "LeftHanded")
        LeftHandedMode = (std::stoi(v) != 0);
      else if (k.rfind("Weapon.", 0) == 0 && k.size() > 7) {
        std::string cls = k.substr(7);
        VrWeaponAlign a;
        char c1 = 0, c2 = 0, c3 = 0, c4 = 0;
        std::istringstream ss(v);
        if (ss >> a.YawDeg >> c1 >> a.PitchDeg >> c2 >> a.OffFwd >> c3 >>
            a.OffRight >> c4 >> a.OffUp)
          WeaponAlignOverrides[cls] = a;
      }
    } catch (...) {
    }
  }
  LogMessage("OpenXR: loaded VR settings from " + SettingsPath);
}

void OpenXRSystem::SaveSettings(Engine *engine) {
  if (SettingsPath.empty()) {
    if (engine && engine->packages) {
      auto sysDir = engine->packages->GetSystemFolderPath();
      if (!sysDir.empty())
        SettingsPath = (sysDir / "vr-settings.ini").string();
    }
    if (SettingsPath.empty())
      SettingsPath = "/sdcard/Games/DeusEx/System/vr-settings.ini";
  }

  std::ofstream out(SettingsPath, std::ios::trunc);
  if (!out.is_open())
    return;

  out << "# Deus Ex VR (Quest 3) user settings\n";
  out << "SnapTurn=" << (SnapTurnEnabled ? 1 : 0) << "\n";
  out << "SnapTurnDeg=" << SnapTurnDeg << "\n";
  out << "PhysicalCrouch=" << (PhysicalCrouchEnabled ? 1 : 0) << "\n";
  out << "HudOpacity=" << HudOpacity << "\n";
  out << "HudAutoHide=" << (HudAutoHide ? 1 : 0) << "\n";
  out << "HeightOffsetM=" << SeatedHeightOffsetM << "\n";
  out << "LeftHanded=" << (LeftHandedMode ? 1 : 0) << "\n";
  for (const auto &kv : WeaponAlignOverrides) {
    const auto &a = kv.second;
    out << "Weapon." << kv.first << "=" << a.YawDeg << "," << a.PitchDeg << ","
        << a.OffFwd << "," << a.OffRight << "," << a.OffUp << "\n";
  }
}

void OpenXRSystem::OpenPalette(Engine *engine) {
  VrPaletteOpen = true;
  VrKeyboardOpen = false;
  VrWeaponAlignOpen = false;
  MenuPoseCaptured = false; // anchor fresh in front of user
  OverlayCursorX = HudSwapchain.Width * 0.5f;
  OverlayCursorY = HudSwapchain.Height * 0.5f;
  PrevOverlayClick = false;
  if (engine) {
    engine->SetPause(true);
    VrPalettePausedGame = true;
  }
}

void OpenXRSystem::ClosePalette(Engine *engine) {
  VrPaletteOpen = false;
  VrKeyboardOpen = false;
  VrWeaponAlignOpen = false;
  if (engine && VrPalettePausedGame) {
    engine->SetPause(false);
    VrPalettePausedGame = false;
  }
}

void OpenXRSystem::QueueKeyTap(int key) {
  PendingKey = key;
  PendingKeyFrames = 2;
}

bool OpenXRSystem::IntersectQuadUV(float &outU, float &outV) const {
  if (!HasRightAimPose())
    return false;

  const auto &aimPose = GetRightAimPose();
  const auto &aq = aimPose.orientation;
  vec3 rayDir(-2.0f * (aq.x * aq.z + aq.w * aq.y),
              -2.0f * (aq.y * aq.z - aq.w * aq.x),
              -(1.0f - 2.0f * (aq.x * aq.x + aq.y * aq.y)));
  vec3 rayOrig(aimPose.position.x, aimPose.position.y, aimPose.position.z);

  vec3 quadCenter, qRight, qUp, qNormal;
  float quadW, quadH;
  if (MenuPoseCaptured) {
    quadCenter = vec3(MenuQuadPose.position.x, MenuQuadPose.position.y,
                      MenuQuadPose.position.z);
    float cy = std::cos(MenuQuadYaw), sy = std::sin(MenuQuadYaw);
    qRight = vec3(cy, 0.0f, -sy);
    qUp = vec3(0.0f, 1.0f, 0.0f);
    qNormal = vec3(sy, 0.0f, cy);
    quadW = MenuQuadW;
    quadH = MenuQuadH;
  } else {
    const auto &hq = Views[0].pose.orientation;
    vec3 headPos(0.5f * (Views[0].pose.position.x + Views[1].pose.position.x),
                 0.5f * (Views[0].pose.position.y + Views[1].pose.position.y),
                 0.5f * (Views[0].pose.position.z + Views[1].pose.position.z));
    vec3 hRight(1.0f - 2.0f * (hq.y * hq.y + hq.z * hq.z),
                2.0f * (hq.x * hq.y + hq.w * hq.z),
                2.0f * (hq.x * hq.z - hq.w * hq.y));
    vec3 hUp(2.0f * (hq.x * hq.y - hq.w * hq.z),
             1.0f - 2.0f * (hq.x * hq.x + hq.z * hq.z),
             2.0f * (hq.y * hq.z + hq.w * hq.x));
    vec3 hFwd(-2.0f * (hq.x * hq.z + hq.w * hq.y),
              -2.0f * (hq.y * hq.z - hq.w * hq.x),
              -(1.0f - 2.0f * (hq.x * hq.x + hq.y * hq.y)));
    quadCenter = headPos + hFwd * 8.0f - hUp * 0.15f;
    qRight = hRight;
    qUp = hUp;
    qNormal = hFwd * -1.0f;
    float aspect =
        (float)HudSwapchain.Height / (float)std::max(HudSwapchain.Width, 1);
    quadW = 5.90f;
    quadH = quadW * aspect;
  }

  float denom = dot(rayDir, qNormal);
  if (denom >= -1e-4f)
    return false;
  float t = dot(quadCenter - rayOrig, qNormal) / denom;
  if (t <= 0.05f || t >= 20.0f)
    return false;
  vec3 rel = (rayOrig + rayDir * t) - quadCenter;
  float u = dot(rel, qRight) / std::max(quadW, 0.1f) + 0.5f;
  float v = 0.5f - dot(rel, qUp) / std::max(quadH, 0.1f);
  if (u < 0.0f || u > 1.0f || v < 0.0f || v > 1.0f)
    return false;
  outU = u;
  outV = v;
  return true;
}

void OpenXRSystem::HandleOverlayInput(Engine *engine, float lx, float ly,
                                      float rx, float ry, bool clickDown,
                                      bool recenterDown) {
  if (recenterDown)
    MenuPoseCaptured = false;

  if (VrPaletteOpen) {
    float hitU = 0.5f, hitV = 0.5f;
    if (IntersectQuadUV(hitU, hitV)) {
      OverlayCursorX = hitU * (float)HudSwapchain.Width;
      OverlayCursorY = hitV * (float)HudSwapchain.Height;
    } else {
      float cx =
          (std::abs(rx) + std::abs(ry) > std::abs(lx) + std::abs(ly)) ? rx : lx;
      float cy = (std::abs(rx) + std::abs(ry) > std::abs(lx) + std::abs(ly))
                     ? -ry
                     : -ly;
      float mag = std::sqrt(cx * cx + cy * cy);
      if (mag > 0.15f) {
        float scaled = (mag - 0.15f) / 0.85f;
        scaled = scaled * scaled;
        OverlayCursorX = clamp(OverlayCursorX + (cx / mag) * scaled * 14.0f,
                               0.0f, (float)HudSwapchain.Width);
        OverlayCursorY = clamp(OverlayCursorY + (cy / mag) * scaled * 14.0f,
                               0.0f, (float)HudSwapchain.Height);
      }
    }
  }

  bool clicked = clickDown && !PrevOverlayClick;
  PrevOverlayClick = clickDown;
  if (!clicked || !engine)
    return;

  auto activeAlign = GetWeaponAlign(ActiveWeaponClass);
  auto btns = VrKeyboardOpen
                  ? BuildKeyboardButtons(VrKeyboardShift, VrPaletteOpen)
                  : (VrWeaponAlignOpen
                         ? BuildWeaponAlignButtons(
                               activeAlign.YawDeg, activeAlign.PitchDeg,
                               activeAlign.OffFwd, activeAlign.OffRight,
                               activeAlign.OffUp)
                         : BuildPaletteButtons(
                               SnapTurnEnabled, SnapTurnDeg, HudOpacity,
                               HudAutoHide, SeatedHeightOffsetM, LeftHandedMode,
                               PhysicalCrouchEnabled, engine));

  float sx = (float)HudSwapchain.Width / 1280.0f;
  float sy = (float)HudSwapchain.Height / 960.0f;
  float designCursorX = OverlayCursorX / std::max(sx, 0.01f);
  float designCursorY = OverlayCursorY / std::max(sy, 0.01f);

  for (const auto &b : btns) {
    if (designCursorX >= b.x && designCursorX <= b.x + b.w &&
        designCursorY >= b.y && designCursorY <= b.y + b.h) {
      PulseHaptics(true, 0.30f, 22000000LL);
      switch (b.kind) {
      case VrActionKind::KeyTap:
        ClosePalette(engine);
        QueueKeyTap(b.keyCode);
        break;
      case VrActionKind::ToggleTurn:
        // Cycle: SNAP 15 -> SNAP 30 -> SNAP 45 -> SMOOTH -> SNAP 15
        if (!SnapTurnEnabled) {
          SnapTurnEnabled = true;
          SnapTurnDeg = 15;
        } else if (SnapTurnDeg < 30) {
          SnapTurnDeg = 30;
        } else if (SnapTurnDeg < 45) {
          SnapTurnDeg = 45;
        } else {
          SnapTurnEnabled = false;
        }
        SaveSettings(engine);
        break;
      case VrActionKind::ToggleLeftHanded:
        LeftHandedMode = !LeftHandedMode;
        SaveSettings(engine);
        break;
      case VrActionKind::TogglePhysicalCrouch:
        PhysicalCrouchEnabled = !PhysicalCrouchEnabled;
        SaveSettings(engine);
        break;
      case VrActionKind::HudOpacityDown:
        HudOpacity = clamp(HudOpacity - 0.10f, 0.15f, 1.00f);
        NotifyHudActivity(3.0f);
        SaveSettings(engine);
        break;
      case VrActionKind::HudOpacityUp:
        HudOpacity = clamp(HudOpacity + 0.10f, 0.15f, 1.00f);
        NotifyHudActivity(3.0f);
        SaveSettings(engine);
        break;
      case VrActionKind::HudOpacityReset:
        HudAutoHide = !HudAutoHide;
        if (HudAutoHide)
          HudRevealTimer = 0.0f;
        SaveSettings(engine);
        break;
      case VrActionKind::HeightDown:
        SeatedHeightOffsetM = clamp(SeatedHeightOffsetM - 0.05f, -0.40f, 0.60f);
        SaveSettings(engine);
        break;
      case VrActionKind::HeightUp:
        SeatedHeightOffsetM = clamp(SeatedHeightOffsetM + 0.05f, -0.40f, 0.60f);
        SaveSettings(engine);
        break;
      case VrActionKind::HeightReset:
        SeatedHeightOffsetM = 0.0f;
        SaveSettings(engine);
        break;
      case VrActionKind::Recenter:
        MenuPoseCaptured = false;
        break;
      case VrActionKind::ToggleKeyboard:
        VrKeyboardOpen = !VrKeyboardOpen;
        if (VrKeyboardOpen)
          VrWeaponAlignOpen = false;
        break;
      case VrActionKind::ToggleWeaponAlign:
        VrWeaponAlignOpen = !VrWeaponAlignOpen;
        if (VrWeaponAlignOpen)
          VrKeyboardOpen = false;
        break;
      case VrActionKind::WeaponYawDown:
        EditActiveWeaponAlign().YawDeg -= 1.0f;
        SaveSettings(engine);
        break;
      case VrActionKind::WeaponYawUp:
        EditActiveWeaponAlign().YawDeg += 1.0f;
        SaveSettings(engine);
        break;
      case VrActionKind::WeaponPitchDown:
        EditActiveWeaponAlign().PitchDeg -= 1.0f;
        SaveSettings(engine);
        break;
      case VrActionKind::WeaponPitchUp:
        EditActiveWeaponAlign().PitchDeg += 1.0f;
        SaveSettings(engine);
        break;
      case VrActionKind::WeaponFwdDown:
        EditActiveWeaponAlign().OffFwd -= 0.5f;
        SaveSettings(engine);
        break;
      case VrActionKind::WeaponFwdUp:
        EditActiveWeaponAlign().OffFwd += 0.5f;
        SaveSettings(engine);
        break;
      case VrActionKind::WeaponRightDown:
        EditActiveWeaponAlign().OffRight -= 0.5f;
        SaveSettings(engine);
        break;
      case VrActionKind::WeaponRightUp:
        EditActiveWeaponAlign().OffRight += 0.5f;
        SaveSettings(engine);
        break;
      case VrActionKind::WeaponUpDown:
        EditActiveWeaponAlign().OffUp -= 0.5f;
        SaveSettings(engine);
        break;
      case VrActionKind::WeaponUpUp:
        EditActiveWeaponAlign().OffUp += 0.5f;
        SaveSettings(engine);
        break;
      case VrActionKind::WeaponAlignReset:
        WeaponAlignOverrides.erase(ActiveWeaponClass);
        SaveSettings(engine);
        break;
      case VrActionKind::Close:
        ClosePalette(engine);
        break;
      case VrActionKind::CharKey:
        engine->OnWindowKeyChar(std::string(1, b.ch));
        break;
      case VrActionKind::ShiftKey:
        VrKeyboardShift = !VrKeyboardShift;
        break;
      case VrActionKind::BackSpaceKey:
        engine->OnWindowKeyDown(IK_Backspace);
        engine->OnWindowKeyUp(IK_Backspace);
        break;
      case VrActionKind::EnterKey:
        engine->OnWindowKeyDown(IK_Enter);
        engine->OnWindowKeyUp(IK_Enter);
        break;
      case VrActionKind::SpaceKey:
        engine->OnWindowKeyChar(" ");
        break;
      }
      break;
    }
  }
}

void OpenXRSystem::DrawOverlay(RenderSubsystem *render, Engine *engine) {
  if (!render || !engine || !engine->canvas)
    return;

  UFont *medFont = engine->canvas->MedFont();
  UFont *smallFont = engine->canvas->SmallFont();
  if (!medFont)
    medFont = smallFont;
  if (!smallFont)
    smallFont = medFont;

  const vec4 bgPanel(0.03f, 0.06f, 0.10f, 1.0f);
  const vec4 borderCyan(0.18f, 0.85f, 0.90f, 1.0f);
  const vec4 borderGold(1.00f, 0.88f, 0.25f, 1.0f);
  const vec4 btnIdle(0.07f, 0.14f, 0.22f, 1.0f);
  const vec4 btnAccent(0.11f, 0.22f, 0.30f, 1.0f);
  const vec4 btnHover(0.14f, 0.44f, 0.54f, 1.0f);
  const vec4 textMain(0.92f, 0.98f, 1.00f, 1.0f);
  const vec4 textSub(0.60f, 0.82f, 0.88f, 1.0f);
  const vec4 textHeader(0.25f, 0.92f, 0.96f, 1.0f);

  const float sx = (float)HudSwapchain.Width / 1280.0f;
  const float sy = (float)HudSwapchain.Height / 960.0f;
  const float textScale = 1.80f * sy;
  const float subScale = 1.65f * sy;

  if (VrKeyboardOpen) {
    float py = 532.0f * sy, ph = 406.0f * sy;
    DrawSolidRect(render, 36.0f * sx, py, 1208.0f * sx, ph, bgPanel);
    DrawRectBorder(render, 36.0f * sx, py, 1208.0f * sx, ph, borderCyan);
    DrawScaledText(render, smallFont,
                   "VR KEYBOARD  -  [RT / A] Type   [Y] Hide", 58.0f * sx,
                   py + 12.0f * sy, 1.80f * sy, textHeader, false);
  } else if (VrWeaponAlignOpen) {
    auto curAlign = GetWeaponAlign(ActiveWeaponClass);
    DrawSolidRect(render, 36.0f * sx, 24.0f * sy, 1208.0f * sx, 256.0f * sy,
                  bgPanel);
    DrawRectBorder(render, 36.0f * sx, 24.0f * sy, 1208.0f * sx, 256.0f * sy,
                   borderCyan);
    std::string title =
        "ALIGN: " + (ActiveWeaponClass.empty() ? std::string("Default")
                                               : ActiveWeaponClass);
    DrawScaledText(render, medFont, title, 58.0f * sx, 38.0f * sy, 1.90f * sy,
                   textHeader, false);
    std::string readout =
        "YAW " + FmtVal(curAlign.YawDeg) + "  PITCH " +
        FmtVal(curAlign.PitchDeg) + "  FWD " + FmtVal(curAlign.OffFwd) +
        "  RGT " + FmtVal(curAlign.OffRight) + "  UP " + FmtVal(curAlign.OffUp);
    DrawScaledText(render, smallFont, readout, 58.0f * sx, 114.0f * sy,
                   1.95f * sy, borderGold, false);
    DrawScaledText(render, smallFont,
                   "Hold weapon below panel to compare with cyan laser beam",
                   58.0f * sx, 148.0f * sy, 1.55f * sy, textSub, false);
    render->Draw2DLine(borderCyan, 0, vec3(52.0f * sx, 102.0f * sy, 1.0f),
                       vec3(1228.0f * sx, 102.0f * sy, 1.0f));
  } else {
    DrawSolidRect(render, 36.0f * sx, 26.0f * sy, 1208.0f * sx, 892.0f * sy,
                  bgPanel);
    DrawRectBorder(render, 36.0f * sx, 26.0f * sy, 1208.0f * sx, 892.0f * sy,
                   borderCyan);
    DrawScaledText(render, medFont, "DEUS EX VR - PALETTE", 58.0f * sx,
                   40.0f * sy, 1.90f * sy, textHeader, false);
    DrawScaledText(render, smallFont,
                   "[RT/A] Select  [B] Resume  [Menu] Main  [Y in UI] Keyboard",
                   58.0f * sx, 82.0f * sy, 1.60f * sy, textSub, false);
    render->Draw2DLine(borderCyan, 0, vec3(52.0f * sx, 114.0f * sy, 1.0f),
                       vec3(1228.0f * sx, 114.0f * sy, 1.0f));

    DrawScaledText(render, smallFont, "AUGMENTATIONS (F3 - F12)", 58.0f * sx,
                   134.0f * sy, 1.75f * sy, textHeader, false);
    DrawScaledText(render, smallFont, "BELT SLOTS (1 - 0)", 58.0f * sx,
                   288.0f * sy, 1.75f * sy, textHeader, false);
    DrawScaledText(render, smallFont, "WEAPONS & ITEMS", 58.0f * sx,
                   438.0f * sy, 1.75f * sy, textHeader, false);
    DrawScaledText(render, smallFont, "MOVEMENT & SCREENS", 58.0f * sx,
                   592.0f * sy, 1.75f * sy, textHeader, false);
    DrawScaledText(render, smallFont, "SAVES & VR SETTINGS", 58.0f * sx,
                   746.0f * sy, 1.75f * sy, textHeader, false);
  }

  auto activeAlign = GetWeaponAlign(ActiveWeaponClass);
  auto btns = VrKeyboardOpen
                  ? BuildKeyboardButtons(VrKeyboardShift, VrPaletteOpen)
                  : (VrWeaponAlignOpen
                         ? BuildWeaponAlignButtons(
                               activeAlign.YawDeg, activeAlign.PitchDeg,
                               activeAlign.OffFwd, activeAlign.OffRight,
                               activeAlign.OffUp)
                         : BuildPaletteButtons(
                               SnapTurnEnabled, SnapTurnDeg, HudOpacity,
                               HudAutoHide, SeatedHeightOffsetM, LeftHandedMode,
                               PhysicalCrouchEnabled, engine));

  float designCursorX = OverlayCursorX / std::max(sx, 0.01f);
  float designCursorY = OverlayCursorY / std::max(sy, 0.01f);

  for (const auto &b : btns) {
    bool hovered = (designCursorX >= b.x && designCursorX <= b.x + b.w &&
                    designCursorY >= b.y && designCursorY <= b.y + b.h);
    float bx = b.x * sx, by = b.y * sy, bw = b.w * sx, bh = b.h * sy;
    DrawSolidRect(render, bx, by, bw, bh,
                  hovered ? btnHover : (b.accent ? btnAccent : btnIdle));
    DrawRectBorder(render, bx, by, bw, bh, hovered ? borderGold : borderCyan);

    float maxTextW = std::max(bw - 14.0f * sx, 20.0f);
    if (b.sub.empty()) {
      DrawScaledText(render, medFont, b.label, bx + bw * 0.5f, by + bh * 0.5f,
                     textScale, textMain, true, maxTextW);
    } else {
      DrawScaledText(render, medFont, b.label, bx + bw * 0.5f, by + bh * 0.34f,
                     textScale, textMain, true, maxTextW);
      DrawScaledText(render, smallFont, b.sub, bx + bw * 0.5f, by + bh * 0.72f,
                     subScale, hovered ? borderGold : textSub, true, maxTextW);
    }
  }

  // Crisp crosshair cursor on the overlay
  float cx = OverlayCursorX, cy = OverlayCursorY;
  render->Draw2DLine(borderGold, 0, vec3(cx - 12.0f, cy, 1.0f),
                     vec3(cx + 12.0f, cy, 1.0f));
  render->Draw2DLine(borderGold, 0, vec3(cx, cy - 12.0f, 1.0f),
                     vec3(cx, cy + 12.0f, 1.0f));
  DrawRectBorder(render, cx - 5.0f, cy - 5.0f, 10.0f, 10.0f, textMain);
}

void OpenXRSystem::Shutdown() {
  if (CachedVkDevice != VK_NULL_HANDLE)
    vkDeviceWaitIdle(CachedVkDevice);

  DestroySwapchain(CachedVkDevice, EyeSwapchains[0]);
  DestroySwapchain(CachedVkDevice, EyeSwapchains[1]);
  DestroySwapchain(CachedVkDevice, HudSwapchain);

  if (LeftAimSpace != XR_NULL_HANDLE) {
    xrDestroySpace(LeftAimSpace);
    LeftAimSpace = XR_NULL_HANDLE;
  }
  if (RightAimSpace != XR_NULL_HANDLE) {
    xrDestroySpace(RightAimSpace);
    RightAimSpace = XR_NULL_HANDLE;
  }
  if (ActionSet != XR_NULL_HANDLE) {
    xrDestroyActionSet(ActionSet);
    ActionSet = XR_NULL_HANDLE;
  }
  if (LocalSpace != XR_NULL_HANDLE) {
    xrDestroySpace(LocalSpace);
    LocalSpace = XR_NULL_HANDLE;
  }
  if (ViewSpace != XR_NULL_HANDLE) {
    xrDestroySpace(ViewSpace);
    ViewSpace = XR_NULL_HANDLE;
  }
  if (Session != XR_NULL_HANDLE) {
    xrDestroySession(Session);
    Session = XR_NULL_HANDLE;
  }
  if (Instance != XR_NULL_HANDLE) {
    xrDestroyInstance(Instance);
    Instance = XR_NULL_HANDLE;
  }

  VulkanInstance::CreateInstanceHook = nullptr;
  VulkanDevice::CreateDeviceHook = nullptr;
  SessionRunning = false;
  FrameBegun = false;
  ActionsReady = false;
  CachedVkDevice = VK_NULL_HANDLE;
}

#endif // DXE_OPENXR
