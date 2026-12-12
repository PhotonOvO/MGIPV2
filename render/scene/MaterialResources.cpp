#include "MaterialResources.h"

#include "../ArgumentTables.h"
#include "../ShaderInterop.h"

namespace demo
{
	void MaterialResources::resetBindings(uint32_t frameCount)
	{
		materialArgumentTable = {};
		materialArgumentTables.clear();
		m_tableGenerations.clear();
		m_descriptors.assign(frameCount ? maxTextures : 0u, Descriptor{});
		m_generation = 1;
		reserveTables(frameCount);
	}

	void MaterialResources::reserveTables(std::size_t frameCount)
	{
		materialArgumentTables.reserve(frameCount);
		m_tableGenerations.resize(frameCount, 0);
	}

	void MaterialResources::setTexture(uint32_t index, rhi::TextureViewHandle view)
	{
		if (index >= m_descriptors.size())
			return;
		m_descriptors[index] = {view, true};
		markDescriptorsDirty();
	}

	void MaterialResources::invalidateTexture(uint32_t index)
	{
		if (index >= m_descriptors.size() || !m_descriptors[index].valid)
			return;
		m_descriptors[index] = {};
		markDescriptorsDirty();
	}

	bool MaterialResources::needsUpdate(uint32_t slot) const
	{
		return slot < materialArgumentTables.size() && slot < m_tableGenerations.size()
		    && m_tableGenerations[slot] != m_generation;
	}

	std::vector<rhi::ArgumentBinding> MaterialResources::buildLayout(bool separateSampler) const
	{
		std::vector<rhi::ArgumentBinding> entries{{
			.binding = kMaterialBindlessTexturesIndex,
			.type = separateSampler ? rhi::ArgumentType::sampledTexture : rhi::ArgumentType::combinedImageSampler,
			.visibility = rhi::ShaderStage::allGraphics,
			.arrayCount = maxTextures,
			.bindless = true,
		}};
		if (separateSampler)
			entries.push_back({
				.binding = shaderio::LBindSharedTextureSampler,
				.type = rhi::ArgumentType::sampler,
				.visibility = rhi::ShaderStage::allGraphics,
				.arrayCount = 1,
			});
		return entries;
	}

	std::vector<rhi::ArgumentWrite> MaterialResources::buildWrites(
		rhi::TextureViewHandle placeholder, bool separateSampler) const
	{
		std::vector<rhi::ArgumentWrite> writes;
		writes.reserve((placeholder.isNull() ? defaultSlotCount : m_descriptors.size())
		               + (separateSampler ? 1u : 0u));
		for (uint32_t index = 0; index < m_descriptors.size(); ++index)
		{
			// Overwrite stale array entries when the owning frame slot is safe to update.
			const Descriptor& descriptor = m_descriptors[index];
			const auto view = descriptor.valid ? descriptor.view : placeholder;
			if (view.isNull())
				continue;
			writes.push_back(rhi::ArgumentWrite{
				.binding = kMaterialBindlessTexturesIndex,
				.arrayElement = index,
				.type = separateSampler ? rhi::ArgumentType::sampledTexture
				                        : rhi::ArgumentType::combinedImageSampler,
				.textureView = view,
				.sampler = separateSampler ? rhi::SamplerHandle{} : materialSamplerHandle,
			});
		}
		if (separateSampler)
		{
			writes.push_back(rhi::ArgumentWrite{
				.binding = shaderio::LBindSharedTextureSampler,
				.type = rhi::ArgumentType::sampler,
				.sampler = materialSamplerHandle,
			});
		}
		return writes;
	}
} // namespace demo
