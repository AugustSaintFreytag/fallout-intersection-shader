#pragma once

#include <vector>

namespace ShaderConstants {

	// Float constants of a vertex and pixel shader pair, recorded from the device.
	//
	// The values lie in the pool from the given offset on, in the register ranges of each shader in turn. The shaders
	// are compared only, no reference is held.
	struct Snapshot {
		const IDirect3DVertexShader9* pVertexShader;
		const IDirect3DPixelShader9* pPixelShader;
		uint32_t uiOffset;
	};

	Snapshot Record(IDirect3DDevice9* apDevice, std::vector<float>& arPool);

	bool Apply(IDirect3DDevice9* apDevice, const Snapshot& arSnapshot, const std::vector<float>& arPool);

}
