#include "ReferenceConstants.h"

namespace demo
{
	namespace
	{
		bool finite3(const float v[3])
		{
			return std::isfinite(v[0]) && std::isfinite(v[1]) && std::isfinite(v[2]);
		}
	} // namespace

	bool introFillReferenceConstants(const IntroReferenceInputs& in,
	                                 const ReferenceAccumulatorState& state,
	                                 IntroReferenceConstants& out)
	{
		out = IntroReferenceConstants{};

		if (in.width == 0u || in.height == 0u || !(in.aspect > 0.0f)
		    || !(in.verticalFovRadians > 0.0f)
		    || !finite3(in.cameraPosition) || !finite3(in.cameraForward) || !finite3(in.cameraRight))
		{
			return false;
		}

		for (int i = 0; i < 3; ++i)
		{
			out.cameraPosition[i] = in.cameraPosition[i];
			out.cameraForward[i] = in.cameraForward[i];
			out.cameraRight[i] = in.cameraRight[i];
			out.sunDirection[i] = in.sunToLight[i];
			out.sunColor[i] = in.sunColor[i];
		}
		out.cameraPosition[3] = 0.0f;
		out.cameraForward[3] = std::tan(in.verticalFovRadians * 0.5f);
		out.cameraRight[3] = in.aspect;
		out.sunDirection[3] = in.sunIntensity;
		out.sunColor[3] = 0.0f;

		out.params0[0] = static_cast<float>(state.accumulatedSamples);
		out.params0[1] = static_cast<float>(state.maxBounces);
		out.params0[2] = static_cast<float>(state.maxDiffuseBounces);
		out.params0[3] = state.restartedThisFrame ? 1.0f : 0.0f;

		out.params1[0] = state.fireflyClampThreshold;
		out.params1[1] = 0.0f; // sun angular radius, filled by the caller when a cone is wanted
		out.params1[2] = static_cast<float>(in.lightCount);
		out.params1[3] = in.environmentIntensity;

		out.extentAndInv[0] = static_cast<float>(in.width);
		out.extentAndInv[1] = static_cast<float>(in.height);
		out.extentAndInv[2] = 1.0f / static_cast<float>(in.width);
		out.extentAndInv[3] = 1.0f / static_cast<float>(in.height);
		return true;
	}
} // namespace demo
