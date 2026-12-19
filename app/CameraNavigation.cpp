#include "MinimalLatestApp.h"

void MinimalLatestApp::updateCameraInput()
{
  demo::profiling::ScopedCpuRange inputCameraRange("AppPreRecord.InputCamera");
  if(isAutomationEnabled())
  {
    // A native double-focus is a real editor camera action. Once it has been
    // accepted, keep the focused camera instead of overwriting it with the
    // fixed automation pose later in the same frame.
    if(!(m_p6NativeEnabled && m_p6NativeCameraEffects != 0u))
    {
      applyAutomationCameraPose();
    }
  }
  else
  {
    const bool viewportCapture =
        m_editorViewportRuntime != nullptr &&
        m_editorViewportRuntime->cameraNavigationSuppressed();
    const bool gizmoCapture =
        m_editorGizmoAdapter != nullptr &&
        m_editorGizmoAdapter->suppressesCameraAndPicking();
    const auto input = m_windowInput.sample(m_window, viewportCapture || gizmoCapture);
    if(input.toggleFullscreen)
      toggleFullscreen();
    demo::Camera& navigationCamera = hasActiveSceneCamera() ? m_sceneCameraNavigation : m_camera;
    if(glm::length(input.movement) > 0.0f)
      navigationCamera.move(glm::normalize(input.movement) * m_moveSpeed * m_frameDelta);
    if(input.mouseDelta.x != 0.0f || input.mouseDelta.y != 0.0f)
      navigationCamera.rotate(input.mouseDelta.x * m_rotateSpeed, -input.mouseDelta.y * m_rotateSpeed);
  }
  updateActiveCamera();
}

bool MinimalLatestApp::populateActiveSceneCameraUniforms(shaderio::CameraUniforms& uniforms) const
{
  if(m_editorForceFreeCamera)
  {
    return false;
  }

  if(!m_projectedSceneAsset) return false;
  std::span<const demo::SceneCamera> cameras(m_projectedSceneAsset->cameras);
  if(m_editorDocumentCameraIndex.has_value()
     && *m_editorDocumentCameraIndex < cameras.size())
  {
    cameras = cameras.subspan(*m_editorDocumentCameraIndex, 1);
  }
  return demo::populatePrimarySceneCameraUniforms(
      cameras, m_projectedSceneAsset->nodes,
      std::span<const demo::GltfNodeData>{}, m_camera.getProjectionMatrix(),
      uniforms, m_camera.getProjectionConvention());
}

bool MinimalLatestApp::hasActiveSceneCamera() const
{
  shaderio::CameraUniforms sceneCameraUniforms{};
  return populateActiveSceneCameraUniforms(sceneCameraUniforms);
}

void MinimalLatestApp::updateActiveCamera()
{
  m_camera.update();
  m_sceneCameraNavigation.update();
  refreshActiveCameraUniforms();
}

void MinimalLatestApp::refreshActiveCameraUniforms()
{
  if(m_automationStarted)
  {
    glm::mat4 projection = m_camera.getProjectionMatrix();
    if(editorVisualUsesOrthographicProjection())
    {
      const float aspect = m_viewportSize.height > 0u
          ? static_cast<float>(m_viewportSize.width) /
                static_cast<float>(m_viewportSize.height)
          : 1.0f;
      constexpr float halfVerticalSpan = 3.0f;
      projection = demo::clipspace::makeOrthographicProjection(
          -halfVerticalSpan * aspect, halfVerticalSpan * aspect,
          -halfVerticalSpan, halfVerticalSpan, 0.1f, 100.0f,
          m_camera.getProjectionConvention());
    }
    demo::populateCameraUniforms(m_camera.getViewMatrix(), projection,
                                 m_camera.getPosition(), m_cameraUniforms);
    return;
  }

  shaderio::CameraUniforms sceneCameraUniforms{};
  if(populateActiveSceneCameraUniforms(sceneCameraUniforms))
  {
    demo::populateNavigatedSceneCameraUniforms(
        sceneCameraUniforms, m_sceneCameraNavigation.getViewMatrix(), m_cameraUniforms);
  }
  else
  {
    demo::populateCameraUniforms(
        m_camera.getViewMatrix(), m_camera.getProjectionMatrix(), m_camera.getPosition(), m_cameraUniforms);
  }
}
