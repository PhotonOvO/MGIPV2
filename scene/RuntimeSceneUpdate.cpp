#include "RuntimeSceneUpdate.h"

#include <glm/gtc/matrix_transform.hpp>
#include <cmath>
#include <stdexcept>
#include <utility>

namespace demo {
namespace {
template<class V>
void checkFinite(const V& v)
{
  for(int i = 0; i < v.length(); ++i)
    if(!std::isfinite(v[i]))
      throw std::invalid_argument("Non-finite runtime scene value");
}

glm::quat rotation(glm::quat q)
{
  const float length = glm::length(q);
  if(!std::isfinite(length) || length <= 0.0f)
    throw std::invalid_argument("Invalid runtime rotation");
  return q / length;
}
void assignMaterial(SceneAsset& asset, const RuntimeMaterialUpdate& delta) noexcept
{
  auto& material = asset.materials[delta.material];
  material.baseColorFactor = delta.baseColor;
  material.metallicFactor = delta.metallic;
  material.roughnessFactor = delta.roughness;
  if(delta.emissive) material.emissiveFactor = *delta.emissive;
}

template<class Edit, class MaterialEdit>
void applyInputs(const SceneAsset& asset, RuntimeSceneUpdate update, Edit edit, MaterialEdit materialEdit)
{
  for(const auto& delta : update.nodes) {
    const auto& source = asset.nodes.at(delta.node);
    auto& node = edit(delta.node);
    if(source.runtimeIdentity != delta.runtimeIdentity)
      throw std::invalid_argument("Stale runtime node identity");
    if(delta.translation) node.translation = *delta.translation;
    if(delta.rotation) node.rotation = rotation(*delta.rotation);
    if(delta.scale) node.scale = *delta.scale;
  }

  for(const auto& delta : update.materials) {
    checkFinite(delta.baseColor);
    if(delta.emissive) {
      checkFinite(*delta.emissive);
      if(glm::any(glm::lessThan(*delta.emissive, glm::vec3(0))))
        throw std::invalid_argument("Negative runtime emission");
    }
    if(!(delta.metallic >= 0 && delta.metallic <= 1 && delta.roughness >= 0 && delta.roughness <= 1)
       || glm::any(glm::lessThan(delta.baseColor, glm::vec4(0)))
       || glm::any(glm::greaterThan(delta.baseColor, glm::vec4(1))))
      throw std::invalid_argument("Invalid metallic-roughness factors");
    auto& material = asset.materials.at(delta.material);
    if(material.materialWorkflow != 0)
      throw std::invalid_argument("Runtime factors require metallic-roughness material");
    materialEdit(delta);
  }

  for(const auto& sample : update.samples) {
    const auto& channel = asset.animations.at(sample.animation).channels.at(sample.channel);
    if(channel.projectedNodeIndex < 0 || channel.documentNodeIndex < 0)
      throw std::invalid_argument("Unmapped animation channel");
    const auto index = static_cast<uint32_t>(channel.projectedNodeIndex);
    auto& node = edit(index);
    if(asset.nodes.at(index).sourceNodeIndex != static_cast<uint32_t>(channel.documentNodeIndex))
      throw std::invalid_argument("Stale animation mapping");
    checkFinite(sample.value);
    const auto& v = sample.value;
    if(channel.path == "translation") node.translation = glm::vec3(v);
    else if(channel.path == "scale") node.scale = glm::vec3(v);
    else if(channel.path == "rotation") node.rotation = rotation(glm::quat(v.w, v.x, v.y, v.z));
    else throw std::invalid_argument("Unsupported runtime animation path");
  }

}
} // namespace

void RuntimeSceneIndex::bind(const SceneAsset& asset, const SceneUploadPlan& plan)
{
  if(plan.transforms.worldTransforms.size() != asset.nodes.size())
    throw std::invalid_argument("Runtime world transform count mismatch");
  m_world = plan.transforms.worldTransforms;
  m_instances.clear();
  m_instances.resize(asset.nodes.size());
  m_applyRoot.assign(asset.nodes.size(), false);
  m_identities.resize(asset.nodes.size());
  m_parents.resize(asset.nodes.size());
  m_materialCount = asset.materials.size();
  for(size_t i = 0; i < asset.nodes.size(); ++i) {
    m_identities[i] = asset.nodes[i].runtimeIdentity;
    m_parents[i] = asset.nodes[i].parent;
  }
  for(size_t i = 0; i < asset.rootNodes.size(); ++i)
    m_applyRoot.at(asset.rootNodes[i]) = i >= asset.sceneRootTransformApplyToRoot.size()
                                      || asset.sceneRootTransformApplyToRoot[i] != 0;
  for(const auto& instance : plan.instances.instances)
    m_instances.at(instance.nodeIndex).push_back(instance.instanceIndex);
}

RuntimeScenePatch RuntimeSceneIndex::prepare(const SceneAsset& asset, RuntimeSceneUpdate update) const
{
  if(asset.nodes.size() != m_world.size() || asset.materials.size() != m_materialCount)
    throw std::invalid_argument("Runtime projection size changed");
  RuntimeScenePatch patch;
  auto edit = [&](uint32_t i) -> RuntimeNodePose& {
    const auto& n = asset.nodes.at(i);
    if(n.runtimeIdentity != m_identities[i] || n.parent != m_parents[i])
      throw std::invalid_argument("Runtime node mapping changed");
    return patch.poses.try_emplace(i, RuntimeNodePose{n.translation, n.rotation, n.scale,
                                                     n.localTransform, m_world[i]}).first->second;
  };
  applyInputs(asset, update, edit, [&](const RuntimeMaterialUpdate& delta) {
    auto [it, inserted] = patch.materials.try_emplace(delta.material, delta);
    if(!inserted) {
      const auto previous = it->second.emissive;
      it->second = delta;
      if(!delta.emissive) it->second.emissive = previous;
    }
  });

  // Expand the union of affected subtrees once, then evaluate parents first.
  std::vector<uint32_t> work;
  for(const auto& entry : patch.poses) work.push_back(entry.first);
  for(size_t i = 0; i < work.size(); ++i) {
    for(uint32_t child : asset.nodes[work[i]].children) {
      if(asset.nodes.at(child).parent != static_cast<int32_t>(work[i]))
        throw std::invalid_argument("Runtime child mapping changed");
      if(!patch.poses.contains(child)) {
        edit(child);
        work.push_back(child);
      }
    }
  }
  work.clear();
  for(const auto& [index, pose] : patch.poses) {
    const auto parent = m_parents[index];
    if(parent < 0 || !patch.poses.contains(static_cast<uint32_t>(parent)))
      work.push_back(index);
  }
  for(size_t i = 0; i < work.size(); ++i) {
    const auto index = work[i];
    auto& pose = patch.poses.at(index);
    const auto parent = m_parents[index];
    auto base = m_applyRoot[index] ? asset.sceneRootTransform.matrix : glm::mat4(1);
    if(parent >= 0) {
      const auto key = static_cast<uint32_t>(parent);
      base = patch.poses.contains(key) ? patch.poses.at(key).world : m_world.at(key);
    }
    pose.local = glm::translate(glm::mat4(1), pose.translation)
               * glm::mat4_cast(pose.rotation) * glm::scale(glm::mat4(1), pose.scale);
    pose.world = base * pose.local;
    for(int column = 0; column < 4; ++column) checkFinite(pose.world[column]);
    for(auto child : asset.nodes[index].children) work.push_back(child);
    if(work.size() > patch.poses.size()) throw std::invalid_argument("Duplicate runtime child");
  }
  if(work.size() != patch.poses.size()) throw std::invalid_argument("Invalid runtime hierarchy");
  return patch;
}

void RuntimeSceneIndex::publish(SceneAsset& asset, const RuntimeScenePatch& patch) noexcept
{
  for(const auto& [index, pose] : patch.poses) {
    auto& node = asset.nodes[index];
    node.translation = pose.translation;
    node.rotation = pose.rotation;
    node.scale = pose.scale;
    node.localTransform = pose.local;
    node.worldTransform = m_world[index] = pose.world;
  }
  for(const auto& entry : patch.materials) assignMaterial(asset, entry.second);
}

RuntimeSceneCandidate prepareRuntimeScene(SceneAsset asset, RuntimeSceneUpdate update)
{
  const auto validation = validateSceneAssetView(makeSceneAssetView(asset));
  if(!validation.valid)
    throw std::invalid_argument(validation.error);
  applyInputs(asset, update, [&](uint32_t index) -> SceneNode& { return asset.nodes.at(index); },
              [&](const RuntimeMaterialUpdate& delta) { assignMaterial(asset, delta); });
  for(auto& node : asset.nodes) {
    checkFinite(node.translation);
    checkFinite(node.scale);
    node.localTransform = glm::translate(glm::mat4(1), node.translation)
                        * glm::mat4_cast(node.rotation) * glm::scale(glm::mat4(1), node.scale);
  }
  auto view = makeSceneAssetView(asset);
  auto plan = SceneUploadPlanner{}.build(view).plan;
  auto result = SceneUploadPlanner::validate(view, plan);
  if(!result.valid)
    throw std::invalid_argument(result.error);
  for(size_t i = 0; i < asset.nodes.size(); ++i)
  {
    const auto& world = plan.transforms.worldTransforms.at(i);
    for(int column = 0; column < 4; ++column)
      checkFinite(world[column]);
    asset.nodes[i].worldTransform = world;
  }
  return {std::move(asset), std::move(plan)};
}
} // namespace demo
