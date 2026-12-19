#include <mgif/scene_editor/GltfSource.h>
#include <tiny_gltf.h>
#include "GltfIoPaths.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstring>
#include <cstdint>
#include <fstream>
#include <limits>
#include <new>
#include <sstream>
#include <unordered_map>
#include <utility>
#include <vector>

namespace demo::editor {
namespace {

struct SecureReadState final
{
	std::filesystem::path root;
	EditorLimits limits;
	std::uint64_t aggregateBytes{0};
	GltfLoadError error{GltfLoadError::none};
	std::string message;
	std::unordered_map<std::string, std::uint64_t> readSizes;
};

void rememberFailure(SecureReadState& state, GltfLoadError error, std::string message)
{
	if(state.error == GltfLoadError::none)
	{
		state.error = error;
		state.message = std::move(message);
	}
}

[[nodiscard]] bool isContainedPath(
	const std::filesystem::path& root,
	const std::filesystem::path& candidate) noexcept
{
	const std::filesystem::path relative = candidate.lexically_relative(root);
	if(relative.empty() || relative.is_absolute() || relative.has_root_name() || relative.has_root_directory())
	{
		return false;
	}
	for(const std::filesystem::path& component : relative)
	{
		if(component == "..")
		{
			return false;
		}
	}
	return true;
}

[[nodiscard]] bool validateDecodedUri(
	const std::string& raw,
	std::string& decoded,
	std::string& error)
{
	if(raw.empty())
	{
		error = "external URI is empty";
		return false;
	}
	if(raw.find('\\') != std::string::npos || raw.find('?') != std::string::npos || raw.find('#') != std::string::npos)
	{
		error = "external URI contains a backslash, query, or fragment";
		return false;
	}
	if(!tinygltf::URIDecode(raw, &decoded, nullptr))
	{
		error = "external URI percent decoding failed";
		return false;
	}
	if(decoded.empty()
		|| decoded.find('\0') != std::string::npos
		|| decoded.find('\\') != std::string::npos
		|| decoded.find('?') != std::string::npos
		|| decoded.find('#') != std::string::npos)
	{
		error = "decoded external URI is empty or contains an unsafe character";
		return false;
	}

	std::filesystem::path relative;
	try
	{
		relative = pathFromUtf8(decoded);
	}
	catch(const std::filesystem::filesystem_error&)
	{
		error = "decoded external URI is not a valid filesystem path";
		return false;
	}
	if(relative.is_absolute() || relative.has_root_name() || relative.has_root_directory())
	{
		error = "absolute external URIs are not allowed";
		return false;
	}
	for(const std::filesystem::path& component : relative)
	{
		if(component == "..")
		{
			error = "external URI escapes the document directory";
			return false;
		}
		if(pathToUtf8(component).find(':') != std::string::npos)
		{
			error = "external URI schemes, drive names, and alternate streams are not allowed";
			return false;
		}
	}
	return true;
}

[[nodiscard]] std::uint64_t remainingAggregateBytes(const SecureReadState& state) noexcept
{
	return state.aggregateBytes >= state.limits.maxAggregateFileBytes
		? 0
		: state.limits.maxAggregateFileBytes - state.aggregateBytes;
}

[[nodiscard]] bool secureResolve(
	SecureReadState& state,
	const std::string& callbackPath,
	std::filesystem::path& resolved,
	bool requireExisting)
{
	std::filesystem::path candidate = pathFromUtf8(callbackPath);
	if(!candidate.is_absolute())
	{
		candidate = state.root / candidate;
	}

	std::error_code ec;
	resolved = requireExisting
		? canonicalIoPath(candidate, ec)
		: weaklyCanonicalIoPath(candidate, ec);
	if(ec)
	{
		rememberFailure(state,
		                GltfLoadError::dependencyUnavailable,
		                "cannot resolve external dependency: " + pathToUtf8(candidate));
		return false;
	}
	if(!isContainedPath(state.root, resolved))
	{
		rememberFailure(state,
		                GltfLoadError::unsafeDependency,
		                "external dependency resolves outside the document directory: " + pathToUtf8(resolved));
		return false;
	}
	if(requireExisting && (!std::filesystem::is_regular_file(filesystemIoPath(resolved), ec) || ec))
	{
		rememberFailure(state,
		                GltfLoadError::dependencyUnavailable,
		                "external dependency is not a regular file: " + pathToUtf8(resolved));
		return false;
	}
	return true;
}

[[nodiscard]] bool secureFileExists(const std::string& path, void* userData)
{
	auto& state = *static_cast<SecureReadState*>(userData);
	std::filesystem::path resolved;
	return secureResolve(state, path, resolved, true);
}

[[nodiscard]] std::string secureExpandPath(const std::string& path, void*)
{
	return path;
}

[[nodiscard]] bool secureGetFileSize(
	std::size_t* sizeOut,
	std::string* errorOut,
	const std::string& path,
	void* userData)
{
	auto& state = *static_cast<SecureReadState*>(userData);
	std::filesystem::path resolved;
	if(sizeOut == nullptr || !secureResolve(state, path, resolved, true))
	{
		if(errorOut != nullptr)
		{
			*errorOut = state.message;
		}
		return false;
	}
	std::error_code ec;
	const std::uintmax_t fileSize = std::filesystem::file_size(filesystemIoPath(resolved), ec);
	if(ec
		|| fileSize > state.limits.maxExternalFileBytes
		|| fileSize > remainingAggregateBytes(state)
		|| fileSize > std::numeric_limits<std::size_t>::max())
	{
		rememberFailure(state,
		                GltfLoadError::dependencyTooLarge,
		                "external dependency exceeds the configured file or aggregate byte limit: " + pathToUtf8(resolved));
		if(errorOut != nullptr)
		{
			*errorOut = state.message;
		}
		return false;
	}
	*sizeOut = static_cast<std::size_t>(fileSize);
	return true;
}

[[nodiscard]] bool readExactFile(
	const std::filesystem::path& path,
	std::uint64_t maximumBytes,
	std::vector<unsigned char>& output,
	std::string& error)
{
	std::error_code ec;
	const std::uintmax_t fileSize = std::filesystem::file_size(filesystemIoPath(path), ec);
	if(ec)
	{
		error = "cannot determine file size: " + pathToUtf8(path);
		return false;
	}
	if(fileSize == 0 || fileSize > maximumBytes
		|| fileSize > static_cast<std::uintmax_t>(std::numeric_limits<std::size_t>::max())
		|| fileSize > static_cast<std::uintmax_t>(std::numeric_limits<std::streamsize>::max()))
	{
		error = "file is empty or exceeds its configured byte limit: " + pathToUtf8(path);
		return false;
	}

	output.resize(static_cast<std::size_t>(fileSize));
	std::ifstream stream(filesystemIoPath(path), std::ios::binary);
	if(!stream)
	{
		error = "cannot open file for reading: " + pathToUtf8(path);
		return false;
	}
	stream.read(reinterpret_cast<char*>(output.data()), static_cast<std::streamsize>(output.size()));
	if(stream.gcount() != static_cast<std::streamsize>(output.size()) || stream.bad())
	{
		error = "short or failed read: " + pathToUtf8(path);
		output.clear();
		return false;
	}
	if(stream.peek() != std::char_traits<char>::eof())
	{
		error = "file changed while it was being read: " + pathToUtf8(path);
		output.clear();
		return false;
	}
	return true;
}

[[nodiscard]] bool secureReadWholeFile(
	std::vector<unsigned char>* output,
	std::string* errorOut,
	const std::string& path,
	void* userData)
{
	auto& state = *static_cast<SecureReadState*>(userData);
	std::filesystem::path resolved;
	if(output == nullptr || !secureResolve(state, path, resolved, true))
	{
		if(errorOut != nullptr)
		{
			*errorOut = state.message;
		}
		return false;
	}

	std::string readError;
	const std::uint64_t maximumBytes = std::min(
		state.limits.maxExternalFileBytes,
		remainingAggregateBytes(state));
	if(!readExactFile(resolved, maximumBytes, *output, readError))
	{
		std::error_code sizeError;
		const std::uintmax_t fileSize = std::filesystem::file_size(filesystemIoPath(resolved), sizeError);
		const GltfLoadError loadError = !sizeError && fileSize > maximumBytes
			? GltfLoadError::dependencyTooLarge
			: GltfLoadError::dependencyUnavailable;
		rememberFailure(state, loadError, std::move(readError));
		if(errorOut != nullptr)
		{
			*errorOut = state.message;
		}
		return false;
	}
	const std::uint64_t bytes = static_cast<std::uint64_t>(output->size());
	if(bytes > remainingAggregateBytes(state))
	{
		output->clear();
		rememberFailure(state, GltfLoadError::dependencyTooLarge, "aggregate external dependency bytes exceed the configured limit");
		if(errorOut != nullptr)
		{
			*errorOut = state.message;
		}
		return false;
	}
	state.aggregateBytes += bytes;
	state.readSizes[pathToUtf8(resolved)] = bytes;
	return true;
}

[[nodiscard]] bool rejectWrite(
	std::string* errorOut,
	const std::string&,
	const std::vector<unsigned char>&,
	void*)
{
	if(errorOut != nullptr)
	{
		*errorOut = "document loading does not permit filesystem writes";
	}
	return false;
}

[[nodiscard]] bool secureDecodeUri(
	const std::string& raw,
	std::string* decoded,
	void* userData)
{
	auto& state = *static_cast<SecureReadState*>(userData);
	std::string localDecoded;
	std::string error;
	if(decoded == nullptr || !validateDecodedUri(raw, localDecoded, error))
	{
		rememberFailure(state, GltfLoadError::unsafeDependency, std::move(error));
		return false;
	}
	*decoded = std::move(localDecoded);
	return true;
}

[[nodiscard]] bool isDataUri(std::string_view uri) noexcept
{
	return uri.starts_with("data:");
}

[[nodiscard]] bool addDependency(
	SecureReadState& state,
	GltfDependencyKind kind,
	std::size_t objectIndex,
	const std::string& uri,
	std::vector<GltfDependency>& output)
{
	if(uri.empty() || isDataUri(uri))
	{
		return true;
	}
	if(output.size() >= state.limits.maxDependencies)
	{
		rememberFailure(state, GltfLoadError::validationFailed, "dependency count exceeds configured limit");
		return false;
	}
	std::string decoded;
	std::string error;
	if(!validateDecodedUri(uri, decoded, error))
	{
		rememberFailure(state, GltfLoadError::unsafeDependency, std::move(error));
		return false;
	}
	std::filesystem::path resolved;
	if(!secureResolve(state, pathToUtf8(state.root / pathFromUtf8(decoded)), resolved, true))
	{
		return false;
	}
	const auto readIt = state.readSizes.find(pathToUtf8(resolved));
	if(readIt == state.readSizes.end())
	{
		rememberFailure(state,
		                GltfLoadError::dependencyUnavailable,
		                "TinyGLTF did not load external dependency: " + pathToUtf8(resolved));
		return false;
	}
	output.push_back(GltfDependency{kind, objectIndex, uri, std::move(resolved), readIt->second});
	return true;
}


GltfSourceError failure(GltfLoadError code, std::string message,
                        std::string warnings = {}, GltfValidationReport validation = {})
{
    return {code, std::move(message), std::move(warnings), std::move(validation)};
}
} // namespace

std::vector<std::filesystem::path> dependencyPaths(const std::filesystem::path& sourcePath,
                                                 std::span<const GltfDependency> source)
{
    std::vector<std::filesystem::path> dependencies;
    dependencies.reserve(source.size());
    for(const auto& dependency : source)
        dependencies.push_back(dependency.resolvedPath.empty()
            ? std::filesystem::path(dependency.uri)
            : dependency.resolvedPath.lexically_relative(sourcePath.parent_path()));
    return dependencies;
}

ValidatedGltfSource::ValidatedGltfSource() = default;
ValidatedGltfSource::~ValidatedGltfSource() = default;

std::optional<GltfSourceError> GltfSourceReader::readValidated(
	const std::filesystem::path& sourcePath, ValidatedGltfSource& output,
	const GltfLoadOptions& options)
{
	try
	{
		std::error_code ec;
		const std::filesystem::path canonicalSource = canonicalIoPath(sourcePath, ec);
		if(ec || !std::filesystem::is_regular_file(filesystemIoPath(canonicalSource), ec) || ec)
		{
			return failure(GltfLoadError::sourceUnavailable, "source is not an accessible regular file");
		}

		const std::string extension = lowerExtension(canonicalSource);
		const bool binary = extension == ".glb";
		if(!binary && extension != ".gltf")
		{
			return failure(GltfLoadError::unsupportedFormat, "only .gltf and .glb sources are supported");
		}

		std::vector<unsigned char> sourceBytes;
		std::string sourceError;
		if(!readExactFile(canonicalSource, options.limits.maxSourceBytes, sourceBytes, sourceError))
		{
			return failure(GltfLoadError::sourceTooLarge, std::move(sourceError));
		}
		if(sourceBytes.size() > std::numeric_limits<unsigned int>::max())
		{
			return failure(GltfLoadError::sourceTooLarge, "source exceeds TinyGLTF's bounded memory parser range");
		}
		const bool hasGlbMagic = sourceBytes.size() >= 4
			&& sourceBytes[0] == 'g' && sourceBytes[1] == 'l'
			&& sourceBytes[2] == 'T' && sourceBytes[3] == 'F';
		if(binary != hasGlbMagic)
		{
			return failure(GltfLoadError::invalidContainer, "source suffix and glTF container magic disagree");
		}

		EditorFaultInjector* injector = options.faultInjector;
		if(injector != nullptr && injector->shouldFail(EditorFaultPoint::parse))
		{
			return failure(GltfLoadError::injectedFailure, "parse fault injected");
		}
		if(injector != nullptr && injector->shouldFail(EditorFaultPoint::allocation))
		{
			return failure(GltfLoadError::injectedFailure, "allocation fault injected");
		}

		auto model = std::make_unique<tinygltf::Model>();
		SecureReadState readState{
			canonicalSource.parent_path(),
			options.limits,
		};

		tinygltf::TinyGLTF loader;
		loader.SetParseStrictness(tinygltf::ParseStrictness::Strict);
		loader.SetImagesAsIs(true);
		loader.SetStoreOriginalJSONForExtrasAndExtensions(true);
		loader.SetMaxExternalFileSize(static_cast<std::size_t>(std::min<std::uint64_t>(
			options.limits.maxExternalFileBytes,
			std::numeric_limits<std::size_t>::max())));

		std::string callbackError;
		if(!loader.SetURICallbacks(tinygltf::URICallbacks{
			.encode = nullptr,
			.decode = &secureDecodeUri,
			.user_data = &readState,
		}, &callbackError)
			|| !loader.SetFsCallbacks(tinygltf::FsCallbacks{
				.FileExists = &secureFileExists,
				.ExpandFilePath = &secureExpandPath,
				.ReadWholeFile = &secureReadWholeFile,
				.WriteWholeFile = &rejectWrite,
				.GetFileSizeInBytes = &secureGetFileSize,
				.user_data = &readState,
			}, &callbackError))
		{
			return failure(GltfLoadError::internalError, "failed to install bounded TinyGLTF callbacks: " + callbackError);
		}

		std::string parseError;
		std::string warnings;
		const std::string baseDirectory = pathToUtf8(readState.root) + "/";
		const bool parsed = binary
			? loader.LoadBinaryFromMemory(model.get(),
			                              &parseError,
			                              &warnings,
			                              sourceBytes.data(),
			                              static_cast<unsigned int>(sourceBytes.size()),
			                              baseDirectory)
			: loader.LoadASCIIFromString(model.get(),
			                             &parseError,
			                             &warnings,
			                             reinterpret_cast<const char*>(sourceBytes.data()),
			                             static_cast<unsigned int>(sourceBytes.size()),
			                             baseDirectory);
		if(readState.error != GltfLoadError::none)
		{
			return failure(readState.error, readState.message, std::move(warnings));
		}
		if(!parsed || !parseError.empty())
		{
			return failure(GltfLoadError::parseFailed,
			               parseError.empty() ? "TinyGLTF rejected the source" : std::move(parseError),
			               std::move(warnings));
		}

		if(injector != nullptr && injector->shouldFail(EditorFaultPoint::postParseValidation))
		{
			return failure(GltfLoadError::injectedFailure, "post-parse validation fault injected", std::move(warnings));
		}

		GltfValidationReport validation = GltfValidator::validateModel(*model, options.limits);
		if(!validation.valid())
		{
			std::string reason = "parsed glTF failed bounded document validation";
			if(!validation.issues().empty())
			{
				const auto& issue = validation.issues().front();
				reason += " at " + issue.path + ": " + issue.message;
			}
			return failure(GltfLoadError::validationFailed,
			               std::move(reason),
			               std::move(warnings),
			               std::move(validation));
		}

		std::vector<GltfDependency> dependencies;
		std::uint64_t dependencyCapacity = 0;
		if(!editorCheckedAdd(model->buffers.size(), model->images.size(), dependencyCapacity))
		{
			return failure(GltfLoadError::validationFailed, "dependency collection count overflows", std::move(warnings));
		}
		dependencies.reserve(static_cast<std::size_t>(std::min<std::uint64_t>(
			dependencyCapacity,
			options.limits.maxDependencies)));
		for(std::size_t index = 0; index < model->buffers.size(); ++index)
		{
			if(!addDependency(readState, GltfDependencyKind::buffer, index, model->buffers[index].uri, dependencies))
			{
				return failure(readState.error, readState.message, std::move(warnings));
			}
		}
		for(std::size_t index = 0; index < model->images.size(); ++index)
		{
			if(!addDependency(readState, GltfDependencyKind::image, index, model->images[index].uri, dependencies))
			{
				return failure(readState.error, readState.message, std::move(warnings));
			}
		}
		if(dependencies.size() > options.limits.maxDependencies)
		{
			return failure(GltfLoadError::validationFailed, "dependency count exceeds configured limit", std::move(warnings));
		}

		output.path = canonicalSource;
		output.format = binary ? GltfDocumentFormat::binary : GltfDocumentFormat::ascii;
		output.dependencies = std::move(dependencies);
		output.warnings = std::move(warnings);
		output.validation = std::move(validation);
		output.model = std::move(model);
		return std::nullopt;
	}
	catch(const std::bad_alloc&)
	{
		return failure(GltfLoadError::allocationFailed, "allocation failed while parsing glTF");
	}
	catch(const std::exception& exception)
	{
		return failure(GltfLoadError::internalError, exception.what());
	}
	catch(...)
	{
		return failure(GltfLoadError::internalError, "unknown glTF parse failure");
	}
}

} // namespace demo::editor
