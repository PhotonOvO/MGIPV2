#pragma once

#include "../rt/AccelerationStructureManager.h"
#include "../scene/GPUGeometryMaterialDB.h"
#include "../RenderTypes.h"
#include <functional>
#include <span>

namespace demo
{
	struct RTSceneModule
	{
		AccelerationStructureManager asManager;
		GPUGeometryMaterialDB geometryMaterialDB;
		uint32_t rtgiInstanceCount{0u};

		using Draw = SceneUploadResult::SceneDrawRecord;
		using Upload = std::function<void(std::function<void(rhi::CommandBuffer&)>)>;
		using MeshLookup = std::function<const MeshRecord*(MeshHandle)>;
		using MaterialLookup = std::function<GPUGeometryMaterialDB::MaterialResolve(const Draw&, const MeshRecord&)>;

		bool rebuild(rhi::Device& device, const Upload& upload, std::span<const Draw> draws,
		             const MeshLookup& mesh, const MaterialLookup& material,
		             rhi::BufferHandle vertices, rhi::BufferHandle indices,
		             std::span<const rhi::TextureViewHandle> textures)
		{
			const bool built = asManager.rebuildScene(device, upload, draws, mesh, vertices, indices);
			const bool shaded = geometryMaterialDB.rebuild(device, upload, draws, mesh, material, vertices, indices, textures);
			rtgiInstanceCount = geometryMaterialDB.getInstanceCount();
			return built && shaded;
		}

		void shutdown(rhi::Device& device)
		{
			asManager.shutdown(device);
			geometryMaterialDB.shutdown(device);
			rtgiInstanceCount = 0;
		}
	};
}
