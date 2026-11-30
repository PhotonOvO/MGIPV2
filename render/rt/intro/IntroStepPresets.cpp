#include "IntroStepPresets.h"

namespace demo
{
	const IntroStepPreset& introPreset(uint8_t step)
	{
		if (step >= kIntroStepCount)
		{
			return kIntroStepPresets[kIntroCustomStep];
		}
		return kIntroStepPresets[step];
	}

	const char* introDirectLightingModeName(IntroDirectLightingMode mode)
	{
		switch (mode)
		{
		case IntroDirectLightingMode::RasterUnshadowed: return "raster-unshadowed";
		case IntroDirectLightingMode::StochasticMC: return "stochastic-mc";
		case IntroDirectLightingMode::StreamingRIS: return "streaming-ris";
		case IntroDirectLightingMode::ReSTIRDI: return "restir-di";
		}
		return "unknown";
	}

	const char* introModeName(IntroMode mode)
	{
		return mode == IntroMode::Reference ? "reference" : "realtime";
	}
} // namespace demo
