#include "GPUDrivenImguiPass.h"

#include "../ImGuiRhiRenderer.h"
#include "../ImguiAxis.h"
#include "../Presentation.h"
#include "../../third_party/LegitProfiler/ImGuiProfilerRenderer.h"

#include <imgui.h>

#include <algorithm>
#include <array>
#include <utility>
#include <vector>

namespace demo
{
	namespace
	{
		void drawGPUCullingOverlay(const shaderio::GPUCullStats& stats)
		{
			ImGui::Text("Visible %u / %u", stats.visibleCount, stats.totalCount);
			ImGui::Text("Opaque %u / %u", stats.opaqueVisibleCount, stats.opaqueCount);
			ImGui::Text("Transparent %u / %u",
			            stats.transparentVisibleCount,
			            stats.transparentCount);
			ImGui::Text("Frustum Culled %u", stats.frustumCulledCount);
			ImGui::Text("Occlusion Culled %u", stats.occlusionCulledCount);
			ImGui::Text("Hi-Z Tested %u / %u",
			            stats.hizTestedCount,
			            stats.hizCandidateCount);
			ImGui::Text("Meshlet Cone Culled %u", stats.meshletConeCulledCount);

			ImGui::SeparatorText("Legend");
			const struct LegendEntry
			{
				const char* label;
				ImU32 color;
			} legends[] = {
				{"Visible Opaque", IM_COL32(92, 220, 120, 210)},
				{"Visible Transparent", IM_COL32(92, 210, 255, 210)},
				{"Frustum Culled", IM_COL32(255, 92, 92, 210)},
				{"Occlusion Culled", IM_COL32(255, 176, 92, 210)},
				{"Cone Culled", IM_COL32(184, 122, 255, 210)},
			};

			for (const LegendEntry& entry : legends)
			{
				ImGui::ColorButton(entry.label,
				                   ImGui::ColorConvertU32ToFloat4(entry.color),
				                   ImGuiColorEditFlags_NoTooltip | ImGuiColorEditFlags_NoDragDrop,
				                   ImVec2(12.0f, 12.0f));
				ImGui::SameLine();
				ImGui::TextUnformatted(entry.label);
			}
		}

		void drawPassGpuProfileOverlay(const RenderParams& params, const RuntimeProfileSnapshot& profile)
		{
			if (profile.passNames.empty())
			{
				ImGui::TextUnformatted("Waiting for runtime profiler data...");
				return;
			}

			const auto& id = profile.identity;
			if (!id.submission.isValid())
			{
				ImGui::TextUnformatted("Waiting for a submitted profile...");
				return;
			}
			ImGui::Text("Frame %llu  Slot %u  Execution %llu  Queue %u/%u  Submission %llu",
				static_cast<unsigned long long>(id.frameNumber), id.slot,
				static_cast<unsigned long long>(id.executionSerial),
				id.submission.queue.index, id.submission.queue.generation,
				static_cast<unsigned long long>(id.submission.value));
			ImGui::TextDisabled("Pass durations include dependency barriers. GPU timestamps add recording overhead.");
			static ImGuiUtils::ProfilerGraph cpuGraph(240);
			static ImGuiUtils::ProfilerGraph gpuGraph(240);
			static std::vector<legit::ProfilerTask> cpuTasks;
			static std::vector<legit::ProfilerTask> gpuTasks;
			static constexpr std::array<uint32_t, 8> kTaskColors = {
				legit::Colors::peterRiver,
				legit::Colors::emerald,
				legit::Colors::sunFlower,
				legit::Colors::carrot,
				legit::Colors::amethyst,
				legit::Colors::alizarin,
				legit::Colors::clouds,
				legit::Colors::turqoise,
			};

			auto buildTasks = [&](const std::vector<double>& durationsMs, std::vector<legit::ProfilerTask>& outTasks, bool gpu)
			{
				outTasks.clear();
				outTasks.reserve(std::min(profile.passNames.size(), durationsMs.size()));
				double cursorSeconds = 0.0;
				for (size_t i = 0; i < profile.passNames.size() && i < durationsMs.size(); ++i)
				{
					if (gpu && (i >= profile.gpuPassAvailable.size() || !profile.gpuPassAvailable[i])) continue;
					const double durationSeconds = std::max(0.0, durationsMs[i]) * 1e-3;
					if (durationSeconds <= 0.0)
					{
						continue;
					}

					legit::ProfilerTask task{};
					task.startTime = cursorSeconds;
					task.endTime = cursorSeconds + durationSeconds;
					task.name = profile.passNames[i];
					task.color = kTaskColors[i % kTaskColors.size()];
					outTasks.push_back(task);
					cursorSeconds = task.endTime;
				}
			};

			buildTasks(profile.cpuPassDurationsMs, cpuTasks, false);
			buildTasks(profile.gpuPassDurationsMs, gpuTasks, true);
			cpuGraph.LoadFrameData(cpuTasks.data(), cpuTasks.size());
			if (profile.gpuValid)
			{
				gpuGraph.LoadFrameData(gpuTasks.data(), gpuTasks.size());
			}
			else
			{
				gpuGraph.LoadFrameData(nullptr, 0);
			}

			const float maxFrameTime = std::max(1.0f / 30.0f, params.deltaTime * 1.5f);
			const float availableWidth = ImGui::GetContentRegionAvail().x;
			const int legendWidth = 220;
			const int graphWidth = std::max(120, static_cast<int>(availableWidth) - legendWidth);

			ImGui::TextUnformatted("CPU Pass Timeline");
			cpuGraph.useColoredLegendText = true;
			cpuGraph.RenderTimings(graphWidth, legendWidth, 120, 0, maxFrameTime);
			ImGui::Spacing();
			ImGui::TextUnformatted("GPU Pass Timeline");
			gpuGraph.useColoredLegendText = true;
			gpuGraph.RenderTimings(graphWidth, legendWidth, 120, 0, maxFrameTime);
		}

		void drawGPUInfoOverlay(const RenderParams& params, const GPUDrivenImguiPass::OverlayCallbacks& callbacks)
		{
			const ImGuiWindowFlags flags = ImGuiWindowFlags_AlwaysAutoResize;
			if (params.viewportImageRect.z > 1.0f && params.viewportImageRect.w > 1.0f)
			{
				ImGui::SetNextWindowPos(ImVec2(params.viewportImageRect.x + params.viewportImageRect.z - 360.0f,
				                               params.viewportImageRect.y + 12.0f),
				                        ImGuiCond_Always);
			}
			ImGui::SetNextWindowBgAlpha(0.78f);
			if (!ImGui::Begin("GPU Info", nullptr, flags))
			{
				ImGui::End();
				return;
			}

			if (params.debugOptions.showGPUCullingOverlay
				&& ImGui::CollapsingHeader("GPU Culling", ImGuiTreeNodeFlags_DefaultOpen))
			{
				const shaderio::GPUCullStats stats =
					callbacks.getGPUCullingStats ? callbacks.getGPUCullingStats() : shaderio::GPUCullStats{};
				drawGPUCullingOverlay(stats);
			}

			if (params.debugOptions.showPassGpuProfile
				&& ImGui::CollapsingHeader("GPU Pass Profile", ImGuiTreeNodeFlags_DefaultOpen))
			{
				const RuntimeProfileSnapshot profile =
					callbacks.getRuntimeProfileSnapshot ? callbacks.getRuntimeProfileSnapshot() : RuntimeProfileSnapshot{};
				drawPassGpuProfileOverlay(params, profile);
			}

			ImGui::End();
		}
	} // namespace

	void ImGuiRhiRenderer::prepareUi(const RenderParams& params, const OverlayCallbacks& callbacks) const
	{
		if (params.debugOptions.showViewportAxis && params.cameraUniforms != nullptr)
		{
			ui::DrawAxisInRect(params.viewportImageRect, params.cameraUniforms->view);
		}

		if (params.debugOptions.showGPUCullingOverlay || params.debugOptions.showPassGpuProfile)
		{
			drawGPUInfoOverlay(params, callbacks);
		}

		if (params.recordUi)
		{
			params.recordUi();
		}
	}

}
