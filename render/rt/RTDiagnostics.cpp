#include "RTDiagnostics.h"

namespace demo
{
	RTCounters& RTDiagnostics::writeSlot(uint64_t frameIndex)
	{
		return m_slots[static_cast<size_t>(frameIndex & 1u)];
	}

	const RTCounters& RTDiagnostics::readSlot(uint64_t frameIndex) const
	{
		// One frame behind the write slot.
		return m_slots[static_cast<size_t>((frameIndex + 1u) & 1u)];
	}

	void RTDiagnostics::registerView(DebugView view)
	{
		if (view.id == 0u)
		{
			return;
		}
		for (DebugView& existing : m_views)
		{
			if (existing.id == view.id)
			{
				existing = view;
				return;
			}
		}
		m_views.push_back(view);
	}

	const DebugView* RTDiagnostics::findView(uint32_t id) const
	{
		for (const DebugView& view : m_views)
		{
			if (view.id == id)
			{
				return &view;
			}
		}
		return nullptr;
	}

	std::span<const DebugView> RTDiagnostics::views() const
	{
		return {m_views.data(), m_views.size()};
	}

	float RTDiagnostics::propagationHitRate() const
	{
		const RTCounters& slot = readSlot(0u);
		if (slot.propagationQueries == 0u)
		{
			return 0.0f;
		}
		return static_cast<float>(slot.propagationHits)
			/ static_cast<float>(slot.propagationQueries);
	}
} // namespace demo
