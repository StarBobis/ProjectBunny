static void TestLegacyBarrierResourceIdentity(ID3D12Device *device)
{
	const auto native = Buffer(device, D3D12_HEAP_TYPE_DEFAULT);
	ComPtr<ID3D12Resource> wrapped = native;
	void *resource = wrapped.Detach();
	Require(DX12Wrapper::WrapD3D12ResourceResult(__uuidof(ID3D12Resource), &resource),
		"wrap a D3D12 resource");
	wrapped.Attach(static_cast<ID3D12Resource *>(resource));
	ComPtr<ID3D12Resource1> resource1;
	if (SUCCEEDED(wrapped.As(&resource1))) {
		Require(DX12Wrapper::UnwrapBarrierResource(static_cast<ID3D12Resource *>(resource1.Get())) == native.Get(),
			"resource interfaces point at the same native resource");
	}

	D3D12_RESOURCE_BARRIER barriers[4]{};
	barriers[0].Transition = {native.Get(), 0, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST};
	barriers[1].Flags = D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY;
	barriers[1].Transition = {wrapped.Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE};
	barriers[2].Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
	barriers[2].Aliasing = {nullptr, wrapped.Get()};
	barriers[3].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
	barriers[3].UAV.pResource = wrapped.Get();
	const auto previous = DX12RecordingVariants::Mask();
	for (const unsigned mask : {0u, 16u, 64u, 64u | 1024u}) {
		DX12RecordingVariants::Set(mask);
		std::vector<D3D12_RESOURCE_BARRIER> scratch;
		const D3D12_RESOURCE_BARRIER *array = nullptr;
		DX12WrapperRuntimeUtils::UnwrapResourceBarrierArray(barriers, 1, &scratch, &array);
		Require(array == barriers && scratch.empty(), "a native-only barrier array stays in place");
		DX12WrapperRuntimeUtils::UnwrapResourceBarrierArray(barriers, 4, &scratch, &array);
		Require(array == scratch.data() && array[0].Transition.pResource == native.Get() &&
			array[1].Transition.pResource == native.Get() && array[1].Flags == barriers[1].Flags &&
			array[1].Transition.StateAfter == barriers[1].Transition.StateAfter &&
			array[2].Aliasing.pResourceBefore == nullptr && array[2].Aliasing.pResourceAfter == native.Get() &&
			array[3].UAV.pResource == native.Get() && barriers[1].Transition.pResource == wrapped.Get(),
			"unwrap legacy transitions, aliasing and UAV barriers in order without mutating the input");
	}
	DX12RecordingVariants::Set(previous);
}

static void ProfileLegacyBarrierRecording(ID3D12Device *device)
{
	constexpr unsigned count = 338;
	constexpr unsigned rounds = 40;
	std::vector<ComPtr<ID3D12Resource>> resources, wrappers;
	std::array<D3D12_RESOURCE_BARRIER, count> nativeCalls{}, wrappedCalls{};
	for (unsigned i = 0; i < count; ++i) {
		auto native = Buffer(device, D3D12_HEAP_TYPE_DEFAULT);
		ComPtr<ID3D12Resource> wrapped = native;
		void *value = wrapped.Detach();
		Require(DX12Wrapper::WrapD3D12ResourceResult(__uuidof(ID3D12Resource), &value), "wrap the benchmark resource");
		wrapped.Attach(static_cast<ID3D12Resource *>(value));
		nativeCalls[i].Transition = {native.Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE};
		wrappedCalls[i].Transition = {wrapped.Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE};
		resources.push_back(std::move(native));
		wrappers.push_back(std::move(wrapped));
	}
	ComPtr<ID3D12Device> proxy = device;
	void *value = proxy.Detach();
	Require(DX12Wrapper::WrapD3D12DeviceResult(__uuidof(ID3D12Device), &value), "wrap the benchmark device");
	proxy.Attach(static_cast<ID3D12Device *>(value));
	List raw(device, D3D12_COMMAND_LIST_TYPE_DIRECT);
	List wrapped(proxy.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
	using ForwardBarrier = DX12CommandListHookSignatures::ResourceBarrier;
	const auto driverBarrier = DX12CommandListHookRegistry::GetCommandListOriginal<ForwardBarrier>(
		raw.list.Get(), DX12CommandListHookSlotTypes::ID3D12GraphicsCommandList::ResourceBarrier,
		DX12CommandListHookState::OrigResourceBarrier, "ResourceBarrier");
	Require(driverBarrier != nullptr, "resolve the original D3D12 barrier entry");
	Check(raw.list->Close());
	Check(wrapped.list->Close());

	const auto median = [](auto samples) {
		std::sort(samples.begin(), samples.end());
		return samples[samples.size() / 2];
	};
	const auto unwrap = [&](const auto &barriers, unsigned mask) {
		DX12RecordingVariants::Set(mask);
		std::array<double, rounds> samples{};
		std::vector<D3D12_RESOURCE_BARRIER> scratch;
		for (double &ms : samples) {
			const auto start = std::chrono::steady_clock::now();
			for (unsigned i = 0; i < count; ++i) {
				const D3D12_RESOURCE_BARRIER *effective = nullptr;
				DX12WrapperRuntimeUtils::UnwrapResourceBarrierArray(&barriers[i], 1, &scratch, &effective);
				if (effective->Transition.pResource != nativeCalls[i].Transition.pResource)
					throw std::runtime_error("benchmark barrier changed its resource identity");
			}
			ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
		}
		return median(samples);
	};
	const auto forward = [&](List &recording, const auto &barriers, bool batch, unsigned mask, ForwardBarrier original = nullptr) {
		DX12RecordingVariants::Set(mask);
		std::array<double, rounds> samples{};
		for (double &ms : samples) {
			Check(recording.allocator->Reset());
			Check(recording.list->Reset(recording.allocator.Get(), nullptr));
			const auto start = std::chrono::steady_clock::now();
			if (batch && original) {
				original(recording.list.Get(), count, barriers.data());
			} else if (original) {
				for (const auto &barrier : barriers)
					original(recording.list.Get(), 1, &barrier);
			} else {
				for (const auto &barrier : barriers)
					recording.list->ResourceBarrier(1, &barrier);
			}
			ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
			Check(recording.list->Close());
		}
		return median(samples);
	};
	const auto previous = DX12RecordingVariants::Mask();
	for (int repeat = 0; repeat < 4; ++repeat) {
		const unsigned first = repeat % 2 ? 64u : 64u | 1024u;
		const unsigned second = first ^ 1024u;
		for (const unsigned mask : {first, second}) {
			const double unwrapMs = unwrap(wrappedCalls, mask);
			const double unwrapNativeMs = unwrap(nativeCalls, mask);
			const double proxyMs = forward(wrapped, wrappedCalls, false, mask);
			printf("barriers=%u mask=%u unwrap_ms=%.4f unwrap_native_ms=%.4f proxy_ms=%.4f\n",
				count, mask, unwrapMs, unwrapNativeMs, proxyMs);
		}
		printf("barriers=%u native_separate_ms=%.4f native_batch_ms=%.4f\n",
			count, forward(raw, nativeCalls, false, 64, driverBarrier), forward(raw, nativeCalls, true, 64, driverBarrier));
	}
	DX12RecordingVariants::Set(previous);
}
