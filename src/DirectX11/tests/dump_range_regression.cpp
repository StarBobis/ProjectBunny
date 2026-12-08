#include "slot_range_test_support.h"
#include "FrameAnalysis.h"
#include <filesystem>
#include <fstream>
#include <set>
#include <clocale>
#include <d3dcompiler.h>
using namespace dx11_slot_test;

namespace {
class DumpOutputScope {
    std::wstring saved_path = G->ANALYSIS_PATH;
    bool saved_analysis = G->analyse_frame;
    bool saved_registered = G->frame_analysis_registered;
    bool saved_foreground_check = G->check_foreground_window;
    std::wstring saved_additional_title = G->additionalForegroundWindowTitle;
    int saved_hunting = G->hunting;
    unsigned saved_frame = G->frame_no;
    FrameAnalysisOptions saved_current = G->cur_analyse_options;
    FrameAnalysisOptions saved_default = G->def_analyse_options;
    std::string saved_locale = std::setlocale(LC_CTYPE, nullptr);
public:
    std::filesystem::path path;
    DumpOutputScope()
    {
        DWORD foreground_process = 0;
        const HWND foreground = GetForegroundWindow();
        if (foreground) GetWindowThreadProcessId(foreground, &foreground_process);
        require_batch(!foreground || foreground_process != GetCurrentProcessId(),
            "dump: headless regression process has no foreground window");
        wchar_t executable[MAX_PATH] = {};
        require_batch(GetModuleFileNameW(nullptr, executable, MAX_PATH) > 0, "dump: locate actual test binary");
        const auto base = std::filesystem::weakly_canonical(std::filesystem::path(executable).parent_path());
        bool in_build = false;
        for (const auto& part : base) in_build |= _wcsicmp(part.c_str(), L"build") == 0;
        require_batch(in_build, "dump: all native output remains under build/");
        path = base / (L"range_dump_" + std::to_wstring(GetCurrentProcessId()));
        require_batch(path.parent_path() == base && !std::filesystem::exists(path) && std::filesystem::create_directory(path),
            "dump: create exclusive child fixture directory");
        wcscpy_s(G->ANALYSIS_PATH, MAX_PATH, path.c_str());
        // The real writer polls input to permit cancellation. This headless
        // fixture runs in the background, so use its production foreground gate
        // rather than initializing unrelated controller/COM system workers.
        G->check_foreground_window = true; G->additionalForegroundWindowTitle.clear();
        G->analyse_frame = true; G->frame_analysis_registered = true; G->hunting = 1;
        G->frame_no = 100; G->cur_analyse_options = G->def_analyse_options = FrameAnalysisOptions::INVALID;
    }
    ~DumpOutputScope()
    {
        G->analyse_frame = saved_analysis; G->frame_analysis_registered = saved_registered;
        G->check_foreground_window = saved_foreground_check;
        G->additionalForegroundWindowTitle = std::move(saved_additional_title);
        G->hunting = saved_hunting; G->frame_no = saved_frame;
        G->cur_analyse_options = saved_current; G->def_analyse_options = saved_default;
        wcscpy_s(G->ANALYSIS_PATH, MAX_PATH, saved_path.c_str());
        std::setlocale(LC_CTYPE, saved_locale.c_str());
        // The constructor verified this fixed, exclusive path is a child of
        // the build directory. remove_all does not follow directory symlinks.
        std::error_code error; std::filesystem::remove_all(path, error);
        if (error) std::fprintf(stderr, "dump fixture cleanup: %s\n", error.message().c_str());
    }
};
class DumpFixture {
    std::unique_ptr<HackerContext> original;
public:
    BatchDevice device;
    DumpOutputScope output;
    DumpFixture()
    {
        auto analysis = std::make_unique<FrameAnalysisContext>(device.native.Get(), device.context.Get());
        analysis->SetHackerDevice(device.device);
        original = std::move(device.wrapper); device.wrapper = std::move(analysis);
        device.device->SetHackerContext(device.wrapper.get()); device.state.mHackerContext = device.wrapper.get();
    }
    ~DumpFixture()
    {
        // Close the real frame-analysis log before the output scope removes it.
        device.wrapper = std::move(original);
        device.device->SetHackerContext(device.wrapper.get()); device.state.mHackerContext = device.wrapper.get();
    }
};

bool parse_dump(CommandList& output, std::wstring value)
{
    std::transform(value.begin(), value.end(), value.begin(), ::towlower);
    const std::wstring ns;
    CommandList pre, post; CommandListScope scope; scope.emplace_front();
    pre.scope = post.scope = &scope;
    return ParseCommandListGeneralCommands(L"CommandListDumpRange", L"dump", &value, &output, &pre, &post, &ns);
}

void dumped_bytes(const std::filesystem::path& folder, const std::wstring& target, const std::vector<unsigned char>& expected)
{
    size_t found = 0;
    for (const auto& item : std::filesystem::directory_iterator(folder)) {
        const auto name = item.path().filename().wstring();
        if (item.path().extension() != L".buf" || name.find(target) == std::wstring::npos) continue;
        std::ifstream file(item.path(), std::ios::binary);
        std::vector<unsigned char> actual((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
        require_batch(actual == expected, "dump: actual named binary payload equals every source byte");
        ++found;
    }
    require_batch(found == 1, "dump: exactly one actual file has the expected raw range label");
}

void check_gpu_dump_timing(DumpFixture& fixture, Registry& registry)
{
    auto& device = fixture.device;
    auto source = buffer(device, 64, D3D11_BIND_UNORDERED_ACCESS);
    D3D11_UNORDERED_ACCESS_VIEW_DESC desc{};
    desc.Format = DXGI_FORMAT_R32_UINT;
    desc.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
    desc.Buffer.NumElements = 16;
    ComPtr<ID3D11UnorderedAccessView> view;
    require_batch(SUCCEEDED(device.native->CreateUnorderedAccessView(source.Get(), &desc, &view)),
        "dump: create typed UAV for successive GPU writes");
    // The labels distinguish the two dumps. Both names retain the same physical buffer.
    registry.resource(L"resourcefirstwrite", device, source.Get(), desc.Format, 4, 64);
    registry.resource(L"resourcesecondwrite", device, source.Get(), desc.Format, 4, 64);
    CommandList first, second;
    require_batch(parse_dump(first, L"buf resourcefirstwrite") && parse_dump(second, L"buf resourcesecondwrite"),
        "dump: parse both commands for the writable allocation");
    const auto clear = [&](UINT word) {
        const UINT values[4]{word, word, word, word};
        device.context->ClearUnorderedAccessViewUint(view.Get(), values);
    };
    clear(0x11111111); execute(first, device);
    clear(0x22222222); execute(second, device);
    clear(0x33333333);
    dumped_bytes(fixture.output.path, L"resourcefirstwrite", std::vector<unsigned char>(64, 0x11));
    dumped_bytes(fixture.output.path, L"resourcesecondwrite", std::vector<unsigned char>(64, 0x22));
}

void exercise_dump(DumpFixture& fixture)
{
    std::wstring legacy_formats = L"dump_rt_dds dump_depth_dds dump_tex_dds";
    FrameAnalysisChangeOptionsCommand options(&legacy_formats);
    require_batch(static_cast<unsigned>(options.analyse_options) == 0x307,
        "analyse_options: legacy DDS selectors include binary and all three requested bindings");
    auto& device = fixture.device; Registry registry;
    check_gpu_dump_timing(fixture, registry);
    auto a = buffer(device, 64, D3D11_BIND_VERTEX_BUFFER | D3D11_BIND_SHADER_RESOURCE);
    auto b = buffer(device, 64, D3D11_BIND_VERTEX_BUFFER | D3D11_BIND_SHADER_RESOURCE);
    registry.resource(L"resourcedescription", device, b.Get(), DXGI_FORMAT_R32_UINT, 4, 64);
    CommandList description;
    require_batch(parse_dump(description, L"desc resourcedescription"), "dump: accept descriptor-only named buffer");
    execute(description, device);
    size_t descriptions = 0;
    for (const auto& item : std::filesystem::directory_iterator(fixture.output.path)) {
        if (item.path().filename().wstring().find(L"resourcedescription") == std::wstring::npos) continue;
        std::ifstream stream(item.path());
        std::string line;
        std::getline(stream, line);
        require_batch(item.path().extension() == L".dsc" && line.find("type=Buffer byte_width=64 ") == 0,
            "dump: desc selects only the resource description with its native byte width");
        ++descriptions;
    }
    require_batch(descriptions == 1, "dump: exactly one descriptor for the named buffer");
    std::vector<unsigned char> bytes_a(64), bytes_b(64);
    for (UINT i = 0; i < 64; ++i) { bytes_a[i] = static_cast<unsigned char>(i * 37 + 11); bytes_b[i] = static_cast<unsigned char>(i * 51 + 7); }
    device.context->UpdateSubresource(b.Get(), 0, nullptr, bytes_b.data(), 0, 0);
    auto& pool = registry.pool(L"pooldump_read", device, PoolIndexType::FIFO, 4);
    std::vector<CustomResource*> keys;
    for (UINT i = 0; i < 4; ++i) {
        auto* resource = pool.GetResource(static_cast<float>(100 + i), false, false, true);
        assign(device, resource, i % 2 ? b.Get() : a.Get(), nullptr, 0, 64, DXGI_FORMAT_R32_UINT);
        keys.push_back(resource);
    }
    G->frame_no = 101;
    CommandList negative;
    require_batch(parse_dump(negative, L"buf pooldump_read[-1:1]"), "dump: parser accepts negative wrapped pool range");
    execute(negative, device);
    dumped_bytes(fixture.output.path, L"pooldump_read[-1_1]--1", bytes_b);
    dumped_bytes(fixture.output.path, L"pooldump_read[-1_1]-0", bytes_a);
    dumped_bytes(fixture.output.path, L"pooldump_read[-1_1]-1", bytes_b);
    CommandList overflow;
    require_batch(parse_dump(overflow, L"buf pooldump_read[3:6]"), "dump: parser accepts positive wrapped pool range");
    execute(overflow, device);
    dumped_bytes(fixture.output.path, L"pooldump_read[3_6]-3", bytes_b);
    dumped_bytes(fixture.output.path, L"pooldump_read[3_6]-4", bytes_a);
    dumped_bytes(fixture.output.path, L"pooldump_read[3_6]-5", bytes_b);
    dumped_bytes(fixture.output.path, L"pooldump_read[3_6]-6", bytes_a);
    for (UINT i = 0; i < 4; ++i) {
        unsigned frame = 0;
        require_batch(pool.GetResource(static_cast<float>(100 + i), false, false, false) == keys[i] &&
            pool.GetLastUpdateFrame(static_cast<float>(100 + i), false, &frame) && frame == 100,
            "dump: physical reads retain keys and do not force assignment refresh");
    }
    // Standard slot-range command reaches the same real FrameAnalysis writer.
    D3D11_SHADER_RESOURCE_VIEW_DESC desc = {}; desc.Format = DXGI_FORMAT_R32_UINT;
    desc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER; desc.Buffer.NumElements = 16;
    ComPtr<ID3D11ShaderResourceView> va, vb;
    require_batch(SUCCEEDED(device.native->CreateShaderResourceView(a.Get(), &desc, &va)) &&
        SUCCEEDED(device.native->CreateShaderResourceView(b.Get(), &desc, &vb)), "dump: native slot source views");
    set_slot(device, L'p', 3, va.Get()); set_slot(device, L'p', 4, vb.Get());
    CommandList slots;
    require_batch(parse_dump(slots, L"dump_tex_dds ps-t[3:4]"), "dump: parser accepts slot range"); execute(slots, device);
    dumped_bytes(fixture.output.path, L"ps-t[3_4]-3", bytes_a);
    dumped_bytes(fixture.output.path, L"ps-t[3_4]-4", bytes_b);
    CommandList huge;
    require_batch(parse_dump(huge, L"buf pooldump_read[1e20:1e20]"), "dump: finite huge equal bounds remain valid");
    auto dump = std::dynamic_pointer_cast<FrameAnalysisDumpCommand>(huge.commands.front());
    require_batch(dump != nullptr, "dump: actual parsed frame analysis command");
    // Keep the test's target prefix short enough to isolate label conversion
    // from the unrelated MAX_PATH filename fallback policy.
    dump->target_name = L"huge-range"; execute(huge, device);
    wchar_t label[96] = {}; swprintf_s(label, _countof(label), L"%.0f", static_cast<double>(1e20f));
    dumped_bytes(fixture.output.path, std::wstring(L"huge-range-") + label, bytes_a);
    CommandList rejected;
    require_batch(!parse_dump(rejected, L"buf pooldump_read") && !parse_dump(rejected, L"buf ps-t"), "dump: whole pool/bare slot rejected");
    const auto file_count = static_cast<size_t>(std::distance(std::filesystem::directory_iterator(fixture.output.path), std::filesystem::directory_iterator()));
    G->analyse_frame = false; execute(slots, device);
    require_batch(static_cast<size_t>(std::distance(std::filesystem::directory_iterator(fixture.output.path), std::filesystem::directory_iterator())) == file_count,
        "dump: analyse_frame gate prevents actual extra files");
}

void check_bound_buffer_descriptions(DumpFixture &fixture)
{
    auto &device = fixture.device;
    constexpr char shader[] = "cbuffer C:register(b2){float4 c;} float4 main(uint i:SV_VertexID):SV_Position{return c+float4(i,0,0,1);}";
    ComPtr<ID3DBlob> code;
    require_batch(SUCCEEDED(D3DCompile(shader, sizeof(shader) - 1, nullptr, nullptr, nullptr, "main", "vs_5_0",
        0, 0, &code, nullptr)), "bound dump: compile a vertex shader using b2");
    const UINT64 hash = fnv_64_buf(code->GetBufferPointer(), code->GetBufferSize());
    require_batch(G->mShaderOverrideMap.try_emplace(hash).second, "bound dump: own the shader tracking rule");
    ComPtr<ID3D11VertexShader> vs;
    require_batch(SUCCEEDED(device.device->CreateVertexShader(code->GetBufferPointer(), code->GetBufferSize(),
        nullptr, &vs)), "bound dump: create the tracked shader");
    device.wrapper->VSSetShader(vs.Get(), nullptr, 0);
    auto cb = buffer(device, 512, D3D11_BIND_CONSTANT_BUFFER);
    auto vb = buffer(device, 96, D3D11_BIND_VERTEX_BUFFER);
    auto ib = buffer(device, 12, D3D11_BIND_INDEX_BUFFER);
    const UINT16 indices[] = {0, 0, 1, 2, 0, 0};
    device.context->UpdateSubresource(ib.Get(), 0, nullptr, indices, 0, 0);
    ID3D11Buffer *constant = cb.Get(), *vertex = vb.Get();
    UINT first = 16, count = 16, stride = 16, offset = 16;
    device.context->VSSetConstantBuffers1(2, 1, &constant, &first, &count);
    device.wrapper->IASetVertexBuffers(0, 1, &vertex, &stride, &offset);
    device.wrapper->IASetIndexBuffer(ib.Get(), DXGI_FORMAT_R16_UINT, 2);
    device.wrapper->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

    FrameAnalysisOptions roles = FrameAnalysisOptions::DUMP_CB;
    roles |= FrameAnalysisOptions::DUMP_VB;
    roles |= FrameAnalysisOptions::DUMP_IB;
    const auto draw = [&](FrameAnalysisOptions formats) {
        auto options = roles;
        options |= formats;
        G->cur_analyse_options = G->def_analyse_options = options;
        device.wrapper->DrawIndexed(3, 0, 0);
    };
    const auto files = [&] {
        std::map<unsigned, unsigned> widths;
        unsigned binaries = 0;
        for (const auto &entry : std::filesystem::directory_iterator(fixture.output.path)) {
            if (entry.path().extension() == L".buf")
                ++binaries;
            if (entry.path().extension() != L".dsc")
                continue;
            const auto name = entry.path().filename().wstring();
            unsigned width = name.find(L"-vs-cb2-") != name.npos ? 512 :
                name.find(L"-vb0-") != name.npos ? 96 : name.find(L"-ib-") != name.npos ? 12 : 0;
            std::string line;
            std::ifstream input(entry.path());
            std::getline(input, line);
            require_batch(width && line.find("type=Buffer byte_width=" + std::to_string(width) + " ") == 0 &&
                line.find("stride=0") != line.npos, "bound dump: CB/VB/IB use the native allocation description");
            ++widths[width];
        }
        return std::make_pair(widths, binaries);
    };
    draw(FrameAnalysisOptions::FMT_BUF_BIN);
    require_batch(files().first.empty(), "bound dump: omit descriptions when desc is absent");
    auto both = FrameAnalysisOptions::FMT_BUF_BIN;
    both |= FrameAnalysisOptions::FMT_DESC;
    draw(both);
    const auto combined = files();
    require_batch(combined.first == std::map<unsigned, unsigned>{{12, 1}, {96, 1}, {512, 1}},
        "bound dump: save one description for each bound buffer");
    draw(FrameAnalysisOptions::FMT_DESC);
    const auto descriptions = files();
    require_batch(descriptions.first == std::map<unsigned, unsigned>{{12, 2}, {96, 2}, {512, 2}} &&
        descriptions.second == combined.second, "bound dump: desc alone adds no binary payloads");
    G->mShaderOverrideMap.erase(hash);
}

void check_bound_texture_descriptions(DumpFixture &fixture)
{
    auto &device = fixture.device;
    constexpr char shader[] = "Texture2D<float4> source:register(t3);"
        "float4 main(uint id:SV_VertexID):SV_Position{return source.Load(int3(0,0,0))+float4(id,0,0,1);}";
    ComPtr<ID3DBlob> code;
    require_batch(SUCCEEDED(D3DCompile(shader, sizeof(shader)-1, nullptr, nullptr, nullptr, "main", "vs_5_0",
        0, 0, &code, nullptr)), "texture dump: compile shader using t3");
    const UINT64 hash = fnv_64_buf(code->GetBufferPointer(), code->GetBufferSize());
    require_batch(G->mShaderOverrideMap.try_emplace(hash).second, "texture dump: own the shader tracking rule");
    ComPtr<ID3D11VertexShader> vs;
    require_batch(SUCCEEDED(device.device->CreateVertexShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &vs)),
        "texture dump: create tracked vertex shader");
    device.wrapper->VSSetShader(vs.Get(), nullptr, 0);
    const auto texture = [&](UINT width, UINT height, UINT mips, DXGI_FORMAT format, UINT flags) {
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = width; desc.Height = height; desc.MipLevels = mips; desc.ArraySize = 1;
        desc.SampleDesc.Count = 1; desc.Format = format; desc.BindFlags = flags;
        ComPtr<ID3D11Texture2D> result;
        require_batch(SUCCEEDED(device.native->CreateTexture2D(&desc, nullptr, &result)), "texture dump: create allocation");
        return result;
    };
    auto input = texture(16, 8, 3, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE);
    auto color = texture(8, 4, 1, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_RENDER_TARGET);
    auto depth = texture(8, 4, 1, DXGI_FORMAT_D32_FLOAT, D3D11_BIND_DEPTH_STENCIL);
    auto writable = texture(8, 4, 1, DXGI_FORMAT_R32_UINT, D3D11_BIND_UNORDERED_ACCESS);
    D3D11_SHADER_RESOURCE_VIEW_DESC view{};
    view.Format = DXGI_FORMAT_R8G8B8A8_UNORM; view.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    view.Texture2D.MostDetailedMip = 1; view.Texture2D.MipLevels = 1;
    ComPtr<ID3D11ShaderResourceView> srv; ComPtr<ID3D11RenderTargetView> rtv;
    ComPtr<ID3D11DepthStencilView> dsv; ComPtr<ID3D11UnorderedAccessView> uav;
    require_batch(SUCCEEDED(device.native->CreateShaderResourceView(input.Get(), &view, &srv)) &&
        SUCCEEDED(device.native->CreateRenderTargetView(color.Get(), nullptr, &rtv)) &&
        SUCCEEDED(device.native->CreateDepthStencilView(depth.Get(), nullptr, &dsv)) &&
        SUCCEEDED(device.native->CreateUnorderedAccessView(writable.Get(), nullptr, &uav)), "texture dump: create native views");
    device.context->VSSetShaderResources(3, 1, srv.GetAddressOf());
    device.context->OMSetRenderTargetsAndUnorderedAccessViews(1, rtv.GetAddressOf(), dsv.Get(), 1, 1, uav.GetAddressOf(), nullptr);
    device.wrapper->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    auto roles = FrameAnalysisOptions::DUMP_SRV;
    roles |= FrameAnalysisOptions::DUMP_RT;
    roles |= FrameAnalysisOptions::DUMP_DEPTH;
    roles |= FrameAnalysisOptions::FMT_DESC;
    G->cur_analyse_options = G->def_analyse_options = roles;
    device.wrapper->Draw(3, 0);
    std::multiset<std::string> actual, expected;
    for (const auto &item : std::filesystem::directory_iterator(fixture.output.path)) {
        const auto ext = item.path().extension();
        require_batch(ext != L".dds" && ext != L".jpg", "texture dump: desc alone omits pixel files");
        if (ext == L".dsc") {
            std::ifstream file(item.path());
            std::string line; std::getline(file, line); actual.insert(line);
        }
    }
    for (auto *resource : {input.Get(), color.Get(), depth.Get(), writable.Get()}) {
        D3D11_TEXTURE2D_DESC desc{}; resource->GetDesc(&desc);
        char text[256]; StrResourceDesc(text, sizeof(text), &desc); expected.insert(text);
    }
    require_batch(actual == expected, "texture dump: original SRV/RTV/DSV/UAV allocation descriptions including all three SRV mips");
    G->mShaderOverrideMap.erase(hash);
}
void check_shader_buffer_descriptions(DumpFixture &fixture)
{
    auto &device = fixture.device;
    constexpr char shader[] =
        "Buffer<uint> a:register(t1);ByteAddressBuffer b:register(t2);StructuredBuffer<uint2> c:register(t3);"
        "RWBuffer<uint> x:register(u1);RWByteAddressBuffer y:register(u2);RWStructuredBuffer<uint2> z:register(u3);"
        "[numthreads(1,1,1)]void main(){x[0]=a[0];y.Store(0,b.Load(0));z[z.IncrementCounter()]=c[0];}";
    ComPtr<ID3DBlob> code;
    require_batch(SUCCEEDED(D3DCompile(shader, sizeof(shader)-1, nullptr, nullptr, nullptr, "main", "cs_5_0",
        0, 0, &code, nullptr)), "shader buffer dump: compile typed, raw and structured views");
    const UINT64 hash = fnv_64_buf(code->GetBufferPointer(), code->GetBufferSize());
    require_batch(G->mShaderOverrideMap.try_emplace(hash).second, "shader buffer dump: own the tracking rule");
    ComPtr<ID3D11ComputeShader> cs;
    require_batch(SUCCEEDED(device.device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(),
        nullptr, &cs)), "shader buffer dump: create tracked compute shader");
    device.wrapper->CSSetShader(cs.Get(), nullptr, 0);
    const DXGI_FORMAT formats[] = {DXGI_FORMAT_R32_UINT, DXGI_FORMAT_R32_TYPELESS, DXGI_FORMAT_UNKNOWN};
    const UINT misc[] = {0, D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED};
    std::map<std::wstring, std::string> expected;
    for (unsigned i = 0; i < 6; ++i) {
        const unsigned view = i % 3, slot = view + 1;
        const bool writable = i >= 3;
        D3D11_BUFFER_DESC desc{};
        desc.ByteWidth = 128 + i * 64;
        desc.BindFlags = writable ? D3D11_BIND_UNORDERED_ACCESS : D3D11_BIND_SHADER_RESOURCE;
        desc.MiscFlags = misc[view];
        desc.StructureByteStride = view == 2 ? 8 : 0;
        ComPtr<ID3D11Buffer> data;
        require_batch(SUCCEEDED(device.native->CreateBuffer(&desc, nullptr, &data)), "shader buffer dump: create allocation");
        if (writable) {
            D3D11_UNORDERED_ACCESS_VIEW_DESC d{};
            d.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
            d.Format = formats[view];
            d.Buffer.FirstElement = 4;
            d.Buffer.NumElements = 3;
            d.Buffer.Flags = view == 1 ? D3D11_BUFFER_UAV_FLAG_RAW : view == 2 ? D3D11_BUFFER_UAV_FLAG_COUNTER : 0;
            ComPtr<ID3D11UnorderedAccessView> uav;
            require_batch(SUCCEEDED(device.native->CreateUnorderedAccessView(data.Get(), &d, &uav)), "shader buffer dump: create UAV");
            UINT count = 0;
            device.wrapper->CSSetUnorderedAccessViews(slot, 1, uav.GetAddressOf(), &count);
        } else {
            D3D11_SHADER_RESOURCE_VIEW_DESC d{};
            d.ViewDimension = view == 1 ? D3D11_SRV_DIMENSION_BUFFEREX : D3D11_SRV_DIMENSION_BUFFER;
            d.Format = formats[view];
            d.BufferEx.FirstElement = 4;
            d.BufferEx.NumElements = 3;
            d.BufferEx.Flags = view == 1 ? D3D11_BUFFEREX_SRV_FLAG_RAW : 0;
            ComPtr<ID3D11ShaderResourceView> srv;
            require_batch(SUCCEEDED(device.native->CreateShaderResourceView(data.Get(), &d, &srv)), "shader buffer dump: create SRV");
            device.wrapper->CSSetShaderResources(slot, 1, srv.GetAddressOf());
        }
        data->GetDesc(&desc);
        char text[256]; StrResourceDesc(text, sizeof(text), &desc);
        expected.emplace((writable ? L"-u" : L"-cs-t") + std::to_wstring(slot) + L"-", text);
    }
    auto roles = FrameAnalysisOptions::DUMP_SRV;
    roles |= FrameAnalysisOptions::DUMP_RT;
    roles |= FrameAnalysisOptions::FMT_DESC;
    G->cur_analyse_options = G->def_analyse_options = roles;
    device.wrapper->Dispatch(1, 1, 1);
    for (const auto &file : std::filesystem::directory_iterator(fixture.output.path)) {
        const auto ext = file.path().extension();
        require_batch(ext != L".buf" && (ext != L".txt" || file.path().filename() == L"log.txt"),
            "shader buffer dump: desc alone omits buffer bytes");
        if (ext != L".dsc")
            continue;
        const auto name = file.path().filename().wstring();
        const auto match = std::find_if(expected.begin(), expected.end(), [&](const auto &entry) {
            return name.find(entry.first) != name.npos;
        });
        std::ifstream input(file.path());
        std::string actual; std::getline(input, actual);
        require_batch(match != expected.end() && match->second == actual,
            "shader buffer dump: each slot describes the entire original resource and its native stride");
        expected.erase(match);
    }
    require_batch(expected.empty(), "shader buffer dump: observed typed, raw and structured SRV/UAV descriptions");
    G->mShaderOverrideMap.erase(hash);
}

void check_assignment_logging(DumpFixture& fixture)
{
    auto& device = fixture.device;
    Registry registry;
    registry.variable(L"$tiny_assignment", 0.0f);
    registry.pool(L"pooltinyassignment", device, PoolIndexType::RING, 1);
    CommandList commands;
    CommandListScope scope;
    scope.emplace_front();
    commands.scope = &scope;
    const std::wstring ini_namespace;
    std::wstring param = L"1e-10", variable = L"-2e-10";
    const int reserved = G->iniParamsReserved;
    const auto saved_params = G->iniParams;
    require_batch(ParseCommandListIniParamOverride(L"CommandListAssignmentLog", L"x", &param, &commands, &ini_namespace) &&
        ParseCommandListVariableAssignment(L"CommandListAssignmentLog", L"$tiny_assignment", &variable,
            nullptr, &commands, &commands, &commands, &ini_namespace), "assignment log: parse parameter and variable");
    append(commands, L"$pooltinyassignment[0]", L"3e-10");
    append(commands, L"$pooltinyassignment[0]", L"2.25");

    require_batch(SUCCEEDED(device.device->CreateIniParamResources()), "assignment log: create production IniParams resource");
    execute(commands, device);
    G->iniParams = saved_params;
    G->iniParamsReserved = reserved;
    G->analyse_frame = false;
    device.wrapper->FrameAnalysisLog("Close assignment log\n");

    std::ifstream log(fixture.output.path / L"log.txt");
    const std::array<float, 4> expected{{1e-10f, -2e-10f, 3e-10f, 2.25f}};
    size_t values = 0;
    for (std::string line; std::getline(log, line);) {
        const auto separator = line.find(" = ");
        if (separator == line.npos || line.find('[') != line.npos)
            continue;
        const char* number = line.c_str() + separator + 3;
        char* end = nullptr;
        const float parsed = std::strtof(number, &end);
        require_batch(end != number && !*end && values < expected.size() && parsed == expected[values],
            "assignment log: printed float round-trips to the assigned value");
        ++values;
    }
    require_batch(values == expected.size(), "assignment log: all four assignment values were printed");
}
} // namespace

void test_dx11_dump_range_regression()
{
    std::filesystem::path output;
    { DumpFixture fixture; check_bound_buffer_descriptions(fixture); }
    { DumpFixture fixture; check_bound_texture_descriptions(fixture); }
    { DumpFixture fixture; check_shader_buffer_descriptions(fixture); }
    { DumpFixture fixture; check_assignment_logging(fixture); }
    { DumpFixture fixture; output = fixture.output.path; exercise_dump(fixture); }
    require_batch(!std::filesystem::exists(output), "dump: all real output/log/dedup files cleaned under exclusive build fixture");
}
