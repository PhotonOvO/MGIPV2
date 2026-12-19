#include <mgif/scene_editor/GltfSource.h>

#include <filesystem>
#include <iostream>

int main(int argc, char** argv)
{
    using namespace demo::editor;
    if (argc != 2)
        return 1;

    const std::filesystem::path path(argv[1]);
    ValidatedGltfSource source;
    if (auto failure = GltfSourceReader::readValidated(path, source))
    {
        std::cerr << failure->message << '\n';
        return 2;
    }
    if (!source.model || !source.validation.valid() || source.format != GltfDocumentFormat::ascii ||
        !source.dependencies.empty() || !std::filesystem::equivalent(path, source.path))
        return 3;

    const auto* original = source.model.get();
    GltfLoadOptions options;
    options.limits.maxSourceBytes = 1;
    const auto error = GltfSourceReader::readValidated(path, source, options);
    if (!error || error->code != GltfLoadError::sourceTooLarge || source.model.get() != original)
        return 4;

    options = {};
    options.limits.maxNodes = 0;
    const auto rejected = GltfSourceReader::readValidated(path, source, options);
    if (!rejected || rejected->code != GltfLoadError::validationFailed ||
        rejected->validation.valid() || source.model.get() != original)
        return 5;
    return 0;
}
