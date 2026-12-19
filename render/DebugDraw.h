#pragma once

#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>

#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

namespace demo {

struct alignas(16) WorldDebugInstance final {
  glm::vec4 startWidth{};
  glm::vec4 endAlpha{};
  glm::vec4 color{};
  glm::vec4 thirdMode{};
};

enum class DebugDrawDepth { sceneOccluded, alwaysVisible };
enum class DebugDrawPrimitive { line, triangle };

// World-space geometry. Color is display-linear RGBA, and line width is in
// world units. Submit a span in RenderParams for each frame that needs it.
struct DebugDrawCommand {
  DebugDrawPrimitive primitive{DebugDrawPrimitive::line};
  glm::vec3 start{};
  glm::vec3 end{};
  glm::vec3 third{};
  glm::vec4 color{1.0f};
  float width{0.01f};
  DebugDrawDepth depth{DebugDrawDepth::sceneOccluded};
};

inline constexpr unsigned kMaxDebugDrawCommands = 4096u;

enum class DebugDrawFill { wire, solid };

struct DebugDrawView {
  glm::mat4 worldToClip{1.0f};
  glm::mat4 clipToWorld{1.0f};
  glm::vec2 extentPixels{};
  bool ndcYDown{true};
  [[nodiscard]] bool contains(glm::vec3 anchor) const;
};

struct DebugDrawStyle {
  glm::vec4 color{1.0f};
  float width{0.01f}; // World units. Zero selects a one-pixel line.
  DebugDrawDepth depth{DebugDrawDepth::sceneOccluded};
};

// Caller-owned, single-frame batch. Pass commands() to RenderParams::debugDraw.
// A shape that exceeds the remaining budget is dropped as a whole.
class DebugDrawBatch {
public:
  [[nodiscard]] std::span<const DebugDrawCommand> commands() const { return m_commands; }
  void clear() { m_commands.clear(); }
  void lines(std::span<const DebugDrawCommand> commands);
  void line(glm::vec3 a, glm::vec3 b, DebugDrawStyle style = {});
  void triangle(glm::vec3 a, glm::vec3 b, glm::vec3 c, DebugDrawStyle style = {});
  void mesh(std::span<const glm::vec3> vertices, std::span<const uint32_t> indices,
            DebugDrawStyle style = {});
  void polyline(std::span<const glm::vec3> points, bool closed, DebugDrawStyle style = {});
  void point(glm::vec3 center, float size, DebugDrawStyle style = {});
  void crosshairs(glm::vec3 center, glm::quat rotation, float size, DebugDrawStyle style = {});
  void axes(glm::vec3 origin, glm::quat rotation, float length, DebugDrawStyle style = {});
  void arrow(glm::vec3 start, glm::vec3 end, float headLength, DebugDrawStyle style = {});
  void ray(glm::vec3 start, glm::vec3 direction, float length, DebugDrawStyle style = {});
  void box(glm::vec3 center, glm::vec3 halfExtents, glm::quat rotation,
           DebugDrawStyle style = {}, DebugDrawFill fill = DebugDrawFill::wire);
  void sphere(glm::vec3 center, float radius, DebugDrawStyle style = {},
              DebugDrawFill fill = DebugDrawFill::wire, unsigned segments = 24);
  // Local +Z is the capsule axis. Half height includes the hemispherical cap.
  void capsule(glm::vec3 center, float halfHeight, float radius, glm::quat rotation,
               DebugDrawStyle style = {}, DebugDrawFill fill = DebugDrawFill::wire,
               unsigned segments = 24);
  void cylinder(glm::vec3 start, glm::vec3 end, float radius, DebugDrawStyle style = {},
                DebugDrawFill fill = DebugDrawFill::wire, unsigned segments = 24);
  // Full angles in radians along the two axes of the cone cross-section.
  void cone(glm::vec3 origin, glm::vec3 direction, float length, glm::vec2 angles,
            DebugDrawStyle style = {}, DebugDrawFill fill = DebugDrawFill::wire,
            unsigned segments = 24);
  void circle(glm::vec3 center, glm::vec3 normal, float radius, DebugDrawStyle style = {},
              DebugDrawFill fill = DebugDrawFill::wire, unsigned segments = 24);
  // Clip-to-world for zero-to-one clip depth.
  void frustum(const glm::mat4& clipToWorld, DebugDrawStyle style = {});
  // Bitmap labels use upper-case Latin letters, digits and basic punctuation.
  // The anchor is in world space. Height and offset are in framebuffer pixels.
  void text(const DebugDrawView& view, glm::vec3 anchor, std::string_view label,
            float heightPixels, DebugDrawStyle style = {}, glm::vec2 offsetPixels = {},
            glm::vec4 shadow = {}, bool cullAnchor = true);
  void grid(glm::vec3 center, glm::quat rotation, unsigned halfCells, float spacing,
            DebugDrawStyle style = {});

private:
  [[nodiscard]] bool fits(std::size_t count) const;
  void edges(const glm::vec3 (&corners)[8], DebugDrawStyle style);
  // Each profile sample contains axial distance and radius.
  void surface(glm::vec3 origin, glm::vec3 axis, glm::vec2 radiusScale,
               std::span<const glm::vec2> profile, DebugDrawStyle style,
               DebugDrawFill fill, unsigned segments);
  std::vector<DebugDrawCommand> m_commands;
};

} // namespace demo
