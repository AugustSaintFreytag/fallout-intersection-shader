#include "ShaderConstants.hpp"

#include <unordered_map>

// Records the float constants a draw reads and writes them back for a later draw with the same shaders.
//
// The register ranges come from the constant table of each shader. The game's shaders keep their constant tables.
// A shader without one records nothing.
namespace ShaderConstants {

	// A run of float registers a shader reads.
	struct Range {
		uint32_t uiStart;
		uint32_t uiCount;
	};

	static std::unordered_map<const void*, std::vector<Range>> kRanges;

	// Returns the float register ranges that the constant table in the given bytecode declares.
	static std::vector<Range> ReadRanges(const DWORD* apFunction) {
		std::vector<Range> kResult;
		ID3DXConstantTable* pTable = nullptr;

		if (FAILED(D3DXGetShaderConstantTable(apFunction, &pTable))) {
			return kResult;
		}

		D3DXCONSTANTTABLE_DESC kTableDesc;
		pTable->GetDesc(&kTableDesc);

		for (uint32_t i = 0; i < kTableDesc.Constants; i++) {
			D3DXCONSTANT_DESC kDesc;
			UINT uiDescCount = 1;
			const D3DXHANDLE hConstant = pTable->GetConstant(nullptr, i);

			if (FAILED(pTable->GetConstantDesc(hConstant, &kDesc, &uiDescCount))) {
				continue;
			}

			if (kDesc.RegisterSet != D3DXRS_FLOAT4 || !kDesc.RegisterCount) {
				continue;
			}

			kResult.push_back({ kDesc.RegisterIndex, kDesc.RegisterCount });
		}

		pTable->Release();
		return kResult;
	}

	// Returns the float register ranges a given vertex or pixel shader reads. Cached by shader.
	template <typename T>
	static const std::vector<Range>& GetRanges(T* apShader) {
		const auto it = kRanges.find(apShader);

		if (it != kRanges.end()) {
			return it->second;
		}

		std::vector<Range> kResult;
		UINT uiSize = 0;

		if (apShader && SUCCEEDED(apShader->GetFunction(nullptr, &uiSize)) && uiSize) {
			std::vector<uint8_t> kFunction(uiSize);

			if (SUCCEEDED(apShader->GetFunction(kFunction.data(), &uiSize))) {
				kResult = ReadRanges(reinterpret_cast<const DWORD*>(kFunction.data()));
			}
		}

		return kRanges.emplace(apShader, std::move(kResult)).first->second;
	}

	// Appends the float constants that the current shaders on the device read to the given pool.
	// Returns the shaders and where their values start in the pool.
	Snapshot Record(IDirect3DDevice9* apDevice, std::vector<float>& arPool) {
		IDirect3DVertexShader9* pVertexShader = nullptr;
		IDirect3DPixelShader9* pPixelShader = nullptr;
		apDevice->GetVertexShader(&pVertexShader);
		apDevice->GetPixelShader(&pPixelShader);

		const Snapshot kSnapshot = { pVertexShader, pPixelShader, static_cast<uint32_t>(arPool.size()) };

		for (const Range& rRange : GetRanges(pVertexShader)) {
			const size_t uiAt = arPool.size();
			arPool.resize(uiAt + rRange.uiCount * 4);
			apDevice->GetVertexShaderConstantF(rRange.uiStart, &arPool[uiAt], rRange.uiCount);
		}

		for (const Range& rRange : GetRanges(pPixelShader)) {
			const size_t uiAt = arPool.size();
			arPool.resize(uiAt + rRange.uiCount * 4);
			apDevice->GetPixelShaderConstantF(rRange.uiStart, &arPool[uiAt], rRange.uiCount);
		}

		if (pVertexShader) {
			pVertexShader->Release();
		}

		if (pPixelShader) {
			pPixelShader->Release();
		}

		return kSnapshot;
	}

	// Writes the recorded constants of a given snapshot to the device.
	// Returns false and writes nothing if the current shaders on the device differ from the recorded shaders.
	bool Apply(IDirect3DDevice9* apDevice, const Snapshot& arSnapshot, const std::vector<float>& arPool) {
		IDirect3DVertexShader9* pVertexShader = nullptr;
		IDirect3DPixelShader9* pPixelShader = nullptr;
		apDevice->GetVertexShader(&pVertexShader);
		apDevice->GetPixelShader(&pPixelShader);

		const bool bMatch = pVertexShader == arSnapshot.pVertexShader && pPixelShader == arSnapshot.pPixelShader;

		if (bMatch) {
			size_t uiAt = arSnapshot.uiOffset;

			for (const Range& rRange : GetRanges(pVertexShader)) {
				apDevice->SetVertexShaderConstantF(rRange.uiStart, &arPool[uiAt], rRange.uiCount);
				uiAt += rRange.uiCount * 4;
			}

			for (const Range& rRange : GetRanges(pPixelShader)) {
				apDevice->SetPixelShaderConstantF(rRange.uiStart, &arPool[uiAt], rRange.uiCount);
				uiAt += rRange.uiCount * 4;
			}
		}

		if (pVertexShader) {
			pVertexShader->Release();
		}

		if (pPixelShader) {
			pPixelShader->Release();
		}

		return bMatch;
	}

}
