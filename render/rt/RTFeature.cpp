#include "RTFeature.h"

namespace demo
{
	const char* rtFeatureName(RTFeatureId id)
	{
		switch (id)
		{
		case RTFeatureId::GlobalIllumination: return "global-illumination";
		case RTFeatureId::DirectLight: return "direct-light";
		case RTFeatureId::AmbientOcclusion: return "ambient-occlusion";
		case RTFeatureId::Reflection: return "reflection";
		case RTFeatureId::Count: break;
		}
		return "unknown";
	}

	const char* rtEarlyOutName(RTEarlyOut reason)
	{
		switch (reason)
		{
		case RTEarlyOut::None: return "none";
		case RTEarlyOut::Disabled: return "disabled";
		case RTEarlyOut::Unsupported: return "unsupported";
		case RTEarlyOut::NoTraceableSurfaces: return "no-traceable-surfaces";
		case RTEarlyOut::MissingInput: return "missing-input";
		}
		return "unknown";
	}
} // namespace demo
