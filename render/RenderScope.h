#pragma once

#include "Pass.h"
#include "../rhi/RHICapabilities.h"
#include <stdexcept>
#include <utility>

namespace demo
{
	enum class ScopeSupport { supported, missingAttachment, unsupportedLocalRead, invalidLocalRead };

	[[nodiscard]] inline ScopeSupport renderScopeSupport(
		const rhi::RenderPassDesc& desc, const rhi::CapabilityReport& caps)
	{
		if (desc.colorTargets.empty() && !desc.depthTarget) return ScopeSupport::missingAttachment;
		for (const auto& color : desc.colorTargets)
			if (color.view.isNull()) return ScopeSupport::missingAttachment;
		if (desc.depthTarget && desc.depthTarget->view.isNull()) return ScopeSupport::missingAttachment;
		if (!desc.enableLocalRead)
			return desc.inputAttachments.empty() ? ScopeSupport::supported : ScopeSupport::invalidLocalRead;
		if (!caps.tileLocalRead) return ScopeSupport::unsupportedLocalRead;
		if (desc.inputAttachments.empty()) return ScopeSupport::invalidLocalRead;
		for (const auto& input : desc.inputAttachments)
		{
			bool attached = false;
			for (const auto& color : desc.colorTargets)
				attached |= color.view == input.view && color.state == input.state;
			if (!attached) return ScopeSupport::invalidLocalRead;
		}
		return ScopeSupport::supported;
	}

	// One PassNode owns the union of external dependencies. No transitions, dispatch,
	// sampling of live attachments or encoder switches are allowed between phases.
	class RenderScope
	{
	public:
		RenderScope(rhi::CommandBuffer& commands, const rhi::RenderPassDesc& desc,
		            const rhi::CapabilityReport& caps = {})
			: m_commands(commands)
		{
			const auto support = renderScopeSupport(desc, caps);
			if (support == ScopeSupport::unsupportedLocalRead)
				throw std::invalid_argument("Tile-local reads require native attachment support");
			if (support != ScopeSupport::supported)
				throw std::invalid_argument("Invalid render scope attachments");
			m_encoder = commands.beginRenderPass(desc);
			if (!m_encoder) throw std::runtime_error("Render scope did not acquire an encoder");
		}
		RenderScope(const RenderScope&) = delete;
		RenderScope& operator=(const RenderScope&) = delete;

		template<class Record>
		void phase(Record&& record)
		{
			if (!m_encoder) throw std::logic_error("Render scope is closed");
			std::forward<Record>(record)(*m_encoder);
		}

		void end()
		{
			if (!m_encoder) throw std::logic_error("Render scope already ended");
			m_encoder = nullptr;
			m_commands.endEncoding();
		}
		~RenderScope()
		{
			// During unwinding the recording is abandoned by the caller.
			if (m_encoder)
			{
				try { m_commands.endEncoding(); } catch (...) {}
			}
		}

		// Load needs a producer or imported contents. Discarded stores must never
		// make contents available to a consumer outside the scope.
		static PassResourceDependency color(TextureHandle logical, const rhi::RenderTargetDesc& target)
		{
			const bool load = target.loadOp == rhi::LoadOp::load;
			auto dependency = PassResourceDependency::texture(logical,
				load ? ResourceAccess::readWrite : ResourceAccess::write,
				rhi::StageFlags::rasterColorOut, rhi::HazardFlags::textureWrites, target.state).required();
			dependency.discardAfter = target.storeOp == rhi::StoreOp::dontCare;
			return dependency;
		}
	private:
		rhi::CommandBuffer& m_commands;
		rhi::RenderEncoder* m_encoder{};
	};
}
