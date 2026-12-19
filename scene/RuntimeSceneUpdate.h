#pragma once

#include "SceneUploadPlanner.h"
#include <optional>
#include <unordered_map>
#include <vector>
#include <span>

namespace demo {

// Indices belong to the supplied projection. Animation values are already
// sampled by the caller, with rotations in glTF xyzw order.
struct RuntimeNodeUpdate {
  uint32_t node{};
  uint64_t runtimeIdentity{};
  std::optional<glm::vec3> translation;
  std::optional<glm::quat> rotation;
  std::optional<glm::vec3> scale;
};

struct RuntimeMaterialUpdate {
  uint32_t material{};
  glm::vec4 baseColor{1.0f};
  float metallic{1.0f};
  float roughness{1.0f};
  std::optional<glm::vec3> emissive; // Linear radiance including any strength multiplier.
};

struct RuntimeAnimationSample {
  uint32_t animation{};
  uint32_t channel{};
  glm::vec4 value{};
};

struct RuntimeSceneUpdate {
  std::span<const RuntimeNodeUpdate> nodes{};
  std::span<const RuntimeMaterialUpdate> materials{};
  std::span<const RuntimeAnimationSample> samples{};
};

struct RuntimeNodePose {
  glm::vec3 translation;
  glm::quat rotation;
  glm::vec3 scale;
  glm::mat4 local;
  glm::mat4 world;
};

struct RuntimeScenePatch {
  std::unordered_map<uint32_t, RuntimeNodePose> poses;
  std::unordered_map<uint32_t, RuntimeMaterialUpdate> materials;
};

// Constructed once per uploaded topology. The world cache also covers callers
// whose source asset has never had its optional transform caches populated.
class RuntimeSceneIndex {
public:
  void bind(const SceneAsset& asset, const SceneUploadPlan& plan);
  [[nodiscard]] RuntimeScenePatch prepare(const SceneAsset& asset, RuntimeSceneUpdate update) const;
  void publish(SceneAsset& asset, const RuntimeScenePatch& patch) noexcept;
  [[nodiscard]] std::span<const uint32_t> instances(uint32_t node) const { return m_instances.at(node); }
private:
  std::vector<std::vector<uint32_t>> m_instances;
  std::vector<glm::mat4> m_world;
  std::vector<bool> m_applyRoot;
  std::vector<uint64_t> m_identities;
  std::vector<int32_t> m_parents;
  size_t m_materialCount{};
};

struct RuntimeSceneCandidate {
  SceneAsset asset;
  SceneUploadPlan plan;
};

// Prepare a private candidate for upload. The published scene is untouched on
// failure. Pass an rvalue on initial load to avoid copying projection metadata.
[[nodiscard]] RuntimeSceneCandidate prepareRuntimeScene(SceneAsset asset, RuntimeSceneUpdate update = {});

} // namespace demo
