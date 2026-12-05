struct FifoPoolFixtureCleanup
{
	const std::filesystem::path &folder;
	const std::array<std::filesystem::path, 4> &files;

	~FifoPoolFixtureCleanup()
	{
		std::error_code error;
		for (const auto &path : files)
			std::filesystem::remove(path, error);
		std::filesystem::remove(folder, error);
	}
};

enum class FifoAuditScope { Full, Recording };

void TestTextureFifoPool(ID3D12Device *device, ID3D12Device *wrapped, const std::filesystem::path &path,
	ID3D12RootSignature *root, ID3D12PipelineState *pipeline, FifoAuditScope scope = FifoAuditScope::Full)
{
	using namespace migoto::tests;
	constexpr unsigned rounds = 16;
	const auto folder = path.parent_path() / (path.stem().wstring() + L"-fifo");
	const std::array fixtureFiles{folder / L"blue.dds", folder / L"red.dds",
		folder / L"green.dds", folder / L"sample.hlsl"};
	Require(std::filesystem::create_directory(folder), "create exclusive FIFO fixture");
	const FifoPoolFixtureCleanup cleanup{folder, fixtureFiles};
	WriteSinglePixelDds(folder / L"blue.dds", fifoBlue);
	WriteSinglePixelDds(folder / L"red.dds", fifoRed);
	WriteSinglePixelDds(folder / L"green.dds", fifoGreen);
	std::vector<std::string> names;
	for (const auto &sample : fifoTextureSamples)
		names.emplace_back(sample.resource);
	const auto prefix = folder.filename().string() + "/";
	auto ini = FifoTextureIni(prefix);
	// Record a draw decision at the end of each successful assignment list.
	// The alias changes are checked separately through the sampled textures.
	ini += "ResourceRejected=ref ResourceRed\nhandling=skip\n[PoolRace]\npool_index_type=fifo\npool_size=1\nfilename=" + prefix + "blue.dds\n";
	ini += "[PoolDisabled]\npool_index_type=fifo\npool_size=1\nmax_copies_per_frame=1\nfilename=" + prefix +
		"blue.dds\n[ResourceRejected]\nmax_copies_per_frame=1\n"
		"[CommandListRejected]\nResourceRejected=ref PoolDisabled[3]\n"
		"[CommandListFresh]\nResourceKeep=ref PoolPaint[0]\nhandling=skip\n";
	const auto suffix = [](unsigned worker, unsigned i) { return std::to_string(worker) + "_" + std::to_string(i); };
	for (unsigned worker = 0; worker < 2; ++worker) {
		for (unsigned i = 0; i < rounds; ++i) {
			const auto id = suffix(worker, i);
			const auto name = "ResourceRace" + id;
			names.push_back(name);
			const auto slot = "PoolRace[" + std::to_string(worker) + "]";
			ini += "[" + name + "]\n[CommandListRace" + id + "]\n" + slot + "=ref " +
				(worker ? "ResourceGreen" : "ResourceRed") + "\n" + name + "=ref " + slot + "\nhandling=skip\n";
		}
	}
	names.emplace_back("ResourceRejected");
	const auto count = std::to_string(names.size());
	std::ofstream(folder / L"sample.hlsl") << "Texture2D<float4> images[" << count << "]:register(t0);"
		"RWBuffer<uint> output:register(u0);[numthreads(1,1,1)]void main(){[unroll]for(uint i=0;i<" << count <<
		";++i){uint4 p=(uint4)round(255*images[i].Load(int3(0,0,0)));output[i]=p.r|(p.g<<8)|(p.b<<16)|(p.a<<24);}}";
	ini += "[ResourceOutputFifo]\ntype=RWBuffer\nformat=R32_UINT\narray=" + count +
		"\n[CustomShaderSampleFifo]\ncs=" + prefix + "sample.hlsl\ncs-u0=ResourceOutputFifo\n";
	for (size_t i = 0; i < names.size(); ++i)
		ini += "cs-t" + std::to_string(i) + "=" + names[i] + "\n";
	ini += "dispatch=1,1,1\n";
	const auto load = [&] {
		std::ofstream(path) << ini;
		Require(DX12ModRuntimeLoad(path.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload), "load FIFO file sections");
		DX12ModRefreshRuntimeStateAfterReload();
	};
	load();
	const auto setup = [&](List &list) {
		list.list->SetPipelineState(pipeline);
		list.list->SetComputeRootSignature(root);
	};
	const auto run = [&](List &list, const std::wstring &name) {
		DX12ModIaReplacement result;
		std::vector<DX12PendingResourceViewRequest> pending;
		return RunNamedCommandList(device, list.list.Get(), name, &result, &pending) || result.skip;
	};
	List first(wrapped, D3D12_COMMAND_LIST_TYPE_DIRECT), second(wrapped, D3D12_COMMAND_LIST_TYPE_DIRECT);
	List snapshot(wrapped, D3D12_COMMAND_LIST_TYPE_DIRECT), fresh(wrapped, D3D12_COMMAND_LIST_TYPE_DIRECT);
	setup(first);
	setup(second);
	setup(snapshot);
	Require(run(first, L"CommandListProbe"), "FIFO probe records its commands");
	auto *recording = DX12WrapperRuntimeUtils::UnwrapGraphicsCommandList(first.list.Get());
	std::shared_ptr<const DX12TextureView> original, afterReject;
	using Result = DX12NamedTextureResult;
	Require(DX12DrawTextureCaptureUtils::ReadNamedView(device, recording, nullptr, L"ResourceRejected", original) == Result::Resolved &&
		original && original->resource, "the first copy claims the destination quota and publishes its view");
	Require(CommandListRuntimeEffect(L"CommandListRejected", true), "rejected FIFO fixture has a runtime effect");
	Require(!run(first, L"CommandListRejected"), "FIFO copy beyond its limit is rejected");
	Require(DX12DrawTextureCaptureUtils::ReadNamedView(device, recording, nullptr, L"ResourceRejected", afterReject) == Result::Resolved &&
		afterReject && afterReject->resource == original->resource, "the rejected copy leaves the destination view intact");
	std::barrier phase(2);
	std::atomic<unsigned> unrecorded{0};
	const auto record = [&](unsigned worker, List &list) {
		for (unsigned i = 0; i < rounds; ++i) {
			phase.arrive_and_wait();
			const std::string id = suffix(worker, i);
			if (!run(list, L"CommandListRace" + std::wstring(id.begin(), id.end())))
				unrecorded.fetch_add(1, std::memory_order_relaxed);
		}
	};
	std::thread concurrent([&] { record(1, second); });
	record(0, first);
	concurrent.join();
	Require(unrecorded.load(std::memory_order_relaxed) == 0, "both workers recorded every FIFO race entry");
	Check(first.list->Close());
	Check(second.list->Close());
	const UINT64 bytes = names.size() * sizeof(UINT);
	const auto readback = Buffer(device, D3D12_HEAP_TYPE_READBACK, 2 * bytes);
	const auto sample = [&](List &list, UINT64 destination) {
		Require(run(list, L"CustomShaderSampleFifo"), "the FIFO sample shader dispatches");
		const auto output = EnsureLoadedResourceForPreSkin(device, L"ResourceOutputFifo");
		Require(output && output->uavResource, "FIFO sample shader writes its UAV");
		D3D12_RESOURCE_BARRIER barrier{};
		barrier.Transition = {output->uavResource, 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
		list.list->ResourceBarrier(1, &barrier);
		list.list->CopyBufferRegion(readback.Get(), destination, output->uavResource, 0, bytes);
		std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
		list.list->ResourceBarrier(1, &barrier);
		Check(list.list->Close());
	};
	sample(snapshot, 0);
	WriteSinglePixelDds(folder / L"blue.dds", fifoGreen);
	load();
	setup(fresh);
	Require(run(fresh, L"CommandListFresh"), "the reloaded FIFO slot records a new copy");
	sample(fresh, bytes);
	const auto queue = Queue(wrapped, D3D12_COMMAND_LIST_TYPE_DIRECT);
	for (List *list : {&first, &second, &snapshot, &fresh})
		list->Submit(queue.Get());
	Drain(device, queue.Get());
	if (scope == FifoAuditScope::Recording)
		return;
	std::vector<UINT> pixels(2 * names.size());
	const D3D12_RANGE range{0, static_cast<SIZE_T>(2 * bytes)}, noWrites{};
	void *mapped = nullptr;
	Check(readback->Map(0, &range, &mapped));
	memcpy(pixels.data(), mapped, range.End);
	readback->Unmap(0, &noWrites);
	for (size_t i = 0; i < std::size(fifoTextureSamples); ++i) {
		if (pixels[i] != fifoTextureSamples[i].pixel)
			fprintf(stderr, "%s FIFO RGBA %08x expected %08x\n", names[i].c_str(), pixels[i], fifoTextureSamples[i].pixel);
		Require(pixels[i] == fifoTextureSamples[i].pixel, names[i].c_str());
	}
	for (unsigned worker = 0; worker < 2; ++worker)
		for (unsigned i = 0; i < rounds; ++i) {
			const auto value = pixels[std::size(fifoTextureSamples) + rounds * worker + i];
			Require(value == fifoBlue || value == (worker ? fifoGreen : fifoRed),
				"concurrent recordings read their own UID or the missing-key template");
		}
	Require(pixels[names.size() - 1] == fifoRed, "an assignment rejected by the destination quota keeps the original texture");
	Require(pixels[names.size() + 1] == fifoGreen, "F10 releases FIFO ownership and reads the new template");
}
