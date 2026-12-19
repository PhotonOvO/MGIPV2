#include "scene/RuntimeSceneUpdate.h"
#include "render/RenderThread.h"

#include <glm/gtc/matrix_transform.hpp>
#include <stdexcept>

int main()
{
  demo::SceneAsset asset;
  asset.nodes.resize(3);
  asset.nodes[0].children = {1};
  asset.nodes[0].runtimeIdentity = 17;
  asset.nodes[1].parent = 0;
  asset.nodes[1].sourceNodeIndex = 9;
  asset.rootNodes = {0, 2};
  asset.sceneRootTransformApplyToRoot = {1, 0};
  asset.sceneRootTransform.matrix = glm::translate(glm::mat4(1), glm::vec3(4, 0, 0));
  asset.materials.emplace_back();
  asset.animations.emplace_back();
  asset.animations[0].channels.push_back({9, 1, 0, "translation"});
  asset.animations[0].samplers.emplace_back();
  demo::RuntimeNodeUpdate nodes[] = {{0, 17, glm::vec3(1, 0, 0)}};
  const demo::RuntimeAnimationSample samples[] = {{0, 0, glm::vec4(0, 2, 0, 0)}};
  const demo::RuntimeMaterialUpdate materials[] = {{0, glm::vec4(1), 0.25f, 0.5f}};
  const auto candidate = demo::prepareRuntimeScene(asset, {nodes, materials, samples});
  if(candidate.asset.nodes[1].worldTransform[3] != glm::vec4(5, 2, 0, 1)
     || candidate.asset.materials[0].metallicFactor != 0.25f
     || asset.nodes[0].translation.x != 0 || asset.materials[0].metallicFactor != 1)
    return 1;
  demo::RuntimeSceneIndex index;
  const auto baseline = demo::prepareRuntimeScene(asset);
  index.bind(asset, baseline.plan);
  auto sparse = index.prepare(asset, {nodes, materials, samples});
  if(sparse.poses.size() != 2 || sparse.poses.contains(2) ||
     sparse.poses.at(1).world != candidate.asset.nodes[1].worldTransform ||
     asset.nodes[0].translation.x != 0 || asset.materials[0].metallicFactor != 1) return 7;
  index.publish(asset, sparse);
  const demo::RuntimeAnimationSample childOnly[] = {{0, 0, glm::vec4(0, 3, 0, 0)}};
  auto childPatch = index.prepare(asset, {{}, {}, childOnly});
  if(childPatch.poses.size() != 1 || childPatch.poses.at(1).world[3] != glm::vec4(5, 3, 0, 1)) return 8;
  index.publish(asset, childPatch);
  const demo::RuntimeMaterialUpdate repeated[] = {materials[0], {0, glm::vec4(1), 0.6f, 0.7f}};
  const auto factors = index.prepare(asset, {{}, repeated, {}});
  if(!factors.poses.empty() || factors.materials.size() != 1 ||
     factors.materials.at(0).roughness != 0.7f) return 9;
  const demo::RuntimeNodeUpdate otherRoot[] = {{2, 0, glm::vec3(1, 0, 0)}};
  if(index.prepare(asset, {otherRoot, {}, {}}).poses.at(2).world[3].x != 1) return 10;
  const demo::RuntimeMaterialUpdate invalid[] = {{0, glm::vec4(1), -1, 1}};
  try {
    (void)index.prepare(asset, {otherRoot, invalid, {}});
    return 11;
  } catch(const std::invalid_argument&) {}
  if(asset.nodes[2].translation.x != 0) return 12;
  const demo::RuntimeMaterialUpdate light[] = {
    {0, glm::vec4(1), 0.1f, 0.2f, glm::vec3(4, 2, 1)}, materials[0]};
  const auto lightPatch = index.prepare(asset, {{}, light, {}});
  index.publish(asset, lightPatch);
  if(asset.materials[0].emissiveFactor != glm::vec3(4, 2, 1) ||
     asset.materials[0].roughnessFactor != materials[0].roughness) return 13;
  const demo::RuntimeMaterialUpdate negative[] = {
    {0, glm::vec4(1), 0.1f, 0.2f, glm::vec3(-1, 0, 0)}};
  try {
    (void)index.prepare(asset, {{}, negative, {}});
    return 14;
  } catch(const std::invalid_argument&) {}
  nodes[0].runtimeIdentity = 18;
  try {
    (void)demo::prepareRuntimeScene(asset, {nodes, {}, {}});
    return 2;
  } catch(const std::invalid_argument&) {}
  asset.animations[0].channels[0].documentNodeIndex = 8;
  try {
    (void)demo::prepareRuntimeScene(asset, {{}, {}, samples});
    return 3;
  } catch(const std::invalid_argument&) {}

  demo::RenderThread worker;
  worker.start();
  worker.submit([] { throw std::runtime_error("worker failure"); });
  try {
    worker.waitIdle();
    return 4;
  } catch(const std::runtime_error&) {}
  int drained = 0;
  worker.submit([&] { ++drained; });
  worker.stop();
  if(drained != 1) return 5;
  try {
    worker.submit([] {});
    return 6;
  } catch(const std::logic_error&) {}
  worker.start();
  worker.submit([&] { worker.waitIdle(); });
  try {
    worker.waitIdle();
    return 7;
  } catch(const std::logic_error&) {}
  worker.submit([] { throw std::runtime_error("failure during drain"); });
  worker.stop();
  try {
    worker.waitIdle();
    return 8;
  } catch(const std::runtime_error&) {}
  return 0;
}
