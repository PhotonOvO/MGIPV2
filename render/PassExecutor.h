#pragma once

#include "Pass.h"
#include "../rhi/RHIQueue.h"
#include "../rhi/RHITypes.h"

#include <cstddef>
#include <optional>
#include <vector>

namespace demo::rhi
{
	class Device;
}

namespace demo
{
	class PassExecutor
	{
	public:
		static constexpr uint32_t kInvalidPassIndex = ~0u;

		// Execution record for one registered pass in the most recent execute()
		// call. The executor records what actually happened when the run walked
		// the pass list; callers read this instead of inferring which passes ran
		// from the fixed registration order.
		struct TerminalState
		{
			enum class Outcome : uint8_t
			{
				notRun = 0,
				executed,
				skippedDisabled,
				skippedMissingBindings,
				skippedPredicate,
				skippedInvalidContent,
				skippedRecording,
				invoked,
			};

			Outcome outcome{Outcome::notRun};
			uint32_t passIndex{kInvalidPassIndex};
			const PassNode* pass{nullptr};

			[[nodiscard]] constexpr bool wasExecuted() const noexcept
			{
				return outcome == Outcome::executed;
			}

			[[nodiscard]] constexpr bool wasReached() const noexcept
			{
				return outcome != Outcome::notRun;
			}

			[[nodiscard]] constexpr bool operator==(const TerminalState&) const = default;
		};

		struct ExecutionHooks
		{
			virtual ~ExecutionHooks() = default;

			virtual void beforePass(const PassContext& context, const PassNode& pass, uint32_t passIndex) const
			{
				(void)context;
				(void)pass;
				(void)passIndex;
			}

			virtual void afterPass(const PassContext& context, const PassNode& pass, uint32_t passIndex) const
			{
				(void)context;
				(void)pass;
				(void)passIndex;
			}
		};

		struct TextureBinding
		{
			TextureHandle handle{};
			rhi::TextureHandle rhiTexture{};
			rhi::TextureAspect aspect{rhi::TextureAspect::color};
			rhi::ResourceState initialState{rhi::ResourceState::General};
			bool isSwapchain{false};
			// Each imported view names one independently tracked subresource interval.
			uint32_t baseMipLevel{}, levelCount{~0u};
			uint32_t baseArrayLayer{}, layerCount{~0u};
			bool contentValid{false};

			bool operator==(const TextureBinding&) const = default;
		};

		struct BufferBinding
		{
			BufferHandle handle{};
			rhi::BufferHandle rhiBuffer{};
			bool contentValid{false};

			bool operator==(const BufferBinding&) const = default;
		};

		// Legacy handles are import names. New schedules may also allocate local names.
		[[nodiscard]] TextureHandle importTexture(TextureBinding binding);
		[[nodiscard]] BufferHandle importBuffer(BufferBinding binding);
		[[nodiscard]] bool textureContentValid(TextureHandle handle) const;
		[[nodiscard]] bool bufferContentValid(BufferHandle handle) const;
		enum class Status : uint8_t { idle, recording, recorded, submitted, abandoned };
		struct Execution
		{
			Status status{Status::idle};
			uint64_t serial{};
			uint64_t frameNumber{};
			uint32_t frameIndex{};
			rhi::SubmissionToken submission{};
			rhi::QueueIdentity queue{};
		};
		[[nodiscard]] Execution execution() const noexcept { return m_execution; }
		void commitSubmission(uint64_t serial, rhi::SubmissionToken token);
		void abandonRecording() noexcept;
		void clear();
		void addPass(const PassNode& pass);
		[[nodiscard]] bool setPassEnabled(const PassNode& pass, bool enabled);
		[[nodiscard]] bool isPassEnabled(const PassNode& pass) const;
		// Optional: when set, bindTexture mirrors each native image into the backend
		// registry so explicit resource boundaries can use TextureHandles.
		void setResourceTable(rhi::Device* device);
		void clearResourceBindings();
		void bindTexture(TextureBinding binding);
		void bindBuffer(BufferBinding binding);
		[[nodiscard]] std::optional<TextureBinding> getTextureBinding(TextureHandle handle) const;
		[[nodiscard]] std::optional<BufferBinding> getBufferBinding(BufferHandle handle) const;
		[[nodiscard]] bool hasBoundDependencies(const PassNode& pass) const;
		[[nodiscard]] size_t getPassCount() const;
		[[nodiscard]] const PassNode* getPass(size_t index) const;
		// Read-only execution record from the most recent execute() call.
		// lastTerminalState() is the last pass that actually ran, i.e. how far
		// the run reached; terminalState() reports any registered pass,
		// including why a pass was skipped. An unknown pass reads as notRun.
		[[nodiscard]] TerminalState lastTerminalState() const { return m_lastTerminalState; }
		[[nodiscard]] TerminalState terminalState(const PassNode& pass) const;
		[[nodiscard]] TerminalState terminalState(size_t passIndex) const;
		[[nodiscard]] std::optional<rhi::ResourceState> terminalTextureState(TextureHandle handle) const;
		// Resolvable RHI handle mirroring a bound pass attachment (null if unbound
		// or no resource table was set). Used by present to blit through the registry.
		[[nodiscard]] rhi::TextureHandle getTextureRHIHandle(TextureHandle handle) const;
		// Resource table device, when one was set. Passes that must update their own bind
		// group use this instead of reaching back into RenderDevice.
		[[nodiscard]] rhi::Device* getDevice() const { return m_device; }

		uint64_t execute(const PassContext& context, const ExecutionHooks* hooks = nullptr,
		                 rhi::QueueIdentity queue = {});

	private:
		struct PassEntry
		{
			const PassNode* pass{nullptr};
			bool enabled{true};

		};

		struct PlannedPass
		{
			const PassNode* pass{};
			size_t first{};
			uint32_t count{};
		};
		void plan(const PassContext&);
		void record(const PassContext&, const ExecutionHooks*);
		[[nodiscard]] uint64_t textureKey(const TextureBinding&) const;
		[[nodiscard]] bool inputsValid(const PlannedPass&) const;
		void publishWrites(const PlannedPass&, bool produced);
		struct BufferUsageState
		{
			rhi::StageFlags stages{rhi::StageFlags::none};
			rhi::HazardFlags hazards{rhi::HazardFlags::none};
			ResourceAccess access{ResourceAccess::read};
			bool valid{false};
		};

		struct TextureUsageState
		{
			rhi::StageFlags stages{rhi::StageFlags::none};
			rhi::HazardFlags hazards{rhi::HazardFlags::none};
			ResourceAccess access{ResourceAccess::read};
			bool valid{false};
			rhi::ResourceState state{rhi::ResourceState::Undefined};
		};

		struct BufferExecutionState
		{
			uint64_t key{0};
			BufferUsageState state{};
		};

		struct TextureExecutionState
		{
			uint64_t key{0};
			TextureUsageState state{};
		};

		[[nodiscard]] const TextureBinding* findTextureBinding(TextureHandle handle) const;
		[[nodiscard]] const BufferBinding* findBufferBinding(BufferHandle handle) const;
		[[nodiscard]] BufferUsageState* findBufferExecutionState(uint64_t key) const;
		[[nodiscard]] TextureUsageState* findTextureExecutionState(uint64_t key) const;
		void recordTerminalState(
			uint32_t passIndex, const PassNode* pass, TerminalState::Outcome outcome) const;

		[[nodiscard]] PassEntry* findPassEntry(const PassNode& pass);
		[[nodiscard]] const PassEntry* findPassEntry(const PassNode& pass) const;

		Execution m_execution{};
		uint32_t m_nextLocalIndex{1};
		uint32_t m_localGeneration{1};
		std::vector<PlannedPass> m_plan;
		std::vector<PassResourceDependency> m_dependencies;
		std::vector<PassEntry> m_passes;
		std::vector<TextureBinding> m_textureBindings;
		std::vector<BufferBinding> m_bufferBindings;
		rhi::Device* m_device{nullptr};
		// Per-execute dependency records for barriers and terminal texture queries.
		// These are not a legacy per-draw resource-state tracker.
		mutable std::vector<BufferExecutionState> m_executionBufferStates;
		mutable std::vector<TextureExecutionState> m_executionTextureStates;
		// Aligned with m_passes; reset at the start of each execute(). The last
		// entry with a reported output is the terminal producer of the run.
		mutable std::vector<TerminalState> m_terminalStates;
		mutable TerminalState m_lastTerminalState{};
	};
} // namespace demo
