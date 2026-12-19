#pragma once

#include "../DebugDraw.h"
#include "../../rhi/RHIEncoder.h"
#include <algorithm>
#include <cmath>
#include <stdexcept>

namespace demo {

// Frame storage belongs to the caller. Existing instances before this range
// may share the same upload and render scope.
inline uint32_t appendWorldDebugDraw(std::span<const DebugDrawCommand> input,
                                     std::vector<WorldDebugInstance>& instances) {
  const auto finiteVector = [](auto value) {
    for (glm::length_t i = 0; i < value.length(); ++i) {
      if (!std::isfinite(value[i])) return false;
    }
    return true;
  };
  // The shader uses modes 1/2 for lines and 3/4 for triangles.
  // Odd modes are scene-occluded. Zero retains the editor line behavior.
  uint32_t count = 0u;
  const auto commands = input.first(
      std::min<std::size_t>(input.size(), kMaxDebugDrawCommands));
  for (const auto depth : {DebugDrawDepth::sceneOccluded, DebugDrawDepth::alwaysVisible}) {
    for (const auto &command : commands) {
      const bool triangle = command.primitive == DebugDrawPrimitive::triangle;
      if ((!triangle && command.primitive != DebugDrawPrimitive::line) ||
          command.depth != depth || !finiteVector(command.start) ||
          !finiteVector(command.end) || !finiteVector(command.color) ||
          (triangle && !finiteVector(command.third)) ||
          (!triangle && (!std::isfinite(command.width) || command.width < 0.0f))) {
        continue;
      }
      const float mode = depth == DebugDrawDepth::sceneOccluded ? 1.0f : 2.0f;
      instances.push_back({
          glm::vec4(command.start, command.width), glm::vec4(command.end, 1.0f),
          glm::clamp(command.color, 0.0f, 1.0f),
          glm::vec4(command.third, mode + (triangle ? 2.0f : 0.0f))});
      ++count;
    }
  }

  return count;
}

// The caller opens a load/store scope for color and supplies an immutable
// table containing the camera and the sampled scene depth for this frame.
struct WorldDebugBindings {
  rhi::TextureViewHandle color{}, sceneDepth{};
  rhi::ArgumentTableHandle cameraAndDepth{};
  rhi::PipelineHandle pipeline{};
  rhi::BufferHandle instances{};
  uint32_t first{}, count{}, argumentSlot{}, rootSlot{};
  std::span<const std::byte> constants{};
};

inline void recordWorldDebugDraw(rhi::RenderEncoder& encoder, const WorldDebugBindings& bindings) {
  if (!bindings.count) return;
  if (bindings.color.isNull() || bindings.sceneDepth.isNull() || bindings.cameraAndDepth.isNull()
      || bindings.pipeline.isNull() || bindings.instances.isNull() || bindings.constants.empty())
    throw std::invalid_argument("World debug drawing requires color, depth, camera and geometry");
  encoder.setPipeline(bindings.pipeline);
  encoder.setArgumentTable(rhi::ShaderStage::allGraphics, bindings.argumentSlot, bindings.cameraAndDepth);
  encoder.setRootConstants(rhi::ShaderStage::allGraphics, bindings.rootSlot, bindings.constants);
  encoder.bindVertexBuffer(0u, bindings.instances, uint64_t(bindings.first) * sizeof(WorldDebugInstance));
  encoder.draw({.vertexCount = 6u, .instanceCount = bindings.count});
}

} // namespace demo
