#pragma once

#include "RenderTypes.h"
#include <cmath>
#include <cstddef>

namespace demo
{
    // Owned scalar summary. Durations are sums of available passes, not wall time.
    struct RenderTelemetry
    {
        PassProfileIdentity identity{};
        double gpuPassSumMs{};
        std::size_t availablePasses{};
        std::size_t passCount{};

        [[nodiscard]] static bool available(const RuntimeProfileSnapshot& profile, std::size_t i)
        {
            return profile.gpuValid && profile.identity.submission.isValid()
                && i < profile.passNames.size() && i < profile.gpuPassAvailable.size()
                && profile.gpuPassAvailable[i] && i < profile.gpuPassDurationsMs.size()
                && std::isfinite(profile.gpuPassDurationsMs[i]) && profile.gpuPassDurationsMs[i] >= 0.0;
        }

        [[nodiscard]] static RenderTelemetry from(const RuntimeProfileSnapshot& profile)
        {
            RenderTelemetry result;
            result.passCount = profile.passNames.size();
            for (std::size_t i = 0; i < result.passCount; ++i)
            {
                if (!available(profile, i)) continue;
                ++result.availablePasses;
                result.gpuPassSumMs += profile.gpuPassDurationsMs[i];
            }
            if (result.availablePasses) result.identity = profile.identity;
            return result;
        }
    };
}
