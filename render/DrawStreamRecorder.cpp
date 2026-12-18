#include "DrawStreamRecorder.h"
#include <stdexcept>

namespace demo
{
	bool DrawStreamRecorder::record(const DrawStream& stream, rhi::RenderEncoder& encoder, Resolver& resolver) const
	{
		DrawStreamDecoder decoder;
		bool resolverValid = true;
		const bool streamValid = decoder.forEachDecodedDraw(
			stream, [&encoder, &resolver, &resolverValid](const DrawStreamDecoder::DecodedDraw& draw)
			{
				if (!resolverValid)
				{
					return;
				}
				if (!resolver.bindState(encoder, draw.state))
				{
					resolverValid = false;
					return;
				}
				if (draw.isIndexed)
				{
					resolverValid = resolver.drawIndexed(encoder, draw);
				}
				else
				{
					resolverValid = resolver.draw(encoder, draw);
				}
			});
		return streamValid && resolverValid;
	}

	void DrawStreamRecorder::recordIndexedIndirectCount(rhi::RenderEncoder& encoder,
	                                                    const rhi::DrawIndirectCountDesc& desc)
	{
		if (desc.maxDrawCount == 0) return;
		if (desc.argsBuffer.isNull() || (desc.argsOffset & 3u) || desc.countBuffer.isNull() || (desc.countBufferOffset & 3u)
		    || (desc.stride != 0 && (desc.stride < 20 || (desc.stride & 3u))))
			throw std::invalid_argument("Invalid indexed indirect buffer, alignment or stride");
		encoder.drawIndexedIndirectCount(desc);
	}

	void DrawStreamRecorder::recordIndexedIndirect(rhi::RenderEncoder& encoder, const IndexedIndirectRecordDesc& desc)
	{
		if (desc.drawCount == 0) return;
		if (desc.argsBuffer.isNull() || (desc.offset & 3u)
		    || (desc.stride != 0 && (desc.stride < 20 || (desc.stride & 3u))))
			throw std::invalid_argument("Invalid indexed indirect buffer, alignment or stride");
		encoder.drawIndexedIndirect(desc);
	}
} // namespace demo
