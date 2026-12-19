#include "GltfLoader.h"
#include "SceneCacheSerializer.h"
#include "../common/logger.h"
#include <mgif/scene_editor/GltfSource.h>
#include <tiny_gltf.h>
#include <utility>

namespace demo {
bool GltfLoader::load(const std::string& filepath, GltfModel& outModel) {
    GltfModel candidate;
    if(!loadCandidate(filepath, candidate)) {
        return false;
    }
    outModel = std::move(candidate);
    return true;
}


bool GltfLoader::loadCandidate(const std::string& filepath, GltfModel& outModel)
{
    editor::ValidatedGltfSource source;
    if(auto failure = editor::GltfSourceReader::readValidated(std::filesystem::path(filepath), source))
    {
        m_lastError = failure->message.empty() ? "Failed to load glTF" : failure->message;
        return false;
    }
    const auto dependencies = editor::dependencyPaths(source.path, source.dependencies);
    return decodeSource(*source.model, source.path, std::nullopt, dependencies, true, outModel);
}

bool GltfLoader::decodeSource(const tinygltf::Model& model, const std::filesystem::path& sourcePath,
                              std::optional<int> selectedScene, std::span<const std::filesystem::path> dependencies,
                              bool cacheable, GltfModel& outModel)
{
    m_lastError.clear();
    // Cache keys identify a file, not the active scene in an editor session.
    const int fileScene = model.defaultScene < 0 && !model.scenes.empty() ? 0 : model.defaultScene;
    if(cacheable && !sourcePath.empty() && (!selectedScene || *selectedScene == fileScene))
    {
        SceneCacheSerializer cache;
        const std::filesystem::path cachePath = cache.buildCachePath(sourcePath);
        GltfModel cached;
        if(cache.isCacheValid(cachePath, sourcePath) && cache.loadCache(cachePath, cached))
        {
            if(!describeSource(model, cached.metadata)) return false;
            outModel = std::move(cached);
            LOGI("[SceneCache] hit: loaded %s from %s", sourcePath.filename().string().c_str(),
                 cachePath.string().c_str());
            return true;
        }
        if(!decodeRuntime(model, sourcePath, selectedScene, dependencies, outModel))
        {
            return false;
        }
        if(cache.saveCache(cachePath, outModel, sourcePath))
        {
            LOGI("[SceneCache] miss: decoded %s and wrote cache %s",
                 sourcePath.filename().string().c_str(), cachePath.string().c_str());
        }
        else
        {
            LOGW("[SceneCache] decoded %s but failed to write cache: %s",
                 sourcePath.filename().string().c_str(), cache.getLastError().c_str());
        }
        return true;
    }
    return decodeRuntime(model, sourcePath, selectedScene, dependencies, outModel);
}
} // namespace demo
