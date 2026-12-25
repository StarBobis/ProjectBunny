// Graphics command list wrapper (draw/dispatch hook forwarding).
// Split from DX12Wrapper.cpp; COM wrapper class definitions (inline).
#pragma once

#include "Config/DX12ShaderDirectory.h"
#include "Runtime/DX12McpReadback.h"
#include "Runtime/DX12GpuTimeline.h"
#include "Runtime/DX12SkinProbe.h"
#include "ModRuntime/DX12CustomCompute.h"
#include "ModRuntime/DX12ClearCommandLists.h"

#include "DX12WrapperCore.h"
#include "Tracking/DX12SubmittedTextureLayouts.h"
#include "Tracking/DX12CommandBufferReadback.h"
#include <cstring>

namespace DX12WrapperDetail
{

class GraphicsCommandListWrapper final : public ID3D12GraphicsCommandList10, public WrapperBase
	{
	public:
		template <typename Interface>
		class CachedCommandListInterface
		{
		public:
			Interface *pointer = nullptr;
			HRESULT result = E_NOINTERFACE;
			bool queried = false;
		};

		explicit GraphicsCommandListWrapper(ID3D12GraphicsCommandList *commandList)
			: WrapperBase(commandList), mCommandListType(commandList->GetType())
		{
			mCommandList = commandList;
			if (!interfaceTable.load(std::memory_order_relaxed))
				interfaceTable.store(GetInterfaceTable(static_cast<ID3D12CommandList *>(this)), std::memory_order_release);
			mRuntimeState.isBundle = (mCommandListType == D3D12_COMMAND_LIST_TYPE_BUNDLE);
			mTextureLayouts.Attach(commandList);
		// Embed RuntimeState in the wrapper for O(1) access, as DX11 does.
		mRuntimeState.callNumbers.emplace();
		DX12CommandListRuntime::RegisterDirectState(commandList, &mRuntimeState);
		mRuntimeState.streamOutputTracked = true;
		ResetStencilRefs();
		// Cache device pointer once at construction to eliminate per-draw QI.
		commandList->GetDevice(IID_PPV_ARGS(&mRuntimeState.device));
			RegisterWrapperPointer(static_cast<ID3D12Object*>(this));
			RegisterWrapperPointer(static_cast<ID3D12DeviceChild*>(this));
			RegisterWrapperPointer(static_cast<ID3D12CommandList*>(this));
			RegisterWrapperPointer(static_cast<ID3D12GraphicsCommandList*>(this));
			RegisterWrapperPointer(static_cast<ID3D12GraphicsCommandList1*>(this));
			RegisterWrapperPointer(static_cast<ID3D12GraphicsCommandList2*>(this));
			RegisterWrapperPointer(static_cast<ID3D12GraphicsCommandList3*>(this));
			RegisterWrapperPointer(static_cast<ID3D12GraphicsCommandList4*>(this));
			RegisterWrapperPointer(static_cast<ID3D12GraphicsCommandList5*>(this));
			RegisterWrapperPointer(static_cast<ID3D12GraphicsCommandList6*>(this));
			RegisterWrapperPointer(static_cast<ID3D12GraphicsCommandList7*>(this));
			RegisterWrapperPointer(static_cast<ID3D12GraphicsCommandList8*>(this));
			RegisterWrapperPointer(static_cast<ID3D12GraphicsCommandList9*>(this));
			RegisterWrapperPointer(static_cast<ID3D12GraphicsCommandList10*>(this));

		// Resolve pre-hook original function pointers to bypass vtable hooks.
		// Eliminates double interception: wrapper callbacks call originals
		// directly instead of going through hooked vtable -> second hook cycle.
		// Resolve hot vtable slots in one batch and populate the L2 cache.
		// Only the first call reaches the global registry for a vtable.
		// This removes repeated vtable walks and registry lookups.
		{
			static const UINT kHotSlots[] = {
				DX12CommandListHookSlotTypes::ID3D12GraphicsCommandList::DrawInstanced,
				DX12CommandListHookSlotTypes::ID3D12GraphicsCommandList::DrawIndexedInstanced,
				DX12CommandListHookSlotTypes::ID3D12GraphicsCommandList::Dispatch,
				DX12CommandListHookSlotTypes::ID3D12GraphicsCommandList::IaSetPrimitiveTopology,
				DX12CommandListHookSlotTypes::ID3D12GraphicsCommandList::SetPipelineState,
				DX12CommandListHookSlotTypes::ID3D12GraphicsCommandList::ResourceBarrier,
				DX12CommandListHookSlotTypes::ID3D12GraphicsCommandList::SetDescriptorHeaps,
				DX12CommandListHookSlotTypes::ID3D12GraphicsCommandList::SetComputeRootSignature,
				DX12CommandListHookSlotTypes::ID3D12GraphicsCommandList::SetGraphicsRootSignature,
				DX12CommandListHookSlotTypes::ID3D12GraphicsCommandList::SetComputeRootDescriptorTable,
				DX12CommandListHookSlotTypes::ID3D12GraphicsCommandList::SetGraphicsRootDescriptorTable,
				DX12CommandListHookSlotTypes::ID3D12GraphicsCommandList::SetComputeRoot32BitConstant,
				DX12CommandListHookSlotTypes::ID3D12GraphicsCommandList::SetGraphicsRoot32BitConstant,
				DX12CommandListHookSlotTypes::ID3D12GraphicsCommandList::SetComputeRoot32BitConstants,
				DX12CommandListHookSlotTypes::ID3D12GraphicsCommandList::SetGraphicsRoot32BitConstants,
				DX12CommandListHookSlotTypes::ID3D12GraphicsCommandList::SetComputeRootConstantBufferView,
				DX12CommandListHookSlotTypes::ID3D12GraphicsCommandList::SetGraphicsRootConstantBufferView,
				DX12CommandListHookSlotTypes::ID3D12GraphicsCommandList::SetComputeRootShaderResourceView,
				DX12CommandListHookSlotTypes::ID3D12GraphicsCommandList::SetGraphicsRootShaderResourceView,
				DX12CommandListHookSlotTypes::ID3D12GraphicsCommandList::SetComputeRootUnorderedAccessView,
				DX12CommandListHookSlotTypes::ID3D12GraphicsCommandList::SetGraphicsRootUnorderedAccessView,
				DX12CommandListHookSlotTypes::ID3D12GraphicsCommandList::IaSetIndexBuffer,
				DX12CommandListHookSlotTypes::ID3D12GraphicsCommandList::IaSetVertexBuffers,
				DX12CommandListHookSlotTypes::ID3D12GraphicsCommandList::ExecuteIndirect,
			};
			DX12OriginalFunctionRegistry::BulkResolveVtableSlots(
				static_cast<void*>(commandList),
				kHotSlots,
				ARRAYSIZE(kHotSlots),
				DX12CommandListHookState::CommandListOriginals,
				ARRAYSIZE(DX12CommandListHookState::CommandListOriginals),
				&DX12CommandListHookState::VtableBaseCache);
		}

		mOrigDrawInstanced = ResolveOriginalDrawInstanced();
		mOrigDrawIndexedInstanced = ResolveOriginalDrawIndexedInstanced();
		mOrigDispatch = ResolveOriginalDispatch();
		mOrigIASetPrimitiveTopology = ResolveOriginalIASetPrimitiveTopology();
		mOrigSetPipelineState = ResolveOriginalSetPipelineState();
		mOrigResourceBarrier = ResolveOriginalResourceBarrier();
		mOrigSetDescriptorHeaps = ResolveOriginalSetDescriptorHeaps();
		mOrigSetComputeRootSignature = ResolveOriginalSetComputeRootSignature();
		mOrigSetGraphicsRootSignature = ResolveOriginalSetGraphicsRootSignature();
		mOrigSetComputeRootDescriptorTable = ResolveOriginalSetComputeRootDescriptorTable();
		mOrigSetGraphicsRootDescriptorTable = ResolveOriginalSetGraphicsRootDescriptorTable();
		mOrigSetComputeRoot32BitConstant = ResolveOriginalSetComputeRoot32BitConstant();
		mOrigSetGraphicsRoot32BitConstant = ResolveOriginalSetGraphicsRoot32BitConstant();
		mOrigSetComputeRoot32BitConstants = ResolveOriginalSetComputeRoot32BitConstants();
		mOrigSetGraphicsRoot32BitConstants = ResolveOriginalSetGraphicsRoot32BitConstants();
		mOrigSetComputeRootConstantBufferView = ResolveOriginalSetComputeRootConstantBufferView();
		mOrigSetGraphicsRootConstantBufferView = ResolveOriginalSetGraphicsRootConstantBufferView();
		mOrigSetComputeRootShaderResourceView = ResolveOriginalSetComputeRootShaderResourceView();
		mOrigSetGraphicsRootShaderResourceView = ResolveOriginalSetGraphicsRootShaderResourceView();
		mOrigSetComputeRootUnorderedAccessView = ResolveOriginalSetComputeRootUnorderedAccessView();
		mOrigSetGraphicsRootUnorderedAccessView = ResolveOriginalSetGraphicsRootUnorderedAccessView();
		mOrigIASetIndexBuffer = ResolveOriginalIASetIndexBuffer();
		mOrigIASetVertexBuffers = ResolveOriginalIASetVertexBuffers();
		mOrigExecuteIndirect = ResolveOriginalExecuteIndirect();

		DX12_LOG("DX12Wrapper",
			"kind=graphics_command_list,stage=create,wrapper=%p,object=%p",
			this, commandList);
	}

	~GraphicsCommandListWrapper()
	{
		ReleaseCachedCommandListInterface(&mCommandList1Interface);
		ReleaseCachedCommandListInterface(&mCommandList2Interface);
		ReleaseCachedCommandListInterface(&mCommandList3Interface);
		ReleaseCachedCommandListInterface(&mCommandList4Interface);
		ReleaseCachedCommandListInterface(&mCommandList5Interface);
		ReleaseCachedCommandListInterface(&mCommandList6Interface);
		ReleaseCachedCommandListInterface(&mCommandList7Interface);
		ReleaseCachedCommandListInterface(&mCommandList8Interface);
		ReleaseCachedCommandListInterface(&mCommandList9Interface);
		ReleaseCachedCommandListInterface(&mCommandList10Interface);
		if (mCommandList) {
			DX12ReadbackForgetRecording(mCommandList);
			DX12DHashForgetCommandList(mCommandList);
			DX12CommandListLifecycle::Unregister(mCommandList);
			DX12CommandListRuntime::UnregisterDirectState(mCommandList);
		}
		if (mRuntimeState.device) {
			DX12_LOG("DX12Wrapper",
				"kind=graphics_command_list,stage=release_cached_device,wrapper=%p,object=%p,device=%p",
				this, mCommandList, mRuntimeState.device);
			mRuntimeState.device->Release();
			mRuntimeState.device = nullptr;
		}
	}

	DX12CommandListHookSignatures::DrawInstanced ResolveOriginalDrawInstanced()
	{
		return DX12CommandListHookRegistry::GetCommandListOriginal<
			DX12CommandListHookSignatures::DrawInstanced>(
			mCommandList,
			DX12CommandListHookSlotTypes::ID3D12GraphicsCommandList::DrawInstanced,
			DX12CommandListHookState::OrigDrawInstanced,
			"DrawInstanced");
	}

	DX12CommandListHookSignatures::DrawIndexedInstanced ResolveOriginalDrawIndexedInstanced()
	{
		return DX12CommandListHookRegistry::GetCommandListOriginal<
			DX12CommandListHookSignatures::DrawIndexedInstanced>(
			mCommandList,
			DX12CommandListHookSlotTypes::ID3D12GraphicsCommandList::DrawIndexedInstanced,
			DX12CommandListHookState::OrigDrawIndexedInstanced,
			"DrawIndexedInstanced");
	}

	DX12CommandListHookSignatures::Dispatch ResolveOriginalDispatch()
	{
		return DX12CommandListHookRegistry::GetCommandListOriginal<
			DX12CommandListHookSignatures::Dispatch>(
			mCommandList,
			DX12CommandListHookSlotTypes::ID3D12GraphicsCommandList::Dispatch,
			DX12CommandListHookState::OrigDispatch,
			"Dispatch");
	}

	DX12CommandListHookSignatures::IaSetPrimitiveTopology ResolveOriginalIASetPrimitiveTopology()
	{
		return DX12CommandListHookRegistry::GetCommandListOriginal<
			DX12CommandListHookSignatures::IaSetPrimitiveTopology>(
			mCommandList,
			DX12CommandListHookSlotTypes::ID3D12GraphicsCommandList::IaSetPrimitiveTopology,
			DX12CommandListHookState::OrigIASetPrimitiveTopology,
			"IASetPrimitiveTopology");
	}

	DX12CommandListHookSignatures::SetPipelineState ResolveOriginalSetPipelineState()
	{
		return DX12CommandListHookRegistry::GetCommandListOriginal<
			DX12CommandListHookSignatures::SetPipelineState>(
			mCommandList,
			DX12CommandListHookSlotTypes::ID3D12GraphicsCommandList::SetPipelineState,
			DX12CommandListHookState::OrigSetPipelineState,
			"SetPipelineState");
	}

	DX12CommandListHookSignatures::ResourceBarrier ResolveOriginalResourceBarrier()
	{
		return DX12CommandListHookRegistry::GetCommandListOriginal<
			DX12CommandListHookSignatures::ResourceBarrier>(
			mCommandList,
			DX12CommandListHookSlotTypes::ID3D12GraphicsCommandList::ResourceBarrier,
			DX12CommandListHookState::OrigResourceBarrier,
			"ResourceBarrier");
	}

	DX12CommandListHookSignatures::SetDescriptorHeaps ResolveOriginalSetDescriptorHeaps()
	{
		return DX12CommandListHookRegistry::GetCommandListOriginal<
			DX12CommandListHookSignatures::SetDescriptorHeaps>(
			mCommandList,
			DX12CommandListHookSlotTypes::ID3D12GraphicsCommandList::SetDescriptorHeaps,
			DX12CommandListHookState::OrigSetDescriptorHeaps,
			"SetDescriptorHeaps");
	}

	DX12CommandListHookSignatures::SetRootSignature ResolveOriginalSetComputeRootSignature()
	{
		return DX12CommandListHookRegistry::GetCommandListOriginal<DX12CommandListHookSignatures::SetRootSignature>(
			mCommandList, DX12CommandListHookSlotTypes::ID3D12GraphicsCommandList::SetComputeRootSignature,
			DX12CommandListHookState::OrigSetComputeRootSignature, "SetComputeRootSignature");
	}

	DX12CommandListHookSignatures::SetRootSignature ResolveOriginalSetGraphicsRootSignature()
	{
		return DX12CommandListHookRegistry::GetCommandListOriginal<DX12CommandListHookSignatures::SetRootSignature>(
			mCommandList, DX12CommandListHookSlotTypes::ID3D12GraphicsCommandList::SetGraphicsRootSignature,
			DX12CommandListHookState::OrigSetGraphicsRootSignature, "SetGraphicsRootSignature");
	}

	DX12CommandListHookSignatures::SetRootDescriptorTable ResolveOriginalSetComputeRootDescriptorTable()
	{
		return DX12CommandListHookRegistry::GetCommandListOriginal<DX12CommandListHookSignatures::SetRootDescriptorTable>(
			mCommandList, DX12CommandListHookSlotTypes::ID3D12GraphicsCommandList::SetComputeRootDescriptorTable,
			DX12CommandListHookState::OrigSetComputeRootDescriptorTable, "SetComputeRootDescriptorTable");
	}

	DX12CommandListHookSignatures::SetRootDescriptorTable ResolveOriginalSetGraphicsRootDescriptorTable()
	{
		return DX12CommandListHookRegistry::GetCommandListOriginal<DX12CommandListHookSignatures::SetRootDescriptorTable>(
			mCommandList, DX12CommandListHookSlotTypes::ID3D12GraphicsCommandList::SetGraphicsRootDescriptorTable,
			DX12CommandListHookState::OrigSetGraphicsRootDescriptorTable, "SetGraphicsRootDescriptorTable");
	}

	DX12CommandListHookSignatures::SetRoot32BitConstant ResolveOriginalSetComputeRoot32BitConstant()
	{
		return DX12CommandListHookRegistry::GetCommandListOriginal<
			DX12CommandListHookSignatures::SetRoot32BitConstant>(
			mCommandList,
			DX12CommandListHookSlotTypes::ID3D12GraphicsCommandList::SetComputeRoot32BitConstant,
			DX12CommandListHookState::OrigSetComputeRoot32BitConstant,
			"SetComputeRoot32BitConstant");
	}

	DX12CommandListHookSignatures::SetRoot32BitConstant ResolveOriginalSetGraphicsRoot32BitConstant()
	{
		return DX12CommandListHookRegistry::GetCommandListOriginal<
			DX12CommandListHookSignatures::SetRoot32BitConstant>(
			mCommandList,
			DX12CommandListHookSlotTypes::ID3D12GraphicsCommandList::SetGraphicsRoot32BitConstant,
			DX12CommandListHookState::OrigSetGraphicsRoot32BitConstant,
			"SetGraphicsRoot32BitConstant");
	}

	DX12CommandListHookSignatures::SetRoot32BitConstants ResolveOriginalSetComputeRoot32BitConstants()
	{
		return DX12CommandListHookRegistry::GetCommandListOriginal<
			DX12CommandListHookSignatures::SetRoot32BitConstants>(
			mCommandList,
			DX12CommandListHookSlotTypes::ID3D12GraphicsCommandList::SetComputeRoot32BitConstants,
			DX12CommandListHookState::OrigSetComputeRoot32BitConstants,
			"SetComputeRoot32BitConstants");
	}

	DX12CommandListHookSignatures::SetRoot32BitConstants ResolveOriginalSetGraphicsRoot32BitConstants()
	{
		return DX12CommandListHookRegistry::GetCommandListOriginal<
			DX12CommandListHookSignatures::SetRoot32BitConstants>(
			mCommandList,
			DX12CommandListHookSlotTypes::ID3D12GraphicsCommandList::SetGraphicsRoot32BitConstants,
			DX12CommandListHookState::OrigSetGraphicsRoot32BitConstants,
			"SetGraphicsRoot32BitConstants");
	}

	DX12CommandListHookSignatures::SetRootGpuVa ResolveOriginalSetComputeRootConstantBufferView()
	{
		return DX12CommandListHookRegistry::GetCommandListOriginal<
			DX12CommandListHookSignatures::SetRootGpuVa>(
			mCommandList,
			DX12CommandListHookSlotTypes::ID3D12GraphicsCommandList::SetComputeRootConstantBufferView,
			DX12CommandListHookState::OrigSetComputeRootConstantBufferView,
			"SetComputeRootConstantBufferView");
	}

	DX12CommandListHookSignatures::SetRootGpuVa ResolveOriginalSetGraphicsRootConstantBufferView()
	{
		return DX12CommandListHookRegistry::GetCommandListOriginal<
			DX12CommandListHookSignatures::SetRootGpuVa>(
			mCommandList,
			DX12CommandListHookSlotTypes::ID3D12GraphicsCommandList::SetGraphicsRootConstantBufferView,
			DX12CommandListHookState::OrigSetGraphicsRootConstantBufferView,
			"SetGraphicsRootConstantBufferView");
	}

	DX12CommandListHookSignatures::SetRootGpuVa ResolveOriginalSetComputeRootShaderResourceView()
	{
		return DX12CommandListHookRegistry::GetCommandListOriginal<
			DX12CommandListHookSignatures::SetRootGpuVa>(
			mCommandList,
			DX12CommandListHookSlotTypes::ID3D12GraphicsCommandList::SetComputeRootShaderResourceView,
			DX12CommandListHookState::OrigSetComputeRootShaderResourceView,
			"SetComputeRootShaderResourceView");
	}

	DX12CommandListHookSignatures::SetRootGpuVa ResolveOriginalSetGraphicsRootShaderResourceView()
	{
		return DX12CommandListHookRegistry::GetCommandListOriginal<
			DX12CommandListHookSignatures::SetRootGpuVa>(
			mCommandList,
			DX12CommandListHookSlotTypes::ID3D12GraphicsCommandList::SetGraphicsRootShaderResourceView,
			DX12CommandListHookState::OrigSetGraphicsRootShaderResourceView,
			"SetGraphicsRootShaderResourceView");
	}

	DX12CommandListHookSignatures::SetRootGpuVa ResolveOriginalSetComputeRootUnorderedAccessView()
	{
		return DX12CommandListHookRegistry::GetCommandListOriginal<
			DX12CommandListHookSignatures::SetRootGpuVa>(
			mCommandList,
			DX12CommandListHookSlotTypes::ID3D12GraphicsCommandList::SetComputeRootUnorderedAccessView,
			DX12CommandListHookState::OrigSetComputeRootUnorderedAccessView,
			"SetComputeRootUnorderedAccessView");
	}

	DX12CommandListHookSignatures::SetRootGpuVa ResolveOriginalSetGraphicsRootUnorderedAccessView()
	{
		return DX12CommandListHookRegistry::GetCommandListOriginal<
			DX12CommandListHookSignatures::SetRootGpuVa>(
			mCommandList,
			DX12CommandListHookSlotTypes::ID3D12GraphicsCommandList::SetGraphicsRootUnorderedAccessView,
			DX12CommandListHookState::OrigSetGraphicsRootUnorderedAccessView,
			"SetGraphicsRootUnorderedAccessView");
	}

	DX12CommandListHookSignatures::IaSetIndexBuffer ResolveOriginalIASetIndexBuffer()
	{
		return DX12CommandListHookRegistry::GetCommandListOriginal<
			DX12CommandListHookSignatures::IaSetIndexBuffer>(
			mCommandList,
			DX12CommandListHookSlotTypes::ID3D12GraphicsCommandList::IaSetIndexBuffer,
			DX12CommandListHookState::OrigIASetIndexBuffer,
			"IASetIndexBuffer");
	}

	DX12CommandListHookSignatures::IaSetVertexBuffers ResolveOriginalIASetVertexBuffers()
	{
		return DX12CommandListHookRegistry::GetCommandListOriginal<
			DX12CommandListHookSignatures::IaSetVertexBuffers>(
			mCommandList,
			DX12CommandListHookSlotTypes::ID3D12GraphicsCommandList::IaSetVertexBuffers,
			DX12CommandListHookState::OrigIASetVertexBuffers,
			"IASetVertexBuffers");
	}

	DX12CommandListHookSignatures::ExecuteIndirect ResolveOriginalExecuteIndirect()
	{
		return DX12CommandListHookRegistry::GetCommandListOriginal<
			DX12CommandListHookSignatures::ExecuteIndirect>(
			mCommandList,
			DX12CommandListHookSlotTypes::ID3D12GraphicsCommandList::ExecuteIndirect,
			DX12CommandListHookState::OrigExecuteIndirect,
			"ExecuteIndirect");
	}

		template <typename Interface>
		Interface *GetCachedCommandListInterface(
			CachedCommandListInterface<Interface> *cached)
		{
			// Internal forwarding only: the wrapper owns this cached
			// reference for its whole lifetime, so no AddRef is needed.
			if (!cached->queried) {
				cached->queried = true;
				cached->result = mCommandList->QueryInterface(
					__uuidof(Interface),
					reinterpret_cast<void**>(&cached->pointer));
			}
			if (FAILED(cached->result))
				return nullptr;
			return cached->pointer;
		}

		template <typename Interface>
		static void ReleaseCachedCommandListInterface(
			CachedCommandListInterface<Interface> *cached)
		{
			if (cached->pointer) {
				cached->pointer->Release();
				cached->pointer = nullptr;
			}
		}

		ID3D12GraphicsCommandList1 *CommandList1Raw()
		{
			return GetCachedCommandListInterface(&mCommandList1Interface);
		}

		ID3D12GraphicsCommandList2 *CommandList2Raw()
		{
			return GetCachedCommandListInterface(&mCommandList2Interface);
		}

		ID3D12GraphicsCommandList3 *CommandList3Raw()
		{
			return GetCachedCommandListInterface(&mCommandList3Interface);
		}

		ID3D12GraphicsCommandList4 *CommandList4Raw()
		{
			return GetCachedCommandListInterface(&mCommandList4Interface);
		}

		ID3D12GraphicsCommandList5 *CommandList5Raw()
		{
			return GetCachedCommandListInterface(&mCommandList5Interface);
		}

		ID3D12GraphicsCommandList6 *CommandList6Raw()
		{
			return GetCachedCommandListInterface(&mCommandList6Interface);
		}

		ID3D12GraphicsCommandList7 *CommandList7Raw()
		{
			return GetCachedCommandListInterface(&mCommandList7Interface);
		}

		ID3D12GraphicsCommandList8 *CommandList8Raw()
		{
			return GetCachedCommandListInterface(&mCommandList8Interface);
		}

		ID3D12GraphicsCommandList9 *CommandList9Raw()
		{
			return GetCachedCommandListInterface(&mCommandList9Interface);
		}

		ID3D12GraphicsCommandList10 *CommandList10Raw()
		{
			return GetCachedCommandListInterface(&mCommandList10Interface);
		}

		void *GetGraphicsCommandListWrapperInterface(REFIID riid)
		{
			if (IsEqualIID(riid, __uuidof(IUnknown)) ||
				IsEqualIID(riid, __uuidof(ID3D12GraphicsCommandList10)))
				return static_cast<ID3D12GraphicsCommandList10*>(this);
			if (IsEqualIID(riid, __uuidof(ID3D12GraphicsCommandList9)))
				return static_cast<ID3D12GraphicsCommandList9*>(this);
			if (IsEqualIID(riid, __uuidof(ID3D12GraphicsCommandList8)))
				return static_cast<ID3D12GraphicsCommandList8*>(this);
			if (IsEqualIID(riid, __uuidof(ID3D12GraphicsCommandList7)))
				return static_cast<ID3D12GraphicsCommandList7*>(this);
			if (IsEqualIID(riid, __uuidof(ID3D12GraphicsCommandList6)))
				return static_cast<ID3D12GraphicsCommandList6*>(this);
			if (IsEqualIID(riid, __uuidof(ID3D12GraphicsCommandList5)))
				return static_cast<ID3D12GraphicsCommandList5*>(this);
			if (IsEqualIID(riid, __uuidof(ID3D12GraphicsCommandList4)))
				return static_cast<ID3D12GraphicsCommandList4*>(this);
			if (IsEqualIID(riid, __uuidof(ID3D12GraphicsCommandList3)))
				return static_cast<ID3D12GraphicsCommandList3*>(this);
			if (IsEqualIID(riid, __uuidof(ID3D12GraphicsCommandList2)))
				return static_cast<ID3D12GraphicsCommandList2*>(this);
			if (IsEqualIID(riid, __uuidof(ID3D12GraphicsCommandList1)))
				return static_cast<ID3D12GraphicsCommandList1*>(this);
			if (IsEqualIID(riid, __uuidof(ID3D12GraphicsCommandList)))
				return static_cast<ID3D12GraphicsCommandList*>(this);
			if (IsEqualIID(riid, __uuidof(ID3D12CommandList)))
				return static_cast<ID3D12CommandList*>(this);
			if (IsEqualIID(riid, __uuidof(ID3D12DeviceChild)))
				return static_cast<ID3D12DeviceChild*>(this);
			if (IsEqualIID(riid, __uuidof(ID3D12Object)))
				return static_cast<ID3D12Object*>(this);
			return nullptr;
		}

		HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppvObject) override
		{
			if (!ppvObject)
				return E_POINTER;
			*ppvObject = nullptr;

			if (IsEqualIID(riid, __uuidof(IUnknown)) || IsSupportedWrapperIid(mCommandList, riid, IsD3D12GraphicsCommandListWrapperIid)) {
				*ppvObject = GetGraphicsCommandListWrapperInterface(riid);
				if (*ppvObject) {
					AddRef();
					return S_OK;
				}
			}

			HRESULT hr = mCommandList->QueryInterface(riid, ppvObject);
			if (SUCCEEDED(hr))
				TryWrapKnownD3D12Result(riid, ppvObject);
			return hr;
		}

		ULONG STDMETHODCALLTYPE AddRef() override
		{
			return static_cast<ULONG>(++mRefCount);
		}

		ULONG STDMETHODCALLTYPE Release() override
		{
			return ReleaseWithRegistry(mRefCount);
		}

		HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID guid, UINT *pDataSize, void *pData) override
		{
			return mCommandList->GetPrivateData(guid, pDataSize, pData);
		}

		HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID guid, UINT DataSize, const void *pData) override
		{
			return mCommandList->SetPrivateData(guid, DataSize, pData);
		}

		HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID guid, const IUnknown *pData) override
		{
			return mCommandList->SetPrivateDataInterface(guid, pData);
		}

		HRESULT STDMETHODCALLTYPE SetName(LPCWSTR Name) override
		{
			return mCommandList->SetName(Name);
		}

		HRESULT STDMETHODCALLTYPE GetDevice(REFIID riid, void **ppvDevice) override
		{
			HRESULT hr = mCommandList->GetDevice(riid, ppvDevice);
			if (SUCCEEDED(hr))
				DX12Wrapper::WrapD3D12DeviceResult(riid, ppvDevice);
			return hr;
		}

		D3D12_COMMAND_LIST_TYPE STDMETHODCALLTYPE GetType() override
		{
			return mCommandList->GetType();
		}

		void ClearDeferredOmPassTracking()
		{
			mRuntimeState.omColorTargetCount = 0;
			mRuntimeState.omRtvs = {};
			mRuntimeState.omDsv = {};
			mRuntimeState.deferredPassResourcesResolved = false;
			mRuntimeState.deferredPassRtvResources = {};
			mRuntimeState.deferredPassDsvResource = nullptr;
		}

		void FlushDeferredRenderPassDraws(const char *reason)
		{
			if (mRuntimeState.deferredRenderPassDraws.empty())
				return;
			static std::atomic<unsigned> sFlushLogCount{0};
			if (sFlushLogCount.fetch_add(1, std::memory_order_relaxed) < 20) {
				DX12_LOG_DEBUG("DX12DeferredPassFlush",
					"reason=%s,draws=%zu,inRP=%d,omRT=%u,rtv0=%p,dsv=%p",
					reason ? reason : "?", mRuntimeState.deferredRenderPassDraws.size(),
					mRuntimeState.inRenderPass ? 1 : 0, mRuntimeState.omColorTargetCount,
					mRuntimeState.deferredPassRtvResources[0], mRuntimeState.deferredPassDsvResource);
			}
			DX12ModFlushDrawSrvReplacement(mCommandList);
			ID3D12DescriptorHeap *savedCbvHeap = DX12WrapperRuntimeUtils::UnwrapDescriptorHeap(mRuntimeState.cbvSrvUavHeap);
			ID3D12DescriptorHeap *savedSampHeap = DX12WrapperRuntimeUtils::UnwrapDescriptorHeap(mRuntimeState.samplerHeap);
			ID3D12RootSignature *savedRootSig = DX12WrapperRuntimeUtils::UnwrapRootSignature(mRuntimeState.graphicsRootSignature);
			const UINT64 savedTableMask = mRuntimeState.graphicsRootTableValidMask;
			std::array<D3D12_GPU_DESCRIPTOR_HANDLE, MaxRootParameters> savedRootTables{};
			for (UINT r = 0; r < MaxRootParameters; ++r) {
				if (savedTableMask & (UINT64{1} << r))
					savedRootTables[r] = mRuntimeState.graphicsRootTables[r].baseDescriptor;
			}
			auto deferred = std::move(mRuntimeState.deferredRenderPassDraws);
			mRuntimeState.deferredRenderPassDraws.clear();
			DX12InternalReplayScope replay;
			for (auto &fn : deferred) {
				if (fn)
					fn(mCommandList);
			}
			// Restore live shadowed graphics state before ending/leaving the pass
			// so subsequent commands on this list see unmodified game state.
			ID3D12DescriptorHeap *heaps[2] = {};
			UINT heapCount = 0;
			if (savedCbvHeap)
				heaps[heapCount++] = savedCbvHeap;
			if (savedSampHeap)
				heaps[heapCount++] = savedSampHeap;
			if (heapCount > 0)
				mCommandList->SetDescriptorHeaps(heapCount, heaps);
			if (savedRootSig) {
				mCommandList->SetGraphicsRootSignature(savedRootSig);
				DX12RootSignatureSummary rsSummary;
				const bool hasSummary = DX12GetRootSignatureSummary(savedRootSig, &rsSummary) && rsSummary.parsed;
				for (UINT r = 0; r < MaxRootParameters; ++r) {
					if ((savedTableMask & (UINT64{1} << r)) && savedRootTables[r].ptr) {
						bool ok = true;
						if (hasSummary) {
							if (r >= rsSummary.parameters.size() ||
								rsSummary.parameters[r].parameterType != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) {
								ok = false;
							} else {
								const auto &ranges = rsSummary.parameters[r].ranges;
								const bool isSampler = !ranges.empty() && ranges[0].rangeType == D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
								if (isSampler ? (savedSampHeap == nullptr) : (savedCbvHeap == nullptr))
									ok = false;
							}
						} else if (!savedCbvHeap && !savedSampHeap) {
							ok = false;
						}
						if (ok)
							mCommandList->SetGraphicsRootDescriptorTable(r, savedRootTables[r]);
					}
					if (mRuntimeState.graphicsRootDescriptorValidMask & (UINT64{1} << r)) {
						const auto &d = mRuntimeState.graphicsRootDescriptors[r];
						const bool paramOk = !hasSummary ||
							(r < rsSummary.parameters.size() &&
							 rsSummary.parameters[r].parameterType == static_cast<UINT>(d.type));
						if (paramOk) {
							if (d.type == D3D12_ROOT_PARAMETER_TYPE_CBV)
								mCommandList->SetGraphicsRootConstantBufferView(r, d.address);
							else if (d.type == D3D12_ROOT_PARAMETER_TYPE_SRV)
								mCommandList->SetGraphicsRootShaderResourceView(r, d.address);
							else if (d.type == D3D12_ROOT_PARAMETER_TYPE_UAV)
								mCommandList->SetGraphicsRootUnorderedAccessView(r, d.address);
						}
					}
					if (mRuntimeState.graphicsRootConstantValidMask & (UINT64{1} << r)) {
						const auto &c = mRuntimeState.graphicsRootConstants[r];
						const bool paramOk = !hasSummary ||
							(r < rsSummary.parameters.size() &&
							 rsSummary.parameters[r].parameterType == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS);
						if (paramOk) {
							UINT maxWords = (std::min<UINT>)(c.maxSet, 64u);
							if (hasSummary)
								maxWords = (std::min<UINT>)(maxWords, rsSummary.parameters[r].num32BitValues);
							for (UINT w = 0; w < maxWords; ++w) {
								if (c.valueValid[w])
									mCommandList->SetGraphicsRoot32BitConstant(r, c.values[w], w);
							}
						}
					}
				}
			}
			if (ID3D12PipelineState *pso = DX12WrapperRuntimeUtils::UnwrapPipelineState(mRuntimeState.BoundPipeline()))
				mCommandList->SetPipelineState(pso);
			mCommandList->OMSetBlendFactor(mRuntimeState.blendFactor.data());
			if (mRuntimeState.stencilRefs) {
				if ((*mRuntimeState.stencilRefs)[0] != (*mRuntimeState.stencilRefs)[1]) {
					if (ID3D12GraphicsCommandList8 *list8 = CommandList8Raw())
						list8->OMSetFrontAndBackStencilRef((*mRuntimeState.stencilRefs)[0], (*mRuntimeState.stencilRefs)[1]);
					else
						mCommandList->OMSetStencilRef((*mRuntimeState.stencilRefs)[0]);
				} else {
					mCommandList->OMSetStencilRef((*mRuntimeState.stencilRefs)[0]);
				}
			}
			if (mRuntimeState.viewportCount > 0)
				mCommandList->RSSetViewports(mRuntimeState.viewportCount, mRuntimeState.viewports);
			if (mRuntimeState.scissorRectCount > 0) {
				if (DX12HotPathState::rasterizerDisableScissor.load(std::memory_order_relaxed)) {
					const UINT scCount = (std::min)(mRuntimeState.scissorRectCount,
						static_cast<UINT>(D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE));
					std::array<D3D12_RECT, D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE> wide{};
					for (UINT i = 0; i < scCount; ++i)
						wide[i] = { 0, 0, D3D12_VIEWPORT_BOUNDS_MAX, D3D12_VIEWPORT_BOUNDS_MAX };
					mCommandList->RSSetScissorRects(scCount, wide.data());
				} else {
					mCommandList->RSSetScissorRects(mRuntimeState.scissorRectCount, mRuntimeState.scissorRects);
				}
			}
			if (mRuntimeState.ia.primitiveTopology != D3D_PRIMITIVE_TOPOLOGY_UNDEFINED)
				mCommandList->IASetPrimitiveTopology(mRuntimeState.ia.primitiveTopology);
			if (mRuntimeState.ia.hasIndexBuffer)
				mCommandList->IASetIndexBuffer(&mRuntimeState.ia.indexBuffer);
			for (UINT s = 0; s < 32; ++s) {
				if (mRuntimeState.ia.hasVertexBuffer[s])
					mCommandList->IASetVertexBuffers(s, 1, &mRuntimeState.ia.vertexBuffers[s]);
			}
		}

		HRESULT STDMETHODCALLTYPE Close() override
		{
			DX12SubmitWakeTrace::CpuScope trace(DX12SubmitWakeTrace::CpuStage::Close);
		// RAII scope: the old END line sat AFTER the return and never ran.
		DX12_LAZY_PROF_STAGE_SCOPE(CloseCmdList);
			if (!mRuntimeState.deferredRenderPassDraws.empty())
				FlushDeferredRenderPassDraws("Close");
			if (mRuntimeState.inRenderPass || mPassBlocksCopy)
				DX12DiscardDeferredRenderPassReadbacks(mCommandList, "unsafe_copy_scope");
			const HRESULT hr = DX12WrapperRuntimeUtils::CloseCommandList(mCommandList, mRuntimeState, nullptr);
			{
				DX12_LAZY_PROF_STAGE_SCOPE(ClosePublishTextureLayouts);
				mTextureLayouts.Close(hr);
			}
			if (mGpuTimeline)
				DX12GpuTimeline::Seal(mGpuTimeline, hr);
			return hr;
		}

		void ResetStencilRefs()
		{
			if (mCommandListType == D3D12_COMMAND_LIST_TYPE_DIRECT)
				mRuntimeState.stencilRefs.emplace();
			else
				mRuntimeState.stencilRefs.reset();
		}

		HRESULT STDMETHODCALLTYPE Reset(ID3D12CommandAllocator *pAllocator, ID3D12PipelineState *pInitialState) override
		{
			DX12SubmitWakeTrace::CpuScope trace(DX12SubmitWakeTrace::CpuStage::Reset);
		// RAII scope: the old END line sat AFTER the return and never ran.
		DX12_LAZY_PROF_STAGE_SCOPE(ResetCmdList);
			HRESULT hr = DX12WrapperRuntimeUtils::ResetCommandList(
				mCommandList, &mRuntimeState, pAllocator, pInitialState, nullptr);
			if (SUCCEEDED(hr)) {
				mGpuTimeline.reset();
				ResetStencilRefs();
				mRuntimeState.viewportCount = 0;
				mRuntimeState.scissorRectCount = 0;
				mRuntimeState.depthSnapshot = {};
				mRuntimeState.depthWriteVersion = 1;
				mMcpRecording.Reset();
				mTextureLayouts.Reset();
				mPassBlocksCopy = false;
				mPassSuspends = false;
				mPredicated = false;
				mProtected = false;
				mRuntimeState.inRenderPass = false;
				mRuntimeState.renderPassSuspends = false;
				mRuntimeState.renderPassColorTargetCount = 0;
				mRuntimeState.renderPassFirstRtv = {};
				mRuntimeState.renderPassDsv = {};
				ClearDeferredOmPassTracking();
				mRuntimeState.deferredRenderPassDraws.clear();
				mRuntimeState.independentComputeAllowed = true;
				DX12DiscardDeferredRenderPassReadbacks(mCommandList, "recording_discarded");
				DX12DHashResetCommandList(mCommandList);
			}
			return hr;
		}

		void STDMETHODCALLTYPE ClearState(ID3D12PipelineState *pPipelineState) override
		{
			InvalidateIaSamples();
		DX12_PROF_STAGE_BEGIN(ClearState);
			if (!mRuntimeState.deferredRenderPassDraws.empty())
				FlushDeferredRenderPassDraws("ClearState");
			ClearDeferredOmPassTracking();
			mRuntimeState.deferredRenderPassDraws.clear();
			mRuntimeState.callerOutputs.Invalidate();
			ID3D12PipelineState *state = DX12WrapperRuntimeUtils::UnwrapPipelineState(pPipelineState);
			mCommandList->ClearState(state);
			ResetStencilRefs();
			mRuntimeState.viewportCount = 0;
			mRuntimeState.scissorRectCount = 0;
			mRuntimeState.depthSnapshot = {};
			mRuntimeState.depthWriteVersion = 1;
			mRuntimeState.independentComputeAllowed = false;
			mPredicated = false;
			DX12CommandListLifecycle::ClearState(mCommandList, state);
			DX12CommandListStateCapture::ApplyInitialPipeline(mCommandList, &mRuntimeState, state);
		DX12_PROF_STAGE_END(ClearState);
		}

		void STDMETHODCALLTYPE DrawInstanced(
			UINT VertexCountPerInstance, UINT InstanceCount,
			UINT StartVertexLocation, UINT StartInstanceLocation) override
		{
			++mRuntimeState.callNumbers->draw;
			DX12CommandListRuntime::IncrementGlobalDrawCount();
			if (VertexCountPerInstance && InstanceCount)
				MarkRenderedGraphicsWork();
			RestoreReloadedIaBindings();
			const auto gpu = MarkGpu(DX12GpuTimeline::Kind::Draw, VertexCountPerInstance, InstanceCount);
			DX12SubmitWakeTrace::CpuScope trace(DX12SubmitWakeTrace::CpuStage::Draw);
			if (DX12Mcp::Tracing.load(std::memory_order_relaxed))
				DX12Mcp::RecordCall(DX12Mcp::Operation::Draw, mCommandList, mRuntimeState,
					StartVertexLocation, StartInstanceLocation, VertexCountPerInstance, InstanceCount, 0);
			std::optional<DX12Mcp::LiveCall> capture;
			std::optional<DX12Mcp::ActiveRecordingScope> mcpRecScope;
			if (DX12Mcp::LiveCaptureId.load(std::memory_order_relaxed)) {
				capture.emplace(mCommandList, mRuntimeState, mMcpRecording, DX12Mcp::Call::Draw,
					VertexCountPerInstance, StartVertexLocation, CanReadback());
				mcpRecScope.emplace(mCommandList, &mMcpRecording, CanReadback());
			}
			const UINT64 drawFlags = DX12HotPathState::HookWorkFlags.load(std::memory_order_relaxed);
			// A pending draw-SRV deferred restore forces the slow path so it
			// flushes before this draw observes descriptor-heap state.
			if (!(drawFlags & (DX12HotPathState::MASK_DRAW_WORK |
					DX12HotPathState::FLAG_DRAWSRV_PENDING_RESTORE)) &&
			!((drawFlags & DX12HotPathState::FLAG_PRESENT_REPLACEMENT) &&
				DX12ModPresentReplacementPendingForCurrentPresent()) &&
			!(mRuntimeState.boundReplacement && mRuntimeState.boundReplacement->augmentedRootSignature) &&
				mOrigDrawInstanced) {
			DX12_LAZY_PROF_API_SCOPE(DrawInstanced);
			++mRuntimeState.depthWriteVersion;
			mOrigDrawInstanced(mCommandList, VertexCountPerInstance, InstanceCount,
				StartVertexLocation, StartInstanceLocation);
			return;
		}
		// Per-PSO noop fast path: the compiled draw decision proves this PSO
		// can never match any override, so forward without entering the
		// generic draw interpreter (see DX12DrawHookFlow::TryForwardNoopDraw).
		if (mOrigDrawInstanced &&
			DX12DrawHookFlow::TryForwardNoopDraw(
				&mRuntimeState, drawFlags,
				[this, VertexCountPerInstance, InstanceCount,
					StartVertexLocation, StartInstanceLocation]() {
					++mRuntimeState.depthWriteVersion;
					mOrigDrawInstanced(mCommandList, VertexCountPerInstance,
						InstanceCount, StartVertexLocation, StartInstanceLocation);
				},
				false)) {
			return;
		}
		DX12WrapperRuntimeUtils::DrawInstanced(
			mCommandList,
			&mRuntimeState,
			VertexCountPerInstance,
			InstanceCount,
			StartVertexLocation,
			StartInstanceLocation,
			mOrigDrawInstanced,
			drawFlags);
	}

	void STDMETHODCALLTYPE DrawIndexedInstanced(
		UINT IndexCountPerInstance, UINT InstanceCount, UINT StartIndexLocation,
		INT BaseVertexLocation, UINT StartInstanceLocation) override
	{
			++mRuntimeState.callNumbers->draw;
			DX12CommandListRuntime::IncrementGlobalDrawCount();
			if (IndexCountPerInstance && InstanceCount)
				MarkRenderedGraphicsWork();
		RestoreReloadedIaBindings();
		const auto gpu = MarkGpu(DX12GpuTimeline::Kind::DrawIndexed, IndexCountPerInstance, InstanceCount, StartIndexLocation);
		DX12SubmitWakeTrace::CpuScope trace(DX12SubmitWakeTrace::CpuStage::Draw);
		if (DX12Mcp::Tracing.load(std::memory_order_relaxed)) {
			const auto &ia = mRuntimeState.ia;
			const auto &index = ia.indexBuffer;
			const uint32_t hash = ia.hasIndexBuffer ?
				DX12HashIaBufferContentView(index.BufferLocation, index.SizeInBytes, 0, index.Format, 0) : 0;
			DX12Mcp::RecordCall(DX12Mcp::Operation::DrawIndexed, mCommandList, mRuntimeState,
				StartIndexLocation, StartInstanceLocation, IndexCountPerInstance, InstanceCount,
				static_cast<UINT>(BaseVertexLocation), nullptr, nullptr, hash);
		}
		std::optional<DX12Mcp::LiveCall> capture;
		std::optional<DX12Mcp::ActiveRecordingScope> mcpRecScope;
		if (DX12Mcp::LiveCaptureId.load(std::memory_order_relaxed)) {
			capture.emplace(mCommandList, mRuntimeState, mMcpRecording, DX12Mcp::Call::DrawIndexed,
				IndexCountPerInstance, StartIndexLocation, CanReadback());
			mcpRecScope.emplace(mCommandList, &mMcpRecording, CanReadback());
		}
		if (DX12Mcp::SkinProbeActive.load(std::memory_order_relaxed))
			DX12SkinProbe::ObserveDrawIndexed(mCommandList, mRuntimeState,
				IndexCountPerInstance, InstanceCount, StartIndexLocation,
				BaseVertexLocation, StartInstanceLocation);
		const UINT64 drawFlags = DX12HotPathState::HookWorkFlags.load(std::memory_order_relaxed);
		if (!(drawFlags & (DX12HotPathState::MASK_DRAW_WORK |
				DX12HotPathState::FLAG_DRAWSRV_PENDING_RESTORE)) &&
			!((drawFlags & DX12HotPathState::FLAG_PRESENT_REPLACEMENT) &&
				DX12ModPresentReplacementPendingForCurrentPresent()) &&
			!(mRuntimeState.boundReplacement && mRuntimeState.boundReplacement->augmentedRootSignature) &&
			mOrigDrawIndexedInstanced) {
			DX12_LAZY_PROF_API_SCOPE(DrawIndexedInstanced);
			++mRuntimeState.depthWriteVersion;
			mOrigDrawIndexedInstanced(mCommandList, IndexCountPerInstance, InstanceCount,
				StartIndexLocation, BaseVertexLocation, StartInstanceLocation);
			return;
		}
		// Per-PSO noop fast path (see DX12DrawHookFlow::TryForwardNoopDraw).
		if (mOrigDrawIndexedInstanced && !DX12ModMayHaveIndependentIndexedDraw(StartIndexLocation, IndexCountPerInstance) &&
			DX12DrawHookFlow::TryForwardNoopDraw(
				&mRuntimeState, drawFlags,
				[this, IndexCountPerInstance, InstanceCount,
					StartIndexLocation, BaseVertexLocation, StartInstanceLocation]() {
					++mRuntimeState.depthWriteVersion;
					mOrigDrawIndexedInstanced(mCommandList, IndexCountPerInstance,
						InstanceCount, StartIndexLocation, BaseVertexLocation,
						StartInstanceLocation);
				})) {
			return;
		}
		DX12WrapperRuntimeUtils::DrawIndexedInstanced(
			mCommandList,
			&mRuntimeState,
			IndexCountPerInstance,
			InstanceCount,
			StartIndexLocation,
			BaseVertexLocation,
			StartInstanceLocation,
			mOrigDrawIndexedInstanced,
			drawFlags);
	}

	void STDMETHODCALLTYPE Dispatch(UINT ThreadGroupCountX, UINT ThreadGroupCountY, UINT ThreadGroupCountZ) override
	{
		++mRuntimeState.callNumbers->dispatch;
		DX12CommandListRuntime::IncrementGlobalDispatchCount();
		const auto gpu = MarkGpu(DX12GpuTimeline::Kind::Dispatch, ThreadGroupCountX, ThreadGroupCountY, ThreadGroupCountZ);
		DX12SubmitWakeTrace::CpuScope trace(DX12SubmitWakeTrace::CpuStage::Dispatch);
		if (DX12Mcp::Tracing.load(std::memory_order_relaxed))
			DX12Mcp::RecordCall(DX12Mcp::Operation::Dispatch, mCommandList, mRuntimeState,
				0, 0, ThreadGroupCountX, ThreadGroupCountY, ThreadGroupCountZ);
		std::optional<DX12Mcp::LiveCall> capture;
		std::optional<DX12Mcp::ActiveRecordingScope> mcpRecScope;
		if (DX12Mcp::LiveCaptureId.load(std::memory_order_relaxed)) {
			capture.emplace(mCommandList, mRuntimeState, mMcpRecording, DX12Mcp::Call::Dispatch,
				ThreadGroupCountX, 0, CanReadback());
			mcpRecScope.emplace(mCommandList, &mMcpRecording, CanReadback());
		}
		if (DX12Mcp::SkinProbeActive.load(std::memory_order_relaxed))
			DX12SkinProbe::ObserveDispatch(mCommandList, mRuntimeState,
				ThreadGroupCountX, ThreadGroupCountY, ThreadGroupCountZ);
		const UINT64 dispatchFlags = DX12HotPathState::HookWorkFlags.load(std::memory_order_relaxed);
		if ((!(dispatchFlags & (DX12HotPathState::MASK_DISPATCH_WORK |
				DX12HotPathState::FLAG_DRAWSRV_PENDING_RESTORE))) &&
			!(mRuntimeState.boundReplacement && mRuntimeState.boundReplacement->augmentedRootSignature) &&
			mOrigDispatch) {
			DX12_LAZY_PROF_API_SCOPE(Dispatch);
			mOrigDispatch(mCommandList, ThreadGroupCountX, ThreadGroupCountY, ThreadGroupCountZ);
			return;
		}
		// Per-PSO noop fast path (see DX12DispatchHookFlow::TryForwardNoopDispatch).
		if (mOrigDispatch &&
			DX12DispatchHookFlow::TryForwardNoopDispatch(
				&mRuntimeState, dispatchFlags,
				[this, ThreadGroupCountX, ThreadGroupCountY, ThreadGroupCountZ]() {
					mOrigDispatch(mCommandList, ThreadGroupCountX, ThreadGroupCountY, ThreadGroupCountZ);
				})) {
			return;
		}
		DX12WrapperRuntimeUtils::Dispatch(
			mCommandList,
			&mRuntimeState,
			ThreadGroupCountX,
			ThreadGroupCountY,
			ThreadGroupCountZ,
			mOrigDispatch,
			dispatchFlags);
	}

		void STDMETHODCALLTYPE CopyBufferRegion(
			ID3D12Resource *pDstBuffer, UINT64 DstOffset, ID3D12Resource *pSrcBuffer,
			UINT64 SrcOffset, UINT64 NumBytes) override
		{
			const auto gpu = MarkGpu(DX12GpuTimeline::Kind::CopyBuffer, NumBytes, DstOffset, SrcOffset);
			DX12SubmitWakeTrace::CpuScope trace(DX12SubmitWakeTrace::CpuStage::CopyBuffer);
			DX12_LAZY_PROF_API_SCOPE(CopyBufferRegion);
			const UINT64 flags = DX12HotPathState::HookWorkFlags.load(std::memory_order_relaxed);
			if (DX12HotPathState::NeedsPreSkinProbe(flags))
				DX12CommandListRuntime::BumpIaContentEpoch(&mRuntimeState);
			ID3D12Resource *dstResource =
				DX12WrapperRuntimeUtils::UnwrapResource(pDstBuffer);
			ID3D12Resource *srcResource =
				DX12WrapperRuntimeUtils::UnwrapResource(pSrcBuffer);
			InvalidateIaSamples(dstResource);
			if (dstResource)
				DX12StoreCbv::MarkDefaultBufferGpuWritten(dstResource);
			DX12ModRecordNativePaletteCopy(mCommandList, dstResource, DstOffset, srcResource, SrcOffset, NumBytes);
			if (DX12Mcp::Tracing.load(std::memory_order_relaxed))
				DX12Mcp::Record(DX12Mcp::Operation::CopyBuffer, mCommandList, dstResource, srcResource,
					DstOffset, SrcOffset, NumBytes);
			if ((flags & DX12HotPathState::FLAG_DUMP_USAGE) && !DX12InternalReplayState::IsActive() && srcResource)
				DX12RecordCopySourceRuntimeUsage(srcResource);
			mCommandList->CopyBufferRegion(
				dstResource,
				DstOffset,
				srcResource,
				SrcOffset,
				NumBytes);
			if (DX12HotPathState::NeedsIaBufferContentTracking(flags)) {
				DX12ReadbackRecordBuffer(mCommandList, dstResource, DstOffset,
					CanReadback() ? srcResource : nullptr, SrcOffset, NumBytes);
			}
			if (!DX12InternalReplayState::IsActive() && dstResource && NumBytes &&
				DX12FrameAnalysisState::IsCapturing() && mCommandListType == D3D12_COMMAND_LIST_TYPE_DIRECT &&
				CanReadback()) {
				const unsigned opts = DX12AnalysisOptions::ActiveOptionsFast();
				if (opts & DX12AnalysisOptions::DumpOnUpdate) {
					wchar_t dir[MAX_PATH];
					UINT64 num = 0, capId = 0;
					if (DX12FrameAnalysisState::ReserveCommandDump(dir, num, capId)) {
						auto job = std::make_shared<DX12CommandBufferReadback>();
						wchar_t lbl[96];
						swprintf_s(lbl, L"buf@%p", dstResource);
						job->label = lbl;
						job->filePrefix = L"update";
						job->occurrence = num;
						job->ignoreReloadGeneration = true;
						job->formats = (opts & DX12AnalysisOptions::BothFormats) ?
							(opts & DX12AnalysisOptions::BothFormats) : DX12AnalysisOptions::BothFormats;
						if (const auto *reason = DX12FrameAnalysisState::RegisterCommandReadback(capId, NumBytes, job))
							DX12FrameAnalysis::LogCommandDumpSkip(dir, num, job->label, reason, capId);
						else {
							DX12InternalReplayScope replay;
							DX12RecordCommandBufferReadback(mCommandList, dstResource, D3D12_RESOURCE_STATE_COPY_DEST, DstOffset, NumBytes, job);
						}
					}
				}
			}
		}

		void STDMETHODCALLTYPE CopyTextureRegion(
			const D3D12_TEXTURE_COPY_LOCATION *pDst, UINT DstX, UINT DstY, UINT DstZ,
			const D3D12_TEXTURE_COPY_LOCATION *pSrc, const D3D12_BOX *pSrcBox) override
		{
			const auto gpu = MarkGpu(DX12GpuTimeline::Kind::CopyTexture, DstX, DstY, DstZ);
			DX12SubmitWakeTrace::CpuScope trace(DX12SubmitWakeTrace::CpuStage::CopyTexture);
			DX12_LAZY_PROF_API_SCOPE(CopyTextureRegion);
			// One flags read for both gates, matching CopyBufferRegion and
			// CopyResource: the word is a seq_cst load of a shared cache line.
			const UINT64 copyFlags = DX12HotPathState::HookWorkFlags.load(std::memory_order_relaxed);
			if (DX12HotPathState::NeedsPreSkinProbe(copyFlags))
				DX12CommandListRuntime::BumpIaContentEpoch(&mRuntimeState);
			D3D12_TEXTURE_COPY_LOCATION dstStorage = {};
			D3D12_TEXTURE_COPY_LOCATION srcStorage = {};
			const D3D12_TEXTURE_COPY_LOCATION *activeDst = pDst;
			const D3D12_TEXTURE_COPY_LOCATION *activeSrc = pSrc;
			DX12WrapperRuntimeUtils::UnwrapTextureCopyLocation(pDst, &dstStorage, &activeDst);
			DX12WrapperRuntimeUtils::UnwrapTextureCopyLocation(pSrc, &srcStorage, &activeSrc);
			if (activeDst && activeDst->Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT)
				InvalidateIaSamples(activeDst->pResource);
			if (DX12Mcp::Tracing.load(std::memory_order_relaxed) && activeDst && activeSrc) {
				const bool dstFootprint = activeDst->Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
				const bool srcFootprint = activeSrc->Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
				DX12Mcp::Record(DX12Mcp::Operation::CopyTexture, mCommandList,
					activeDst->pResource, activeSrc->pResource,
					dstFootprint ? activeDst->PlacedFootprint.Offset : 0,
					srcFootprint ? activeSrc->PlacedFootprint.Offset : 0, 0,
					dstFootprint ? UINT_MAX : activeDst->SubresourceIndex,
					srcFootprint ? UINT_MAX : activeSrc->SubresourceIndex);
			}
			UINT activeDstX = DstX;
			D3D12_BOX expandedSrcBox = {};
			const D3D12_BOX *activeSrcBox = pSrcBox;
			if (DX12HasExpandRegionCopyOverrides() && activeSrcBox && activeDst && activeSrc &&
				activeDst->Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX &&
				activeDst->pResource && activeSrc->pResource) {
				if (activeSrc->Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX) {
					if (DX12ModExpandRegionCopyBox(
							activeDst->pResource, activeDst->SubresourceIndex,
							activeSrc->pResource, activeSrc->SubresourceIndex,
							*activeSrcBox, &activeDstX, &expandedSrcBox)) {
						activeSrcBox = &expandedSrcBox;
					}
				} else if (activeSrc->Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT) {
					extern bool DX12ModExpandRegionCopyFootprintBox(
						ID3D12Resource *dstResource, UINT dstSubresource,
						UINT srcFootprintWidth,
						const D3D12_BOX &srcBox, UINT *outDstX, D3D12_BOX *outBox);
					if (DX12ModExpandRegionCopyFootprintBox(
							activeDst->pResource, activeDst->SubresourceIndex,
							activeSrc->PlacedFootprint.Footprint.Width,
							*activeSrcBox, &activeDstX, &expandedSrcBox)) {
						activeSrcBox = &expandedSrcBox;
					}
				}
			}
			if ((copyFlags & DX12HotPathState::FLAG_DUMP_USAGE) && !DX12InternalReplayState::IsActive() &&
				activeSrc && activeSrc->pResource) {
				DX12RecordCopySourceRuntimeUsage(activeSrc->pResource);
			}
			mCommandList->CopyTextureRegion(activeDst, activeDstX, DstY, DstZ, activeSrc, activeSrcBox);
			if (activeDst && activeDst->Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX && activeDst->pResource) {
				const bool srcIsFootprint = activeSrc && activeSrc->Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
				const UINT srcSub = (activeSrc && !srcIsFootprint) ? activeSrc->SubresourceIndex : 0u;
				const UINT fpW = srcIsFootprint ? activeSrc->PlacedFootprint.Footprint.Width : 0u;
				const UINT fpH = srcIsFootprint ? activeSrc->PlacedFootprint.Footprint.Height : 0u;
				DX12DHashRecordCommandListCopyRegion(
					mCommandList, activeDst->pResource, activeDst->SubresourceIndex,
					activeDstX, DstY, DstZ,
					activeSrc ? activeSrc->pResource : nullptr, srcSub, srcIsFootprint,
					activeSrcBox, fpW, fpH);
				if (DX12HotPathState::trackTextureUpdates.load(std::memory_order_relaxed) != 2 &&
					DX12HotPathState::NeedsTextureHashTracking(copyFlags)) {
					bool isPartial = (activeDstX != 0 || DstY != 0 || DstZ != 0);
					if (!isPartial && activeSrcBox) {
						const auto dstDesc = activeDst->pResource->GetDesc();
						const UINT dstMips = dstDesc.MipLevels ? dstDesc.MipLevels : 1u;
						const UINT mip = activeDst->SubresourceIndex % dstMips;
						const UINT mipW = (std::max)(1u, static_cast<UINT>(dstDesc.Width >> (std::min)(mip, 31u)));
						const UINT mipH = dstDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D ? 1u :
							(std::max)(1u, dstDesc.Height >> (std::min)(mip, 31u));
						const UINT mipD = dstDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ?
							(std::max)(1u, static_cast<UINT>(dstDesc.DepthOrArraySize) >> (std::min)(mip, 31u)) : 1u;
						const UINT boxW = activeSrcBox->right > activeSrcBox->left ? (activeSrcBox->right - activeSrcBox->left) : 0u;
						const UINT boxH = activeSrcBox->bottom > activeSrcBox->top ? (activeSrcBox->bottom - activeSrcBox->top) : 0u;
						const UINT boxD = activeSrcBox->back > activeSrcBox->front ? (activeSrcBox->back - activeSrcBox->front) : 0u;
						isPartial = (boxW != mipW || boxH != mipH || boxD != mipD);
					}
					DX12MarkResourceHashContaminated(
						activeDst->pResource, activeDst->SubresourceIndex,
						(activeSrc && !srcIsFootprint) ? activeSrc->pResource : nullptr, srcSub,
						DX12HashContaminationCopySubresource, isPartial);
				}
			}
			if (DX12HotPathState::NeedsTextureHashTracking(copyFlags) && activeSrc && activeDst &&
				activeDst->Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX &&
				activeDst->SubresourceIndex == 0 && activeDst->pResource) {
				DX12ReadbackRecordTextureCopy(mCommandList, activeDst->pResource,
					activeDstX, DstY, DstZ, CanReadback() ? activeSrc : nullptr, activeSrcBox);
			}
			if (!DX12InternalReplayState::IsActive() && activeDst && activeDst->pResource &&
				activeDst->Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX &&
				DX12FrameAnalysisState::IsCapturing() && mCommandListType == D3D12_COMMAND_LIST_TYPE_DIRECT &&
				CanReadback()) {
				const unsigned opts = DX12AnalysisOptions::ActiveOptionsFast();
				if (opts & DX12AnalysisOptions::DumpOnUpdate) {
					const D3D12_RESOURCE_DESC d = activeDst->pResource->GetDesc();
					if (d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && d.SampleDesc.Count == 1) {
						wchar_t dir[MAX_PATH];
						UINT64 num = 0, capId = 0;
						if (DX12FrameAnalysisState::ReserveCommandDump(dir, num, capId)) {
							auto job = std::make_shared<DX12CommandBufferReadback>();
							wchar_t lbl[96];
							swprintf_s(lbl, L"tex@%p", activeDst->pResource);
							job->label = lbl;
							job->filePrefix = L"update";
							job->occurrence = num;
							job->ignoreReloadGeneration = true;
							job->formats = migoto::DefaultFrameAnalysisFormats(opts, false, FrameAnalysisOptions::FMT_2D_DDS);
							const UINT64 estBytes = d.Width * d.Height * 4;
							if (const auto *reason = DX12FrameAnalysisState::RegisterCommandReadback(capId, estBytes ? estBytes : 4, job))
								DX12FrameAnalysis::LogCommandDumpSkip(dir, num, job->label, reason, capId);
							else {
								DX12InternalReplayScope replay;
								DX12RecordCommandTextureReadback(mCommandList, activeDst->pResource,
									D3D12_RESOURCE_STATE_COPY_DEST, activeDst->SubresourceIndex, job);
							}
						}
					}
				}
			}
		}

		void STDMETHODCALLTYPE CopyResource(ID3D12Resource *pDstResource, ID3D12Resource *pSrcResource) override
		{
			const auto gpu = MarkGpu(DX12GpuTimeline::Kind::CopyResource);
			DX12SubmitWakeTrace::CpuScope trace(DX12SubmitWakeTrace::CpuStage::CopyResource);
			DX12_LAZY_PROF_API_SCOPE(CopyResource);
			const UINT64 flags = DX12HotPathState::HookWorkFlags.load(std::memory_order_relaxed);
			if (DX12HotPathState::NeedsPreSkinProbe(flags))
				DX12CommandListRuntime::BumpIaContentEpoch(&mRuntimeState);
			DX12_PROF_STAGE_BEGIN(CopyResourceOp);
			auto *dst = DX12WrapperRuntimeUtils::UnwrapResource(pDstResource);
			auto *src = DX12WrapperRuntimeUtils::UnwrapResource(pSrcResource);
			InvalidateIaSamples(dst);
			if (dst)
				DX12StoreCbv::MarkDefaultBufferGpuWritten(dst);
			// Revoke a prior regional snapshot for a whole-resource overwrite.
			DX12ModRecordNativePaletteCopy(mCommandList, dst, 0, src, 0, 0);
			D3D12_RESOURCE_DESC dstDesc = {};
			D3D12_RESOURCE_DESC srcDesc = {};
			const bool haveBoth = dst && src;
			if (haveBoth) {
				dstDesc = dst->GetDesc();
				srcDesc = src->GetDesc();
			}
			const bool bufferWidthMismatch = haveBoth &&
				dstDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
				srcDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
				srcDesc.Width != dstDesc.Width;
			const UINT64 effectiveBufferBytes = bufferWidthMismatch ?
				(std::min)(srcDesc.Width, dstDesc.Width) : dstDesc.Width;
			if (DX12Mcp::Tracing.load(std::memory_order_relaxed) && haveBoth) {
				DX12Mcp::Record(DX12Mcp::Operation::CopyResource, mCommandList, dst, src,
					0, 0, dstDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ? effectiveBufferBytes : 0);
			}
			if ((flags & DX12HotPathState::FLAG_DUMP_USAGE) && !DX12InternalReplayState::IsActive() && src)
				DX12RecordCopySourceRuntimeUsage(src);
			if (bufferWidthMismatch) {
				if (effectiveBufferBytes)
					mCommandList->CopyBufferRegion(dst, 0, src, 0, effectiveBufferBytes);
			} else {
				mCommandList->CopyResource(dst, src);
			}
			if (dst) {
				DX12DHashRecordCommandListCopy(mCommandList, dst, src);
				if (DX12HotPathState::trackTextureUpdates.load(std::memory_order_relaxed) != 2 &&
					DX12HotPathState::NeedsTextureHashTracking(flags)) {
					DX12MarkResourceHashContaminated(dst, 0, src, 0, DX12HashContaminationCopy, false);
				}
			}
			const bool buffers = DX12HotPathState::NeedsIaBufferContentTracking(flags);
			const bool textures = DX12HotPathState::NeedsTextureHashTracking(flags);
			if (haveBoth && (buffers || textures)) {
				if (buffers && dstDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER && effectiveBufferBytes)
					DX12ReadbackRecordBuffer(mCommandList, dst, 0, CanReadback() ? src : nullptr, 0, effectiveBufferBytes);
				else if (textures && (dstDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D ||
					dstDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
					dstDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D))
					DX12ReadbackRecordTexture(mCommandList, dst, CanReadback() ? src : nullptr);
			}
			if (!DX12InternalReplayState::IsActive() && dst &&
				DX12FrameAnalysisState::IsCapturing() && mCommandListType == D3D12_COMMAND_LIST_TYPE_DIRECT &&
				CanReadback()) {
				const unsigned opts = DX12AnalysisOptions::ActiveOptionsFast();
				if (opts & DX12AnalysisOptions::DumpOnUpdate) {
					const auto desc = dst->GetDesc();
					wchar_t dir[MAX_PATH];
					UINT64 num = 0, capId = 0;
					if (desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER && desc.Width > 0 &&
						DX12FrameAnalysisState::ReserveCommandDump(dir, num, capId)) {
						auto job = std::make_shared<DX12CommandBufferReadback>();
						wchar_t lbl[96];
						swprintf_s(lbl, L"buf@%p", dst);
						job->label = lbl;
						job->filePrefix = L"update";
						job->occurrence = num;
						job->ignoreReloadGeneration = true;
						job->formats = (opts & DX12AnalysisOptions::BothFormats) ?
							(opts & DX12AnalysisOptions::BothFormats) : DX12AnalysisOptions::BothFormats;
						if (const auto *reason = DX12FrameAnalysisState::RegisterCommandReadback(capId, desc.Width, job))
							DX12FrameAnalysis::LogCommandDumpSkip(dir, num, job->label, reason, capId);
						else {
							DX12InternalReplayScope replay;
							DX12RecordCommandBufferReadback(mCommandList, dst, D3D12_RESOURCE_STATE_COPY_DEST, 0, desc.Width, job);
						}
					} else if (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && desc.SampleDesc.Count == 1 &&
						DX12FrameAnalysisState::ReserveCommandDump(dir, num, capId)) {
						auto job = std::make_shared<DX12CommandBufferReadback>();
						wchar_t lbl[96];
						swprintf_s(lbl, L"tex@%p", dst);
						job->label = lbl;
						job->filePrefix = L"update";
						job->occurrence = num;
						job->ignoreReloadGeneration = true;
						job->formats = migoto::DefaultFrameAnalysisFormats(opts, false, FrameAnalysisOptions::FMT_2D_DDS);
						const UINT64 estBytes = desc.Width * desc.Height * 4;
						if (const auto *reason = DX12FrameAnalysisState::RegisterCommandReadback(capId, estBytes ? estBytes : 4, job))
							DX12FrameAnalysis::LogCommandDumpSkip(dir, num, job->label, reason, capId);
						else {
							DX12InternalReplayScope replay;
							DX12RecordCommandTextureReadback(mCommandList, dst, D3D12_RESOURCE_STATE_COPY_DEST, 0, job);
						}
					}
				}
			}
			DX12_PROF_STAGE_END(CopyResourceOp);
		}

		void STDMETHODCALLTYPE CopyTiles(
			ID3D12Resource *pTiledResource,
			const D3D12_TILED_RESOURCE_COORDINATE *pTileRegionStartCoordinate,
			const D3D12_TILE_REGION_SIZE *pTileRegionSize, ID3D12Resource *pBuffer,
			UINT64 BufferStartOffsetInBytes, D3D12_TILE_COPY_FLAGS Flags) override
		{
			const auto gpu = MarkGpu(DX12GpuTimeline::Kind::CopyTiles);
			DX12_LAZY_PROF_API_SCOPE(CopyTiles);
			if (DX12HotPathState::NeedsPreSkinProbe(
					DX12HotPathState::HookWorkFlags.load(std::memory_order_relaxed)))
				DX12CommandListRuntime::BumpIaContentEpoch(&mRuntimeState);
			mCommandList->CopyTiles(
				DX12WrapperRuntimeUtils::UnwrapResource(pTiledResource),
				pTileRegionStartCoordinate, pTileRegionSize,
				DX12WrapperRuntimeUtils::UnwrapResource(pBuffer), BufferStartOffsetInBytes, Flags);
		}

		void STDMETHODCALLTYPE ResolveSubresource(
			ID3D12Resource *pDstResource, UINT DstSubresource,
			ID3D12Resource *pSrcResource, UINT SrcSubresource, DXGI_FORMAT Format) override
		{
			const auto gpu = MarkGpu(DX12GpuTimeline::Kind::Resolve, DstSubresource, SrcSubresource);
			DX12_LAZY_PROF_API_SCOPE(ResolveSubresource);
			const UINT64 flags = DX12HotPathState::HookWorkFlags.load(std::memory_order_relaxed);
			if (DX12HotPathState::NeedsPreSkinProbe(flags))
				DX12CommandListRuntime::BumpIaContentEpoch(&mRuntimeState);
			auto *dst = DX12WrapperRuntimeUtils::UnwrapResource(pDstResource);
			auto *src = DX12WrapperRuntimeUtils::UnwrapResource(pSrcResource);
			InvalidateIaSamples(dst);
			mCommandList->ResolveSubresource(dst, DstSubresource, src, SrcSubresource, Format);
			if (dst) {
				DX12DHashRecordCommandListResolve(mCommandList, dst, DstSubresource, src, SrcSubresource);
				if (DX12HotPathState::trackTextureUpdates.load(std::memory_order_relaxed) != 2 &&
					DX12HotPathState::NeedsTextureHashTracking(flags)) {
					DX12MarkResourceHashContaminated(dst, DstSubresource, src, SrcSubresource,
						DX12HashContaminationCopySubresource, false);
				}
				if (DstSubresource == 0 && DX12HotPathState::NeedsTextureHashTracking(flags))
					DX12ReadbackRecordTexture(mCommandList, dst, nullptr);
			}
		}

		void STDMETHODCALLTYPE IASetPrimitiveTopology(D3D12_PRIMITIVE_TOPOLOGY PrimitiveTopology) override
		{
			DX12SubmitWakeTrace::CpuScope trace(DX12SubmitWakeTrace::CpuStage::InputAssembly);
			DX12_PROF_STAGE_BEGIN(IaSetTopology);
			DX12_LAZY_PROF_API_SCOPE(IASetPrimitiveTopology);
			if (DX12HotPathState::skipAll) {
				if (mOrigIASetPrimitiveTopology)
					mOrigIASetPrimitiveTopology(mCommandList, PrimitiveTopology);
				else
					mCommandList->IASetPrimitiveTopology(PrimitiveTopology);
			} else {
				const bool changed = DX12CommandListStateFlow::CapturePrimitiveTopology(
					mCommandList, &mRuntimeState, PrimitiveTopology);
				if (changed && mOrigIASetPrimitiveTopology)
					mOrigIASetPrimitiveTopology(mCommandList, PrimitiveTopology);
				else if (changed)
					mCommandList->IASetPrimitiveTopology(PrimitiveTopology);
			}
			DX12_PROF_STAGE_END(IaSetTopology);
		}

		void STDMETHODCALLTYPE RSSetViewports(UINT NumViewports, const D3D12_VIEWPORT *pViewports) override
		{
			DX12SubmitWakeTrace::CpuScope trace(DX12SubmitWakeTrace::CpuStage::Rasterizer);
		DX12_PROF_STAGE_BEGIN(RSSetViewports);
			mCommandList->RSSetViewports(NumViewports, pViewports);
			if (mCommandListType == D3D12_COMMAND_LIST_TYPE_DIRECT &&
					NumViewports <= std::size(mRuntimeState.viewports) && (!NumViewports || pViewports)) {
				if (NumViewports)
					std::copy_n(pViewports, NumViewports, mRuntimeState.viewports);
				mRuntimeState.viewportCount = NumViewports;
			}
		DX12_PROF_STAGE_END(RSSetViewports);
		}

		void STDMETHODCALLTYPE RSSetScissorRects(UINT NumRects, const D3D12_RECT *pRects) override
		{
			DX12SubmitWakeTrace::CpuScope trace(DX12SubmitWakeTrace::CpuStage::Rasterizer);
		DX12_PROF_STAGE_BEGIN(RSSetScissorRects);
			const bool internalReplay = DX12InternalReplayState::IsActive();
			if (!internalReplay && mCommandListType == D3D12_COMMAND_LIST_TYPE_DIRECT &&
					NumRects <= std::size(mRuntimeState.scissorRects) && (!NumRects || pRects)) {
				if (NumRects)
					std::copy_n(pRects, NumRects, mRuntimeState.scissorRects);
				mRuntimeState.scissorRectCount = NumRects;
			}
			if (!internalReplay &&
				DX12HotPathState::rasterizerDisableScissor.load(std::memory_order_relaxed) &&
				NumRects > 0 && NumRects <= D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE && pRects) {
				std::array<D3D12_RECT, D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE> wide{};
				for (UINT i = 0; i < NumRects; ++i)
					wide[i] = { 0, 0, D3D12_VIEWPORT_BOUNDS_MAX, D3D12_VIEWPORT_BOUNDS_MAX };
				mCommandList->RSSetScissorRects(NumRects, wide.data());
			} else {
				mCommandList->RSSetScissorRects(NumRects, pRects);
			}
		DX12_PROF_STAGE_END(RSSetScissorRects);
		}

		void STDMETHODCALLTYPE OMSetBlendFactor(const FLOAT BlendFactor[4]) override
		{
		DX12_PROF_STAGE_BEGIN(OMSetBlendFactor);
			if (BlendFactor)
				std::copy_n(BlendFactor, 4, mRuntimeState.blendFactor.begin());
			else
				mRuntimeState.blendFactor.fill(1.f);
			mCommandList->OMSetBlendFactor(BlendFactor);
		DX12_PROF_STAGE_END(OMSetBlendFactor);
		}

		void STDMETHODCALLTYPE OMSetStencilRef(UINT StencilRef) override
		{
		DX12_PROF_STAGE_BEGIN(OMSetStencilRef);
			mRuntimeState.stencilRefs = std::array{StencilRef, StencilRef};
			mCommandList->OMSetStencilRef(StencilRef);
		DX12_PROF_STAGE_END(OMSetStencilRef);
		}

		void STDMETHODCALLTYPE SetPipelineState(ID3D12PipelineState *pPipelineState) override
		{
			DX12SubmitWakeTrace::CpuScope trace(DX12SubmitWakeTrace::CpuStage::PipelineState);
			if (DX12Mcp::Tracing.load(std::memory_order_relaxed))
				DX12Mcp::Record(DX12Mcp::Operation::Pipeline, mCommandList,
					DX12WrapperRuntimeUtils::UnwrapPipelineState(pPipelineState));
			if (DX12HotPathState::skipAll && mOrigSetPipelineState &&
				!mRuntimeState.boundReplacement && !DX12ModHasShaderFixes() && !DX12HuntIsShowingOriginal()) {
				DX12_LAZY_PROF_API_SCOPE(SetPipelineState);
				// Wrapper mode hands the game wrapped child objects; the
				// skip-all fast path must still unwrap them before the
				// original call, or D3D12Core receives our proxy pointer.
				auto *gamePipeline = DX12WrapperRuntimeUtils::UnwrapPipelineState(pPipelineState);
				mRuntimeState.boundGamePipeline = gamePipeline;
				mRuntimeState.boundExplicitStages = 0;
				mRuntimeState.pipelineBindingGeneration = 0;
				mRuntimeState.pipelineShaderFixGeneration = 0;
				mOrigSetPipelineState(mCommandList, gamePipeline);
				return;
			}
			DX12WrapperRuntimeUtils::SetPipelineState(
				mCommandList, &mRuntimeState, pPipelineState, mOrigSetPipelineState);
		}

		void STDMETHODCALLTYPE ResourceBarrier(UINT NumBarriers, const D3D12_RESOURCE_BARRIER *pBarriers) override
		{
			if (!mRuntimeState.deferredRenderPassDraws.empty() && !DX12InternalReplayState::IsActive() && pBarriers) {
				const bool hasTrackedTargets = mRuntimeState.HasDeferredPassTrackedTargets();
				for (UINT i = 0; i < NumBarriers; ++i) {
					if (pBarriers[i].Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION)
						continue;
					ID3D12Resource *res = DX12WrapperRuntimeUtils::UnwrapResource(pBarriers[i].Transition.pResource);
					const bool hitTracked = hasTrackedTargets && mRuntimeState.MatchesDeferredPassTargetResource(res);
					const bool hitFallback = !hasTrackedTargets &&
						(pBarriers[i].Transition.StateBefore &
							(D3D12_RESOURCE_STATE_RENDER_TARGET | D3D12_RESOURCE_STATE_DEPTH_WRITE)) != 0;
					if (hitTracked || hitFallback) {
						FlushDeferredRenderPassDraws("ResourceBarrier");
						break;
					}
				}
			}
			if (DX12SubmittedTextureLayouts::HasEnhancedTextures())
				mTextureLayouts.Legacy(NumBarriers, pBarriers);
			const auto gpu = MarkGpu(DX12GpuTimeline::Kind::Barrier, NumBarriers);
			const bool tracing = DX12Mcp::Tracing.load(std::memory_order_relaxed);
			if ((tracing || DX12Mcp::LiveCaptureId.load(std::memory_order_relaxed)) && pBarriers) {
				for (UINT i = 0; i < NumBarriers; ++i) {
					auto barrier = pBarriers[i];
					if (barrier.Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION)
						barrier.Transition.pResource = DX12WrapperRuntimeUtils::UnwrapResource(barrier.Transition.pResource);
					mMcpRecording.Observe(barrier);
					if (tracing && barrier.Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION) {
						const auto &transition = barrier.Transition;
						DX12Mcp::Record(DX12Mcp::Operation::Transition, mCommandList, transition.pResource,
							nullptr, 0, 0, barrier.Flags, transition.Subresource, transition.StateBefore, transition.StateAfter);
					}
				}
			}
			if (DX12HotPathState::skipAll && mOrigResourceBarrier) {
				DX12_LAZY_PROF_API_SCOPE(ResourceBarrier);
				// Wrapper mode wraps every resource handed to the game,
				// including swap chain back buffers (GetBuffer). Barriers
				// therefore reference wrapped resources, which D3D12Core
				// must never see: unwrap before the original call or it
				// trips ValidateTransitionBarrierDesc / hangs the driver
				// (observed white-screen startup hang in ZenlessZoneZero).
				std::vector<D3D12_RESOURCE_BARRIER> &unwrappedBarriers =
					mRuntimeState.barrierScratch;
				const D3D12_RESOURCE_BARRIER *activeBarriers = pBarriers;
				{
					DX12SubmitWakeTrace::CpuScope trace(DX12SubmitWakeTrace::CpuStage::BarrierUnwrap);
					DX12WrapperRuntimeUtils::UnwrapResourceBarrierArray(
						pBarriers, NumBarriers, &unwrappedBarriers, &activeBarriers);
				}
				DX12SubmitWakeTrace::CpuScope trace(DX12SubmitWakeTrace::CpuStage::BarrierForward);
				if (!CanReadback() || !DX12ReadbackHasWantedResources())
					mOrigResourceBarrier(mCommandList, NumBarriers, activeBarriers);
				else
					DX12ReadbackForwardBarriers(mCommandList, NumBarriers, activeBarriers, mOrigResourceBarrier);
				return;
			}
			DX12WrapperRuntimeUtils::ResourceBarrier(mCommandList, &mRuntimeState, NumBarriers, pBarriers, mOrigResourceBarrier, !CanReadback());
		}

		void STDMETHODCALLTYPE ExecuteBundle(ID3D12GraphicsCommandList *pCommandList) override
		{
			RestoreReloadedIaBindings();
			InvalidateIaSamples();
			auto *bundle = DX12WrapperRuntimeUtils::UnwrapGraphicsCommandList(pCommandList);
			const auto *state = DX12CommandListRuntime::GetStatePtrFast(bundle);
			if (!mRuntimeState.recordedGraphicsWork && DX12RuntimeState::UsesRenderedRecordingClock() &&
				state && state->recordedGraphicsWork)
				MarkRenderedGraphicsWork();
			// An unwrapped bundle may have changed either reference without a callback.
			if (!state || bundle == pCommandList)
				mRuntimeState.stencilRefs.reset();
			else if (state->stencilRefs)
				mRuntimeState.stencilRefs = state->stencilRefs;
			const auto gpu = MarkGpu(DX12GpuTimeline::Kind::ExecuteBundle);
			DX12SubmitWakeTrace::CpuScope trace(DX12SubmitWakeTrace::CpuStage::ExecuteBundle);
		DX12_PROF_STAGE_BEGIN(ExecuteBundle);
			// The bundle's tables were recorded against the game's heap:
			// restore it before the bundle observes descriptor-heap state.
			DX12ModFlushDrawSrvReplacement(mCommandList);
			// A bundle recorded with a mirror session needs its session heap
			// bound on this list while it executes (parent replay).
			DX12ModApplyBundleMirrorForExecuteBundle(mCommandList, bundle);
			DX12CommandListCommandRecorder::RecordExecuteBundle(bundle, nullptr);
			if (DX12Mcp::Tracing.load(std::memory_order_relaxed))
				DX12Mcp::Record(DX12Mcp::Operation::ExecuteBundle, mCommandList, bundle);
			mCommandList->ExecuteBundle(bundle);
			DX12ModRestoreBundleMirrorAfterExecuteBundle(mCommandList, bundle);
			DX12CommandListLifecycle::InvalidateAfterExecuteBundle(mCommandList);
			mRuntimeState.streamOutputMask = UINT_MAX;
		DX12_PROF_STAGE_END(ExecuteBundle);
		}

		void STDMETHODCALLTYPE SetDescriptorHeaps(UINT NumDescriptorHeaps, ID3D12DescriptorHeap *const *ppDescriptorHeaps) override
		{
			DX12SubmitWakeTrace::CpuScope trace(DX12SubmitWakeTrace::CpuStage::DescriptorHeaps);
			DX12_LAZY_PROF_API_SCOPE(SetDescriptorHeaps);
			// The game re-establishes heap state itself here: drop any
			// deferred draw-SRV restore silently (restoring first would be
			// overwritten by this very call, and the spec invalidates all
			// root table bindings on a heap change either way).
			DX12ModDropPendingDrawSrvRestore(mCommandList);
			// Four heaps fit on the stack; larger calls use heap storage.
			ID3D12DescriptorHeap *stackUnwrapped[4];
			ID3D12DescriptorHeap *const *activeHeaps = ppDescriptorHeaps;
			std::vector<ID3D12DescriptorHeap*> heapUnwrapped;
			if (ppDescriptorHeaps && NumDescriptorHeaps) {
				ID3D12DescriptorHeap **dest = stackUnwrapped;
				if (NumDescriptorHeaps > 4) {
					heapUnwrapped.resize(NumDescriptorHeaps);
					dest = heapUnwrapped.data();
				}
				for (UINT i = 0; i < NumDescriptorHeaps; ++i)
					dest[i] = DX12WrapperRuntimeUtils::UnwrapDescriptorHeap(ppDescriptorHeaps[i]);
				activeHeaps = dest;
			}
			if (!DX12WrapperRuntimeUtils::ShouldSkipComputeBinding()) {
				DX12CommandListComputeBindingFlow::CaptureDescriptorHeaps(
					mCommandList, &mRuntimeState, NumDescriptorHeaps, activeHeaps);
			}
			// Bundles with a mirror session must reference the session heap:
			// swap it in for the emitted call (the trackers captured the
			// game's logical heaps above). activeHeaps points to the mutable
			// unwrapped copy whenever a rewrite is possible.
			if (activeHeaps && NumDescriptorHeaps && mCommandListType == D3D12_COMMAND_LIST_TYPE_BUNDLE)
				DX12ModRewriteBundleDescriptorHeaps(
					mCommandList, NumDescriptorHeaps,
					const_cast<ID3D12DescriptorHeap **>(activeHeaps));

			if (mOrigSetDescriptorHeaps)
				mOrigSetDescriptorHeaps(
					mCommandList, NumDescriptorHeaps, activeHeaps);
			else
				mCommandList->SetDescriptorHeaps(
					NumDescriptorHeaps, activeHeaps);
		}

		void STDMETHODCALLTYPE SetComputeRootSignature(ID3D12RootSignature *pRootSignature) override
		{
			DX12SubmitWakeTrace::CpuScope trace(DX12SubmitWakeTrace::CpuStage::RootSignature);
			DX12_PROF_STAGE_BEGIN(RootSignature);
			DX12WrapperRuntimeUtils::SetComputeRootSignature(mCommandList,
				&mRuntimeState, pRootSignature, mOrigSetComputeRootSignature);
			DX12_PROF_STAGE_END(RootSignature);
		}

		void STDMETHODCALLTYPE SetGraphicsRootSignature(ID3D12RootSignature *pRootSignature) override
		{
			DX12SubmitWakeTrace::CpuScope trace(DX12SubmitWakeTrace::CpuStage::RootSignature);
			DX12_PROF_STAGE_BEGIN(RootSignature);
			DX12WrapperRuntimeUtils::SetGraphicsRootSignature(mCommandList,
				&mRuntimeState, pRootSignature, mOrigSetGraphicsRootSignature);
			DX12_PROF_STAGE_END(RootSignature);
		}

		void STDMETHODCALLTYPE SetComputeRootDescriptorTable(
			UINT RootParameterIndex, D3D12_GPU_DESCRIPTOR_HANDLE BaseDescriptor) override
		{
			DX12SubmitWakeTrace::CpuScope trace(DX12SubmitWakeTrace::CpuStage::RootTable);
			DX12_PROF_STAGE_BEGIN(RootDescTable);
			DX12WrapperRuntimeUtils::SetComputeRootDescriptorTable(
				mCommandList, &mRuntimeState, RootParameterIndex, BaseDescriptor, mOrigSetComputeRootDescriptorTable);
			DX12_PROF_STAGE_END(RootDescTable);
		}

		void STDMETHODCALLTYPE SetGraphicsRootDescriptorTable(
			UINT RootParameterIndex, D3D12_GPU_DESCRIPTOR_HANDLE BaseDescriptor) override
		{
			DX12SubmitWakeTrace::CpuScope trace(DX12SubmitWakeTrace::CpuStage::RootTable);
			DX12_PROF_STAGE_BEGIN(RootDescTable);
			DX12WrapperRuntimeUtils::SetGraphicsRootDescriptorTable(
				mCommandList, &mRuntimeState, RootParameterIndex, BaseDescriptor, mOrigSetGraphicsRootDescriptorTable);
			DX12_PROF_STAGE_END(RootDescTable);
		}

		void STDMETHODCALLTYPE SetComputeRoot32BitConstant(
			UINT RootParameterIndex, UINT SrcData, UINT DestOffsetIn32BitValues) override
		{
			DX12SubmitWakeTrace::CpuScope trace(DX12SubmitWakeTrace::CpuStage::RootValues);
			DX12_LAZY_PROF_API_SCOPE(SetComputeRootConstants);
			if (!DX12WrapperRuntimeUtils::ShouldSkipComputeBinding()) {
				DX12CommandListComputeBindingFlow::CaptureRoot32BitConstant(
					mCommandList, &mRuntimeState,
					RootParameterIndex, SrcData,
					DestOffsetIn32BitValues, false);
			}
			if (mOrigSetComputeRoot32BitConstant)
				mOrigSetComputeRoot32BitConstant(
					mCommandList,
					RootParameterIndex,
					SrcData,
					DestOffsetIn32BitValues);
			else
				mCommandList->SetComputeRoot32BitConstant(
					RootParameterIndex,
					SrcData,
					DestOffsetIn32BitValues);
		}

		void STDMETHODCALLTYPE SetGraphicsRoot32BitConstant(
			UINT RootParameterIndex, UINT SrcData, UINT DestOffsetIn32BitValues) override
		{
			DX12SubmitWakeTrace::CpuScope trace(DX12SubmitWakeTrace::CpuStage::RootValues);
			DX12_LAZY_PROF_API_SCOPE(SetGraphicsRootConstants);
			if (!DX12WrapperRuntimeUtils::ShouldSkipGraphicsBinding()) {
				DX12CommandListComputeBindingFlow::CaptureRoot32BitConstant(
					mCommandList, &mRuntimeState,
					RootParameterIndex, SrcData,
					DestOffsetIn32BitValues, true);
			}
			if (mOrigSetGraphicsRoot32BitConstant)
				mOrigSetGraphicsRoot32BitConstant(
					mCommandList,
					RootParameterIndex,
					SrcData,
					DestOffsetIn32BitValues);
			else
				mCommandList->SetGraphicsRoot32BitConstant(
					RootParameterIndex,
					SrcData,
					DestOffsetIn32BitValues);
		}

		void STDMETHODCALLTYPE SetComputeRoot32BitConstants(
			UINT RootParameterIndex, UINT Num32BitValuesToSet, const void *pSrcData, UINT DestOffsetIn32BitValues) override
		{
			DX12_LAZY_PROF_API_SCOPE(SetComputeRootConstants);
			if (!DX12WrapperRuntimeUtils::ShouldSkipComputeBinding()) {
				DX12CommandListComputeBindingFlow::CaptureRoot32BitConstants(
					mCommandList, &mRuntimeState,
					RootParameterIndex, Num32BitValuesToSet,
					pSrcData, DestOffsetIn32BitValues, false);
			}
			if (mOrigSetComputeRoot32BitConstants)
				mOrigSetComputeRoot32BitConstants(
					mCommandList,
					RootParameterIndex,
					Num32BitValuesToSet,
					pSrcData,
					DestOffsetIn32BitValues);
			else
				mCommandList->SetComputeRoot32BitConstants(
					RootParameterIndex,
					Num32BitValuesToSet,
					pSrcData,
					DestOffsetIn32BitValues);
		}

		void STDMETHODCALLTYPE SetGraphicsRoot32BitConstants(
			UINT RootParameterIndex, UINT Num32BitValuesToSet, const void *pSrcData, UINT DestOffsetIn32BitValues) override
		{
			DX12_LAZY_PROF_API_SCOPE(SetGraphicsRootConstants);
			if (!DX12WrapperRuntimeUtils::ShouldSkipGraphicsBinding()) {
				DX12CommandListComputeBindingFlow::CaptureRoot32BitConstants(
					mCommandList, &mRuntimeState,
					RootParameterIndex, Num32BitValuesToSet,
					pSrcData, DestOffsetIn32BitValues, true);
			}
			if (mOrigSetGraphicsRoot32BitConstants)
				mOrigSetGraphicsRoot32BitConstants(
					mCommandList,
					RootParameterIndex,
					Num32BitValuesToSet,
					pSrcData,
					DestOffsetIn32BitValues);
			else
				mCommandList->SetGraphicsRoot32BitConstants(
					RootParameterIndex,
					Num32BitValuesToSet,
					pSrcData,
					DestOffsetIn32BitValues);
		}

		void STDMETHODCALLTYPE SetComputeRootConstantBufferView(UINT RootParameterIndex, D3D12_GPU_VIRTUAL_ADDRESS BufferLocation) override
		{
			DX12SubmitWakeTrace::CpuScope trace(DX12SubmitWakeTrace::CpuStage::RootValues);
		DX12_PROF_STAGE_BEGIN(SetComputeCBV);
			if (!DX12WrapperRuntimeUtils::ShouldSkipComputeBinding()) {
				DX12CommandListComputeBindingFlow::CaptureRootDescriptor(
					mCommandList, &mRuntimeState,
					RootParameterIndex, D3D12_ROOT_PARAMETER_TYPE_CBV,
					BufferLocation, false);
			}
			if (mOrigSetComputeRootConstantBufferView)
				mOrigSetComputeRootConstantBufferView(
					mCommandList, RootParameterIndex, BufferLocation);
			else
				mCommandList->SetComputeRootConstantBufferView(
					RootParameterIndex, BufferLocation);
		DX12_PROF_STAGE_END(SetComputeCBV);
		}

		void STDMETHODCALLTYPE SetGraphicsRootConstantBufferView(UINT RootParameterIndex, D3D12_GPU_VIRTUAL_ADDRESS BufferLocation) override
		{
			DX12SubmitWakeTrace::CpuScope trace(DX12SubmitWakeTrace::CpuStage::RootValues);
		DX12_PROF_STAGE_BEGIN(SetGraphicsCBV);
			if (!DX12WrapperRuntimeUtils::ShouldSkipGraphicsBinding()) {
				DX12CommandListComputeBindingFlow::CaptureRootDescriptor(
					mCommandList, &mRuntimeState,
					RootParameterIndex, D3D12_ROOT_PARAMETER_TYPE_CBV,
					BufferLocation, true);
			}
			if (mOrigSetGraphicsRootConstantBufferView)
				mOrigSetGraphicsRootConstantBufferView(
					mCommandList, RootParameterIndex, BufferLocation);
			else
				mCommandList->SetGraphicsRootConstantBufferView(
					RootParameterIndex, BufferLocation);
		DX12_PROF_STAGE_END(SetGraphicsCBV);
		}

		void STDMETHODCALLTYPE SetComputeRootShaderResourceView(UINT RootParameterIndex, D3D12_GPU_VIRTUAL_ADDRESS BufferLocation) override
		{
		DX12_PROF_STAGE_BEGIN(SetComputeSRV);
			if (!DX12WrapperRuntimeUtils::ShouldSkipComputeBinding()) {
				DX12CommandListComputeBindingFlow::CaptureRootDescriptor(
					mCommandList, &mRuntimeState,
					RootParameterIndex, D3D12_ROOT_PARAMETER_TYPE_SRV,
					BufferLocation, false);
			}
			if (mOrigSetComputeRootShaderResourceView)
				mOrigSetComputeRootShaderResourceView(
					mCommandList, RootParameterIndex, BufferLocation);
			else
				mCommandList->SetComputeRootShaderResourceView(
					RootParameterIndex, BufferLocation);
		DX12_PROF_STAGE_END(SetComputeSRV);
		}

		void STDMETHODCALLTYPE SetGraphicsRootShaderResourceView(UINT RootParameterIndex, D3D12_GPU_VIRTUAL_ADDRESS BufferLocation) override
		{
		DX12_PROF_STAGE_BEGIN(SetGraphicsSRV);
			if (!DX12WrapperRuntimeUtils::ShouldSkipGraphicsBinding()) {
				DX12CommandListComputeBindingFlow::CaptureRootDescriptor(
					mCommandList, &mRuntimeState,
					RootParameterIndex, D3D12_ROOT_PARAMETER_TYPE_SRV,
					BufferLocation, true);
			}
			if (mOrigSetGraphicsRootShaderResourceView)
				mOrigSetGraphicsRootShaderResourceView(
					mCommandList, RootParameterIndex, BufferLocation);
			else
				mCommandList->SetGraphicsRootShaderResourceView(
					RootParameterIndex, BufferLocation);
		DX12_PROF_STAGE_END(SetGraphicsSRV);
		}

		void STDMETHODCALLTYPE SetComputeRootUnorderedAccessView(UINT RootParameterIndex, D3D12_GPU_VIRTUAL_ADDRESS BufferLocation) override
		{
		DX12_PROF_STAGE_BEGIN(SetComputeUAV);
			if (!DX12WrapperRuntimeUtils::ShouldSkipComputeBinding()) {
				DX12CommandListComputeBindingFlow::CaptureRootDescriptor(
					mCommandList, &mRuntimeState,
					RootParameterIndex, D3D12_ROOT_PARAMETER_TYPE_UAV,
					BufferLocation, false);
			}
			if (mOrigSetComputeRootUnorderedAccessView)
				mOrigSetComputeRootUnorderedAccessView(
					mCommandList, RootParameterIndex, BufferLocation);
			else
				mCommandList->SetComputeRootUnorderedAccessView(
					RootParameterIndex, BufferLocation);
		DX12_PROF_STAGE_END(SetComputeUAV);
		}

		void STDMETHODCALLTYPE SetGraphicsRootUnorderedAccessView(UINT RootParameterIndex, D3D12_GPU_VIRTUAL_ADDRESS BufferLocation) override
		{
		DX12_PROF_STAGE_BEGIN(SetGraphicsUAV);
			if (!DX12WrapperRuntimeUtils::ShouldSkipGraphicsBinding()) {
				DX12CommandListComputeBindingFlow::CaptureRootDescriptor(
					mCommandList, &mRuntimeState,
					RootParameterIndex, D3D12_ROOT_PARAMETER_TYPE_UAV,
					BufferLocation, true);
			}
			if (mOrigSetGraphicsRootUnorderedAccessView)
				mOrigSetGraphicsRootUnorderedAccessView(
					mCommandList, RootParameterIndex, BufferLocation);
			else
				mCommandList->SetGraphicsRootUnorderedAccessView(
					RootParameterIndex, BufferLocation);
		DX12_PROF_STAGE_END(SetGraphicsUAV);
		}

		void STDMETHODCALLTYPE IASetIndexBuffer(const D3D12_INDEX_BUFFER_VIEW *pView) override
		{
			RestoreReloadedIaBindings();
			DX12SubmitWakeTrace::CpuScope trace(DX12SubmitWakeTrace::CpuStage::InputAssembly);
			if (DX12HotPathState::skipAll &&
				!DX12HotPathState::trackImplicitIndexBuffers.load(std::memory_order_relaxed) &&
				mOrigIASetIndexBuffer) {
				DX12_LAZY_PROF_API_SCOPE(IASetIndexBuffer);
				mOrigIASetIndexBuffer(mCommandList, pView);
				return;
			}
		DX12_PROF_STAGE_BEGIN(IASetIndexBuf);
			DX12WrapperRuntimeUtils::IASetIndexBuffer(
				mCommandList, &mRuntimeState, pView, mOrigIASetIndexBuffer);
		DX12_PROF_STAGE_END(IASetIndexBuf);
		}

		void STDMETHODCALLTYPE IASetVertexBuffers(UINT StartSlot, UINT NumViews, const D3D12_VERTEX_BUFFER_VIEW *pViews) override
		{
			RestoreReloadedIaBindings();
			DX12SubmitWakeTrace::CpuScope trace(DX12SubmitWakeTrace::CpuStage::InputAssembly);
			if (DX12HotPathState::skipAll && mOrigIASetVertexBuffers) {
				DX12_LAZY_PROF_API_SCOPE(IASetVertexBuffers);
				mOrigIASetVertexBuffers(mCommandList, StartSlot, NumViews, pViews);
				return;
			}
		DX12_PROF_STAGE_BEGIN(IASetVertexBuf);
			DX12WrapperRuntimeUtils::IASetVertexBuffers(
				mCommandList, &mRuntimeState, StartSlot, NumViews, pViews, mOrigIASetVertexBuffers);
		DX12_PROF_STAGE_END(IASetVertexBuf);
		}

		void STDMETHODCALLTYPE SOSetTargets(UINT StartSlot, UINT NumViews, const D3D12_STREAM_OUTPUT_BUFFER_VIEW *pViews) override
		{
		DX12_PROF_STAGE_BEGIN(SOSetTargets);
			if (!DX12InternalReplayState::IsActive() && StartSlot <= D3D12_SO_BUFFER_SLOT_COUNT &&
				NumViews <= D3D12_SO_BUFFER_SLOT_COUNT - StartSlot) {
				for (UINT i = 0; i < NumViews; ++i) {
					const UINT slot = StartSlot + i;
					const UINT bit = 1u << slot;
					if (pViews && pViews[i].BufferLocation) {
						mRuntimeState.streamOutputMask |= bit;
						mRuntimeState.streamOutputViews[slot] = pViews[i];
						if (pViews[i].BufferFilledSizeLocation)
							mRuntimeState.soFilledSizeByBufferVa[pViews[i].BufferLocation] = pViews[i].BufferFilledSizeLocation;
						InvalidateIaSamples();
					} else {
						mRuntimeState.streamOutputMask &= ~bit;
						mRuntimeState.streamOutputViews[slot] = {};
					}
				}
			}
			mCommandList->SOSetTargets(StartSlot, NumViews, pViews);
		DX12_PROF_STAGE_END(SOSetTargets);
		}

		void STDMETHODCALLTYPE OMSetRenderTargets(
			UINT NumRenderTargetDescriptors, const D3D12_CPU_DESCRIPTOR_HANDLE *pRenderTargetDescriptors,
			BOOL RTsSingleHandleToDescriptorRange, const D3D12_CPU_DESCRIPTOR_HANDLE *pDepthStencilDescriptor) override
		{
			DX12SubmitWakeTrace::CpuScope trace(DX12SubmitWakeTrace::CpuStage::OutputMerger);
			if (!DX12InternalReplayState::IsActive()) {
				const UINT newCount = (NumRenderTargetDescriptors > 0 && pRenderTargetDescriptors)
					? (std::min<UINT>)(NumRenderTargetDescriptors, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT) : 0;
				std::array<D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT> newRtvs{};
				UINT effectiveCount = 0;
				if (newCount > 0) {
					if (RTsSingleHandleToDescriptorRange && pRenderTargetDescriptors[0].ptr != 0) {
						if (!mRuntimeState.omRtvIncrement && mRuntimeState.device) {
							mRuntimeState.omRtvIncrement = mRuntimeState.device->GetDescriptorHandleIncrementSize(
								D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
						}
						for (UINT i = 0; i < newCount; ++i) {
							newRtvs[i].ptr = pRenderTargetDescriptors[0].ptr +
								SIZE_T(i) * mRuntimeState.omRtvIncrement;
						}
						effectiveCount = newCount;
					} else if (!RTsSingleHandleToDescriptorRange) {
						for (UINT i = 0; i < newCount; ++i) {
							newRtvs[i] = pRenderTargetDescriptors[i];
							if (newRtvs[i].ptr != 0)
								effectiveCount = i + 1;
						}
					}
				}
				const D3D12_CPU_DESCRIPTOR_HANDLE newDsv = pDepthStencilDescriptor ? *pDepthStencilDescriptor : D3D12_CPU_DESCRIPTOR_HANDLE{};
				if (!mRuntimeState.deferredRenderPassDraws.empty()) {
					bool changedTargets = (effectiveCount != mRuntimeState.omColorTargetCount ||
						newDsv.ptr != mRuntimeState.omDsv.ptr);
					for (UINT i = 0; !changedTargets && i < effectiveCount; ++i) {
						if (newRtvs[i].ptr != mRuntimeState.omRtvs[i].ptr)
							changedTargets = true;
					}
					if (changedTargets)
						FlushDeferredRenderPassDraws("OMSetRenderTargets");
				}
				mRuntimeState.omColorTargetCount = effectiveCount;
				mRuntimeState.omRtvs = newRtvs;
				mRuntimeState.omDsv = newDsv;
				mRuntimeState.deferredPassResourcesResolved = false;
				mRuntimeState.deferredPassRtvResources = {};
				mRuntimeState.deferredPassDsvResource = nullptr;
				mRuntimeState.hasDepthStencilBound = (pDepthStencilDescriptor != nullptr && pDepthStencilDescriptor->ptr != 0);
				const UINT64 omFlags = DX12HotPathState::HookWorkFlags.load(std::memory_order_relaxed);
				const bool allowCallerOutputs =
					DX12StageGates::Enabled(DX12StageGates::Gate::ModExecute) ||
					(omFlags & (DX12HotPathState::FLAG_FRAME_ANALYSIS_ACTIVE |
						DX12HotPathState::FLAG_HUNT_ENABLED |
						DX12HotPathState::FLAG_SHADER_DUMP_ACTIVE)) != 0;
				if (allowCallerOutputs) {
					const UINT64 generation = gDX12CallerOutputGeneration.load(std::memory_order_acquire);
					const bool capture = DX12FrameAnalysisState::CapturesDraws();
					const bool huntRt = DX12HuntTracksRenderTargets();
					if (generation || capture || huntRt || mRuntimeState.callerOutputs.HasMetadata()) {
						mRuntimeState.callerOutputs.Remember(mRuntimeState.device, NumRenderTargetDescriptors,
							pRenderTargetDescriptors, RTsSingleHandleToDescriptorRange != FALSE,
							pDepthStencilDescriptor, generation, capture || huntRt || generation != 0);
					}
				} else if (mRuntimeState.callerOutputs.HasMetadata() || mRuntimeState.callerOutputs.HasSavedViews()) {
					mRuntimeState.callerOutputs.Invalidate();
				}
			}
			if (DX12Mcp::Tracing.load(std::memory_order_relaxed))
				DX12Mcp::Record(DX12Mcp::Operation::RenderTargets, mCommandList, nullptr, nullptr, 0, 0, 0,
					NumRenderTargetDescriptors, pDepthStencilDescriptor != nullptr, RTsSingleHandleToDescriptorRange);
			mCommandList->OMSetRenderTargets(
				NumRenderTargetDescriptors, pRenderTargetDescriptors,
				RTsSingleHandleToDescriptorRange, pDepthStencilDescriptor);
		}

		void STDMETHODCALLTYPE ClearDepthStencilView(
			D3D12_CPU_DESCRIPTOR_HANDLE DepthStencilView, D3D12_CLEAR_FLAGS ClearFlags,
			FLOAT Depth, UINT8 Stencil, UINT NumRects, const D3D12_RECT *pRects) override
		{
			if (!mRuntimeState.deferredRenderPassDraws.empty() && !DX12InternalReplayState::IsActive() &&
				DepthStencilView.ptr != 0 && DepthStencilView.ptr == mRuntimeState.omDsv.ptr) {
				FlushDeferredRenderPassDraws("ClearDSV");
			}
			const auto gpu = MarkGpu(DX12GpuTimeline::Kind::ClearDepth, DepthStencilView.ptr, NumRects, ClearFlags);
			if (DX12Mcp::Tracing.load(std::memory_order_relaxed)) {
				DX12DescriptorSummary clearSummary{};
				ID3D12Resource *clearRes = nullptr;
				if (DX12LookupLightOutputView(DepthStencilView.ptr, &clearSummary) && clearSummary.resource)
					clearRes = clearSummary.resource;
				else if (DX12FindDescriptorSummaryByCpuHandleLight(DepthStencilView.ptr, &clearSummary) && clearSummary.resource)
					clearRes = clearSummary.resource;
				DX12Mcp::Record(DX12Mcp::Operation::ClearDepth, mCommandList, clearRes, nullptr, DepthStencilView.ptr,
					0, 0, ClearFlags, NumRects, Stencil);
			}
			DX12ClearEventHandle clearEvent;
			const bool skipClear = DX12HasActiveClearEvent(DX12ClearEventKind::DepthStencilView) &&
				DX12RunClearEventPre(DX12ClearEventKind::DepthStencilView, mCommandList, DepthStencilView, nullptr, clearEvent);
			if (!skipClear) {
				++mRuntimeState.depthWriteVersion;
				mCommandList->ClearDepthStencilView(
					DepthStencilView, ClearFlags, Depth, Stencil, NumRects, pRects);
				const UINT64 flags = DX12HotPathState::HookWorkFlags;
				if (DX12DHashIsActive() || DX12HotPathState::NeedsTextureHashTracking(flags)) {
					DX12DescriptorSummary viewSummary{};
					if (DX12LookupLightOutputView(DepthStencilView.ptr, &viewSummary) && viewSummary.resource) {
						DX12DHashRecordCommandListClearAll(mCommandList, viewSummary.resource);
						if (DX12HotPathState::trackTextureUpdates.load(std::memory_order_relaxed) == 1)
							DX12InvalidateTextureHash(viewSummary.resource);
					}
				}
			}
			if (clearEvent)
				DX12RunClearEventPost(clearEvent);
		}

		void STDMETHODCALLTYPE ClearRenderTargetView(
			D3D12_CPU_DESCRIPTOR_HANDLE RenderTargetView, const FLOAT ColorRGBA[4],
			UINT NumRects, const D3D12_RECT *pRects) override
		{
			if (!mRuntimeState.deferredRenderPassDraws.empty() && !DX12InternalReplayState::IsActive() &&
				mRuntimeState.MatchesOmRtvHandle(RenderTargetView.ptr)) {
				FlushDeferredRenderPassDraws("ClearRTV");
			}
			const auto gpu = MarkGpu(DX12GpuTimeline::Kind::ClearColor, RenderTargetView.ptr, NumRects);
			if (DX12Mcp::Tracing.load(std::memory_order_relaxed)) {
				DX12DescriptorSummary clearSummary{};
				ID3D12Resource *clearRes = nullptr;
				if (DX12LookupLightOutputView(RenderTargetView.ptr, &clearSummary) && clearSummary.resource)
					clearRes = clearSummary.resource;
				else if (DX12FindDescriptorSummaryByCpuHandleLight(RenderTargetView.ptr, &clearSummary) && clearSummary.resource)
					clearRes = clearSummary.resource;
				DX12Mcp::Record(DX12Mcp::Operation::ClearColor, mCommandList, clearRes, nullptr, RenderTargetView.ptr,
					0, 0, NumRects);
			}
			DX12ClearEventHandle clearEvent;
			const bool skipClear = DX12HasActiveClearEvent(DX12ClearEventKind::RenderTargetView) &&
				DX12RunClearEventPre(DX12ClearEventKind::RenderTargetView, mCommandList, RenderTargetView, nullptr, clearEvent);
			if (!skipClear) {
				mCommandList->ClearRenderTargetView(RenderTargetView, ColorRGBA, NumRects, pRects);
				const UINT64 flags = DX12HotPathState::HookWorkFlags;
				if (DX12DHashIsActive() || DX12HotPathState::NeedsTextureHashTracking(flags)) {
					DX12DescriptorSummary viewSummary{};
					if (DX12LookupLightOutputView(RenderTargetView.ptr, &viewSummary) && viewSummary.resource) {
						DX12DHashRecordCommandListClearAll(mCommandList, viewSummary.resource);
						if (DX12HotPathState::trackTextureUpdates.load(std::memory_order_relaxed) == 1)
							DX12InvalidateTextureHash(viewSummary.resource);
					}
				}
			}
			if (clearEvent)
				DX12RunClearEventPost(clearEvent);
		}

		void STDMETHODCALLTYPE ClearUnorderedAccessViewUint(
			D3D12_GPU_DESCRIPTOR_HANDLE ViewGPUHandleInCurrentHeap,
			D3D12_CPU_DESCRIPTOR_HANDLE ViewCPUHandle, ID3D12Resource *pResource,
			const UINT Values[4], UINT NumRects, const D3D12_RECT *pRects) override
		{
			const auto gpu = MarkGpu(DX12GpuTimeline::Kind::ClearUav, NumRects);
			DX12_LAZY_PROF_API_SCOPE(ClearUnorderedAccessView);
			// The GPU handle resolves against the currently bound heap:
			// flush a deferred draw-SRV restore first.
			DX12ModFlushDrawSrvReplacement(mCommandList);
			if (DX12HotPathState::NeedsPreSkinProbe(
					DX12HotPathState::HookWorkFlags.load(std::memory_order_relaxed)))
				DX12CommandListRuntime::BumpIaContentEpoch(&mRuntimeState);
			auto *resource = DX12WrapperRuntimeUtils::UnwrapResource(pResource);
			DX12ClearEventHandle clearEvent;
			const bool skipClear = DX12HasActiveClearEvent(DX12ClearEventKind::UnorderedAccessViewUint) &&
				DX12RunClearEventPre(DX12ClearEventKind::UnorderedAccessViewUint, mCommandList, ViewCPUHandle, resource, clearEvent);
			if (!skipClear) {
				InvalidateIaSamples(resource);
				mCommandList->ClearUnorderedAccessViewUint(
					ViewGPUHandleInCurrentHeap, ViewCPUHandle,
					resource, Values, NumRects, pRects);
				if (resource) {
					const auto desc = resource->GetDesc();
					if (desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
						DX12InvalidateBufferContent(resource);
						DX12StoreCbv::MarkDefaultBufferGpuWritten(resource);
					} else {
						DX12DHashRecordCommandListClearAll(mCommandList, resource);
						if (DX12HotPathState::trackTextureUpdates.load(std::memory_order_relaxed) == 1)
							DX12InvalidateTextureHash(resource);
					}
				}
			}
			if (clearEvent)
				DX12RunClearEventPost(clearEvent);
		}

		void STDMETHODCALLTYPE ClearUnorderedAccessViewFloat(
			D3D12_GPU_DESCRIPTOR_HANDLE ViewGPUHandleInCurrentHeap,
			D3D12_CPU_DESCRIPTOR_HANDLE ViewCPUHandle, ID3D12Resource *pResource,
			const FLOAT Values[4], UINT NumRects, const D3D12_RECT *pRects) override
		{
			const auto gpu = MarkGpu(DX12GpuTimeline::Kind::ClearUav, NumRects);
			DX12_LAZY_PROF_API_SCOPE(ClearUnorderedAccessView);
			// The GPU handle resolves against the currently bound heap:
			// flush a deferred draw-SRV restore first.
			DX12ModFlushDrawSrvReplacement(mCommandList);
			if (DX12HotPathState::NeedsPreSkinProbe(
					DX12HotPathState::HookWorkFlags.load(std::memory_order_relaxed)))
				DX12CommandListRuntime::BumpIaContentEpoch(&mRuntimeState);
			auto *resource = DX12WrapperRuntimeUtils::UnwrapResource(pResource);
			DX12ClearEventHandle clearEvent;
			const bool skipClear = DX12HasActiveClearEvent(DX12ClearEventKind::UnorderedAccessViewFloat) &&
				DX12RunClearEventPre(DX12ClearEventKind::UnorderedAccessViewFloat, mCommandList, ViewCPUHandle, resource, clearEvent);
			if (!skipClear) {
				InvalidateIaSamples(resource);
				mCommandList->ClearUnorderedAccessViewFloat(
					ViewGPUHandleInCurrentHeap, ViewCPUHandle,
					resource, Values, NumRects, pRects);
				if (resource) {
					const auto desc = resource->GetDesc();
					if (desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
						DX12InvalidateBufferContent(resource);
						DX12StoreCbv::MarkDefaultBufferGpuWritten(resource);
					} else {
						DX12DHashRecordCommandListClearAll(mCommandList, resource);
						if (DX12HotPathState::trackTextureUpdates.load(std::memory_order_relaxed) == 1)
							DX12InvalidateTextureHash(resource);
					}
				}
			}
			if (clearEvent)
				DX12RunClearEventPost(clearEvent);
		}

		void STDMETHODCALLTYPE DiscardResource(ID3D12Resource *pResource, const D3D12_DISCARD_REGION *pRegion) override
		{
			const auto gpu = MarkGpu(DX12GpuTimeline::Kind::Discard);
		DX12_PROF_STAGE_BEGIN(DiscardResource);
			auto *resource = DX12WrapperRuntimeUtils::UnwrapResource(pResource);
			if (!mRuntimeState.deferredRenderPassDraws.empty() && !DX12InternalReplayState::IsActive() &&
				mRuntimeState.MatchesDeferredPassTargetResource(resource)) {
				FlushDeferredRenderPassDraws("DiscardResource");
			}
			InvalidateIaSamples(resource);
			mCommandList->DiscardResource(resource, pRegion);
			if (resource) {
				const auto desc = resource->GetDesc();
				if (desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
					DX12InvalidateBufferContent(resource);
				} else {
					DX12DHashRecordCommandListClearAll(mCommandList, resource);
					if (DX12HotPathState::trackTextureUpdates.load(std::memory_order_relaxed) == 1)
						DX12InvalidateTextureHash(resource);
				}
			}
		DX12_PROF_STAGE_END(DiscardResource);
		}

		void STDMETHODCALLTYPE BeginQuery(ID3D12QueryHeap *pQueryHeap, D3D12_QUERY_TYPE Type, UINT Index) override
		{
		DX12_PROF_STAGE_BEGIN(BeginQuery);
			mCommandList->BeginQuery(DX12WrapperRuntimeUtils::UnwrapQueryHeap(pQueryHeap), Type, Index);
		DX12_PROF_STAGE_END(BeginQuery);
		}

		void STDMETHODCALLTYPE EndQuery(ID3D12QueryHeap *pQueryHeap, D3D12_QUERY_TYPE Type, UINT Index) override
		{
		DX12_PROF_STAGE_BEGIN(EndQuery);
			mCommandList->EndQuery(DX12WrapperRuntimeUtils::UnwrapQueryHeap(pQueryHeap), Type, Index);
		DX12_PROF_STAGE_END(EndQuery);
		}

		void STDMETHODCALLTYPE ResolveQueryData(
			ID3D12QueryHeap *pQueryHeap, D3D12_QUERY_TYPE Type, UINT StartIndex,
			UINT NumQueries, ID3D12Resource *pDestinationBuffer, UINT64 AlignedDestinationBufferOffset) override
		{
			auto *destination = DX12WrapperRuntimeUtils::UnwrapResource(pDestinationBuffer);
			InvalidateIaSamples(destination);
			mCommandList->ResolveQueryData(
				DX12WrapperRuntimeUtils::UnwrapQueryHeap(pQueryHeap), Type, StartIndex, NumQueries,
				destination, AlignedDestinationBufferOffset);
			if (destination) {
				DX12InvalidateBufferContent(destination);
				DX12StoreCbv::MarkDefaultBufferGpuWritten(destination);
			}
		}

		void STDMETHODCALLTYPE SetPredication(
			ID3D12Resource *pBuffer, UINT64 AlignedBufferOffset, D3D12_PREDICATION_OP Operation) override
		{
			mCommandList->SetPredication(
				DX12WrapperRuntimeUtils::UnwrapResource(pBuffer), AlignedBufferOffset, Operation);
			mPredicated = pBuffer != nullptr;
			mRuntimeState.independentComputeAllowed = CanReadback();
		}

		void STDMETHODCALLTYPE SetMarker(UINT Metadata, const void *pData, UINT Size) override
		{
		DX12_PROF_STAGE_BEGIN(SetMarker);
			mCommandList->SetMarker(Metadata, pData, Size);
		DX12_PROF_STAGE_END(SetMarker);
		}

		void STDMETHODCALLTYPE BeginEvent(UINT Metadata, const void *pData, UINT Size) override
		{
		DX12_PROF_STAGE_BEGIN(BeginEvent);
			mCommandList->BeginEvent(Metadata, pData, Size);
		DX12_PROF_STAGE_END(BeginEvent);
		}

		void STDMETHODCALLTYPE EndEvent() override
		{
		DX12_PROF_STAGE_BEGIN(EndEvent);
			mCommandList->EndEvent();
		DX12_PROF_STAGE_END(EndEvent);
		}

		void STDMETHODCALLTYPE ExecuteIndirect(
			ID3D12CommandSignature *pCommandSignature, UINT MaxCommandCount,
			ID3D12Resource *pArgumentBuffer, UINT64 ArgumentBufferOffset,
			ID3D12Resource *pCountBuffer, UINT64 CountBufferOffset) override
		{
			RestoreReloadedIaBindings();
			InvalidateIaSamples();
			const auto terminal = DX12ExecuteIndirectRuntime::TerminalArgument(pCommandSignature);
			const auto type = DX12ExecuteIndirectRuntime::CallType(terminal);
			const bool draw = type == DrawCall::DrawInstancedIndirect || type == DrawCall::DrawIndexedInstancedIndirect;
			if (draw) {
				++mRuntimeState.callNumbers->draw;
				DX12CommandListRuntime::IncrementGlobalDrawCount();
			} else if (type == DrawCall::DispatchIndirect) {
				++mRuntimeState.callNumbers->dispatch;
				DX12CommandListRuntime::IncrementGlobalDispatchCount();
			}
			if (MaxCommandCount && !mRuntimeState.recordedGraphicsWork && DX12RuntimeState::UsesRenderedRecordingClock() &&
				(draw || terminal == D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH))
				MarkRenderedGraphicsWork();
			const auto gpu = MarkGpu(DX12GpuTimeline::Kind::ExecuteIndirect, MaxCommandCount, ArgumentBufferOffset, CountBufferOffset);
			DX12SubmitWakeTrace::CpuScope trace(DX12SubmitWakeTrace::CpuStage::ExecuteIndirect);
			if (DX12Mcp::Tracing.load(std::memory_order_relaxed))
				DX12Mcp::RecordCall(DX12Mcp::Operation::ExecuteIndirect, mCommandList, mRuntimeState,
					ArgumentBufferOffset, CountBufferOffset, MaxCommandCount, 0, 0,
					DX12WrapperRuntimeUtils::UnwrapResource(pArgumentBuffer),
					DX12WrapperRuntimeUtils::UnwrapResource(pCountBuffer),
					0, type == DrawCall::DispatchIndirect);
			std::optional<DX12Mcp::LiveCall> capture;
			std::optional<DX12Mcp::ActiveRecordingScope> mcpRecScope;
			if (DX12Mcp::LiveCaptureId.load(std::memory_order_relaxed)) {
				capture.emplace(mCommandList, mRuntimeState, mMcpRecording, DX12Mcp::Call::ExecuteIndirect,
					MaxCommandCount, 0, CanReadback(),
					DX12WrapperRuntimeUtils::UnwrapResource(pArgumentBuffer), ArgumentBufferOffset);
				mcpRecScope.emplace(mCommandList, &mMcpRecording, CanReadback());
			}
			DX12WrapperRuntimeUtils::ExecuteIndirect(
				mCommandList,
				mRuntimeState,
				pCommandSignature,
				type,
				MaxCommandCount,
				pArgumentBuffer,
				ArgumentBufferOffset,
				pCountBuffer,
				CountBufferOffset,
				mOrigExecuteIndirect);
		}

		void STDMETHODCALLTYPE AtomicCopyBufferUINT(
			ID3D12Resource *pDstBuffer, UINT64 DstOffset, ID3D12Resource *pSrcBuffer,
			UINT64 SrcOffset, UINT Dependencies, ID3D12Resource *const *ppDependentResources,
			const D3D12_SUBRESOURCE_RANGE_UINT64 *pDependentSubresourceRanges) override
		{
			ID3D12GraphicsCommandList1 *commandList1 = CommandList1Raw();
			if (!commandList1)
				return;
			std::vector<ID3D12Resource*> dependentResources;
			ID3D12Resource *const *activeDependentResources = ppDependentResources;
			DX12WrapperRuntimeUtils::UnwrapResourceArray(
				ppDependentResources, Dependencies, &dependentResources, &activeDependentResources);
			auto *destination = DX12WrapperRuntimeUtils::UnwrapResource(pDstBuffer);
			InvalidateIaSamples(destination);
			commandList1->AtomicCopyBufferUINT(
				destination, DstOffset,
				DX12WrapperRuntimeUtils::UnwrapResource(pSrcBuffer), SrcOffset,
				Dependencies, activeDependentResources, pDependentSubresourceRanges);
			if (destination) {
				DX12InvalidateBufferContentRange(destination, DstOffset, sizeof(UINT));
				DX12StoreCbv::MarkDefaultBufferGpuWritten(destination);
			}
		}

		void STDMETHODCALLTYPE AtomicCopyBufferUINT64(
			ID3D12Resource *pDstBuffer, UINT64 DstOffset, ID3D12Resource *pSrcBuffer,
			UINT64 SrcOffset, UINT Dependencies, ID3D12Resource *const *ppDependentResources,
			const D3D12_SUBRESOURCE_RANGE_UINT64 *pDependentSubresourceRanges) override
		{
			ID3D12GraphicsCommandList1 *commandList1 = CommandList1Raw();
			if (!commandList1)
				return;
			std::vector<ID3D12Resource*> dependentResources;
			ID3D12Resource *const *activeDependentResources = ppDependentResources;
			DX12WrapperRuntimeUtils::UnwrapResourceArray(
				ppDependentResources, Dependencies, &dependentResources, &activeDependentResources);
			auto *destination = DX12WrapperRuntimeUtils::UnwrapResource(pDstBuffer);
			InvalidateIaSamples(destination);
			commandList1->AtomicCopyBufferUINT64(
				destination, DstOffset,
				DX12WrapperRuntimeUtils::UnwrapResource(pSrcBuffer), SrcOffset,
				Dependencies, activeDependentResources, pDependentSubresourceRanges);
			if (destination) {
				DX12InvalidateBufferContentRange(destination, DstOffset, sizeof(UINT64));
				DX12StoreCbv::MarkDefaultBufferGpuWritten(destination);
			}
		}

		void STDMETHODCALLTYPE OMSetDepthBounds(FLOAT Min, FLOAT Max) override
		{
		DX12_PROF_STAGE_BEGIN(OMSetDepthBounds);
			ID3D12GraphicsCommandList1 *commandList1 = CommandList1Raw();
			if (commandList1) {
				commandList1->OMSetDepthBounds(Min, Max);
			}
		DX12_PROF_STAGE_END(OMSetDepthBounds);
		}

		void STDMETHODCALLTYPE SetSamplePositions(
			UINT NumSamplesPerPixel, UINT NumPixels, D3D12_SAMPLE_POSITION *pSamplePositions) override
		{
			ID3D12GraphicsCommandList1 *commandList1 = CommandList1Raw();
			if (commandList1) {
				commandList1->SetSamplePositions(NumSamplesPerPixel, NumPixels, pSamplePositions);
			}
		}

		void STDMETHODCALLTYPE ResolveSubresourceRegion(
			ID3D12Resource *pDstResource, UINT DstSubresource, UINT DstX, UINT DstY,
			ID3D12Resource *pSrcResource, UINT SrcSubresource, RECT *pSrcRect,
			DXGI_FORMAT Format, D3D12_RESOLVE_MODE ResolveMode) override
		{
			const auto gpu = MarkGpu(DX12GpuTimeline::Kind::Resolve, DstSubresource, SrcSubresource);
			ID3D12GraphicsCommandList1 *commandList1 = CommandList1Raw();
			if (!commandList1)
				return;
			const UINT64 flags = DX12HotPathState::HookWorkFlags;
			if (DX12HotPathState::NeedsPreSkinProbe(flags))
				DX12CommandListRuntime::BumpIaContentEpoch(&mRuntimeState);
			auto *dst = DX12WrapperRuntimeUtils::UnwrapResource(pDstResource);
			auto *src = DX12WrapperRuntimeUtils::UnwrapResource(pSrcResource);
			InvalidateIaSamples(dst);
			commandList1->ResolveSubresourceRegion(
				dst, DstSubresource, DstX, DstY, src, SrcSubresource,
				pSrcRect, Format, ResolveMode);
			if (dst) {
				DX12DHashRecordCommandListResolve(mCommandList, dst, DstSubresource, src, SrcSubresource);
				if (DX12HotPathState::trackTextureUpdates.load(std::memory_order_relaxed) != 2 &&
					DX12HotPathState::NeedsTextureHashTracking(flags)) {
					DX12MarkResourceHashContaminated(dst, DstSubresource, src, SrcSubresource,
						DX12HashContaminationCopySubresource, pSrcRect != nullptr || DstX != 0 || DstY != 0);
				}
				if (DstSubresource == 0 && DX12HotPathState::NeedsTextureHashTracking(flags))
					DX12ReadbackRecordTexture(mCommandList, dst, nullptr);
			}
		}

		void STDMETHODCALLTYPE SetViewInstanceMask(UINT Mask) override
		{
		DX12_PROF_STAGE_BEGIN(SetViewInstanceMask);
			ID3D12GraphicsCommandList1 *commandList1 = CommandList1Raw();
			if (commandList1) {
				commandList1->SetViewInstanceMask(Mask);
			}
		DX12_PROF_STAGE_END(SetViewInstanceMask);
		}

		void STDMETHODCALLTYPE WriteBufferImmediate(
			UINT Count, const D3D12_WRITEBUFFERIMMEDIATE_PARAMETER *pParams,
			const D3D12_WRITEBUFFERIMMEDIATE_MODE *pModes) override
		{
			const auto gpu = MarkGpu(DX12GpuTimeline::Kind::WriteImmediate, Count);
			ID3D12GraphicsCommandList2 *commandList2 = CommandList2Raw();
			if (commandList2) {
				InvalidateIaSamples();
				commandList2->WriteBufferImmediate(Count, pParams, pModes);
				if (pParams && Count) {
					for (UINT i = 0; i < Count; ++i) {
						DX12BufferResourceSummary summary{};
						if (DX12ResolveBufferResourceByGpuVa(pParams[i].Dest, sizeof(UINT32), &summary) && summary.resource) {
							DX12InvalidateBufferContentRange(summary.resource, summary.resourceOffset, sizeof(UINT32));
							DX12StoreCbv::MarkDefaultBufferGpuWritten(summary.resource);
						}
					}
				}
			}
		}

		void STDMETHODCALLTYPE SetProtectedResourceSession(ID3D12ProtectedResourceSession *pProtectedResourceSession) override
		{
		DX12_PROF_STAGE_BEGIN(SetProtectedSession);
			ID3D12GraphicsCommandList3 *commandList3 = CommandList3Raw();
			if (commandList3) {
				commandList3->SetProtectedResourceSession(
					DX12WrapperRuntimeUtils::UnwrapProtectedResourceSession(pProtectedResourceSession));
				mProtected = pProtectedResourceSession != nullptr;
				mRuntimeState.independentComputeAllowed = CanReadback();
			}
		DX12_PROF_STAGE_END(SetProtectedSession);
		}

		void STDMETHODCALLTYPE BeginRenderPass(
			UINT NumRenderTargets, const D3D12_RENDER_PASS_RENDER_TARGET_DESC *pRenderTargets,
			const D3D12_RENDER_PASS_DEPTH_STENCIL_DESC *pDepthStencil, D3D12_RENDER_PASS_FLAGS Flags) override
		{
			ID3D12GraphicsCommandList4 *commandList4 = CommandList4Raw();
			if (commandList4) {
				if (!mRuntimeState.deferredRenderPassDraws.empty())
					FlushDeferredRenderPassDraws("BeginRenderPass");
				if (DX12Mcp::Tracing.load(std::memory_order_relaxed))
					DX12Mcp::Record(DX12Mcp::Operation::BeginPass, mCommandList, nullptr, nullptr, 0, 0, 0,
						NumRenderTargets, pDepthStencil != nullptr, Flags);
				commandList4->BeginRenderPass(NumRenderTargets, pRenderTargets, pDepthStencil, Flags);
				mPassBlocksCopy = true;
				mPassSuspends = (Flags & D3D12_RENDER_PASS_FLAG_SUSPENDING_PASS) != 0;
				mRuntimeState.inRenderPass = true;
				mRuntimeState.renderPassSuspends = mPassSuspends;
				mRuntimeState.renderPassColorTargetCount = NumRenderTargets;
				mRuntimeState.renderPassFirstRtv = (NumRenderTargets > 0 && pRenderTargets)
					? pRenderTargets[0].cpuDescriptor : D3D12_CPU_DESCRIPTOR_HANDLE{};
				mRuntimeState.renderPassDsv = pDepthStencil
					? pDepthStencil->cpuDescriptor : D3D12_CPU_DESCRIPTOR_HANDLE{};
				ClearDeferredOmPassTracking();
				mRuntimeState.deferredRenderPassDraws.clear();
				mRuntimeState.hasDepthStencilBound = (pDepthStencil != nullptr && pDepthStencil->cpuDescriptor.ptr != 0);
				mRuntimeState.independentComputeAllowed = false;
				mRuntimeState.callerOutputs.Invalidate();
				const UINT64 rpFlags = DX12HotPathState::HookWorkFlags.load(std::memory_order_relaxed);
				const bool allowRpOutputs =
					DX12StageGates::Enabled(DX12StageGates::Gate::ModExecute) ||
					(rpFlags & (DX12HotPathState::FLAG_FRAME_ANALYSIS_ACTIVE |
						DX12HotPathState::FLAG_HUNT_ENABLED |
						DX12HotPathState::FLAG_SHADER_DUMP_ACTIVE |
						DX12HotPathState::FLAG_DUMP_USAGE)) != 0;
				const bool needsRpMetadata = allowRpOutputs && (
					DX12FrameAnalysisState::CapturesDraws() ||
					DX12HuntTracksRenderTargets() ||
					DX12HotPathState::dumpUsageActive.load(std::memory_order_relaxed) ||
					gDX12CallerOutputGeneration.load(std::memory_order_acquire) != 0);
				if (needsRpMetadata &&
					NumRenderTargets <= D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT &&
					(!NumRenderTargets || pRenderTargets)) {
					std::array<D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT> colors{};
					for (UINT i = 0; i < NumRenderTargets; ++i)
						colors[i] = pRenderTargets[i].cpuDescriptor;
					mRuntimeState.callerOutputs.Remember(mRuntimeState.device, NumRenderTargets, colors.data(), false,
						pDepthStencil ? &pDepthStencil->cpuDescriptor : nullptr, 0, true);
				}
			}
		}

		void STDMETHODCALLTYPE EndRenderPass() override
		{
		DX12_PROF_STAGE_BEGIN(EndRenderPass);
			ID3D12GraphicsCommandList4 *commandList4 = CommandList4Raw();
			if (commandList4) {
				if (!mRuntimeState.deferredRenderPassDraws.empty())
					FlushDeferredRenderPassDraws("EndRenderPass");
				if (DX12Mcp::Tracing.load(std::memory_order_relaxed))
					DX12Mcp::Record(DX12Mcp::Operation::EndPass, mCommandList);
				commandList4->EndRenderPass();
				mRuntimeState.callerOutputs.Invalidate();
				mPassBlocksCopy = mPassSuspends;
				mRuntimeState.inRenderPass = false;
				mRuntimeState.renderPassSuspends = mPassSuspends;
				mRuntimeState.renderPassColorTargetCount = 0;
				mRuntimeState.renderPassFirstRtv = {};
				mRuntimeState.renderPassDsv = {};
				mRuntimeState.hasDepthStencilBound = false;
				mRuntimeState.independentComputeAllowed = CanReadback();
				if (!mPassSuspends) {
					DX12InternalReplayScope replay;
					DX12FlushDeferredRenderPassReadbacks(mCommandList);
				}
			}
		DX12_PROF_STAGE_END(EndRenderPass);
		}

		void STDMETHODCALLTYPE InitializeMetaCommand(
			ID3D12MetaCommand *pMetaCommand, const void *pInitializationParametersData,
			SIZE_T InitializationParametersDataSizeInBytes) override
		{
			ID3D12GraphicsCommandList4 *commandList4 = CommandList4Raw();
			if (commandList4) {
				commandList4->InitializeMetaCommand(
					DX12WrapperRuntimeUtils::UnwrapMetaCommand(pMetaCommand),
					pInitializationParametersData, InitializationParametersDataSizeInBytes);
			}
		}

		void STDMETHODCALLTYPE ExecuteMetaCommand(
			ID3D12MetaCommand *pMetaCommand, const void *pExecutionParametersData,
			SIZE_T ExecutionParametersDataSizeInBytes) override
		{
			ID3D12GraphicsCommandList4 *commandList4 = CommandList4Raw();
			if (commandList4) {
				commandList4->ExecuteMetaCommand(
					DX12WrapperRuntimeUtils::UnwrapMetaCommand(pMetaCommand),
					pExecutionParametersData, ExecutionParametersDataSizeInBytes);
			}
		}

		void STDMETHODCALLTYPE BuildRaytracingAccelerationStructure(
			const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC *pDesc,
			UINT NumPostbuildInfoDescs, const D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC *pPostbuildInfoDescs) override
		{
			const auto gpu = MarkGpu(DX12GpuTimeline::Kind::BuildAcceleration, NumPostbuildInfoDescs);
			ID3D12GraphicsCommandList4 *commandList4 = CommandList4Raw();
			if (commandList4) {
				commandList4->BuildRaytracingAccelerationStructure(pDesc, NumPostbuildInfoDescs, pPostbuildInfoDescs);
			}
		}

		void STDMETHODCALLTYPE EmitRaytracingAccelerationStructurePostbuildInfo(
			const D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC *pDesc,
			UINT NumSourceAccelerationStructures, const D3D12_GPU_VIRTUAL_ADDRESS *pSourceAccelerationStructureData) override
		{
			const auto gpu = MarkGpu(DX12GpuTimeline::Kind::EmitAccelerationInfo);
			ID3D12GraphicsCommandList4 *commandList4 = CommandList4Raw();
			if (commandList4) {
				commandList4->EmitRaytracingAccelerationStructurePostbuildInfo(
					pDesc, NumSourceAccelerationStructures, pSourceAccelerationStructureData);
			}
		}

		void STDMETHODCALLTYPE CopyRaytracingAccelerationStructure(
			D3D12_GPU_VIRTUAL_ADDRESS DestAccelerationStructureData,
			D3D12_GPU_VIRTUAL_ADDRESS SourceAccelerationStructureData,
			D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE Mode) override
		{
			const auto gpu = MarkGpu(DX12GpuTimeline::Kind::CopyAcceleration);
			ID3D12GraphicsCommandList4 *commandList4 = CommandList4Raw();
			if (commandList4) {
				commandList4->CopyRaytracingAccelerationStructure(
					DestAccelerationStructureData, SourceAccelerationStructureData, Mode);
			}
		}

		void STDMETHODCALLTYPE SetPipelineState1(ID3D12StateObject *pStateObject) override
		{
		DX12_PROF_STAGE_BEGIN(SetPSO1);
			ID3D12GraphicsCommandList4 *commandList4 = CommandList4Raw();
			if (commandList4) {
				commandList4->SetPipelineState1(DX12WrapperRuntimeUtils::UnwrapStateObject(pStateObject));
			}
		DX12_PROF_STAGE_END(SetPSO1);
		}

		void STDMETHODCALLTYPE DispatchRays(const D3D12_DISPATCH_RAYS_DESC *pDesc) override
		{
			const auto gpu = MarkGpu(DX12GpuTimeline::Kind::DispatchRays);
		DX12_PROF_STAGE_BEGIN(DispatchRays);
			ID3D12GraphicsCommandList4 *commandList4 = CommandList4Raw();
			if (commandList4) {
				if (pDesc && pDesc->Width && pDesc->Height && pDesc->Depth)
					MarkRenderedGraphicsWork();
				if (DX12Mcp::Tracing.load(std::memory_order_relaxed) && pDesc)
					DX12Mcp::Record(DX12Mcp::Operation::DispatchRays, mCommandList, nullptr, nullptr,
						pDesc->RayGenerationShaderRecord.StartAddress, 0, pDesc->RayGenerationShaderRecord.SizeInBytes,
						pDesc->Width, pDesc->Height, pDesc->Depth);
				commandList4->DispatchRays(pDesc);
			}
		DX12_PROF_STAGE_END(DispatchRays);
		}

		void STDMETHODCALLTYPE RSSetShadingRate(D3D12_SHADING_RATE baseShadingRate, const D3D12_SHADING_RATE_COMBINER *combiners) override
		{
		DX12_PROF_STAGE_BEGIN(RSSetShadingRate);
			ID3D12GraphicsCommandList5 *commandList5 = CommandList5Raw();
			if (commandList5) {
				commandList5->RSSetShadingRate(baseShadingRate, combiners);
			}
		DX12_PROF_STAGE_END(RSSetShadingRate);
		}

		void STDMETHODCALLTYPE RSSetShadingRateImage(ID3D12Resource *pShadingRateImage) override
		{
		DX12_PROF_STAGE_BEGIN(RSSetShadingRateImg);
			ID3D12GraphicsCommandList5 *commandList5 = CommandList5Raw();
			if (commandList5) {
				commandList5->RSSetShadingRateImage(DX12WrapperRuntimeUtils::UnwrapResource(pShadingRateImage));
			}
		DX12_PROF_STAGE_END(RSSetShadingRateImg);
		}

		void STDMETHODCALLTYPE DispatchMesh(UINT ThreadGroupCountX, UINT ThreadGroupCountY, UINT ThreadGroupCountZ) override
		{
			const auto gpu = MarkGpu(DX12GpuTimeline::Kind::DispatchMesh, ThreadGroupCountX, ThreadGroupCountY, ThreadGroupCountZ);
		if (DX12Mcp::Tracing.load(std::memory_order_relaxed))
			DX12Mcp::Record(DX12Mcp::Operation::DispatchMesh, mCommandList, nullptr, nullptr,
				0, 0, 0, ThreadGroupCountX, ThreadGroupCountY, ThreadGroupCountZ);
		DX12_PROF_STAGE_BEGIN(DispatchMesh);
			ID3D12GraphicsCommandList6 *commandList6 = CommandList6Raw();
			if (commandList6) {
				if (ThreadGroupCountX && ThreadGroupCountY && ThreadGroupCountZ)
					MarkRenderedGraphicsWork();
				commandList6->DispatchMesh(ThreadGroupCountX, ThreadGroupCountY, ThreadGroupCountZ);
			}
		DX12_PROF_STAGE_END(DispatchMesh);
		}

		void STDMETHODCALLTYPE Barrier(
			UINT32 NumBarrierGroups, const D3D12_BARRIER_GROUP *pBarrierGroups) override
		{
			const auto gpu = MarkGpu(DX12GpuTimeline::Kind::EnhancedBarrier, NumBarrierGroups);
			DX12SubmitWakeTrace::CpuScope trace(DX12SubmitWakeTrace::CpuStage::EnhancedBarrier);
			ID3D12GraphicsCommandList7 *commandList7 = CommandList7Raw();
			if (!commandList7)
				return;
			std::vector<D3D12_BARRIER_GROUP> groupStorage;
			std::vector<std::vector<D3D12_TEXTURE_BARRIER>> textureStorage;
			std::vector<std::vector<D3D12_BUFFER_BARRIER>> bufferStorage;
			const D3D12_BARRIER_GROUP *activeBarrierGroups = pBarrierGroups;
			DX12WrapperRuntimeUtils::UnwrapBarrierGroups(
				pBarrierGroups,
				NumBarrierGroups,
				&groupStorage,
				&textureStorage,
				&bufferStorage,
				&activeBarrierGroups);
			if (!mRuntimeState.deferredRenderPassDraws.empty() && !DX12InternalReplayState::IsActive() && activeBarrierGroups) {
				const bool hasTrackedTargets = mRuntimeState.HasDeferredPassTrackedTargets();
				bool flushNow = false;
				for (UINT32 g = 0; g < NumBarrierGroups && !flushNow; ++g) {
					if (activeBarrierGroups[g].Type != D3D12_BARRIER_TYPE_TEXTURE || !activeBarrierGroups[g].pTextureBarriers)
						continue;
					for (UINT32 b = 0; b < activeBarrierGroups[g].NumBarriers; ++b) {
						const auto &tb = activeBarrierGroups[g].pTextureBarriers[b];
						const bool hitTracked = hasTrackedTargets && mRuntimeState.MatchesDeferredPassTargetResource(tb.pResource);
						const bool hitFallback = !hasTrackedTargets &&
							(tb.LayoutBefore == D3D12_BARRIER_LAYOUT_RENDER_TARGET ||
							 tb.LayoutBefore == D3D12_BARRIER_LAYOUT_DEPTH_STENCIL_WRITE);
						if (hitTracked || hitFallback) {
							flushNow = true;
							break;
						}
					}
				}
				if (flushNow)
					FlushDeferredRenderPassDraws("Barrier");
			}
			mTextureLayouts.Enhanced(NumBarrierGroups, activeBarrierGroups);
			mMcpRecording.Invalidate();
			InvalidateIaSamples();
			mRuntimeState.computeBufferStates.clear();
			mRuntimeState.capturedTextureStates.Clear();
			if (!CanReadback())
				commandList7->Barrier(NumBarrierGroups, activeBarrierGroups);
			else
				DX12ReadbackForwardEnhancedBarriers(mCommandList, commandList7, NumBarrierGroups, activeBarrierGroups);
		}

		void STDMETHODCALLTYPE OMSetFrontAndBackStencilRef(UINT FrontStencilRef, UINT BackStencilRef) override
		{
		DX12_PROF_STAGE_BEGIN(OMSetFrontBackStencil);
			ID3D12GraphicsCommandList8 *commandList8 = CommandList8Raw();
			if (commandList8) {
				mRuntimeState.stencilRefs = std::array{FrontStencilRef, BackStencilRef};
				commandList8->OMSetFrontAndBackStencilRef(FrontStencilRef, BackStencilRef);
			}
		DX12_PROF_STAGE_END(OMSetFrontBackStencil);
		}

		void STDMETHODCALLTYPE RSSetDepthBias(FLOAT DepthBias, FLOAT DepthBiasClamp, FLOAT SlopeScaledDepthBias) override
		{
		DX12_PROF_STAGE_BEGIN(RSSetDepthBias);
			ID3D12GraphicsCommandList9 *commandList9 = CommandList9Raw();
			if (commandList9) {
				commandList9->RSSetDepthBias(DepthBias, DepthBiasClamp, SlopeScaledDepthBias);
			}
		DX12_PROF_STAGE_END(RSSetDepthBias);
		}

		void STDMETHODCALLTYPE IASetIndexBufferStripCutValue(D3D12_INDEX_BUFFER_STRIP_CUT_VALUE IBStripCutValue) override
		{
		DX12_PROF_STAGE_BEGIN(IASetIBStripCut);
			ID3D12GraphicsCommandList9 *commandList9 = CommandList9Raw();
			if (commandList9) {
				commandList9->IASetIndexBufferStripCutValue(IBStripCutValue);
			}
		DX12_PROF_STAGE_END(IASetIBStripCut);
		}

		void STDMETHODCALLTYPE SetProgram(const D3D12_SET_PROGRAM_DESC *pDesc) override
		{
		DX12_PROF_STAGE_BEGIN(SetProgram);
			ID3D12GraphicsCommandList10 *commandList10 = CommandList10Raw();
			if (commandList10) {
				commandList10->SetProgram(pDesc);
			}
		DX12_PROF_STAGE_END(SetProgram);
		}

		void STDMETHODCALLTYPE DispatchGraph(const D3D12_DISPATCH_GRAPH_DESC *pDesc) override
		{
			const auto gpu = MarkGpu(DX12GpuTimeline::Kind::DispatchGraph);
		DX12_PROF_STAGE_BEGIN(DispatchGraph);
			ID3D12GraphicsCommandList10 *commandList10 = CommandList10Raw();
			if (commandList10) {
				commandList10->DispatchGraph(pDesc);
			}
		DX12_PROF_STAGE_END(DispatchGraph);
		}

	public:
		std::atomic<long> mRefCount{1};
		ID3D12GraphicsCommandList *mCommandList = nullptr;
		const D3D12_COMMAND_LIST_TYPE mCommandListType;
		DX12CommandListHookSignatures::DrawInstanced mOrigDrawInstanced = nullptr;
		DX12CommandListHookSignatures::DrawIndexedInstanced mOrigDrawIndexedInstanced = nullptr;
		DX12CommandListHookSignatures::Dispatch mOrigDispatch = nullptr;
		DX12CommandListHookSignatures::IaSetPrimitiveTopology mOrigIASetPrimitiveTopology = nullptr;
		DX12CommandListHookSignatures::SetPipelineState mOrigSetPipelineState = nullptr;
		DX12CommandListHookSignatures::ResourceBarrier mOrigResourceBarrier = nullptr;
		DX12CommandListHookSignatures::SetDescriptorHeaps mOrigSetDescriptorHeaps = nullptr;
		DX12CommandListHookSignatures::SetRootSignature mOrigSetComputeRootSignature = nullptr;
		DX12CommandListHookSignatures::SetRootSignature mOrigSetGraphicsRootSignature = nullptr;
		DX12CommandListHookSignatures::SetRootDescriptorTable mOrigSetComputeRootDescriptorTable = nullptr;
		DX12CommandListHookSignatures::SetRootDescriptorTable mOrigSetGraphicsRootDescriptorTable = nullptr;
		DX12CommandListHookSignatures::SetRoot32BitConstant mOrigSetComputeRoot32BitConstant = nullptr;
		DX12CommandListHookSignatures::SetRoot32BitConstant mOrigSetGraphicsRoot32BitConstant = nullptr;
		DX12CommandListHookSignatures::SetRoot32BitConstants mOrigSetComputeRoot32BitConstants = nullptr;
		DX12CommandListHookSignatures::SetRoot32BitConstants mOrigSetGraphicsRoot32BitConstants = nullptr;
		DX12CommandListHookSignatures::SetRootGpuVa mOrigSetComputeRootConstantBufferView = nullptr;
		DX12CommandListHookSignatures::SetRootGpuVa mOrigSetGraphicsRootConstantBufferView = nullptr;
		DX12CommandListHookSignatures::SetRootGpuVa mOrigSetComputeRootShaderResourceView = nullptr;
		DX12CommandListHookSignatures::SetRootGpuVa mOrigSetGraphicsRootShaderResourceView = nullptr;
		DX12CommandListHookSignatures::SetRootGpuVa mOrigSetComputeRootUnorderedAccessView = nullptr;
		DX12CommandListHookSignatures::SetRootGpuVa mOrigSetGraphicsRootUnorderedAccessView = nullptr;
		DX12CommandListHookSignatures::IaSetIndexBuffer mOrigIASetIndexBuffer = nullptr;
		DX12CommandListHookSignatures::IaSetVertexBuffers mOrigIASetVertexBuffers = nullptr;
		DX12CommandListHookSignatures::ExecuteIndirect mOrigExecuteIndirect = nullptr;
		CachedCommandListInterface<ID3D12GraphicsCommandList1> mCommandList1Interface;
		CachedCommandListInterface<ID3D12GraphicsCommandList2> mCommandList2Interface;
		CachedCommandListInterface<ID3D12GraphicsCommandList3> mCommandList3Interface;
		CachedCommandListInterface<ID3D12GraphicsCommandList4> mCommandList4Interface;
		CachedCommandListInterface<ID3D12GraphicsCommandList5> mCommandList5Interface;
		CachedCommandListInterface<ID3D12GraphicsCommandList6> mCommandList6Interface;
		CachedCommandListInterface<ID3D12GraphicsCommandList7> mCommandList7Interface;
		CachedCommandListInterface<ID3D12GraphicsCommandList8> mCommandList8Interface;
		CachedCommandListInterface<ID3D12GraphicsCommandList9> mCommandList9Interface;
		CachedCommandListInterface<ID3D12GraphicsCommandList10> mCommandList10Interface;
		// Embedded RuntimeState avoids a sharded map lookup, as in DX11.
		DX12Mcp::ReadbackRecording mMcpRecording;
		DX12SubmittedTextureLayouts::Recording mTextureLayouts;
		DX12GpuTimeline::RecordingPtr mGpuTimeline;
		void RestoreReloadedIaBindings()
		{
			const auto &ia = mRuntimeState.ia;
			if ((!ia.indexBufferStaticReplaced && !ia.vertexBufferStaticReplacedMask) ||
				ia.staticIaReloadGeneration == DX12ModGetReloadGenerationFast())
				return;
			// Reload can disable every draw hook. Restore the old generation
			// before forwarding a draw or accepting a new game IA binding.
			DX12IaReplacementExecutor::RestoreStaleStaticIaBindings(mCommandList, &mRuntimeState,
				DX12WrapperRuntimeUtils::MakeDirectIaReplacementCallbacks(), true);
		}
		void MarkRenderedGraphicsWork()
		{
			if (!mRuntimeState.recordedGraphicsWork && DX12RuntimeState::UsesRenderedRecordingClock() &&
				!DX12InternalReplayState::IsActive())
				mRuntimeState.recordedGraphicsWork = true;
		}
		void InvalidateIaSamples(ID3D12Resource *resource = nullptr)
		{
			if (mRuntimeState.recordingBufferSnapshots)
				DX12InvalidateRecordingIaSamples(mRuntimeState, resource);
		}
		DX12GpuTimeline::Scope MarkGpu(DX12GpuTimeline::Kind kind, UINT64 a = 0, UINT64 b = 0, UINT64 c = 0)
		{
			return DX12GpuTimeline::Scope(mGpuTimeline, mCommandList, mRuntimeState.device, CanReadback(), kind, a, b, c);
		}
	bool CanReadback() const { return !mPassBlocksCopy && !mPredicated && !mProtected; }
		bool mPredicated = false;
		bool mProtected = false;
		bool mPassBlocksCopy = false;
		bool mPassSuspends = false;
		DX12SimulateContext mRuntimeState;

		static ID3D12GraphicsCommandList *TryUnwrap(ID3D12CommandList *commandList)
		{
			const void *table = interfaceTable.load(std::memory_order_acquire);
			if (!commandList || !table || GetInterfaceTable(commandList) != table)
				return nullptr;
			return static_cast<GraphicsCommandListWrapper *>(commandList)->mCommandList;
		}

	private:
		static const void *GetInterfaceTable(ID3D12CommandList *commandList)
		{
			const void *table;
			std::memcpy(&table, commandList, sizeof(table));
			return table;
		}

		inline static std::atomic<const void *> interfaceTable{nullptr};
	};


} // namespace DX12WrapperDetail
