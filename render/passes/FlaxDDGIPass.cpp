#include "FlaxDDGIPass.h"
#include "../rt/RTPipeline.h"
#include "../EmbeddedShaderLibrary.h"

#include "../FlaxDDGIResources.h"
#include "../PassBindings.h"
#include "../ArgumentTables.h"
#include "../DDGIConfig.h"
#include "../ShaderInterop.h"
#include "../rt/AccelerationStructureManager.h"
#include "../rt/intro/IntroHybridPipeline.h"
#include "GlobalSDFPass.h"
#include "GlobalSurfaceAtlasPass.h"
#include "../../common/logger.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <span>

#ifdef USE_SLANG
#include "_autogen/ddgi_flax_classify.slang.h"
#include "_autogen/ddgi_flax_init_args.slang.h"
#include "_autogen/ddgi_flax_trace_rays.slang.h"
#include "_autogen/ddgi_flax_trace_rays_rt.metallib.h"
#include "_autogen/ddgi_flax_trace_rays_sdfmatch.metallib.h"
#include "_autogen/ddgi_flax_update_distance.slang.h"
#include "_autogen/ddgi_flax_update_irradiance.slang.h"
#include "_autogen/ddgi_flax_debug_views.slang.h"
#endif

namespace demo
{

namespace
{
constexpr uint64_t kDispatchIndirectStride = 3u * sizeof(uint32_t);

constexpr uint32_t kFlaxGIHighPriorityBudgetNumerator = 3u;
constexpr uint32_t kFlaxGIHighPriorityBudgetDenominator = 4u;

static_assert(kFlaxGIMaxPublishedCascades == FlaxDDGIResources::kMaxCascades);
static_assert(kFlaxGIMaxPublishedCascades
  == static_cast<uint32_t>(shaderio::LFlaxDDGIMaxCascades));
static_assert(sizeof(shaderio::FlaxDDGIData) == 1760u);
static_assert(offsetof(shaderio::FlaxDDGIData, probesCounts) == 256u);
static_assert(offsetof(shaderio::FlaxDDGIData, irradianceGamma) == 272u);
static_assert(offsetof(shaderio::FlaxDDGIData, viewPos) == 288u);
static_assert(offsetof(shaderio::FlaxDDGIData, fallbackIrradiance) == 304u);

constexpr uint32_t computeFlaxGIHighPriorityUpdateBudget(uint32_t updateBudget)
{
  return (updateBudget * kFlaxGIHighPriorityBudgetNumerator
    + kFlaxGIHighPriorityBudgetDenominator - 1u)
    / kFlaxGIHighPriorityBudgetDenominator;
}

constexpr uint32_t computeFlaxGIRegularUpdateBudget(uint32_t updateBudget)
{
  return updateBudget - computeFlaxGIHighPriorityUpdateBudget(updateBudget);
}

struct FlaxGICascadeSchedule
{
  std::array<bool, FlaxDDGIResources::kMaxCascades> update{};
  std::array<bool, FlaxDDGIResources::kMaxCascades> classify{};
  std::array<uint32_t, FlaxDDGIResources::kMaxCascades> budgets{};
  uint32_t updateCount{0u};
  uint32_t classifyCount{0u};

  [[nodiscard]] bool hasUpdates() const { return updateCount != 0u; }
};

bool hasDirtyProbeSlab(const DDGICascadeDesc& cascade)
{
  return cascade.scrollDelta.x != 0
      || cascade.scrollDelta.y != 0
      || cascade.scrollDelta.z != 0;
}

FlaxGICascadeSchedule buildFlaxGICascadeSchedule(
  const DDGIConfig& config,
  const std::vector<DDGICascadeDesc>& cascades,
  uint64_t frameIndex,
  uint32_t cascadeCount,
  uint32_t maximumProbeCount,
  bool forceUpdate)
{
  FlaxGICascadeSchedule schedule{};
  const uint32_t boundedCascadeCount = std::min(
    cascadeCount, FlaxDDGIResources::kMaxCascades);
  for(uint32_t cascadeIndex = 0; cascadeIndex < boundedCascadeCount; ++cascadeIndex)
  {
    const bool dirty = cascadeIndex >= cascades.size()
      || hasDirtyProbeSlab(cascades[cascadeIndex]);
    schedule.update[cascadeIndex] = shouldUpdateFlaxGICascade(
      frameIndex, config.cascadeUpdateFrequency, cascadeIndex, dirty, forceUpdate);
    schedule.classify[cascadeIndex] = schedule.update[cascadeIndex]
      && shouldClassifyFlaxGICascade(
        frameIndex, config.cascadeUpdateFrequency,
        config.probeClassificationFrequency, cascadeIndex, dirty, forceUpdate);
    schedule.updateCount += schedule.update[cascadeIndex] ? 1u : 0u;
    schedule.classifyCount += schedule.classify[cascadeIndex] ? 1u : 0u;
  }

  for(uint32_t cascadeIndex = 0; cascadeIndex < boundedCascadeCount; ++cascadeIndex)
  {
    if(!schedule.update[cascadeIndex]) continue;
    schedule.budgets[cascadeIndex] = computeFlaxGICascadeUpdateBudget(
      config.maxUpdatedProbesPerFrame, maximumProbeCount,
      cascadeIndex, boundedCascadeCount);
  }
  return schedule;
}
constexpr uint32_t indirectArgsUintOffset(
  uint32_t cascadeIndex, FlaxDDGIResources::IndirectPass pass)
{
  return (cascadeIndex * static_cast<uint32_t>(FlaxDDGIResources::IndirectPass::Count)
    + static_cast<uint32_t>(pass)) * 3u;
}

constexpr uint32_t indirectArgsScratchUintOffset(uint32_t cascadeCount)
{
  return cascadeCount * static_cast<uint32_t>(FlaxDDGIResources::IndirectPass::Count) * 3u;
}


constexpr uint64_t indirectOffset(
  uint32_t cascadeIndex, FlaxDDGIResources::IndirectPass pass)
{
  return static_cast<uint64_t>(
    cascadeIndex * static_cast<uint32_t>(FlaxDDGIResources::IndirectPass::Count)
      + static_cast<uint32_t>(pass)) * kDispatchIndirectStride;
}

struct FlaxDDGICascadePush
{
  uint32_t cascadeIndex{0};
};
static_assert(sizeof(FlaxDDGICascadePush) == sizeof(uint32_t));

struct FlaxDDGIInitArgsPush
{
  uint32_t maxActiveProbes{0};
  uint32_t baseUpdateBudget{0};
  uint32_t argsOffset{0};
  uint32_t scratchOffset{0};
};
static_assert(sizeof(FlaxDDGIInitArgsPush) == 4 * sizeof(uint32_t));

struct FlaxGIDebugViewPush
{
  float sdfSlice{0.5f};
  float exposure{1.0f};
  float chromaBoost{1.0f};
  uint32_t viewMask{0xffu};
  uint32_t surfaceAtlasAvailable{0};
  uint32_t probeOverviewPage{0};
  uint32_t padding0{0};
  uint32_t padding1{0};
};
static_assert(sizeof(FlaxGIDebugViewPush) == 8 * sizeof(uint32_t));

template <std::size_t TextureCount>
void recordTextureWriteDependency(
  rhi::CommandBuffer& cmd,
  const std::array<rhi::TextureHandle, TextureCount>& textures,
  const rhi::TextureSubresourceRange& range)
{
  static_assert(TextureCount > 0u);
  std::array<rhi::TextureBarrier, TextureCount> barriers{};
  for(std::size_t index = 0; index < TextureCount; ++index)
  {
    barriers[index] = rhi::TextureBarrier{
      .texture = textures[index],
      .before = rhi::ResourceState::General,
      .after = rhi::ResourceState::General,
      .range = range,
    };
  }

  // The explicit image barrier is intentional. StageBarrier's textureWrites
  // contract publishes writes for later reads, while Flax DDGI also overwrites
  // these shared images (clear -> clear/compute and frame N -> frame N+1).
  // General -> General lowers to a per-image MEMORY_WRITE ->
  // MEMORY_READ|MEMORY_WRITE dependency and therefore covers the write side of
  // those WAW transitions without changing layout.
  cmd.resourceBarrier(barriers, {});
}

void recordBufferWriteDependency(
  rhi::CommandBuffer& cmd,
  const std::vector<rhi::BufferHandle>& buffers)
{
  if(buffers.empty()) return;

  std::vector<rhi::BufferBarrier> barriers(buffers.size());
  for(std::size_t index = 0; index < buffers.size(); ++index)
  {
    barriers[index] = rhi::BufferBarrier{
      .buffer = buffers[index],
      .before = rhi::ResourceState::General,
      .after = rhi::ResourceState::General,
      .offset = 0,
      .size = 0,
    };
  }

  // Active-probe headers/lists and indirect-argument scratch are reused by
  // transfer fills and shader read-modify-write dispatches every frame.
  // Publish prior writes explicitly so the following transfer/compute writes
  // have both RAW and WAW visibility.
  cmd.resourceBarrier({}, barriers);
}
} // namespace

FlaxDDGIPass::FlaxDDGIPass(Bindings bindings)
  : m_bindings(std::move(bindings))
{
}

void FlaxDDGIPass::initResources(rhi::Device& device, uint32_t frameCount)
{
  shutdownResources();
  const FlaxDDGIView& view = m_bindings.view;
  if (view.flaxResources == nullptr) return;

  m_device = &device;
  m_flaxResources = view.flaxResources;

  if (!m_flaxResources->isInitialized())
  {
    LOGW("FlaxDDGIPass::initResources skipped: FlaxDDGIResources not initialized");
    m_device = nullptr;
    m_flaxResources = nullptr;
    return;
  }

  const GlobalSDFPass* sdfPass = view.sdfPass;
  if (sdfPass == nullptr || sdfPass->getVolume().sdfTexture.isNull())
  {
    LOGE("FlaxDDGIPass::initResources requires an initialized Global SDF volume");
    m_device = nullptr;
    m_flaxResources = nullptr;
    return;
  }

	const uint32_t ddgiUBOSize = sizeof(shaderio::FlaxDDGIData);

	// --- Per-frame buffers ---
	m_frameCount = std::max(frameCount, 1u);
	m_ddgiUniformBuffers.assign(m_frameCount, rhi::BufferHandle{});
	m_debugReadbackBuffers.assign(m_frameCount, rhi::BufferHandle{});
	m_debugReadbackSourceFrames.assign(m_frameCount, 0u);
	for (uint32_t i = 0; i < m_frameCount; ++i)
	{
		m_ddgiUniformBuffers[i] = device.createBuffer(rhi::BufferDesc{
			.size = ddgiUBOSize,
			.usage = rhi::BufferUsageFlags::storage,
			.memoryUsage = rhi::MemoryUsage::cpuToGpu,
			.debugName = "FlaxDDGI.Data",
		});
		m_debugReadbackBuffers[i] = device.createBuffer(rhi::BufferDesc{
			.size = kDebugReadbackUintCount * sizeof(uint32_t),
			.usage = rhi::BufferUsageFlags::transferDst,
			.memoryUsage = rhi::MemoryUsage::gpuToCpu,
			.debugName = "FlaxDDGI.DebugReadback",
		});
	}

	// --- Create texture views ---
  auto createTextureView = [&](rhi::TextureHandle tex, rhi::TextureFormat format,
                               rhi::TextureAspect aspect, const char* name) {
    rhi::TextureViewCreateDesc vd{};
    vd.image = tex;
    vd.format = format;
    vd.viewType = rhi::ImageViewType::e2D;
    vd.aspect = aspect;
    vd.baseMipLevel = 0;
    vd.levelCount = 1;
    vd.baseArrayLayer = 0;
    vd.layerCount = 1;
    vd.debugName = name;
    return device.createTextureView(vd);
  };

  const rhi::TextureFormat probesDataFormat = m_flaxResources->usesSNORM()
    ? rhi::TextureFormat::rgba8Snorm
    : rhi::TextureFormat::rgba16Sfloat;
  m_probesDataView = createTextureView(m_flaxResources->getProbesData(), probesDataFormat,
                                       rhi::TextureAspect::color, "FlaxDDGI.ProbesData.View");
  m_probesTraceView = createTextureView(m_flaxResources->getProbesTrace(), rhi::TextureFormat::rgba16Sfloat,
                                        rhi::TextureAspect::color, "FlaxDDGI.ProbesTrace.View");
  m_probesIrradianceViewA = createTextureView(m_flaxResources->getProbesIrradianceWrite(0),
                                              rhi::TextureFormat::rgba16Sfloat,
                                              rhi::TextureAspect::color, "FlaxDDGI.IrradianceA.View");
  m_probesIrradianceViewB = createTextureView(m_flaxResources->getProbesIrradianceRead(0),
                                              rhi::TextureFormat::rgba16Sfloat,
                                              rhi::TextureAspect::color, "FlaxDDGI.IrradianceB.View");
  m_probesDistanceViewA = createTextureView(m_flaxResources->getProbesDistanceWrite(0),
                                            rhi::TextureFormat::rg16Sfloat,
                                            rhi::TextureAspect::color, "FlaxDDGI.DistanceA.View");
  m_probesDistanceViewB = createTextureView(m_flaxResources->getProbesDistanceRead(0),
                                             rhi::TextureFormat::rg16Sfloat,
                                             rhi::TextureAspect::color, "FlaxDDGI.DistanceB.View");

  m_debugAtlas = device.createTexture(rhi::TextureDesc{
    .dimension = rhi::TextureDimension::e2D,
    .format = rhi::TextureFormat::rgba8Unorm,
    .usage = rhi::TextureUsageFlags::storage | rhi::TextureUsageFlags::sampled
           | rhi::TextureUsageFlags::transferDst,
    .extent = {kDebugAtlasWidth, kDebugAtlasHeight, 1u},
    .mipLevels = 1u,
    .arrayLayers = 1u,
    .memoryUsage = rhi::MemoryUsage::gpuOnly,
    .debugName = "FlaxDDGI.DebugAtlas",
  });
  m_debugAtlasView = createTextureView(m_debugAtlas, rhi::TextureFormat::rgba8Unorm,
                                       rhi::TextureAspect::color, "FlaxDDGI.DebugAtlas.View");

  // The classify and trace layouts both require a sampler. Own a valid
  // linear-clamp sampler for the full Flax pass lifetime so argument-table
  // creation never depends on GlobalSDFPass initialization timing.
  m_fallbackSampler = device.createSampler(rhi::SamplerDesc{
    .magFilter = rhi::Filter::linear,
    .minFilter = rhi::Filter::linear,
    .mipmapMode = rhi::MipmapMode::nearest,
    .addressModeU = rhi::AddressMode::clampToEdge,
    .addressModeV = rhi::AddressMode::clampToEdge,
    .addressModeW = rhi::AddressMode::clampToEdge,
    .debugName = "FlaxDDGI.LinearClampSampler",
  });
  if (m_fallbackSampler.isNull())
  {
    LOGE("FlaxDDGIPass::initResources failed to create the required SDF sampler");
    shutdownResources();
    return;
  }

	// --- Argument layouts ---
	// classify: probesData(RW,u0) + activeProbes(RW,u1) + globalSDF RO(t0) + sampler(s0) + ddgiUBO(b0)
	{
		std::vector<rhi::ArgumentBinding> bindings;
		bindings.push_back({0, rhi::ArgumentType::storageTexture, rhi::ShaderStage::compute, 1});
		bindings.push_back({1, rhi::ArgumentType::storageBuffer, rhi::ShaderStage::compute, 1});
		bindings.push_back({2, rhi::ArgumentType::sampledTexture, rhi::ShaderStage::compute, 1});
		bindings.push_back({3, rhi::ArgumentType::sampler, rhi::ShaderStage::compute, 1});
		bindings.push_back({4, rhi::ArgumentType::storageBuffer, rhi::ShaderStage::compute, 1});
		m_classifyLayout = device.createArgumentLayout({.bindings = bindings, .debugName = "FlaxDDGI.Classify"});
	}

  // initArgs: activeProbes(RW,u0) + initArgs(RW,u1)
  {
    std::vector<rhi::ArgumentBinding> bindings;
    bindings.push_back({0, rhi::ArgumentType::storageBuffer, rhi::ShaderStage::compute, 1});
    bindings.push_back({1, rhi::ArgumentType::storageBuffer, rhi::ShaderStage::compute, 1});
    m_initArgsLayout = device.createArgumentLayout({.bindings = bindings, .debugName = "FlaxDDGI.InitArgs"});
  }

  // traceRays: probesData(RO,t0) + activeProbes(RW,u0) + probesTrace(RW,u1)
  //            + globalSDF RO(t1) + sampler(s0)
  //            + atlasDepth(RO,t2) + atlasLighting(RO,t3) + chunks(RW,u2) + culledObjs(RW,u3) + objects(RW,u4)
  {
    std::vector<rhi::ArgumentBinding> bindings;
    bindings.push_back({0, rhi::ArgumentType::sampledTexture, rhi::ShaderStage::compute, 1});   // probesData
    bindings.push_back({1, rhi::ArgumentType::storageBuffer, rhi::ShaderStage::compute, 1});    // activeProbes
    bindings.push_back({2, rhi::ArgumentType::storageTexture, rhi::ShaderStage::compute, 1});   // probesTrace
    bindings.push_back({3, rhi::ArgumentType::combinedImageSampler, rhi::ShaderStage::compute, 1}); // globalSDF
    bindings.push_back({4, rhi::ArgumentType::sampler, rhi::ShaderStage::compute, 1});           // linearSampler
    bindings.push_back({5, rhi::ArgumentType::sampledTexture, rhi::ShaderStage::compute, 1});   // atlasDepth
    bindings.push_back({6, rhi::ArgumentType::sampledTexture, rhi::ShaderStage::compute, 1});   // atlasLighting
    bindings.push_back({7, rhi::ArgumentType::storageBuffer, rhi::ShaderStage::compute, 1});    // chunks
    bindings.push_back({8, rhi::ArgumentType::storageBuffer, rhi::ShaderStage::compute, 1});    // culledObjs
		bindings.push_back({9, rhi::ArgumentType::storageBuffer, rhi::ShaderStage::compute, 1});    // objects
		bindings.push_back({10, rhi::ArgumentType::storageBuffer, rhi::ShaderStage::compute, 1});    // ddgiSSBO
		bindings.push_back({11, rhi::ArgumentType::sampledTexture, rhi::ShaderStage::compute, 1});   // globalAlbedo
		bindings.push_back({12, rhi::ArgumentType::sampledTexture, rhi::ShaderStage::compute, 1});   // environment
		bindings.push_back({13, rhi::ArgumentType::combinedImageSampler, rhi::ShaderStage::compute, 1}); // probe data history
		bindings.push_back({14, rhi::ArgumentType::combinedImageSampler, rhi::ShaderStage::compute, 1}); // distance history
		bindings.push_back({15, rhi::ArgumentType::combinedImageSampler, rhi::ShaderStage::compute, 1}); // irradiance history
		m_traceRaysLayout = device.createArgumentLayout({.bindings = bindings, .debugName = "FlaxDDGI.TraceRays"});
	}

	// distance: probesTrace(RO,t0) + probesData(RO,t1) + probesDistance(RW,u0)
	//           + activeProbes(RW,u1) + ddgiUBO(b0) + probesDistanceHist(RW,u2)
	{
		std::vector<rhi::ArgumentBinding> bindings;
		bindings.push_back({0, rhi::ArgumentType::sampledTexture, rhi::ShaderStage::compute, 1});
		bindings.push_back({1, rhi::ArgumentType::sampledTexture, rhi::ShaderStage::compute, 1});
		bindings.push_back({2, rhi::ArgumentType::storageTexture, rhi::ShaderStage::compute, 1});
		bindings.push_back({3, rhi::ArgumentType::storageBuffer, rhi::ShaderStage::compute, 1});
		bindings.push_back({4, rhi::ArgumentType::storageBuffer, rhi::ShaderStage::compute, 1});
		bindings.push_back({5, rhi::ArgumentType::storageTexture, rhi::ShaderStage::compute, 1});
		m_distanceLayout = device.createArgumentLayout({.bindings = bindings, .debugName = "FlaxDDGI.Distance"});
	}

	// irradiance: probesTrace(RO,t0) + probesData(RO,t1) + probesIrradianceOut(RW,u0)
	//             + probesIrradianceHist(RW,u2) + activeProbes(RW,u1) + ddgiUBO(b0)
	{
		std::vector<rhi::ArgumentBinding> bindings;
		bindings.push_back({0, rhi::ArgumentType::sampledTexture, rhi::ShaderStage::compute, 1});
		bindings.push_back({1, rhi::ArgumentType::storageTexture, rhi::ShaderStage::compute, 1});
		bindings.push_back({2, rhi::ArgumentType::storageTexture, rhi::ShaderStage::compute, 1});
		bindings.push_back({3, rhi::ArgumentType::storageTexture, rhi::ShaderStage::compute, 1});
		bindings.push_back({4, rhi::ArgumentType::storageBuffer, rhi::ShaderStage::compute, 1});
		bindings.push_back({5, rhi::ArgumentType::storageBuffer, rhi::ShaderStage::compute, 1});
		m_irradianceLayout = device.createArgumentLayout({.bindings = bindings, .debugName = "FlaxDDGI.Irradiance"});
	}

	{
		std::vector<rhi::ArgumentBinding> bindings;
		bindings.push_back({0, rhi::ArgumentType::storageTexture, rhi::ShaderStage::compute, 1});
		for(uint32_t binding = 1; binding <= 7; ++binding)
		{
			bindings.push_back({binding, rhi::ArgumentType::sampledTexture, rhi::ShaderStage::compute, 1});
		}
		bindings.push_back({8, rhi::ArgumentType::sampler, rhi::ShaderStage::compute, 1});
		bindings.push_back({9, rhi::ArgumentType::storageBuffer, rhi::ShaderStage::compute, 1});
		m_debugViewsLayout = device.createArgumentLayout({.bindings = bindings, .debugName = "FlaxDDGI.DebugViews"});
	}

  // --- Argument tables ---
  auto writeTextureRW = [&](rhi::ArgumentTableHandle table, uint32_t binding, rhi::TextureViewHandle view) {
    rhi::ArgumentWrite w{};
    w.binding = binding;
    w.type = rhi::ArgumentType::storageTexture;
    w.textureView = view;
    w.accessIntent = rhi::ArgumentAccessIntent::readWrite;
    device.updateArgumentTable(table, rhi::ArgumentWriteBatch{&w, 1});
  };
  auto writeTextureRO = [&](rhi::ArgumentTableHandle table, uint32_t binding, rhi::TextureViewHandle view) {
    rhi::ArgumentWrite w{};
    w.binding = binding;
    w.type = rhi::ArgumentType::sampledTexture;
    w.textureView = view;
    // Flax probe textures, Global SDF, and the atlas remain in General because
    // compute passes write them in place. Match the descriptor image layout.
    w.accessIntent = rhi::ArgumentAccessIntent::readWrite;
    device.updateArgumentTable(table, rhi::ArgumentWriteBatch{&w, 1});
  };
  auto writeTextureSampled = [&](rhi::ArgumentTableHandle table, uint32_t binding,
                                 rhi::TextureViewHandle view) {
    rhi::ArgumentWrite w{};
    w.binding = binding;
    w.type = rhi::ArgumentType::sampledTexture;
    w.textureView = view;
    w.accessIntent = rhi::ArgumentAccessIntent::sampledRead;
    device.updateArgumentTable(table, rhi::ArgumentWriteBatch{&w, 1});
  };
  auto writeCombinedTextureRO = [&](rhi::ArgumentTableHandle table, uint32_t binding,
                                    rhi::TextureViewHandle view, rhi::SamplerHandle sampler) {
    rhi::ArgumentWrite w{};
    w.binding = binding;
    w.type = rhi::ArgumentType::combinedImageSampler;
    w.textureView = view;
    w.sampler = sampler;
    w.accessIntent = rhi::ArgumentAccessIntent::readWrite;
    device.updateArgumentTable(table, rhi::ArgumentWriteBatch{&w, 1});
  };
  auto writeBufferRW = [&](rhi::ArgumentTableHandle table, uint32_t binding, rhi::BufferHandle buf) {
    rhi::ArgumentWrite w{};
    w.binding = binding;
    w.type = rhi::ArgumentType::storageBuffer;
    w.buffer = buf;
    w.accessIntent = rhi::ArgumentAccessIntent::readWrite;
    device.updateArgumentTable(table, rhi::ArgumentWriteBatch{&w, 1});
  };
	auto writeSampler = [&](rhi::ArgumentTableHandle table, uint32_t binding, rhi::SamplerHandle sampler) {
		rhi::ArgumentWrite w{};
		w.binding = binding;
		w.type = rhi::ArgumentType::sampler;
		w.sampler = sampler;
		w.accessIntent = rhi::ArgumentAccessIntent::sampledRead;
		device.updateArgumentTable(table, rhi::ArgumentWriteBatch{&w, 1});
	};
	auto writeUniformBuffer = [&](rhi::ArgumentTableHandle table, uint32_t binding, rhi::BufferHandle buf, uint32_t size) {
		rhi::ArgumentWrite w{};
		w.binding = binding;
		w.type = rhi::ArgumentType::storageBuffer;
		w.buffer = buf;
		w.size = size;
		device.updateArgumentTable(table, rhi::ArgumentWriteBatch{&w, 1});
	};

	// Create auxiliary views before the immutable per-frame argument tables.
	const auto createVolumeView = [&](rhi::TextureHandle texture, rhi::TextureFormat format,
	                                  const char* name)
	{
		rhi::TextureViewCreateDesc vd{};
		vd.image = texture;
		vd.format = format;
		vd.viewType = rhi::ImageViewType::e3D;
		vd.aspect = rhi::TextureAspect::color;
		vd.baseMipLevel = 0;
		vd.levelCount = 1;
		vd.debugName = name;
		return device.createTextureView(vd);
	};
	const GlobalSDFVolume& sdfVolume = sdfPass->getVolume();
	m_classifySDFView = createVolumeView(
		sdfVolume.sdfTexture, rhi::TextureFormat::r16Sfloat, "FlaxDDGI.SDFView");
	m_traceSDFView = createVolumeView(
		sdfVolume.sdfTexture, rhi::TextureFormat::r16Sfloat, "FlaxDDGI.TraceSDFView");
	if(!sdfVolume.albedoTexture.isNull())
	{
		m_traceAlbedoView = createVolumeView(
			sdfVolume.albedoTexture, rhi::TextureFormat::rgba8Unorm, "FlaxDDGI.AlbedoView");
	}

	rhi::SamplerHandle sdfSampler = sdfPass->getMeshSDFSampler();
	if(sdfSampler.isNull()) sdfSampler = m_fallbackSampler;
	ASSERT(!sdfSampler.isNull(), "Flax DDGI SDF sampler must be valid");

	const GlobalSurfaceAtlasPass* atlasPass = view.atlasPass;
	if(atlasPass != nullptr && atlasPass->isInitialized())
	{
		m_atlasDepthView = createTextureView(
			atlasPass->getAtlasDepth(), rhi::TextureFormat::d16Unorm,
			rhi::TextureAspect::depth, "Flax.AtlasDepth.View");
		m_atlasLightingView = createTextureView(
			atlasPass->getAtlasLighting(), rhi::TextureFormat::rgba16Sfloat,
			rhi::TextureAspect::color, "Flax.AtlasLighting.View");
	}

	const uint32_t cascadeCount = m_flaxResources->getCascadeCount();
	m_initArgsTables.resize(cascadeCount);
	m_probeUpdateOffsets.assign(cascadeCount, 0u);
	m_priorityProbeUpdateOffsets.assign(cascadeCount, 0u);
	for(uint32_t cascadeIndex = 0; cascadeIndex < cascadeCount; ++cascadeIndex)
	{
		rhi::ArgumentTableHandle& table = m_initArgsTables[cascadeIndex];
		table = device.createArgumentTable(rhi::ArgumentTableCreateDesc{.layout = m_initArgsLayout, .lifetime = rhi::ArgumentTableLifetime::persistent});
		writeBufferRW(table, 0, m_flaxResources->getActiveProbes(cascadeIndex));
		writeBufferRW(table, 1, m_flaxResources->getUpdateProbesInitArgs());
	}

	const uint32_t frameCascadeTableCount = m_frameCount * cascadeCount;
	m_classifyTables.resize(frameCascadeTableCount);
	m_traceRaysTables.resize(frameCascadeTableCount);
	const uint32_t historyTableCount = frameCascadeTableCount * kHistoryParityCount;
	m_distanceTables.resize(historyTableCount);
	m_irradianceTables.resize(historyTableCount);
	m_debugViewsTables.resize(m_frameCount * kHistoryParityCount);

	for(uint32_t frameIndex = 0; frameIndex < m_frameCount; ++frameIndex)
	{
		const rhi::BufferHandle ddgiBuffer = m_ddgiUniformBuffers[frameIndex];

		for(uint32_t cascadeIndex = 0; cascadeIndex < cascadeCount; ++cascadeIndex)
		{
			const uint32_t frameCascadeIndex =
				frameCascadeTableIndex(frameIndex, cascadeIndex);
			rhi::ArgumentTableHandle& classifyTable = m_classifyTables[frameCascadeIndex];
			classifyTable = device.createArgumentTable(rhi::ArgumentTableCreateDesc{.layout = m_classifyLayout, .lifetime = rhi::ArgumentTableLifetime::persistent});
			writeTextureRW(classifyTable, 0, m_probesDataView);
			writeBufferRW(classifyTable, 1, m_flaxResources->getActiveProbes(cascadeIndex));
			writeTextureRO(classifyTable, 2, m_classifySDFView);
			writeSampler(classifyTable, 3, sdfSampler);
			writeUniformBuffer(classifyTable, 4, ddgiBuffer, ddgiUBOSize);

		rhi::ArgumentTableHandle& traceRaysTable = m_traceRaysTables[frameCascadeIndex];
		traceRaysTable = device.createArgumentTable(rhi::ArgumentTableCreateDesc{.layout = m_traceRaysLayout, .lifetime = rhi::ArgumentTableLifetime::persistent});
		writeTextureRO(traceRaysTable, 0, m_probesDataView);
		writeBufferRW(traceRaysTable, 1, m_flaxResources->getActiveProbes(cascadeIndex));
		writeTextureRW(traceRaysTable, 2, m_probesTraceView);
		writeCombinedTextureRO(traceRaysTable, 3, m_traceSDFView, sdfSampler);
		writeSampler(traceRaysTable, 4, sdfSampler);
		if(atlasPass != nullptr && atlasPass->isInitialized())
		{
			writeTextureRO(traceRaysTable, 5, m_atlasDepthView);
			writeTextureRO(traceRaysTable, 6, m_atlasLightingView);
			writeBufferRW(traceRaysTable, 7, atlasPass->getChunksBuffer());
			writeBufferRW(traceRaysTable, 8, atlasPass->getCulledObjectsBuffer());
			writeBufferRW(traceRaysTable, 9, atlasPass->getObjectsBuffer());
		}
		writeUniformBuffer(traceRaysTable, 10, ddgiBuffer, ddgiUBOSize);
		if(!m_traceAlbedoView.isNull())
		{
			writeTextureRO(traceRaysTable, 11, m_traceAlbedoView);
		}
		if(view.iblEnvironmentView.isNull())
			writeTextureRO(traceRaysTable, 12, m_probesIrradianceViewA);
		else
			writeTextureSampled(
				traceRaysTable, 12, view.iblEnvironmentView);
		writeCombinedTextureRO(
			traceRaysTable, 13, m_probesDataView, m_fallbackSampler);
		writeCombinedTextureRO(
			traceRaysTable, 14, m_probesDistanceViewA, m_fallbackSampler);
		writeCombinedTextureRO(
			traceRaysTable, 15, m_probesIrradianceViewA, m_fallbackSampler);

		for(uint32_t parity = 0; parity < kHistoryParityCount; ++parity)
		{
			const uint32_t tableIndex = historyTableIndex(frameIndex, cascadeIndex, parity);
			const bool odd = (parity & 1u) != 0u;
			const rhi::TextureViewHandle distanceWrite =
				odd ? m_probesDistanceViewB : m_probesDistanceViewA;
			const rhi::TextureViewHandle distanceRead =
				odd ? m_probesDistanceViewA : m_probesDistanceViewB;
			const rhi::TextureViewHandle irradianceWrite =
				odd ? m_probesIrradianceViewB : m_probesIrradianceViewA;
			const rhi::TextureViewHandle irradianceRead =
				odd ? m_probesIrradianceViewA : m_probesIrradianceViewB;

			rhi::ArgumentTableHandle& distanceTable = m_distanceTables[tableIndex];
			distanceTable = device.createArgumentTable(rhi::ArgumentTableCreateDesc{.layout = m_distanceLayout, .lifetime = rhi::ArgumentTableLifetime::persistent});
			writeTextureRO(distanceTable, 0, m_probesTraceView);
			writeTextureRO(distanceTable, 1, m_probesDataView);
			writeTextureRW(distanceTable, 2, distanceWrite);
			writeBufferRW(distanceTable, 3, m_flaxResources->getActiveProbes(cascadeIndex));
			writeUniformBuffer(distanceTable, 4, ddgiBuffer, ddgiUBOSize);
			writeTextureRW(distanceTable, 5, distanceRead);

			rhi::ArgumentTableHandle& irradianceTable = m_irradianceTables[tableIndex];
			irradianceTable = device.createArgumentTable(rhi::ArgumentTableCreateDesc{.layout = m_irradianceLayout, .lifetime = rhi::ArgumentTableLifetime::persistent});
			writeTextureRO(irradianceTable, 0, m_probesTraceView);
			writeTextureRW(irradianceTable, 1, m_probesDataView);
			writeTextureRW(irradianceTable, 2, irradianceWrite);
			writeTextureRW(irradianceTable, 3, irradianceRead);
			writeBufferRW(irradianceTable, 4, m_flaxResources->getActiveProbes(cascadeIndex));
			writeUniformBuffer(irradianceTable, 5, ddgiBuffer, ddgiUBOSize);

			if(cascadeIndex == 0u)
			{
			const uint32_t debugTableIndex = frameIndex * kHistoryParityCount + parity;
			rhi::ArgumentTableHandle& debugViewsTable = m_debugViewsTables[debugTableIndex];
			debugViewsTable = device.createArgumentTable(rhi::ArgumentTableCreateDesc{.layout = m_debugViewsLayout, .lifetime = rhi::ArgumentTableLifetime::persistent});
			writeTextureRW(debugViewsTable, 0, m_debugAtlasView);
			writeTextureRO(debugViewsTable, 1, m_traceSDFView);
			writeTextureRO(debugViewsTable, 2, m_traceAlbedoView);
			writeTextureRO(debugViewsTable, 3, m_probesDataView);
			writeTextureRO(debugViewsTable, 4, m_probesTraceView);
			writeTextureRO(debugViewsTable, 5, distanceWrite);
			writeTextureRO(debugViewsTable, 6, irradianceWrite);
			writeTextureRO(debugViewsTable, 7,
			               m_atlasLightingView.isNull() ? irradianceWrite : m_atlasLightingView);
			writeSampler(debugViewsTable, 8, m_fallbackSampler);
			writeUniformBuffer(debugViewsTable, 9, ddgiBuffer, ddgiUBOSize);
			}
		}
	}
	}
	// --- Pipelines ---
#ifdef USE_SLANG
	  const auto createPipeline = [&](const uint32_t* spirv, size_t wordCount, const char* entryPoint,
	                                   rhi::ArgumentLayoutHandle layout, uint32_t pushSize,
	                                   rhi::Extent3D threadgroupSize, uint32_t variant)
  {
    const std::array<rhi::ArgumentLayoutHandle, 1> layouts{{layout}};
    const std::array<rhi::RootBindingDesc, 1> rootBindings{{
      rhi::RootBindingDesc{
        .slot = 0,
        .kind = rhi::RootBindingKind::constants,
        .visibility = rhi::ShaderStage::compute,
        .size = pushSize,
        .alignment = 4,
      },
    }};
    const std::span<const rhi::RootBindingDesc> activeRootBindings{
      rootBindings.data(), pushSize > 0u ? rootBindings.size() : 0u};
    const rhi::PipelineBindingSchemaStorage bindingSchema{layouts, activeRootBindings};
    const rhi::ComputePipelineDesc desc{
      .shaderStage = {
        .stage = rhi::ShaderStage::compute,
        .library = loadEmbeddedSpirvLibrary(
          device, spirv, wordCount * sizeof(uint32_t), entryPoint),
        .entryPoint = entryPoint,
	      },
	      .bindingSchema = bindingSchema.view(),
	      .threadgroupSize = threadgroupSize,
	      .specializationVariant = variant,
    };
    return device.createComputePipeline(desc);
  };

  // Cascade-specific shaders use a uint push constant; InitArgs uses its argument block.
  const uint32_t initArgsPushSize = sizeof(FlaxDDGIInitArgsPush);
	  m_classifyPipeline = createPipeline(ddgi_flax_classify_slang, std::size(ddgi_flax_classify_slang), "CS_Classify", m_classifyLayout, sizeof(FlaxDDGICascadePush), {32, 1, 1}, 0x1001u);
	  m_compactPipeline = createPipeline(ddgi_flax_init_args_slang, std::size(ddgi_flax_init_args_slang), "CS_CompactActiveProbes", m_initArgsLayout, initArgsPushSize, {256, 1, 1}, 0x1002u);
	  m_initArgsPipeline = createPipeline(ddgi_flax_init_args_slang, std::size(ddgi_flax_init_args_slang), "CS_UpdateProbesInitArgs", m_initArgsLayout, initArgsPushSize, {1, 1, 1}, 0x1008u);
	  m_traceRaysPipeline = createPipeline(ddgi_flax_trace_rays_slang, std::size(ddgi_flax_trace_rays_slang), "CS_TraceRays", m_traceRaysLayout, sizeof(FlaxDDGICascadePush), {64, 1, 1}, 0x1004u);
	  // Hardware-RT variant: MSC inline-RayQuery kernel using standard 3-slot
	  // ArgumentTables (slot 0=SRV t0..t10, slot 1=UAV u0..u1, slot 2=Sampler s0..s4)
	  // plus root constants (b0 = cascade push). Lowered transparently via MetalMscDescriptorBridge.
	  // Optional hardware RT: needs ray-query-in-compute and real (non-stub) kernels.
	  if(device.queryCapabilities().rayQueryInCompute
	     && std::size(ddgi_flax_trace_rays_rt_metallib) > 1u
	     && std::size(ddgi_flax_trace_rays_sdfmatch_metallib) > 1u)
	  {
		  const std::array<rhi::ArgumentBinding, 9> rtSrvBindings{{
			  {0,  rhi::ArgumentType::sampledTexture,        rhi::ShaderStage::compute, 1},
			  {1,  rhi::ArgumentType::sampledTexture,        rhi::ShaderStage::compute, 1},
			  {4,  rhi::ArgumentType::storageBuffer,         rhi::ShaderStage::compute, 1},
			  {5,  rhi::ArgumentType::sampledTexture,        rhi::ShaderStage::compute, 1},
			  {6,  rhi::ArgumentType::sampledTexture,        rhi::ShaderStage::compute, 1},
			  {7,  rhi::ArgumentType::sampledTexture,        rhi::ShaderStage::compute, 1},
			  {8,  rhi::ArgumentType::sampledTexture,        rhi::ShaderStage::compute, 1},
			  {9,  rhi::ArgumentType::sampledTexture,        rhi::ShaderStage::compute, 1},
			  {10, rhi::ArgumentType::accelerationStructure, rhi::ShaderStage::compute, 1},
		  }};
		  const std::array<rhi::ArgumentBinding, 2> rtUavBindings{{
			  {0, rhi::ArgumentType::storageBuffer,  rhi::ShaderStage::compute, 1},
			  {1, rhi::ArgumentType::storageTexture, rhi::ShaderStage::compute, 1},
		  }};
		  const std::array<rhi::ArgumentBinding, 5> rtSmpBindings{{
			  {0, rhi::ArgumentType::sampler, rhi::ShaderStage::compute, 1},
			  {1, rhi::ArgumentType::sampler, rhi::ShaderStage::compute, 1},
			  {2, rhi::ArgumentType::sampler, rhi::ShaderStage::compute, 1},
			  {3, rhi::ArgumentType::sampler, rhi::ShaderStage::compute, 1},
			  {4, rhi::ArgumentType::sampler, rhi::ShaderStage::compute, 1},
		  }};
		  m_traceRaysRTSrvLayout = device.createArgumentLayout({.bindings = rtSrvBindings, .debugName = "FlaxDDGI.TraceRaysRT.SRV"});
		  m_traceRaysRTUavLayout = device.createArgumentLayout({.bindings = rtUavBindings, .debugName = "FlaxDDGI.TraceRaysRT.UAV"});
		  m_traceRaysRTSamplerLayout = device.createArgumentLayout({.bindings = rtSmpBindings, .debugName = "FlaxDDGI.TraceRaysRT.SMP"});

		  const uint32_t rtTableCount = m_frameCount * m_flaxResources->getCascadeCount();
		  m_traceRaysRTSrvTables.resize(rtTableCount);
		  m_traceRaysRTUavTables.resize(rtTableCount);
		  m_traceRaysRTSamplerTables.resize(rtTableCount);
		  for (uint32_t i = 0; i < rtTableCount; ++i)
		  {
			  m_traceRaysRTSrvTables[i] = device.createArgumentTable({.layout = m_traceRaysRTSrvLayout, .lifetime = rhi::ArgumentTableLifetime::persistent, .debugName = "FlaxDDGI.RT.SRV"});
			  m_traceRaysRTUavTables[i] = device.createArgumentTable({.layout = m_traceRaysRTUavLayout, .lifetime = rhi::ArgumentTableLifetime::persistent, .debugName = "FlaxDDGI.RT.UAV"});
			  m_traceRaysRTSamplerTables[i] = device.createArgumentTable({.layout = m_traceRaysRTSamplerLayout, .lifetime = rhi::ArgumentTableLifetime::persistent, .debugName = "FlaxDDGI.RT.SMP"});
		  }

		  const std::array<rhi::ArgumentLayoutHandle, 3> layouts{{
			  m_traceRaysRTSrvLayout, m_traceRaysRTUavLayout, m_traceRaysRTSamplerLayout
		  }};
		  const std::array<rhi::RootBindingDesc, 1> roots{{
			  rhi::RootBindingDesc{
				  .slot = kPrimaryRootConstantsSlot,
				  .kind = rhi::RootBindingKind::constants,
				  .visibility = rhi::ShaderStage::compute,
				  .size = 16u,
				  .alignment = 16u,
			  },
		  }};
		  const rhi::PipelineBindingSchemaStorage schema{layouts, roots};
		  const auto createRTKernelPipeline = [&](const uint8_t* metallib, size_t byteCount, uint32_t variant, const char* name) {
			  rhi::ShaderLibraryHandle lib = device.createShaderLibrary(rhi::ShaderLibraryDesc{
				  .format = rhi::ShaderIRFormat::metalLibrary,
				  .data = std::as_bytes(std::span{metallib, byteCount}),
				  .debugName = name,
			  });
			  const rhi::ComputePipelineDesc desc{
				  .shaderStage = {.stage = rhi::ShaderStage::compute, .library = lib, .entryPoint = "CS_TraceRays"},
				  .bindingSchema = schema.view(),
				  .threadgroupSize = {64, 1, 1},
				  .specializationVariant = variant,
				  .bindingABI = rhi::ComputeBindingABI::mscRootSignature,
			  };
			  return device.createComputePipeline(desc);
		  };
		  m_traceRaysRTPipeline = createRTKernelPipeline(ddgi_flax_trace_rays_rt_metallib, std::size(ddgi_flax_trace_rays_rt_metallib), 0x1009u, "FlaxDDGI.TraceRaysRT");
		  m_traceRaysMatchPipeline = createRTKernelPipeline(ddgi_flax_trace_rays_sdfmatch_metallib, std::size(ddgi_flax_trace_rays_sdfmatch_metallib), 0x100Au, "FlaxDDGI.TraceRaysSDFMatch");
	  }
	  m_distancePipeline = createPipeline(ddgi_flax_update_distance_slang, std::size(ddgi_flax_update_distance_slang), "CS_UpdateDistance", m_distanceLayout, sizeof(FlaxDDGICascadePush), {8, 8, 1}, 0x1005u);
	  m_irradiancePipeline = createPipeline(ddgi_flax_update_irradiance_slang, std::size(ddgi_flax_update_irradiance_slang), "CS_UpdateIrradiance", m_irradianceLayout, sizeof(FlaxDDGICascadePush), {8, 8, 1}, 0x1006u);
	  m_debugViewsPipeline = createPipeline(ddgi_flax_debug_views_slang, std::size(ddgi_flax_debug_views_slang), "CS_FlaxGIDebugViews", m_debugViewsLayout, sizeof(FlaxGIDebugViewPush), {8, 8, 1}, 0x1007u);
#endif

  m_pipelinesCreated = true;
  m_debugTextureId = m_bindings.registerDebugTexture
    ? m_bindings.registerDebugTexture(m_debugAtlasView) : 0u;

  LOGI("FlaxDDGIPass initialized: %u cascades, %u max probes, %u max batches, 7 pipelines + debug atlas",
       m_flaxResources->getCascadeCount(),
       m_flaxResources->getMaxProbesPerCascade(),
       m_flaxResources->getMaxBatchesPerCascade());
}

void FlaxDDGIPass::shutdownResources()
{
  m_pipelinesCreated = false;
  m_textureLayoutsInitialized = false;
  m_outputState.reset();
  m_probeUpdateOffsets.clear();
  m_priorityProbeUpdateOffsets.clear();
  if (!m_device)
  {
    m_classifyTables.clear();
    m_initArgsTables.clear();
    m_traceRaysTables.clear();
    m_distanceTables.clear();
    m_irradianceTables.clear();
    m_debugViewsTables.clear();
    m_ddgiUniformBuffers.clear();
    m_debugReadbackBuffers.clear();
    m_debugReadbackSourceFrames.clear();
    m_frameCount = 0u;
    m_flaxResources = nullptr;
    return;
  }

  if(m_debugTextureId != 0)
  {
    if(m_bindings.unregisterDebugTexture)
      m_bindings.unregisterDebugTexture(m_debugTextureId);
    m_debugTextureId = 0;
  }

  auto destroyPipeline = [&](rhi::PipelineHandle& h) { if (!h.isNull()) m_device->destroyPipeline(h); h = {}; };
  auto destroyTable = [&](rhi::ArgumentTableHandle& h) { if (!h.isNull()) m_device->destroyArgumentTable(h); h = {}; };
  auto destroyLayout = [&](rhi::ArgumentLayoutHandle& h) { if (!h.isNull()) m_device->destroyArgumentLayout(h); h = {}; };
  auto destroyView = [&](rhi::TextureViewHandle& h) { if (!h.isNull()) m_device->destroyTextureView(h); h = {}; };

  destroyPipeline(m_classifyPipeline);
  destroyPipeline(m_initArgsPipeline);
  destroyPipeline(m_compactPipeline);
  destroyPipeline(m_traceRaysPipeline);
  destroyPipeline(m_traceRaysRTPipeline);
  destroyPipeline(m_traceRaysMatchPipeline);
  destroyPipeline(m_distancePipeline);
  destroyPipeline(m_irradiancePipeline);
  destroyPipeline(m_debugViewsPipeline);

  const auto destroyTables = [&](auto& tables)
  {
    for(rhi::ArgumentTableHandle& table : tables) destroyTable(table);
    tables.clear();
  };
  destroyTables(m_classifyTables);
  destroyTables(m_initArgsTables);
  destroyTables(m_traceRaysTables);
  destroyTables(m_traceRaysRTSrvTables);
  destroyTables(m_traceRaysRTUavTables);
  destroyTables(m_traceRaysRTSamplerTables);
  destroyTables(m_distanceTables);
  destroyTables(m_irradianceTables);
  destroyTables(m_debugViewsTables);

  destroyLayout(m_classifyLayout);
  destroyLayout(m_initArgsLayout);
  destroyLayout(m_traceRaysLayout);
  destroyLayout(m_traceRaysRTSrvLayout);
  destroyLayout(m_traceRaysRTUavLayout);
  destroyLayout(m_traceRaysRTSamplerLayout);
  destroyLayout(m_distanceLayout);
  destroyLayout(m_irradianceLayout);
  destroyLayout(m_debugViewsLayout);

  destroyView(m_probesDataView);
  destroyView(m_probesTraceView);
  destroyView(m_probesIrradianceViewA);
  destroyView(m_probesIrradianceViewB);
  destroyView(m_probesDistanceViewA);
  destroyView(m_probesDistanceViewB);
  destroyView(m_classifySDFView);
  destroyView(m_traceSDFView);
	destroyView(m_atlasDepthView);
	destroyView(m_atlasLightingView);
	destroyView(m_traceAlbedoView);
	destroyView(m_debugAtlasView);
	if(!m_debugAtlas.isNull())
	{
		m_device->destroyTexture(m_debugAtlas);
		m_debugAtlas = {};
	}

	for(rhi::BufferHandle& buffer : m_ddgiUniformBuffers)
	{
		if(!buffer.isNull()) m_device->destroyBuffer(buffer);
		buffer = {};
	}
	for(rhi::BufferHandle& buffer : m_debugReadbackBuffers)
	{
		if(!buffer.isNull()) m_device->destroyBuffer(buffer);
		buffer = {};
	}
	m_ddgiUniformBuffers.clear();
	m_debugReadbackBuffers.clear();
	m_debugReadbackSourceFrames.clear();
	m_frameCount = 0u;
	if (!m_fallbackSampler.isNull()) { m_device->destroySampler(m_fallbackSampler); m_fallbackSampler = {}; }
	if (!m_traceReadbackBuffer.isNull()) { m_device->destroyBuffer(m_traceReadbackBuffer); m_traceReadbackBuffer = {}; }

	m_debugSnapshot = {};
	m_debugAtlasSourceFrame = 0;
	m_consumedResetRequestId = 0;
	m_consumedRunToStageRequestId = 0;
	m_flaxResources = nullptr;
  m_device = nullptr;
}

PassNode::HandleSlice<PassResourceDependency> FlaxDDGIPass::getDependencies() const
{
  return {nullptr, 0};
}

FlaxGISpatialSnapshot FlaxDDGIPass::captureSpatialSnapshot() const
{
  FlaxGISpatialSnapshot snapshot{};
  if(m_bindings.view.cascadeDescs == nullptr || m_flaxResources == nullptr)
  {
    return snapshot;
  }

  const uint32_t cascadeCount = m_flaxResources->getCascadeCount();
  snapshot.cascadeCount = std::min(cascadeCount, kFlaxGIMaxPublishedCascades);
  if(cascadeCount == 0u || cascadeCount > kFlaxGIMaxPublishedCascades)
  {
    return snapshot;
  }

  const auto& cascades = *m_bindings.view.cascadeDescs;
  const auto& probesPerCascade = m_flaxResources->getProbesPerCascade();
  if(cascades.size() < cascadeCount || probesPerCascade.size() < cascadeCount)
  {
    return snapshot;
  }

  const glm::uvec3 sharedCounts = probesPerCascade[0];
  snapshot.probeCounts = {sharedCounts.x, sharedCounts.y, sharedCounts.z};
  bool complete = sharedCounts.x != 0u && sharedCounts.y != 0u && sharedCounts.z != 0u;
  for(uint32_t c = 0; c < cascadeCount; ++c)
  {
    const DDGICascadeDesc& cascade = cascades[c];
    const glm::uvec3 counts = probesPerCascade[c];
    FlaxGICascadeSpatialSnapshot& publishedCascade = snapshot.cascades[c];
    publishedCascade.origin = {
      cascade.snappedOrigin.x, cascade.snappedOrigin.y, cascade.snappedOrigin.z};
    publishedCascade.spacing = cascade.probeSpacing;
    publishedCascade.blendOrigin = {
      cascade.blendOrigin.x, cascade.blendOrigin.y, cascade.blendOrigin.z};
    publishedCascade.scrollOffset = {
      cascade.scrollOffset.x, cascade.scrollOffset.y, cascade.scrollOffset.z};

    complete = complete
      && cascade.enabled
      && cascade.probeSpacing > 0.0f
      && counts.x == sharedCounts.x
      && counts.y == sharedCounts.y
      && counts.z == sharedCounts.z
      && cascade.probeCountX == counts.x
      && cascade.probeCountY == counts.y
      && cascade.probeCountZ == counts.z;
  }
  snapshot.valid = complete;
  return snapshot;
}

// Build FlaxDDGIData from renderer state while sourcing all sampling-space
// fields from the snapshot that will be published with the output atlas.
static shaderio::FlaxDDGIData buildFlaxDDGIData(
  const FlaxDDGIView& view,
  const FlaxGISpatialSnapshot& spatialSnapshot)
{
  const DDGIConfig& config = *view.config;
  const std::vector<DDGICascadeDesc>* cascadeDescs = view.cascadeDescs;
  const glm::vec3 viewPos = spatialSnapshot.cascadeCount == 0u
    ? view.lastCameraPosition
    : glm::vec3{
        spatialSnapshot.cascades[0].blendOrigin[0],
        spatialSnapshot.cascades[0].blendOrigin[1],
        spatialSnapshot.cascades[0].blendOrigin[2]};

  shaderio::FlaxDDGIData ddgi{};
  ddgi.probesCounts = shaderio::uvec4{
    spatialSnapshot.probeCounts[0],
    spatialSnapshot.probeCounts[1],
    spatialSnapshot.probeCounts[2],
    spatialSnapshot.cascadeCount};
  ddgi.irradianceGamma = config.ddgiGamma;
  ddgi.probeHistoryWeight = config.probeHistoryWeight;
  ddgi.rayMaxDistance = config.maxDistance;
  ddgi.indirectLightingIntensity = config.indirectLightingIntensity;
  ddgi.viewPos = shaderio::vec4{
    viewPos.x, viewPos.y, viewPos.z, static_cast<float>(config.raysPerProbe)};
  ddgi.fallbackIrradiance = shaderio::vec4{config.fallbackIrradiance.x, config.fallbackIrradiance.y, config.fallbackIrradiance.z, config.fallbackIrradiance.w};

  ddgi.environmentParams = shaderio::vec4{
    view.iblEnvironmentEnabled ? 1.0f : 0.0f,
    view.iblEnvironmentIntensity, 0.0f, 0.0f};

  // Populate SDF bounds from GlobalSDFPass volume
  {
    const GlobalSDFPass* sdfPass = view.sdfPass;
    if (sdfPass)
    {
      const auto& vol = sdfPass->getVolume();
      ddgi.sdfBoundsMinAndVoxel = shaderio::vec4{vol.worldBoundsMin.x, vol.worldBoundsMin.y, vol.worldBoundsMin.z, vol.voxelSize};
      ddgi.sdfBoundsMaxAndRes = shaderio::vec4{vol.worldBoundsMax.x, vol.worldBoundsMax.y, vol.worldBoundsMax.z, static_cast<float>(vol.resolution)};
    }
    else
    {
      // Fallback: use config-driven bounds (giDistance around camera)
      const float halfExt = config.giDistance;
      ddgi.sdfBoundsMinAndVoxel = shaderio::vec4{-halfExt, -halfExt, -halfExt, halfExt * 2.0f / 128.0f};
		ddgi.sdfBoundsMaxAndRes = shaderio::vec4{halfExt, halfExt, halfExt, 128.0f};
	}
  }

  // Populate scene light direction/color from renderer cache
  {
	const glm::vec3& lightDir = view.cachedLightDirection;
	const glm::vec3& lightColor = view.cachedLightColor;
	ddgi.sceneLightDirection = shaderio::vec4{lightDir.x, lightDir.y, lightDir.z, 0.0f};
	ddgi.sceneLightColor = shaderio::vec4{lightColor.x, lightColor.y, lightColor.z, 0.0f};
  }

  const size_t radianceSourceTotal = view.radianceSources != nullptr
    ? view.radianceSources->size() : 0u;
  const uint32_t radianceSourceCount = static_cast<uint32_t>(std::min<size_t>(
    radianceSourceTotal, static_cast<size_t>(shaderio::LFlaxDDGIMaxRadianceSources)));
  ddgi.radianceSourceParams = shaderio::uvec4{radianceSourceCount, 0u, 0u, 0u};
  for (uint32_t sourceIndex = 0; sourceIndex < radianceSourceCount; ++sourceIndex)
  {
    ddgi.radianceSources[sourceIndex] = (*view.radianceSources)[sourceIndex];
  }

  for (uint32_t c = 0; c < ddgi.probesCounts.w; ++c)
  {
    const FlaxGICascadeSpatialSnapshot& publishedCascade =
      spatialSnapshot.cascades[c];
    ddgi.probesOriginAndSpacing[c] = shaderio::vec4{
      publishedCascade.origin[0], publishedCascade.origin[1],
      publishedCascade.origin[2], publishedCascade.spacing};
    ddgi.blendOrigin[c] = shaderio::vec4{
      publishedCascade.blendOrigin[0], publishedCascade.blendOrigin[1],
      publishedCascade.blendOrigin[2], 0.0f};
    ddgi.probesScrollOffsets[c] = shaderio::ivec4{
      publishedCascade.scrollOffset[0], publishedCascade.scrollOffset[1],
      publishedCascade.scrollOffset[2], 0};
    if(cascadeDescs != nullptr && c < cascadeDescs->size())
    {
      const DDGICascadeDesc& cascade = (*cascadeDescs)[c];
      ddgi.probesScrollDeltas[c] = shaderio::ivec4{
        cascade.scrollDelta.x, cascade.scrollDelta.y, cascade.scrollDelta.z, 0};
    }
  }

  return ddgi;
}

void FlaxDDGIPass::writeFlaxDDGIDataToBuffer(
  uint32_t frameIndex, const FlaxGISpatialSnapshot& spatialSnapshot,
  const std::array<uint32_t, FlaxDDGIResources::kMaxCascades>& cascadeBudgets) const
{
	if(frameIndex >= m_ddgiUniformBuffers.size() || m_device == nullptr) return;
	const FlaxDDGIView& view = m_bindings.view;
	if(view.config == nullptr) return;
	shaderio::FlaxDDGIData ddgi = buildFlaxDDGIData(view, spatialSnapshot);
	const uint32_t cascadeCount = m_flaxResources->getCascadeCount();
	const uint32_t globalBudget = view.config->maxUpdatedProbesPerFrame;
	for(uint32_t cascadeIndex = 0; cascadeIndex < cascadeCount; ++cascadeIndex)
	{
		const uint32_t updateOffset = cascadeIndex < m_probeUpdateOffsets.size()
			? m_probeUpdateOffsets[cascadeIndex] : 0u;
		const uint32_t priorityUpdateOffset = cascadeIndex < m_priorityProbeUpdateOffsets.size()
			? m_priorityProbeUpdateOffsets[cascadeIndex] : 0u;
		ddgi.updateParams[cascadeIndex] = shaderio::uvec4{
			updateOffset, cascadeBudgets[cascadeIndex], priorityUpdateOffset,
			globalBudget == 0u ? 1u : 0u};
	}
	void* dst = m_device->mapBuffer(m_ddgiUniformBuffers[frameIndex]);
	std::memcpy(dst, &ddgi, sizeof(ddgi));
}

bool FlaxDDGIPass::plansFullOutputUpdate(const DebugPassOptions& debugOptions,
                                         uint64_t temporalFrameCounter) const
{
  const FlaxDDGIView& view = m_bindings.view;
  if(!isReady() || m_frameCount == 0u
     || !m_bindings.isFlaxStyleDDGIRequested || !m_bindings.isFlaxStyleDDGIRequested()
     || view.config == nullptr || view.cascadeDescs == nullptr
     || m_flaxResources->getCascadeCount() == 0u
     || m_flaxResources->getMaxProbesPerCascade() == 0u)
  {
    return false;
  }

  const bool runToStageRequested = isNewFlaxGIDebugRequest(
    debugOptions.flaxGIRunToStageRequestId, m_consumedRunToStageRequestId);
  const DDGIConfig& config = *view.config;
  if(config.flaxGIFreeze && !config.flaxGISingleStep && !runToStageRequested)
  {
    return false;
  }

  const FlaxGIDebugStage stopAfterStage = runToStageRequested
    ? debugOptions.flaxGIRunToStage
    : FlaxGIDebugStage::updateIrradiance;
  if(!shouldExecuteFlaxGIStage(FlaxGIDebugStage::updateIrradiance, stopAfterStage))
    return false;

  const bool forceUpdate = hasPendingReset(debugOptions)
    || config.flaxGISingleStep || runToStageRequested
    || !m_outputState.publishedSnapshot().isValid();
  return buildFlaxGICascadeSchedule(
    config, *view.cascadeDescs,
    temporalFrameCounter, m_flaxResources->getCascadeCount(),
    m_flaxResources->getMaxProbesPerCascade(), forceUpdate).hasUpdates();
}

bool FlaxDDGIPass::hasPendingReset(const DebugPassOptions& debugOptions) const
{
  return isReady() && m_bindings.isFlaxStyleDDGIRequested
    && m_bindings.isFlaxStyleDDGIRequested() &&
    (m_runtimeResetRequested ||
     isNewFlaxGIDebugRequest(
       debugOptions.flaxGIResetRequestId, m_consumedResetRequestId));
}

FlaxGIOutputSnapshot FlaxDDGIPass::getLightingOutputSnapshot(
  const DebugPassOptions& debugOptions, uint64_t temporalFrameCounter) const
{
  const bool willPublish = plansFullOutputUpdate(debugOptions, temporalFrameCounter);
  const bool willInvalidate = hasPendingReset(debugOptions);
  const FlaxGISpatialSnapshot pendingSpatial = willPublish
    ? captureSpatialSnapshot() : FlaxGISpatialSnapshot{};
  return m_outputState.selectSnapshotForFrame(
    willPublish, willInvalidate, pendingSpatial);
}

FlaxGIDebugViewSet FlaxDDGIPass::getDebugViewSet() const
{
  return FlaxGIDebugViewSet{
    .textureId = m_debugTextureId,
    .atlasWidth = kDebugAtlasWidth,
    .atlasHeight = kDebugAtlasHeight,
    .columns = 4u,
    .rows = 2u,
    .sourceFrame = m_debugAtlasSourceFrame,
  };
}

void FlaxDDGIPass::markDebugStage(FlaxGIDebugStage stage, FlaxGIDebugStageState state,
                                  uint64_t frame, std::string_view reason) const
{
  const size_t index = static_cast<size_t>(stage);
  if(index >= m_debugSnapshot.stages.size()) return;
  FlaxGIDebugStageStatus& status = m_debugSnapshot.stages[index];
  status.state = state;
  status.lastExecutedFrame = frame;
  status.outputVersion = frame;
  status.reason = reason;
}

void FlaxDDGIPass::readDebugTelemetry(uint32_t frameIndex, uint32_t maximumProbeCount) const
{
  if(m_device == nullptr || frameIndex >= m_debugReadbackBuffers.size()
     || frameIndex >= m_debugReadbackSourceFrames.size()
     || m_debugReadbackSourceFrames[frameIndex] == 0
     || m_debugReadbackBuffers[frameIndex].isNull())
  {
    return;
  }

  const auto* words = static_cast<const uint32_t*>(m_device->mapBuffer(m_debugReadbackBuffers[frameIndex]));
  if(words == nullptr) return;

  FlaxGIDebugTelemetry telemetry{};
  telemetry.sourceFrame = m_debugReadbackSourceFrames[frameIndex];
  telemetry.gpuReadbackValid = true;
  telemetry.classifiedActiveProbeCount = words[0];
  telemetry.activeProbeCountValid = isFlaxGIActiveProbeCountValid(words[0], maximumProbeCount);
  telemetry.expectedDispatch = computeFlaxGIIndirectDispatch(
    words[0], maximumProbeCount, words[1]);
  telemetry.actualDispatch = FlaxGIIndirectDispatch{
    .activeProbeCount = telemetry.expectedDispatch.activeProbeCount,
    .trace = {words[2], words[3], words[4]},
    .distance = {words[5], words[6], words[7]},
    .irradiance = {words[8], words[9], words[10]},
  };
  telemetry.indirectArgsValid = telemetry.actualDispatch == telemetry.expectedDispatch;
  m_debugSnapshot.telemetry = telemetry;
  markDebugStage(FlaxGIDebugStage::classify,
                 telemetry.activeProbeCountValid ? FlaxGIDebugStageState::valid
                                                 : FlaxGIDebugStageState::invalid,
                 telemetry.sourceFrame,
                 telemetry.activeProbeCountValid ? std::string_view{}
                                                 : std::string_view{"Probe volume exists but Classify produced no active probes"});
  markDebugStage(FlaxGIDebugStage::initArgs,
                 telemetry.indirectArgsValid ? FlaxGIDebugStageState::valid
                                             : FlaxGIDebugStageState::invalid,
                 telemetry.sourceFrame,
                 telemetry.indirectArgsValid ? std::string_view{}
                                             : std::string_view{"Indirect dispatch does not match active probe count"});
  m_device->unmapBuffer(m_debugReadbackBuffers[frameIndex]);
}

bool FlaxDDGIPass::recordDebugReadback(rhi::CommandBuffer& cmd, uint32_t frameIndex,
                                       uint64_t sourceFrame,
                                       rhi::ComputeEncoder* activeEncoder) const
{
  if(frameIndex >= m_debugReadbackBuffers.size()
     || m_debugReadbackBuffers[frameIndex].isNull()) return false;

  cmd.barrier(rhi::StageFlags::compute, rhi::StageFlags::transfer, rhi::HazardFlags::bufferWrites);
  rhi::ComputeEncoder* copy = activeEncoder != nullptr
    ? activeEncoder : cmd.beginComputePass();
  copy->copyBuffer(m_flaxResources->getActiveProbes(0), 0,
                   m_debugReadbackBuffers[frameIndex], 0, sizeof(uint32_t));
  copy->copyBuffer(m_flaxResources->getActiveProbes(0), 3u * sizeof(uint32_t),
                   m_debugReadbackBuffers[frameIndex], sizeof(uint32_t), sizeof(uint32_t));
  copy->copyBuffer(m_flaxResources->getUpdateProbesInitArgs(), 0,
                   m_debugReadbackBuffers[frameIndex], 2u * sizeof(uint32_t),
                   9u * sizeof(uint32_t));
  if(activeEncoder == nullptr)
    cmd.endEncoding();
  m_debugReadbackSourceFrames[frameIndex] = sourceFrame;
  return true;
}

void FlaxDDGIPass::executeDebugViews(rhi::CommandBuffer& cmd, const PassContext& context,
                                     rhi::ArgumentTableHandle table,
                                     uint64_t temporalFrameCounter) const
{
  if(context.params == nullptr || !context.params->debugOptions.flaxGIDebugOverlayEnabled
     || m_debugViewsPipeline.isNull() || table.isNull()) return;

  const FlaxGIDebugViewPush push{
    .sdfSlice = glm::clamp(context.params->debugOptions.flaxGIDebugSDFSlice, 0.0f, 1.0f),
    .exposure = std::max(context.params->debugOptions.flaxGIDebugExposure, 0.001f),
    .chromaBoost = glm::clamp(context.params->debugOptions.flaxGIDebugChromaBoost, 1.0f, 2.0f),
    .viewMask = context.params->debugOptions.flaxGIDebugViewMask,
    .surfaceAtlasAvailable = 0u, // Surface Atlas raster path is not implemented yet.
    .probeOverviewPage =
      static_cast<uint32_t>(std::max(context.params->debugOptions.flaxGIProbeOverviewPage, 0)),
  };

  cmd.beginEvent("DDGI.DebugViews");
  rhi::ComputeEncoder* enc = cmd.beginComputePass();
  enc->setPipeline(m_debugViewsPipeline);
  enc->setArgumentTable(0, table);
  enc->setRootConstants(kPrimaryRootConstantsSlot, std::as_bytes(std::span{&push, 1}));
  enc->dispatch({(kDebugAtlasWidth + 7u) / 8u, (kDebugAtlasHeight + 7u) / 8u, 1u});
  cmd.endEncoding();
  cmd.barrier(rhi::StageFlags::compute, rhi::StageFlags::fragmentShader,
              rhi::HazardFlags::textureWrites);
  cmd.endEvent();
  m_debugAtlasSourceFrame = temporalFrameCounter;
}

void FlaxDDGIPass::maybeRecordTraceReadback(rhi::CommandBuffer& cmd, const DebugPassOptions& debugOptions,
                                          uint64_t temporalFrameCounter) const
{
  const uint32_t targetFrame = debugOptions.ddgiTraceReadbackFrame;
  if(targetFrame == 0u || m_traceReadbackDone || m_flaxResources == nullptr)
    return;
  const uint64_t counter = temporalFrameCounter;
  const rhi::Extent2D extent = m_flaxResources->getTraceExtent();
  if(m_traceReadbackPendingFrame == 0u)
  {
    if(counter != targetFrame || extent.width == 0u || extent.height == 0u)
      return;
    if(m_traceReadbackBuffer.isNull())
    {
      m_traceReadbackBuffer = m_device->createBuffer(rhi::BufferDesc{
        .size = uint64_t(extent.width) * extent.height * 8u,
        .usage = rhi::BufferUsageFlags::transferDst,
        .memoryUsage = rhi::MemoryUsage::gpuToCpu,
        .debugName = "FlaxDDGI.TraceReadback",
      });
    }
    if(m_traceReadbackBuffer.isNull())
      return;
    cmd.barrier(rhi::StageFlags::compute, rhi::StageFlags::transfer,
                rhi::HazardFlags::textureWrites);
    rhi::ComputeEncoder* copy = cmd.beginComputePass();
    rhi::BufferTextureCopyDesc copyDesc{};
    copyDesc.buffer = m_traceReadbackBuffer;
    copyDesc.texture = m_flaxResources->getProbesTrace();
    copyDesc.width = extent.width;
    copyDesc.height = extent.height;
    copy->copyTextureToBuffer(copyDesc);
    cmd.endEncoding();
    m_traceReadbackPendingFrame = counter;
    LOGI("[DDGI-RT-verify] probesTrace readback recorded at frame %llu (%ux%u)",
         static_cast<unsigned long long>(counter), extent.width, extent.height);
    return;
  }
  if(counter < m_traceReadbackPendingFrame + 2u)
    return;
  m_device->waitIdle();
  const auto* data = static_cast<const uint16_t*>(m_device->mapBuffer(m_traceReadbackBuffer));
  if(data == nullptr)
  {
    m_traceReadbackDone = true;
    return;
  }
  const auto decodeHalf = [](uint16_t h) -> float {
    const uint32_t sign = (h >> 15) & 0x1u;
    const uint32_t exp = (h >> 10) & 0x1fu;
    const uint32_t mant = h & 0x3ffu;
    float value;
    if(exp == 0u) value = std::ldexp(static_cast<float>(mant), -24);
    else if(exp == 31u) value = mant != 0u ? NAN : INFINITY;
    else value = std::ldexp(static_cast<float>(mant + 1024u), static_cast<int>(exp) - 25);
    return sign != 0u ? -value : value;
  };
  const uint64_t texelCount = uint64_t(extent.width) * extent.height;
  uint64_t written = 0u, farCount = 0u, brightCount = 0u, zeroRadiance = 0u;
  double sumR = 0.0, sumG = 0.0, sumB = 0.0, sumDist = 0.0;
  for(uint64_t i = 0; i < texelCount; ++i)
  {
    const float r = decodeHalf(data[i * 4u + 0u]);
    const float g = decodeHalf(data[i * 4u + 1u]);
    const float b = decodeHalf(data[i * 4u + 2u]);
    const float d = decodeHalf(data[i * 4u + 3u]);
    if(!(d > 0.0f))
      continue;
    ++written;
    sumR += r; sumG += g; sumB += b; sumDist += d;
    if(d >= 47.5f) ++farCount;
    if(std::max(std::max(r, g), b) > 4.0f) ++brightCount;
    if(r + g + b <= 0.0f) ++zeroRadiance;
  }
  const double inv = written != 0u ? 1.0 / static_cast<double>(written) : 0.0;
  LOGI("[DDGI-RT-verify] frame=%llu texels=%llu written=%llu meanRGB=(%.4f,%.4f,%.4f) "
       "meanDist=%.3f farPct=%.2f brightPct=%.2f zeroRadiancePct=%.2f",
       static_cast<unsigned long long>(m_traceReadbackPendingFrame),
       static_cast<unsigned long long>(texelCount),
       static_cast<unsigned long long>(written),
       sumR * inv, sumG * inv, sumB * inv, sumDist * inv,
       100.0 * static_cast<double>(farCount) * inv,
       100.0 * static_cast<double>(brightCount) * inv,
       100.0 * static_cast<double>(zeroRadiance) * inv);
  m_device->unmapBuffer(m_traceReadbackBuffer);
  m_traceReadbackDone = true;
}

void FlaxDDGIPass::execute(const PassContext& context) const
{
  const FlaxDDGIView& view = m_bindings.view;
  if (!m_device || !m_flaxResources || !m_flaxResources->isInitialized()
      || view.config == nullptr || view.cascadeDescs == nullptr
      || !m_bindings.isFlaxStyleDDGIRequested
      || !m_pipelinesCreated || m_frameCount == 0u || context.commandBuffer == nullptr
      || context.passBindings == nullptr)
  {
    return;
  }

  if (!m_bindings.isFlaxStyleDDGIRequested())
    return;

  // RTGI and Reference PT fully replace Flax DDGI; skip the pass when either is active.
  if ((context.rtSchedule != nullptr && context.rtSchedule->entryCount > 0u)
      || (context.introSchedule != nullptr && context.introSchedule->mode == IntroMode::Reference))
  {
    if (m_bindings.noteSubstituteSuppressed)
      m_bindings.noteSubstituteSuppressed();
    return;
  }
  if (m_bindings.noteSubstituteExecuted)
    m_bindings.noteSubstituteExecuted();

  const DDGIConfig& ddgiConfig = *view.config;
  const DebugPassOptions defaultDebugOptions{};
  const DebugPassOptions& debugOptions = context.params != nullptr
    ? context.params->debugOptions : defaultDebugOptions;
  const bool runToStageRequested = isNewFlaxGIDebugRequest(
    debugOptions.flaxGIRunToStageRequestId, m_consumedRunToStageRequestId);
  const bool debugTelemetryRequested =
    debugOptions.flaxGIDebugTelemetryEnabled || runToStageRequested;
  const FlaxGIDebugStage stopAfterStage = runToStageRequested
    ? debugOptions.flaxGIRunToStage
    : FlaxGIDebugStage::updateIrradiance;
  const bool updateRequested = !ddgiConfig.flaxGIFreeze
    || ddgiConfig.flaxGISingleStep || runToStageRequested;
  const bool resetRequested = hasPendingReset(debugOptions);
  if(!updateRequested && !resetRequested) return;

  rhi::CommandBuffer& cmd = *context.commandBuffer;
  // A314: the frame serial is a frame binding, not a renderer getter.
  const uint64_t sourceFrame = context.passBindings->temporalFrameCounter;
  const uint32_t cascadeCount = m_flaxResources->getCascadeCount();
  const uint32_t totalProbes = m_flaxResources->getMaxProbesPerCascade();
  const bool forceUpdate = resetRequested || ddgiConfig.flaxGISingleStep
    || runToStageRequested || !m_outputState.publishedSnapshot().isValid();
  const FlaxGICascadeSchedule cascadeSchedule = buildFlaxGICascadeSchedule(
    ddgiConfig, *view.cascadeDescs, sourceFrame,
    cascadeCount, totalProbes, forceUpdate);
  if(updateRequested && !cascadeSchedule.hasUpdates() && !resetRequested)
    return;
  const rhi::TextureSubresourceRange flaxTextureRange{
    .aspect = rhi::TextureAspect::color,
    .baseMipLevel = 0,
    .levelCount = 1,
    .baseArrayLayer = 0,
    .layerCount = 1,
  };
  cmd.beginEvent("FlaxDDGIPass");

  bool initializedThisFrame = false;
  if (!m_textureLayoutsInitialized)
  {
    const auto makeInitBarrier = [](rhi::TextureHandle texture)
    {
      return rhi::TextureBarrier{
        .texture = texture,
        .before = rhi::ResourceState::Undefined,
        .after = rhi::ResourceState::General,
        .range = {
          .aspect = rhi::TextureAspect::color,
          .baseMipLevel = 0,
          .levelCount = 1,
          .baseArrayLayer = 0,
          .layerCount = 1,
        },
      };
    };
    const std::array<rhi::TextureBarrier, 7> initBarriers{
      makeInitBarrier(m_flaxResources->getProbesTrace()),
      makeInitBarrier(m_flaxResources->getProbesData()),
      makeInitBarrier(m_flaxResources->getProbesIrradianceWrite(0)),
      makeInitBarrier(m_flaxResources->getProbesIrradianceRead(0)),
      makeInitBarrier(m_flaxResources->getProbesDistanceWrite(0)),
      makeInitBarrier(m_flaxResources->getProbesDistanceRead(0)),
      makeInitBarrier(m_debugAtlas),
    };
    cmd.resourceBarrier(initBarriers, {});

    const rhi::TextureSubresourceRange colorRange{
      .aspect = rhi::TextureAspect::color,
      .baseMipLevel = 0,
      .levelCount = 1,
      .baseArrayLayer = 0,
      .layerCount = 1,
    };
    const rhi::ClearColorValue zero{0.0f, 0.0f, 0.0f, 0.0f};
    const std::array<rhi::TextureHandle, 7> initializedTextures{
      m_flaxResources->getProbesTrace(),
      m_flaxResources->getProbesIrradianceWrite(0),
      m_flaxResources->getProbesIrradianceRead(0),
      m_flaxResources->getProbesDistanceWrite(0),
      m_flaxResources->getProbesDistanceRead(0),
      m_flaxResources->getProbesData(),
      m_debugAtlas,
    };
    cmd.clearColorTexture(m_flaxResources->getProbesTrace(), colorRange, zero);
    cmd.clearColorTexture(m_flaxResources->getProbesIrradianceWrite(0), colorRange, zero);
    cmd.clearColorTexture(m_flaxResources->getProbesIrradianceRead(0), colorRange, zero);
    cmd.clearColorTexture(m_flaxResources->getProbesDistanceWrite(0), colorRange, zero);
    cmd.clearColorTexture(m_flaxResources->getProbesDistanceRead(0), colorRange, zero);
    cmd.clearColorTexture(m_flaxResources->getProbesData(), colorRange,
                          {0.0f, 0.0f, 0.0f, -1.0f});
    cmd.clearColorTexture(m_debugAtlas, colorRange, zero);
    recordTextureWriteDependency(cmd, initializedTextures, colorRange);
    m_textureLayoutsInitialized = true;
    initializedThisFrame = true;
  }
  else
  {
    cmd.barrier(rhi::StageFlags::compute | rhi::StageFlags::fragmentShader
                  | rhi::StageFlags::transfer
                  | rhi::StageFlags::commandInput,
                rhi::StageFlags::transfer | rhi::StageFlags::compute,
                rhi::HazardFlags::readBeforeWrite);
    const std::array<rhi::TextureHandle, 7> writableTextures{
      m_flaxResources->getProbesTrace(),
      m_flaxResources->getProbesIrradianceWrite(0),
      m_flaxResources->getProbesIrradianceRead(0),
      m_flaxResources->getProbesDistanceWrite(0),
      m_flaxResources->getProbesDistanceRead(0),
      m_flaxResources->getProbesData(),
      m_debugAtlas,
    };
    recordTextureWriteDependency(cmd, writableTextures, flaxTextureRange);

    if(updateRequested)
    {
      std::vector<rhi::BufferHandle> writableBuffers;
      writableBuffers.reserve(static_cast<std::size_t>(cascadeSchedule.updateCount) + 1u);
      for(uint32_t cascadeIndex = 0; cascadeIndex < cascadeCount; ++cascadeIndex)
      {
        if(cascadeSchedule.update[cascadeIndex])
          writableBuffers.push_back(m_flaxResources->getActiveProbes(cascadeIndex));
      }
      writableBuffers.push_back(m_flaxResources->getUpdateProbesInitArgs());
      recordBufferWriteDependency(cmd, writableBuffers);
    }
  }

  if (resetRequested)
  {
    if (isNewFlaxGIDebugRequest(
          debugOptions.flaxGIResetRequestId, m_consumedResetRequestId))
    {
      m_consumedResetRequestId = debugOptions.flaxGIResetRequestId;
    }
    m_runtimeResetRequested = false;
    std::fill(m_probeUpdateOffsets.begin(), m_probeUpdateOffsets.end(), 0u);
    std::fill(m_priorityProbeUpdateOffsets.begin(),
              m_priorityProbeUpdateOffsets.end(), 0u);
    m_outputState.invalidate();
    if (!initializedThisFrame)
    {
      const rhi::TextureSubresourceRange colorRange{
        rhi::TextureAspect::color, 0, 1, 0, 1};
      const rhi::ClearColorValue zero{0.0f, 0.0f, 0.0f, 0.0f};
      const std::array<rhi::TextureHandle, 5> resetTextures{
        m_flaxResources->getProbesIrradianceWrite(0),
        m_flaxResources->getProbesDistanceWrite(0),
        m_flaxResources->getProbesIrradianceRead(0),
        m_flaxResources->getProbesDistanceRead(0),
        m_flaxResources->getProbesData(),
      };
      cmd.clearColorTexture(m_flaxResources->getProbesIrradianceWrite(0), colorRange, zero);
      cmd.clearColorTexture(m_flaxResources->getProbesDistanceWrite(0), colorRange, zero);
      cmd.clearColorTexture(m_flaxResources->getProbesIrradianceRead(0), colorRange, zero);
      cmd.clearColorTexture(m_flaxResources->getProbesDistanceRead(0), colorRange, zero);
      cmd.clearColorTexture(m_flaxResources->getProbesData(), colorRange,
                            {0.0f, 0.0f, 0.0f, -1.0f});
      recordTextureWriteDependency(cmd, resetTextures, colorRange);
      cmd.barrier(rhi::StageFlags::transfer, rhi::StageFlags::compute,
                  rhi::HazardFlags::textureWrites);
    }
  }

  if(!updateRequested)
  {
    cmd.endEvent();
    return;
  }

  m_debugSnapshot.cascadeCount = cascadeCount;
  m_debugSnapshot.implementedCascadeCount = cascadeCount;
  m_debugSnapshot.totalProbes = totalProbes;
  m_debugSnapshot.raysPerProbe = ddgiConfig.raysPerProbe;
  m_debugSnapshot.surfaceAtlasSampledByTrace = false;
  const auto& cascadeDescs = *view.cascadeDescs;
  const float probeSpacing = cascadeDescs.empty()
    ? ddgiConfig.probeSpacing : cascadeDescs[0].probeSpacing;
  float sdfVoxelSize = 0.0f;
  if(const GlobalSDFPass* sdfPass = view.sdfPass)
  {
    sdfVoxelSize = sdfPass->getVolume().voxelSize;
  }
  m_debugSnapshot.probeSpacing = probeSpacing;
  m_debugSnapshot.distanceMomentHorizon =
    computeFlaxGIDistanceLimit(probeSpacing, ddgiConfig.maxDistance);
  m_debugSnapshot.sdfVoxelSize = sdfVoxelSize;
  m_debugSnapshot.traceRayStartOffset =
    computeFlaxGIRayStartOffset(probeSpacing, sdfVoxelSize);
  m_debugSnapshot.selfHitThreshold = std::max(sdfVoxelSize, 0.0001f);
  m_debugSnapshot.minimumVisibility = kFlaxGIMinVisibility;

  if (totalProbes == 0 || cascadeCount == 0)
  {
    markDebugStage(FlaxGIDebugStage::cascadeLayout, FlaxGIDebugStageState::invalid,
                   sourceFrame, "No allocated Flax probe cascade");
    cmd.endEvent();
    return;
  }

  const uint32_t frameIndex = context.frameIndex % m_frameCount;
  const uint32_t updateParity = m_outputState.nextWriteParity & 1u;
  const uint32_t debugTableIndex = frameIndex * kHistoryParityCount + updateParity;
  const uint32_t requiredFrameCascadeTables = m_frameCount * cascadeCount;
  const uint32_t lastHistoryTable =
    historyTableIndex(frameIndex, cascadeCount - 1u, updateParity);
  if(cascadeCount > m_initArgsTables.size()
     || requiredFrameCascadeTables > m_classifyTables.size()
     || requiredFrameCascadeTables > m_traceRaysTables.size()
     || lastHistoryTable >= m_distanceTables.size()
     || lastHistoryTable >= m_irradianceTables.size()
     || debugTableIndex >= m_debugViewsTables.size())
  {
    cmd.endEvent();
    return;
  }
  const rhi::ArgumentTableHandle debugViewsTable = m_debugViewsTables[debugTableIndex];
  if(debugTelemetryRequested)
    readDebugTelemetry(frameIndex, totalProbes);

  const uint32_t argsScratchOffset = indirectArgsScratchUintOffset(cascadeCount);
  rhi::ComputeEncoder* setupEncoder = cmd.beginComputePass();
  for(uint32_t cascadeIndex = 0; cascadeIndex < cascadeCount; ++cascadeIndex)
  {
    if(!cascadeSchedule.update[cascadeIndex]) continue;
    setupEncoder->fillBuffer(m_flaxResources->getActiveProbes(cascadeIndex),
                             0, 4u * sizeof(uint32_t), 0u);
  }
  setupEncoder->fillBuffer(m_flaxResources->getUpdateProbesInitArgs(),
                           static_cast<uint64_t>(argsScratchOffset) * sizeof(uint32_t),
                           sizeof(uint32_t), 0u);
  cmd.barrier(rhi::StageFlags::transfer, rhi::StageFlags::compute,
              rhi::HazardFlags::bufferWrites
                | rhi::HazardFlags::storageBufferReadWrite);

  if (m_ddgiUniformBuffers[frameIndex].isNull())
  {
    cmd.endEncoding();
    markDebugStage(FlaxGIDebugStage::cascadeLayout, FlaxGIDebugStageState::invalid,
                   sourceFrame, "Per-frame FlaxDDGIData buffer is unavailable");
    cmd.endEvent();
    return;
  }
  const FlaxGISpatialSnapshot currentSpatial = captureSpatialSnapshot();
  if(!currentSpatial.valid)
  {
    cmd.endEncoding();
    markDebugStage(FlaxGIDebugStage::cascadeLayout, FlaxGIDebugStageState::invalid,
                   sourceFrame, "FlaxGI spatial snapshot is incomplete");
    cmd.endEvent();
    return;
  }
  writeFlaxDDGIDataToBuffer(frameIndex, currentSpatial, cascadeSchedule.budgets);

  if (runToStageRequested)
  {
    for (uint8_t value = static_cast<uint8_t>(FlaxGIDebugStage::classify);
         value <= static_cast<uint8_t>(FlaxGIDebugStage::updateIrradiance); ++value)
    {
      const FlaxGIDebugStage stage = static_cast<FlaxGIDebugStage>(value);
      if (!shouldExecuteFlaxGIStage(stage, stopAfterStage))
      {
        markDebugStage(stage, FlaxGIDebugStageState::pending, sourceFrame,
                       "Stopped by Run To Stage");
      }
    }
  }

  bool debugReadbackRecorded = false;
  const auto finishPass = [&](bool recordReadback, bool advanceProbeWindow)
  {
    executeDebugViews(cmd, context, debugViewsTable, sourceFrame);
    if(debugTelemetryRequested && recordReadback && !debugReadbackRecorded)
      debugReadbackRecorded = recordDebugReadback(cmd, frameIndex, sourceFrame);
    cmd.barrier(rhi::StageFlags::compute,
                rhi::StageFlags::compute | rhi::StageFlags::fragmentShader,
                rhi::HazardFlags::textureWrites | rhi::HazardFlags::bufferWrites);
    cmd.endEvent();

    if (advanceProbeWindow)
    {
      for(uint32_t cascadeIndex = 0; cascadeIndex < cascadeCount; ++cascadeIndex)
      {
        if(!cascadeSchedule.update[cascadeIndex]) continue;
        const uint32_t updateBudget = cascadeSchedule.budgets[cascadeIndex];
        if(totalProbes != 0u && cascadeIndex < m_probeUpdateOffsets.size()
           && cascadeIndex < m_priorityProbeUpdateOffsets.size())
        {
          if(ddgiConfig.maxUpdatedProbesPerFrame == 0u)
          {
            m_probeUpdateOffsets[cascadeIndex] = 0u;
            m_priorityProbeUpdateOffsets[cascadeIndex] = 0u;
          }
          else
          {
            const uint32_t regularBudget = computeFlaxGIRegularUpdateBudget(updateBudget);
            const uint32_t priorityBudget = computeFlaxGIHighPriorityUpdateBudget(updateBudget);
            m_probeUpdateOffsets[cascadeIndex] = (m_probeUpdateOffsets[cascadeIndex] + regularBudget) % totalProbes;
            m_priorityProbeUpdateOffsets[cascadeIndex] = (m_priorityProbeUpdateOffsets[cascadeIndex] + priorityBudget) % totalProbes;
          }
      }
    }
    }
    if (ddgiConfig.flaxGISingleStep && m_bindings.disarmFlaxSingleStep)
      m_bindings.disarmFlaxSingleStep();
  };

  const auto stopAfter = [&](FlaxGIDebugStage stage, bool readbackAvailable)
  {
    markDebugStage(stage, FlaxGIDebugStageState::executed, sourceFrame);
    if (!runToStageRequested || stopAfterStage != stage)
      return false;
    m_consumedRunToStageRequestId = debugOptions.flaxGIRunToStageRequestId;
    finishPass(readbackAvailable, stage == FlaxGIDebugStage::updateIrradiance);
    return true;
  };

  if (!shouldExecuteFlaxGIStage(FlaxGIDebugStage::classify, stopAfterStage))
  {
    cmd.endEncoding();
    m_consumedRunToStageRequestId = debugOptions.flaxGIRunToStageRequestId;
    finishPass(false, false);
    return;
  }

  const std::array<rhi::TextureHandle, 1> probesDataWrite{
    m_flaxResources->getProbesData(),
  };
  if(cascadeSchedule.classifyCount != 0u)
  {
    cmd.beginEvent("DDGI.Classify");
    setupEncoder->setPipeline(m_classifyPipeline);
    for(uint32_t cascadeIndex = 0; cascadeIndex < cascadeCount; ++cascadeIndex)
    {
      if(!cascadeSchedule.classify[cascadeIndex]) continue;
      const FlaxDDGICascadePush cascadePush{cascadeIndex};
      setupEncoder->setArgumentTable(0, m_classifyTables[
        frameCascadeTableIndex(frameIndex, cascadeIndex)]);
      setupEncoder->setRootConstants(kPrimaryRootConstantsSlot, std::as_bytes(std::span{&cascadePush, 1}));
      setupEncoder->dispatch({(totalProbes + 31u) / 32u, 1, 1});
    }
    cmd.barrier(rhi::StageFlags::compute, rhi::StageFlags::compute,
                rhi::HazardFlags::bufferWrites
                  | rhi::HazardFlags::storageBufferReadWrite);
    cmd.endEvent();
  }
  if(runToStageRequested && stopAfterStage == FlaxGIDebugStage::classify)
  {
    cmd.endEncoding();
    recordTextureWriteDependency(cmd, probesDataWrite, flaxTextureRange);
  }
  if (stopAfter(FlaxGIDebugStage::classify, false)) return;

  cmd.beginEvent("DDGI.Compact");
  {
    setupEncoder->setPipeline(m_compactPipeline);
    for(uint32_t cascadeIndex = 0; cascadeIndex < cascadeCount; ++cascadeIndex)
    {
      if(!cascadeSchedule.update[cascadeIndex]) continue;
      const uint32_t baseUpdateBudget = cascadeSchedule.budgets[cascadeIndex];
      const FlaxDDGIInitArgsPush initArgs{
        .maxActiveProbes = totalProbes,
        .baseUpdateBudget = baseUpdateBudget,
        .argsOffset = indirectArgsUintOffset(
          cascadeIndex, FlaxDDGIResources::IndirectPass::Trace),
        .scratchOffset = argsScratchOffset,
      };
      setupEncoder->setArgumentTable(0, m_initArgsTables[cascadeIndex]);
      setupEncoder->setRootConstants(kPrimaryRootConstantsSlot, std::as_bytes(std::span{&initArgs, 1}));
      setupEncoder->dispatch({1, 1, 1});
    }
    cmd.barrier(rhi::StageFlags::compute, rhi::StageFlags::compute,
                rhi::HazardFlags::bufferWrites
                  | rhi::HazardFlags::storageBufferReadWrite);
  }
  cmd.endEvent();

  cmd.beginEvent("DDGI.InitArgs");
  {
    // Dispatch cascades in order with an explicit barrier so each one consumes
    // only the slack left by the preceding deterministic allocations.
    setupEncoder->setPipeline(m_initArgsPipeline);
    uint32_t updateOrdinal = 0u;
    for(uint32_t cascadeIndex = 0; cascadeIndex < cascadeCount; ++cascadeIndex)
    {
      if(!cascadeSchedule.update[cascadeIndex]) continue;
      const uint32_t baseUpdateBudget = cascadeSchedule.budgets[cascadeIndex];
      const FlaxDDGIInitArgsPush initArgs{
        .maxActiveProbes = totalProbes,
        .baseUpdateBudget = baseUpdateBudget,
        .argsOffset = indirectArgsUintOffset(
          cascadeIndex, FlaxDDGIResources::IndirectPass::Trace),
        .scratchOffset = argsScratchOffset,
      };
      setupEncoder->setArgumentTable(0, m_initArgsTables[cascadeIndex]);
      setupEncoder->setRootConstants(kPrimaryRootConstantsSlot, std::as_bytes(std::span{&initArgs, 1}));
      setupEncoder->dispatch({1, 1, 1});
      ++updateOrdinal;
      if(updateOrdinal < cascadeSchedule.updateCount)
      {
        cmd.barrier(rhi::StageFlags::compute,
                    rhi::StageFlags::compute,
                    rhi::HazardFlags::bufferWrites
                      | rhi::HazardFlags::storageBufferReadWrite
                      | rhi::HazardFlags::drawArguments);
      }
    }
    if(debugTelemetryRequested)
    {
      debugReadbackRecorded = recordDebugReadback(
        cmd, frameIndex, sourceFrame, setupEncoder);
    }
    cmd.endEncoding();
    if(cascadeSchedule.classifyCount != 0u)
      recordTextureWriteDependency(cmd, probesDataWrite, flaxTextureRange);
    cmd.barrier(rhi::StageFlags::compute,
                rhi::StageFlags::compute | rhi::StageFlags::commandInput,
                rhi::HazardFlags::bufferWrites
                  | rhi::HazardFlags::storageBufferReadWrite
                  | rhi::HazardFlags::drawArguments);
  }
  cmd.endEvent();
  if (stopAfter(FlaxGIDebugStage::initArgs, true)) return;

  // Classification now writes the canonical inactive payload directly. Keep
  // this logical checkpoint so Run To Stage retains its stable stage ordering.
  if (stopAfter(FlaxGIDebugStage::updateInactive, true)) return;

  const bool updateDistanceRequested = shouldExecuteFlaxGIStage(
    FlaxGIDebugStage::updateDistance, stopAfterStage);
  const bool updateIrradianceRequested = shouldExecuteFlaxGIStage(
    FlaxGIDebugStage::updateIrradiance, stopAfterStage);

  rhi::ComputeEncoder* updateEncoder = cmd.beginComputePass();
  uint32_t updateOrdinal = 0u;
  for(uint32_t cascadeIndex = 0; cascadeIndex < cascadeCount; ++cascadeIndex)
  {
    if(!cascadeSchedule.update[cascadeIndex]) continue;
    const FlaxDDGICascadePush cascadePush{cascadeIndex};
    const uint32_t frameCascadeIndex =
      frameCascadeTableIndex(frameIndex, cascadeIndex);
    const uint32_t historyIndex =
      historyTableIndex(frameIndex, cascadeIndex, updateParity);

    cmd.beginEvent("DDGI.TraceRays");
    {
      bool rtEncoded = false;
      const DDGIConfig& rtConfig = ddgiConfig;
      const AccelerationStructureManager* asManager = view.asManager;
      const bool useRTPath = rtConfig.flaxGIHardwareRayTracing || rtConfig.flaxGIHardwareRTMatchSDF;
      if(useRTPath && asManager != nullptr && asManager->isValid()
         && !m_traceRaysRTPipeline.isNull()
         && frameCascadeIndex < m_traceRaysRTSrvTables.size())
      {
        rhi::SamplerHandle rtSdfSampler = m_fallbackSampler;
        if(const auto* sdfPass = view.sdfPass)
          if(!sdfPass->getMeshSDFSampler().isNull()) rtSdfSampler = sdfPass->getMeshSDFSampler();
        const rhi::TextureViewHandle envView = view.iblEnvironmentView.isNull()
          ? m_probesIrradianceViewA : view.iblEnvironmentView;

        const std::array<rhi::ArgumentWrite, 9> srvWrites{{
          {.binding = 0,  .type = rhi::ArgumentType::sampledTexture,        .textureView = m_probesDataView},
          {.binding = 1,  .type = rhi::ArgumentType::sampledTexture,        .textureView = m_traceSDFView},
          {.binding = 4,  .type = rhi::ArgumentType::storageBuffer,         .buffer = m_ddgiUniformBuffers[frameIndex]},
          {.binding = 5,  .type = rhi::ArgumentType::sampledTexture,        .textureView = m_traceAlbedoView},
          {.binding = 6,  .type = rhi::ArgumentType::sampledTexture,        .textureView = envView},
          {.binding = 7,  .type = rhi::ArgumentType::sampledTexture,        .textureView = m_probesDataView},
          {.binding = 8,  .type = rhi::ArgumentType::sampledTexture,        .textureView = m_probesDistanceViewA},
          {.binding = 9,  .type = rhi::ArgumentType::sampledTexture,        .textureView = m_probesIrradianceViewA},
          {.binding = 10, .type = rhi::ArgumentType::accelerationStructure, .accelerationStructure = asManager->getTLAS()},
        }};
        const std::array<rhi::ArgumentWrite, 2> uavWrites{{
          {.binding = 0, .type = rhi::ArgumentType::storageBuffer,  .buffer = m_flaxResources->getActiveProbes(cascadeIndex)},
          {.binding = 1, .type = rhi::ArgumentType::storageTexture, .textureView = m_probesTraceView},
        }};
        const std::array<rhi::ArgumentWrite, 5> smpWrites{{
          {.binding = 0, .type = rhi::ArgumentType::sampler, .sampler = rtSdfSampler},
          {.binding = 1, .type = rhi::ArgumentType::sampler, .sampler = rtSdfSampler},
          {.binding = 2, .type = rhi::ArgumentType::sampler, .sampler = m_fallbackSampler},
          {.binding = 3, .type = rhi::ArgumentType::sampler, .sampler = m_fallbackSampler},
          {.binding = 4, .type = rhi::ArgumentType::sampler, .sampler = m_fallbackSampler},
        }};
        m_device->updateArgumentTable(m_traceRaysRTSrvTables[frameCascadeIndex], srvWrites);
        m_device->updateArgumentTable(m_traceRaysRTUavTables[frameCascadeIndex], uavWrites);
        m_device->updateArgumentTable(m_traceRaysRTSamplerTables[frameCascadeIndex], smpWrites);

        asManager->bindResidency(cmd);
        const uint32_t rtCascadeCBV[4] = {cascadeIndex, 0u, 0u, 0u};
        updateEncoder->setPipeline(
          rtConfig.flaxGIHardwareRTMatchSDF ? m_traceRaysMatchPipeline : m_traceRaysRTPipeline);
        updateEncoder->setArgumentTable(0, m_traceRaysRTSrvTables[frameCascadeIndex]);
        updateEncoder->setArgumentTable(1, m_traceRaysRTUavTables[frameCascadeIndex]);
        updateEncoder->setArgumentTable(2, m_traceRaysRTSamplerTables[frameCascadeIndex]);
        updateEncoder->setRootConstants(kPrimaryRootConstantsSlot, std::as_bytes(std::span{rtCascadeCBV}));
        updateEncoder->dispatchIndirect({
          m_flaxResources->getUpdateProbesInitArgs(),
          indirectOffset(cascadeIndex, FlaxDDGIResources::IndirectPass::Trace)});
        rtEncoded = true;
      }
      if(!rtEncoded)
      {
        updateEncoder->setPipeline(m_traceRaysPipeline);
        updateEncoder->setArgumentTable(0, m_traceRaysTables[frameCascadeIndex]);
        updateEncoder->setRootConstants(kPrimaryRootConstantsSlot, std::as_bytes(std::span{&cascadePush, 1}));
        updateEncoder->dispatchIndirect({
          m_flaxResources->getUpdateProbesInitArgs(),
          indirectOffset(cascadeIndex, FlaxDDGIResources::IndirectPass::Trace)});
      }
      if(updateDistanceRequested || updateIrradianceRequested)
      {
        // This visibility barrier is also a compute execution dependency, so
        // it orders TraceRays history reads before the downstream history writes.
        cmd.barrier(rhi::StageFlags::compute, rhi::StageFlags::compute,
                    rhi::HazardFlags::textureWrites);
      }
    }
    cmd.endEvent();

    if(updateDistanceRequested)
    {
      cmd.beginEvent("DDGI.UpdateDistance");
      {
        updateEncoder->setPipeline(m_distancePipeline);
        updateEncoder->setArgumentTable(0, m_distanceTables[historyIndex]);
        updateEncoder->setRootConstants(kPrimaryRootConstantsSlot, std::as_bytes(std::span{&cascadePush, 1}));
        updateEncoder->dispatchIndirect({
          m_flaxResources->getUpdateProbesInitArgs(),
          indirectOffset(cascadeIndex, FlaxDDGIResources::IndirectPass::Distance)});
        if(updateIrradianceRequested)
        {
          cmd.barrier(rhi::StageFlags::compute, rhi::StageFlags::compute,
                      rhi::HazardFlags::readBeforeWrite);
        }
      }
      cmd.endEvent();
    }

    if(updateIrradianceRequested)
    {
      cmd.beginEvent("DDGI.UpdateIrradiance");
      {
        updateEncoder->setPipeline(m_irradiancePipeline);
        updateEncoder->setArgumentTable(0, m_irradianceTables[historyIndex]);
        updateEncoder->setRootConstants(kPrimaryRootConstantsSlot, std::as_bytes(std::span{&cascadePush, 1}));
        updateEncoder->dispatchIndirect({
          m_flaxResources->getUpdateProbesInitArgs(),
          indirectOffset(cascadeIndex, FlaxDDGIResources::IndirectPass::Irradiance)});
      }
      cmd.endEvent();
    }

    ++updateOrdinal;
    if(updateOrdinal < cascadeSchedule.updateCount)
    {
      cmd.barrier(rhi::StageFlags::compute, rhi::StageFlags::compute,
                  rhi::HazardFlags::textureWrites);
    }
  }
  cmd.endEncoding();

  maybeRecordTraceReadback(cmd, debugOptions, sourceFrame);

  if(updateIrradianceRequested)
  {
    const std::array<rhi::TextureHandle, 3> irradianceWrites{
      m_flaxResources->getProbesData(),
      m_flaxResources->getProbesIrradianceWrite(0),
      m_flaxResources->getProbesIrradianceRead(0),
    };
    recordTextureWriteDependency(cmd, irradianceWrites, flaxTextureRange);
  }
  else if(updateDistanceRequested)
  {
    const std::array<rhi::TextureHandle, 2> distanceWrites{
      m_flaxResources->getProbesDistanceWrite(0),
      m_flaxResources->getProbesDistanceRead(0),
    };
    recordTextureWriteDependency(cmd, distanceWrites, flaxTextureRange);
  }
  else
  {
    const std::array<rhi::TextureHandle, 1> traceWrite{
      m_flaxResources->getProbesTrace(),
    };
    recordTextureWriteDependency(cmd, traceWrite, flaxTextureRange);
    cmd.barrier(rhi::StageFlags::compute, rhi::StageFlags::compute,
                rhi::HazardFlags::readBeforeWrite);
  }

  if (stopAfter(FlaxGIDebugStage::traceRays, true)) return;
  if (updateDistanceRequested
      && stopAfter(FlaxGIDebugStage::updateDistance, true)) return;
  m_outputState.publishPending(currentSpatial);
  markDebugStage(FlaxGIDebugStage::updateIrradiance, FlaxGIDebugStageState::executed, sourceFrame);
  if (runToStageRequested)
    m_consumedRunToStageRequestId = debugOptions.flaxGIRunToStageRequestId;
  finishPass(true, true);
}

} // namespace demo
