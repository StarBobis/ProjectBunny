#include "slot_range_test_support.h"

namespace {
using namespace dx11_slot_test;

std::vector<unsigned char> region_bytes(BatchDevice& device, ID3D11Buffer* resource)
{
    D3D11_BUFFER_DESC desc = {};
    resource->GetDesc(&desc);
    std::vector<unsigned char> bytes(desc.ByteWidth);
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = desc.MiscFlags = desc.StructureByteStride = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Buffer> staging;
    require_batch(SUCCEEDED(device.native->CreateBuffer(&desc, nullptr, &staging)), "Region followup: staging allocation");
    device.context->CopyResource(staging.Get(), resource);
    D3D11_MAPPED_SUBRESOURCE mapped = {};
    require_batch(SUCCEEDED(device.context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped)), "Region followup: native Map");
    std::memcpy(bytes.data(), mapped.pData, bytes.size());
    device.context->Unmap(staging.Get(), 0);
    return bytes;
}

ComPtr<ID3D11Buffer> copied_buffer(CustomResource& resource, UINT expected_size)
{
    ComPtr<ID3D11Buffer> result;
    require_batch(resource.resource && SUCCEEDED(resource.resource->QueryInterface(IID_PPV_ARGS(&result))), "Region followup: destination is actual buffer");
    D3D11_BUFFER_DESC desc = {};
    result->GetDesc(&desc);
    require_batch(desc.ByteWidth == expected_size && resource.offset == 0,
        "Region followup: new allocation has selected length and zero destination offset");
    return result;
}

void require_region_bytes(BatchDevice& device, ID3D11Buffer* resource, UINT first, UINT count)
{
    auto bytes = region_bytes(device, resource);
    require_batch(bytes.size() == count, "Region followup: readback covers exact selected allocation");
    for (UINT i = 0; i < count; ++i)
        require_batch(bytes[i] == static_cast<unsigned char>((first + i) * 37 + 11),
            "Region followup: actual selected bytes are copied without stride rounding");
}

void check_bound_vertex_region(BatchDevice& device, Registry& registry, CustomResource& copy)
{
    auto vertex = buffer(device, 64, D3D11_BIND_VERTEX_BUFFER);
    ID3D11Buffer* vertex_buffer = vertex.Get();
    const UINT vertex_stride = 4, vertex_offset = 16;
    device.context->IASetVertexBuffers(31, 1, &vertex_buffer, &vertex_stride, &vertex_offset);
    scalar(device, copy.name, L"copy vb31->region(4,8)");
    require_region_bytes(device, copied_buffer(copy, 8).Get(), 4, 8);

    registry.resource(L"resourceregion_empty_vb", device);
    scalar(device, L"vb31", L"ref resourceregion_empty_vb unless_null");
    CommandList unknown;
    require_batch(!parse(unknown, L"vb31", L"resourceregion_undeclared_vb unless_null") && unknown.commands.empty(),
        "Region followup: an undeclared optional VB is excluded from the command list");
    registry.resource(L"resource\\color source.ini\\empty", device);
    scalar(device, L"vb31", L"ref resource\\color source.ini\\empty unless_null");
    require_batch(!parse(unknown, L"vb31", L"ref resource\\color source.ini\\missing unless_null") && unknown.commands.empty(),
        "Region followup: a missing optional VB in a namespace with a space is excluded");
    auto& missing_file = registry.resource(L"resourceregion_missing_vb", device);
    missing_file.substantiated = false;
    missing_file.override_type = CustomResourceType::BUFFER;
    missing_file.filename = L"absent-region-vertices.buf";
    scalar(device, L"vb31", L"unless_null ref resourceregion_missing_vb");
    require_batch(missing_file.substantiated && !missing_file.resource,
        "Region followup: optional VB lookup attempted to load the absent file");
    ComPtr<ID3D11Buffer> bound_vertex;
    UINT bound_stride = 0, bound_offset = 0;
    device.context->IAGetVertexBuffers(31, 1, &bound_vertex, &bound_stride, &bound_offset);
    require_batch(bound_vertex.Get() == vertex.Get() && bound_stride == vertex_stride && bound_offset == vertex_offset,
        "Region followup: optional empty named VB preserves the native buffer, stride and offset");
    scalar(device, L"vb31", L"null unless_null");
    device.context->IAGetVertexBuffers(31, 1, bound_vertex.ReleaseAndGetAddressOf(), &bound_stride, &bound_offset);
    require_batch(!bound_vertex, "Region followup: a literal null unbinds VB even with unless_null");
}

void check_bound_index_region(BatchDevice& device, Registry& registry)
{
    auto indices = buffer(device, 64, D3D11_BIND_INDEX_BUFFER);
    auto& region = registry.resource(L"resourceregion_bound_indices", device);
    auto& whole = registry.resource(L"resourceregion_whole_indices", device);
    DrawCallInfo draw{};
    draw.FirstIndex = 3;
    auto* savedCall = device.state.call_info;
    device.state.call_info = &draw;
    const UINT bindingOffset = 16;
    const auto sourceBytes = region_bytes(device, indices.Get());
    for (auto format : {DXGI_FORMAT_R16_UINT, DXGI_FORMAT_R32_UINT}) {
        device.context->IASetIndexBuffer(indices.Get(), format, bindingOffset);
        const UINT stride = format == DXGI_FORMAT_R16_UINT ? 2 : 4;
        const auto checkSelection = [&](const wchar_t* command, UINT offset, UINT length) {
            scalar(device, region.name, command);
            require_region_bytes(device, copied_buffer(region, length).Get(), offset, length);
            require_batch(region.format == format && region.stride == stride &&
                region.buf_size_is_length && region.buf_size == length,
                "Region followup: index copy retains the source format and exact selected byte length");
        };
        checkSelection(L"copy ib->Region(4,8)", 4, 8);
        checkSelection(L"copy ib->Region(1,5)", 1, 5);
        scalar(device, whole.name, L"copy ib");
        const auto copied = region_bytes(device, copied_buffer(whole, 64).Get());
        require_batch(whole.format == format && whole.stride == stride && !whole.buf_size_is_length &&
            std::equal(sourceBytes.begin() + bindingOffset, sourceBytes.end(), copied.begin()),
            "Region followup: ordinary IB copy starts at the binding offset within a full-size allocation");
    }
    device.context->IASetIndexBuffer(nullptr, DXGI_FORMAT_UNKNOWN, 0);
    device.state.call_info = savedCall;
}
} // namespace

void test_dx11_region_followup_regression()
{
    BatchDevice device;
    Registry registry;
    auto typed = buffer(device, 64, D3D11_BIND_SHADER_RESOURCE);
    auto& source = registry.resource(L"resourceregion_bytes_source", device, typed.Get(), DXGI_FORMAT_R32_UINT, 4, 64);
    auto& copy = registry.resource(L"resourceregion_bytes_copy", device);
    copy.bind_flags = D3D11_BIND_SHADER_RESOURCE;
    scalar(device, copy.name, L"copy resourceregion_bytes_source->region(16,32)");
    auto allocation = copied_buffer(copy, 32);
    require_region_bytes(device, allocation.Get(), 16, 32);
    scalar(device, L"ps-t0", L"ref resourceregion_bytes_copy");
    auto view = get_slot(device, L'p', 0);
    D3D11_SHADER_RESOURCE_VIEW_DESC view_desc = {};
    require_batch(view != nullptr, "Region followup: copied typed allocation has SRV");
    view->GetDesc(&view_desc);
    require_batch(view_desc.Buffer.FirstElement == 0 && view_desc.Buffer.NumElements == 8,
        "Region followup: copied allocation view never uses source backing extent");
    device.context->ClearState();

    auto words = buffer(device, 16, D3D11_BIND_SHADER_RESOURCE);
    const UINT values[] = {11, 22, 33, 44};
    device.context->UpdateSubresource(words.Get(), 0, nullptr, values, 0, 0);
    registry.resource(L"resourceregion_words", device, words.Get(), DXGI_FORMAT_R32_UINT, sizeof(UINT), sizeof(values));
    auto& start = registry.variable(L"$region_start", 4.75f);
    auto& length = registry.variable(L"$region_length", 8.5f);
    CommandList select_words;
    append(select_words, copy.name, L"copy resourceregion_words->region($region_start,$region_length)");
    execute(select_words, device);
    auto selected = copied_buffer(copy, 8);
    require_batch(region_bytes(device, selected.Get()) == std::vector<unsigned char>{22, 0, 0, 0, 33, 0, 0, 0},
        "Region followup: fractional byte offset and length truncate before the copy");
    start.fval = 8;
    execute(select_words, device);
    selected = copied_buffer(copy, 8);
    const std::vector<unsigned char> last_two{33, 0, 0, 0, 44, 0, 0, 0};
    require_batch(region_bytes(device, selected.Get()) == last_two, "Region followup: re-evaluate the same region at each call");
    start.fval = -0.25f;
    execute(select_words, device);
    require_batch(copy.resource == selected.Get() && region_bytes(device, selected.Get()) == last_two,
        "Region followup: reject a negative fractional start before integer conversion");
    start.fval = 0;
    length.fval = 0.75f;
    execute(select_words, device);
    require_batch(copy.resource == selected.Get() && region_bytes(device, selected.Get()) == last_two,
        "Region followup: a sub-byte length preserves the previous selection");

    registry.resource(L"resourceregion_untyped", device, typed.Get(), DXGI_FORMAT_UNKNOWN, 4, 64);
    scalar(device, copy.name, L"copy resourceregion_untyped->region(1,4)");
    require_region_bytes(device, copied_buffer(copy, 4).Get(), 1, 4);

    check_bound_vertex_region(device, registry, copy);
    check_bound_index_region(device, registry);

    auto structured = buffer(device, 64, D3D11_BIND_SHADER_RESOURCE, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, 16);
    registry.resource(L"resourceregion_struct_source", device, structured.Get(), DXGI_FORMAT_UNKNOWN, 16, 64);
    auto& structure_copy = registry.resource(L"resourceregion_struct_copy", device);
    structure_copy.bind_flags = D3D11_BIND_SHADER_RESOURCE;
    scalar(device, structure_copy.name, L"copy resourceregion_struct_source->region(16,32)");
    auto structured_allocation = copied_buffer(structure_copy, 32);
    D3D11_BUFFER_DESC structured_desc = {};
    structured_allocation->GetDesc(&structured_desc);
    require_batch((structured_desc.MiscFlags & D3D11_RESOURCE_MISC_BUFFER_STRUCTURED) && structured_desc.StructureByteStride == 16,
        "Region followup: legal structured copy retains actual structure layout");
    require_region_bytes(device, structured_allocation.Get(), 16, 32);
    ID3D11Resource* previous = structure_copy.resource;
    scalar(device, structure_copy.name, L"copy resourceregion_struct_source->region(4,16)");
    require_batch(structure_copy.resource == previous && structure_copy.offset == 0,
        "Region followup: misaligned explicit structured span is rejected before replacing custom resource");
    require_region_bytes(device, structured_allocation.Get(), 16, 32);

    // COPY_DESC creates only the allocation/view. Its uninitialized contents are deliberately not read.
    scalar(device, L"ps-t1", L"copy_desc resourceregion_bytes_source->region(16,32)");
    auto descriptor_view = get_slot(device, L'p', 1);
    require_batch(descriptor_view != nullptr, "Region followup: descriptor-only selected view exists");
    descriptor_view->GetDesc(&view_desc);
    ComPtr<ID3D11Resource> descriptor_resource;
    descriptor_view->GetResource(&descriptor_resource);
    ComPtr<ID3D11Buffer> descriptor_buffer;
    require_batch(SUCCEEDED(descriptor_resource.As(&descriptor_buffer)), "Region followup: descriptor-only native buffer");
    D3D11_BUFFER_DESC descriptor = {};
    descriptor_buffer->GetDesc(&descriptor);
    require_batch(descriptor.ByteWidth == 32 && view_desc.Buffer.FirstElement == 0 && view_desc.Buffer.NumElements == 8,
        "Region followup: descriptor-only allocation and view use local zero-based selected extent");

    auto bound = bound_resource(device, L'p', 1);
    const wchar_t* invalid[] = {L"copy resourceregion_bytes_source->region(4294967295,16)",
        L"copy resourceregion_bytes_source->region(64,1)", L"copy resourceregion_bytes_source->region(16,4294967295)"};
    for (const auto* expression : invalid) {
        scalar(device, L"ps-t1", expression);
        require_batch(bound_resource(device, L'p', 1).Get() == bound.Get(),
            "Region followup: overflowing/out-of-physical explicit request retains previous native binding");
        ID3D11Resource* old_custom = copy.resource;
        scalar(device, copy.name, expression);
        require_batch(copy.resource == old_custom && copy.offset == 0,
            "Region followup: invalid explicit request is rejected before custom recreation");
    }
    device.context->ClearState();

    // Both a captured-count custom target and a direct Region with an already
    // existing full UAV must clear only the selected 32 bytes.
    for (unsigned direct = 0; direct < 2; ++direct) {
        auto writable = buffer(device, 64, D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE);
        const std::wstring name = direct ? L"resourceregion_clear_direct" : L"resourceregion_clear_source";
        auto& writable_source = registry.resource(name, device, writable.Get(), DXGI_FORMAT_R32_UINT, 4, 64);
        D3D11_UNORDERED_ACCESS_VIEW_DESC uav_desc = {};
        uav_desc.Format = DXGI_FORMAT_R32_UINT;
        uav_desc.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
        uav_desc.Buffer.NumElements = 16;
        ComPtr<ID3D11UnorderedAccessView> full_view;
        require_batch(SUCCEEDED(device.native->CreateUnorderedAccessView(writable.Get(), &uav_desc, &full_view)),
            "Region followup: actual existing full UAV");
        writable_source.view = full_view.Get(); writable_source.view->AddRef();
        std::wstring clear_target = name + L"->region(16,32)";
        if (!direct) {
            auto& captured = registry.resource(L"resourceregion_clear_capture", device);
            scalar(device, captured.name, L"ref " + clear_target);
            clear_target = captured.name;
        }
        CommandList clear;
        CommandListScope scope; scope.emplace_front(); clear.scope = &scope;
        const std::wstring ns;
        std::wstring args = clear_target + L" 0x0";
        require_batch(ParseCommandListGeneralCommands(L"CommandListRegionClear", L"clear", &args,
            &clear, &clear, &clear, &ns), "Region followup: parse actual clear command");
        clear.scope = nullptr;
        execute(clear, device);
        auto bytes = region_bytes(device, writable.Get());
        for (UINT i = 0; i < bytes.size(); ++i)
            require_batch(bytes[i] == (i >= 16 && i < 48 ? 0 : static_cast<unsigned char>(i * 37 + 11)),
                "Region followup: actual clear respects selected span and preserves prefix/suffix");
    }
    device.context->ClearState();
    std::fprintf(stderr, "[PASS] Region native copy/descriptor/physical bounds followup\n");
}
