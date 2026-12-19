#pragma once

#include "../rhi/RHIFactory.h"
#include "../render/RendererSettings.h"
#include "../render/RenderTelemetry.h"
#include <imgui.h>

namespace demo::app
{
  inline void drawRendererDebugPanel(const RendererSupport& support, const RenderTelemetry& telemetry)
  {
    ImGui::Text("Renderer: %s (%s)", rendererName(support.type), rhi::toString(support.backend));
    if(!ImGui::TreeNode("Renderer capabilities"))
      return;
    if(support.diagnostic && *support.diagnostic)
      ImGui::TextWrapped("%s", support.diagnostic);
    ImGui::Text("Temporal upscaling: %s", support.temporalUpscaling ? "available" : "unavailable");
    if(support.type == RendererType::hmobile || support.type == RendererType::legacyGpuDriven)
    {
      ImGui::Text("Compute ray query: %s", support.apiRayQuery ? "reported" : "unavailable");
      ImGui::Text("RTGI %d   Reflections %d   RTAO %d", support.rtgi, support.reflections, support.rayTracedAO);
      ImGui::Text("Direct lighting %d   Reference %d", support.directLighting, support.reference);
    }
    const auto& sample = telemetry.identity;
    if(sample.submission.isValid())
    {
      ImGui::Text("GPU pass sum %.3f ms (%zu/%zu available)",
                  telemetry.gpuPassSumMs, telemetry.availablePasses, telemetry.passCount);
      ImGui::Text("Profile frame %llu   slot %u   submission %llu",
                  static_cast<unsigned long long>(sample.frameNumber), sample.slot,
                  static_cast<unsigned long long>(sample.submission.value));
    }
    else
      ImGui::TextUnformatted("Awaiting submitted profile sample");
    ImGui::TreePop();
  }

  inline void drawOverlaySettings(const RendererSupport& support, DebugPassOptions& options)
  {
    const bool legacy = support.type == RendererType::legacyGpuDriven;
    ImGui::Text("Debug Overlay");
    ImGui::Checkbox("Enable Debug Pass", &options.enabled);
    if(ImGui::TreeNode("Scene Overlays"))
    {
      ImGui::Checkbox("Scene Bounds", &options.showSceneBounds);
      ImGui::Checkbox("View Frustum", &options.showViewFrustum);
      ImGui::Checkbox("Viewport Axis", &options.showViewportAxis);
      ImGui::TreePop();
    }
    if(legacy && ImGui::TreeNode("Light Overlays"))
    {
      ImGui::Checkbox("Shadow Frustum", &options.showShadowFrustum);
      ImGui::Checkbox("Light Travel Direction", &options.showLightDirection);
      ImGui::Checkbox("glTF Local Lights", &options.enablePointLights);
      ImGui::Checkbox("128 Test Point Lights (Stress)", &options.enableTestPointLights);
      if(options.enableTestPointLights)
      {
        ImGui::SameLine();
        ImGui::Checkbox("Freeze", &options.freezeTestPointLights);
      }
      ImGui::Checkbox("Local Light Overlay", &options.showPointLights);
      ImGui::Checkbox("Coarse Cull Heatmap", &options.showLightCoarseCullingHeatmap);
      ImGui::Checkbox("Clustered Lighting", &options.enableClusteredLighting);
      ImGui::Checkbox("Cluster Heatmap", &options.showClusteredLightingHeatmap);
      ImGui::Checkbox("Cluster Overflow", &options.showClusteredLightingOverflow);
      ImGui::Checkbox("Ambient Occlusion", &options.enableAO);
      if(options.enableAO)
      {
        ImGui::SliderFloat("AO Radius", &options.aoRadius, 2.0f, 32.0f, "%.1f");
        ImGui::SliderFloat("AO Intensity", &options.aoIntensity, 0.0f, 2.0f, "%.2f");
      }
      ImGui::Checkbox("SSR", &options.enableSSR);
      if(options.enableSSR)
      {
        ImGui::SliderInt("SSR Max Steps", &options.ssrMaxSteps, 8, 64);
        ImGui::SliderFloat("SSR Thickness", &options.ssrThickness, 0.005f, 0.12f, "%.3f");
      }
      ImGui::Checkbox("Shadow Atlas", &options.enableShadowAtlas);
      ImGui::TreePop();
    }
    if(ImGui::TreeNode("Culling Overlays"))
    {
      ImGui::Checkbox("GPU Culling Overlay", &options.showGPUCullingOverlay);
      ImGui::Checkbox("Cull Distance", &options.showCullDistance);
      if(options.showCullDistance)
      {
        ImGui::SliderFloat("Cull Radius", &options.cullDistance, 1.0f, 80.0f);
      }
      ImGui::TreePop();
    }
  }

  inline void drawPostSettings(const RendererSupport& support, DebugPassOptions& options)
  {
    ImGui::Text("Post Process");
    ImGui::Checkbox("Post Effects", &options.enablePostProcessing);
    ImGui::SliderFloat("AgX Highlight Compression",
                       &options.agxHighlightCompression, 0.0f, 0.4f, "%.2f");
    ImGui::SliderFloat("AgX Shadow Compression",
                       &options.agxShadowCompression, 0.0f, 0.8f, "%.2f");
    if(options.enablePostProcessing && ImGui::TreeNode("Exposure"))
    {
      ImGui::Checkbox("Adaptive", &options.enableAdaptiveExposure);
      ImGui::SliderFloat("Fixed", &options.postExposure, 0.1f, 4.0f, "%.2f");
      if(options.enableAdaptiveExposure)
      {
        ImGui::SliderFloat("Target Luma", &options.exposureTargetLuminance, 0.03f, 0.8f, "%.2f");
        ImGui::SliderFloat("Auto Min", &options.minAutoExposure, 0.05f, 2.0f, "%.2f");
        ImGui::SliderFloat("Auto Max", &options.maxAutoExposure, 1.0f, 8.0f, "%.2f");
      }
      ImGui::TreePop();
    }
    if(options.enablePostProcessing && ImGui::TreeNode("Temporal"))
    {
      ImGui::Checkbox("TAA", &options.enableTAA);
      ImGui::Checkbox("Show Velocity", &options.showVelocity);
      if(options.enableTAA)
      {
        ImGui::SliderFloat("Jitter Scale", &options.taaJitterScale, 0.0f, 2.0f, "%.2f");
        ImGui::SliderFloat("Blend Weight", &options.taaBlendWeight, 0.0f, 0.98f, "%.2f");
        ImGui::Checkbox("Filter Input (Lanczos)", &options.taaFilterInput);
        ImGui::Checkbox("Variance Clip Box", &options.taaVarianceClip);
        ImGui::Checkbox("Prevent Flicker (Lottes)", &options.taaPreventFlicker);
        ImGui::Checkbox("Catmull-Rom History", &options.taaCatmullRom);
      }
      ImGui::SliderFloat("Render Scale", &options.renderScale, 0.5f, 1.0f, "%.2f");
      const char* upscaleModes[] = {"Off", "TAA", "Spatial", "MetalFX"};
      if(ImGui::Combo("Upscaling Mode", &options.upscalingMode, upscaleModes, support.temporalUpscaling ? 4 : 3))
      {
        options.enableTAA = (options.upscalingMode == 1);
      }
      if(support.temporalUpscaling && options.upscalingMode == 3)
        ImGui::Checkbox("Request MetalFX frame generation (F1)", &options.frameGeneration);
      ImGui::TextDisabled("Hotkeys: F2 mode | F3/F4 scale | F5/F6 bloom int | F7/F8 bloom thresh | F11 fullscreen");
      ImGui::TreePop();
    }
    if(options.enablePostProcessing && ImGui::TreeNode("Bloom"))
    {
      ImGui::Checkbox("Enable", &options.enableBloom);
      if(options.enableBloom)
      {
        ImGui::SliderFloat("Intensity", &options.bloomIntensity, 0.0f, 2.0f, "%.2f");
        ImGui::SliderFloat("Threshold", &options.bloomThreshold, 0.0f, 8.0f, "%.2f");
      }
      ImGui::TreePop();
    }
    if(options.enablePostProcessing && ImGui::TreeNode("Color Grading"))
    {
      ImGui::Checkbox("Enable", &options.enableColorGrading);
      if(options.enableColorGrading)
      {
        ImGui::SliderFloat("Saturation", &options.colorSaturation, 0.0f, 2.0f, "%.2f");
        ImGui::SliderFloat("Contrast", &options.colorContrast, 0.5f, 2.0f, "%.2f");
        ImGui::SliderFloat("Gamma", &options.colorGamma, 0.5f, 2.5f, "%.2f");
        ImGui::SliderFloat("LUT Strength", &options.colorLutStrength, 0.0f, 1.0f, "%.2f");
        ImGui::SliderFloat("Vignette", &options.vignetteIntensity, 0.0f, 1.0f, "%.2f");
      }
      ImGui::TreePop();
    }
    if(options.enablePostProcessing && ImGui::TreeNode("Lens"))
    {
      ImGui::Checkbox("Enable", &options.enableLensEffects);
      if(options.enableLensEffects)
      {
        ImGui::SliderFloat("Dirt", &options.lensDirtIntensity, 0.0f, 1.0f, "%.2f");
      }
      ImGui::TreePop();
    }
    if(options.maxAutoExposure < options.minAutoExposure)
    {
      options.maxAutoExposure = options.minAutoExposure;
    }
  }

  inline void drawCullingPanel(DebugPassOptions& options, const shaderio::GPUCullStats& gpuCullStats, bool statsValid)
  {
    ImGui::Text("GPU Culling");
    const uint32_t totalCullEvaluated = gpuCullStats.totalCount > 0 ? gpuCullStats.totalCount : 1u;
    if(ImGui::TreeNode("Controls"))
    {
      ImGui::Checkbox("Frustum Culling", &options.enableGPUFrustumCulling);
      ImGui::Checkbox("Hi-Z Occlusion Culling", &options.enableGPUOcclusionCulling);
      ImGui::Checkbox("Meshlet Hi-Z Occlusion", &options.enableGPUMeshletOcclusionCulling);
      ImGui::Checkbox("Meshlet Cone Culling", &options.enableGPUMeshletConeCulling);
      ImGui::TreePop();
    }
    if(ImGui::TreeNode("Stats"))
    {
      if(!statsValid)
      {
        ImGui::TextColored(ImVec4(1.0f, 0.7f, 0.2f, 1.0f), "No data yet (staging readback pending)");
      }
      else
      {
        ImGui::Text("Visible: %u", gpuCullStats.visibleCount);
        ImGui::Text("Opaque Visible: %u / %u", gpuCullStats.opaqueVisibleCount, gpuCullStats.opaqueCount);
        ImGui::Text("Transparent Visible: %u / %u", gpuCullStats.transparentVisibleCount, gpuCullStats.transparentCount);
        ImGui::Text("Frustum Culled: %u", gpuCullStats.frustumCulledCount);
        ImGui::Text("Occlusion Culled: %u", gpuCullStats.occlusionCulledCount);
        ImGui::Text("Hi-Z Candidates: %u", gpuCullStats.hizCandidateCount);
        ImGui::Text("Hi-Z Tested: %u", gpuCullStats.hizTestedCount);
        ImGui::Text("Hi-Z Skipped Large: %u", gpuCullStats.hizRejectedLargeCount);
        ImGui::Text("Hi-Z Skipped Near: %u", gpuCullStats.hizRejectedNearCount);
        ImGui::Text("Hi-Z Skipped Offscreen: %u", gpuCullStats.hizRejectedOffscreenCount);
        ImGui::Text("Meshlet Cone Culled: %u", gpuCullStats.meshletConeCulledCount);
        ImGui::Text("Total: %u", gpuCullStats.totalCount);
        ImGui::Text("Visible Ratio: %.1f%%",
                    100.0f * static_cast<float>(gpuCullStats.visibleCount)
                        / static_cast<float>(totalCullEvaluated));
      }
      ImGui::TreePop();
    }
  }
}
