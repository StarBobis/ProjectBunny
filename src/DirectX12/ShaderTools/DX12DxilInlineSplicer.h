#pragma once

#include "DX12DxilPsEpilogue.h"

#include <cstdint>
#include <string>
#include <vector>

// Splices a PB_DXIL_INLINE_V2 multi-stage specification into a disassembled SM6 DXIL
// pixel shader LLVM 3.7 listing using SESE sub-CFG inlining and 6-anchor semantic discovery.
// Populates outNeedsIniParams / outAuxSrvCount / outDecls so the caller can invoke
// DX12InsertDxilDeclarations, DX12InsertDxilIniParamsRootCbv, DX12InsertDxilAuxSrvs,
// and DX12AssembleDxilReplacement.
bool DX12ApplyDxilInlineV2ToListing(
	std::string &listing,
	int dxilMinor,
	const DX12ParsedPsEpilogue &epilogue,
	bool &outNeedsIniParams,
	uint32_t &outAuxSrvCount,
	std::vector<std::string> &outDecls,
	std::string &diagnostics);
