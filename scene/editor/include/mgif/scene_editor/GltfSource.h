#pragma once

#include <mgif/scene_editor/EditorFaultInjection.h>
#include <mgif/scene_editor/EditorLimits.h>
#include <mgif/scene_editor/GltfValidator.h>

#include <cstddef>
#include <cstdint>
#include <span>
#include <filesystem>
#include <memory>
#include <optional>
#include <vector>
#include <string>
#include <string_view>

namespace demo::editor {

enum class GltfDocumentFormat : std::uint8_t
{
	ascii,
	binary
};

enum class GltfDependencyKind : std::uint8_t
{
	buffer,
	image
};

struct GltfDependency final
{
	GltfDependencyKind kind{GltfDependencyKind::buffer};
	std::size_t objectIndex{0};
	std::string uri;
	std::filesystem::path resolvedPath;
	std::uint64_t byteSize{0};
};

enum class GltfLoadError : std::uint8_t
{
	none = 0,
	unsupportedFormat,
	sourceUnavailable,
	sourceTooLarge,
	invalidContainer,
	unsafeDependency,
	dependencyUnavailable,
	dependencyTooLarge,
	parseFailed,
	validationFailed,
	injectedFailure,
	allocationFailed,
	internalError
};

struct GltfLoadOptions final
{
	EditorLimits limits{kDefaultEditorLimits};
	EditorFaultInjector* faultInjector{nullptr};
};

// Bounded file parse shared by runtime import and editor document creation.
// No editor IDs, command history or mutable document session are allocated here.
struct ValidatedGltfSource final
{
	ValidatedGltfSource();
	~ValidatedGltfSource();
	std::unique_ptr<tinygltf::Model> model;
	std::filesystem::path path;
	GltfDocumentFormat format{GltfDocumentFormat::ascii};
	std::vector<GltfDependency> dependencies;
	std::string warnings;
	GltfValidationReport validation;
};

struct GltfSourceError final
{
    GltfLoadError code;
    std::string message;
    std::string warnings;
    GltfValidationReport validation;
};

[[nodiscard]] std::vector<std::filesystem::path> dependencyPaths(
    const std::filesystem::path& sourcePath, std::span<const GltfDependency> source);

class GltfSourceReader final
{
public:
    // Consume output only on success.
    [[nodiscard]] static std::optional<GltfSourceError> readValidated(
        const std::filesystem::path& sourcePath, ValidatedGltfSource& output,
        const GltfLoadOptions& options = {});
};

} // namespace demo::editor
