#include <mgif/scene_editor/SceneRuntimeMapping.h>
#include <mgif/scene_editor/SceneChangeCanonicalizer.h>

#include <mgif/scene_editor/GltfDocument.h>

#include "../SceneAsset.h"
#include "../SceneAssetView.h"
#include <algorithm>
#include <array>
#include <span>
#include <tuple>
#include <type_traits>
#include <vector>

namespace demo::editor {
namespace {

[[nodiscard]] std::size_t kindIndex(EditorObjectKind kind) noexcept {
  return static_cast<std::size_t>(kind);
}

[[nodiscard]] std::size_t assetCapacity(const SceneAssetView &asset,
                                        EditorObjectKind kind) noexcept {
  switch (kind) {
  case EditorObjectKind::node:
    return asset.nodes.size();
  case EditorObjectKind::primitive:
    return asset.primitives.size();
  case EditorObjectKind::mesh:
    return asset.meshes.size();
  case EditorObjectKind::material:
    return asset.materials.size();
  case EditorObjectKind::image:
    return asset.textures.size();
  case EditorObjectKind::camera:
    return asset.cameras.size();
  case EditorObjectKind::light:
    return asset.lights.size();
  case EditorObjectKind::animation:
    return asset.animations.size();
  case EditorObjectKind::scene:
  case EditorObjectKind::texture:
  case EditorObjectKind::sampler:
  case EditorObjectKind::accessor:
  case EditorObjectKind::bufferView:
  case EditorObjectKind::buffer:
  case EditorObjectKind::skin:
  case EditorObjectKind::invalid:
  case EditorObjectKind::count:
    return 0;
  }
  return 0;
}

void setError(std::string *error, const char *message) {
  if (error != nullptr) {
    *error = message;
  }
}

[[nodiscard]] std::optional<StableSceneId>
stableActive(std::optional<SceneId> scene) noexcept {
  return scene ? std::optional<StableSceneId>{stableSceneId(scene->untyped())}
               : std::nullopt;
}

[[nodiscard]] bool validateProjectedCoordinate(
    const GltfDocument &document, const SceneAssetView &asset,
    EditorObjectId documentId, std::uint32_t sceneAssetIndex,
    std::string *error) {
  if (sceneAssetIndex >= assetCapacity(asset, documentId.kind)) {
    setError(error, "mapping SceneAsset coordinate is out of bounds");
    return false;
  }
  const auto sourceIndex = document.indexOf(documentId);
  if (!sourceIndex) {
    setError(error, "mapping stable ID has no document authority index");
    return false;
  }
  const std::uint64_t expectedIdentity =
      SceneRuntimeMapping::deriveProjectionIdentity(documentId);
  switch (documentId.kind) {
  case EditorObjectKind::node: {
    const SceneNode &node = asset.nodes[sceneAssetIndex];
    if (node.sourceNodeIndex != *sourceIndex) {
      setError(error, "node mapping source identity does not match");
      return false;
    }
    if (node.runtimeIdentity != expectedIdentity) {
      setError(error, "node runtime identity does not match its stable ID");
      return false;
    }
    return true;
  }
  case EditorObjectKind::primitive: {
    const auto typed = PrimitiveId::from(documentId);
    const auto address = typed ? document.primitiveAddress(*typed)
                               : std::nullopt;
    const ScenePrimitive &primitive = asset.primitives[sceneAssetIndex];
    if (!address || primitive.documentMeshIndex != address->meshIndex ||
        primitive.documentPrimitiveIndex != address->primitiveIndex) {
      setError(error, "primitive mapping source identity does not match");
      return false;
    }
    if (primitive.runtimeIdentity != expectedIdentity) {
      setError(error,
               "primitive runtime identity does not match its stable ID");
      return false;
    }
    return true;
  }
  case EditorObjectKind::mesh: {
    const SceneMesh &mesh = asset.meshes[sceneAssetIndex];
    if (mesh.sourceMeshIndex != *sourceIndex) {
      setError(error, "mesh mapping source identity does not match");
      return false;
    }
    if (mesh.runtimeIdentity != expectedIdentity) {
      setError(error, "mesh runtime identity does not match its stable ID");
      return false;
    }
    return true;
  }
  case EditorObjectKind::material:
  case EditorObjectKind::animation:
    if (sceneAssetIndex != *sourceIndex) {
      setError(error, "ordered projection coordinate does not match");
      return false;
    }
    return true;
  case EditorObjectKind::image:
    if (asset.textures[sceneAssetIndex].sourceImageIndex != *sourceIndex) {
      setError(error, "image projection source identity does not match");
      return false;
    }
    return true;
  case EditorObjectKind::camera: {
    const SceneCamera &camera = asset.cameras[sceneAssetIndex];
    if (camera.sourceCameraIndex != *sourceIndex) {
      setError(error, "camera mapping source identity does not match");
      return false;
    }
    if (camera.runtimeIdentity != expectedIdentity) {
      setError(error, "camera runtime identity does not match its stable ID");
      return false;
    }
    return true;
  }
  case EditorObjectKind::light: {
    const SceneLight &light = asset.lights[sceneAssetIndex];
    if (light.sourceLightIndex != *sourceIndex) {
      setError(error, "light mapping source identity does not match");
      return false;
    }
    if (light.runtimeIdentity != expectedIdentity) {
      setError(error, "light runtime identity does not match its stable ID");
      return false;
    }
    return true;
  }
  case EditorObjectKind::scene:
  case EditorObjectKind::texture:
  case EditorObjectKind::sampler:
  case EditorObjectKind::accessor:
  case EditorObjectKind::bufferView:
  case EditorObjectKind::buffer:
  case EditorObjectKind::skin:
  case EditorObjectKind::invalid:
  case EditorObjectKind::count:
    setError(error, "mapping kind has no renderer-facing coordinate");
    return false;
  }
  setError(error, "mapping kind is invalid");
  return false;
}

} // namespace

bool SceneRuntimeMapping::validate(const GltfDocument &document,
                                   const SceneAsset &asset,
                                   std::string *error) const {
  return validate(document, makeSceneAssetView(asset), error);
}

bool SceneRuntimeMapping::validate(const GltfDocument &document,
                                   const SceneAssetView &asset,
                                   std::string *error) const {
  const std::optional<SceneId> active = document.activeSceneId();
  const std::uint64_t rootSerial = active
                                       ? document.sceneRootTransformState(*active)
                                             .externalStateSerial
                                       : 0u;
  if (m_fence.authority != document.documentAuthority() ||
      m_fence.appliedDocumentRevision != document.revision() ||
      m_fence.activeScene != stableActive(active) ||
      m_fence.sceneActivationEpoch != document.sceneActivationEpoch() ||
      m_fence.rootExternalStateSerial != rootSerial ||
      !sceneDigestPresent(m_fence.projectionDigest) ||
      m_fence.mappingEpoch == 0u) {
    setError(error, "mapping fence does not match the document projection");
    return false;
  }

  std::size_t expectedEntries = 0;
  for (std::size_t kind = 1; kind < kindIndex(EditorObjectKind::count); ++kind) {
    expectedEntries +=
        document.objectCount(static_cast<EditorObjectKind>(kind));
  }
  if (m_entries.size() != expectedEntries) {
    setError(error, "mapping does not contain every live typed document ID");
    return false;
  }
  std::array<std::size_t, static_cast<std::size_t>(EditorObjectKind::count)>
      kindCounts{};
  for (const SceneRuntimeMappingEntry &item : m_entries) {
    if (!document.contains(item.documentId)) {
      setError(error, "mapping contains a stale or foreign document ID");
      return false;
    }
    ++kindCounts[kindIndex(item.documentId.kind)];
    if (item.sceneAssetIndex == kInvalidIndex) {
      continue;
    }
    const std::uint64_t expectedIdentity =
        deriveProjectionIdentity(item.documentId);
    if (item.projectionIdentity != expectedIdentity ||
        item.runtimeIndex != expectedIdentity) {
      setError(error,
               "mapping projection identity is not derived from its stable ID");
      return false;
    }
    if (!validateProjectedCoordinate(document, asset, item.documentId,
                                     item.sceneAssetIndex, error)) {
      return false;
    }
  }
  for (const SceneRuntimeMappingAlias &alias : m_aliases) {
    if (alias.kind != alias.documentId.kind ||
        !document.contains(alias.documentId)) {
      setError(error, "mapping alias contains stale, foreign, or mismatched data");
      return false;
    }
    const auto primary = entry(alias.documentId);
    if (!primary || primary->sceneAssetIndex == kInvalidIndex ||
        primary->projectionIdentity !=
            deriveProjectionIdentity(alias.documentId)) {
      setError(error, "mapping alias has no valid projected primary entry");
      return false;
    }
    if (!validateProjectedCoordinate(document, asset, alias.documentId,
                                     alias.sceneAssetIndex, error)) {
      return false;
    }
  }
  for (std::size_t kind = 1; kind < kindIndex(EditorObjectKind::count); ++kind) {
    if (kindCounts[kind] !=
        document.objectCount(static_cast<EditorObjectKind>(kind))) {
      setError(error, "mapping kind cardinality does not match the document");
      return false;
    }
  }
  const auto requireEveryCoordinate = [&](EditorObjectKind kind,
                                          std::size_t count) {
    for (std::size_t index = 0; index < count; ++index) {
      const auto owner =
          documentIdAt(kind, static_cast<std::uint32_t>(index));
      if (!owner) {
        setError(error,
                 "renderer-facing SceneAsset coordinate has no stable owner");
        return false;
      }
      if (!validateProjectedCoordinate(document, asset, *owner,
                                       static_cast<std::uint32_t>(index),
                                       error)) {
        return false;
      }
    }
    return true;
  };
  if (!requireEveryCoordinate(EditorObjectKind::node, asset.nodes.size()) ||
      !requireEveryCoordinate(EditorObjectKind::primitive,
                              asset.primitives.size()) ||
      !requireEveryCoordinate(EditorObjectKind::mesh, asset.meshes.size()) ||
      !requireEveryCoordinate(EditorObjectKind::material,
                              asset.materials.size()) ||
      !requireEveryCoordinate(EditorObjectKind::image, asset.textures.size()) ||
      !requireEveryCoordinate(EditorObjectKind::camera, asset.cameras.size()) ||
      !requireEveryCoordinate(EditorObjectKind::light, asset.lights.size()) ||
      !requireEveryCoordinate(EditorObjectKind::animation,
                              asset.animations.size())) {
    return false;
  }
  if (error != nullptr) {
    error->clear();
  }
  return true;
}

} // namespace demo::editor
