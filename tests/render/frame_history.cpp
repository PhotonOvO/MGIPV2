#include "render/FrameHistory.h"

int main()
{
	demo::FrameHistory history;
	auto& state = history.frame;
	state.taaHistoryValid = true;
	state.reference.accumulatedSamples = 16;
	{
		demo::FrameHistory::Attempt abandoned(history);
		state.taaHistoryWrittenThisFrame = true;
		state.previousCameraValid = true;
		state.reference.accumulatedSamples += 16;
		history.recordedDenoise.diffuse = true;
	}
	if (!state.taaHistoryValid || state.previousCameraValid || state.taaHistoryWrittenThisFrame
		|| state.reference.accumulatedSamples != 16 || history.recordedDenoise.diffuse) return 1;

	{
		demo::FrameHistory::Attempt written(history);
		state.taaHistoryWrittenThisFrame = true;
		written.submitted(true);
	}
	if (state.taaHistoryWriteIndex != 1 || !state.taaHistoryValid) return 2;
	{
		demo::FrameHistory::Attempt skipped(history);
		skipped.submitted(true);
	}
	if (state.taaHistoryWriteIndex != 1 || state.taaHistoryValid) return 3;

	auto& image = history.sceneColorHistoryStates[0];
	image.track({7u, 1u});
	image.state = demo::rhi::ResourceState::ShaderRead;
	history.invalidateContent();
	if (image.state != demo::rhi::ResourceState::ShaderRead || state.taaHistoryWriteIndex != 1) return 4;
	image.track({7u, 2u});
	if (image.state != demo::rhi::ResourceState::General) return 5;

	{
		demo::FrameHistory::Attempt upscale(history);
		state.metalFxWritten = true;
		state.taaHistoryWrittenThisFrame = true;
		upscale.submitted(false);
	}
	if (!state.metalFxHistoryValid || state.taaHistoryValid) return 6;
	state.denoise.diffuse = true;
	history.resetTAA();
	if (!state.metalFxHistoryValid || !state.denoise.diffuse) return 9;
	history.resetMetalFx();
	if (state.metalFxHistoryValid || !state.denoise.diffuse) return 10;
	state.taaHistoryValid = true;
	history.resetDenoise();
	if (!state.taaHistoryValid || state.denoise.diffuse) return 11;
	history.resetImages();
	if (state.metalFxHistoryValid || state.previousCameraValid || state.taaHistoryWriteIndex) return 7;
	history.shutdown();
	if (!image.texture.isNull() || image.state != demo::rhi::ResourceState::General) return 8;
	return 0;
}
