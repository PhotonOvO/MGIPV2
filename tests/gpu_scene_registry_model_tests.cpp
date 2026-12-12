#include "render/GPUSceneRegistry.h"

#include <cstdio>
#include <stdexcept>

using namespace demo;

namespace
{
	void check(bool ok, const char* message)
	{
		if (!ok) throw std::runtime_error(message);
	}

	void runModel()
	{
		GPUSceneRegistry scene;
		GPUSceneRegistrationDesc desc{};
		desc.meshHandle = {7, 1};
		desc.materialIndex = 3;
		desc.indexCount = 6;
		const auto a = scene.registerObject(desc);
		const auto b = scene.registerObject(desc);
		desc.meshHandle.generation++;
		desc.materialIndex = UINT32_MAX;
		const auto c = scene.registerObject(desc);
		const GPUSceneObjectHandle d{25, 8};
		check(scene.registerObjectAt(d, desc), "private registration");
		check(!scene.registerObjectAt(d, desc), "duplicate registration");
		auto totals = scene.logicalTotals();
		check(totals.instances == 4 && totals.meshes == 2 && totals.materials == 1 &&
		      totals.triangles == 8, "shared geometry, generation and default material");
		constexpr uint64_t stride = sizeof(shaderio::GPUSceneObject) + sizeof(shaderio::GPUCullObject);
		check(scene.stagingBytes(scene.plannedRanges(0)) == 4 * stride, "initial payload");
		// CPU model only. Simulate a successful submission at each commit boundary.
		scene.commitUpdates();
		check(scene.applyDelta({.handle = a, .materialIndex = 3}), "unchanged delta");
		check(!scene.isDirty() && scene.plannedRanges(4).empty(), "static scene uploads nothing");
		scene.prepareUpdates(4);
		glm::mat4 transform{1.0f};
		transform[3].x = 12.0f;
		check(scene.applyDelta({a, transform, {12, 0, 0, 1}, false, 5, 2}), "runtime delta");
		check(scene.updateVisibility(a, false) && scene.updateMaterialBinding(a, 5, 2), "repeat updates");
		check(scene.getOverlayObjects()[0].indexCount == 0 && scene.logicalTotals().materials == 2,
		      "hidden instance retains material");
		check(scene.updateTransform(c, transform, {12, 0, 0, 1}), "animated transform");
		auto ranges = scene.plannedRanges(4);
		check(ranges.size() == 2 && ranges[0].startIndex == 0 && ranges[1].startIndex == 2 &&
		      scene.stagingBytes(ranges) == 2 * stride, "disjoint dirty slices");
		check(scene.stagingBytes(scene.plannedRanges(4)) == 2 * stride, "abandoned plan retry");
		check(scene.updateVisibility(b, false), "bridge gap");
		ranges = scene.plannedRanges(4);
		check(ranges.size() == 1 && ranges[0].count == 3, "adjacent ranges merged");
		scene.commitUpdates();
		check(scene.updateVisibility(d, false), "dirty tail");
		const auto removal = scene.removeObject(b);
		check(removal.hasDenseRemap() && removal.movedObject == d && removal.movedToDenseIndex == 1,
		      "swap removal");
		ranges = scene.plannedRanges(4);
		check(ranges.size() == 1 && ranges[0].startIndex == 1 && scene.stagingBytes(ranges) == stride,
		      "dirty tail remapped once");
		check(!scene.applyDelta({.handle = b}), "stale delta");
		scene.commitUpdates();
		const auto replacement = scene.registerObject(desc);
		check(replacement.index == b.index && replacement.generation != b.generation, "generation reuse");
		check(scene.stagingBytes(scene.plannedRanges(3)) == 4 * stride, "growth forces full copy");
		check(scene.stagingBytes(scene.plannedRanges(4)) == stride, "physical capacity fits");
		check(scene.removeObject(replacement).removed && !scene.isDirty(), "removed dirty tail");
		totals = scene.logicalTotals();
		check(totals.instances == 3 && totals.materials == 1 && totals.triangles == 6, "post-delete totals");
		scene.clear();
		check(scene.logicalTotals().instances == 0 && !scene.isLiveObject(d), "clear invalidates handles");
		std::printf("PASS registry model: stride=%llu full=%llu disjoint=%llu swap=%llu\n",
		            static_cast<unsigned long long>(stride), static_cast<unsigned long long>(4 * stride),
		            static_cast<unsigned long long>(2 * stride), static_cast<unsigned long long>(stride));
	}
}

int main()
{
	try { runModel(); }
	catch (const std::exception& error)
	{
		std::fprintf(stderr, "FAIL registry model: %s\n", error.what());
		return 1;
	}
	return 0;
}
