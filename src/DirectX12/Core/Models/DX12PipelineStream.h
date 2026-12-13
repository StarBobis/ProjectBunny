#pragma once

#include <d3d12.h>
#include <array>
#include <cstddef>
#include <cstring>
#include <vector>

namespace dx12stream {
template<class T> struct Field {
	D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type;
};
inline constexpr Field<ID3D12RootSignature *> Root{D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE};
inline constexpr Field<D3D12_SHADER_BYTECODE> VS{D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS};
inline constexpr Field<D3D12_SHADER_BYTECODE> PS{D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS};
inline constexpr Field<D3D12_SHADER_BYTECODE> DS{D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS};
inline constexpr Field<D3D12_SHADER_BYTECODE> HS{D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS};
inline constexpr Field<D3D12_SHADER_BYTECODE> GS{D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS};
inline constexpr Field<D3D12_SHADER_BYTECODE> CS{D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS};
inline constexpr Field<D3D12_STREAM_OUTPUT_DESC> Output{D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_STREAM_OUTPUT};
inline constexpr Field<D3D12_BLEND_DESC> Blend{D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND};
inline constexpr Field<UINT> Mask{D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK};
inline constexpr Field<D3D12_RASTERIZER_DESC> Raster{D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER};
inline constexpr Field<D3D12_DEPTH_STENCIL_DESC> Depth{D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL};
inline constexpr Field<D3D12_INPUT_LAYOUT_DESC> Input{D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT};
inline constexpr Field<D3D12_INDEX_BUFFER_STRIP_CUT_VALUE> Strip{D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_IB_STRIP_CUT_VALUE};
inline constexpr Field<D3D12_PRIMITIVE_TOPOLOGY_TYPE> Topology{D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY};
inline constexpr Field<D3D12_RT_FORMAT_ARRAY> Targets{D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS};
inline constexpr Field<DXGI_FORMAT> DepthFormat{D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT};
inline constexpr Field<DXGI_SAMPLE_DESC> Samples{D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC};
inline constexpr Field<UINT> Node{D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_NODE_MASK};
inline constexpr Field<D3D12_CACHED_PIPELINE_STATE> Cache{D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CACHED_PSO};
inline constexpr Field<D3D12_PIPELINE_STATE_FLAGS> Flags{D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_FLAGS};
inline constexpr Field<D3D12_DEPTH_STENCIL_DESC1> Depth1{D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1};
inline constexpr Field<D3D12_VIEW_INSTANCING_DESC> Views{D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VIEW_INSTANCING};
inline constexpr Field<D3D12_SHADER_BYTECODE> AS{D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS};
inline constexpr Field<D3D12_SHADER_BYTECODE> MS{D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS};
inline constexpr Field<D3D12_DEPTH_STENCIL_DESC2> Depth2{D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL2};
inline constexpr Field<D3D12_RASTERIZER_DESC1> Raster1{D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER1};
inline constexpr Field<D3D12_RASTERIZER_DESC2> Raster2{D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER2};

// Agility SDK 1.613+ D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SERIALIZED_ROOT_SIGNATURE (29).
struct SerializedRootBlobDesc {
	const void *pSerializedBlob = nullptr;
	SIZE_T SerializedBlobSizeInBytes = 0;
};
inline constexpr size_t SerializedRootSubobjectIndex = 29;
inline constexpr size_t MaxKnownSubobjectType = 30;
inline constexpr Field<SerializedRootBlobDesc> SerializedRoot{
	static_cast<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE>(SerializedRootSubobjectIndex)};

inline void ReadLegacyLineSettings(D3D12_LINE_RASTERIZATION_MODE mode, D3D12_RASTERIZER_DESC &desc)
{
	desc.MultisampleEnable = mode == D3D12_LINE_RASTERIZATION_MODE_QUADRILATERAL_WIDE ||
		mode == D3D12_LINE_RASTERIZATION_MODE_QUADRILATERAL_NARROW;
	desc.AntialiasedLineEnable = mode == D3D12_LINE_RASTERIZATION_MODE_ALPHA_ANTIALIASED;
}

inline D3D12_LINE_RASTERIZATION_MODE MergeLineMode(D3D12_LINE_RASTERIZATION_MODE source,
	const D3D12_RASTERIZER_DESC &desc, bool overrideMultisample)
{
	// NARROW has no D3D11 equivalent. AA alone cannot change a quadrilateral
	// line. Explicit multisample=true requests the legacy wide mode.
	if (source == D3D12_LINE_RASTERIZATION_MODE_QUADRILATERAL_NARROW && !overrideMultisample)
		return source;
	if (desc.MultisampleEnable)
		return D3D12_LINE_RASTERIZATION_MODE_QUADRILATERAL_WIDE;
	return desc.AntialiasedLineEnable ? D3D12_LINE_RASTERIZATION_MODE_ALPHA_ANTIALIASED : D3D12_LINE_RASTERIZATION_MODE_ALIASED;
}

void RecordModPipeline(ID3D12PipelineState *pipeline, const D3D12_PIPELINE_STATE_STREAM_DESC &desc);

struct Subobject {
	D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type{};
	size_t payload = 0;
	size_t next = 0;
};
bool ReadSubobject(const D3D12_PIPELINE_STATE_STREAM_DESC &desc, size_t offset, Subobject &item);

struct Layout {
	explicit Layout(const D3D12_PIPELINE_STATE_STREAM_DESC *desc);
	std::array<size_t, MaxKnownSubobjectType> offsets{};
	size_t parsedBytes = 0;
	bool complete = false;

	template<class T>
	T Read(const void *base, Field<T> field, T fallback = {}) const
	{
		const size_t idx = static_cast<size_t>(field.type);
		if (idx < offsets.size()) {
			if (const size_t offset = offsets[idx])
				std::memcpy(&fallback, static_cast<const std::byte *>(base) + offset, sizeof(T));
		}
		return fallback;
	}

	// Each field is written once. An absent field can be appended for a scoped override.
	template<class T>
	void Write(std::vector<std::byte> &bytes, Field<T> field, const T &value, bool append = false) const
	{
		const size_t idx = static_cast<size_t>(field.type);
		if (idx < offsets.size() && offsets[idx]) {
			std::memcpy(bytes.data() + offsets[idx], &value, sizeof(T));
		} else if (append) {
			AppendSubobject(bytes, field.type, &value, alignof(T), sizeof(T));
		}
	}
private:
	static void AppendSubobject(std::vector<std::byte> &bytes, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type,
		const void *value, size_t alignment, size_t size);
};

// The original call borrows all of its payloads synchronously. Copy the stream
// itself only when the root-signature COM pointer needs translation.
class NativeDesc {
public:
	explicit NativeDesc(const D3D12_PIPELINE_STATE_STREAM_DESC *source);
	NativeDesc(const NativeDesc &) = delete;
	NativeDesc &operator=(const NativeDesc &) = delete;
	const D3D12_PIPELINE_STATE_STREAM_DESC *Get() const { return active; }
private:
	const D3D12_PIPELINE_STATE_STREAM_DESC *active;
	std::vector<std::byte> storage;
	D3D12_PIPELINE_STATE_STREAM_DESC native{};
};
}
