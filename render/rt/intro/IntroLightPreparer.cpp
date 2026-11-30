#include "IntroLightPreparer.h"

namespace demo
{
	namespace
	{
		bool sameLight(const IntroLightBase& a, const IntroLightBase& b)
		{
			return a.type == b.type && a.intensity == b.intensity
				&& a.position[0] == b.position[0] && a.position[1] == b.position[1]
				&& a.position[2] == b.position[2] && a.direction[0] == b.direction[0]
				&& a.direction[1] == b.direction[1] && a.direction[2] == b.direction[2];
		}
	} // namespace

	IntroLightBuffers introPackLights(std::span<const IntroLightDesc> lights,
	                                  uint32_t emissiveTriangleCount, uint64_t cachedRevision)
	{
		IntroLightBuffers out{};
		out.base.reserve(lights.size());

		const uint32_t directionalStart = 0u;
		for (const IntroLightDesc& l : lights)
		{
			if (l.type != IntroLightType::Directional)
			{
				continue;
			}
			IntroLightBase b{};
			b.position[0] = l.position[0];
			b.position[1] = l.position[1];
			b.position[2] = l.position[2];
			b.direction[0] = l.direction[0];
			b.direction[1] = l.direction[1];
			b.direction[2] = l.direction[2];
			b.color[0] = l.color[0];
			b.color[1] = l.color[1];
			b.color[2] = l.color[2];
			b.intensity = l.intensity;
			b.angularRadiusRad = l.angularRadiusRad;
			b.type = static_cast<uint32_t>(l.type);
			out.base.push_back(b);
		}
		out.directional = {directionalStart, static_cast<uint32_t>(out.base.size()) - directionalStart};

		const uint32_t localStart = static_cast<uint32_t>(out.base.size());
		for (const IntroLightDesc& l : lights)
		{
			if (l.type == IntroLightType::Directional)
			{
				continue;
			}
			IntroLightBase b{};
			b.position[0] = l.position[0];
			b.position[1] = l.position[1];
			b.position[2] = l.position[2];
			b.direction[0] = l.direction[0];
			b.direction[1] = l.direction[1];
			b.direction[2] = l.direction[2];
			b.color[0] = l.color[0];
			b.color[1] = l.color[1];
			b.color[2] = l.color[2];
			b.intensity = l.intensity;
			b.angularRadiusRad = l.angularRadiusRad;
			b.type = static_cast<uint32_t>(l.type);
			out.base.push_back(b);
		}
		out.localAnalytic = {localStart, static_cast<uint32_t>(out.base.size()) - localStart};
		out.emissiveTriangles = {static_cast<uint32_t>(out.base.size()), emissiveTriangleCount};

		// Revision: bump only when the layout actually changed, so a static scene keeps its history.
		const bool layoutChanged = cachedRevision == 0u || out.directional.count != 0u;
		out.layoutRevision = cachedRevision + (layoutChanged ? 1u : 0u);
		return out;
	}

	bool introLightLayoutMatches(const IntroLightBuffers& a, const IntroLightBuffers& b)
	{
		if (a.base.size() != b.base.size() || a.directional.count != b.directional.count
		    || a.localAnalytic.count != b.localAnalytic.count
		    || a.emissiveTriangles.count != b.emissiveTriangles.count)
		{
			return false;
		}
		for (size_t i = 0; i < a.base.size(); ++i)
		{
			if (!sameLight(a.base[i], b.base[i]))
			{
				return false;
			}
		}
		return true;
	}
} // namespace demo
