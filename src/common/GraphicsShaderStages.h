#pragma once

#include <cstdint>

namespace migoto {

enum class GraphicsShaderStage : unsigned { Vertex, Hull, Domain, Geometry, Pixel };

// Keep each hash live until its turn. A DX11 pre-command can affect later bindings.
template<class Visit>
inline void VisitDrawShaderHashes(const uint64_t &vertex, const uint64_t &hull,
	const uint64_t &domain, const uint64_t &geometry, const uint64_t &pixel, Visit &&visit)
{
	visit(GraphicsShaderStage::Vertex, vertex);
	if (hull)
		visit(GraphicsShaderStage::Hull, hull);
	if (domain)
		visit(GraphicsShaderStage::Domain, domain);
	if (geometry)
		visit(GraphicsShaderStage::Geometry, geometry);
	visit(GraphicsShaderStage::Pixel, pixel);
}

}
