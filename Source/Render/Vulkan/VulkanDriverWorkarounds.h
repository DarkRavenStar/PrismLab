// Source/Render/Vulkan/VulkanDriverWorkarounds.h
// Known driver bugs the Vulkan backend steps around, decided once per device from its identity, as a pure function so a
// host-free
// test can pin the decisions without a GPU. One field per bug; a field exists only while the backend acts on it.
//
// Qualcomm Adreno 730, driver 512.597.0 up to (not including) 512.671.0: vkResetDescriptorPool leaks memory on every call and
// the device eventually runs out (confirmed by Qualcomm; reference engine avoids it the same way, see the Adreno 730 note on
// vkResetDescriptorPool in drivers/vulkan/rendering_device_driver_vulkan.cpp). The backend creates a new frame pool instead of
// resetting one.

#pragma once

#include "Core/BasicTypes.h"

namespace render::vulkan
{
	// PCI vendor id of Qualcomm (VkPhysicalDeviceProperties::vendorID)
	inline constexpr u32 VENDOR_ID_QUALCOMM = 0x5143;

	// VK_MAKE_VERSION's packing: major in bits 22 to 31, minor in 12 to 21, patch in 0 to 11
	constexpr u32 MakeDriverVersion(u32 major, u32 minor, u32 patch)
	{
		return (major << 22) | (minor << 12) | patch;
	}

	// Qualcomm driver range in which vkResetDescriptorPool leaks
	inline constexpr u32 RESET_POOL_LEAK_FIRST_DRIVER = MakeDriverVersion(512, 597, 0);
	inline constexpr u32 RESET_POOL_LEAK_FIXED_DRIVER = MakeDriverVersion(512, 671, 0);

	struct DriverWorkarounds
	{
		// the frame descriptor pools are replaced by new ones each frame instead of reset
		bool m_ShouldReplaceFramePools = false;
	};

	constexpr DriverWorkarounds DetectDriverWorkarounds(u32 vendorID, u32 driverVersion)
	{
		DriverWorkarounds workarounds;
		workarounds.m_ShouldReplaceFramePools = vendorID == VENDOR_ID_QUALCOMM &&
			driverVersion >= RESET_POOL_LEAK_FIRST_DRIVER && driverVersion < RESET_POOL_LEAK_FIXED_DRIVER;

		return workarounds;
	}
} // namespace render::vulkan
