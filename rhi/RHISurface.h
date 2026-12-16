#pragma once

#include "RHITypes.h"

#include <cstdint>

namespace demo {
namespace rhi {

struct WindowHandle
{
  void* nativeWindow{nullptr};
};

struct SurfaceCapabilities
{
  uint32_t minImageCount{0};
  uint32_t maxImageCount{0};
  Extent2D currentExtent{};
  Extent2D minImageExtent{};
  Extent2D maxImageExtent{};
  uint32_t currentTransform{0};
  uint32_t supportedUsageFlags{0};
};

class Surface
{
public:
  virtual ~Surface() = default;


  virtual void                deinit()                                                                           = 0;
  virtual SurfaceCapabilities queryCapabilities() const                                                          = 0;
  [[nodiscard]] virtual bool  isInitialized() const noexcept { return false; }
  // Native surface handle is backend-internal. VulkanSurface exposes backendHandle() for
  // backend-internal swapchain init; upper layers must not call getBackendHandle() directly.
};

}  // namespace rhi
}  // namespace demo
