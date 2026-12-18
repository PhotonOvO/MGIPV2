#pragma once

#include "ArgumentTables.h"
#include "../rhi/RHIDevice.h"
#include <vector>

namespace demo
{
	rhi::ArgumentBinding makeArgumentBinding(uint32_t logicalIndex,
	                                         rhi::BindlessResourceType resourceType,
	                                         uint32_t descriptorCount,
	                                         rhi::ResourceVisibility visibility,
	                                         bool bindless = false);

	// Caller takes sole ownership and releases the handle through the same device.
	rhi::ArgumentLayoutHandle createOwnedLayout(rhi::Device&, const ArgumentLayoutDesc&);
	rhi::ArgumentTableHandle createOwnedTable(rhi::Device&, rhi::ArgumentLayoutHandle, const char*);

	// One owner per module or completed frame slot. Handles exposed to passes are borrowed.
	class ArgumentTableOwner
	{
	public:
		ArgumentTableOwner() = default;
		ArgumentTableOwner(const ArgumentTableOwner&) = delete;
		ArgumentTableOwner& operator=(const ArgumentTableOwner&) = delete;
		ArgumentTableOwner(ArgumentTableOwner&&) noexcept = default;

		rhi::ArgumentLayoutHandle layout(rhi::Device&, const ArgumentLayoutDesc&);
		rhi::ArgumentLayoutHandle layout(rhi::Device&, std::span<const rhi::ArgumentBinding>, const char*);
		rhi::ArgumentTableHandle persistent(rhi::Device&, rhi::ArgumentLayoutHandle, const char*);
		rhi::ArgumentTableHandle adopt(rhi::ArgumentTableHandle table);
		void shutdown(rhi::Device&);

	private:
		std::vector<rhi::ArgumentTableHandle> m_tables;
		std::vector<rhi::ArgumentLayoutHandle> m_layouts;
	};
}
