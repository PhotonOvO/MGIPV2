#include "render/PassExecutor.h"
#include "render/modules/WorldDebugDraw.h"
#include "render/RenderScope.h"

#include "render/DrawStreamDecoder.h"
#include "render/DrawStreamWriter.h"

#include <array>
#include <stdexcept>

namespace
{
	using namespace demo;

	struct Recording final : rhi::CommandBuffer
	{
		unsigned events{}, depth{}, barriers{}, transitions{};
		rhi::StageFlags src{}, dst{};
		rhi::HazardFlags mask{};
		rhi::TextureBarrier last{};
		void begin(rhi::CommandAllocator&) override {}
		void end() override {}
		rhi::CommandBufferState state() const noexcept override { return rhi::CommandBufferState::recording; }
		rhi::RenderEncoder* beginRenderPass(const rhi::RenderPassDesc&) override { return nullptr; }
		rhi::ComputeEncoder* beginComputePass() override { return nullptr; }
		void endEncoding() override {}
		void barrier(rhi::StageFlags producer, rhi::StageFlags consumer, rhi::HazardFlags hazards) override
		{
			++barriers;
			src = producer;
			dst = consumer;
			mask = hazards;
		}
		void resourceBarrier(std::span<const rhi::TextureBarrier> textures,
		                     std::span<const rhi::BufferBarrier>, std::span<const rhi::AliasingBarrier>) override
		{
			for (const auto& texture : textures) { last = texture; ++transitions; }
		}
		void clearColorTexture(rhi::TextureHandle, const rhi::TextureSubresourceRange&,
		                       const rhi::ClearColorValue&) override {}
		void beginEvent(const char*) override { ++events; ++depth; }
		void endEvent() override { --depth; }
		void resetQueryPool(rhi::QueryPoolHandle, uint32_t, uint32_t) override {}
		void writeTimestamp(rhi::QueryPoolHandle, uint32_t, bool) override {}
	};

	struct TimingHooks final : PassExecutor::ExecutionHooks
	{
		mutable unsigned starts{}, stops{};
		void beforePass(const PassContext& context, const PassNode&, uint32_t index) const override
		{
			if (context.passIndex == index && static_cast<Recording*>(context.commandBuffer)->depth == 1) ++starts;
		}
		void afterPass(const PassContext& context, const PassNode&, uint32_t index) const override
		{
			if (context.passIndex == index && static_cast<Recording*>(context.commandBuffer)->depth == 1) ++stops;
		}
	};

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

	std::array<DebugDrawCommand, 3> debug{};
	debug[0].depth = DebugDrawDepth::alwaysVisible;
	debug[1].primitive = DebugDrawPrimitive::triangle;
	debug[2].width = -1.f;
	std::vector<WorldDebugInstance> instances(1);
	if (appendWorldDebugDraw(debug, instances) != 2 || instances.size() != 3 ||
	    instances[1].thirdMode.w != 3.f || instances[2].thirdMode.w != 2.f) return 77;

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

	Recording commands;
	context.commandBuffer = &commands;
	PassExecutor images;
	const auto output = images.importTexture({.rhiTexture = {20, 1}, .baseMipLevel = 2, .levelCount = 1});
	const auto sampled = images.importTexture({.rhiTexture = {20, 1}, .baseMipLevel = 2, .levelCount = 1});
	Probe store(PassResourceDependency::texture(output, ResourceAccess::write, rhi::StageFlags::compute,
		rhi::HazardFlags::textureWrites, rhi::ResourceState::General).required());
	Probe load(PassResourceDependency::texture(sampled, ResourceAccess::read, rhi::StageFlags::fragmentShader,
		rhi::HazardFlags::textureWrites, rhi::ResourceState::ShaderRead).required());
	images.addPass(store);
	images.addPass(load);
	TimingHooks hooks;
	const auto sequence = images.execute(context, &hooks, queue);
	if (commands.transitions != 1 || commands.last.range.baseMipLevel != 2 || commands.last.range.levelCount != 1
		|| commands.last.before != rhi::ResourceState::General || commands.last.after != rhi::ResourceState::ShaderRead
		|| hooks.starts != 2 || hooks.stops != 2 || commands.depth != 0) return 74;
	images.commitSubmission(sequence, {queue, 17});
	const auto terminal = images.terminalTextureState(output);
	if (!terminal || !images.textureContentValid(sampled)) return 75;
	images.clear();
	const auto next = images.importTexture({.rhiTexture = {20, 1}, .initialState = *terminal,
		.baseMipLevel = 2, .levelCount = 1, .contentValid = true});
	load.dep.textureHandle = next;
	images.addPass(load);
	++context.frameNumber;
	images.execute(context, &hooks, queue);
	if (load.calls != 2 || commands.transitions != 1 || hooks.starts != 3 || hooks.stops != 3) return 76;
	images.abandonRecording();

	// Inspect emitted barriers on physical buffer aliases, including read-only pairs.
	for (auto from : {ResourceAccess::read, ResourceAccess::write, ResourceAccess::readWrite})
	for (auto to : {ResourceAccess::read, ResourceAccess::write, ResourceAccess::readWrite})
	{
		PassExecutor graph;
		const auto a = graph.importBuffer({.rhiBuffer = {12, 1}, .contentValid = true});
		const auto b = graph.importBuffer({.rhiBuffer = {12, 1}, .contentValid = true});
		Probe left(PassResourceDependency::buffer(a, from, rhi::StageFlags::compute,
			rhi::HazardFlags::bufferWrites).required());
		Probe right(PassResourceDependency::buffer(b, to, rhi::StageFlags::commandInput,
			rhi::HazardFlags::drawArguments).required());
		graph.addPass(left);
		graph.addPass(right);
		commands.barriers = 0;
		auto run = graph.execute(context, &hooks, queue);
		const bool hazard = from != ResourceAccess::read || to != ResourceAccess::read;
		if (commands.barriers != unsigned(hazard) || right.calls != 1) return 80;
		if (hazard && (commands.src != rhi::StageFlags::compute || commands.dst != rhi::StageFlags::commandInput ||
			commands.mask != (rhi::HazardFlags::bufferWrites | rhi::HazardFlags::drawArguments))) return 83;
		commands.barriers = 0;
		graph.commitSubmission(run, {queue, 20});
		left.enabled = false;
		++context.frameNumber;
		graph.execute(context, nullptr, queue);
		if (commands.barriers || right.calls != 2) return 81;
		graph.abandonRecording();
		graph.clear();
		const auto reused = graph.importBuffer({.rhiBuffer = {12, 2}});
		right.dep.bufferHandle = reused;
		graph.addPass(right);
		graph.execute(context);
		if (to != ResourceAccess::write && right.calls != 2) return 82;
		graph.abandonRecording();
	}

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
