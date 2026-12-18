#include "render/PassExecutor.h"
#include "render/RenderScope.h"

#include "render/DrawStreamDecoder.h"
#include "render/DrawStreamWriter.h"

#include <array>
#include <stdexcept>

namespace
{
	using namespace demo;

	struct Probe final : PassNode
	{
		PassResourceDependency dep;
		bool enabled{true};
		bool writes{true};
		mutable unsigned calls{};
		explicit Probe(PassResourceDependency input) : dep(input) {}
		const char* getName() const override { return "probe"; }
		HandleSlice<PassResourceDependency> getDependencies() const override { return {&dep, 1}; }
		bool shouldRecord(const PassContext&) const override { return enabled; }
		void execute(const PassContext& context) const override
		{
			++calls;
			if (writes) context.produced();
			else context.skip();
		}
	};
}

int main()
{
	using namespace demo;
	using Outcome = PassExecutor::TerminalState::Outcome;
	static_assert(!rhi::IndirectExecution{}.supports(1, true));
	constexpr rhi::IndirectExecution indexed{rhi::IndexedIndirectLayout::indexed, false, false, 8};
	static_assert(indexed.stride() == 20 && indexed.supports(8, false));
	static_assert(!indexed.supports(9, false) && !indexed.supports(1, true));
	constexpr rhi::IndirectExecution prefixed{rhi::IndexedIndirectLayout::drawIndexThenIndexed, true, false, 8};
	static_assert(prefixed.stride() == 24 && prefixed.supports(8, true));

	DrawStreamWriter writer;
	writer.setDynamicOffset(256);
	writer.drawIndexed(3, 1, 2, -1, 0);
	writer.setDynamicOffset(512);
	writer.drawIndexed(6, 1, 5, -2, 0);
	auto entries = writer.entries();
	if (entries.back().payload.drawIndexed.dirtyMask != kDrawStreamDirtyDynamicOffset) return 70;
	std::vector<DrawStreamDecoder::DecodedDraw> decoded;
	if (!DrawStreamDecoder{}.decode(entries, decoded) || decoded.size() != 2 ||
	    decoded[1].vertexOffsetIndexed != -2 || decoded[1].state.dynamicOffset != 512) return 71;
	entries.back().payload.drawIndexed.dirtyMask = 0;
	if (DrawStreamDecoder{}.decode(entries, decoded)) return 72;
	entries.pop_back();
	if (DrawStreamDecoder{}.forEachDecodedDraw(entries, [](const auto&) {})) return 73;

	PassExecutor passes;
	const rhi::QueueIdentity queue{1, 1};
	const auto first = passes.importTexture({.rhiTexture = {8, 1}, .levelCount = 1});
	const auto alias = passes.importTexture({.rhiTexture = {8, 1}, .levelCount = 1});
	const auto other = passes.importTexture({.rhiTexture = {8, 1}, .baseMipLevel = 1, .levelCount = 1});
	Probe producer(PassResourceDependency::texture(first, ResourceAccess::write, rhi::StageFlags::compute, rhi::HazardFlags::textureWrites).required());
	Probe consumer(PassResourceDependency::texture(alias, ResourceAccess::read, rhi::StageFlags::compute, rhi::HazardFlags::textureWrites).required());
	Probe missing(PassResourceDependency::buffer({55, 8}, ResourceAccess::read, rhi::StageFlags::compute, rhi::HazardFlags::bufferWrites).required());
	passes.addPass(producer);
	passes.addPass(consumer);
	passes.addPass(missing);
	PassContext context{.frameIndex = 2, .frameNumber = 19};
	producer.enabled = false;
	passes.execute(context);
	if (passes.terminalState(producer).outcome != Outcome::skippedPredicate ||
		passes.terminalState(consumer).outcome != Outcome::skippedInvalidContent ||
		passes.terminalState(missing).outcome != Outcome::skippedMissingBindings || consumer.calls) return 1;
	passes.abandonRecording();

	producer.enabled = true;
	producer.writes = false;
	passes.execute(context);
	if (passes.terminalState(producer).outcome != Outcome::skippedRecording || consumer.calls) return 2;
	passes.abandonRecording();

	producer.writes = true;
	const auto serial = passes.execute(context, nullptr, queue);
	if (consumer.calls != 1 || !passes.textureContentValid(alias) || passes.textureContentValid(other)) return 3;
	try { passes.commitSubmission(serial, {{2, 1}, 4}); return 4; }
	catch (const std::logic_error&) {}
	try { passes.commitSubmission(serial - 1, {queue, 4}); return 5; }
	catch (const std::logic_error&) {}
	passes.commitSubmission(serial, {queue, 4});
	if (passes.execution().frameNumber != 19 || passes.execution().submission.value != 4) return 6;

	producer.dep.discardAfter = true;
	passes.execute(context);
	if (passes.textureContentValid(alias) || consumer.calls != 1) return 7;
	passes.abandonRecording();
	if (passes.terminalTextureState(first).has_value()) return 8;

	passes.clear();
	const auto replacement = passes.importTexture({.rhiTexture = {8, 2}, .levelCount = 2});
	if (replacement == first) return 9;
	(void)passes.importTexture({.rhiTexture = {8, 2}, .baseMipLevel = 1, .levelCount = 1});
	try { passes.execute(context); return 10; }
	catch (const std::invalid_argument&) {}
	if (passes.execution().status != PassExecutor::Status::abandoned) return 11;

	rhi::RenderTargetDesc color{};
	color.view.index = color.view.generation = 1;
	color.loadOp = rhi::LoadOp::load;
	color.storeOp = rhi::StoreOp::dontCare;
	const auto attachment = RenderScope::color(first, color);
	if (!attachment.requiresContent || !attachment.discardAfter) return 12;
	rhi::InputAttachmentDesc input{.view = color.view, .state = color.state};
	rhi::RenderPassDesc scope{.colorTargets = std::span{&color, 1},
		.inputAttachments = std::span{&input, 1}, .enableLocalRead = true};
	if (renderScopeSupport(scope, {}) != ScopeSupport::unsupportedLocalRead) return 13;
	rhi::CapabilityReport simulated{};
	simulated.tileLocalRead = true;
	if (renderScopeSupport(scope, simulated) != ScopeSupport::supported) return 14;
	input.view.index = 2;
	if (renderScopeSupport(scope, simulated) != ScopeSupport::invalidLocalRead) return 15;
	return 0;
}
