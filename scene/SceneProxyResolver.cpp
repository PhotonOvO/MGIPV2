#include "SceneProxyResolver.h"

#include "SceneAssetView.h"
#include "TransformSystem.h"
#include "../common/logger.h"

#include <glm/gtc/constants.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/quaternion.hpp>
#include <json.hpp>
#include <stb_image.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <limits>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace demo {

namespace {

constexpr uint32_t kInterleavedVertexStride = 48u;

struct InterleavedVertex {
  glm::vec3 position{0.0f};
  glm::vec3 normal{0.0f, 1.0f, 0.0f};
  glm::vec2 uv{0.0f};
  glm::vec4 tangent{1.0f, 0.0f, 0.0f, 1.0f};
};
static_assert(sizeof(InterleavedVertex) == kInterleavedVertexStride);

struct MeshBuildInput {
  std::vector<InterleavedVertex> vertices;
  std::vector<uint32_t> indices;
  uint32_t materialIndex{0u};
  glm::mat4 exportTransform{1.0f};
  int32_t alphaMode{0};
  float alphaCutoff{0.5f};
};

struct ProxyExtras {
  std::string proxyType;
  bool hideProxy{true};
  nlohmann::json raw;
};

std::optional<ProxyExtras> parseProxyExtras(const std::string& extrasJson)
{
  if (extrasJson.empty()) {
    return std::nullopt;
  }

  nlohmann::json parsed;
  try {
    parsed = nlohmann::json::parse(extrasJson);
  } catch (...) {
    return std::nullopt;
  }
  if (!parsed.is_object()) {
    return std::nullopt;
  }

  // Support either flat Blender Custom Properties (`mgip_proxy_type`) or a
  // nested `mgip` object (`{"mgip": {"proxy_type": ...}}`).
  const nlohmann::json* obj = &parsed;
  if (auto it = parsed.find("mgip"); it != parsed.end() && it->is_object()) {
    obj = &(*it);
  }

  std::string proxyType;
  if (auto it = obj->find("mgip_proxy_type"); it != obj->end() && it->is_string()) {
    proxyType = it->get<std::string>();
  } else if (auto it2 = obj->find("proxy_type"); it2 != obj->end() && it2->is_string()) {
    proxyType = it2->get<std::string>();
  } else if (auto it3 = obj->find("kind"); it3 != obj->end() && it3->is_string()) {
    proxyType = it3->get<std::string>();
  }

  if (proxyType.empty()) {
    return std::nullopt;
  }

  bool hideProxy = true;
  if (auto it = obj->find("mgip_hide_proxy"); it != obj->end()) {
    if (it->is_boolean()) hideProxy = it->get<bool>();
    else if (it->is_number_integer()) hideProxy = it->get<int>() != 0;
  } else if (auto it2 = obj->find("hide_proxy"); it2 != obj->end()) {
    if (it2->is_boolean()) hideProxy = it2->get<bool>();
    else if (it2->is_number_integer()) hideProxy = it2->get<int>() != 0;
  }

  ProxyExtras result;
  result.proxyType = std::move(proxyType);
  result.hideProxy = hideProxy;
  result.raw = *obj;
  return result;
}

float readFloat(const nlohmann::json& obj, const char* key, const char* altKey, float fallback)
{
  for (const char* candidate : {key, altKey}) {
    if (!candidate) continue;
    auto it = obj.find(candidate);
    if (it != obj.end() && it->is_number()) {
      const float v = static_cast<float>(it->get<double>());
      if (std::isfinite(v)) return v;
    }
  }
  return fallback;
}

int readInt(const nlohmann::json& obj, const char* key, const char* altKey, int fallback)
{
  for (const char* candidate : {key, altKey}) {
    if (!candidate) continue;
    auto it = obj.find(candidate);
    if (it != obj.end() && it->is_number()) {
      return static_cast<int>(std::llround(it->get<double>()));
    }
  }
  return fallback;
}

bool readBool(const nlohmann::json& obj, const char* key, const char* altKey, bool fallback)
{
  for (const char* candidate : {key, altKey}) {
    if (!candidate) continue;
    auto it = obj.find(candidate);
    if (it != obj.end()) {
      if (it->is_boolean()) return it->get<bool>();
      if (it->is_number_integer()) return it->get<int>() != 0;
    }
  }
  return fallback;
}

std::string readString(const nlohmann::json& obj, const char* key, const char* altKey,
                       std::string_view fallback)
{
  for (const char* candidate : {key, altKey}) {
    if (!candidate) continue;
    auto it = obj.find(candidate);
    if (it != obj.end() && it->is_string()) {
      return it->get<std::string>();
    }
  }
  return std::string(fallback);
}

std::optional<glm::vec3> readVec3(const nlohmann::json& obj, const char* key, const char* altKey)
{
  for (const char* candidate : {key, altKey}) {
    if (!candidate) continue;
    auto it = obj.find(candidate);
    if (it != obj.end() && it->is_array() && it->size() >= 3u) {
      if ((*it)[0].is_number() && (*it)[1].is_number() && (*it)[2].is_number()) {
        return glm::vec3(
            static_cast<float>((*it)[0].get<double>()),
            static_cast<float>((*it)[1].get<double>()),
            static_cast<float>((*it)[2].get<double>()));
      }
    }
  }
  return std::nullopt;
}

// Compute world-space AABB for a proxy node from its attached proxy meshes
// (falling back to a [-1, 1] local box transformed by worldTransform if Empty).
void computeNodeWorldBounds(const SceneAsset& asset,
                            uint32_t nodeIndex,
                            const glm::mat4& worldTransform,
                            glm::vec3& outMin,
                            glm::vec3& outMax)
{
  glm::vec3 localMin(std::numeric_limits<float>::max());
  glm::vec3 localMax(std::numeric_limits<float>::lowest());
  bool hasMeshBounds = false;

  const SceneNode& node = asset.nodes[nodeIndex];
  for (const uint32_t meshIdx : node.meshRefs) {
    if (meshIdx < asset.meshes.size()) {
      localMin = glm::min(localMin, asset.meshes[meshIdx].localBoundsMin);
      localMax = glm::max(localMax, asset.meshes[meshIdx].localBoundsMax);
      hasMeshBounds = true;
    }
  }

  if (!hasMeshBounds) {
    localMin = glm::vec3(-1.0f, -1.0f, -1.0f);
    localMax = glm::vec3(1.0f, 1.0f, 1.0f);
  }

  const std::array<glm::vec3, 8> corners = {{
      {localMin.x, localMin.y, localMin.z},
      {localMin.x, localMin.y, localMax.z},
      {localMin.x, localMax.y, localMin.z},
      {localMin.x, localMax.y, localMax.z},
      {localMax.x, localMin.y, localMin.z},
      {localMax.x, localMin.y, localMax.z},
      {localMax.x, localMax.y, localMin.z},
      {localMax.x, localMax.y, localMax.z},
  }};

  outMin = glm::vec3(std::numeric_limits<float>::max());
  outMax = glm::vec3(std::numeric_limits<float>::lowest());
  for (const glm::vec3& c : corners) {
    const glm::vec3 w = glm::vec3(worldTransform * glm::vec4(c, 1.0f));
    outMin = glm::min(outMin, w);
    outMax = glm::max(outMax, w);
  }
}

// Deterministic 2D value noise + FBM for procedural terrain heights.
float hash2D(int ix, int iz, uint32_t seed)
{
  uint32_t h = static_cast<uint32_t>(ix) * 374761393u
             + static_cast<uint32_t>(iz) * 668265263u
             + seed * 1442695041u;
  h = (h ^ (h >> 13u)) * 1274126177u;
  h = h ^ (h >> 16u);
  return static_cast<float>(h & 0x00FFFFFFu) / static_cast<float>(0x01000000u);
}

float valueNoise2D(float x, float z, uint32_t seed)
{
  const int ix = static_cast<int>(std::floor(x));
  const int iz = static_cast<int>(std::floor(z));
  const float fx = x - static_cast<float>(ix);
  const float fz = z - static_cast<float>(iz);
  const float ux = fx * fx * (3.0f - 2.0f * fx);
  const float uz = fz * fz * (3.0f - 2.0f * fz);

  const float a = hash2D(ix, iz, seed);
  const float b = hash2D(ix + 1, iz, seed);
  const float c = hash2D(ix, iz + 1, seed);
  const float d = hash2D(ix + 1, iz + 1, seed);

  return glm::mix(glm::mix(a, b, ux), glm::mix(c, d, ux), uz);
}

float fbm2D(float x, float z, uint32_t seed)
{
  float sum = 0.0f;
  float amplitude = 0.5f;
  float freq = 1.0f;
  float norm = 0.0f;
  for (int octave = 0; octave < 5; ++octave) {
    sum += amplitude * valueNoise2D(x * freq, z * freq, seed + static_cast<uint32_t>(octave) * 97u);
    norm += amplitude;
    amplitude *= 0.5f;
    freq *= 2.03f;
  }
  return norm > 0.0f ? (sum / norm) : 0.0f;
}

struct HeightmapImage {
  int width{0};
  int height{0};
  std::vector<float> samples; // normalized [0, 1]

  [[nodiscard]] bool valid() const noexcept {
    return width > 1 && height > 1 &&
           samples.size() == static_cast<size_t>(width) * static_cast<size_t>(height);
  }

  [[nodiscard]] float sample(float u, float v) const noexcept
  {
    const float fu = std::clamp(u, 0.0f, 1.0f) * static_cast<float>(width - 1);
    const float fv = std::clamp(v, 0.0f, 1.0f) * static_cast<float>(height - 1);
    const int x0 = std::clamp(static_cast<int>(std::floor(fu)), 0, width - 1);
    const int y0 = std::clamp(static_cast<int>(std::floor(fv)), 0, height - 1);
    const int x1 = std::min(x0 + 1, width - 1);
    const int y1 = std::min(y0 + 1, height - 1);
    const float tx = fu - static_cast<float>(x0);
    const float ty = fv - static_cast<float>(y0);

    const float h00 = samples[static_cast<size_t>(y0) * width + x0];
    const float h10 = samples[static_cast<size_t>(y0) * width + x1];
    const float h01 = samples[static_cast<size_t>(y1) * width + x0];
    const float h11 = samples[static_cast<size_t>(y1) * width + x1];
    return glm::mix(glm::mix(h00, h10, tx), glm::mix(h01, h11, tx), ty);
  }
};

std::optional<HeightmapImage> loadHeightmapImage(const std::string& heightmapPath,
                                                 const std::string& sceneSourcePath,
                                                 std::vector<std::string>& warnings)
{
  if (heightmapPath.empty()) {
    return std::nullopt;
  }
  std::filesystem::path resolved(heightmapPath);
  if (resolved.is_relative() && !sceneSourcePath.empty()) {
    resolved = std::filesystem::path(sceneSourcePath).parent_path() / resolved;
  }
  if (!std::filesystem::exists(resolved)) {
    warnings.push_back("Terrain heightmap not found, using procedural FBM: " + resolved.string());
    return std::nullopt;
  }

  int w = 0;
  int h = 0;
  int channels = 0;
  unsigned char* pixels = stbi_load(resolved.string().c_str(), &w, &h, &channels, 1);
  if (!pixels || w < 2 || h < 2) {
    if (pixels) stbi_image_free(pixels);
    warnings.push_back("Failed to decode terrain heightmap, using procedural FBM: " + resolved.string());
    return std::nullopt;
  }

  HeightmapImage img;
  img.width = w;
  img.height = h;
  img.samples.resize(static_cast<size_t>(w) * static_cast<size_t>(h));
  for (size_t i = 0; i < img.samples.size(); ++i) {
    img.samples[i] = static_cast<float>(pixels[i]) / 255.0f;
  }
  stbi_image_free(pixels);
  return img;
}

struct TerrainField {
  float minX{0.0f};
  float maxX{0.0f};
  float minZ{0.0f};
  float maxZ{0.0f};
  uint32_t gridX{0u};
  uint32_t gridZ{0u};
  std::vector<float> heights;
  std::vector<glm::vec3> normals;

  [[nodiscard]] bool contains(float x, float z) const noexcept
  {
    return x >= minX && x <= maxX && z >= minZ && z <= maxZ;
  }

  bool sample(float x, float z, float& outY, glm::vec3& outNormal) const noexcept
  {
    if (!contains(x, z) || gridX < 2u || gridZ < 2u) {
      return false;
    }
    const float u = (maxX > minX) ? std::clamp((x - minX) / (maxX - minX), 0.0f, 1.0f) : 0.0f;
    const float v = (maxZ > minZ) ? std::clamp((z - minZ) / (maxZ - minZ), 0.0f, 1.0f) : 0.0f;
    const float fx = u * static_cast<float>(gridX - 1u);
    const float fz = v * static_cast<float>(gridZ - 1u);
    const uint32_t ix0 = std::min(static_cast<uint32_t>(std::floor(fx)), gridX - 1u);
    const uint32_t iz0 = std::min(static_cast<uint32_t>(std::floor(fz)), gridZ - 1u);
    const uint32_t ix1 = std::min(ix0 + 1u, gridX - 1u);
    const uint32_t iz1 = std::min(iz0 + 1u, gridZ - 1u);
    const float tx = fx - static_cast<float>(ix0);
    const float tz = fz - static_cast<float>(iz0);

    const size_t i00 = static_cast<size_t>(iz0) * gridX + ix0;
    const size_t i10 = static_cast<size_t>(iz0) * gridX + ix1;
    const size_t i01 = static_cast<size_t>(iz1) * gridX + ix0;
    const size_t i11 = static_cast<size_t>(iz1) * gridX + ix1;

    outY = glm::mix(glm::mix(heights[i00], heights[i10], tx),
                    glm::mix(heights[i01], heights[i11], tx), tz);
    const glm::vec3 n = glm::mix(glm::mix(normals[i00], normals[i10], tx),
                                 glm::mix(normals[i01], normals[i11], tx), tz);
    const float len = glm::length(n);
    outNormal = len > 1e-5f ? (n / len) : glm::vec3(0.0f, 1.0f, 0.0f);
    return true;
  }
};

struct AssetBuilderState {
  SceneAsset& asset;
  std::vector<uint8_t> vertexBytes;
  std::vector<uint8_t> indexBytes;
  bool payloadsCopied{false};

  explicit AssetBuilderState(SceneAsset& target) : asset(target) {}

  void ensureMutablePayloads()
  {
    if (payloadsCopied) {
      return;
    }
    vertexBytes.resize(asset.vertexPayload.size());
    if (!vertexBytes.empty()) {
      std::memcpy(vertexBytes.data(), asset.vertexPayload.data(), vertexBytes.size());
    }
    indexBytes.resize(asset.indexPayload.size());
    if (!indexBytes.empty()) {
      std::memcpy(indexBytes.data(), asset.indexPayload.data(), indexBytes.size());
    }
    payloadsCopied = true;
  }

  uint32_t addMaterial(const std::string& name,
                       const glm::vec4& baseColor,
                       float metallic,
                       float roughness,
                       bool doubleSided = false)
  {
    SceneMaterial mat{};
    mat.name = name;
    mat.baseColorFactor = baseColor;
    mat.metallicFactor = metallic;
    mat.roughnessFactor = roughness;
    mat.doubleSided = doubleSided;
    mat.alphaMode = 0;
    mat.alphaCutoff = 0.5f;
    const uint32_t index = static_cast<uint32_t>(asset.materials.size());
    asset.materials.push_back(std::move(mat));
    return index;
  }

  uint32_t appendMesh(const MeshBuildInput& input)
  {
    ensureMutablePayloads();

    const uint32_t vertexOffset = static_cast<uint32_t>(vertexBytes.size());
    const uint32_t indexOffset = static_cast<uint32_t>(indexBytes.size());
    const size_t vByteSize = input.vertices.size() * kInterleavedVertexStride;
    const size_t iByteSize = input.indices.size() * sizeof(uint32_t);

    vertexBytes.resize(vertexOffset + vByteSize);
    if (vByteSize > 0u) {
      std::memcpy(vertexBytes.data() + vertexOffset, input.vertices.data(), vByteSize);
    }
    indexBytes.resize(indexOffset + iByteSize);
    if (iByteSize > 0u) {
      std::memcpy(indexBytes.data() + indexOffset, input.indices.data(), iByteSize);
    }

    glm::vec3 boundsMin(std::numeric_limits<float>::max());
    glm::vec3 boundsMax(std::numeric_limits<float>::lowest());
    for (const InterleavedVertex& v : input.vertices) {
      boundsMin = glm::min(boundsMin, v.position);
      boundsMax = glm::max(boundsMax, v.position);
    }
    if (input.vertices.empty()) {
      boundsMin = glm::vec3(0.0f);
      boundsMax = glm::vec3(0.0f);
    }

    SceneMesh mesh{};
    mesh.vertexOffset = vertexOffset;
    mesh.vertexCount = static_cast<uint32_t>(input.vertices.size());
    mesh.indexOffset = indexOffset;
    mesh.indexCount = static_cast<uint32_t>(input.indices.size());
    mesh.materialIndex = input.materialIndex;
    mesh.localBoundsMin = boundsMin;
    mesh.localBoundsMax = boundsMax;
    mesh.alphaMode = input.alphaMode;
    mesh.alphaCutoff = input.alphaCutoff;
    mesh.exportTransform = input.exportTransform;
    mesh.localVisible = true;
    mesh.effectiveVisible = true;

    const uint32_t meshIndex = static_cast<uint32_t>(asset.meshes.size());
    asset.meshes.push_back(mesh);

    if (!asset.meshLodPayloads.empty()) {
      asset.meshLodPayloads.resize(asset.meshes.size());
    }
    if (!asset.meshletPayloads.empty()) {
      asset.meshletPayloads.resize(asset.meshes.size());
    }
    return meshIndex;
  }

  uint32_t appendRootNode(const std::string& name,
                          const std::vector<uint32_t>& meshRefs,
                          const glm::vec3& translation,
                          const glm::quat& rotation,
                          const glm::vec3& scale)
  {
    SceneNode node{};
    node.name = name;
    node.parent = -1;
    node.meshRefs = meshRefs;
    node.translation = translation;
    node.rotation = rotation;
    node.scale = scale;
    node.localTransform = glm::translate(glm::mat4(1.0f), translation)
                        * glm::mat4_cast(rotation)
                        * glm::scale(glm::mat4(1.0f), scale);
    node.worldTransform = node.localTransform;
    node.localVisible = true;
    node.effectiveVisible = true;

    const uint32_t nodeIndex = static_cast<uint32_t>(asset.nodes.size());
    asset.nodes.push_back(std::move(node));
    asset.rootNodes.push_back(nodeIndex);
    if (!asset.sceneRootTransformApplyToRoot.empty()) {
      asset.sceneRootTransformApplyToRoot.push_back(0u);
    }
    return nodeIndex;
  }

  void finalize()
  {
    if (payloadsCopied) {
      asset.vertexPayload = std::move(vertexBytes);
      asset.indexPayload = std::move(indexBytes);
    }
  }
};

// Append a tapered cone/frustum around +Y with outward CCW winding.
void appendFrustum(std::vector<InterleavedVertex>& vertices,
                   std::vector<uint32_t>& indices,
                   float yBottom,
                   float yTop,
                   float rBottom,
                   float rTop,
                   uint32_t segments,
                   float uScale = 1.0f)
{
  const uint32_t baseVertex = static_cast<uint32_t>(vertices.size());
  const float height = std::max(yTop - yBottom, 1e-4f);
  const float slope = (rBottom - rTop) / height;

  for (uint32_t s = 0u; s <= segments; ++s) {
    const float frac = static_cast<float>(s) / static_cast<float>(segments);
    const float angle = frac * glm::two_pi<float>();
    const float ca = std::cos(angle);
    const float sa = std::sin(angle);
    const glm::vec3 n = glm::normalize(glm::vec3(ca, slope, sa));
    const glm::vec4 tangent(-sa, 0.0f, ca, 1.0f);

    vertices.push_back(InterleavedVertex{
        .position = glm::vec3(rBottom * ca, yBottom, rBottom * sa),
        .normal = n,
        .uv = glm::vec2(frac * uScale, 0.0f),
        .tangent = tangent,
    });
    vertices.push_back(InterleavedVertex{
        .position = glm::vec3(rTop * ca, yTop, rTop * sa),
        .normal = n,
        .uv = glm::vec2(frac * uScale, 1.0f),
        .tangent = tangent,
    });
  }

  for (uint32_t s = 0u; s < segments; ++s) {
    const uint32_t b0 = baseVertex + s * 2u;
    const uint32_t t0 = b0 + 1u;
    const uint32_t b1 = b0 + 2u;
    const uint32_t t1 = b0 + 3u;
    // Outward CCW winding verified for (x = r*cos, z = r*sin).
    indices.push_back(b0);
    indices.push_back(t0);
    indices.push_back(b1);

    indices.push_back(b1);
    indices.push_back(t0);
    indices.push_back(t1);
  }

  // Bottom cap if open and large enough to be seen from below.
  if (rBottom > 0.08f) {
    const uint32_t centerIdx = static_cast<uint32_t>(vertices.size());
    vertices.push_back(InterleavedVertex{
        .position = glm::vec3(0.0f, yBottom, 0.0f),
        .normal = glm::vec3(0.0f, -1.0f, 0.0f),
        .uv = glm::vec2(0.5f, 0.5f),
        .tangent = glm::vec4(1.0f, 0.0f, 0.0f, 1.0f),
    });
    const uint32_t ringStart = static_cast<uint32_t>(vertices.size());
    for (uint32_t s = 0u; s <= segments; ++s) {
      const float angle = (static_cast<float>(s) / static_cast<float>(segments)) * glm::two_pi<float>();
      vertices.push_back(InterleavedVertex{
          .position = glm::vec3(rBottom * std::cos(angle), yBottom, rBottom * std::sin(angle)),
          .normal = glm::vec3(0.0f, -1.0f, 0.0f),
          .uv = glm::vec2(0.5f + 0.5f * std::cos(angle), 0.5f + 0.5f * std::sin(angle)),
          .tangent = glm::vec4(1.0f, 0.0f, 0.0f, 1.0f),
      });
    }
    for (uint32_t s = 0u; s < segments; ++s) {
      indices.push_back(centerIdx);
      indices.push_back(ringStart + s);
      indices.push_back(ringStart + s + 1u);
    }
  }
}

// Append a curved tapered grass blade oriented around Y by `yaw`.
void appendGrassBlade(std::vector<InterleavedVertex>& vertices,
                      std::vector<uint32_t>& indices,
                      const glm::vec2& offsetXZ,
                      float yaw,
                      float height,
                      float width,
                      float bend)
{
  const float ca = std::cos(yaw);
  const float sa = std::sin(yaw);
  const glm::vec3 side(ca, 0.0f, sa);
  const glm::vec3 forward(-sa, 0.0f, ca);

  constexpr uint32_t kRows = 3u;
  const uint32_t base = static_cast<uint32_t>(vertices.size());
  for (uint32_t r = 0u; r <= kRows; ++r) {
    const float t = static_cast<float>(r) / static_cast<float>(kRows);
    const float w = width * (1.0f - 0.85f * t);
    const float y = height * t;
    const float lean = bend * t * t;
    const glm::vec3 center(offsetXZ.x + forward.x * lean, y, offsetXZ.y + forward.z * lean);
    const glm::vec3 upDir = glm::normalize(glm::vec3(forward.x * 2.0f * bend * t, height, forward.z * 2.0f * bend * t));
    const glm::vec3 n = glm::normalize(glm::cross(side, upDir));

    vertices.push_back(InterleavedVertex{
        .position = center - side * (0.5f * w),
        .normal = n,
        .uv = glm::vec2(0.0f, t),
        .tangent = glm::vec4(side, 1.0f),
    });
    vertices.push_back(InterleavedVertex{
        .position = center + side * (0.5f * w),
        .normal = n,
        .uv = glm::vec2(1.0f, t),
        .tangent = glm::vec4(side, 1.0f),
    });
  }

  // Emit both front and back faces so blades are always visible even if a
  // backend/pipeline ignores doubleSided on opaque GBuffer geometry.
  for (uint32_t r = 0u; r < kRows; ++r) {
    const uint32_t v0 = base + r * 2u;
    const uint32_t v1 = v0 + 1u;
    const uint32_t v2 = v0 + 2u;
    const uint32_t v3 = v0 + 3u;
    indices.push_back(v0);
    indices.push_back(v1);
    indices.push_back(v2);
    indices.push_back(v1);
    indices.push_back(v3);
    indices.push_back(v2);

    indices.push_back(v0);
    indices.push_back(v2);
    indices.push_back(v1);
    indices.push_back(v1);
    indices.push_back(v2);
    indices.push_back(v3);
  }
}

void appendOctaBlob(std::vector<InterleavedVertex>& vertices,
                    std::vector<uint32_t>& indices,
                    const glm::vec3& center,
                    const glm::vec3& radii,
                    uint32_t stacks,
                    uint32_t slices)
{
  const uint32_t base = static_cast<uint32_t>(vertices.size());
  for (uint32_t st = 0u; st <= stacks; ++st) {
    const float v = static_cast<float>(st) / static_cast<float>(stacks);
    const float phi = v * glm::pi<float>();
    const float sp = std::sin(phi);
    const float cp = std::cos(phi);
    for (uint32_t sl = 0u; sl <= slices; ++sl) {
      const float u = static_cast<float>(sl) / static_cast<float>(slices);
      const float theta = u * glm::two_pi<float>();
      const float ct = std::cos(theta);
      const float stt = std::sin(theta);
      const glm::vec3 dir(sp * ct, cp, sp * stt);
      const glm::vec3 pos = center + dir * radii;
      const glm::vec3 n = glm::normalize(dir / glm::max(radii, glm::vec3(1e-4f)));
      vertices.push_back(InterleavedVertex{
          .position = pos,
          .normal = n,
          .uv = glm::vec2(u, v),
          .tangent = glm::vec4(-stt, 0.0f, ct, 1.0f),
      });
    }
  }
  const uint32_t stride = slices + 1u;
  for (uint32_t st = 0u; st < stacks; ++st) {
    for (uint32_t sl = 0u; sl < slices; ++sl) {
      const uint32_t i0 = base + st * stride + sl;
      const uint32_t i1 = i0 + 1u;
      const uint32_t i2 = i0 + stride;
      const uint32_t i3 = i2 + 1u;
      // Outward CCW winding for (x = sin(phi)*cos(theta), y = cos(phi), z = sin(phi)*sin(theta)).
      indices.push_back(i0);
      indices.push_back(i2);
      indices.push_back(i1);
      indices.push_back(i1);
      indices.push_back(i2);
      indices.push_back(i3);
    }
  }
}

struct FoliagePrototypeCache {
  std::vector<uint32_t> pineMeshes;
  std::vector<uint32_t> grassMeshes;
  std::vector<uint32_t> shrubMeshes;

  const std::vector<uint32_t>& getOrCreatePine(AssetBuilderState& state,
                                               uint32_t& generatedPrototypes)
  {
    if (!pineMeshes.empty()) {
      return pineMeshes;
    }
    const uint32_t barkMat = state.addMaterial(
        "MGIP_ProceduralPineBark", glm::vec4(0.24f, 0.14f, 0.08f, 1.0f), 0.0f, 0.92f);
    const uint32_t foliageMat = state.addMaterial(
        "MGIP_ProceduralPineNeedles", glm::vec4(0.08f, 0.24f, 0.10f, 1.0f), 0.0f, 0.80f);

    MeshBuildInput trunk{};
    trunk.materialIndex = barkMat;
    appendFrustum(trunk.vertices, trunk.indices, -0.15f, 1.6f, 0.18f, 0.07f, 8u);
    pineMeshes.push_back(state.appendMesh(trunk));

    MeshBuildInput crown{};
    crown.materialIndex = foliageMat;
    appendFrustum(crown.vertices, crown.indices, 1.0f, 2.7f, 1.15f, 0.16f, 9u);
    appendFrustum(crown.vertices, crown.indices, 2.0f, 3.6f, 0.90f, 0.12f, 9u);
    appendFrustum(crown.vertices, crown.indices, 2.95f, 4.45f, 0.62f, 0.02f, 8u);
    pineMeshes.push_back(state.appendMesh(crown));

    ++generatedPrototypes;
    return pineMeshes;
  }

  const std::vector<uint32_t>& getOrCreateGrass(AssetBuilderState& state,
                                                uint32_t& generatedPrototypes)
  {
    if (!grassMeshes.empty()) {
      return grassMeshes;
    }
    const uint32_t grassMat = state.addMaterial(
        "MGIP_ProceduralGrass", glm::vec4(0.16f, 0.36f, 0.10f, 1.0f), 0.0f, 0.72f, true);

    MeshBuildInput tuft{};
    tuft.materialIndex = grassMat;
    std::mt19937 rng(7331u);
    std::uniform_real_distribution<float> distAngle(0.0f, glm::two_pi<float>());
    std::uniform_real_distribution<float> distRadius(0.02f, 0.24f);
    std::uniform_real_distribution<float> distHeight(0.32f, 0.65f);
    std::uniform_real_distribution<float> distBend(0.06f, 0.20f);
    for (int i = 0; i < 9; ++i) {
      const float a = distAngle(rng);
      const float r = distRadius(rng);
      appendGrassBlade(
          tuft.vertices, tuft.indices,
          glm::vec2(r * std::cos(a), r * std::sin(a)),
          a + 0.5f,
          distHeight(rng),
          0.075f,
          distBend(rng));
    }
    grassMeshes.push_back(state.appendMesh(tuft));
    ++generatedPrototypes;
    return grassMeshes;
  }

  const std::vector<uint32_t>& getOrCreateShrub(AssetBuilderState& state,
                                                uint32_t& generatedPrototypes)
  {
    if (!shrubMeshes.empty()) {
      return shrubMeshes;
    }
    const uint32_t shrubMat = state.addMaterial(
        "MGIP_ProceduralShrub", glm::vec4(0.12f, 0.30f, 0.12f, 1.0f), 0.0f, 0.84f);

    MeshBuildInput bush{};
    bush.materialIndex = shrubMat;
    appendOctaBlob(bush.vertices, bush.indices, glm::vec3(0.0f, 0.42f, 0.0f), glm::vec3(0.58f, 0.44f, 0.55f), 6u, 8u);
    appendOctaBlob(bush.vertices, bush.indices, glm::vec3(0.34f, 0.30f, 0.20f), glm::vec3(0.38f, 0.32f, 0.38f), 5u, 7u);
    appendOctaBlob(bush.vertices, bush.indices, glm::vec3(-0.32f, 0.28f, -0.18f), glm::vec3(0.40f, 0.30f, 0.36f), 5u, 7u);
    shrubMeshes.push_back(state.appendMesh(bush));
    ++generatedPrototypes;
    return shrubMeshes;
  }
};

struct DiscoveredProxy {
  uint32_t nodeIndex{0u};
  ProxyExtras extras;
  glm::vec3 worldMin{0.0f};
  glm::vec3 worldMax{0.0f};
  std::optional<uint32_t> inheritedMaterialIndex;
};

glm::quat alignUpToNormal(const glm::vec3& normal, float blend)
{
  const glm::vec3 up(0.0f, 1.0f, 0.0f);
  const glm::vec3 target = glm::normalize(glm::mix(up, normal, std::clamp(blend, 0.0f, 1.0f)));
  const float cosTheta = glm::clamp(glm::dot(up, target), -1.0f, 1.0f);
  if (cosTheta > 0.9999f) {
    return glm::quat(1.0f, 0.0f, 0.0f, 0.0f);
  }
  const glm::vec3 axis = glm::normalize(glm::cross(up, target));
  return glm::angleAxis(std::acos(cosTheta), axis);
}

}  // namespace

SceneProxyResolutionStats SceneProxyResolver::resolve(SceneAsset& asset)
{
  return resolve(asset, SceneProxyResolveOptions{});
}

SceneProxyResolutionStats SceneProxyResolver::resolve(SceneAsset& asset,
                                                      const SceneProxyResolveOptions& options)
{
  SceneProxyResolutionStats stats;
  if (asset.nodes.empty()) {
    return stats;
  }

  const std::vector<glm::mat4> worldTransforms =
      TransformSystem::buildWorldTransforms(makeSceneAssetView(asset));

  std::vector<DiscoveredProxy> terrainProxies;
  std::vector<DiscoveredProxy> foliageProxies;

  for (uint32_t nodeIndex = 0u; nodeIndex < static_cast<uint32_t>(asset.nodes.size()); ++nodeIndex) {
    auto parsed = parseProxyExtras(asset.nodes[nodeIndex].extrasJson);
    if (!parsed) {
      continue;
    }

    DiscoveredProxy proxy;
    proxy.nodeIndex = nodeIndex;
    proxy.extras = std::move(*parsed);
    computeNodeWorldBounds(asset, nodeIndex, worldTransforms[nodeIndex],
                           proxy.worldMin, proxy.worldMax);
    if (!asset.nodes[nodeIndex].meshRefs.empty()) {
      const uint32_t firstMesh = asset.nodes[nodeIndex].meshRefs.front();
      if (firstMesh < asset.meshes.size() &&
          asset.meshes[firstMesh].materialIndex < asset.materials.size()) {
        proxy.inheritedMaterialIndex = asset.meshes[firstMesh].materialIndex;
      }
    }

    if (proxy.extras.proxyType == "terrain") {
      terrainProxies.push_back(std::move(proxy));
    } else if (proxy.extras.proxyType == "foliage_scatter") {
      foliageProxies.push_back(std::move(proxy));
    }
  }

  if (terrainProxies.empty() && foliageProxies.empty()) {
    return stats;
  }

  AssetBuilderState builder(asset);
  std::vector<TerrainField> terrainFields;

  // -------------------------------------------------------------------------
  // Pass 1: Expand Terrain proxies first so Foliage proxies can snap to them.
  // -------------------------------------------------------------------------
  if (options.enableTerrain) {
    for (const DiscoveredProxy& proxy : terrainProxies) {
      ++stats.terrainProxyCount;
      const nlohmann::json& props = proxy.extras.raw;

      const int requestedSubdiv = readInt(props, "mgip_subdivisions", "subdivisions", 96);
      const uint32_t subdiv = static_cast<uint32_t>(std::clamp(
          requestedSubdiv, 4, static_cast<int>(options.maxTerrainSubdivisions)));
      const float maxHeight = readFloat(props, "mgip_max_height", "max_height", 3.5f);
      const float noiseScale = readFloat(props, "mgip_noise_scale", "noise_scale", 0.08f);
      const uint32_t seed = static_cast<uint32_t>(std::max(0, readInt(props, "mgip_seed", "seed", 1337)));
      const float uvTile = std::max(0.1f, readFloat(props, "mgip_uv_tile", "uv_tile", 8.0f));
      const std::string heightmapPath = readString(props, "mgip_heightmap", "heightmap", "");

      const float minX = proxy.worldMin.x;
      const float maxX = std::max(proxy.worldMax.x, minX + 0.1f);
      const float minZ = proxy.worldMin.z;
      const float maxZ = std::max(proxy.worldMax.z, minZ + 0.1f);
      const float baseY = proxy.worldMin.y;

      const auto heightmap = loadHeightmapImage(heightmapPath, asset.sourcePath, stats.warnings);

      const uint32_t gridX = subdiv + 1u;
      const uint32_t gridZ = subdiv + 1u;
      TerrainField field;
      field.minX = minX;
      field.maxX = maxX;
      field.minZ = minZ;
      field.maxZ = maxZ;
      field.gridX = gridX;
      field.gridZ = gridZ;
      field.heights.resize(static_cast<size_t>(gridX) * gridZ);
      field.normals.resize(static_cast<size_t>(gridX) * gridZ, glm::vec3(0.0f, 1.0f, 0.0f));

      const float spanX = maxX - minX;
      const float spanZ = maxZ - minZ;

      for (uint32_t iz = 0u; iz < gridZ; ++iz) {
        const float v = static_cast<float>(iz) / static_cast<float>(subdiv);
        const float wz = minZ + v * spanZ;
        for (uint32_t ix = 0u; ix < gridX; ++ix) {
          const float u = static_cast<float>(ix) / static_cast<float>(subdiv);
          const float wx = minX + u * spanX;

          float hNorm = 0.0f;
          if (heightmap && heightmap->valid()) {
            hNorm = heightmap->sample(u, v);
          } else {
            // Smooth procedural hills with gentle edge falloff so the terrain
            // sits naturally around a central clearing / architectural plaza.
            const float dx = (u - 0.5f) * 2.0f;
            const float dz = (v - 0.5f) * 2.0f;
            const float radial = std::sqrt(dx * dx + dz * dz);
            const float edgeFade = std::clamp(1.0f - std::max(radial - 0.85f, 0.0f) * 3.0f, 0.0f, 1.0f);
            const float n = fbm2D(wx * noiseScale, wz * noiseScale, seed);
            const float ridge = 1.0f - std::abs(2.0f * fbm2D(wx * noiseScale * 0.55f + 13.7f,
                                                             wz * noiseScale * 0.55f - 7.3f,
                                                             seed + 503u) - 1.0f);
            hNorm = (0.65f * n + 0.35f * ridge * ridge) * edgeFade;
          }
          field.heights[static_cast<size_t>(iz) * gridX + ix] = baseY + hNorm * maxHeight;
        }
      }

      const float stepX = spanX / static_cast<float>(subdiv);
      const float stepZ = spanZ / static_cast<float>(subdiv);

      MeshBuildInput terrainMesh{};
      terrainMesh.vertices.resize(static_cast<size_t>(gridX) * gridZ);
      for (uint32_t iz = 0u; iz < gridZ; ++iz) {
        const float v = static_cast<float>(iz) / static_cast<float>(subdiv);
        const float wz = minZ + v * spanZ;
        const uint32_t izPrev = iz > 0u ? iz - 1u : 0u;
        const uint32_t izNext = std::min(iz + 1u, gridZ - 1u);

        for (uint32_t ix = 0u; ix < gridX; ++ix) {
          const float u = static_cast<float>(ix) / static_cast<float>(subdiv);
          const float wx = minX + u * spanX;
          const uint32_t ixPrev = ix > 0u ? ix - 1u : 0u;
          const uint32_t ixNext = std::min(ix + 1u, gridX - 1u);

          const float hL = field.heights[static_cast<size_t>(iz) * gridX + ixPrev];
          const float hR = field.heights[static_cast<size_t>(iz) * gridX + ixNext];
          const float hD = field.heights[static_cast<size_t>(izPrev) * gridX + ix];
          const float hU = field.heights[static_cast<size_t>(izNext) * gridX + ix];

          const float dHx = (hR - hL) / (static_cast<float>(ixNext - ixPrev) * stepX);
          const float dHz = (hU - hD) / (static_cast<float>(izNext - izPrev) * stepZ);
          const glm::vec3 normal = glm::normalize(glm::vec3(-dHx, 1.0f, -dHz));
          const glm::vec3 tangentDir = glm::normalize(glm::vec3(1.0f, dHx, 0.0f));

          const size_t idx = static_cast<size_t>(iz) * gridX + ix;
          field.normals[idx] = normal;
          terrainMesh.vertices[idx] = InterleavedVertex{
              .position = glm::vec3(wx, field.heights[idx], wz),
              .normal = normal,
              .uv = glm::vec2(u * uvTile, v * uvTile),
              .tangent = glm::vec4(tangentDir, 1.0f),
          };
        }
      }

      terrainMesh.indices.reserve(static_cast<size_t>(subdiv) * subdiv * 6u);
      for (uint32_t iz = 0u; iz < subdiv; ++iz) {
        for (uint32_t ix = 0u; ix < subdiv; ++ix) {
          const uint32_t v00 = iz * gridX + ix;
          const uint32_t v10 = v00 + 1u;
          const uint32_t v01 = (iz + 1u) * gridX + ix;
          const uint32_t v11 = v01 + 1u;
          // Verified CCW upward (+Y) winding.
          terrainMesh.indices.push_back(v00);
          terrainMesh.indices.push_back(v01);
          terrainMesh.indices.push_back(v10);
          terrainMesh.indices.push_back(v10);
          terrainMesh.indices.push_back(v01);
          terrainMesh.indices.push_back(v11);
        }
      }

      const auto customColor = readVec3(props, "mgip_base_color", "base_color");
      if (customColor.has_value() || !proxy.inheritedMaterialIndex.has_value()) {
        const glm::vec3 c = customColor.value_or(glm::vec3(0.28f, 0.34f, 0.19f));
        const float roughness = std::clamp(readFloat(props, "mgip_roughness", "roughness", 0.88f), 0.05f, 1.0f);
        terrainMesh.materialIndex = builder.addMaterial(
            "MGIP_Terrain_" + asset.nodes[proxy.nodeIndex].name,
            glm::vec4(c, 1.0f), 0.0f, roughness);
      } else {
        terrainMesh.materialIndex = *proxy.inheritedMaterialIndex;
      }

      const uint32_t meshIdx = builder.appendMesh(terrainMesh);
      builder.appendRootNode(
          "MGIP_GeneratedTerrain_" + asset.nodes[proxy.nodeIndex].name,
          {meshIdx},
          glm::vec3(0.0f),
          glm::quat(1.0f, 0.0f, 0.0f, 0.0f),
          glm::vec3(1.0f));
      ++stats.generatedTerrainMeshes;
      terrainFields.push_back(std::move(field));

      if (options.hideProxies && proxy.extras.hideProxy) {
        asset.nodes[proxy.nodeIndex].meshRefs.clear();
        asset.nodes[proxy.nodeIndex].localVisible = false;
        asset.nodes[proxy.nodeIndex].effectiveVisible = false;
        ++stats.hiddenProxyNodes;
      }
    }
  }

  // -------------------------------------------------------------------------
  // Pass 2: Expand Procedural Foliage Scatter proxies.
  // -------------------------------------------------------------------------
  if (options.enableFoliage && !foliageProxies.empty()) {
    FoliagePrototypeCache protoCache;

    std::unordered_map<std::string, uint32_t> nodeNameToIndex;
    for (uint32_t i = 0u; i < static_cast<uint32_t>(asset.nodes.size()); ++i) {
      if (!asset.nodes[i].name.empty()) {
        nodeNameToIndex.emplace(asset.nodes[i].name, i);
      }
    }

    for (const DiscoveredProxy& proxy : foliageProxies) {
      ++stats.foliageProxyCount;
      const nlohmann::json& props = proxy.extras.raw;

      const std::string style = readString(props, "mgip_foliage_style", "foliage_style", "mixed");
      const std::string protoNodeName = readString(props, "mgip_prototype_node", "prototype_node", "");
      const bool hidePrototype = readBool(props, "mgip_hide_prototype", "hide_prototype", true);
      const float density = std::max(0.0f, readFloat(props, "mgip_density", "density", 0.35f));
      const int explicitCount = readInt(props, "mgip_count", "count", 0);
      const uint32_t seed = static_cast<uint32_t>(std::max(0, readInt(props, "mgip_seed", "seed", 42)));
      const float scaleMin = std::max(0.05f, readFloat(props, "mgip_scale_min", "scale_min", 0.75f));
      const float scaleMax = std::max(scaleMin, readFloat(props, "mgip_scale_max", "scale_max", 1.35f));
      const bool alignTerrain = readBool(props, "mgip_align_terrain", "align_terrain", true);
      const float slopeAlign = std::clamp(readFloat(props, "mgip_slope_align", "slope_align", 0.25f), 0.0f, 1.0f);
      const float maxSlopeDeg = std::clamp(readFloat(props, "mgip_max_slope_deg", "max_slope_deg", 42.0f), 1.0f, 89.0f);
      const float minNormalY = std::cos(glm::radians(maxSlopeDeg));

      const float minX = proxy.worldMin.x;
      const float maxX = std::max(proxy.worldMax.x, minX + 0.1f);
      const float minZ = proxy.worldMin.z;
      const float maxZ = std::max(proxy.worldMax.z, minZ + 0.1f);
      const float baseY = proxy.worldMin.y;
      const float area = (maxX - minX) * (maxZ - minZ);

      uint32_t targetCount = explicitCount > 0
          ? static_cast<uint32_t>(explicitCount)
          : static_cast<uint32_t>(std::max(1.0f, std::round(area * density)));
      targetCount = std::min(targetCount, options.maxInstancesPerFoliageProxy);

      std::vector<uint32_t> customProtoMeshes;
      if (!protoNodeName.empty()) {
        auto it = nodeNameToIndex.find(protoNodeName);
        if (it != nodeNameToIndex.end() && !asset.nodes[it->second].meshRefs.empty()) {
          customProtoMeshes = asset.nodes[it->second].meshRefs;
          if (options.hideProxies && hidePrototype) {
            asset.nodes[it->second].meshRefs.clear();
            asset.nodes[it->second].localVisible = false;
            asset.nodes[it->second].effectiveVisible = false;
          }
        } else {
          stats.warnings.push_back("Foliage prototype node not found or has no mesh: " + protoNodeName);
        }
      }

      // Stratified jitter grid over XZ footprint for natural non-clumping coverage.
      const float aspect = std::max((maxX - minX) / std::max(maxZ - minZ, 0.01f), 0.1f);
      const uint32_t cellsX = std::max(1u, static_cast<uint32_t>(std::round(std::sqrt(static_cast<float>(targetCount) * aspect))));
      const uint32_t cellsZ = std::max(1u, (targetCount + cellsX - 1u) / cellsX);

      std::mt19937 rng(seed ^ (proxy.nodeIndex * 2654435761u));
      std::uniform_real_distribution<float> dist01(0.0f, 1.0f);
      std::uniform_real_distribution<float> distYaw(0.0f, glm::two_pi<float>());
      std::uniform_real_distribution<float> distScale(scaleMin, scaleMax);

      const std::string proxyName = asset.nodes[proxy.nodeIndex].name;
      uint32_t placed = 0u;
      for (uint32_t cz = 0u; cz < cellsZ && placed < targetCount; ++cz) {
        for (uint32_t cx = 0u; cx < cellsX && placed < targetCount; ++cx) {
          const float u = (static_cast<float>(cx) + 0.12f + 0.76f * dist01(rng)) / static_cast<float>(cellsX);
          const float v = (static_cast<float>(cz) + 0.12f + 0.76f * dist01(rng)) / static_cast<float>(cellsZ);
          const float wx = glm::mix(minX, maxX, u);
          const float wz = glm::mix(minZ, maxZ, v);

          float wy = baseY;
          glm::vec3 surfaceNormal(0.0f, 1.0f, 0.0f);
          if (alignTerrain) {
            for (const TerrainField& tf : terrainFields) {
              if (tf.sample(wx, wz, wy, surfaceNormal)) {
                break;
              }
            }
          }
          if (surfaceNormal.y < minNormalY) {
            continue;
          }

          const std::vector<uint32_t>* chosenMeshes = nullptr;
          if (!customProtoMeshes.empty()) {
            chosenMeshes = &customProtoMeshes;
          } else if (style == "pine" || style == "tree") {
            chosenMeshes = &protoCache.getOrCreatePine(builder, stats.generatedFoliagePrototypes);
          } else if (style == "grass") {
            chosenMeshes = &protoCache.getOrCreateGrass(builder, stats.generatedFoliagePrototypes);
          } else if (style == "shrub" || style == "bush") {
            chosenMeshes = &protoCache.getOrCreateShrub(builder, stats.generatedFoliagePrototypes);
          } else {
            const float pick = dist01(rng);
            if (pick < 0.22f) {
              chosenMeshes = &protoCache.getOrCreatePine(builder, stats.generatedFoliagePrototypes);
            } else if (pick < 0.45f) {
              chosenMeshes = &protoCache.getOrCreateShrub(builder, stats.generatedFoliagePrototypes);
            } else {
              chosenMeshes = &protoCache.getOrCreateGrass(builder, stats.generatedFoliagePrototypes);
            }
          }

          const float yaw = distYaw(rng);
          const float uniformScale = distScale(rng);
          const glm::quat rot = alignUpToNormal(surfaceNormal, slopeAlign)
                              * glm::angleAxis(yaw, glm::vec3(0.0f, 1.0f, 0.0f));
          builder.appendRootNode(
              "MGIP_Foliage_" + proxyName + "_" + std::to_string(placed),
              *chosenMeshes,
              glm::vec3(wx, wy, wz),
              rot,
              glm::vec3(uniformScale));
          ++placed;
          ++stats.generatedFoliageInstances;
        }
      }

      if (options.hideProxies && proxy.extras.hideProxy) {
        asset.nodes[proxy.nodeIndex].meshRefs.clear();
        asset.nodes[proxy.nodeIndex].localVisible = false;
        asset.nodes[proxy.nodeIndex].effectiveVisible = false;
        ++stats.hiddenProxyNodes;
      }
    }
  }

  builder.finalize();

  LOGI("[BLENDER_PROXY] terrain_proxies=%u generated_terrain=%u foliage_proxies=%u prototypes=%u instances=%u hidden_proxies=%u warnings=%zu",
       stats.terrainProxyCount,
       stats.generatedTerrainMeshes,
       stats.foliageProxyCount,
       stats.generatedFoliagePrototypes,
       stats.generatedFoliageInstances,
       stats.hiddenProxyNodes,
       stats.warnings.size());
  for (const std::string& warning : stats.warnings) {
    LOGW("[BLENDER_PROXY] %s", warning.c_str());
  }
  return stats;
}

}  // namespace demo
