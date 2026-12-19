#pragma once

#include "RenderTypes.h"
#include "PassBindings.h"
#include "rt/intro/ReferencePathTracer.h"
#include "scene/TemporalSurfaceHistory.h"
#include <array>
#include <vector>

namespace demo
{
	class PassExecutor;

	// Layout belongs to a physical image generation, even when its contents are invalid.
	struct PersistentTextureState
	{
		rhi::TextureHandle texture{};
		rhi::ResourceState state{rhi::ResourceState::General};
		void track(rhi::TextureHandle image, rhi::ResourceState initial = rhi::ResourceState::General) noexcept;
		void commit(rhi::TextureHandle image, const PassExecutor& executor, TextureHandle logical);
	};

	struct TemporalFrameState
	{
		bool hiZCameraHistoryValid{false};
		glm::vec3 lastHiZCameraPosition{0.0f};
		float lastHiZCameraDeltaDistance{0.0f};
		bool lastHiZFastCameraFallbackTriggered{false};
		shaderio::CameraUniforms temporalCameraUniforms{};
		shaderio::CameraUniforms previousCameraUniforms{};
		glm::mat4 previousJitteredViewProjection{1.0f};
		glm::vec2 currentTAAJitterUv{0.0f};
		// Set per-frame: MetalFX temporal upscaling is active (replaces TAA resolve).
		bool metalFxTemporalActive{false};
		bool metalFxHistoryValid{false};
		glm::vec2 previousTAAJitterUv{0.0f};
		bool previousCameraValid{false};
		bool taaHistoryValid{false};
		bool taaHistoryWrittenThisFrame{false};
		// Next physical image that a successful TAA resolve will write. This parity
		// advances only after an actual history write; unrelated temporal systems
		// continue to use temporalFrameCounter.
		uint32_t taaHistoryWriteIndex{0u};
		uint64_t temporalFrameCounter{0};
		uint64_t cameraCutSerial{};
		bool metalFxWritten{};
		DenoiseHistoryWrites denoise{};
		ReferenceAccumulatorState reference{};
		rhi::TextureHandle initializedReferenceImage{};
	};

	struct FrameHistory
	{
		TemporalFrameState frame{};
		TemporalSurfaceHistory surface;
		DenoiseHistoryWrites recordedDenoise{};
		std::vector<SubmittedTransformHistory> transforms;
		std::array<PersistentTextureState, 3> gbufferResourceStates{};
		PersistentTextureState depthResourceState{}, sceneColorHdrResourceState{}, velocityResourceState{}, csmResourceState{};
		std::array<PersistentTextureState, 2> sceneColorHistoryStates{};
		std::array<PersistentTextureState, 9> bloomResourceStates{};

		void shutdown() noexcept;
		void resetImages() noexcept;
		void invalidateContent() noexcept;
		void resetTAA() noexcept;
		void resetMetalFx() noexcept;
		void resetDenoise() noexcept;

		// Snapshot only CPU state. Neither GPU handles nor per-object arrays are copied.
		class Attempt
		{
		public:
			explicit Attempt(FrameHistory& history) noexcept;
			Attempt(const Attempt&) = delete;
			Attempt& operator=(const Attempt&) = delete;
			~Attempt();
			void submitted(bool taaEnabled) noexcept;
		private:
			FrameHistory& m_owner;
			TemporalFrameState m_before;
			bool m_submitted{};
		};
	};
}
