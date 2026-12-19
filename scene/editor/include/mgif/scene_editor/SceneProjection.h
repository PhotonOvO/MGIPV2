#pragma once

#include <mgif/scene_editor/SceneProjectionOwnerCapability.h>
#include <mgif/scene_editor/GltfDocument.h>
#include <mgif/scene_editor/AnimationPlayback.h>
#include <mgif/scene_editor/EditorSelectionTypes.h>

#include "../../../../../scene/SceneAsset.h"

#include <cstdint>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <string>
#include <vector>

namespace demo::editor {

struct SceneAnimationPose final {
	std::uint32_t animationIndex{0};
	double time{0.0};
	bool loop{true};
	std::vector<AnimationTransformSample> transforms;
};

struct SceneProjectionOptions final
{
	bool computeSemanticHash{true};
	bool includeInvisible{true};
	bool buildMeshlets{false};
	bool keepRawVertexData{false};
	// Runtime-only material variant selection.  This never mutates the
	// GltfDocument authority or participates in document history.
	std::optional<std::uint32_t> activeVariant;
	// Runtime-only animation pose selection. The index is the document
	// animation index; time is sampled without mutating document authority.
	std::optional<std::uint32_t> activeAnimation;
	double animationTime{0.0};
	bool animationLoop{true};
	std::optional<SceneAnimationPose> animationPose;
	std::uint64_t baseMappingEpoch{0};
};

// Renderer-facing image payloads are indexed by SceneAsset coordinates, while
// editor commands address glTF texture and sampler objects.  Keep that
// relationship explicit so a non-identity texture->image layout, BasisU
// source, shared image, or color-space duplicate cannot fall back to a stable
// ID slot by accident.
struct SceneTextureProjectionBinding final
{
	StableSceneId textureId{};
	StableSceneId sourceImageId{};
	std::uint32_t sourceImageIndex{std::numeric_limits<std::uint32_t>::max()};
	std::uint32_t sceneAssetIndex{std::numeric_limits<std::uint32_t>::max()};
	std::uint32_t colorSceneAssetIndex{std::numeric_limits<std::uint32_t>::max()};
	std::uint32_t linearSceneAssetIndex{std::numeric_limits<std::uint32_t>::max()};
	std::int32_t samplerIndex{-1};
	std::optional<StableSceneId> samplerId;

	bool operator==(const SceneTextureProjectionBinding&) const = default;
};

struct SceneSamplerProjectionBinding final
{
	StableSceneId samplerId{};
	std::uint32_t textureUseCount{0};

	bool operator==(const SceneSamplerProjectionBinding&) const = default;
};

struct SceneProjectionNodeOccurrence final
{
	NodeId node;
	std::optional<NodeId> parent;
	std::uint32_t depth{0};

	auto operator<=>(const SceneProjectionNodeOccurrence&) const = default;
};

struct SceneProjectionPrimitiveOccurrence final
{
	PrimitiveOccurrenceKey key;
	std::uint32_t scenePrimitiveIndex{0};
	bool visible{false};

	auto operator<=>(const SceneProjectionPrimitiveOccurrence&) const = default;
};

struct SceneProjectionResult final
{
	SceneAsset asset;
	SceneRuntimeMapping mapping;
	SceneProjectionOwnerCapability ownerCapability;
	std::string semanticHash;
	std::string error;
	std::uint64_t documentRevision{0};
	std::uint64_t sceneActivationEpoch{0};
	std::uint64_t mappingEpoch{0};
	std::optional<StableSceneId> activeScene;
	SceneDigest documentDigest{};
	SceneDigest projectionDigest{};
	ImmutableSceneSnapshotRef immutableSnapshot;
	SceneRootTransformState sceneRootTransform{};
	std::vector<SceneTextureProjectionBinding> textureBindings;
	std::vector<SceneSamplerProjectionBinding> samplerBindings;
	std::vector<SceneProjectionNodeOccurrence> occurrenceNodes;
	std::vector<SceneProjectionPrimitiveOccurrence> primitiveOccurrences;
	std::optional<std::uint32_t> activeVariant;
	std::optional<std::uint32_t> activeAnimation;
	double animationTime{0.0};
	bool animationLoop{true};

	[[nodiscard]] bool succeeded() const noexcept
	{
		return error.empty() && ownerCapability.valid();
	}
	[[nodiscard]] explicit operator bool() const noexcept
	{
		return succeeded();
	}
};

namespace detail {
struct NodeNameProjectionDigestCache;

[[nodiscard]] std::optional<SceneProjectionResult>
reprojectMaterialParameters(const GltfDocument& document,
                      const SceneProjectionResult& previous,
                      const SceneMutationEvidence& evidence,
                      const SceneProjectionOptions& options) noexcept;

[[nodiscard]] std::optional<SceneProjectionResult>
reprojectNodeNameOnly(const GltfDocument& document,
	                  const SceneProjectionResult& previous,
	                  NodeId node,
	                  const SceneProjectionOptions& options,
	                  const NodeNameProjectionDigestCache& cached) noexcept;
} // namespace detail

class SceneProjection final
{
public:
	// Build a renderer-facing projection from the current document scene. The
	// document is read-only for the entire operation and remains the semantic
	// authority after return.
	[[nodiscard]] static SceneProjectionResult project(
		const GltfDocument& document,
		const SceneProjectionOptions& options = {});

	[[nodiscard]] static SceneProjectionResult build(
		const GltfDocument& document,
		const SceneProjectionOptions& options = {})
	{
		return project(document, options);
	}

	[[nodiscard]] static bool projectInto(
		const GltfDocument& document,
		SceneAsset& asset,
		SceneRuntimeMapping& mapping,
		std::string* error = nullptr,
		const SceneProjectionOptions& options = {});

	// Stable digest for the derived payload and mapping. It is intentionally
	// separate from GltfSemanticCompare::digest(document).
	[[nodiscard]] static std::string digest(
		const SceneAsset& asset,
		const SceneRuntimeMapping& mapping);

private:
	[[nodiscard]] static bool sealOwner(
		const GltfDocument& document, SceneProjectionResult& result) noexcept;

	friend std::optional<SceneProjectionResult>
	detail::reprojectMaterialParameters(const GltfDocument& document,
		const SceneProjectionResult& previous, const SceneMutationEvidence& evidence,
		const SceneProjectionOptions& options) noexcept;

	friend std::optional<SceneProjectionResult>
	detail::reprojectNodeNameOnly(
		const GltfDocument& document,
		const SceneProjectionResult& previous,
		NodeId node,
		const SceneProjectionOptions& options,
		const detail::NodeNameProjectionDigestCache& cached) noexcept;
};

} // namespace demo::editor
