#pragma once

#include "internal/VulkanCommon.h"
#include "../RHISurface.h"

#include <memory>

namespace demo {
namespace rhi {
namespace vulkan {

class VulkanDevice;

class VulkanSurface final : public demo::rhi::Surface
{
public:
  VulkanSurface() = default;
  ~VulkanSurface() override;

  static std::unique_ptr<Surface> create();

  void                initVulkan(VkInstance instance, VkPhysicalDevice physicalDevice, const WindowHandle& window);
  void                deinit() override;
  SurfaceCapabilities queryCapabilities() const override;
  [[nodiscard]] bool  isInitialized() const noexcept override { return m_surface != VK_NULL_HANDLE; }

  // Backend-internal ownership tracking for teardown order enforcement (A111).
  void attachDevice(VulkanDevice* ownerDevice) noexcept;
  void detachAndDeinit() noexcept;

  // Typed typed accessor for backend-internal callers (e.g. swapchain init via cast).
  // Upper-layer code must not call this directly — cast to VulkanSurface first.
  [[nodiscard]] VkSurfaceKHR backendHandle() const { return m_surface; }

private:
  VkInstance       m_instance{VK_NULL_HANDLE};
  VkPhysicalDevice m_physicalDevice{VK_NULL_HANDLE};
  VkSurfaceKHR     m_surface{VK_NULL_HANDLE};
  VulkanDevice*    m_ownerDevice{nullptr};
};

}  // namespace vulkan
}  // namespace rhi
}  // namespace demo
