#include "TopperPasses.hpp"

#include "Dependencies.hpp"
#include "DrawRedirect.hpp"
#include "PassLog.hpp"
#include "RenderStates.hpp"
#include "StencilTags.hpp"
#include "Settings.hpp"
#include "ShaderConstants.hpp"
#include "TerrainPasses.hpp"
#include "TopperBlend.hpp"

#include "Bethesda/BSShaderAccumulator.hpp"
#include "Bethesda/BSShaderManager.hpp"
#include "Gamebryo/NiDX9Renderer.hpp"

#include <algorithm>
#include <utility>
#include <vector>

// Draws the toppers after the opaque stage instead of during it.
//
// The per-pass hook records topper passes in the opaque stage and skips their draws. The bases behind the toppers are
// then fully drawn, and Depth Resolve's depth copy holds them without the toppers. The post-resolve callback draws the
// toppers first and has Depth Resolve copy the depth again. The ground pass, AO and everything after them see the toppers.
//
// The passes are drawn twice. The first replay writes depth and `TOPPER_BIT` only, with colour writes off.
// `TERRAIN_BLEND_BIT` of the base under each topper pixel stays. Depth Resolve then copies the depth with the
// toppers, and `TopperBlend` marks the toppers in front of a base. The second replay draws colour where `TOPPER_BIT`
// is set and writes the topper's own `TERRAIN_BLEND_BIT`. It draws the same geometry with the same shaders, so its
// depth equals the depth of the first replay and passes the depth test of each pass. The depth copy stays valid.
// A third replay draws the texture features of the marked toppers with the topper feature shader. `TopperBlend` then
// fades the foot of each topper into the floor.
//
// A pass inherits render states from the passes before it and from its pass group. `BSBatchRenderer` locks alpha test
// and alpha to coverage for each pass group (GAME - 0xB9A120). The recorder keeps the locked states a pass starts with.
// The replay forces them, so the pass cannot change them.
//
// The pass draw function sets the blend and depth states of a pass in the opaque stage, but not in the replay.
// Multi-pass lighting then drew its multiplying and additive passes with the states of the pass before them.
// Some textures and shader constants of a pass are also only set in the opaque stage, e.g. the parallax height map,
// the light colours, and the gloss power. Not verified: which game check skips the setup in the replay. The recorder
// runs each deferred pass in the opaque stage with its draws skipped. The recorder keeps the states, textures, and
// shader constants the pass draws with. The recorder reads them at the skipped draw. The recorder reads the render
// states from the device. The pass setup sets some states past the render state cache, e.g. the disabled depth
// writes of decal passes. The replay binds the textures through the cache before each pass. The replay sets the
// states before each pass and again at each draw, after the game's own setup. A technique start in the replay can
// turn depth writes back on. The replay writes the shader constants at each draw too. States locked by
// `ForcedRenderStates` keep their forced values. Later passes of the opaque stage inherit the same states as without
// deferral.
// Afterwards the replay ends the shader technique of the last pass like `RenderBatches` does, and restores the states
// it set to their values from before the replay.
//
// Reference at the pass group loop of `BSBatchRenderer` (GAME - 0xB9A120).
// Reference at `BSShaderAccumulator::RenderBatches` (GAME - 0xB63770), call at 0xB639C6.
namespace TopperPasses {

	// States a pass inherits and may change.
	static constexpr D3DRENDERSTATETYPE kInheritedStates[] = {
		D3DRS_ZENABLE, D3DRS_ZWRITEENABLE, D3DRS_ALPHAREF, D3DRS_ALPHAFUNC, D3DRS_ALPHABLENDENABLE,
		D3DRS_SRCBLEND, D3DRS_DESTBLEND, D3DRS_BLENDOP, D3DRS_CULLMODE, D3DRS_COLORWRITEENABLE,
		D3DRS_DEPTHBIAS, D3DRS_SLOPESCALEDEPTHBIAS,
	};

	// States the pass group locks. Alpha to coverage is `D3DRS_ADAPTIVETESS_Y` on NVIDIA and `D3DRS_POINTSIZE` on AMD
	// (GAME - 0xB98540).
	static constexpr D3DRENDERSTATETYPE kLockedStates[] = { D3DRS_ALPHATESTENABLE, D3DRS_ADAPTIVETESS_Y, D3DRS_POINTSIZE };

	static constexpr uint32_t TEXTURE_STAGE_COUNT = 16;

	// Index of `D3DRS_ZWRITEENABLE` in `kInheritedStates`. Passes without depth writes, such as further light passes,
	// add nothing to the texture features.
	static constexpr uint32_t Z_WRITE_INDEX = 1;
	static_assert(kInheritedStates[Z_WRITE_INDEX] == D3DRS_ZWRITEENABLE);

	// Ends the technique of the current shader and pass type, and clears both (GAME - 0xB988E0). cdecl, no arguments.
	// The per-pass draw function starts a technique when the shader or pass type changes (GAME - 0xB99390).
	static constexpr uint32_t END_TECHNIQUE = 0xB988E0;

	// A topper pass draw recorded for the replay, with the render states it started with.
	//
	// The textures are the ones bound when the game set up the pass in the opaque stage. The textures stay alive
	// until the replay in the same frame.
	struct RecordedPass {
		void* pRenderPass;
		uint32_t uiPassType;
		uint32_t uiArg2;
		uint32_t uiArg3;
		uint32_t uiArg4;
		const BSRenderedTexture* pTarget;
		uint32_t uiTags;
		uint32_t uiZFunc;
		uint32_t uiInherited[ARRAYSIZE(kInheritedStates)];
		uint32_t uiLocked[ARRAYSIZE(kLockedStates)];
		IDirect3DBaseTexture9* pTextures[TEXTURE_STAGE_COUNT];
		ShaderConstants::Snapshot kConstants;
	};

	static bool bEnabled = false;
	static std::vector<RecordedPass> kRecordedPasses;
	static std::vector<float> kConstantPool; // Shader constants of all recorded passes
	static RecordedPass* pCapturingPass = nullptr; // Pass in `Defer` whose draw state is not captured yet
	static const RecordedPass* pReplayingPass = nullptr; // Pass the replay draws now
	static double dResolveMilliseconds = 0.0; // CPU time in `ResolveSceneDepth` since the last `ConsumeResolveMilliseconds`

	// Resolves the scene depth through Depth Resolve and adds the CPU time of the call to the profile.
	static void ResolveSceneDepth(BSShaderAccumulator* apAccumulator, BSRenderedTexture* apTarget) {
		LARGE_INTEGER kStart, kEnd, kFrequency;
		QueryPerformanceCounter(&kStart);
		Dependencies::ResolveSceneDepth(apAccumulator, apTarget);
		QueryPerformanceCounter(&kEnd);
		QueryPerformanceFrequency(&kFrequency);
		dResolveMilliseconds += static_cast<double>(kEnd.QuadPart - kStart.QuadPart) * 1000.0 / static_cast<double>(kFrequency.QuadPart);
	}

	// Enables deferral if Depth Resolve can resolve the depth again. Toppers are drawn in the opaque stage otherwise.
	// Call at NVSE DeferredInit.
	void Initialize() {
		bEnabled = Settings::bDeferToppers && Dependencies::CanResolveSceneDepth();
		kRecordedPasses.reserve(256);
		kConstantPool.reserve(256 * 256);

		if (!Settings::bDeferToppers) {
			_MESSAGE("Toppers are drawn in the opaque stage: bDeferToppers is off");
		}
		else if (!bEnabled) {
			_MESSAGE("Toppers are drawn in the opaque stage: Depth Resolve does not provide ResolveSceneDepth");
		}
	}

	// Sets a render state on the device and in the render state cache. Skips a state that is locked, e.g. by
	// `ForcedRenderStates`.
	// LOD Flicker Fix remaps every value set through `NiDX9RenderState`. The recorded values are remapped already.
	static void SetDeviceState(NiDX9RenderState* apRenderState, IDirect3DDevice9* apDevice, D3DRENDERSTATETYPE aeState, uint32_t auiValue) {
		if (apRenderState->m_bSavedStates[aeState]) {
			return;
		}

		apDevice->SetRenderState(aeState, auiValue);
		apRenderState->m_akRenderStateSettings[aeState].m_uiCurrValue = auiValue;
	}

	// Sets the recorded depth function and inherited states of a given pass on the device and in the cache.
	static void ApplyRecordedStates(NiDX9RenderState* apRenderState, IDirect3DDevice9* apDevice, const RecordedPass& arPass) {
		for (uint32_t i = 0; i < ARRAYSIZE(kInheritedStates); i++) {
			SetDeviceState(apRenderState, apDevice, kInheritedStates[i], arPass.uiInherited[i]);
		}

		SetDeviceState(apRenderState, apDevice, D3DRS_ZFUNC, arPass.uiZFunc);
	}

	// Copies the depth function, inherited states, textures, and shader constants the device holds now into a given
	// recorded pass.
	//
	// The render states come from the device. The pass setup sets some states past the render state cache, e.g. the
	// disabled depth writes of decal passes.
	static void CaptureDrawState(RecordedPass& arPass, IDirect3DDevice9* apDevice) {
		const NiDX9RenderState* pRenderState = NiDX9Renderer::GetSingleton()->m_pkRenderState;
		DWORD uiValue = 0;
		apDevice->GetRenderState(D3DRS_ZFUNC, &uiValue);
		arPass.uiZFunc = uiValue;

		for (uint32_t i = 0; i < ARRAYSIZE(kInheritedStates); i++) {
			apDevice->GetRenderState(kInheritedStates[i], &uiValue);
			arPass.uiInherited[i] = uiValue;
		}

		for (uint32_t i = 0; i < TEXTURE_STAGE_COUNT; i++) {
			arPass.pTextures[i] = pRenderState->m_apkTextureStageTextures[i];
		}

		arPass.kConstants = ShaderConstants::Record(apDevice, kConstantPool);
	}

	// Records a topper pass for the replay instead of drawing it. Returns false if it has to be drawn now.
	bool Defer(void* apRenderPass, uint32_t auiPassType, uint32_t auiArg2, uint32_t auiArg3, uint32_t auiArg4, uint32_t auiTags) {
		if (!bEnabled) {
			return false;
		}

		const NiDX9RenderState* pRenderState = NiDX9Renderer::GetSingleton()->m_pkRenderState;
		IDirect3DDevice9* pDevice = NiDX9Renderer::GetSingleton()->GetD3DDevice();
		RecordedPass kPass = { apRenderPass, auiPassType, auiArg2, auiArg3, auiArg4, BSShaderManager::GetCurrentRenderTarget(), auiTags };

		for (uint32_t i = 0; i < ARRAYSIZE(kLockedStates); i++) {
			kPass.uiLocked[i] = pRenderState->m_akRenderStateSettings[kLockedStates[i]].m_uiCurrValue;
		}

		// The game sets up the pass, and `OnSkippedDraw` captures the setup at the skipped draw.
		// Without the draw redirect, the draws would go through. The pass then keeps the states it starts with.
		pCapturingPass = &kPass;

		if (DrawRedirect::IsReady()) {
			PassLog::BeginPass(apRenderPass, auiPassType, PassLog::STAGE_OPAQUE);
			DrawRedirect::SetMode(DrawRedirect::MODE_SKIP);

			TerrainPasses::DrawPass(apRenderPass, auiPassType, auiArg2, auiArg3, auiArg4);

			DrawRedirect::SetMode(DrawRedirect::MODE_OFF);
			DrawRedirect::ConsumeCounts();
			PassLog::EndPass();
		}

		// A pass without draws keeps the states left after its setup.
		if (pCapturingPass) {
			CaptureDrawState(*pCapturingPass, pDevice);
			pCapturingPass = nullptr;
		}

		kRecordedPasses.push_back(kPass);
		return true;
	}

	// Captures the draw state of the pass that `Defer` records. Call at each skipped draw.
	// Only the first draw of a pass is captured. Every topper pass has a single draw.
	void OnSkippedDraw(IDirect3DDevice9* apDevice) {
		if (!pCapturingPass) {
			return;
		}

		CaptureDrawState(*pCapturingPass, apDevice);
		pCapturingPass = nullptr;
	}

	// Sets the recorded draw state of the replayed pass again. Call at each draw outside skip mode.
	// The game's setup of the pass in the replay can change render states and constants after the replay set them,
	// e.g. a technique start turns depth writes back on. Recorded constants only apply to draws with the recorded
	// shaders.
	void OnReplayDraw(IDirect3DDevice9* apDevice) {
		if (!pReplayingPass) {
			return;
		}

		ApplyRecordedStates(NiDX9Renderer::GetSingleton()->m_pkRenderState, apDevice, *pReplayingPass);
		ShaderConstants::Apply(apDevice, pReplayingPass->kConstants, kConstantPool);
	}

	// Draws the topper passes deferred from the opaque stage of the given target, resolves the scene depth again and
	// fades the toppers into the floors they rest on. The given texture holds the scene depth from Depth Resolve's first
	// resolve. Returns the number of passes per replay.
	uint32_t Replay(BSShaderAccumulator* apAccumulator, BSRenderedTexture* apTarget, IDirect3DBaseTexture9* apDepthTexture) {
		const auto itFirst = std::find_if(kRecordedPasses.begin(), kRecordedPasses.end(), [apTarget](const RecordedPass& arPass) { return arPass.pTarget == apTarget; });

		if (itFirst == kRecordedPasses.end()) {
			return 0;
		}

		NiDX9RenderState* pRenderState = NiDX9Renderer::GetSingleton()->m_pkRenderState;
		IDirect3DDevice9* pDevice = NiDX9Renderer::GetSingleton()->GetD3DDevice();
		const bool bBlend = TopperBlend::CopyBase(pDevice, apDepthTexture);
		RenderStates::SyncTextureStages(pRenderState, pDevice, TEXTURE_STAGE_COUNT);

		// The state the opaque stage left, restored after the replay.
		const uint32_t uiSavedZFunc = pRenderState->m_akRenderStateSettings[D3DRS_ZFUNC].m_uiCurrValue;
		uint32_t uiSavedInherited[ARRAYSIZE(kInheritedStates)];

		for (uint32_t i = 0; i < ARRAYSIZE(kInheritedStates); i++) {
			uiSavedInherited[i] = pRenderState->m_akRenderStateSettings[kInheritedStates[i]].m_uiCurrValue;
		}

		uint32_t uiCount = 0;
		{
			// The stencil reference is the tag bits of each pass. The masks pick the bits each replay tests and writes.
			ForcedRenderStates kStates(pRenderState);
			kStates.Force(D3DRS_STENCILENABLE, TRUE);
			kStates.Force(D3DRS_TWOSIDEDSTENCILMODE, FALSE);
			kStates.Force(D3DRS_STENCILFUNC, D3DCMP_ALWAYS);
			kStates.Force(D3DRS_STENCILMASK, StencilTags::TOPPER_BIT);
			kStates.Force(D3DRS_STENCILPASS, D3DSTENCILOP_REPLACE);
			kStates.Force(D3DRS_STENCILFAIL, D3DSTENCILOP_KEEP);
			kStates.Force(D3DRS_STENCILZFAIL, D3DSTENCILOP_KEEP);
			kStates.Force(D3DRS_STENCILWRITEMASK, StencilTags::TOPPER_BIT);
			kStates.Force(D3DRS_STENCILREF, 0);

			for (uint32_t i = 0; i < ARRAYSIZE(kLockedStates); i++) {
				kStates.Force(kLockedStates[i], itFirst->uiLocked[i]);
			}

			// The feature replay only draws passes with depth writes, and keeps the stencil reference of the caller.
			const auto DrawPasses = [&](PassLog::Stage aeStage) {
				const bool bFeatures = aeStage == PassLog::STAGE_FEATURES;
				uint32_t uiDrawn = 0;

				for (auto it = itFirst; it != kRecordedPasses.end(); ++it) {
					if (it->pTarget != apTarget) {
						continue;
					}

					if (bFeatures && !it->uiInherited[Z_WRITE_INDEX]) {
						continue;
					}

					ApplyRecordedStates(pRenderState, pDevice, *it);

					for (uint32_t i = 0; i < ARRAYSIZE(kLockedStates); i++) {
						kStates.Update(kLockedStates[i], it->uiLocked[i]);
					}

					if (!bFeatures) {
						kStates.Update(D3DRS_STENCILREF, it->uiTags);
					}

					// Through the texture cache, so the game's own binds for the pass are skipped when they match.
					for (uint32_t i = 0; i < TEXTURE_STAGE_COUNT; i++) {
						pRenderState->SetTexture(i, it->pTextures[i]);
					}

					PassLog::BeginPass(it->pRenderPass, it->uiPassType, aeStage);
					pReplayingPass = &*it;
					TerrainPasses::DrawPass(it->pRenderPass, it->uiPassType, it->uiArg2, it->uiArg3, it->uiArg4);
					pReplayingPass = nullptr;
					PassLog::EndPass();

					uiDrawn++;
				}

				return uiDrawn;
			};

			// Depth and `TOPPER_BIT`.
			{
				ForcedRenderStates kDepthOnly(pRenderState);
				kDepthOnly.Force(D3DRS_COLORWRITEENABLE, 0);
				uiCount = DrawPasses(PassLog::STAGE_DEPTH);
			}

			// The depth with the toppers, for the topper blend and everything after the replay. The RESZ resolve of
			// Depth Resolve draws a point, which must not write stencil. It also binds the depth texture to stage 0
			// behind the cache.
			kStates.Update(D3DRS_STENCILWRITEMASK, 0);
			ResolveSceneDepth(apAccumulator, apTarget);

			if (bBlend) {
				TopperBlend::MarkBases(pDevice);
			}

			RenderStates::SyncTextureStages(pRenderState, pDevice, TEXTURE_STAGE_COUNT);

			// Colour where `TOPPER_BIT` is set, and the topper's own `TERRAIN_BLEND_BIT`.
			kStates.Update(D3DRS_STENCILFUNC, D3DCMP_EQUAL);
			kStates.Update(D3DRS_STENCILWRITEMASK, StencilTags::TERRAIN_BLEND_BIT);
			DrawPasses(PassLog::STAGE_COLOUR);

			// Texture features where the composite blends: toppers in front of a tagged base. The depth test passes as
			// in the colour replay. Colour writes go to the feature target only.
			IDirect3DPixelShader9* pFeatureShader = nullptr;

			if (bBlend) {
				pFeatureShader = TopperBlend::BeginFeatures(pDevice);
			}

			if (pFeatureShader) {
				ForcedRenderStates kFeatureStates(pRenderState);
				kFeatureStates.Force(D3DRS_COLORWRITEENABLE, D3DCOLORWRITEENABLE_RED | D3DCOLORWRITEENABLE_GREEN | D3DCOLORWRITEENABLE_BLUE | D3DCOLORWRITEENABLE_ALPHA);
				kFeatureStates.Force(D3DRS_ALPHABLENDENABLE, FALSE);
				kFeatureStates.Force(D3DRS_ZWRITEENABLE, FALSE);
				kStates.Update(D3DRS_STENCILMASK, StencilTags::TOPPER_BIT | StencilTags::TOPPER_BASE_BIT);
				kStates.Update(D3DRS_STENCILREF, StencilTags::TOPPER_BIT | StencilTags::TOPPER_BASE_BIT);
				kStates.Update(D3DRS_STENCILWRITEMASK, 0);

				DrawRedirect::SetMode(DrawRedirect::MODE_TOPPER_FEATURES);
				DrawRedirect::BeginPass(pFeatureShader);
				DrawPasses(PassLog::STAGE_FEATURES);
				DrawRedirect::SetMode(DrawRedirect::MODE_OFF);
				TopperBlend::EndFeatures(pDevice);
			}
		}

		// After the group locks are released, as in `RenderBatches`. The technique restores the states it changed.
		CdeclCall(END_TECHNIQUE);

		for (uint32_t i = 0; i < ARRAYSIZE(kInheritedStates); i++) {
			SetDeviceState(pRenderState, pDevice, kInheritedStates[i], uiSavedInherited[i]);
		}

		SetDeviceState(pRenderState, pDevice, D3DRS_ZFUNC, uiSavedZFunc);

		if (bBlend) {
			TopperBlend::Composite(pDevice, apAccumulator->m_pkCamera, apDepthTexture);
		}

		return uiCount;
	}

	// Returns the CPU time spent in depth resolves since the last call and resets it.
	double ConsumeResolveMilliseconds() {
		return std::exchange(dResolveMilliseconds, 0.0);
	}

	// Drops all recorded passes. Called once per frame before rendering, and after the replay.
	void Clear() {
		kRecordedPasses.clear();
		kConstantPool.clear();
	}

}
