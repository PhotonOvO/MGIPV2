#include "PassExecutor.h"
#include "../common/ProfilerMarkers.h"
#include "../rhi/RHIDevice.h"

#include <cassert>
#include <stdexcept>

namespace demo
{
	namespace
	{
		class ScopedCommandEvent
		{
		public:
			ScopedCommandEvent(rhi::CommandBuffer* commandBuffer, const char* name)
				: m_commandBuffer(commandBuffer)
			{
				if (m_commandBuffer != nullptr)
				{
					m_commandBuffer->beginEvent(name);
				}
			}

			~ScopedCommandEvent()
			{
				if (m_commandBuffer != nullptr)
				{
					m_commandBuffer->endEvent();
				}
			}

			ScopedCommandEvent(const ScopedCommandEvent&) = delete;
			ScopedCommandEvent& operator=(const ScopedCommandEvent&) = delete;

		private:
			rhi::CommandBuffer* m_commandBuffer{nullptr};
		};

		[[nodiscard]] rhi::StageFlags dependencyStages(const PassResourceDependency& dependency)
		{
			return dependency.stages;
		}

		[[nodiscard]] rhi::HazardFlags dependencyHazards(const PassResourceDependency& dependency)
		{
			if (dependency.hazards != rhi::HazardFlags::none)
			{
				return dependency.hazards;
			}
			return dependency.type == PassResourceType::texture
				       ? rhi::HazardFlags::textureWrites
				       : rhi::HazardFlags::bufferWrites;
		}

		[[nodiscard]] uint64_t toHandleKey(BufferHandle handle)
		{
			return (static_cast<uint64_t>(handle.generation) << 32u) | static_cast<uint64_t>(handle.index);
		}

		[[nodiscard]] uint64_t toHandleKey(TextureHandle handle)
		{
			return (static_cast<uint64_t>(handle.generation) << 32u) | static_cast<uint64_t>(handle.index);
		}

		rhi::ResourceState requiredStateForTexture(const PassExecutor::TextureBinding& binding, ResourceAccess access)
		{
			if (access == ResourceAccess::read)
			{
				return rhi::ResourceState::General;
			}

			if (binding.aspect == rhi::TextureAspect::depth || binding.aspect == rhi::TextureAspect::depthStencil)
			{
				return rhi::ResourceState::General;
			}

			return rhi::ResourceState::General;
		}

		rhi::ResourceState resolveRequiredTextureState(const PassExecutor::TextureBinding& binding,
		                                               const PassResourceDependency& dependency)
		{
			if (dependency.requiredState != rhi::ResourceState::Undefined)
			{
				return dependency.requiredState;
			}

			return requiredStateForTexture(binding, dependency.access);
		}

		[[nodiscard]] bool requiresBarrier(ResourceAccess previous, ResourceAccess next)
		{
			return !(previous == ResourceAccess::read && next == ResourceAccess::read);
		}

		[[nodiscard]] bool requiresResourceBoundary(rhi::ResourceState previous, rhi::ResourceState next)
		{
			return previous != next;
		}
	} // namespace

	void PassExecutor::clear()
	{
		clearResourceBindings();
		m_passes.clear();
		m_terminalStates.clear();
		m_lastTerminalState = TerminalState{};
	}

	void PassExecutor::addPass(
		const PassNode& pass)
	{
		if (m_execution.status == Status::recording || m_execution.status == Status::recorded)
			throw std::logic_error("Pass list is frozen until submission or abandonment");
		m_plan.reserve(m_passes.size() + 1);
		m_dependencies.reserve((m_passes.size() + 1) * 8);
		m_passes.push_back(PassEntry{
			.pass = &pass,
			.enabled = true,
		});
		m_terminalStates.push_back(TerminalState{
			.passIndex = static_cast<uint32_t>(m_passes.size() - 1),
			.pass = &pass,
		});
	}

	PassExecutor::PassEntry* PassExecutor::findPassEntry(const PassNode& pass)
	{
		for (PassEntry& entry : m_passes)
		{
			if (entry.pass == &pass)
			{
				return &entry;
			}
		}
		return nullptr;
	}

	const PassExecutor::PassEntry* PassExecutor::findPassEntry(const PassNode& pass) const
	{
		for (const PassEntry& entry : m_passes)
		{
			if (entry.pass == &pass)
			{
				return &entry;
			}
		}
		return nullptr;
	}

	bool PassExecutor::setPassEnabled(const PassNode& pass, bool enabled)
	{
		PassEntry* entry = findPassEntry(pass);
		if (entry == nullptr)
		{
			return false;
		}
		entry->enabled = enabled;
		return true;
	}

	bool PassExecutor::isPassEnabled(const PassNode& pass) const
	{
		const PassEntry* entry = findPassEntry(pass);
		return entry != nullptr && entry->enabled;
	}

	void PassExecutor::setResourceTable(rhi::Device* device)
	{
		m_device = device;
	}

	rhi::TextureHandle PassExecutor::getTextureRHIHandle(TextureHandle handle) const
	{
		const TextureBinding* binding = findTextureBinding(handle);
		return binding != nullptr ? binding->rhiTexture : rhi::TextureHandle{};
	}

	void PassExecutor::clearResourceBindings()
	{
		if (m_execution.status == Status::recording || m_execution.status == Status::recorded)
			throw std::logic_error("Pass resource bindings are frozen during recording");
		abandonRecording();
		m_nextLocalIndex = 1;
		if (++m_localGeneration == 0) ++m_localGeneration;
		m_textureBindings.clear();
		m_bufferBindings.clear();
		m_executionTextureStates.clear();
		m_executionBufferStates.clear();
	}

	void PassExecutor::bindTexture(TextureBinding binding)
	{
		if (m_execution.status == Status::recording || m_execution.status == Status::recorded)
			throw std::logic_error("Pass resource bindings are frozen during recording");
		for (TextureBinding& existing : m_textureBindings)
		{
			if (existing.handle == binding.handle)
			{
				existing = binding;
				return;
			}
		}
		m_textureBindings.push_back(binding);
		m_executionTextureStates.reserve(m_textureBindings.size());
	}

	void PassExecutor::bindBuffer(BufferBinding binding)
	{
		if (m_execution.status == Status::recording || m_execution.status == Status::recorded)
			throw std::logic_error("Pass resource bindings are frozen during recording");
		// Update existing binding if handle already bound, otherwise add new
		for (BufferBinding& existing : m_bufferBindings)
		{
			if (existing.handle == binding.handle)
			{
				existing = binding;
				return;
			}
		}
		m_bufferBindings.push_back(binding);
		m_executionBufferStates.reserve(m_bufferBindings.size());
	}

	std::optional<PassExecutor::TextureBinding> PassExecutor::getTextureBinding(TextureHandle handle) const
	{
		const TextureBinding* binding = findTextureBinding(handle);
		return binding != nullptr ? std::optional<TextureBinding>{*binding} : std::nullopt;
	}

	std::optional<PassExecutor::BufferBinding> PassExecutor::getBufferBinding(BufferHandle handle) const
	{
		const BufferBinding* binding = findBufferBinding(handle);
		return binding != nullptr ? std::optional<BufferBinding>{*binding} : std::nullopt;
	}

	bool PassExecutor::hasBoundDependencies(const PassNode& pass) const
	{
		const PassNode::HandleSlice<PassResourceDependency> dependencies = pass.getDependencies();
		for (uint32_t index = 0; index < dependencies.count; ++index)
		{
			const PassResourceDependency& dependency = dependencies.data[index];
			if (dependency.requirement == PassResourceDependency::Requirement::optional) continue;
			if (dependency.type == PassResourceType::texture)
			{
				const TextureBinding* binding = findTextureBinding(dependency.textureHandle);
				if (binding == nullptr || binding->rhiTexture.isNull())
				{
					return false;
				}
			}
			else
			{
				const BufferBinding* binding = findBufferBinding(dependency.bufferHandle);
				if (binding == nullptr || binding->rhiBuffer.isNull())
				{
					return false;
				}
			}
		}
		return true;
	}

	const PassExecutor::TextureBinding* PassExecutor::findTextureBinding(TextureHandle handle) const
	{
		for (const TextureBinding& binding : m_textureBindings)
		{
			if (binding.handle == handle)
			{
				return &binding;
			}
		}
		return nullptr;
	}

	const PassExecutor::BufferBinding* PassExecutor::findBufferBinding(BufferHandle handle) const
	{
		for (const BufferBinding& binding : m_bufferBindings)
		{
			if (binding.handle == handle)
			{
				return &binding;
			}
		}
		return nullptr;
	}

	PassExecutor::BufferUsageState* PassExecutor::findBufferExecutionState(uint64_t key) const
	{
		for (BufferExecutionState& record : m_executionBufferStates)
		{
			if (record.key == key)
			{
				return &record.state;
			}
		}
		return nullptr;
	}

	PassExecutor::TextureUsageState* PassExecutor::findTextureExecutionState(uint64_t key) const
	{
		for (TextureExecutionState& record : m_executionTextureStates)
		{
			if (record.key == key)
			{
				return &record.state;
			}
		}
		return nullptr;
	}

	size_t PassExecutor::getPassCount() const
	{
		return m_passes.size();
	}

	const PassNode* PassExecutor::getPass(size_t index) const
	{
		return index < m_passes.size() ? m_passes[index].pass : nullptr;
	}

	PassExecutor::TerminalState PassExecutor::terminalState(const PassNode& pass) const
	{
		for (size_t index = 0; index < m_passes.size(); ++index)
		{
			if (m_passes[index].pass == &pass)
			{
				return terminalState(index);
			}
		}
		return TerminalState{};
	}

	PassExecutor::TerminalState PassExecutor::terminalState(size_t passIndex) const
	{
		if (passIndex >= m_terminalStates.size())
		{
			return TerminalState{};
		}
		return m_terminalStates[passIndex];
	}

	std::optional<rhi::ResourceState> PassExecutor::terminalTextureState(TextureHandle handle) const
	{
		const auto* binding = findTextureBinding(handle);
		if (!binding || binding->rhiTexture.isNull()) return std::nullopt;
		const TextureUsageState* usage = findTextureExecutionState(textureKey(*binding));
		return usage != nullptr ? std::optional<rhi::ResourceState>{usage->state} : std::nullopt;
	}

	void PassExecutor::recordTerminalState(
		uint32_t passIndex, const PassNode* pass, TerminalState::Outcome outcome) const
	{
		if (passIndex >= m_terminalStates.size())
		{
			return;
		}
		TerminalState& state = m_terminalStates[passIndex];
		state.outcome = outcome;
		state.passIndex = passIndex;
		state.pass = pass;
	}

	TextureHandle PassExecutor::importTexture(TextureBinding binding)
	{
		if (m_nextLocalIndex >= 0xF000u) throw std::length_error("Pass resource ID space exhausted");
		while (findTextureBinding(TextureHandle{m_nextLocalIndex, m_localGeneration}))
			if (++m_nextLocalIndex >= 0xF000u) throw std::length_error("Pass resource ID space exhausted");
		binding.handle = TextureHandle{m_nextLocalIndex++, m_localGeneration};
		bindTexture(binding);
		return binding.handle;
	}

	BufferHandle PassExecutor::importBuffer(BufferBinding binding)
	{
		if (m_nextLocalIndex >= 0xF000u) throw std::length_error("Pass resource ID space exhausted");
		while (findBufferBinding(BufferHandle{m_nextLocalIndex, m_localGeneration}))
			if (++m_nextLocalIndex >= 0xF000u) throw std::length_error("Pass resource ID space exhausted");
		binding.handle = BufferHandle{m_nextLocalIndex++, m_localGeneration};
		bindBuffer(binding);
		return binding.handle;
	}

	uint64_t PassExecutor::textureKey(const TextureBinding& view) const
	{
		// Exact aliases share a state. Disjoint ranges are independent. A partial
		// overlap requires the caller to split views before importing them.
		for (const auto& candidate : m_textureBindings)
		{
			if (candidate.rhiTexture != view.rhiTexture) continue;
			if (candidate.baseMipLevel == view.baseMipLevel && candidate.levelCount == view.levelCount
				&& candidate.baseArrayLayer == view.baseArrayLayer && candidate.layerCount == view.layerCount
				&& candidate.aspect == view.aspect) return toHandleKey(candidate.handle);
		}
		return toHandleKey(view.handle);
	}

	bool PassExecutor::textureContentValid(TextureHandle handle) const
	{
		const auto* binding = findTextureBinding(handle);
		if (!binding || binding->rhiTexture.isNull()) return false;
		const auto* state = findTextureExecutionState(textureKey(*binding));
		return state && state->valid;
	}

	bool PassExecutor::bufferContentValid(BufferHandle handle) const
	{
		const auto* binding = findBufferBinding(handle);
		if (!binding || binding->rhiBuffer.isNull()) return false;
		const auto* state = findBufferExecutionState(toHandleKey(binding->rhiBuffer));
		return state && state->valid;
	}

	void PassExecutor::plan(const PassContext& context)
	{
		m_plan.clear();
		m_dependencies.clear();
		m_terminalStates.resize(m_passes.size());
		m_lastTerminalState = {};
		for (uint32_t i = 0; i < m_passes.size(); ++i)
		{
			const auto& entry = m_passes[i];
			const auto* pass = entry.pass;
			auto& terminal = m_terminalStates[i];
			terminal = {.passIndex = i, .pass = pass};
			m_plan.push_back({pass, m_dependencies.size(), 0});
			if (!entry.enabled)
			{
				terminal.outcome = TerminalState::Outcome::skippedDisabled;
				continue;
			}
			auto local = context;
			local.passIndex = i;
			local.recording = PassContext::Recording::invoked;
			if (!pass->shouldRecord(local))
			{
				terminal.outcome = TerminalState::Outcome::skippedPredicate;
				continue;
			}
			const auto dependencies = pass->getDependencies();
			for (uint32_t j = 0; j < dependencies.count; ++j)
			{
				const auto& dep = dependencies.data[j];
				if (dep.requirement == PassResourceDependency::Requirement::required)
				{
					const auto* buffer = dep.type == PassResourceType::buffer ? findBufferBinding(dep.bufferHandle) : nullptr;
					const auto* texture = dep.type == PassResourceType::texture ? findTextureBinding(dep.textureHandle) : nullptr;
					if ((!buffer || buffer->rhiBuffer.isNull()) && (!texture || texture->rhiTexture.isNull()))
					{
						terminal.outcome = TerminalState::Outcome::skippedMissingBindings;
						break;
					}
				}
				m_dependencies.push_back(dep);
				++m_plan.back().count;
			}
		}
	}

	bool PassExecutor::inputsValid(const PlannedPass& pass) const
	{
		for (uint32_t i = 0; i < pass.count; ++i)
		{
			const auto& dep = m_dependencies[pass.first + i];
			if (!dep.requiresContent) continue;
			if (dep.type == PassResourceType::texture ? !textureContentValid(dep.textureHandle)
			                                          : !bufferContentValid(dep.bufferHandle)) return false;
		}
		return true;
	}

	void PassExecutor::publishWrites(const PlannedPass& pass, bool produced)
	{
		for (uint32_t i = 0; i < pass.count; ++i)
		{
			const auto& dep = m_dependencies[pass.first + i];
			if (dep.access == ResourceAccess::read && !dep.discardAfter) continue;
			const bool valid = produced && !dep.discardAfter;
			if (dep.type == PassResourceType::texture)
			{
				const auto* binding = findTextureBinding(dep.textureHandle);
				if (binding && !binding->rhiTexture.isNull())
					if (auto* usage = findTextureExecutionState(textureKey(*binding))) usage->valid = valid;
			}
			else if (const auto* binding = findBufferBinding(dep.bufferHandle); binding && !binding->rhiBuffer.isNull())
			{
				if (auto* usage = findBufferExecutionState(toHandleKey(binding->rhiBuffer))) usage->valid = valid;
			}
		}
	}

	void PassExecutor::abandonRecording() noexcept
	{
		m_executionTextureStates.clear();
		m_executionBufferStates.clear();
		m_execution.status = Status::abandoned;
		m_execution.submission = {};
		m_lastTerminalState = {};
		m_terminalStates.clear();
	}

	void PassExecutor::commitSubmission(uint64_t serial, rhi::SubmissionToken token)
	{
		if (m_execution.status != Status::recorded || serial != m_execution.serial || !token.isValid()
			|| (m_execution.queue.isValid() && token.queue != m_execution.queue))
			throw std::logic_error("Pass submission does not match a recorded execution");
		m_execution.queue = token.queue;
		m_execution.submission = token;
		m_execution.status = Status::submitted;
	}

	uint64_t PassExecutor::execute(const PassContext& context, const ExecutionHooks* hooks, rhi::QueueIdentity queue)
	{
		VKDEMO_CPU_SCOPE("Renderer.PassExecutor.Execute");
		if (m_execution.status == Status::recording || m_execution.status == Status::recorded)
			throw std::logic_error("Commit or abandon the preceding pass recording first");
		m_execution = {Status::recording, m_execution.serial + 1, context.frameNumber, context.frameIndex, {}, queue};
		try
		{
			plan(context);
			record(context, hooks);
			m_execution.status = Status::recorded;
			return m_execution.serial;
		}
		catch (...)
		{
			abandonRecording();
			throw;
		}
	}

	void PassExecutor::record(const PassContext& context, const ExecutionHooks* hooks)
	{
		m_executionBufferStates.clear();
		m_executionTextureStates.clear();
		const auto overlaps = [](uint32_t a, uint32_t countA, uint32_t b, uint32_t countB)
		{
			return uint64_t(a) < uint64_t(b) + countB && uint64_t(b) < uint64_t(a) + countA;
		};
		for (const auto& binding : m_textureBindings)
		{
			if (binding.rhiTexture.isNull()) continue;
			if (binding.contentValid && binding.initialState == rhi::ResourceState::Undefined)
				throw std::invalid_argument("Undefined images cannot import valid content");
			if (!binding.levelCount || !binding.layerCount) throw std::invalid_argument("Empty pass texture range");
			for (const auto& prior : m_textureBindings)
			{
				if (&prior == &binding) break;
				if (prior.rhiTexture != binding.rhiTexture) continue;
				if (overlaps(prior.baseMipLevel, prior.levelCount, binding.baseMipLevel, binding.levelCount)
					&& overlaps(prior.baseArrayLayer, prior.layerCount, binding.baseArrayLayer, binding.layerCount)
					&& (prior.aspect != binding.aspect || prior.baseMipLevel != binding.baseMipLevel ||
						prior.levelCount != binding.levelCount || prior.baseArrayLayer != binding.baseArrayLayer ||
						prior.layerCount != binding.layerCount || prior.initialState != binding.initialState))
					throw std::invalid_argument("Overlapping pass texture imports must agree on range and initial state");
			}
			const auto key = textureKey(binding);
			if (auto* previous = findTextureExecutionState(key))
				previous->valid |= binding.contentValid;
			else
				m_executionTextureStates.push_back({key, {.valid = binding.contentValid, .state = binding.initialState}});
		}
		for (const auto& binding : m_bufferBindings)
		{
			if (binding.rhiBuffer.isNull()) continue;
			const auto key = toHandleKey(binding.rhiBuffer);
			if (auto* previous = findBufferExecutionState(key)) previous->valid |= binding.contentValid;
			else m_executionBufferStates.push_back({key, {.valid = binding.contentValid}});
		}
		for (uint32_t passIndex = 0; passIndex < m_plan.size(); ++passIndex)
		{
			const auto& planned = m_plan[passIndex];
			const auto* pass = planned.pass;
			if (m_terminalStates[passIndex].outcome != TerminalState::Outcome::notRun) continue;
			if (!inputsValid(planned))
			{
				recordTerminalState(passIndex, pass, TerminalState::Outcome::skippedInvalidContent);
				continue;
			}

			if (hooks != nullptr)
			{
				auto local = context;
				local.passIndex = passIndex;
				hooks->beforePass(local, *pass, passIndex);
			}

			for (uint32_t i = 0; i < planned.count; ++i)
			{
				const PassResourceDependency& dependency = m_dependencies[planned.first + i];
				if (dependency.type == PassResourceType::buffer)
				{
					const BufferBinding* binding = findBufferBinding(dependency.bufferHandle);
					if (binding == nullptr || binding->rhiBuffer.isNull())
					{
						continue;
					}

					const uint64_t key = toHandleKey(binding->rhiBuffer);
					BufferUsageState* previousState = findBufferExecutionState(key);
					if (previousState != nullptr && previousState->stages != rhi::StageFlags::none && requiresBarrier(previousState->access, dependency.access) && context
						.commandBuffer != nullptr)
					{
						// Wave 7 dual-barrier model: buffer producer->consumer sync goes through the
						// stage-barrier main path (global backend memory barrier). Buffers carry no image
						// layout, so a memory barrier is sufficient; the hazard covers both shader
						// buffer writes and indirect-argument reads.
						context.commandBuffer->barrier(previousState->stages,
						                               dependencyStages(dependency),
						                               previousState->hazards | dependencyHazards(dependency));
					}

					if (previousState == nullptr)
					{
						m_executionBufferStates.push_back(BufferExecutionState{.key = key});
						previousState = &m_executionBufferStates.back().state;
					}
					const bool accumulate = previousState->access == ResourceAccess::read && dependency.access == ResourceAccess::read;
					previousState->stages = accumulate ? previousState->stages | dependencyStages(dependency) : dependencyStages(dependency);
					previousState->hazards = accumulate ? previousState->hazards | dependencyHazards(dependency) : dependencyHazards(dependency);
					previousState->access = dependency.access;
					continue;
				}

				const TextureBinding* binding = findTextureBinding(dependency.textureHandle);
				if (binding == nullptr || binding->rhiTexture.isNull())
				{
					continue;
				}

				const uint64_t key = textureKey(*binding);
				TextureUsageState* textureState = findTextureExecutionState(key);
				if (textureState == nullptr)
				{
					m_executionTextureStates.push_back(TextureExecutionState{
						.key = key,
						.state = TextureUsageState{
							.stages = rhi::StageFlags::none,
							.hazards = rhi::HazardFlags::none,
							.access = ResourceAccess::read,
							.state = binding->initialState,
						},
					});
					textureState = &m_executionTextureStates.back().state;
				}

				const rhi::ResourceState requiredState = resolveRequiredTextureState(*binding, dependency);
				const rhi::ResourceState currentState = textureState->state;

				const bool needsMemoryBarrier = textureState->stages != rhi::StageFlags::none && requiresBarrier(textureState->access, dependency.access);
				if (needsMemoryBarrier && context.commandBuffer != nullptr)
				{
					context.commandBuffer->barrier(textureState->stages,
					                               dependencyStages(dependency),
					                               textureState->hazards | dependencyHazards(dependency));
				}

				if (requiresResourceBoundary(currentState, requiredState))
				{
					if (context.commandBuffer != nullptr && !binding->rhiTexture.isNull())
					{
						const rhi::TextureBarrier textureBarrier{
							.texture = binding->rhiTexture,
							.before = currentState,
							.after = requiredState,
							.range = {
								.aspect = binding->aspect,
								.baseMipLevel = binding->baseMipLevel,
								.levelCount = binding->levelCount,
								.baseArrayLayer = binding->baseArrayLayer,
								.layerCount = binding->layerCount
							},
						};
						context.commandBuffer->resourceBarrier(std::span{&textureBarrier, 1}, {});
					}
					else
					{
						// Contract failure: attachment not mirrored into the registry; explicit
						// resource boundary requires a resource table.
						ASSERT(false,
						       "PassExecutor explicit texture boundaries require registry-backed RHI texture handles");
					}
				}

				const bool accumulate = textureState->access == ResourceAccess::read && dependency.access == ResourceAccess::read;
				textureState->stages = accumulate ? textureState->stages | dependencyStages(dependency) : dependencyStages(dependency);
				textureState->hazards = accumulate ? textureState->hazards | dependencyHazards(dependency) : dependencyHazards(dependency);
				textureState->access = dependency.access;
				textureState->state = requiredState;
			}

			PassContext scopedContext = context;
			scopedContext.passIndex = passIndex;

			demo::profiling::ScopedCpuRange passCpuRange(pass->getName());
			ScopedCommandEvent passCommandEvent(context.commandBuffer, pass->getName());
			scopedContext.recording = PassContext::Recording::invoked;
			pass->execute(scopedContext);
			const auto result = scopedContext.recording;
			const bool produced = result == PassContext::Recording::produced;
			if (result != PassContext::Recording::skipped) publishWrites(planned, produced);
			recordTerminalState(passIndex, pass, produced ? TerminalState::Outcome::executed :
				result == PassContext::Recording::skipped ? TerminalState::Outcome::skippedRecording :
				TerminalState::Outcome::invoked);
			if (produced) m_lastTerminalState = m_terminalStates[passIndex];

			if (hooks != nullptr)
			{
				hooks->afterPass(scopedContext, *pass, passIndex);
			}
		}
	}
} // namespace demo
