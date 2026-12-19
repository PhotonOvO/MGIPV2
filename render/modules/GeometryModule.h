#pragma once

#include "../GPUMeshletBuffer.h"
#include "../MeshPool.h"
#include "../PassExecutor.h"
#include "../RenderTypes.h"
#include "../RendererPipelines.h"
#include "../passes/GPUDrivenCullingPass.h"
#include <memory>
#include <vector>

namespace demo
{
	struct GeometryModule
	{
		PipelineResources pipelines;
		MeshPool sceneMeshPool{};
		GPUMeshletBuffer meshletBuffer;
		std::vector<shaderio::Meshlet> meshletDataCpu;
		std::vector<uint32_t> meshletIndicesCpu;
		std::vector<shaderio::GPUCullObject> meshletCullObjectsCpu;
		uint64_t meshletSourceGeneration{0};
		bool enableExperimentalMeshletPath{false};
		bool meshletUploadDirty{false};
		bool meshletMetadataFullRewriteDirty{false};
		std::unique_ptr<GPUDrivenCullingPass> gpuCullingPass;

		void scheduleCulling(PassExecutor& graph) const
		{
			graph.addPass(*gpuCullingPass);
		}

		bool uploadPendingMeshlets()
		{
			if (!enableExperimentalMeshletPath || !meshletUploadDirty)
			{
				return false;
			}

			const GPUMeshletBuffer::MetadataUploadMode metadataUploadMode =
				meshletMetadataFullRewriteDirty
					? GPUMeshletBuffer::MetadataUploadMode::forceFullRewrite
					: GPUMeshletBuffer::MetadataUploadMode::incremental;
			meshletBuffer.uploadMeshlets(
				meshletDataCpu, meshletIndicesCpu, meshletCullObjectsCpu, metadataUploadMode);
			meshletUploadDirty = false;
			meshletMetadataFullRewriteDirty = false;
			return true;
		}

		void buildCulling(rhi::Device& device, rhi::ArgumentLayoutHandle layout)
		{
			buildVisibilityPipeline(device, layout, pipelines);
		}

		void releasePasses()
		{
			gpuCullingPass.reset();
		}
	};
}
