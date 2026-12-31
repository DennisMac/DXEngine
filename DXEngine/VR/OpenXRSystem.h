#pragma once

#ifdef DXE_OPENXR

#include <dxgpu/vulkaninstance.h>
#include <dxgpu/vulkandevice.h>
#include "Math/vec.h"
#include "Math/rotator.h"
#include "Math/coords.h"

#define XR_USE_PLATFORM_ANDROID
#define XR_USE_GRAPHICS_API_VULKAN
#include <jni.h>
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>

#include <vector>
#include <string>
#include <map>

class VulkanRenderDevice;
class Engine;
class RenderSubsystem;

struct OpenXRSwapchain
{
	XrSwapchain Handle = XR_NULL_HANDLE;
	int Width = 0;
	int Height = 0;
	VkFormat Format = VK_FORMAT_UNDEFINED;
	std::vector<VkImage> Images;
	std::vector<VkImageView> ImageViews;
	std::vector<VkFramebuffer> Framebuffers;
	uint32_t AcquiredIndex = 0;
	bool Acquired = false;
};

class OpenXRSystem
{
public:
	static OpenXRSystem& Get();

	// Phase 1: called before VulkanInstanceBuilder::Create().
	// Initializes the Android OpenXR loader, creates XrInstance & XrSystemId,
	// and installs VulkanInstance/VulkanDevice creation hooks for XR_KHR_vulkan_enable2.
	bool InitLoaderAndInstance();

	// Phase 2: called inside VulkanRenderDevice after Device and Present.RenderPass exist.
	// Creates XrSession, reference spaces, stereo eye swapchains, HUD quad swapchain,
	// and Oculus Touch controller actions.
	bool InitSession(VulkanRenderDevice* renderer);

	void Shutdown();

	bool IsActive() const { return Session != XR_NULL_HANDLE; }
	bool IsSessionRunning() const { return SessionRunning; }
	bool IsSessionFocused() const { return SessionState == XR_SESSION_STATE_FOCUSED; }
	bool ShouldRender() const { return FrameBegun && FrameState.shouldRender == XR_TRUE; }
	bool ShouldQuit() const { return ExitRequested; }

	// Pumps xrPollEvent and handles session state transitions.
	void PollEvents();

	// Waits for the next OpenXR frame, begins it, locates stereo eye views,
	// and polls Quest Touch controllers into DisplayBackend::SimulateGamepad* and Engine.
	// Returns false if the session is not currently running.
	bool BeginFrame(Engine* engine);

	// Submits projection (stereo eyes) and optional HUD quad layer, then calls xrEndFrame.
	void EndFrame(bool renderedEyes, bool renderedHud, bool hudOpaque, bool menuWorldLocked);

	// Swapchain acquire/release for left (0) and right (1) eyes and the 2D HUD quad.
	bool AcquireEye(int eye, VkImage& outImage, VkFramebuffer& outFB, int& outW, int& outH);
	void ReleaseEye(int eye);

	bool AcquireHud(VkImage& outImage, VkFramebuffer& outFB, int& outW, int& outH);
	void ReleaseHud();

	int GetEyeWidth() const { return EyeSwapchains[0].Width; }
	int GetEyeHeight() const { return EyeSwapchains[0].Height; }
	int GetHudWidth() const { return HudSwapchain.Width; }
	int GetHudHeight() const { return HudSwapchain.Height; }
	VkFormat GetSwapchainFormat() const { return SwapchainFormat; }

	const XrView& GetEyeView(int eye) const { return Views[eye]; }
	bool HasRightAimPose() const { return TwoHandAimActive || (LeftHandedMode ? LeftAimValid : RightAimValid); }
	const XrPosef& GetRightAimPose() const { return TwoHandAimActive ? TwoHandAimPose : (LeftHandedMode ? LeftAimPose : RightAimPose); }
	bool IsTwoHandActive() const { return TwoHandAimActive; }
	bool IsLeftHanded() const { return LeftHandedMode; }
	bool IsGameplayActive() const { return InGameplay && BodyYawInitialized; }
	int GetBodyYawUE() const { return VrBodyYawUE; }
	bool HasLaserHit() const { return LastLaserValid; }
	vec3 GetLaserEnd() const { return LastLaserEnd; }
	bool IsLaserOnActor() const { return LastLaserOnActor; }
	void PulseHaptics(bool rightHand, float amplitude, int64_t durationNs, float frequencyHz = XR_FREQUENCY_UNSPECIFIED);

	// B-button VR Control Palette, Virtual Keyboard & Weapon Align calibrator
	struct VrWeaponAlign
	{
		float YawDeg = 5.0f;
		float PitchDeg = -5.0f;
		float OffFwd = 1.0f;
		float OffRight = 1.5f;
		float OffUp = -6.5f;
	};
	bool IsPaletteOpen() const { return VrPaletteOpen; }
	bool IsKeyboardOpen() const { return VrKeyboardOpen; }
	bool IsWeaponAlignOpen() const { return VrWeaponAlignOpen; }
	bool IsOverlayOpen() const { return VrPaletteOpen || VrKeyboardOpen; }
	bool IsWeaponPreviewActive() const { return (InGameplay || VrWeaponAlignOpen) && BodyYawInitialized; }
	float GetHudOpacity() const { return HudOpacity; }
	bool IsHudAutoHide() const { return HudAutoHide; }
	bool IsVrZoomActive() const { return VrZoomActive; }
	bool IsScopeZoomActive() const { return GestureScopeActive; }
	float GetVrZoomFactor() const { return VrZoomActive ? 4.0f : 1.0f; }
	float GetVrLadderClimbDir() const { return VrLadderClimbDir; }
	float GetEffectiveHudOpacity(bool uiOrDialogOpen) const;
	void NotifyHudActivity(float seconds = 4.0f);
	float GetHeightOffsetUU() const { return SeatedHeightOffsetM * 52.5f; }
	void SetActiveWeaponClass(const std::string& className);
	VrWeaponAlign GetWeaponAlign(const std::string& className) const;
	void DrawOverlay(RenderSubsystem* render, Engine* engine);

	// Converts an OpenXR pose (right-handed Y-up, -Z forward, meters) into
	// exact UE1 world-space offset and camera-to-world Coords (zero Euler/gimbal error),
	// rotated horizontally by baseYawUE (UE1 rotator units).
	static void PoseToUE1Coords(const XrPosef& pose, int baseYawUE, vec3& outOffsetWorldUU, Coords& outCamToWorld, Rotator& outRot);

private:
	OpenXRSystem() = default;
	~OpenXRSystem() = default;

	bool CreateSwapchain(VulkanRenderDevice* renderer, OpenXRSwapchain& sc, int width, int height, VkFormat format, VkRenderPass renderPass);
	void DestroySwapchain(VkDevice device, OpenXRSwapchain& sc);
	bool CreateActions();
	void PollActions(Engine* engine);

	// Direct Touch -> Engine input state (works with stock Deus Ex User.ini)
	bool PrevMenuDown = false;
	bool PrevBDown = false;
	bool PrevADown = false;
	bool PrevXDown = false;
	bool PrevYDown = false;
	bool PrevLClickDown = false;
	bool PrevRClickDown = false;
	bool PrevLGripDown = false;
	bool PrevRGripDown = false;
	bool PrevRightTriggerDown = false;
	bool PrevLeftTriggerDown = false;
	bool PrevMoveFwd = false;
	bool PrevMoveBack = false;
	bool PrevMoveLeft = false;
	bool PrevMoveRight = false;
	bool PrevWalkShiftDown = false;
	bool PrevBeltUp = false;
	bool PrevBeltDown = false;
	bool PrevUiOpen = false;
	bool CrouchToggled = false;
	bool PrevCrouchKeyDown = false;
	bool PhysicalCrouchEnabled = false;
	bool PhysCrouching = false;
	bool SnapTurnEnabled = true;
	int SnapTurnDeg = 30;
	bool SnapTurnLatched = false;
	float CursorRemX = 0.0f;
	float CursorRemY = 0.0f;
	float SmoothTurnRem = 0.0f;

	// World-locked menu quad pose (captured in LocalSpace when a menu opens)
	bool MenuPoseCaptured = false;
	XrPosef MenuQuadPose = { { 0.0f, 0.0f, 0.0f, 1.0f }, { 0.0f, 0.0f, -1.4f } };
	float MenuQuadYaw = 0.0f;
	float MenuQuadW = 1.50f;
	float MenuQuadH = 1.50f;

	// Rolling FPS telemetry logged every 5s
	uint64_t FpsFrameCount = 0;
	int64_t FpsWindowStartNs = 0;

	XrInstance Instance = XR_NULL_HANDLE;
	XrSystemId SystemId = XR_NULL_SYSTEM_ID;
	XrSession Session = XR_NULL_HANDLE;
	XrSpace LocalSpace = XR_NULL_HANDLE;
	XrSpace ViewSpace = XR_NULL_HANDLE;
	XrSessionState SessionState = XR_SESSION_STATE_UNKNOWN;
	bool SessionRunning = false;
	bool ExitRequested = false;

	XrFrameState FrameState = { XR_TYPE_FRAME_STATE };
	bool FrameBegun = false;
	XrView Views[2] = {};
	XrViewConfigurationView ViewConfigs[2] = {};

	VkFormat SwapchainFormat = VK_FORMAT_R8G8B8A8_UNORM;
	OpenXRSwapchain EyeSwapchains[2] = {};
	OpenXRSwapchain HudSwapchain = {};
	VkDevice CachedVkDevice = VK_NULL_HANDLE;

	// Function pointers for XR_KHR_vulkan_enable2
	PFN_xrGetVulkanGraphicsRequirements2KHR pfnGetVulkanGraphicsRequirements2KHR = nullptr;
	PFN_xrCreateVulkanInstanceKHR pfnCreateVulkanInstanceKHR = nullptr;
	PFN_xrGetVulkanGraphicsDevice2KHR pfnGetVulkanGraphicsDevice2KHR = nullptr;
	PFN_xrCreateVulkanDeviceKHR pfnCreateVulkanDeviceKHR = nullptr;

	// OpenXR Input (Oculus Touch controllers mapped to GamepadState)
	XrActionSet ActionSet = XR_NULL_HANDLE;
	XrAction MoveStickAction = XR_NULL_HANDLE;
	XrAction TurnStickAction = XR_NULL_HANDLE;
	XrAction LeftTriggerAction = XR_NULL_HANDLE;
	XrAction RightTriggerAction = XR_NULL_HANDLE;
	XrAction LeftGripAction = XR_NULL_HANDLE;
	XrAction RightGripAction = XR_NULL_HANDLE;
	XrAction ButtonAAction = XR_NULL_HANDLE;
	XrAction ButtonBAction = XR_NULL_HANDLE;
	XrAction ButtonXAction = XR_NULL_HANDLE;
	XrAction ButtonYAction = XR_NULL_HANDLE;
	XrAction LeftThumbClickAction = XR_NULL_HANDLE;
	XrAction RightThumbClickAction = XR_NULL_HANDLE;
	XrAction MenuButtonAction = XR_NULL_HANDLE;
	XrAction LeftAimPoseAction = XR_NULL_HANDLE;
	XrAction RightAimPoseAction = XR_NULL_HANDLE;
	XrAction LeftHapticAction = XR_NULL_HANDLE;
	XrAction RightHapticAction = XR_NULL_HANDLE;
	XrSpace LeftAimSpace = XR_NULL_HANDLE;
	XrSpace RightAimSpace = XR_NULL_HANDLE;
	int PrevPlayerHealth = -1;
	XrPosef LeftAimPose = { { 0.0f, 0.0f, 0.0f, 1.0f }, { 0.0f, 0.0f, 0.0f } };
	bool LeftAimValid = false;
	XrPosef RightAimPose = { { 0.0f, 0.0f, 0.0f, 1.0f }, { 0.0f, 0.0f, 0.0f } };
	bool RightAimValid = false;
	XrPosef TwoHandAimPose = { { 0.0f, 0.0f, 0.0f, 1.0f }, { 0.0f, 0.0f, 0.0f } };
	bool TwoHandAimActive = false;
	bool PrevTwoHandActive = false;
	bool ActionsReady = false;

	// Decoupled VR body yaw (Snap/Smooth turn) vs 6DoF right-hand aim
	bool InGameplay = false;
	bool BodyYawInitialized = false;
	int VrBodyYawUE = 0;
	bool LastLaserValid = false;
	bool LastLaserOnActor = false;
	vec3 LastLaserEnd = vec3(0.0f);

	// VR Control Palette (B button in gameplay), Virtual Keyboard & Weapon Align calibrator
	bool VrPaletteOpen = false;
	bool VrPalettePausedGame = false;
	bool VrKeyboardOpen = false;
	bool VrKeyboardShift = false;
	bool VrWeaponAlignOpen = false;
	float HudOpacity = 0.35f;
	bool HudAutoHide = false;
	bool VrZoomActive = false;
	float VrLadderClimbDir = 0.0f;
	bool GestureScopeActive = false;
	bool GestureBinocsActive = false;
	float GestureCooldown = 0.0f;
	float HudRevealTimer = 0.0f;
	int64_t LastFrameTimeNs = 0;
	std::string PrevHudInHandName;
	float SeatedHeightOffsetM = 0.0f;
	bool LeftHandedMode = false;
	bool SettingsLoaded = false;
	std::string SettingsPath;
	std::string ActiveWeaponClass;
	std::string LastEquippedItemName;
	std::map<std::string, VrWeaponAlign> WeaponAlignOverrides;
	static VrWeaponAlign DefaultWeaponAlignFor(const std::string& className);
	VrWeaponAlign& EditActiveWeaponAlign();
	void LoadSettings(Engine* engine);
	void SaveSettings(Engine* engine);
	float OverlayCursorX = 640.0f;
	float OverlayCursorY = 480.0f;
	bool PrevOverlayClick = false;
	int PendingKey = 0; // EInputKey queued for next unpaused frame
	int PendingKeyFrames = 0;

	void OpenPalette(Engine* engine);
	void ClosePalette(Engine* engine);
	bool IntersectQuadUV(float& outU, float& outV) const;
	void HandleOverlayInput(Engine* engine, float lx, float ly, float rx, float ry, bool clickDown, bool recenterDown);
	void QueueKeyTap(int key);
};

#endif // DXE_OPENXR
