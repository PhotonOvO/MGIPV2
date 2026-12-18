#include "PassExecutor.h"
#include "../common/ProfilerMarkers.h"
#include "../rhi/RHIDevice.h"

#include <cassert>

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

		// Wave 7: map the declarative ShaderStage mask to the StageFlags used by the
		// stage-barrier main path (CommandBuffer::barrier -> backend memory barrier).
		rhi::StageFlags toStageFlags(demo::rhi::ShaderStage stageMask)
		{
			const uint32_t mask = static_cast<uint32_t>(stageMask);
			rhi::StageFlags result = rhi::StageFlags::none;
			if ((mask & static_cast<uint32_t>(demo::rhi::ShaderStage::vertex)) != 0) result = result |
				rhi::StageFlags::vertexShader;
			if ((mask & static_cast<uint32_t>(demo::rhi::ShaderStage::fragment)) != 0) result = result |
				rhi::StageFlags::fragmentShader;
			if ((mask & static_cast<uint32_t>(demo::rhi::ShaderStage::compute)) != 0) result = result |
				rhi::StageFlags::compute;
			return result == rhi::StageFlags::none ? rhi::StageFlags::all : result;
		}

		[[nodiscard]] rhi::StageFlags dependencyStages(const PassResourceDependency& dependency)
		{
			return dependency.stages == rhi::StageFlags::none ? toStageFlags(dependency.stageMask) : dependency.stages;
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
		m_passes.clear();
		m_terminalStates.clear();
		m_lastTerminalState = TerminalState{};
	}

	void PassExecutor::addPass(
		const PassNode& pass, MissingBindingPolicy missingBindingPolicy)
	{
		m_passes.push_back(PassEntry{
			.pass = &pass,
			.enabled = true,
			.missingBindingPolicy = missingBindingPolicy,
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

	bool PassExecutor::setMissingBindingPolicy(
		const PassNode& pass, MissingBindingPolicy policy)
	{
		PassEntry* entry = findPassEntry(pass);
		if (entry == nullptr)
		{
			return false;
		}
		entry->missingBindingPolicy = policy;
		return true;
	}

	PassExecutor::MissingBindingPolicy PassExecutor::getMissingBindingPolicy(
		const PassNode& pass) const
	{
		const PassEntry* entry = findPassEntry(pass);
		return entry != nullptr ? entry->missingBindingPolicy : MissingBindingPolicy::ignore;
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
		m_textureBindings.clear();
		m_bufferBindings.clear();
		m_executionTextureStates.clear();
		m_executionBufferStates.clear();
	}

	void PassExecutor::bindTexture(TextureBinding binding)
	{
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
		const TextureUsageState* usage = findTextureExecutionState(toHandleKey(handle));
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

	void PassExecutor::execute(const PassContext& context, const ExecutionHooks* hooks) const
	{
		VKDEMO_CPU_SCOPE("Renderer.PassExecutor.Execute");
		m_executionBufferStates.clear();
		m_executionTextureStates.clear();
		m_lastTerminalState = TerminalState{};
		m_terminalStates.resize(m_passes.size());
		for (uint32_t passIndex = 0; passIndex < m_passes.size(); ++passIndex)
		{
			m_terminalStates[passIndex] = TerminalState{
				.passIndex = passIndex,
				.pass = m_passes[passIndex].pass,
			};
		}

		for (const TextureBinding& binding : m_textureBindings)
		{
			m_executionTextureStates.push_back(TextureExecutionState{
				.key = toHandleKey(binding.handle),
				.state = TextureUsageState{
					.stages = rhi::StageFlags::none,
					.hazards = rhi::HazardFlags::none,
					.access = ResourceAccess::read,
					.state = binding.initialState,
				},
			});
		}

		for (uint32_t passIndex = 0; passIndex < m_passes.size(); ++passIndex)
		{
			const PassEntry& passEntry = m_passes[passIndex];
			const PassNode* pass = passEntry.pass;
			assert(pass != nullptr);
			if (!passEntry.enabled)
			{
				recordTerminalState(passIndex, pass, TerminalState::Outcome::skippedDisabled);
				continue;
			}
			if (passEntry.missingBindingPolicy == MissingBindingPolicy::skipPass &&
				!hasBoundDependencies(*pass))
			{
				recordTerminalState(
					passIndex, pass, TerminalState::Outcome::skippedMissingBindings);
				continue;
			}

			if (hooks != nullptr)
			{
				hooks->beforePass(context, *pass, passIndex);
			}

			const PassNode::HandleSlice<PassResourceDependency> dependencies = pass->getDependencies();
			for (uint32_t i = 0; i < dependencies.count; ++i)
			{
				const PassResourceDependency& dependency = dependencies.data[i];
				if (dependency.type == PassResourceType::buffer)
				{
					const BufferBinding* binding = findBufferBinding(dependency.bufferHandle);
					if (binding == nullptr || binding->rhiBuffer.isNull())
					{
						continue;
					}

					const uint64_t key = toHandleKey(dependency.bufferHandle);
					BufferUsageState* previousState = findBufferExecutionState(key);
					if (previousState != nullptr && requiresBarrier(previousState->access, dependency.access) && context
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
					previousState->stages = dependencyStages(dependency);
					previousState->hazards = dependencyHazards(dependency);
					previousState->access = dependency.access;
					continue;
				}

				const TextureBinding* binding = findTextureBinding(dependency.textureHandle);
				if (binding == nullptr || binding->rhiTexture.isNull())
				{
					continue;
				}

				const uint64_t key = toHandleKey(dependency.textureHandle);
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

				const bool needsMemoryBarrier = requiresBarrier(textureState->access, dependency.access);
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
								.baseMipLevel = 0,
								.levelCount = ~0u,
								.baseArrayLayer = 0,
								.layerCount = ~0u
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

				textureState->stages = dependencyStages(dependency);
				textureState->hazards = dependencyHazards(dependency);
				textureState->access = dependency.access;
				textureState->state = requiredState;
			}

			PassContext scopedContext = context;
			scopedContext.passIndex = passIndex;

			demo::profiling::ScopedCpuRange passCpuRange(pass->getName());
			ScopedCommandEvent passCommandEvent(context.commandBuffer, pass->getName());
			std::fflush(stderr);
			pass->execute(scopedContext);
			std::fflush(stderr);
			recordTerminalState(passIndex, pass, TerminalState::Outcome::executed);
			m_lastTerminalState = m_terminalStates[passIndex];

			if (hooks != nullptr)
			{
				hooks->afterPass(scopedContext, *pass, passIndex);
			}
		}
	}
} // namespace demo
