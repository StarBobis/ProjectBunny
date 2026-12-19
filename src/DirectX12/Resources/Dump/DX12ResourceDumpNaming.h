#pragma once

// Dump file naming for resources/textures.
// Split out of Resources/DX12ResourceDump.h; include that umbrella header from existing code.
#include "../DX12Runtime.h"
#include <d3d11.h>

class DX12ResourceDumpNaming
{
public:

static bool IsHashChar(wchar_t value)
{
	return (value >= L'0' && value <= L'9') ||
		(value >= L'a' && value <= L'f') ||
		(value >= L'A' && value <= L'F');
}


static uint32_t DescriptorHuntHash(const DX12FrameResourceBinding &binding, UINT64 copyBytes)
{
	const DX12DescriptorSummary &descriptor = binding.descriptor;
	if (!binding.hasDescriptor) {
		uint32_t hash = DX12ResourceDumpCore::MakeFourCC('D', 'S', 'L', 'T');
		hash = DX12ResourceDumpCore::HashBytes(hash, &binding.psoIndex, sizeof(binding.psoIndex));
		hash = DX12ResourceDumpCore::HashBytes(hash, &binding.rootParameterIndex, sizeof(binding.rootParameterIndex));
		hash = DX12ResourceDumpCore::HashBytes(hash, &binding.rangeIndex, sizeof(binding.rangeIndex));
		hash = DX12ResourceDumpCore::HashBytes(hash, &binding.rangeType, sizeof(binding.rangeType));
		hash = DX12ResourceDumpCore::HashBytes(hash, &binding.shaderRegister, sizeof(binding.shaderRegister));
		hash = DX12ResourceDumpCore::HashBytes(hash, &binding.registerSpace, sizeof(binding.registerSpace));
		hash = DX12ResourceDumpCore::HashBytes(hash, &binding.descriptorIndex, sizeof(binding.descriptorIndex));
		return hash;
	}
	const UINT64 fallbackGpuVa = descriptor.gpuVirtualAddress ?
		descriptor.gpuVirtualAddress : binding.gpuVirtualAddress;
	const UINT64 fallbackSize = descriptor.viewSize ? descriptor.viewSize : copyBytes;
	return DX12HashDescriptorBufferView(
		binding.hasDescriptor ? &descriptor : nullptr, fallbackGpuVa, fallbackSize);
}

static void FormatEventPrefix(UINT64 drawId, UINT64 dispatchId, wchar_t *text, size_t textCount)
{
	if (!text || textCount == 0)
		return;
	if (dispatchId)
		swprintf_s(text, textCount, L"c%06llu",
			static_cast<unsigned long long>(dispatchId));
	else if (drawId)
		swprintf_s(text, textCount, L"d%06llu",
			static_cast<unsigned long long>(drawId));
	else
		swprintf_s(text, textCount, L"e%06llu",
			static_cast<unsigned long long>(0));
}

static void FormatMetadataPrefix(UINT64 descriptorIndex, wchar_t *text, size_t textCount)
{
	if (!text || textCount == 0)
		return;
	swprintf_s(text, textCount, L"m%06llu",
		static_cast<unsigned long long>(descriptorIndex));
}

static void FormatEventPrefixWithSerial(
	UINT64 drawId, UINT64 dispatchId, UINT64 eventSerial, wchar_t *text, size_t textCount)
{
	if (!text || textCount == 0)
		return;
	if (dispatchId)
		swprintf_s(text, textCount, L"c%06llu",
			static_cast<unsigned long long>(dispatchId));
	else if (drawId)
		swprintf_s(text, textCount, L"d%06llu",
			static_cast<unsigned long long>(drawId));
	else
		swprintf_s(text, textCount, L"e%06llu",
			static_cast<unsigned long long>(eventSerial));
}

static void AppendShaderHashNamePart(
	wchar_t *text, size_t textCount, const char *stage, bool hasHash, UINT64 hash)
{
	if (!text || textCount == 0 || !stage || !hasHash)
		return;
	const size_t used = wcslen(text);
	if (used >= textCount)
		return;
	swprintf_s(text + used, textCount - used, L"-%S%016llx",
		stage, static_cast<unsigned long long>(hash));
}

static bool HasAnyShaderHash(const DX12PsoShaderInfo &info)
{
	if (info.hasVS || info.hasPS || info.hasCS)
		return true;
	return info.extraGraphics && (
		info.extraGraphics->hull.hash != 0 ||
		info.extraGraphics->domain.hash != 0 ||
		info.extraGraphics->geometry.hash != 0);
}

static void BuildShaderHashNamePart(
	const DX12PsoShaderInfo &info, wchar_t *text, size_t textCount)
{
	if (!text || textCount == 0)
		return;
	text[0] = L'\0';
	AppendShaderHashNamePart(text, textCount, "vs", info.hasVS, info.vs);
	if (info.extraGraphics) {
		AppendShaderHashNamePart(text, textCount, "hs", info.extraGraphics->hull.hash != 0, info.extraGraphics->hull.hash);
		AppendShaderHashNamePart(text, textCount, "ds", info.extraGraphics->domain.hash != 0, info.extraGraphics->domain.hash);
		AppendShaderHashNamePart(text, textCount, "gs", info.extraGraphics->geometry.hash != 0, info.extraGraphics->geometry.hash);
	}
	AppendShaderHashNamePart(text, textCount, "ps", info.hasPS, info.ps);
	AppendShaderHashNamePart(text, textCount, "cs", info.hasCS, info.cs);
}

static void BuildFileName(const DumpTask &task, wchar_t *fileName, size_t fileNameCount)
{
	if (task.sourceKind == DumpTaskSource::InputAssembler) {
		DX12BindingFrameExport::BuildIaBufferFileName(task.iaBuffer, fileName, fileNameCount);
		return;
	}

	const wchar_t *ext = task.isTexture ? L"dds" : L"buf";
	DX12FrameResourceBinding outputBinding;
	const DX12FrameResourceBinding *binding = &task.binding;
	wchar_t eventPrefix[32];
	if (task.sourceKind == DumpTaskSource::Resource) {
		FormatMetadataPrefix(task.binding.descriptorIndex,
			eventPrefix, ARRAYSIZE(eventPrefix));
	} else if (task.sourceKind == DumpTaskSource::Output) {
		outputBinding = DX12ResourceDumpCore::ResourceBindingFromOutputBinding(task.outputBinding);
		binding = &outputBinding;
		FormatEventPrefixWithSerial(
			task.outputBinding.drawId, task.outputBinding.dispatchId,
			task.outputBinding.eventSerial, eventPrefix, ARRAYSIZE(eventPrefix));
	} else {
		if (task.binding.bindSpace == "hunting_metadata")
			FormatMetadataPrefix(task.binding.descriptorIndex,
				eventPrefix, ARRAYSIZE(eventPrefix));
		else
			FormatEventPrefix(task.binding.drawId, task.binding.dispatchId,
				eventPrefix, ARRAYSIZE(eventPrefix));
	}
	wchar_t shaderPart[160];
	// Metadata texture discovery is not tied to a draw/dispatch PSO. Keeping
	// shader hashes out of those names avoids presenting missing context as a
	// bogus slot, which showed up as debug-fill cccccccc in hunting dumps.
	if (HasAnyShaderHash(binding->shaderInfo))
		BuildShaderHashNamePart(binding->shaderInfo, shaderPart, ARRAYSIZE(shaderPart));
	else
		shaderPart[0] = L'\0';
	char semanticSlot[32];
	if (DX12ResourceDumpPolicy::BuildSemanticSlot(*binding, semanticSlot, ARRAYSIZE(semanticSlot))) {
		swprintf_s(fileName, fileNameCount,
			L"%s-pso%llu%s-%S-%S-r%u-d%llu-%S_%p_o%llu_b%llu.%s",
			eventPrefix,
			static_cast<unsigned long long>(binding->psoIndex),
			shaderPart,
			DX12ResourceDumpPolicy::ShortBindSpace(binding->bindSpace),
			semanticSlot,
			binding->rootParameterIndex,
			static_cast<unsigned long long>(binding->descriptorIndex),
			DX12ResourceDumpPolicy::ShortDescriptorKind(binding->descriptor.kind),
			binding->descriptor.resource,
			static_cast<unsigned long long>(task.sourceOffset),
			static_cast<unsigned long long>(task.copyBytes),
			ext);
		return;
	}
	swprintf_s(fileName, fileNameCount,
		L"%s-pso%llu%s-%S-r%u-d%llu-%S_%p_o%llu_b%llu.%s",
		eventPrefix,
		static_cast<unsigned long long>(binding->psoIndex),
		shaderPart,
		DX12ResourceDumpPolicy::ShortBindSpace(binding->bindSpace),
		binding->rootParameterIndex,
		static_cast<unsigned long long>(binding->descriptorIndex),
		DX12ResourceDumpPolicy::ShortDescriptorKind(binding->descriptor.kind),
		binding->descriptor.resource,
		static_cast<unsigned long long>(task.sourceOffset),
		static_cast<unsigned long long>(task.copyBytes),
		ext);
}

static void BuildPerCallLinkName(
	const DumpTask &task, unsigned options, bool holdMode, UINT frameNumber,
	const wchar_t *extension, wchar_t *outName, size_t outCount, uint32_t resourceHash = 0)
{
	if (!outName || outCount == 0)
		return;
	outName[0] = L'\0';
	const wchar_t *ext = (extension && extension[0]) ? extension : (task.isTexture ? L"dds" : L"buf");
	wchar_t callPart[48] = {};
	wchar_t regPart[48] = {};
	wchar_t hashPart[48] = {};
	wchar_t handlePart[32] = {};
	wchar_t shaderPart[160] = {};
	const void *resourcePtr = task.source;
	const UINT effectiveFrame = task.captureFrameNumber ? task.captureFrameNumber : frameNumber;
	if (task.sourceKind == DumpTaskSource::InputAssembler) {
		if (holdMode)
			swprintf_s(callPart, L"%u.d%06llu", effectiveFrame, static_cast<unsigned long long>(task.iaBuffer.drawId));
		else
			swprintf_s(callPart, L"d%06llu", static_cast<unsigned long long>(task.iaBuffer.drawId));
		if (task.iaBuffer.role == IaBufferRole::IB)
			swprintf_s(regPart, L"ib");
		else
			swprintf_s(regPart, L"vb%u", task.iaBuffer.slot);
		if (!resourcePtr)
			resourcePtr = task.iaBuffer.resource.resource;
		if (!resourceHash)
			resourceHash = task.iaBuffer.huntHash;
		if (HasAnyShaderHash(task.iaBuffer.shaderInfo))
			BuildShaderHashNamePart(task.iaBuffer.shaderInfo, shaderPart, ARRAYSIZE(shaderPart));
	} else {
		DX12FrameResourceBinding outputBinding;
		const DX12FrameResourceBinding *binding = &task.binding;
		UINT64 drawId = binding->drawId;
		UINT64 dispatchId = binding->dispatchId;
		UINT64 serial = binding->eventSerial;
		if (task.sourceKind == DumpTaskSource::Output) {
			outputBinding = DX12ResourceDumpCore::ResourceBindingFromOutputBinding(task.outputBinding);
			binding = &outputBinding;
			drawId = task.outputBinding.drawId;
			dispatchId = task.outputBinding.dispatchId;
			serial = task.outputBinding.eventSerial;
		}
		wchar_t eventPrefix[32] = {};
		FormatEventPrefixWithSerial(drawId, dispatchId, serial, eventPrefix, ARRAYSIZE(eventPrefix));
		if (holdMode)
			swprintf_s(callPart, L"%u.%ls", effectiveFrame, eventPrefix);
		else
			wcsncpy_s(callPart, eventPrefix, _TRUNCATE);
		char semanticSlot[32] = {};
		if (task.sourceKind == DumpTaskSource::Output) {
			if (task.outputBinding.kind == DescriptorKind::DSV)
				swprintf_s(regPart, L"oD");
			else
				swprintf_s(regPart, L"o%u", task.outputBinding.slot);
		} else if (DX12ResourceDumpPolicy::BuildSemanticSlot(*binding, semanticSlot, ARRAYSIZE(semanticSlot))) {
			swprintf_s(regPart, L"%S", semanticSlot);
		} else {
			swprintf_s(regPart, L"%S-r%u",
				DX12ResourceDumpPolicy::ShortBindSpace(binding->bindSpace),
				binding->rootParameterIndex);
		}
		if (!resourcePtr)
			resourcePtr = binding->descriptor.resource;
		if (!resourceHash)
			resourceHash = binding->descriptor.huntHash;
		if (HasAnyShaderHash(binding->shaderInfo))
			BuildShaderHashNamePart(binding->shaderInfo, shaderPart, ARRAYSIZE(shaderPart));
	}
	if (resourceHash) {
		uint32_t contaminationFlags = 0;
		bool contaminated = false;
		std::string tag;
		if (resourcePtr && DX12GetResourceHashContamination(
				static_cast<ID3D12Resource *>(const_cast<void *>(resourcePtr)),
				&contaminationFlags, &contaminated)) {
			tag = DX12FormatHashContaminationTag(contaminationFlags, contaminated);
		}
		if (!tag.empty())
			swprintf_s(hashPart, L"-%08x%S", resourceHash, tag.c_str());
		else
			swprintf_s(hashPart, L"-%08x", resourceHash);
	}
	if ((options & DX12AnalysisOptions::FilenameHandle) && resourcePtr)
		swprintf_s(handlePart, L"@%p", resourcePtr);

	if (options & DX12AnalysisOptions::FilenameReg) {
		swprintf_s(outName, outCount, L"%ls-%ls%ls%ls%ls.%ls",
			regPart, callPart, hashPart, handlePart, shaderPart, ext);
	} else {
		swprintf_s(outName, outCount, L"%ls-%ls%ls%ls%ls.%ls",
			callPart, regPart, hashPart, handlePart, shaderPart, ext);
	}
}


static void BuildOutputDedupeKey(
	const DX12FrameOutputBinding &output, const DX12FrameResourceBinding &binding,
	char *key, size_t keyCount)
{
	if (!key || keyCount == 0)
		return;
	const char *kind = !binding.descriptor.kind.empty() ?
		binding.descriptor.kind.c_str() : output.kind.c_str();
	sprintf_s(key, keyCount, "output|%s|slot%u|%p|%llu|%llu|%u|%u",
		kind ? kind : "",
		output.slot,
		binding.descriptor.resource,
		static_cast<unsigned long long>(binding.descriptor.resourceOffset),
		static_cast<unsigned long long>(binding.descriptor.viewSize),
		binding.descriptor.viewFormat,
		binding.descriptor.viewDimension);
}

static void BuildDescriptorDedupeKey(
	const DX12DescriptorSummary &descriptor, char *key, size_t keyCount)
{
	if (!key || keyCount == 0)
		return;
	sprintf_s(key, keyCount, "%p|%llu|%llu|%u|%u",
		descriptor.resource,
		static_cast<unsigned long long>(descriptor.resourceOffset),
		static_cast<unsigned long long>(descriptor.viewSize),
		descriptor.viewFormat,
		descriptor.viewDimension);
}

static void BuildDescriptorResourceDedupeKey(
	const DX12DescriptorSummary &descriptor, char *key, size_t keyCount)
{
	if (!key || keyCount == 0)
		return;
	sprintf_s(key, keyCount, "%p|0|0|%u|%u",
		descriptor.resource,
		descriptor.hasResourceDesc ? static_cast<UINT>(descriptor.resourceDesc.Format) : 0,
		descriptor.hasResourceDesc ? static_cast<UINT>(descriptor.resourceDesc.Dimension) : 0);
}

static void BuildBindingDedupeKeyForCurrentMode(
	const DX12FrameResourceBinding &binding, char *key, size_t keyCount)
{
	if (!key || keyCount == 0)
		return;
	if (DX12RuntimeState::IsHuntingMode() &&
		binding.descriptor.hasResourceDesc &&
		IsTextureResourceDimension(binding.descriptor.resourceDesc.Dimension)) {
		// Hunting is a resource discovery pass. The descriptor slot and view
		// still describe where the texture was seen, but one ID3D12Resource must
		// produce one readback, matching RenderDoc-style capture granularity.
		DX12ResourceDumpNaming::BuildDescriptorResourceDedupeKey(binding.descriptor, key, keyCount);
		return;
	}
	BuildDescriptorDedupeKey(binding.descriptor, key, keyCount);
}

static void BuildOutputDedupeKeyForCurrentMode(
	const DX12FrameOutputBinding &output, const DX12FrameResourceBinding &binding,
	char *key, size_t keyCount)
{
	if (!key || keyCount == 0)
		return;
	if (DX12RuntimeState::IsHuntingMode() &&
		binding.descriptor.hasResourceDesc &&
		IsTextureResourceDimension(binding.descriptor.resourceDesc.Dimension)) {
		DX12ResourceDumpNaming::BuildDescriptorResourceDedupeKey(binding.descriptor, key, keyCount);
		return;
	}
	BuildOutputDedupeKey(output, binding, key, keyCount);
}


static const char *IaRoleName(const DX12FrameIaBufferBinding &buffer)
{
	if (!buffer.role.empty())
		return buffer.role.c_str();
	return "UNKNOWN";
}

static bool BuildIaBufferDedupeKey(
	const DX12FrameIaBufferBinding &buffer,
	const DX12BufferResourceSummary *resolvedResource,
	bool resolved,
	char *key, size_t keyCount)
{
	if (!key || keyCount == 0)
		return false;

	key[0] = '\0';
	const char *role = DX12ResourceDumpNaming::IaRoleName(buffer);
	int written = 0;
	if (resolved && resolvedResource && resolvedResource->resource) {
		written = sprintf_s(key, keyCount, "ia|%s|%p|%llu|%llu|%u|%u",
			role,
			resolvedResource->resource,
			static_cast<unsigned long long>(resolvedResource->resourceOffset),
			static_cast<unsigned long long>(buffer.viewSize),
			buffer.stride,
			buffer.format);
	} else {
		written = sprintf_s(key, keyCount, "ia|%s|0x%llx|%llu|%u|%u",
			role,
			static_cast<unsigned long long>(buffer.viewGpuVa),
			static_cast<unsigned long long>(buffer.viewSize),
			buffer.stride,
			buffer.format);
	}

	return written > 0 && key[0] != '\0';
}


};


