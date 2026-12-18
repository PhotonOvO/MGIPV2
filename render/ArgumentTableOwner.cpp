#include "ArgumentTableOwner.h"
#include "../common/Common.h"
#include <utility>

namespace demo
{
	// Maps a legacy BindlessResourceType to the new ArgumentType + dynamic-offset flag.
	// Note: BindlessResourceType::sampledTexture is a COMBINED_IMAGE_SAMPLER (shaders sample
	// via sampler2D), so it maps to ArgumentType::combinedImageSampler, not sampledTexture.
	static std::pair<rhi::ArgumentType, bool> toArgumentType(rhi::BindlessResourceType type)
	{
		using BR = rhi::BindlessResourceType;
		using AT = rhi::ArgumentType;
		switch (type)
		{
		case BR::sampler: return {AT::sampler, false};
		case BR::sampledTexture: return {AT::combinedImageSampler, false};
		case BR::sampledImage: return {AT::sampledTexture, false};
		case BR::storageTexture: return {AT::storageTexture, false};
		case BR::uniformBuffer: return {AT::uniformBuffer, false};
		case BR::storageBuffer: return {AT::storageBuffer, false};
		case BR::uniformBufferDynamic: return {AT::uniformBuffer, true};
		case BR::storageBufferDynamic: return {AT::storageBuffer, true};
		default: return {AT::storageBuffer, false};
		}
	}

	rhi::ArgumentBinding makeArgumentBinding(uint32_t logicalIndex,
	                                         rhi::BindlessResourceType resourceType,
	                                         uint32_t descriptorCount,
	                                         rhi::ResourceVisibility visibility,
	                                         bool bindless)
	{
		const std::pair<rhi::ArgumentType, bool> mapped = toArgumentType(resourceType);
		return rhi::ArgumentBinding{
			.binding = logicalIndex,
			.type = mapped.first,
			.visibility = static_cast<rhi::ShaderStage>(static_cast<uint32_t>(visibility)),
			.arrayCount = descriptorCount,
			.bindless = bindless,
			.dynamicOffset = mapped.second,
		};
	}

	rhi::ArgumentLayoutHandle createOwnedLayout(rhi::Device& device, const ArgumentLayoutDesc& desc)
	{
		std::vector<rhi::ArgumentBinding> bindings;
		bindings.reserve(desc.entryCount);
		for (uint32_t i = 0; i < desc.entryCount; ++i)
		{
			const auto& entry = desc.entries[i];
			bindings.push_back(makeArgumentBinding(entry.binding, entry.type, entry.count,
				static_cast<rhi::ResourceVisibility>(entry.visibility)));
		}
		return device.createArgumentLayout({.bindings = bindings, .debugName = "argument-layout"});
	}

	rhi::ArgumentLayoutHandle ArgumentTableOwner::layout(rhi::Device& device, const ArgumentLayoutDesc& desc)
	{
		auto handle = createOwnedLayout(device, desc);
		if (!handle.isNull()) m_layouts.push_back(handle);
		return handle;
	}

	rhi::ArgumentLayoutHandle ArgumentTableOwner::layout(rhi::Device& device,
		std::span<const rhi::ArgumentBinding> bindings, const char* name)
	{
		auto handle = device.createArgumentLayout({.bindings = bindings, .debugName = name});
		if (!handle.isNull()) m_layouts.push_back(handle);
		return handle;
	}

	rhi::ArgumentTableHandle ArgumentTableOwner::adopt(rhi::ArgumentTableHandle table)
	{
		if (!table.isNull()) m_tables.push_back(table);
		return table;
	}

	rhi::ArgumentTableHandle ArgumentTableOwner::persistent(rhi::Device& device,
		rhi::ArgumentLayoutHandle layout, const char* name)
	{
		return adopt(createOwnedTable(device, layout, name));
	}

	rhi::ArgumentTableHandle createOwnedTable(rhi::Device& device, rhi::ArgumentLayoutHandle layout, const char* name)
	{
		ASSERT(!layout.isNull(), "Persistent table requires a layout");
		return device.createArgumentTable({.layout = layout,
			.lifetime = rhi::ArgumentTableLifetime::persistent, .debugName = name});
	}

	void ArgumentTableOwner::shutdown(rhi::Device& device)
	{
		for (auto table : m_tables) device.destroyArgumentTable(table);
		m_tables.clear();
		for (auto layout : m_layouts) device.destroyArgumentLayout(layout);
		m_layouts.clear();
	}
}
