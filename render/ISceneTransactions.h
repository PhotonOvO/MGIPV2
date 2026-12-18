#pragma once

#include "RenderTypes.h"

#if defined(MGIF_ENABLE_SCENE_TRANSACTIONS)
namespace demo
{
	class ISceneTransactions
	{
	public:
		virtual ~ISceneTransactions() = default;
		virtual RendererSceneTransactionInitializationResult initializeSceneTransactions(
			RendererSceneTransactionInitialState initialState) noexcept = 0;
		virtual void resetSceneTransactions() noexcept = 0;
		virtual editor::SceneApplyResult applySceneChanges(
			const editor::ApplySceneChangeRequest& request) noexcept = 0;
		virtual editor::SceneApplyResult applyFullSceneSnapshot(
			const ApplyFullSceneSnapshotRequest& request) noexcept = 0;
		virtual RendererSceneStateSnapshot activeSceneState() const noexcept = 0;
		virtual editor::RendererInstanceId editorRendererIdentity() const noexcept = 0;
		virtual editor::RendererDeviceId editorDeviceIdentity() const noexcept = 0;
	};
}
#endif
