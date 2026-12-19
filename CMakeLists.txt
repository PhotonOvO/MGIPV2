cmake_minimum_required(VERSION 3.27)

# The final editor gate consumes replies from this same configure invocation.
# Disk query files created by project code are too late for a first configure.
cmake_file_api(
  QUERY
  API_VERSION 1
  CODEMODEL 2
  CACHE 2
  TOOLCHAINS 1
)

# These hooks execute arbitrary caller-controlled CMake before or around
# project(). A build-time check cannot defend its own ordering edge if such a
# hook cancels deferred finalization, so reject them during configure.
foreach(DEMO_EDITOR_INJECTION_CHANNEL IN ITEMS
    CMAKE_PROJECT_INCLUDE
    CMAKE_PROJECT_INCLUDE_BEFORE
    CMAKE_PROJECT_TOP_LEVEL_INCLUDES)
  if(DEFINED ${DEMO_EDITOR_INJECTION_CHANNEL}
     AND NOT "${${DEMO_EDITOR_INJECTION_CHANNEL}}" STREQUAL "")
    message(FATAL_ERROR
      "The production editor dependency gate forbids ${DEMO_EDITOR_INJECTION_CHANNEL}")
  endif()
endforeach()

if(CMAKE_SYSTEM_NAME STREQUAL "iOS")
  set(DEMO_PLATFORM_IOS ON)
  if(NOT DEFINED CMAKE_OSX_DEPLOYMENT_TARGET)
    set(CMAKE_OSX_DEPLOYMENT_TARGET "26.0" CACHE STRING
      "Minimum iOS version required by the Metal 4 backend")
  endif()
else()
  set(DEMO_PLATFORM_IOS OFF)
endif()

# Per-platform Xcode project names keep the shared MGIP.xcworkspace readable
# (DemoMac / DemoIOSSimulator / DemoIOS instead of three "Demo" projects).
# Other generators and platforms keep the historical "Demo" project name.
if(CMAKE_GENERATOR STREQUAL "Xcode")
  if(DEMO_PLATFORM_IOS)
    string(TOLOWER "${CMAKE_OSX_SYSROOT}" DEMO_PROJECT_SYSROOT_LOWER)
    if(DEMO_PROJECT_SYSROOT_LOWER MATCHES "iphonesimulator")
      set(DEMO_PROJECT_NAME DemoIOSSimulator)
    else()
      set(DEMO_PROJECT_NAME DemoIOS)
    endif()
  else()
    set(DEMO_PROJECT_NAME DemoMac)
  endif()
else()
  set(DEMO_PROJECT_NAME Demo)
endif()

if(POLICY CMP0184 AND CMAKE_HOST_WIN32)
  cmake_policy(SET CMP0184 NEW)
endif()

project(${DEMO_PROJECT_NAME} VERSION 1.0 LANGUAGES C CXX)

# Keep the editor transaction serialization sources explicit for bounded build
# and dependency audits. Debug keeps the project-wide runtime checks enabled.
option(BUILD_TESTING "Build test targets" OFF)
include(CTest)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON CACHE BOOL "Required by the editor production dependency gate" FORCE)
set(DEMO_EDITOR_DEPENDENCY_IDENTITY "${CMAKE_BINARY_DIR}/editor-dependency-build-identity.json")

include(FetchContent)

if(APPLE)
  option(DEMO_ENABLE_METAL4 "Build the Metal 4 RHI backend" ON)
else()
  option(DEMO_ENABLE_METAL4 "Build the Metal 4 RHI backend" OFF)
endif()
if(DEMO_ENABLE_METAL4 AND NOT APPLE)
  message(FATAL_ERROR "DEMO_ENABLE_METAL4 is supported only on Apple platforms")
endif()

if(DEMO_PLATFORM_IOS)
  option(DEMO_ENABLE_VULKAN "Build the Vulkan RHI backend" OFF)
else()
  option(DEMO_ENABLE_VULKAN "Build the Vulkan RHI backend" ON)
endif()
if(ANDROID AND NOT DEMO_ENABLE_VULKAN)
  message(FATAL_ERROR "The Android target currently requires the Vulkan RHI backend")
endif()

set(DEMO_METAL_CPP_COMMIT "9a8bc57c0318b84863bec2faf6605594877c5f5d")
set(DEMO_METAL_CPP_SHA256 "46736574f7afd977d7d35a13aa781edb595a43650d437b50f5779ec750879530")

if(APPLE AND DEMO_ENABLE_METAL4)
  if(DEMO_PLATFORM_IOS)
    string(TOLOWER "${CMAKE_OSX_SYSROOT}" DEMO_OSX_SYSROOT_LOWER)
    if(DEMO_OSX_SYSROOT_LOWER MATCHES "iphonesimulator")
      set(DEMO_METAL_SDK "iphonesimulator")
    else()
      set(DEMO_METAL_SDK "iphoneos")
    endif()
    set(DEMO_METAL_PLATFORM_NAME "iOS")
  else()
    set(DEMO_METAL_SDK "macosx")
    set(DEMO_METAL_PLATFORM_NAME "macOS")
  endif()

  execute_process(
    COMMAND xcrun --sdk "${DEMO_METAL_SDK}" --show-sdk-version
    OUTPUT_VARIABLE DEMO_APPLE_SDK_VERSION
    OUTPUT_STRIP_TRAILING_WHITESPACE
    RESULT_VARIABLE DEMO_APPLE_SDK_QUERY_RESULT
  )
  if(NOT DEMO_APPLE_SDK_QUERY_RESULT EQUAL 0 OR DEMO_APPLE_SDK_VERSION VERSION_LESS 26.0)
    message(FATAL_ERROR
      "The Metal 4 backend requires the ${DEMO_METAL_PLATFORM_NAME} 26 SDK. "
      "Configure with DEVELOPER_DIR pointing at Xcode 26 or newer.")
  endif()
  if(DEMO_PLATFORM_IOS AND CMAKE_OSX_DEPLOYMENT_TARGET VERSION_LESS 26.0)
    message(FATAL_ERROR
      "The current Metal 4 backend requires CMAKE_OSX_DEPLOYMENT_TARGET=26.0 or newer")
  endif()

  FetchContent_Declare(
    metal_cpp
    URL "https://github.com/bkaradzic/metal-cpp/archive/${DEMO_METAL_CPP_COMMIT}.tar.gz"
    URL_HASH "SHA256=${DEMO_METAL_CPP_SHA256}"
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
  )
  FetchContent_GetProperties(metal_cpp)
  if(NOT metal_cpp_POPULATED)
    FetchContent_Populate(metal_cpp)
  endif()
  add_library(metal_cpp_headers INTERFACE)
  target_include_directories(metal_cpp_headers INTERFACE "${metal_cpp_SOURCE_DIR}")

  find_library(DEMO_METAL_FRAMEWORK Metal REQUIRED)
  find_library(DEMO_QUARTZCORE_FRAMEWORK QuartzCore REQUIRED)
  find_library(DEMO_FOUNDATION_FRAMEWORK Foundation REQUIRED)
  find_library(DEMO_COREFOUNDATION_FRAMEWORK CoreFoundation REQUIRED)
  find_library(DEMO_METALFX_FRAMEWORK MetalFX REQUIRED)

  set(DEMO_METAL4_GENERATED_INCLUDE_DIR
    "${CMAKE_CURRENT_BINARY_DIR}/_metal4")
  file(MAKE_DIRECTORY "${DEMO_METAL4_GENERATED_INCLUDE_DIR}")

  set(DEMO_METAL4_SOURCES
    rhi/metal/Metal4Availability.h
    rhi/metal/Metal4Availability.cpp
    rhi/metal/Metal4Contract.h
    rhi/metal/Metal4Contract.cpp
    rhi/metal/MetalCpp.cpp
    rhi/metal/MetalCommon.h
    rhi/metal/MetalResourceTable.h
    rhi/metal/MetalResourceTable.cpp
    rhi/metal/MetalQueue.h
    rhi/metal/MetalQueue.cpp
    rhi/metal/MetalCommandAllocator.h
    rhi/metal/MetalCommandAllocator.cpp
    rhi/metal/MetalCommandBuffer.h
    rhi/metal/MetalCommandBuffer.cpp
    rhi/metal/MetalSurface.h
    rhi/metal/MetalSurface.cpp
    rhi/metal/MetalDevice.h
    rhi/metal/MetalDevice.cpp
    rhi/metal/MetalPipelines.h
    rhi/metal/MetalPipelines.cpp
    rhi/metal/MetalSwapchain.h
    rhi/metal/MetalSwapchain.cpp
    rhi/metal/MetalFXTemporalUpscaler.h
    rhi/metal/MetalFXTemporalUpscaler.cpp
    rhi/metal/MetalFXFrameGeneration.h
    rhi/metal/MetalFXFrameGeneration.cpp
    rhi/metal/MetalAccelerationStructureUtils.h
    rhi/metal/MetalMscDescriptorBridge.h
    rhi/metal/MetalMscDescriptorBridge.cpp
  )

  function(demo_configure_metal4_target target_name)
    target_include_directories(${target_name} PRIVATE
      "${CMAKE_CURRENT_LIST_DIR}"
      "${metal_cpp_SOURCE_DIR}"
      "${DEMO_METAL4_GENERATED_INCLUDE_DIR}"
      "/usr/local/include"
    )
    target_compile_definitions(${target_name} PUBLIC DEMO_HAS_METAL4=1)
    target_compile_options(${target_name} PRIVATE
      $<$<COMPILE_LANGUAGE:CXX>:-fblocks>
    )
    target_link_libraries(${target_name} PUBLIC
      metal_cpp_headers
      "${DEMO_METAL_FRAMEWORK}"
      "${DEMO_QUARTZCORE_FRAMEWORK}"
      "${DEMO_FOUNDATION_FRAMEWORK}"
      "${DEMO_COREFOUNDATION_FRAMEWORK}"
      "${DEMO_METALFX_FRAMEWORK}"
    )
  endfunction()
endif()

option(DEMO_RHI_CONTRACT_ONLY "Build only dependency-free public/backend RHI contract targets" OFF)
option(DEMO_EDITOR_CORE_ONLY "Build only the dependency-free scene editor core and its CPU tests" OFF)
option(DEMO_RUNTIME_REGRESSION_TESTS "Build opt-in SM01 runtime regression executables" OFF)
# The configured acceptance audit requires an external Ninja build tree.
# Normal IDE builds omit it; acceptance presets explicitly enable it.
option(DEMO_SKIP_EDITOR_DEPENDENCY_PREFLIGHT
  "Omit the external-Ninja editor acceptance audit from normal builds" ON)
# FetchContent creates an empty cache entry itself; only a non-empty value
# redirects dependency resolution and therefore constitutes an override.
if((DEFINED FETCHCONTENT_SOURCE_DIR_IMGUI AND NOT "${FETCHCONTENT_SOURCE_DIR_IMGUI}" STREQUAL "")
   OR (DEFINED ENV{FETCHCONTENT_SOURCE_DIR_IMGUI} AND NOT "$ENV{FETCHCONTENT_SOURCE_DIR_IMGUI}" STREQUAL ""))
  message(FATAL_ERROR "FETCHCONTENT_SOURCE_DIR_IMGUI overrides are forbidden by the editor dependency identity contract")
endif()
if(DEMO_RHI_CONTRACT_ONLY AND DEMO_EDITOR_CORE_ONLY)
  message(FATAL_ERROR "DEMO_RHI_CONTRACT_ONLY and DEMO_EDITOR_CORE_ONLY are mutually exclusive")
endif()

if(DEMO_RHI_CONTRACT_ONLY)
  add_executable(rhi_public_contract_tests tests/rhi_public_contract_tests.cpp)
  target_include_directories(rhi_public_contract_tests PRIVATE "${CMAKE_CURRENT_LIST_DIR}")

  add_executable(editor_rhi_contract_tests tests/editor/editor_rhi_contract_tests.cpp)
  target_compile_definitions(editor_rhi_contract_tests PRIVATE
    MGIF_DEPENDENCY_FREE_RHI_CONTRACT=1
    MGIF_TEST_SOURCE_DIR="${CMAKE_CURRENT_LIST_DIR}")
  target_include_directories(editor_rhi_contract_tests PRIVATE
    "${CMAKE_CURRENT_LIST_DIR}/scene/editor/include"
    "${CMAKE_CURRENT_LIST_DIR}"
  )

  if(BUILD_TESTING)
  # Hybrid RT framework contract (feature 001-hybrid-rt-gi). Device-free by design: see the file
  # header for why the device-backed signal tests stay open until the T022 wiring lands.
  add_executable(rt_framework_contract_tests
    tests/render/rt_framework_contract_test.cpp
    render/rt/RTFeature.cpp
    render/rt/RTPipeline.cpp
  )
  target_include_directories(rt_framework_contract_tests PRIVATE ${CMAKE_CURRENT_LIST_DIR})
  add_test(NAME rt_framework_contract COMMAND rt_framework_contract_tests)
    add_test(NAME rhi_public_contract COMMAND rhi_public_contract_tests)
    add_test(NAME scene_editor.rhi_contract COMMAND editor_rhi_contract_tests)
  endif()

  if(WIN32)
    add_library(rhi_d3d12_contract OBJECT
      rhi/d3d12/D3D12Device.cpp
      rhi/d3d12/D3D12Queue.cpp
      rhi/d3d12/D3D12CommandAllocator.cpp
      rhi/d3d12/D3D12CommandBuffer.cpp
      rhi/d3d12/D3D12PipelineDevice.cpp
      rhi/d3d12/D3D12Swapchain.cpp
    )
    target_include_directories(rhi_d3d12_contract PRIVATE "${CMAKE_CURRENT_LIST_DIR}")
    target_compile_definitions(rhi_d3d12_contract PRIVATE DEMO_HAS_D3D12=1)
  endif()

  if(APPLE)
    find_library(DEMO_METAL_FRAMEWORK Metal REQUIRED)
    find_library(DEMO_FOUNDATION_FRAMEWORK Foundation REQUIRED)
    add_executable(metal4_contract_tests
      tests/metal4_contract_tests.cpp
      rhi/metal/Metal4Availability.cpp
      rhi/metal/Metal4Contract.cpp
    )
    target_include_directories(metal4_contract_tests PRIVATE
      "${CMAKE_CURRENT_LIST_DIR}"
      "${metal_cpp_SOURCE_DIR}")
    target_compile_options(metal4_contract_tests PRIVATE -fblocks)
    target_link_libraries(metal4_contract_tests PRIVATE
      "${DEMO_METAL_FRAMEWORK}"
      "${DEMO_FOUNDATION_FRAMEWORK}"
    )
    if(BUILD_TESTING)
      add_test(NAME metal4_contract COMMAND metal4_contract_tests)
    endif()
  endif()
  return()
endif()

FetchContent_Declare(
  tinygltf
  GIT_REPOSITORY https://github.com/syoyo/tinygltf.git
  GIT_TAG v2.9.3
)
set(TINYGLTF_BUILD_LOADER_EXAMPLE OFF CACHE BOOL "" FORCE)
set(TINYGLTF_BUILD_VALIDATION_EXAMPLE OFF CACHE BOOL "" FORCE)
set(TINYGLTF_BUILD_GL_EXAMPLE OFF CACHE BOOL "" FORCE)
set(TINYGLTF_BUILD_VALIDATION_TESTS OFF CACHE BOOL "" FORCE)
set(TINYGLTF_INSTALL OFF CACHE BOOL "" FORCE)
set(TINYGLTF_HEADER_ONLY ON CACHE BOOL "Use explicitly owned TinyGLTF implementation translation units" FORCE)
FetchContent_MakeAvailable(tinygltf)

FetchContent_Declare(
  glm
  GIT_REPOSITORY https://github.com/g-truc/glm.git
  GIT_TAG master
)
FetchContent_MakeAvailable(glm)

add_library(scene_change_contract STATIC
  scene/editor/include/mgif/scene_editor/SceneChangeSet.h
  scene/editor/include/mgif/scene_editor/SceneChangeCanonicalizer.h
  scene/editor/SceneChangeSet.cpp
  scene/editor/SceneChangeCanonicalizer.cpp
)
add_library(MGIF::scene_change_contract ALIAS scene_change_contract)
target_include_directories(scene_change_contract
  PUBLIC "${CMAKE_CURRENT_LIST_DIR}/scene/editor/include"
)
target_compile_features(scene_change_contract PUBLIC cxx_std_20)
target_link_libraries(scene_change_contract PRIVATE "$<$<PLATFORM_ID:Windows>:bcrypt;crypt32>")
add_library(mgif_gltf_source STATIC
  loader/TinyGltfImplementation.cpp
  loader/GltfIoPaths.h
  loader/GltfSourceReader.cpp
  scene/editor/include/mgif/scene_editor/GltfSource.h
  scene/editor/GltfValidator.cpp)
target_include_directories(mgif_gltf_source PUBLIC
  "${CMAKE_CURRENT_LIST_DIR}/scene/editor/include")
target_compile_features(mgif_gltf_source PUBLIC cxx_std_20)
target_link_libraries(mgif_gltf_source PRIVATE tinygltf)

add_library(scene_editor_document STATIC
  scene/editor/include/mgif/scene_editor/EditorLimits.h
  scene/editor/include/mgif/scene_editor/EditorObjectId.h
  scene/editor/include/mgif/scene_editor/EditorHistoryPolicy.h
  scene/editor/include/mgif/scene_editor/GltfDocument.h
  scene/editor/include/mgif/scene_editor/StructuralDelta.h
  scene/editor/include/mgif/scene_editor/SceneCommands.h
  scene/editor/include/mgif/scene_editor/GltfDocumentIO.h
  scene/editor/include/mgif/scene_editor/GltfSemanticCompare.h
  scene/editor/include/mgif/scene_editor/GltfValidator.h
  scene/editor/GltfDocument.cpp
  scene/editor/StructuralDelta.cpp
  scene/editor/SceneCommands.cpp
  scene/editor/GltfDocumentIO.cpp
  scene/editor/GltfSemanticCompare.cpp
)
add_library(MGIF::scene_editor_document ALIAS scene_editor_document)
target_include_directories(scene_editor_document
  PUBLIC "${CMAKE_CURRENT_LIST_DIR}/scene/editor/include"
)
target_compile_features(scene_editor_document PUBLIC cxx_std_20)
target_link_libraries(scene_editor_document PRIVATE tinygltf mgif_gltf_source)
if(WIN32
   AND CMAKE_CXX_COMPILER_ID STREQUAL "MSVC"
   AND POLICY CMP0184
   AND NOT DEFINED CMAKE_MSVC_RUNTIME_CHECKS
   AND NOT CMAKE_CXX_FLAGS_DEBUG MATCHES "[-/]RTC"
   AND NOT CMAKE_CXX_FLAGS MATCHES "[-/]RTC")
  # Windows Debug editor saves took 75.160 s and 73.787 s. Fresh Windows
  # MSVC CMake 4+ builds reject /RTC1 with /O2 (D8016), and /RTC- does not
  # work. Clear runtime checks only for this target, then restore /RTC1 per
  # source; TinyGLTF alone gets /O2 in Debug to keep editor saves usable.
  # Existing caches and custom runtime-check flags bypass this block.
  set_target_properties(scene_editor_document mgif_gltf_source PROPERTIES
    MSVC_RUNTIME_CHECKS "")
  get_target_property(scene_editor_document_sources scene_editor_document SOURCES)
  get_target_property(gltf_source_files mgif_gltf_source SOURCES)
  foreach(source IN LISTS scene_editor_document_sources gltf_source_files)
    if(source STREQUAL "loader/TinyGltfImplementation.cpp"
       OR source MATCHES "/loader/TinyGltfImplementation[.]cpp$")
      set_property(SOURCE "${source}" APPEND PROPERTY COMPILE_OPTIONS
        "$<$<CONFIG:Debug>:/O2>"
        "$<$<CONFIG:Debug>:/Ob2>")
    elseif(source MATCHES "[.]cpp$")
      set_property(SOURCE "${source}" APPEND PROPERTY COMPILE_OPTIONS
        "$<$<CONFIG:Debug>:/RTC1>")
    endif()
  endforeach()
endif()
if(BUILD_TESTING)
  target_compile_definitions(scene_editor_document PRIVATE
    MGIF_EDITOR_TESTING=1)
endif()

option(USE_SLANG "Use Slang shaders instead of GLSL" ON)
if(APPLE AND DEMO_ENABLE_METAL4 AND NOT USE_SLANG)
  message(FATAL_ERROR
    "The Metal 4 backend requires Slang as the shader source authority")
endif()
if(USE_SLANG)
  message(STATUS "Shader Authority: Slang is the single source of truth")
  message(STATUS "  - Slang compilation: ENABLED")
  message(STATUS "  - Reflection metadata: ENABLED")
  message(STATUS "  - GLSL compilation: DISABLED (compatibility mode only)")
else()
  message(WARNING "Shader Authority: GLSL mode is NOT RECOMMENDED for production")
  message(WARNING "  - Slang compilation: DISABLED")
  message(WARNING "  - Reflection metadata: DISABLED")
  message(WARNING "  - This mode is for testing only, not for authoritative shader contracts")
endif()

add_library(scene_editor_core STATIC
  scene/editor/include/mgif/scene_editor/EditorClock.h
  scene/editor/include/mgif/scene_editor/EditorFaultInjection.h
  scene/editor/include/mgif/scene_editor/EditorSelection.h
  scene/editor/include/mgif/scene_editor/testing/EditorStateInspector.h
  scene/editor/include/mgif/scene_editor/commands/EditorCommand.h
  scene/editor/include/mgif/scene_editor/commands/EditorHistory.h
  scene/editor/include/mgif/scene_editor/commands/HistoryLifecycle.h
  scene/editor/include/mgif/scene_editor/commands/TransformCommands.h
  scene/editor/include/mgif/scene_editor/commands/HierarchyCommands.h
  scene/editor/include/mgif/scene_editor/commands/PropertyCommands.h
  scene/editor/include/mgif/scene_editor/commands/ContinuousEdit.h
  scene/editor/include/mgif/scene_editor/EditorSession.h
  scene/editor/include/mgif/scene_editor/SceneEditor.h
  scene/editor/SceneEditorCore.cpp
  scene/editor/EditorSelection.cpp
  scene/editor/commands/EditorCommand.cpp
  scene/editor/commands/EditorHistory.cpp
  scene/editor/commands/HistoryLifecycle.cpp
  scene/editor/commands/TransformCommands.cpp
  scene/editor/commands/HierarchyCommands.cpp
  scene/editor/commands/PropertyCommands.cpp
  scene/editor/commands/ContinuousEdit.cpp
  scene/editor/EditorSession.cpp
  scene/editor/SceneEditor.cpp
)
add_library(MGIF::scene_editor_core ALIAS scene_editor_core)
target_include_directories(scene_editor_core PUBLIC "${CMAKE_CURRENT_LIST_DIR}/scene/editor/include")
target_compile_features(scene_editor_core PUBLIC cxx_std_20)
target_link_libraries(scene_editor_core PRIVATE scene_editor_document)
if(BUILD_TESTING AND NOT ANDROID)
  add_library(scene_editor_core_legacy_test STATIC scene/editor/include/mgif/scene_editor/EditorClock.h scene/editor/include/mgif/scene_editor/EditorFaultInjection.h scene/editor/include/mgif/scene_editor/EditorSelection.h scene/editor/include/mgif/scene_editor/testing/EditorStateInspector.h scene/editor/include/mgif/scene_editor/commands/EditorCommand.h scene/editor/include/mgif/scene_editor/commands/EditorHistory.h scene/editor/include/mgif/scene_editor/commands/HistoryLifecycle.h scene/editor/include/mgif/scene_editor/commands/TransformCommands.h scene/editor/include/mgif/scene_editor/commands/HierarchyCommands.h scene/editor/include/mgif/scene_editor/commands/PropertyCommands.h scene/editor/include/mgif/scene_editor/commands/ContinuousEdit.h scene/editor/include/mgif/scene_editor/EditorSession.h scene/editor/include/mgif/scene_editor/SceneEditor.h scene/editor/SceneEditorCore.cpp scene/editor/EditorSelection.cpp scene/editor/commands/EditorCommand.cpp scene/editor/commands/EditorHistory.cpp scene/editor/commands/HistoryLifecycle.cpp scene/editor/commands/TransformCommands.cpp scene/editor/commands/HierarchyCommands.cpp scene/editor/commands/PropertyCommands.cpp scene/editor/commands/ContinuousEdit.cpp scene/editor/EditorSession.cpp scene/editor/SceneEditor.cpp)
  target_include_directories(scene_editor_core_legacy_test PUBLIC "${CMAKE_CURRENT_LIST_DIR}/scene/editor/include")
  target_compile_features(scene_editor_core_legacy_test PUBLIC cxx_std_20)
  target_compile_definitions(scene_editor_core_legacy_test PUBLIC MGIF_LEGACY_SELECTION_TESTING=1)
  target_link_libraries(scene_editor_core_legacy_test PRIVATE scene_editor_document)
endif()
add_library(scene_change_capture_runtime STATIC
  scene/editor/include/mgif/scene_editor/SceneChangeCapture.h
  scene/editor/SceneChangeCapture.cpp
)
add_library(MGIF::scene_change_capture_runtime ALIAS
  scene_change_capture_runtime)
target_include_directories(scene_change_capture_runtime
  PUBLIC "${CMAKE_CURRENT_LIST_DIR}/scene/editor/include"
)
target_compile_features(scene_change_capture_runtime PUBLIC cxx_std_20)
target_link_libraries(scene_change_capture_runtime PUBLIC scene_change_contract)

add_library(scene_runtime_mapping_runtime STATIC
  scene/editor/include/mgif/scene_editor/SceneRuntimeMapping.h
  scene/editor/SceneRuntimeMapping.cpp
)
add_library(MGIF::scene_runtime_mapping_runtime ALIAS
  scene_runtime_mapping_runtime)
target_include_directories(scene_runtime_mapping_runtime
  PUBLIC "${CMAKE_CURRENT_LIST_DIR}/scene/editor/include"
)
target_compile_features(scene_runtime_mapping_runtime PUBLIC cxx_std_20)
target_link_libraries(scene_runtime_mapping_runtime PUBLIC
  scene_change_contract)

add_library(scene_editor_interaction_contract STATIC
  scene/editor/include/mgif/scene_editor/EditorPicking.h
  scene/editor/EditorPicking.cpp
)
add_library(MGIF::scene_editor_interaction_contract ALIAS
  scene_editor_interaction_contract)
target_include_directories(scene_editor_interaction_contract PUBLIC "${CMAKE_CURRENT_LIST_DIR}/scene/editor/include" "${CMAKE_CURRENT_LIST_DIR}")
target_compile_features(scene_editor_interaction_contract PUBLIC cxx_std_20)
target_link_libraries(scene_editor_interaction_contract PUBLIC
  scene_runtime_mapping_runtime
)

if(NOT ANDROID)
  add_library(animation_playback_runtime STATIC
    scene/editor/include/mgif/scene_editor/AnimationPlayback.h
    scene/editor/AnimationPlayback.cpp
  )
  add_library(MGIF::animation_playback_runtime ALIAS animation_playback_runtime)
  target_include_directories(animation_playback_runtime
    PUBLIC "${CMAKE_CURRENT_LIST_DIR}/scene/editor/include"
    PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/_deps/tinygltf-src"
  )
  target_compile_features(animation_playback_runtime PUBLIC cxx_std_20)
  target_link_libraries(animation_playback_runtime PRIVATE scene_editor_document)

  add_library(scene_compactor_runtime STATIC
    scene/editor/include/mgif/scene_editor/SceneCompactor.h
    scene/editor/SceneCompactor.cpp
  )
  add_library(MGIF::scene_compactor_runtime ALIAS scene_compactor_runtime)
  target_include_directories(scene_compactor_runtime
    PUBLIC "${CMAKE_CURRENT_LIST_DIR}/scene/editor/include"
    PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/_deps/tinygltf-src"
  )
  target_compile_features(scene_compactor_runtime PUBLIC cxx_std_20)
  target_link_libraries(scene_compactor_runtime PRIVATE scene_editor_document)

  add_library(scene_merger_runtime STATIC
    scene/editor/include/mgif/scene_editor/SceneMerger.h
    scene/editor/SceneMerger.cpp
  )
  add_library(MGIF::scene_merger_runtime ALIAS scene_merger_runtime)
  target_include_directories(scene_merger_runtime
    PUBLIC "${CMAKE_CURRENT_LIST_DIR}/scene/editor/include"
    PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/_deps/tinygltf-src"
  )
  target_compile_features(scene_merger_runtime PUBLIC cxx_std_20)
  target_link_libraries(scene_merger_runtime PRIVATE scene_editor_document)

  add_library(scene_mapping_validation STATIC scene/editor/SceneMappingValidation.cpp)
  target_compile_features(scene_mapping_validation PUBLIC cxx_std_20)
  target_include_directories(scene_mapping_validation PRIVATE
    "${CMAKE_CURRENT_BINARY_DIR}/_deps/glm-src")
  target_link_libraries(scene_mapping_validation PUBLIC
    scene_runtime_mapping_runtime scene_editor_document)
  add_library(scene_runtime_mapping_contract INTERFACE)
  add_library(MGIF::scene_runtime_mapping_contract ALIAS
    scene_runtime_mapping_contract)
  target_link_libraries(scene_runtime_mapping_contract INTERFACE
    scene_mapping_validation)

  add_library(renderer_scene_transaction STATIC
    render/editor/SceneDeltaCounters.h
    render/editor/SceneDeltaCounters.cpp
    render/editor/SceneDeltaResourceJournal.h
    render/editor/SceneDeltaResourceJournal.cpp
    render/editor/SceneRuntimePublisher.h
    render/editor/SceneRuntimePublisher.cpp
  )
  add_library(MGIF::renderer_scene_transaction ALIAS renderer_scene_transaction)
  target_include_directories(renderer_scene_transaction
    PUBLIC
      "${CMAKE_CURRENT_LIST_DIR}"
      "${CMAKE_CURRENT_LIST_DIR}/scene/editor/include"
  )
  target_compile_features(renderer_scene_transaction PUBLIC cxx_std_20)
  target_link_libraries(renderer_scene_transaction PUBLIC
    scene_change_contract
    glm
    tinygltf)

  add_library(editor_overlay_runtime STATIC
    render/editor/include/mgif/editor/EditorGridMath.h
    render/editor/include/mgif/editor/EditorOverlay.h
    render/editor/include/mgif/editor/TransformGizmoMath.h
    render/editor/EditorGridMath.cpp
    render/editor/EditorOverlay.cpp
    render/editor/TransformGizmoMath.cpp
  )
  add_library(MGIF::editor_overlay_runtime ALIAS editor_overlay_runtime)
  target_include_directories(editor_overlay_runtime
    PUBLIC
      "${CMAKE_CURRENT_LIST_DIR}/render/editor/include"
      "${CMAKE_CURRENT_BINARY_DIR}/_deps/glm-src"
  )
  target_compile_features(editor_overlay_runtime PUBLIC cxx_std_20)

endif()

if(BUILD_TESTING AND NOT ANDROID)
  find_package(Python3 REQUIRED COMPONENTS Interpreter)
  add_executable(portable_bit_representation_tests
    tests/editor/portable_bit_representation_tests.cpp
  )
  target_include_directories(portable_bit_representation_tests PRIVATE
    "${CMAKE_CURRENT_LIST_DIR}/scene/editor/include"
  )
  target_compile_features(portable_bit_representation_tests PRIVATE cxx_std_20)
  add_test(NAME scene_editor.portable_bit_representation
    COMMAND portable_bit_representation_tests)

  add_executable(automation_asset_identity_tests
    tests/editor/automation_asset_identity_tests.cpp
  )
  target_include_directories(automation_asset_identity_tests PRIVATE
    "${CMAKE_CURRENT_LIST_DIR}")
  target_compile_definitions(automation_asset_identity_tests PRIVATE
    MGIF_TEST_SOURCE_DIR="${CMAKE_CURRENT_LIST_DIR}")
  target_compile_features(automation_asset_identity_tests PRIVATE cxx_std_20)
  add_test(NAME scene_editor.automation_asset_identity
    COMMAND automation_asset_identity_tests)

  add_executable(editor_transaction_smoke_tests
    tests/editor/editor_transaction_smoke_tests.cpp
  )
  target_include_directories(editor_transaction_smoke_tests PRIVATE
    "${CMAKE_CURRENT_LIST_DIR}")
  target_compile_features(editor_transaction_smoke_tests PRIVATE cxx_std_20)
  add_test(NAME scene_editor.editor_transaction_smoke
    COMMAND editor_transaction_smoke_tests)
  add_test(NAME scene_editor.editor_transaction_smoke_validator
    COMMAND "${Python3_EXECUTABLE}" -B
            "${CMAKE_CURRENT_LIST_DIR}/tests/editor/editor_transaction_smoke_validator_tests.py"
            -v)
  set_tests_properties(scene_editor.editor_transaction_smoke PROPERTIES
    LABELS "scene-editor-p5-automation")
  set_tests_properties(scene_editor.editor_transaction_smoke_validator PROPERTIES
    LABELS "scene-editor-p5-automation")

  add_executable(editor_transaction_path_tests
    tests/editor/editor_transaction_path_tests.cpp
    app/editor/EditorTransactionPath.cpp
  )
  target_include_directories(editor_transaction_path_tests PRIVATE
    "${CMAKE_CURRENT_LIST_DIR}")
  target_compile_features(editor_transaction_path_tests PRIVATE cxx_std_20)
  add_test(NAME scene_editor.editor_transaction_path
    COMMAND editor_transaction_path_tests)
  set_tests_properties(scene_editor.editor_transaction_path PROPERTIES
    LABELS "scene-editor-p5-automation")

  add_executable(scene_change_set_tests
    tests/editor/scene_change_set_tests.cpp
  )
  target_link_libraries(scene_change_set_tests PRIVATE scene_change_contract)
  add_test(NAME scene_editor.scene_change_set COMMAND scene_change_set_tests)

  add_executable(scene_change_capture_tests
    tests/editor/scene_change_capture_tests.cpp
  )
  target_link_libraries(scene_change_capture_tests PRIVATE scene_editor_core_legacy_test)
  target_link_libraries(scene_change_capture_tests PRIVATE
    scene_editor_document scene_change_capture_runtime)
  add_test(NAME scene_editor.scene_change_capture COMMAND scene_change_capture_tests)

  add_executable(scene_runtime_mapping_tests
    tests/editor/scene_runtime_mapping_tests.cpp
  )
  target_compile_definitions(scene_runtime_mapping_tests PRIVATE
    MGIF_SCENE_MAPPING_FACTORY_ONLY=1)
  target_link_libraries(scene_runtime_mapping_tests PRIVATE scene_editor_document)
  target_link_libraries(scene_runtime_mapping_tests PRIVATE
    scene_runtime_mapping_contract)
  add_test(NAME scene_editor.scene_runtime_mapping COMMAND scene_runtime_mapping_tests)

  add_executable(renderer_scene_publication_tests
    tests/editor/renderer_scene_publication_tests.cpp
  )
  target_link_libraries(renderer_scene_publication_tests PRIVATE
    renderer_scene_transaction)
  add_test(NAME scene_editor.renderer_scene_publication
    COMMAND renderer_scene_publication_tests)

  add_executable(scene_delta_fake_rhi_tests
    tests/editor/scene_delta_fake_rhi_tests.cpp
  )
  target_link_libraries(scene_delta_fake_rhi_tests PRIVATE
    renderer_scene_transaction)
  add_test(NAME scene_editor.scene_delta_fake_rhi
    COMMAND scene_delta_fake_rhi_tests)

  add_executable(scene_editor_p0_support_tests
    tests/editor/editor_p0_support_tests.cpp
    tests/editor/support/EditorTestSupport.h
  )
  target_include_directories(scene_editor_p0_support_tests PRIVATE "${CMAKE_CURRENT_LIST_DIR}")
  target_link_libraries(scene_editor_p0_support_tests PRIVATE scene_editor_core)
  add_test(NAME scene_editor.p0_support COMMAND scene_editor_p0_support_tests)

  add_executable(scene_editor_identity_tests
    tests/editor/editor_identity_tests.cpp
  )
  target_include_directories(scene_editor_identity_tests PRIVATE "${CMAKE_CURRENT_LIST_DIR}")
  target_link_libraries(scene_editor_identity_tests PRIVATE scene_editor_core)
  add_test(NAME scene_editor.identity COMMAND scene_editor_identity_tests)

  add_executable(gltf_document_load_tests
    tests/editor/gltf_document_load_tests.cpp
  )
  target_include_directories(gltf_document_load_tests PRIVATE "${CMAKE_CURRENT_LIST_DIR}")
  target_compile_definitions(gltf_document_load_tests PRIVATE
    MGIF_TEST_SOURCE_DIR="${CMAKE_CURRENT_LIST_DIR}"
  )
  target_link_libraries(gltf_document_load_tests PRIVATE scene_editor_core)
  add_test(NAME scene_editor.gltf_document_load COMMAND gltf_document_load_tests)

  add_executable(gltf_document_roundtrip_tests
    tests/editor/gltf_document_roundtrip_tests.cpp
  )
  target_include_directories(gltf_document_roundtrip_tests PRIVATE "${CMAKE_CURRENT_LIST_DIR}")
  target_compile_definitions(gltf_document_roundtrip_tests PRIVATE
    MGIF_TEST_SOURCE_DIR="${CMAKE_CURRENT_LIST_DIR}"
  )
  target_link_libraries(gltf_document_roundtrip_tests PRIVATE scene_editor_core)
  add_test(NAME scene_editor.gltf_document_roundtrip COMMAND gltf_document_roundtrip_tests)

  add_executable(gltf_document_io_tests
    tests/editor/gltf_document_io_tests.cpp
  )
  target_include_directories(gltf_document_io_tests PRIVATE "${CMAKE_CURRENT_LIST_DIR}")
  target_compile_definitions(gltf_document_io_tests PRIVATE
    MGIF_TEST_SOURCE_DIR="${CMAKE_CURRENT_LIST_DIR}"
  )
  target_link_libraries(gltf_document_io_tests PRIVATE scene_editor_core)
  add_test(NAME scene_editor.gltf_document_io COMMAND gltf_document_io_tests)

  add_executable(gltf_validator_tests
    tests/editor/gltf_validator_tests.cpp
  )
  target_include_directories(gltf_validator_tests PRIVATE "${CMAKE_CURRENT_LIST_DIR}")
  target_compile_definitions(gltf_validator_tests PRIVATE
    MGIF_TEST_SOURCE_DIR="${CMAKE_CURRENT_LIST_DIR}"
  )
  target_link_libraries(gltf_validator_tests PRIVATE scene_editor_core tinygltf)
  add_test(NAME scene_editor.gltf_validator COMMAND gltf_validator_tests)

  add_executable(gltf_accessor_payload_tests
    tests/editor/gltf_accessor_payload_tests.cpp
  )
  target_include_directories(gltf_accessor_payload_tests PRIVATE "${CMAKE_CURRENT_LIST_DIR}")
  target_compile_definitions(gltf_accessor_payload_tests PRIVATE
    MGIF_TEST_SOURCE_DIR="${CMAKE_CURRENT_LIST_DIR}"
  )
  target_link_libraries(gltf_accessor_payload_tests PRIVATE scene_editor_core tinygltf)
  add_test(NAME scene_editor.gltf_accessor_payload COMMAND gltf_accessor_payload_tests)

  add_executable(animation_playback_tests
    tests/editor/animation_playback_tests.cpp
  )
  target_compile_features(animation_playback_tests PRIVATE cxx_std_20)
  target_compile_definitions(animation_playback_tests PRIVATE
    MGIF_TEST_SOURCE_DIR="${CMAKE_CURRENT_LIST_DIR}"
  )
  target_link_libraries(animation_playback_tests PRIVATE animation_playback_runtime)
  add_test(NAME scene_editor.animation_playback COMMAND animation_playback_tests)

  add_executable(p2_projection_cpu_tests
    tests/editor/scene_projection_tests.cpp
    scene/editor/SceneProjection.cpp
    scene/editor/SceneRuntimeMapping.cpp
    scene/editor/SceneMappingValidation.cpp
    loader/GltfLoader.cpp
    loader/GltfSource.cpp
    loader/SceneCacheSerializer.cpp
    scene/SceneAssetBuilder.cpp
    scene/SceneAssetSerializer.cpp
  )
  target_include_directories(p2_projection_cpu_tests PRIVATE
    "${CMAKE_CURRENT_LIST_DIR}"
    "${CMAKE_CURRENT_LIST_DIR}/scene/editor/include"
  )
  target_compile_definitions(p2_projection_cpu_tests PRIVATE
    MGIF_TEST_SOURCE_DIR="${CMAKE_CURRENT_LIST_DIR}"
  )
  target_link_libraries(p2_projection_cpu_tests PRIVATE scene_editor_document glm tinygltf)
  add_test(NAME scene_editor.scene_projection COMMAND p2_projection_cpu_tests)

  add_executable(scene_editor_scene_commands_tests
    tests/editor/scene_commands_tests.cpp
    scene/editor/SceneProjection.cpp
    scene/editor/SceneRuntimeMapping.cpp
    scene/editor/SceneMappingValidation.cpp
    loader/GltfLoader.cpp
    loader/GltfSource.cpp
    loader/SceneCacheSerializer.cpp
    scene/SceneAssetBuilder.cpp
    scene/SceneAssetSerializer.cpp
  )
  target_include_directories(scene_editor_scene_commands_tests PRIVATE
    "${CMAKE_CURRENT_LIST_DIR}"
    "${CMAKE_CURRENT_LIST_DIR}/scene/editor/include"
  )
  target_compile_definitions(scene_editor_scene_commands_tests PRIVATE
    MGIF_TEST_SOURCE_DIR="${CMAKE_CURRENT_LIST_DIR}"
  )
  target_link_libraries(scene_editor_scene_commands_tests PRIVATE
    scene_editor_core_legacy_test glm tinygltf
  )
  add_test(NAME scene_editor.scene_commands COMMAND scene_editor_scene_commands_tests)

  add_executable(scene_editor_mutation_tests
    tests/editor/scene_editor_mutation_tests.cpp
  )
  target_include_directories(scene_editor_mutation_tests PRIVATE "${CMAKE_CURRENT_LIST_DIR}")
  target_compile_definitions(scene_editor_mutation_tests PRIVATE
    MGIF_TEST_SOURCE_DIR="${CMAKE_CURRENT_LIST_DIR}"
  )
  target_link_libraries(scene_editor_mutation_tests PRIVATE scene_editor_core_legacy_test)
  add_test(NAME scene_editor.mutation COMMAND scene_editor_mutation_tests)

  add_executable(scene_editor_p3_regression_tests
    tests/editor/scene_editor_p3_regression_tests.cpp
    scene/editor/SceneProjection.cpp
    scene/editor/SceneRuntimeMapping.cpp
    scene/editor/SceneMappingValidation.cpp
    loader/GltfLoader.cpp
    loader/GltfSource.cpp
    loader/SceneCacheSerializer.cpp
    scene/SceneAssetBuilder.cpp
    scene/SceneAssetSerializer.cpp
  )
  target_include_directories(scene_editor_p3_regression_tests PRIVATE
    "${CMAKE_CURRENT_LIST_DIR}"
    "${CMAKE_CURRENT_LIST_DIR}/scene/editor/include"
  )
  target_compile_definitions(scene_editor_p3_regression_tests PRIVATE
    MGIF_TEST_SOURCE_DIR="${CMAKE_CURRENT_LIST_DIR}"
  )
  target_link_libraries(scene_editor_p3_regression_tests PRIVATE
    scene_editor_core glm tinygltf
  )
  add_test(NAME scene_editor.p3_regression COMMAND scene_editor_p3_regression_tests)

  set(DEMO_EDITOR_P4_PROJECTION_TEST_SOURCES
    scene/editor/SceneProjection.cpp
    scene/editor/SceneRuntimeMapping.cpp
    scene/editor/SceneMappingValidation.cpp
    loader/GltfLoader.cpp
    loader/GltfSource.cpp
    loader/SceneCacheSerializer.cpp
    scene/SceneAssetBuilder.cpp
    scene/SceneAssetSerializer.cpp
  )

  set(DEMO_EDITOR_P4_HEADER_SELF_CONTAINMENT_SOURCES
    tests/editor/header_self_containment/editor_history_policy_header.cpp
    tests/editor/header_self_containment/structural_delta_header.cpp
    tests/editor/header_self_containment/editor_selection_header.cpp
    tests/editor/header_self_containment/editor_state_inspector_header.cpp
    tests/editor/header_self_containment/editor_command_header.cpp
    tests/editor/header_self_containment/editor_history_header.cpp
    tests/editor/header_self_containment/history_lifecycle_header.cpp
    tests/editor/header_self_containment/editor_session_header.cpp
    tests/editor/header_self_containment/transform_commands_header.cpp
    tests/editor/header_self_containment/hierarchy_commands_header.cpp
    tests/editor/header_self_containment/property_commands_header.cpp
    tests/editor/header_self_containment/continuous_edit_header.cpp
  )

  add_executable(editor_history_core_tests
    tests/editor/editor_history_core_tests.cpp
    ${DEMO_EDITOR_P4_HEADER_SELF_CONTAINMENT_SOURCES}
  )
  add_executable(editor_history_structural_tests
    tests/editor/editor_history_structural_tests.cpp
    ${DEMO_EDITOR_P4_PROJECTION_TEST_SOURCES}
  )
  add_executable(editor_history_property_tests
    tests/editor/editor_history_property_tests.cpp
    ${DEMO_EDITOR_P4_PROJECTION_TEST_SOURCES}
  )
  add_executable(editor_continuous_edit_tests
    tests/editor/editor_continuous_edit_tests.cpp
    ${DEMO_EDITOR_P4_PROJECTION_TEST_SOURCES}
  )

  foreach(DEMO_EDITOR_P4_TEST_TARGET IN ITEMS
      editor_history_core_tests
      editor_history_structural_tests
      editor_history_property_tests
      editor_continuous_edit_tests)
    target_include_directories(${DEMO_EDITOR_P4_TEST_TARGET} PRIVATE
      "${CMAKE_CURRENT_LIST_DIR}"
      "${CMAKE_CURRENT_LIST_DIR}/scene/editor/include"
    )
    target_compile_definitions(${DEMO_EDITOR_P4_TEST_TARGET} PRIVATE
      MGIF_EDITOR_TESTING=1
      MGIF_TEST_SOURCE_DIR="${CMAKE_CURRENT_LIST_DIR}"
    )
    target_link_libraries(${DEMO_EDITOR_P4_TEST_TARGET} PRIVATE scene_editor_core_legacy_test)
  endforeach()

  foreach(DEMO_EDITOR_P4_PROJECTION_TEST_TARGET IN ITEMS
      editor_history_structural_tests
      editor_history_property_tests
      editor_continuous_edit_tests)
    target_link_libraries(${DEMO_EDITOR_P4_PROJECTION_TEST_TARGET} PRIVATE glm tinygltf)
  endforeach()

  add_test(NAME scene_editor.p4.core_execute
    COMMAND editor_history_core_tests core)
  add_test(NAME scene_editor.p4.capacity_merge
    COMMAND editor_history_core_tests capacity-merge)
  add_test(NAME scene_editor.p4.branch_clear
    COMMAND editor_history_core_tests branch-clear)
  add_test(NAME scene_editor.p4.structural
    COMMAND editor_history_structural_tests)
  add_test(NAME scene_editor.p4.properties
    COMMAND editor_history_property_tests)
  add_test(NAME scene_editor.p4.continuous_lifecycle
    COMMAND editor_continuous_edit_tests)

  set_tests_properties(
    scene_editor.p4.core_execute
    scene_editor.p4.capacity_merge
    scene_editor.p4.branch_clear
    scene_editor.p4.structural
    scene_editor.p4.properties
    scene_editor.p4.continuous_lifecycle
    PROPERTIES LABELS "scene-editor-p4-history"
  )

  set(DEMO_SCENE_EDITOR_TEST_TARGETS
    scene_change_set_tests
    scene_change_capture_tests
    scene_runtime_mapping_tests
    renderer_scene_publication_tests
    scene_delta_fake_rhi_tests
    scene_editor_p0_support_tests
    scene_editor_identity_tests
    gltf_document_load_tests
    gltf_document_roundtrip_tests
    gltf_document_io_tests
    gltf_validator_tests
    gltf_accessor_payload_tests
    animation_playback_tests
    p2_projection_cpu_tests
    scene_editor_scene_commands_tests
    scene_editor_mutation_tests
    scene_editor_p3_regression_tests
  )
  list(APPEND DEMO_SCENE_EDITOR_TEST_TARGETS
    editor_history_core_tests
    editor_history_structural_tests
    editor_history_property_tests
    editor_continuous_edit_tests
    editor_transaction_smoke_tests
  )
  foreach(DEMO_SCENE_EDITOR_P5_CAPTURE_CONSUMER IN LISTS
      DEMO_SCENE_EDITOR_TEST_TARGETS)
    target_link_libraries(${DEMO_SCENE_EDITOR_P5_CAPTURE_CONSUMER} PRIVATE
      scene_change_capture_runtime)
  endforeach()

  add_executable(editor_gizmo_math_tests
    tests/editor/editor_gizmo_math_tests.cpp
    render/editor/TransformGizmoMath.cpp
  )
  target_include_directories(editor_gizmo_math_tests PRIVATE
    "${CMAKE_CURRENT_LIST_DIR}/render/editor/include"
  )
  target_link_libraries(editor_gizmo_math_tests PRIVATE glm)
  add_test(NAME scene_editor.gizmo_math COMMAND editor_gizmo_math_tests)

  add_executable(editor_grid_math_tests
    tests/editor/editor_grid_math_tests.cpp
    render/editor/EditorGridMath.cpp
  )
  target_include_directories(editor_grid_math_tests PRIVATE
    "${CMAKE_CURRENT_LIST_DIR}/render/editor/include"
  )
  target_link_libraries(editor_grid_math_tests PRIVATE glm)
  add_test(NAME scene_editor.grid_math COMMAND editor_grid_math_tests)

  list(APPEND DEMO_SCENE_EDITOR_TEST_TARGETS
    editor_gizmo_math_tests
    editor_grid_math_tests
  )
  set_tests_properties(
    scene_editor.gizmo_math
    scene_editor.grid_math
    PROPERTIES LABELS "scene-editor-p7-math"
  )

  add_executable(scene_compactor_tests
    tests/editor/scene_compactor_tests.cpp
  )
  target_compile_definitions(scene_compactor_tests PRIVATE
    MGIF_TEST_SOURCE_DIR="${CMAKE_CURRENT_LIST_DIR}"
  )
  target_link_libraries(scene_compactor_tests PRIVATE
    scene_compactor_runtime
    scene_change_contract
    tinygltf
  )
  add_test(NAME scene_editor.compactor COMMAND scene_compactor_tests)

  add_executable(editor_overlay_tests
    tests/editor/editor_overlay_tests.cpp
  )
  target_link_libraries(editor_overlay_tests PRIVATE editor_overlay_runtime)
  add_test(NAME scene_editor.overlay COMMAND editor_overlay_tests)

  list(APPEND DEMO_SCENE_EDITOR_TEST_TARGETS
    scene_compactor_tests
    editor_overlay_tests
  )
  set_tests_properties(scene_editor.compactor PROPERTIES
    LABELS "scene-editor-p9-compaction")

	add_executable(scene_merger_tests
		tests/editor/scene_merger_tests.cpp
	)
  target_compile_definitions(scene_merger_tests PRIVATE
    MGIF_TEST_SOURCE_DIR="${CMAKE_CURRENT_LIST_DIR}"
  )
  target_link_libraries(scene_merger_tests PRIVATE
    scene_merger_runtime
    scene_change_contract
    tinygltf
  )
  add_test(NAME scene_editor.merger COMMAND scene_merger_tests)
  list(APPEND DEMO_SCENE_EDITOR_TEST_TARGETS scene_merger_tests)
	set_tests_properties(scene_editor.merger PROPERTIES
		LABELS "scene-editor-p9-merge")

	add_executable(gltf_new_scene_tests
		tests/editor/gltf_new_scene_tests.cpp
	)
	target_link_libraries(gltf_new_scene_tests PRIVATE
		scene_merger_runtime
		scene_change_contract
		tinygltf
	)
	add_test(NAME scene_editor.new_scene COMMAND gltf_new_scene_tests)
	list(APPEND DEMO_SCENE_EDITOR_TEST_TARGETS gltf_new_scene_tests)
	set_tests_properties(scene_editor.new_scene PROPERTIES
		LABELS "scene-editor-p9-lifecycle")

  add_executable(editor_selection_contract_tests
    tests/editor/editor_selection_contract_tests.cpp
  )
  target_compile_definitions(editor_selection_contract_tests PRIVATE
    MGIF_TEST_SOURCE_DIR="${CMAKE_CURRENT_LIST_DIR}"
  )
  target_link_libraries(editor_selection_contract_tests PRIVATE
    scene_editor_core_legacy_test
    scene_change_contract
  )
  add_test(NAME scene_editor.selection_contract
    COMMAND editor_selection_contract_tests)

  add_executable(editor_picking_contract_tests
    tests/editor/editor_picking_contract_tests.cpp
  )
  target_compile_definitions(editor_picking_contract_tests PRIVATE
    MGIF_TEST_SOURCE_DIR="${CMAKE_CURRENT_LIST_DIR}"
  )
  target_link_libraries(editor_picking_contract_tests PRIVATE
    scene_editor_interaction_contract scene_editor_core
  )
  add_test(NAME scene_editor.picking_contract
    COMMAND editor_picking_contract_tests)

  list(APPEND DEMO_SCENE_EDITOR_TEST_TARGETS
    editor_selection_contract_tests
    editor_picking_contract_tests
  )
  set_tests_properties(
    scene_editor.selection_contract
    scene_editor.picking_contract
    PROPERTIES LABELS "scene-editor-interaction-contract"
  )

  if(NOT DEMO_EDITOR_CORE_ONLY)
    add_executable(editor_rhi_contract_tests tests/editor/editor_rhi_contract_tests.cpp)
    target_compile_definitions(editor_rhi_contract_tests PRIVATE
      MGIF_ENABLE_SCENE_TRANSACTIONS=1
      MGIF_TEST_SOURCE_DIR="${CMAKE_CURRENT_LIST_DIR}")
    target_include_directories(editor_rhi_contract_tests PRIVATE
      "${CMAKE_CURRENT_LIST_DIR}/scene/editor/include"
      "${CMAKE_CURRENT_LIST_DIR}"
    )
    target_link_libraries(editor_rhi_contract_tests PRIVATE
      renderer_scene_transaction
      editor_overlay_rhi_runtime
      imgui_demo
      glm)
    add_test(NAME scene_editor.rhi_contract COMMAND editor_rhi_contract_tests)
    list(APPEND DEMO_SCENE_EDITOR_TEST_TARGETS editor_rhi_contract_tests)
  endif()


  add_custom_target(scene_editor_tests DEPENDS ${DEMO_SCENE_EDITOR_TEST_TARGETS})
  add_custom_target(scene_editor_p0_scaffold DEPENDS scene_editor_tests)

  add_test(NAME scene_editor.acceptance_report_validator
    COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_LIST_DIR}/tests/editor/acceptance_report_validator_tests.py"
            -v
  )
  add_test(NAME scene_editor.p0_artifact_validator
    COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_LIST_DIR}/tests/editor/p0_artifact_validator_tests.py"
            -v
  )
  add_test(NAME scene_editor.dependency_gate_integration
    COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_LIST_DIR}/tests/editor/editor_dependency_gate_integration_tests.py"
            -v
  )
  add_test(NAME scene_editor.android_viewer_contract
    COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_LIST_DIR}/tests/editor/android_viewer_contract_tests.py"
            -v
  )
  add_test(NAME scene_editor.progress_ledger_protocol
    COMMAND "${Python3_EXECUTABLE}" -B
            "${CMAKE_CURRENT_LIST_DIR}/tests/editor/progress_ledger_validator_tests.py"
            -v
  )


  add_test(NAME scene_editor.local_progress_ledger_protocol
    COMMAND "${Python3_EXECUTABLE}" -B
            "${CMAKE_CURRENT_LIST_DIR}/tests/editor/local_progress_ledger_tests.py"
            -v
  )

endif()

# CMAKE_PROJECT_TOP_LEVEL_INCLUDES and toolchain files can schedule mutations
# before repository targets exist. Its deferred calls run first; this invariant
# then seals the final core state in core-only and full configurations.
function(mgif_finalize_editor_dependency_targets)
  set(DEMO_EXPECTED_SCENE_EDITOR_SOURCES
    "${CMAKE_SOURCE_DIR}/scene/editor/include/mgif/scene_editor/EditorClock.h"
    "${CMAKE_SOURCE_DIR}/scene/editor/include/mgif/scene_editor/EditorFaultInjection.h"
    "${CMAKE_SOURCE_DIR}/scene/editor/include/mgif/scene_editor/EditorSelection.h"
    "${CMAKE_SOURCE_DIR}/scene/editor/include/mgif/scene_editor/testing/EditorStateInspector.h"
    "${CMAKE_SOURCE_DIR}/scene/editor/include/mgif/scene_editor/commands/EditorCommand.h"
    "${CMAKE_SOURCE_DIR}/scene/editor/include/mgif/scene_editor/commands/EditorHistory.h"
    "${CMAKE_SOURCE_DIR}/scene/editor/include/mgif/scene_editor/commands/HistoryLifecycle.h"
    "${CMAKE_SOURCE_DIR}/scene/editor/include/mgif/scene_editor/commands/TransformCommands.h"
    "${CMAKE_SOURCE_DIR}/scene/editor/include/mgif/scene_editor/commands/HierarchyCommands.h"
    "${CMAKE_SOURCE_DIR}/scene/editor/include/mgif/scene_editor/commands/PropertyCommands.h"
    "${CMAKE_SOURCE_DIR}/scene/editor/include/mgif/scene_editor/commands/ContinuousEdit.h"
    "${CMAKE_SOURCE_DIR}/scene/editor/include/mgif/scene_editor/EditorSession.h"
    "${CMAKE_SOURCE_DIR}/scene/editor/include/mgif/scene_editor/SceneEditor.h"
    "${CMAKE_SOURCE_DIR}/scene/editor/SceneEditorCore.cpp"
    "${CMAKE_SOURCE_DIR}/scene/editor/EditorSelection.cpp"
    "${CMAKE_SOURCE_DIR}/scene/editor/commands/EditorCommand.cpp"
    "${CMAKE_SOURCE_DIR}/scene/editor/commands/EditorHistory.cpp"
    "${CMAKE_SOURCE_DIR}/scene/editor/commands/HistoryLifecycle.cpp"
    "${CMAKE_SOURCE_DIR}/scene/editor/commands/TransformCommands.cpp"
    "${CMAKE_SOURCE_DIR}/scene/editor/commands/HierarchyCommands.cpp"
    "${CMAKE_SOURCE_DIR}/scene/editor/commands/PropertyCommands.cpp"
    "${CMAKE_SOURCE_DIR}/scene/editor/commands/ContinuousEdit.cpp"
    "${CMAKE_SOURCE_DIR}/scene/editor/EditorSession.cpp"
    "${CMAKE_SOURCE_DIR}/scene/editor/SceneEditor.cpp"
  )
  get_target_property(DEMO_FINAL_SCENE_EDITOR_SOURCES scene_editor_core SOURCES)
  set(DEMO_FINAL_SCENE_EDITOR_ABSOLUTE_SOURCES)
  foreach(DEMO_FINAL_SCENE_EDITOR_SOURCE IN LISTS DEMO_FINAL_SCENE_EDITOR_SOURCES)
    if(IS_ABSOLUTE "${DEMO_FINAL_SCENE_EDITOR_SOURCE}")
      list(APPEND DEMO_FINAL_SCENE_EDITOR_ABSOLUTE_SOURCES "${DEMO_FINAL_SCENE_EDITOR_SOURCE}")
    else()
      list(APPEND DEMO_FINAL_SCENE_EDITOR_ABSOLUTE_SOURCES
        "${CMAKE_SOURCE_DIR}/${DEMO_FINAL_SCENE_EDITOR_SOURCE}")
    endif()
  endforeach()
  if(NOT "${DEMO_FINAL_SCENE_EDITOR_ABSOLUTE_SOURCES}" STREQUAL "${DEMO_EXPECTED_SCENE_EDITOR_SOURCES}")
    message(FATAL_ERROR "final scene_editor_core SOURCES differ from the locked production source set")
  endif()

  get_target_property(DEMO_FINAL_SCENE_EDITOR_LINKS scene_editor_core LINK_LIBRARIES)
  if(NOT "${DEMO_FINAL_SCENE_EDITOR_LINKS}" STREQUAL "scene_editor_document")
    message(FATAL_ERROR
      "final scene_editor_core must link only the CPU document implementation; LINK_LIBRARIES=${DEMO_FINAL_SCENE_EDITOR_LINKS}")
  endif()
  get_target_property(DEMO_FINAL_SCENE_EDITOR_INTERFACE_LINKS scene_editor_core INTERFACE_LINK_LIBRARIES)
  if(NOT "${DEMO_FINAL_SCENE_EDITOR_INTERFACE_LINKS}" STREQUAL "$<LINK_ONLY:scene_editor_document>")
    message(FATAL_ERROR
      "final scene_editor_core must not re-export dependencies; INTERFACE_LINK_LIBRARIES=${DEMO_FINAL_SCENE_EDITOR_INTERFACE_LINKS}")
  endif()

  get_target_property(reader_sources mgif_gltf_source SOURCES)
  get_target_property(reader_links mgif_gltf_source LINK_LIBRARIES)
  get_target_property(reader_interface mgif_gltf_source INTERFACE_LINK_LIBRARIES)
  set(expected_reader_sources
    loader/TinyGltfImplementation.cpp
    loader/GltfIoPaths.h
    loader/GltfSourceReader.cpp
    scene/editor/include/mgif/scene_editor/GltfSource.h
    scene/editor/GltfValidator.cpp)
  if(NOT "${reader_sources}" STREQUAL "${expected_reader_sources}" OR
     NOT "${reader_links}" STREQUAL "tinygltf" OR
     NOT "${reader_interface}" STREQUAL "$<LINK_ONLY:tinygltf>")
    message(FATAL_ERROR "glTF source reader must keep its bounded parser and pinned TinyGLTF dependency")
  endif()

  set(DEMO_EXPECTED_SCENE_EDITOR_DOCUMENT_SOURCES
    "${CMAKE_SOURCE_DIR}/scene/editor/include/mgif/scene_editor/EditorLimits.h"
    "${CMAKE_SOURCE_DIR}/scene/editor/include/mgif/scene_editor/EditorObjectId.h"
    "${CMAKE_SOURCE_DIR}/scene/editor/include/mgif/scene_editor/EditorHistoryPolicy.h"
    "${CMAKE_SOURCE_DIR}/scene/editor/include/mgif/scene_editor/GltfDocument.h"
    "${CMAKE_SOURCE_DIR}/scene/editor/include/mgif/scene_editor/StructuralDelta.h"
    "${CMAKE_SOURCE_DIR}/scene/editor/include/mgif/scene_editor/SceneCommands.h"
    "${CMAKE_SOURCE_DIR}/scene/editor/include/mgif/scene_editor/GltfDocumentIO.h"
    "${CMAKE_SOURCE_DIR}/scene/editor/include/mgif/scene_editor/GltfSemanticCompare.h"
    "${CMAKE_SOURCE_DIR}/scene/editor/include/mgif/scene_editor/GltfValidator.h"
    "${CMAKE_SOURCE_DIR}/scene/editor/GltfDocument.cpp"
    "${CMAKE_SOURCE_DIR}/scene/editor/StructuralDelta.cpp"
    "${CMAKE_SOURCE_DIR}/scene/editor/SceneCommands.cpp"
    "${CMAKE_SOURCE_DIR}/scene/editor/GltfDocumentIO.cpp"
    "${CMAKE_SOURCE_DIR}/scene/editor/GltfSemanticCompare.cpp"
  )
  get_target_property(DEMO_FINAL_SCENE_EDITOR_DOCUMENT_SOURCES scene_editor_document SOURCES)
  set(DEMO_FINAL_SCENE_EDITOR_DOCUMENT_ABSOLUTE_SOURCES)
  foreach(DEMO_FINAL_SCENE_EDITOR_DOCUMENT_SOURCE IN LISTS DEMO_FINAL_SCENE_EDITOR_DOCUMENT_SOURCES)
    if(IS_ABSOLUTE "${DEMO_FINAL_SCENE_EDITOR_DOCUMENT_SOURCE}")
      list(APPEND DEMO_FINAL_SCENE_EDITOR_DOCUMENT_ABSOLUTE_SOURCES
        "${DEMO_FINAL_SCENE_EDITOR_DOCUMENT_SOURCE}")
    else()
      list(APPEND DEMO_FINAL_SCENE_EDITOR_DOCUMENT_ABSOLUTE_SOURCES
        "${CMAKE_SOURCE_DIR}/${DEMO_FINAL_SCENE_EDITOR_DOCUMENT_SOURCE}")
    endif()
  endforeach()
  if(NOT "${DEMO_FINAL_SCENE_EDITOR_DOCUMENT_ABSOLUTE_SOURCES}" STREQUAL
         "${DEMO_EXPECTED_SCENE_EDITOR_DOCUMENT_SOURCES}")
    message(FATAL_ERROR "final scene_editor_document SOURCES differ from the locked production source set")
  endif()
  get_target_property(DEMO_FINAL_SCENE_EDITOR_DOCUMENT_LINKS scene_editor_document LINK_LIBRARIES)
  if(NOT "${DEMO_FINAL_SCENE_EDITOR_DOCUMENT_LINKS}" STREQUAL "tinygltf;mgif_gltf_source")
    message(FATAL_ERROR
      "final scene_editor_document must link only pinned TinyGLTF and the source reader; LINK_LIBRARIES=${DEMO_FINAL_SCENE_EDITOR_DOCUMENT_LINKS}")
  endif()
  get_target_property(DEMO_FINAL_SCENE_EDITOR_DOCUMENT_INTERFACE_LINKS
    scene_editor_document INTERFACE_LINK_LIBRARIES)
  if(NOT "${DEMO_FINAL_SCENE_EDITOR_DOCUMENT_INTERFACE_LINKS}" STREQUAL "$<LINK_ONLY:tinygltf>;$<LINK_ONLY:mgif_gltf_source>")
    message(FATAL_ERROR
      "final scene_editor_document must not re-export dependencies; INTERFACE_LINK_LIBRARIES=${DEMO_FINAL_SCENE_EDITOR_DOCUMENT_INTERFACE_LINKS}")
  endif()

  get_target_property(DEMO_FINAL_SCENE_EDITOR_DOCUMENT_DEFINITIONS
    scene_editor_document COMPILE_DEFINITIONS)
  get_target_property(DEMO_FINAL_SCENE_EDITOR_DOCUMENT_INTERFACE_DEFINITIONS
    scene_editor_document INTERFACE_COMPILE_DEFINITIONS)
  if(DEMO_FINAL_SCENE_EDITOR_DOCUMENT_INTERFACE_DEFINITIONS)
    message(FATAL_ERROR
      "scene_editor_document must not expose MGIF_EDITOR_TESTING on its interface")
  endif()
  get_target_property(DEMO_FINAL_SCENE_EDITOR_CORE_DEFINITIONS
    scene_editor_core COMPILE_DEFINITIONS)
  get_target_property(DEMO_FINAL_SCENE_EDITOR_CORE_INTERFACE_DEFINITIONS
    scene_editor_core INTERFACE_COMPILE_DEFINITIONS)
  if(DEMO_FINAL_SCENE_EDITOR_CORE_DEFINITIONS OR
     DEMO_FINAL_SCENE_EDITOR_CORE_INTERFACE_DEFINITIONS)
    message(FATAL_ERROR
      "scene_editor_core must not carry testing compile definitions")
  endif()
  set(DEMO_EDITOR_P4_TEST_TARGETS
    editor_history_core_tests
    editor_history_structural_tests
    editor_history_property_tests
    editor_continuous_edit_tests
  )
  if(BUILD_TESTING)
    if(NOT "${DEMO_FINAL_SCENE_EDITOR_DOCUMENT_DEFINITIONS}" STREQUAL
       "MGIF_EDITOR_TESTING=1")
      message(FATAL_ERROR
        "scene_editor_document must privately carry exactly MGIF_EDITOR_TESTING=1 in testing builds")
    endif()
    foreach(DEMO_EDITOR_P4_TEST_TARGET IN LISTS DEMO_EDITOR_P4_TEST_TARGETS)
      if(NOT TARGET ${DEMO_EDITOR_P4_TEST_TARGET})
        message(FATAL_ERROR "missing P4 test target ${DEMO_EDITOR_P4_TEST_TARGET}")
      endif()
      get_target_property(DEMO_EDITOR_P4_TEST_DEFINITIONS
        ${DEMO_EDITOR_P4_TEST_TARGET} COMPILE_DEFINITIONS)
      get_target_property(DEMO_EDITOR_P4_TEST_INTERFACE_DEFINITIONS
        ${DEMO_EDITOR_P4_TEST_TARGET} INTERFACE_COMPILE_DEFINITIONS)
      if(NOT "MGIF_EDITOR_TESTING=1" IN_LIST DEMO_EDITOR_P4_TEST_DEFINITIONS OR
         DEMO_EDITOR_P4_TEST_INTERFACE_DEFINITIONS)
        message(FATAL_ERROR
          "${DEMO_EDITOR_P4_TEST_TARGET} must carry MGIF_EDITOR_TESTING=1 privately")
      endif()
    endforeach()
  elseif(DEMO_FINAL_SCENE_EDITOR_DOCUMENT_DEFINITIONS)
    message(FATAL_ERROR
      "MGIF_EDITOR_TESTING must be absent when BUILD_TESTING is OFF")
  endif()

  if(TARGET imgui_demo)
    set(DEMO_EXPECTED_IMGUI_SOURCES
      "${imgui_SOURCE_DIR}/imgui.cpp"
      "${imgui_SOURCE_DIR}/imgui.h"
      "${imgui_SOURCE_DIR}/imgui_demo.cpp"
      "${imgui_SOURCE_DIR}/imgui_draw.cpp"
      "${imgui_SOURCE_DIR}/imgui_tables.cpp"
      "${imgui_SOURCE_DIR}/imgui_widgets.cpp"
    )
    if(ANDROID)
      list(APPEND DEMO_EXPECTED_IMGUI_SOURCES
        "${imgui_SOURCE_DIR}/backends/imgui_impl_android.cpp"
        "${imgui_SOURCE_DIR}/backends/imgui_impl_android.h"
      )
      set(DEMO_EXPECTED_IMGUI_LINKS android)
    else()
      # The platform layer moved from GLFW to SDL3 (see app/GlfwSdl3Compat.h),
      # so the canonical non-Android source set is the SDL3 backend.
      list(APPEND DEMO_EXPECTED_IMGUI_SOURCES
        "${imgui_SOURCE_DIR}/backends/imgui_impl_sdl3.cpp"
        "${imgui_SOURCE_DIR}/backends/imgui_impl_sdl3.h"
      )
      set(DEMO_EXPECTED_IMGUI_LINKS SDL3::SDL3)
    endif()
    get_target_property(DEMO_FINAL_IMGUI_SOURCES imgui_demo SOURCES)
    if(NOT "${DEMO_FINAL_IMGUI_SOURCES}" STREQUAL "${DEMO_EXPECTED_IMGUI_SOURCES}")
      message(FATAL_ERROR "final imgui_demo SOURCES differ from the canonical platform source set")
    endif()
    get_target_property(DEMO_FINAL_IMGUI_LINKS imgui_demo LINK_LIBRARIES)
    if(NOT "${DEMO_FINAL_IMGUI_LINKS}" STREQUAL "${DEMO_EXPECTED_IMGUI_LINKS}")
      message(FATAL_ERROR "final imgui_demo dependency set differs from the canonical platform target")
    endif()
  endif()

  if(TARGET scene_editor_dependency_preflight AND
     NOT DEMO_SKIP_EDITOR_DEPENDENCY_PREFLIGHT)
    set(DEMO_EDITOR_FENCED_TARGETS)
    mgif_collect_editor_compile_targets("${CMAKE_SOURCE_DIR}" DEMO_EDITOR_FENCED_TARGETS)
    list(REMOVE_DUPLICATES DEMO_EDITOR_FENCED_TARGETS)
    list(SORT DEMO_EDITOR_FENCED_TARGETS COMPARE STRING CASE INSENSITIVE)
    foreach(DEMO_EDITOR_FENCED_TARGET IN LISTS DEMO_EDITOR_FENCED_TARGETS)
      add_dependencies(${DEMO_EDITOR_FENCED_TARGET} scene_editor_dependency_preflight)
      get_target_property(DEMO_EDITOR_FENCED_DEFINITIONS
        ${DEMO_EDITOR_FENCED_TARGET} COMPILE_DEFINITIONS)
      if("MGIF_EDITOR_TESTING=1" IN_LIST DEMO_EDITOR_FENCED_DEFINITIONS AND
         NOT DEMO_EDITOR_FENCED_TARGET STREQUAL "scene_editor_document" AND
         NOT DEMO_EDITOR_FENCED_TARGET IN_LIST DEMO_EDITOR_P4_TEST_TARGETS)
        message(FATAL_ERROR
          "MGIF_EDITOR_TESTING escaped its five private target owners: ${DEMO_EDITOR_FENCED_TARGET}")
      endif()
    endforeach()
    set(DEMO_EDITOR_FENCED_TARGETS "${DEMO_EDITOR_FENCED_TARGETS}"
      CACHE INTERNAL "Final compile-target census protected by the editor preflight" FORCE)
    if(TARGET scene_editor_p0_scaffold)
      add_dependencies(scene_editor_p0_scaffold ${DEMO_EDITOR_FENCED_TARGETS})
    endif()
  endif()
endfunction()
function(mgif_collect_editor_compile_targets DEMO_EDITOR_DIRECTORY DEMO_EDITOR_OUTPUT)
  get_property(DEMO_EDITOR_LOCAL_TARGETS
    DIRECTORY "${DEMO_EDITOR_DIRECTORY}" PROPERTY BUILDSYSTEM_TARGETS)
  set(DEMO_EDITOR_RESULT)
  foreach(DEMO_EDITOR_TARGET IN LISTS DEMO_EDITOR_LOCAL_TARGETS)
    get_target_property(DEMO_EDITOR_IMPORTED ${DEMO_EDITOR_TARGET} IMPORTED)
    get_target_property(DEMO_EDITOR_TYPE ${DEMO_EDITOR_TARGET} TYPE)
    if(NOT DEMO_EDITOR_IMPORTED
       AND DEMO_EDITOR_TYPE MATCHES
         "^(EXECUTABLE|STATIC_LIBRARY|SHARED_LIBRARY|MODULE_LIBRARY|OBJECT_LIBRARY)$")
      list(APPEND DEMO_EDITOR_RESULT ${DEMO_EDITOR_TARGET})
    endif()
  endforeach()
  get_property(DEMO_EDITOR_SUBDIRECTORIES
    DIRECTORY "${DEMO_EDITOR_DIRECTORY}" PROPERTY SUBDIRECTORIES)
  foreach(DEMO_EDITOR_SUBDIRECTORY IN LISTS DEMO_EDITOR_SUBDIRECTORIES)
    mgif_collect_editor_compile_targets(
      "${DEMO_EDITOR_SUBDIRECTORY}" DEMO_EDITOR_CHILD_TARGETS)
    list(APPEND DEMO_EDITOR_RESULT ${DEMO_EDITOR_CHILD_TARGETS})
  endforeach()
  set(${DEMO_EDITOR_OUTPUT} "${DEMO_EDITOR_RESULT}" PARENT_SCOPE)
endfunction()

function(mgif_editor_dependency_tail_drain)
  get_property(DEMO_EDITOR_DRAIN_COUNT GLOBAL PROPERTY MGIF_EDITOR_DRAIN_COUNT)
  if(NOT DEMO_EDITOR_DRAIN_COUNT)
    set(DEMO_EDITOR_DRAIN_COUNT 0)
  endif()
  math(EXPR DEMO_EDITOR_DRAIN_COUNT "${DEMO_EDITOR_DRAIN_COUNT} + 1")
  if(DEMO_EDITOR_DRAIN_COUNT GREATER 64)
    message(FATAL_ERROR "production editor deferred-call tail did not stabilize")
  endif()
  set_property(GLOBAL PROPERTY MGIF_EDITOR_DRAIN_COUNT ${DEMO_EDITOR_DRAIN_COUNT})
  cmake_language(DEFER DIRECTORY "${CMAKE_SOURCE_DIR}"
    GET_CALL_IDS DEMO_EDITOR_PENDING_CALLS)
  if(DEMO_EDITOR_PENDING_CALLS)
    cmake_language(DEFER DIRECTORY "${CMAKE_SOURCE_DIR}"
      CALL mgif_editor_dependency_tail_drain)
    return()
  endif()
  mgif_finalize_editor_dependency_targets()
  mgif_finalize_p6_selection_targets()
endfunction()

if(BUILD_TESTING AND NOT ANDROID)
  add_executable(scene_selection_tests tests/editor/scene_selection_tests.cpp app/editor/SceneSelection.cpp)
  target_include_directories(scene_selection_tests PRIVATE "${CMAKE_CURRENT_LIST_DIR}" "${CMAKE_CURRENT_LIST_DIR}/scene/editor/include")
  target_compile_definitions(scene_selection_tests PRIVATE MGIF_TEST_SOURCE_DIR="${CMAKE_CURRENT_LIST_DIR}")
  target_link_libraries(scene_selection_tests PRIVATE scene_editor_core scene_change_contract)
  add_test(NAME scene_editor.scene_selection COMMAND scene_selection_tests)
  add_executable(material_clipboard_codec_tests tests/editor/material_clipboard_codec_tests.cpp app/editor/MaterialClipboardCodec.cpp)
  target_include_directories(material_clipboard_codec_tests PRIVATE "${CMAKE_CURRENT_LIST_DIR}" "${CMAKE_CURRENT_LIST_DIR}/scene/editor/include")
  target_compile_definitions(material_clipboard_codec_tests PRIVATE MGIF_TEST_SOURCE_DIR="${CMAKE_CURRENT_LIST_DIR}")
  target_link_libraries(material_clipboard_codec_tests PRIVATE scene_editor_core scene_change_contract)
  add_test(NAME scene_editor.material_clipboard_codec COMMAND material_clipboard_codec_tests)
  add_executable(editor_viewport_metrics_tests tests/editor/editor_viewport_metrics_tests.cpp)
  target_include_directories(editor_viewport_metrics_tests PRIVATE "${CMAKE_CURRENT_LIST_DIR}")
  add_test(NAME scene_editor.viewport_metrics COMMAND editor_viewport_metrics_tests)
  add_executable(scene_render_occurrence_mapping_tests tests/editor/scene_render_occurrence_mapping_tests.cpp scene/editor/SceneRenderOccurrenceMapping.cpp)
  target_include_directories(scene_render_occurrence_mapping_tests PRIVATE "${CMAKE_CURRENT_LIST_DIR}" "${CMAKE_CURRENT_LIST_DIR}/scene/editor/include")
  target_compile_definitions(scene_render_occurrence_mapping_tests PRIVATE MGIF_EDITOR_PICKING_TESTING=1)
  add_test(NAME scene_editor.render_occurrence_mapping COMMAND scene_render_occurrence_mapping_tests)
  add_executable(editor_picking_rhi_tests tests/editor/editor_picking_rhi_tests.cpp scene/editor/SceneRenderOccurrenceMapping.cpp render/editor/ScenePicking.cpp render/passes/EditorPickingPass.cpp)
  target_include_directories(editor_picking_rhi_tests PRIVATE "${CMAKE_CURRENT_LIST_DIR}" "${CMAKE_CURRENT_LIST_DIR}/scene/editor/include")
  target_compile_definitions(editor_picking_rhi_tests PRIVATE MGIF_EDITOR_PICKING_TESTING=1 MGIF_TEST_SOURCE_DIR="${CMAKE_CURRENT_LIST_DIR}")
  add_test(NAME scene_editor.picking_rhi COMMAND editor_picking_rhi_tests)
  add_dependencies(scene_editor_tests scene_selection_tests material_clipboard_codec_tests editor_viewport_metrics_tests scene_render_occurrence_mapping_tests editor_picking_rhi_tests)
endif()
function(mgif_finalize_p6_selection_targets)
  set(DEMO_P6_EARLY_LEGACY_TESTS scene_change_capture_tests scene_editor_scene_commands_tests scene_editor_mutation_tests editor_history_core_tests editor_history_structural_tests editor_history_property_tests editor_continuous_edit_tests editor_selection_contract_tests)
  if(BUILD_TESTING AND NOT ANDROID)
    if(NOT TARGET scene_editor_core_legacy_test)
      message(FATAL_ERROR "missing legacy selection core")
    endif()
    get_target_property(DEMO_P6_EARLY_PROD_SOURCES scene_editor_core SOURCES)
    get_target_property(DEMO_P6_EARLY_LEGACY_SOURCES scene_editor_core_legacy_test SOURCES)
    get_target_property(DEMO_P6_EARLY_LEGACY_LINKS scene_editor_core_legacy_test LINK_LIBRARIES)
    get_target_property(DEMO_P6_EARLY_LEGACY_INTERFACE_LINKS scene_editor_core_legacy_test INTERFACE_LINK_LIBRARIES)
    get_target_property(DEMO_P6_EARLY_LEGACY_DEFS scene_editor_core_legacy_test COMPILE_DEFINITIONS)
    get_target_property(DEMO_P6_EARLY_LEGACY_INTERFACE_DEFS scene_editor_core_legacy_test INTERFACE_COMPILE_DEFINITIONS)
    if(NOT "${DEMO_P6_EARLY_PROD_SOURCES}" STREQUAL "${DEMO_P6_EARLY_LEGACY_SOURCES}" OR NOT "${DEMO_P6_EARLY_LEGACY_LINKS}" STREQUAL "scene_editor_document" OR NOT "${DEMO_P6_EARLY_LEGACY_INTERFACE_LINKS}" STREQUAL "$<LINK_ONLY:scene_editor_document>" OR NOT "${DEMO_P6_EARLY_LEGACY_DEFS}" STREQUAL "MGIF_LEGACY_SELECTION_TESTING=1" OR NOT "${DEMO_P6_EARLY_LEGACY_INTERFACE_DEFS}" STREQUAL "MGIF_LEGACY_SELECTION_TESTING=1")
      message(FATAL_ERROR "legacy selection core ABI/link closure differs")
    endif()
    foreach(DEMO_P6_EARLY_TEST IN LISTS DEMO_P6_EARLY_LEGACY_TESTS)
      get_target_property(DEMO_P6_EARLY_TEST_LINKS ${DEMO_P6_EARLY_TEST} LINK_LIBRARIES)
      if(NOT "scene_editor_core_legacy_test" IN_LIST DEMO_P6_EARLY_TEST_LINKS OR "scene_editor_core" IN_LIST DEMO_P6_EARLY_TEST_LINKS)
        message(FATAL_ERROR "${DEMO_P6_EARLY_TEST} has a mixed selection ABI")
      endif()
    endforeach()
    mgif_collect_editor_compile_targets("${CMAKE_SOURCE_DIR}" DEMO_P6_EARLY_ALL_COMPILE_TARGETS)
    foreach(DEMO_P6_EARLY_COMPILE_TARGET IN LISTS DEMO_P6_EARLY_ALL_COMPILE_TARGETS)
      get_target_property(DEMO_P6_EARLY_COMPILE_LINKS ${DEMO_P6_EARLY_COMPILE_TARGET} LINK_LIBRARIES)
      if("scene_editor_core_legacy_test" IN_LIST DEMO_P6_EARLY_COMPILE_LINKS AND NOT DEMO_P6_EARLY_COMPILE_TARGET IN_LIST DEMO_P6_EARLY_LEGACY_TESTS)
        message(FATAL_ERROR "legacy selection ABI escaped to ${DEMO_P6_EARLY_COMPILE_TARGET}")
      endif()
    endforeach()
  elseif(TARGET scene_editor_core_legacy_test)
    message(FATAL_ERROR "legacy selection core escaped desktop test builds")
  endif()
endfunction()
if(DEMO_EDITOR_CORE_ONLY)
  cmake_language(DEFER CALL mgif_editor_dependency_tail_drain)
  return()
endif()
option(USE_SLANG "Use Slang shaders instead of GLSL" ON)
# GLSL remains a compatibility-only, non-authoritative shader path.
option(VK_SEMAPHORE_DEBUG "Enable semaphore debugging logs" OFF)
if(WIN32)
  option(DEMO_ENABLE_D3D12 "Build the Direct3D 12 RHI foundation on Windows" ON)
else()
  option(DEMO_ENABLE_D3D12 "Build the Direct3D 12 RHI foundation on Windows" OFF)
endif()
if(DEMO_ENABLE_D3D12 AND NOT WIN32)
  message(FATAL_ERROR "DEMO_ENABLE_D3D12 is supported only on Windows")
endif()
if(MSVC)
    add_compile_options(/utf-8)
    # Debug objects of the large render translation units exceed the default
    # 65k section limit (C1128); /bigobj raises it without changing codegen.
    add_compile_options(/bigobj)
endif()

set(REPO_ROOT "${CMAKE_CURRENT_LIST_DIR}")

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_LIST_DIR}/cmake")
include(CompilerSlangShader)
include(CompilerGlslShader)
include(DownloadPackage)
set(DEMO_VULKAN_HEADER_DIR "" CACHE PATH "Optional Vulkan header directory to use before the platform SDK headers")
if(DEMO_ENABLE_VULKAN)
  find_package(Vulkan REQUIRED)
endif()
if(DEMO_ENABLE_VULKAN AND DEMO_VULKAN_HEADER_DIR)
  include_directories(BEFORE "${DEMO_VULKAN_HEADER_DIR}")
endif()
if(ANDROID)
  add_compile_definitions(VK_USE_PLATFORM_ANDROID_KHR)
  set(CMAKE_SHARED_LINKER_FLAGS "${CMAKE_SHARED_LINKER_FLAGS} -u ANativeActivity_onCreate")
  add_compile_definitions(NDEBUG)
endif()
if(USE_SLANG)
  set(Slang_VERSION "2026.3.1")
  file(GLOB DEMO_STALE_SLANG_DIRS "${CMAKE_BINARY_DIR}/_deps/Slang-*")
  foreach(DEMO_STALE_SLANG_DIR IN LISTS DEMO_STALE_SLANG_DIRS)
    if(IS_DIRECTORY "${DEMO_STALE_SLANG_DIR}"
       AND NOT EXISTS "${DEMO_STALE_SLANG_DIR}/bin"
       AND NOT EXISTS "${DEMO_STALE_SLANG_DIR}/include")
      file(REMOVE_RECURSE "${DEMO_STALE_SLANG_DIR}")
    endif()
  endforeach()
  find_package(Slang REQUIRED)
endif()
if(NOT ANDROID)
  FetchContent_Declare(
    SDL
    GIT_REPOSITORY https://github.com/libsdl-org/SDL.git
    GIT_TAG release-3.4.14
  )
  set(SDL_SHARED OFF CACHE BOOL "" FORCE)
  set(SDL_STATIC ON CACHE BOOL "" FORCE)
  set(SDL_TEST_LIBRARY OFF CACHE BOOL "" FORCE)
  set(SDL_TESTS OFF CACHE BOOL "" FORCE)
  set(SDL_EXAMPLES OFF CACHE BOOL "" FORCE)
  set(SDL_INSTALL OFF CACHE BOOL "" FORCE)
  FetchContent_MakeAvailable(SDL)
endif()
# volk is linked unconditionally by demo_core, so it needs Vulkan headers even
# in Metal-only builds (iOS has no local Vulkan SDK for FindVulkan to use).
if(NOT DEMO_ENABLE_VULKAN)
  FetchContent_Declare(
    VulkanHeaders
    GIT_REPOSITORY https://github.com/KhronosGroup/Vulkan-Headers.git
    GIT_TAG v1.4.368
  )
  FetchContent_MakeAvailable(VulkanHeaders)
  set(VULKAN_HEADERS_INSTALL_DIR "${vulkanheaders_SOURCE_DIR}" CACHE PATH
    "Vulkan headers for volk in Metal-only builds" FORCE)
endif()
FetchContent_Declare(volk GIT_REPOSITORY https://github.com/zeux/volk.git GIT_TAG master)
FetchContent_MakeAvailable(volk)
FetchContent_Declare(
  meshoptimizer
  GIT_REPOSITORY https://github.com/zeux/meshoptimizer.git
  GIT_TAG v0.23
)
FetchContent_MakeAvailable(meshoptimizer)

# Tracy profiler. On by default so a plain build can be profiled without a second build tree; the
# client only costs a socket listener until a GUI connects, and the instrumentation is what the
# frame timeline needs. Set -DDEMO_ENABLE_TRACY=OFF to build without it.
option(DEMO_ENABLE_TRACY "Build with the Tracy frame profiler client" ON)
if(DEMO_ENABLE_TRACY)
  # Tracy gates its own implementation on this variable and defaults it to OFF, which would build a
  # client library without any of the code the instrumented translation units reference. Set it
  # before the dependency is configured, alongside the compile definition for our own targets.
  set(TRACY_ENABLE ON CACHE BOOL "Enable the Tracy client implementation" FORCE)
  FetchContent_Declare(
    tracy
    GIT_REPOSITORY https://github.com/wolfpld/tracy.git
    GIT_TAG v0.14.1
    GIT_SHALLOW TRUE
    GIT_PROGRESS TRUE
  )
  FetchContent_MakeAvailable(tracy)
endif()

if(DEMO_ENABLE_VULKAN)
  FetchContent_Declare(
    VulkanMemoryAllocator
    GIT_REPOSITORY https://github.com/GPUOpen-LibrariesAndSDKs/VulkanMemoryAllocator.git
    GIT_TAG master
  )
  FetchContent_MakeAvailable(VulkanMemoryAllocator)
endif()

FetchContent_Declare(
  imgui
  GIT_REPOSITORY https://github.com/ocornut/imgui.git
  GIT_TAG fd13a1e8923a0a7077b404fc36fd063b25a0c0b5
)
FetchContent_MakeAvailable(imgui)
add_library(imgui_demo STATIC
  ${imgui_SOURCE_DIR}/imgui.cpp
  ${imgui_SOURCE_DIR}/imgui.h
  ${imgui_SOURCE_DIR}/imgui_demo.cpp
  ${imgui_SOURCE_DIR}/imgui_draw.cpp
  ${imgui_SOURCE_DIR}/imgui_tables.cpp
  ${imgui_SOURCE_DIR}/imgui_widgets.cpp
)
if(ANDROID)
  target_sources(imgui_demo PRIVATE
    ${imgui_SOURCE_DIR}/backends/imgui_impl_android.cpp
    ${imgui_SOURCE_DIR}/backends/imgui_impl_android.h
  )
else()
  target_sources(imgui_demo PRIVATE
    ${imgui_SOURCE_DIR}/backends/imgui_impl_sdl3.cpp
    ${imgui_SOURCE_DIR}/backends/imgui_impl_sdl3.h
  )
endif()
if(NOT Python3_Interpreter_FOUND)
  find_package(Python3 REQUIRED COMPONENTS Interpreter)
endif()
target_include_directories(imgui_demo PUBLIC
  ${imgui_SOURCE_DIR}
  ${imgui_SOURCE_DIR}/backends
)
if(ANDROID)
  target_link_libraries(imgui_demo PUBLIC android)
else()
  target_link_libraries(imgui_demo PUBLIC SDL3::SDL3)
endif()
set(STB_IMAGE_URL "https://raw.githubusercontent.com/nothings/stb/master/stb_image.h")
set(STB_IMAGE_PATH "${CMAKE_CURRENT_BINARY_DIR}/stb_image.h")
if(NOT EXISTS "${STB_IMAGE_PATH}")
  set(STB_IMAGE_CACHED_PATH "${CMAKE_CURRENT_LIST_DIR}/out/build/x64-Debug/stb_image.h")
  if(EXISTS "${STB_IMAGE_CACHED_PATH}")
    message(STATUS "Copying cached stb_image.h for Demo...")
    file(COPY_FILE "${STB_IMAGE_CACHED_PATH}" "${STB_IMAGE_PATH}")
  else()
    message(STATUS "Downloading stb_image.h for Demo...")
    file(DOWNLOAD "${STB_IMAGE_URL}" "${STB_IMAGE_PATH}")
  endif()
endif()
# stb_image_write backs the --dump-frame PNG export used for rendering baselines.
# tinygltf vendors a copy, so this reuses the dependency fetch instead of adding another one.
set(STB_IMAGE_WRITE_PATH "${CMAKE_CURRENT_BINARY_DIR}/stb_image_write.h")
if(NOT EXISTS "${STB_IMAGE_WRITE_PATH}")
  set(STB_IMAGE_WRITE_CACHED_PATH "${tinygltf_SOURCE_DIR}/stb_image_write.h")
  if(NOT EXISTS "${STB_IMAGE_WRITE_CACHED_PATH}")
    set(STB_IMAGE_WRITE_CACHED_PATH "${CMAKE_CURRENT_BINARY_DIR}/_deps/tinygltf-src/stb_image_write.h")
  endif()
  if(EXISTS "${STB_IMAGE_WRITE_CACHED_PATH}")
    message(STATUS "Copying vendored stb_image_write.h for Demo...")
    file(COPY_FILE "${STB_IMAGE_WRITE_CACHED_PATH}" "${STB_IMAGE_WRITE_PATH}")
  else()
    message(DOWNLOAD "Fetching stb_image_write.h for Demo...")
    file(DOWNLOAD "https://raw.githubusercontent.com/nothings/stb/master/stb_image_write.h"
         "${STB_IMAGE_WRITE_PATH}")
  endif()
endif()
if(UNIX AND NOT APPLE AND NOT ANDROID)
  find_package(X11 REQUIRED)
  find_package(Threads REQUIRED)
endif()
file(GLOB SHADER_SLANG_FILES CONFIGURE_DEPENDS
  "${CMAKE_CURRENT_LIST_DIR}/shaders/*.slang")
# The hardware-RT DDGI variant uses inline RayQuery and is compiled via
# Slang->HLSL->DXC->MSC (tools/rt_demo/ddgi_compile.c), not Slang->Metal.
list(REMOVE_ITEM SHADER_SLANG_FILES
  "${CMAKE_CURRENT_LIST_DIR}/shaders/ddgi_flax_trace_rays_rt.slang"
  "${CMAKE_CURRENT_LIST_DIR}/shaders/rtgi_trace.slang"
  "${CMAKE_CURRENT_LIST_DIR}/shaders/rt_reflection_trace.slang"
  "${CMAKE_CURRENT_LIST_DIR}/shaders/rt_direct_light.slang"
  "${CMAKE_CURRENT_LIST_DIR}/shaders/rtao_trace.slang"
  "${CMAKE_CURRENT_LIST_DIR}/shaders/rt_hit_shading.slang"
  "${CMAKE_CURRENT_LIST_DIR}/shaders/rt_common.slang"
  # Header-only transport law module (feature 001-hybrid-rt-gi, T020): pure functions, no entry point,
  # included by the RT kernels. Same treatment as rt_common.slang.
  "${CMAKE_CURRENT_LIST_DIR}/shaders/rt_transport.slang"
  # Header-only path-continuation lobe decision (feature 002, FR-009): shared by
  # rtgi_trace / rt_reflection_trace / intro_indirect_pt.
  "${CMAKE_CURRENT_LIST_DIR}/shaders/rt_path_continuation.slang"
  # Header-only shared modules for the IntroSample-style pipeline (feature 002, T007/T009/T010/T013/T025).
  "${CMAKE_CURRENT_LIST_DIR}/shaders/intro/intro_common.slang"
  "${CMAKE_CURRENT_LIST_DIR}/shaders/intro/intro_sharc_common.slang"
  "${CMAKE_CURRENT_LIST_DIR}/shaders/intro/intro_material_simplified.slang"
  "${CMAKE_CURRENT_LIST_DIR}/shaders/intro/intro_hit_lighting.slang"
  "${CMAKE_CURRENT_LIST_DIR}/shaders/intro/intro_deferred_combine.slang"
  "${CMAKE_CURRENT_LIST_DIR}/shaders/intro/intro_reference.slang")
file(GLOB SHADER_GLSL_FILES CONFIGURE_DEPENDS
  "${CMAKE_CURRENT_LIST_DIR}/shaders/*.glsl")
file(GLOB SHADER_H_FILES     "${CMAKE_CURRENT_LIST_DIR}/shaders/*.h")
# Android is viewer-only and excludes every desktop editor render shader.
if(ANDROID)
  list(FILTER SHADER_SLANG_FILES EXCLUDE REGEX "editor_(picking|highlight|overlay)\\.slang$")
  list(FILTER SHADER_GLSL_FILES EXCLUDE REGEX "editor_(picking|highlight|overlay)\\.glsl$")
endif()
list(FILTER SHADER_SLANG_FILES EXCLUDE REGEX "shader\\.ibl_common\\.slang$")
list(FILTER SHADER_SLANG_FILES EXCLUDE REGEX "sdf_common\\.slang$")
list(FILTER SHADER_SLANG_FILES EXCLUDE REGEX "ddgi_common\\.slang$")
list(FILTER SHADER_SLANG_FILES EXCLUDE REGEX "ddgi_sample_probe\\.slang$")
list(FILTER SHADER_SLANG_FILES EXCLUDE REGEX "surface_atlas_common\\.slang$")
list(FILTER SHADER_SLANG_FILES EXCLUDE REGEX "flax_ddgi_common\\.slang$")
# Defensive: meshlet culling lives in shader.gpu_culling.slang; a stub named meshlet_culling was removed.
list(FILTER SHADER_SLANG_FILES EXCLUDE REGEX "meshlet_culling\\.slang$")
list(FILTER SHADER_GLSL_FILES EXCLUDE REGEX "meshlet_culling\\.glsl$")
list(FIND SHADER_SLANG_FILES "${CMAKE_CURRENT_LIST_DIR}/shaders/shader.light_gpu_driven.slang" DEMO_GPU_LIGHT_SHADER_INDEX)
if(DEMO_GPU_LIGHT_SHADER_INDEX EQUAL -1)
  list(APPEND SHADER_SLANG_FILES "${CMAKE_CURRENT_LIST_DIR}/shaders/shader.light_gpu_driven.slang")
endif()
set(SHADER_OUTPUT_DIR "${CMAKE_CURRENT_BINARY_DIR}/_autogen")
if(USE_SLANG)
  compile_slang(
    "${SHADER_SLANG_FILES}"
    "${SHADER_OUTPUT_DIR}"
    HEADERS_VAR GENERATED_SHADER_SLANG_HEADERS
    SPVS_VAR GENERATED_SHADER_SPV_BINARIES
    EXTRA_FLAGS "-I${CMAKE_CURRENT_LIST_DIR}"
  )
  if(APPLE AND DEMO_ENABLE_METAL4)
    execute_process(
      COMMAND xcodebuild -showComponent MetalToolchain -json
      OUTPUT_VARIABLE DEMO_METAL_COMPONENT_JSON
      OUTPUT_STRIP_TRAILING_WHITESPACE
      ERROR_QUIET
      RESULT_VARIABLE DEMO_METAL_COMPONENT_RESULT)
    if(DEMO_METAL_COMPONENT_RESULT EQUAL 0)
      string(JSON DEMO_METAL_TOOLCHAIN_IDENTIFIER
        ERROR_VARIABLE DEMO_METAL_JSON_ERROR
        GET "${DEMO_METAL_COMPONENT_JSON}" toolchainIdentifier)
    endif()
    if(NOT DEMO_METAL_COMPONENT_RESULT EQUAL 0 OR
       DEMO_METAL_JSON_ERROR OR
       NOT DEMO_METAL_TOOLCHAIN_IDENTIFIER)
      message(FATAL_ERROR
        "The selected Xcode's optional Metal Toolchain component is required. "
        "Install it with: xcodebuild -downloadComponent MetalToolchain")
    endif()

    execute_process(
      COMMAND /usr/bin/xcrun --sdk "${DEMO_METAL_SDK}" --toolchain
        "${DEMO_METAL_TOOLCHAIN_IDENTIFIER}" metal --version
      OUTPUT_QUIET ERROR_QUIET
      RESULT_VARIABLE DEMO_METAL_COMPILER_RESULT)
    execute_process(
      COMMAND /usr/bin/xcrun --sdk "${DEMO_METAL_SDK}" --toolchain
        "${DEMO_METAL_TOOLCHAIN_IDENTIFIER}" metallib --version
      OUTPUT_QUIET ERROR_QUIET
      RESULT_VARIABLE DEMO_METALLIB_TOOL_RESULT)
    if(NOT DEMO_METAL_COMPILER_RESULT EQUAL 0 OR
       NOT DEMO_METALLIB_TOOL_RESULT EQUAL 0)
      message(FATAL_ERROR
        "Xcode's Metal Toolchain component is installed but its tools could "
        "not be executed through xcrun")
    endif()
    set(DEMO_METAL_TOOLCHAIN_IDENTIFIER
      "${DEMO_METAL_TOOLCHAIN_IDENTIFIER}" CACHE STRING
      "Xcode Metal toolchain used for Metal shader libraries" FORCE)

    compile_slang_metal_embedded(
      "${CMAKE_CURRENT_LIST_DIR}/rhi/metal/MetalBuiltins.slang"
      "${SHADER_OUTPUT_DIR}"
      NAME MetalBuiltins
      VARIABLE_NAME mgip_metal_builtins_lib
      HEADER_VAR DEMO_METAL4_BUILTIN_SHADER_HEADER
      METAL_TOOLCHAIN "${DEMO_METAL_TOOLCHAIN_IDENTIFIER}"
      METAL_SDK "${DEMO_METAL_SDK}"
      ENTRY_POINTS
        "mgipMetal4Blit2D:compute"
        "mgipPrepareIndexedIndirectUInt32:compute"
        "mgipPrepareIndexedIndirectUInt16:compute"
      EXTRA_FLAGS "-I${CMAKE_CURRENT_LIST_DIR}")

    compile_slang_metal_embedded(
      "${CMAKE_CURRENT_LIST_DIR}/tests/metal4_validation_smoke.slang"
      "${SHADER_OUTPUT_DIR}"
      NAME Metal4ValidationSmoke
      VARIABLE_NAME mgip_metal4_validation_smoke_lib
      HEADER_VAR DEMO_METAL4_VALIDATION_SHADER_HEADER
      METAL_TOOLCHAIN "${DEMO_METAL_TOOLCHAIN_IDENTIFIER}"
      METAL_SDK "${DEMO_METAL_SDK}"
      ENTRY_POINTS
        "offscreenSmokeVertex:vertex"
        "offscreenSmokeFragment:fragment"
        "indexedSmokeVertex:vertex"
        "indexedSmokeFragment:fragment"
        "icbTopLevelTextureSmokeFragment:fragment"
        "icbArgumentBufferSmokeFragment:fragment"
        "depthWriteSmokeVertex:vertex"
        "depthRejectSmokeVertex:vertex"
        "depthWriteSmokeFragment:fragment"
        "depthRejectSmokeFragment:fragment"
        "depthSampleSmokeFragment:fragment"
        "writeIndexedIndirectSmoke:compute"
        "argumentTableSnapshotSmoke:compute"
      EXTRA_FLAGS "-I${CMAKE_CURRENT_LIST_DIR}")

    set(DEMO_METAL_SHADER_CATALOG
      "${SHADER_OUTPUT_DIR}/MetalShaderCatalog.h")
    set(DEMO_METAL_ICB_VARIANT_CATALOG
      "${SHADER_OUTPUT_DIR}/MetalShaderICBVariantCatalog.h")
    compile_slang_metal(
      "${SHADER_SLANG_FILES}"
      "${SHADER_OUTPUT_DIR}"
      HEADERS_VAR GENERATED_SHADER_METAL_HEADERS
      CATALOG_HEADER "${DEMO_METAL_SHADER_CATALOG}"
      ICB_VARIANT_CATALOG_HEADER
        "${DEMO_METAL_ICB_VARIANT_CATALOG}"
      METAL_TOOLCHAIN "${DEMO_METAL_TOOLCHAIN_IDENTIFIER}"
      METAL_SDK "${DEMO_METAL_SDK}"
      EXTRA_FLAGS "-I${CMAKE_CURRENT_LIST_DIR}"
      ICB_VARIANT_SHADERS
        "${CMAKE_CURRENT_LIST_DIR}/shaders/shader.depth_prepass.slang"
        "${CMAKE_CURRENT_LIST_DIR}/shaders/shader.gbuffer.slang"
        "${CMAKE_CURRENT_LIST_DIR}/shaders/shader.shadow.slang"
        "${CMAKE_CURRENT_LIST_DIR}/shaders/shader.forward.slang"
    )
    # Pure ray-traced GI: inline-RayQuery compute kernel (Slang->HLSL->DXC->MSC).
    compile_slang_metal_rt_kernel(
      NAME rtgi_trace
      SHADER_FILE "${CMAKE_CURRENT_LIST_DIR}/shaders/rtgi_trace.slang"
      ENTRY CS_TraceRTGI
      OUTPUT_DIR "${SHADER_OUTPUT_DIR}"
      HEADER_VAR DEMO_RTGI_KERNEL_HEADER
      AVAILABLE_VAR DEMO_RTGI_KERNEL_AVAILABLE
      SRV 529
      UAV 4
      SMP 5)
    if(DEMO_RTGI_KERNEL_AVAILABLE)
      add_compile_definitions(DEMO_HAS_RTGI_KERNEL=1)
    endif()
    list(APPEND GENERATED_SHADER_METAL_HEADERS
      "${DEMO_RTGI_KERNEL_HEADER}")
    # RT specular reflection: shares the RTGI root signature / hit-shading module.
    compile_slang_metal_rt_kernel(
      NAME rt_reflection_trace
      SHADER_FILE "${CMAKE_CURRENT_LIST_DIR}/shaders/rt_reflection_trace.slang"
      ENTRY CS_TraceRTReflection
      OUTPUT_DIR "${SHADER_OUTPUT_DIR}"
      HEADER_VAR DEMO_RT_REFLECTION_KERNEL_HEADER
      SRV 529
      UAV 4
      SMP 5)
    compile_slang_metal_rt_kernel(
      NAME rt_direct_light
      SHADER_FILE "${CMAKE_CURRENT_LIST_DIR}/shaders/rt_direct_light.slang"
      ENTRY CS_StochasticDirectLight
      OUTPUT_DIR "${SHADER_OUTPUT_DIR}"
      HEADER_VAR DEMO_RT_DIRECT_LIGHT_KERNEL_HEADER
      AVAILABLE_VAR DEMO_RT_DIRECT_LIGHT_KERNEL_AVAILABLE
      SRV 529
      UAV 4
      SMP 5)
    if(DEMO_RT_DIRECT_LIGHT_KERNEL_AVAILABLE)
      add_compile_definitions(DEMO_HAS_RT_DIRECT_LIGHT_KERNEL=1)
    endif()
    # Reference-mode path tracer (feature 002-rtxpt-hybrid-pipeline, T016). Primary rays are traced
    # here on purpose: a reference tracer must not depend on the G-Buffer it validates.
    compile_slang_metal_rt_kernel(
      NAME intro_reference_pt
      SHADER_FILE "${CMAKE_CURRENT_LIST_DIR}/shaders/intro/intro_reference_pt.slang"
      ENTRY CS_ReferencePathTrace
      OUTPUT_DIR "${SHADER_OUTPUT_DIR}"
      HEADER_VAR DEMO_INTRO_REFERENCE_KERNEL_HEADER
      AVAILABLE_VAR DEMO_INTRO_REFERENCE_KERNEL_AVAILABLE
      SRV 529
      UAV 2
      SMP 2)
    if(DEMO_INTRO_REFERENCE_KERNEL_AVAILABLE)
      add_compile_definitions(DEMO_HAS_INTRO_REFERENCE_KERNEL=1)
    endif()
    list(APPEND GENERATED_SHADER_METAL_HEADERS
      "${DEMO_INTRO_REFERENCE_KERNEL_HEADER}")
    # ReSTIR DI temporal reuse for Step 8 (feature 002, T031).
    compile_slang_metal_rt_kernel(
      NAME intro_restir_di
      SHADER_FILE "${CMAKE_CURRENT_LIST_DIR}/shaders/intro/intro_restir_di.slang"
      ENTRY CS_ReSTIRDIReuse
      OUTPUT_DIR "${SHADER_OUTPUT_DIR}"
      HEADER_VAR DEMO_INTRO_RESTIR_KERNEL_HEADER
      AVAILABLE_VAR DEMO_INTRO_RESTIR_KERNEL_AVAILABLE
      SRV 529
      UAV 4
      SMP 2)
    if(DEMO_INTRO_RESTIR_KERNEL_AVAILABLE)
      add_compile_definitions(DEMO_HAS_INTRO_RESTIR_KERNEL=1)
    endif()
    list(APPEND GENERATED_SHADER_METAL_HEADERS
      "${DEMO_INTRO_RESTIR_KERNEL_HEADER}")
    # ReSTIR DI unbiased pairwise-MIS spatial reuse for Step 8 (feature 002, T031).
    compile_slang_metal_rt_kernel(
      NAME intro_restir_di_spatial
      SHADER_FILE "${CMAKE_CURRENT_LIST_DIR}/shaders/intro/intro_restir_di_spatial.slang"
      ENTRY CS_ReSTIRDISpatial
      OUTPUT_DIR "${SHADER_OUTPUT_DIR}"
      HEADER_VAR DEMO_INTRO_RESTIR_SPATIAL_KERNEL_HEADER
      AVAILABLE_VAR DEMO_INTRO_RESTIR_SPATIAL_KERNEL_AVAILABLE
      SRV 529
      UAV 4
      SMP 2)
    if(DEMO_INTRO_RESTIR_SPATIAL_KERNEL_AVAILABLE)
      add_compile_definitions(DEMO_HAS_INTRO_RESTIR_SPATIAL_KERNEL=1)
    endif()
    list(APPEND GENERATED_SHADER_METAL_HEADERS
      "${DEMO_INTRO_RESTIR_SPATIAL_KERNEL_HEADER}")
    # Unified diffuse+specular indirect pass for Step 6 (feature 002, T027).
    compile_slang_metal_rt_kernel(
      NAME intro_indirect_pt
      SHADER_FILE "${CMAKE_CURRENT_LIST_DIR}/shaders/intro/intro_indirect_pt.slang"
      ENTRY CS_IntroIndirectPT
      OUTPUT_DIR "${SHADER_OUTPUT_DIR}"
      HEADER_VAR DEMO_INTRO_INDIRECT_KERNEL_HEADER
      AVAILABLE_VAR DEMO_INTRO_INDIRECT_KERNEL_AVAILABLE
      SRV 529
      UAV 4
      SMP 2)
    if(DEMO_INTRO_INDIRECT_KERNEL_AVAILABLE)
      add_compile_definitions(DEMO_HAS_INTRO_INDIRECT_KERNEL=1)
    endif()
    list(APPEND GENERATED_SHADER_METAL_HEADERS
      "${DEMO_INTRO_INDIRECT_KERNEL_HEADER}")
    # SHaRC quarter-res deep multi-bounce cache update kernel (feature 002, T026).
    compile_slang_metal_rt_kernel(
      NAME intro_sharc_update
      SHADER_FILE "${CMAKE_CURRENT_LIST_DIR}/shaders/intro/intro_sharc_update.slang"
      ENTRY CS_SharcUpdate
      OUTPUT_DIR "${SHADER_OUTPUT_DIR}"
      HEADER_VAR DEMO_INTRO_SHARC_KERNEL_HEADER
      AVAILABLE_VAR DEMO_INTRO_SHARC_KERNEL_AVAILABLE
      SRV 529
      UAV 4
      SMP 2)
    if(DEMO_INTRO_SHARC_KERNEL_AVAILABLE)
      add_compile_definitions(DEMO_HAS_INTRO_SHARC_KERNEL=1)
    endif()
    list(APPEND GENERATED_SHADER_METAL_HEADERS
      "${DEMO_INTRO_SHARC_KERNEL_HEADER}")
    compile_slang_metal_rt_kernel(
      NAME rtao_trace
      SHADER_FILE "${CMAKE_CURRENT_LIST_DIR}/shaders/rtao_trace.slang"
      ENTRY CS_TraceRTAO
      OUTPUT_DIR "${SHADER_OUTPUT_DIR}"
      HEADER_VAR DEMO_RTAO_KERNEL_HEADER
      AVAILABLE_VAR DEMO_RTAO_KERNEL_AVAILABLE
      SRV 529
      UAV 4
      SMP 5)
    if(DEMO_RTAO_KERNEL_AVAILABLE)
      add_compile_definitions(DEMO_HAS_RTAO_KERNEL=1)
    endif()
    list(APPEND GENERATED_SHADER_METAL_HEADERS
      "${DEMO_RT_REFLECTION_KERNEL_HEADER}"
      "${DEMO_RT_DIRECT_LIGHT_KERNEL_HEADER}"
      "${DEMO_RTAO_KERNEL_HEADER}")
    # Flax DDGI hardware-RT probe trace: same MSC root-signature shape as RTGI
    # (SRV t0..t10 with t10=TLAS, UAV u0..u1, sampler s0..s4, CBV b0). The
    # "sdfmatch" variant is the SDF-marching twin of the same kernel, used to
    # cross-check the TLAS trace against the Global SDF (flaxGIHardwareRTMatchSDF).
    compile_slang_metal_rt_kernel(
      NAME ddgi_flax_trace_rays_rt
      SHADER_FILE "${CMAKE_CURRENT_LIST_DIR}/shaders/ddgi_flax_trace_rays_rt.slang"
      ENTRY CS_TraceRays
      OUTPUT_DIR "${SHADER_OUTPUT_DIR}"
      HEADER_VAR DEMO_FLAX_RT_TRACE_KERNEL_HEADER
      SRV 11
      UAV 2
      SMP 5)
    compile_slang_metal_rt_kernel(
      NAME ddgi_flax_trace_rays_sdfmatch
      SHADER_FILE "${CMAKE_CURRENT_LIST_DIR}/shaders/ddgi_flax_trace_rays.slang"
      ENTRY CS_TraceRays
      OUTPUT_DIR "${SHADER_OUTPUT_DIR}"
      HEADER_VAR DEMO_FLAX_RT_SDFMATCH_KERNEL_HEADER
      SRV 11
      UAV 2
      SMP 5)
    list(APPEND GENERATED_SHADER_METAL_HEADERS
      "${DEMO_FLAX_RT_TRACE_KERNEL_HEADER}"
      "${DEMO_FLAX_RT_SDFMATCH_KERNEL_HEADER}")
    list(APPEND GENERATED_SHADER_METAL_HEADERS
      "${DEMO_METAL4_BUILTIN_SHADER_HEADER}")
    add_custom_target(demo_metal_shader_libraries
      DEPENDS ${GENERATED_SHADER_METAL_HEADERS})
  else()
    set(GENERATED_SHADER_METAL_HEADERS "")
    set(DEMO_METAL4_VALIDATION_SHADER_HEADER "")
    set(DEMO_METAL_ICB_VARIANT_CATALOG "")
    # FlaxDDGIPass.cpp includes the two MSC kernel headers under USE_SLANG on
    # every platform. Non-Metal backends never dispatch them (the RT path is
    # Metal-only and null-pipeline gated), so emit empty stubs to keep the
    # translation unit compilable.
    file(MAKE_DIRECTORY "${SHADER_OUTPUT_DIR}")
    file(WRITE "${SHADER_OUTPUT_DIR}/ddgi_flax_trace_rays_rt.metallib.h"
      "static const unsigned char ddgi_flax_trace_rays_rt_metallib[] = {0u};\n")
    file(WRITE "${SHADER_OUTPUT_DIR}/ddgi_flax_trace_rays_sdfmatch.metallib.h"
      "static const unsigned char ddgi_flax_trace_rays_sdfmatch_metallib[] = {0u};\n")
  endif()
  # Reflection metadata will be extracted from SPIR-V at build time or runtime
  # For v1, we establish the contract structure; actual extraction is a follow-on task
else()
  set(GENERATED_SHADER_SLANG_HEADERS "")
  set(GENERATED_SHADER_SPV_BINARIES "")
  set(GENERATED_SHADER_METAL_HEADERS "")
endif()

# The Windows Vulkan final-color pass uses the same DXC downstream as D3D12 so
# UNORM quantization follows identical floating-point code generation. DXC emits
# separate image/sampler arrays; the renderer supplies a Vulkan-only public RHI
# layout for those two bindings while every other pass keeps the authoritative
# Slang SPIR-V module.
# Off by default after the SDL3/Metal merge. Upstream reworked shader.light to use
# separated Texture2D + SamplerState bindings so Metal can bind them independently,
# which changes the HLSL resource list. This path pins every HLSL resource with an
# explicit -fvk-bind-register argument, so it has to be re-derived each time those
# bindings move. Enable only after updating the list below against a fresh
# `slangc -target hlsl` dump. With it off, the final-color pass uses the same
# slangc -emit-spirv-directly module as every other pass.
option(DEMO_USE_DXC_FINAL_COLOR
  "Compile the final-color pass through DXC for D3D12-identical float codegen" OFF)

# Two consumers, two requirements, so the work is split in two:
#
#   1. The HLSL for the final-color entry point. The D3D12 backend compiles it at
#      runtime (D3D12Pipelines.cpp keys off the source name and entry point alone), so
#      the file has to exist whenever D3D12 is enabled, whether or not DXC is used.
#   2. The DXC-built SPIR-V module and its embedded header, which route the Vulkan
#      final-color pass through DXC so its float codegen matches D3D12. That is the
#      optional part, and it is what carries the hand-maintained bind list below.
set(DEMO_DXC_FINAL_HLSL "${SHADER_OUTPUT_DIR}/shader.light.final.dxc.hlsl")
set(DEMO_DXC_FINAL_SPV "${SHADER_OUTPUT_DIR}/shader.light.final.dxc.spv")
set(DEMO_DXC_FINAL_HEADER "${SHADER_OUTPUT_DIR}/shader.light.final.dxc.spv.h")
set(DEMO_DXC_FINAL_DEPFILE "${SHADER_OUTPUT_DIR}/shader.light.final.dxc.dep")

if(WIN32 AND USE_SLANG AND DEMO_ENABLE_D3D12)
  add_custom_command(
    OUTPUT
      "${DEMO_DXC_FINAL_HLSL}"
    COMMAND "${Slang_SLANGC_EXECUTABLE}"
      "${CMAKE_CURRENT_LIST_DIR}/shaders/shader.light_gpu_driven.slang"
      -depfile "${DEMO_DXC_FINAL_DEPFILE}"
      -lang slang
      -matrix-layout-column-major
      -O0
      -g1
      -entry fragmentFinalColorMain
      -stage fragment
      -I "${CMAKE_CURRENT_LIST_DIR}"
      -DDEMO_D3D12=1
      -target hlsl
      -profile sm_6_6
      -o "${DEMO_DXC_FINAL_HLSL}"
    DEPENDS
      "${CMAKE_CURRENT_LIST_DIR}/shaders/shader.light_gpu_driven.slang"
      "${CMAKE_CURRENT_LIST_DIR}/shaders/shader.light.slang"
      "${CMAKE_CURRENT_LIST_DIR}/shaders/shader_io.h"
    DEPFILE "${DEMO_DXC_FINAL_DEPFILE}"
    COMMENT "Emitting final-color HLSL for the D3D12 backend"
    VERBATIM
  )
  # Attached to the generated-source list so the file exists in the autogen directory
  # that the D3D12 backend reads from at runtime. Marked header-only because the list is
  # passed to target_sources, and MSBuild would otherwise hand the .hlsl to FXC, which
  # cannot find a 'main' entry point in it (the entry point is fragmentFinalColorMain and
  # the D3D12 backend compiles it itself).
  set_source_files_properties("${DEMO_DXC_FINAL_HLSL}" PROPERTIES HEADER_FILE_ONLY TRUE)
  list(APPEND GENERATED_SHADER_SPV_BINARIES "${DEMO_DXC_FINAL_HLSL}")
endif()

if(WIN32 AND USE_SLANG AND DEMO_ENABLE_D3D12 AND DEMO_USE_DXC_FINAL_COLOR)
  get_filename_component(_VULKAN_TOOL_DIR "${Vulkan_GLSLANG_VALIDATOR_EXECUTABLE}" DIRECTORY)
  find_program(DEMO_DXC_SPIRV_EXECUTABLE
    NAMES dxc
    HINTS "${_VULKAN_TOOL_DIR}"
    REQUIRED
  )

  add_custom_command(
    OUTPUT
      "${DEMO_DXC_FINAL_SPV}"
      "${DEMO_DXC_FINAL_HEADER}"
    COMMAND "${DEMO_DXC_SPIRV_EXECUTABLE}"
      -spirv
      -T ps_6_6
      -E fragmentFinalColorMain
      -Od
      -enable-16bit-types
      -HV 2021
      -fspv-target-env=vulkan1.3
      -fvk-use-scalar-layout
      -fspv-preserve-interface
      -fvk-bind-register t0 1 0 0
      -fvk-bind-register s0 2 12 0
      -fvk-bind-register b4 0 4 1
      -Fo "${DEMO_DXC_FINAL_SPV}"
      "${DEMO_DXC_FINAL_HLSL}"
    COMMAND "${CMAKE_COMMAND}"
      "-DINPUT_FILE=${DEMO_DXC_FINAL_SPV}"
      "-DOUTPUT_FILE=${DEMO_DXC_FINAL_HEADER}"
      "-DVARIABLE_NAME=shader_light_final_dxc_spv"
      -P "${CMAKE_CURRENT_LIST_DIR}/cmake/EmbedSpirv.cmake"
    DEPENDS
      "${DEMO_DXC_FINAL_HLSL}"
      "${CMAKE_CURRENT_LIST_DIR}/shaders/shader.light_gpu_driven.slang"
      "${CMAKE_CURRENT_LIST_DIR}/shaders/shader.light.slang"
      "${CMAKE_CURRENT_LIST_DIR}/shaders/shader_io.h"
      "${CMAKE_CURRENT_LIST_DIR}/cmake/EmbedSpirv.cmake"
    COMMENT "Compiling DXC SPIR-V final-color shader"
    VERBATIM
  )
  list(APPEND GENERATED_SHADER_SLANG_HEADERS "${DEMO_DXC_FINAL_HEADER}")
  list(APPEND GENERATED_SHADER_SPV_BINARIES "${DEMO_DXC_FINAL_SPV}")
  set(DEMO_HAS_DXC_FINAL_SPIRV TRUE)
endif()

if(NOT USE_SLANG)
  if(NOT DEMO_ENABLE_VULKAN)
    message(FATAL_ERROR "GLSL compatibility shaders require DEMO_ENABLE_VULKAN=ON")
  endif()
  compile_glsl(
    "${SHADER_GLSL_FILES}"
    "${SHADER_OUTPUT_DIR}"
    GENERATED_SHADER_GLSL_HEADERS
    EXTRA_FLAGS "-I${CMAKE_CURRENT_LIST_DIR}"
  )
else()
  set(GENERATED_SHADER_GLSL_HEADERS "")
endif()

if(NOT ANDROID)
  # P7 owns the backend-neutral packet path, the RHI overlay pass, and the
  # desktop input adapter. Keep these targets outside the frozen P0 target
  # declaration block so dependency-policy source locations remain stable.
  add_library(editor_overlay_geometry STATIC
    render/editor/EditorOverlayTypes.h
    render/editor/GizmoGeometry.h
    render/editor/GizmoGeometry.cpp)
  target_include_directories(editor_overlay_geometry PUBLIC
    "${CMAKE_CURRENT_LIST_DIR}"
    "${CMAKE_CURRENT_BINARY_DIR}/_deps/glm-src")
  target_compile_features(editor_overlay_geometry PUBLIC cxx_std_20)

  add_library(editor_gizmo_overlay_runtime STATIC
    render/editor/GridModel.h
    render/editor/GridModel.cpp
    render/editor/TransformGizmo.h
    render/editor/TransformGizmo.cpp
  )
  add_library(MGIF::editor_gizmo_overlay_runtime ALIAS
    editor_gizmo_overlay_runtime)
  target_include_directories(editor_gizmo_overlay_runtime PUBLIC
    "${CMAKE_CURRENT_LIST_DIR}"
    "${CMAKE_CURRENT_BINARY_DIR}/_deps/glm-src")
  target_compile_features(editor_gizmo_overlay_runtime PUBLIC cxx_std_20)
  target_link_libraries(editor_gizmo_overlay_runtime PUBLIC editor_overlay_geometry)

  add_library(editor_overlay_rhi_runtime STATIC
    render/editor/EditorOverlayShaderInterop.h
    render/passes/EditorOverlayPass.h
    render/passes/EditorOverlayPass.cpp
  )
  add_library(MGIF::editor_overlay_rhi_runtime ALIAS
    editor_overlay_rhi_runtime)
  target_include_directories(editor_overlay_rhi_runtime PUBLIC
    "${CMAKE_CURRENT_LIST_DIR}")
  target_compile_features(editor_overlay_rhi_runtime PUBLIC cxx_std_20)
  target_link_libraries(editor_overlay_rhi_runtime PUBLIC
    editor_overlay_geometry)

  add_library(editor_input_router_runtime STATIC
    scene/editor/include/mgif/scene_editor/EditorInputRouter.h
    scene/editor/EditorInputRouter.cpp
  )
  add_library(MGIF::editor_input_router_runtime ALIAS
    editor_input_router_runtime)
  target_include_directories(editor_input_router_runtime
    PUBLIC "${CMAKE_CURRENT_LIST_DIR}/scene/editor/include")
  target_compile_features(editor_input_router_runtime PUBLIC cxx_std_20)
  target_link_libraries(editor_input_router_runtime PUBLIC
    scene_editor_interaction_contract)
endif()

if(NOT ANDROID)
  add_library(desktop_scene_editor_ui STATIC
    app/editor/EditorController.h
    app/editor/EditorController.cpp
    app/editor/EditorUiProbe.h
    app/editor/EditorInputRouter.h
    app/editor/EditorInputRouter.cpp
    app/editor/EditorRendererAdapter.h
    app/editor/EditorRendererAdapter.cpp
    app/editor/EditorViewportRuntime.h
    app/editor/EditorViewportRuntime.cpp
    app/editor/SceneEditorUi.h
    app/editor/SceneEditorUi.cpp
    app/editor/SceneEditorUiModel.h
    app/editor/EditorTransactionSmoke.h
    scene/editor/include/mgif/scene_editor/SceneProjection.h
    scene/editor/SceneProjection.cpp
  )
  add_library(MGIF::desktop_scene_editor_ui ALIAS desktop_scene_editor_ui)
  target_compile_features(desktop_scene_editor_ui PUBLIC cxx_std_20)
  target_compile_definitions(desktop_scene_editor_ui PRIVATE
    MGIF_ENABLE_SCENE_TRANSACTIONS=1)
  target_include_directories(desktop_scene_editor_ui
    PUBLIC
      "${CMAKE_CURRENT_LIST_DIR}"
      "${CMAKE_CURRENT_LIST_DIR}/scene/editor/include"
      "${CMAKE_CURRENT_LIST_DIR}/render/editor/include"
    PRIVATE
      "${imgui_SOURCE_DIR}"
      "${CMAKE_CURRENT_BINARY_DIR}/_deps/glm-src"
      "${CMAKE_CURRENT_BINARY_DIR}/_deps/tinygltf-src"
  )
  target_link_libraries(desktop_scene_editor_ui PRIVATE
    animation_playback_runtime imgui_demo scene_editor_core scene_mapping_validation
    editor_input_router_runtime
    editor_overlay_runtime
    editor_gizmo_overlay_runtime
    scene_compactor_runtime
    scene_merger_runtime
  )
endif()

# Acceptance-only state/action bridge.  Keep this outside the production UI
# target so a normal Demo build has no driver object or replay behavior.  The
# bridge receives immutable FrameModel values and typed UiCommand callbacks;
# it never links a controller implementation of its own.
if(BUILD_TESTING AND NOT ANDROID)
  add_library(editor_test_driver STATIC
    app/editor/EditorTestDriver.h
    app/editor/EditorTestDriver.cpp
  )
  target_compile_features(editor_test_driver PUBLIC cxx_std_20)
  target_compile_definitions(editor_test_driver PRIVATE
    MGIF_EDITOR_ACCEPTANCE_DRIVER=1)
  target_include_directories(editor_test_driver PUBLIC
    "${CMAKE_CURRENT_LIST_DIR}"
    "${CMAKE_CURRENT_LIST_DIR}/scene/editor/include")
  target_link_libraries(editor_test_driver PUBLIC desktop_scene_editor_ui)
endif()

if(BUILD_TESTING AND NOT ANDROID)
  add_library(editor_ui_os_replay_plan STATIC
    app/editor/EditorUiOsReplayPlan.h
    app/editor/EditorUiOsReplayPlan.cpp)
  target_compile_features(editor_ui_os_replay_plan PUBLIC cxx_std_20)
  target_include_directories(editor_ui_os_replay_plan PUBLIC
    "${CMAKE_CURRENT_LIST_DIR}"
    "${CMAKE_CURRENT_LIST_DIR}/scene/editor/include")
  target_link_libraries(editor_ui_os_replay_plan PUBLIC
    desktop_scene_editor_ui)

  add_library(editor_ui_os_replay_runtime STATIC
    app/editor/EditorUiOsReplayRuntime.h
    app/editor/EditorUiOsReplayRuntime.cpp)
  target_compile_features(editor_ui_os_replay_runtime PUBLIC cxx_std_20)
  target_include_directories(editor_ui_os_replay_runtime PUBLIC
    "${CMAKE_CURRENT_LIST_DIR}")
  target_link_libraries(editor_ui_os_replay_runtime PUBLIC
    editor_ui_os_replay_plan)

  add_library(editor_ui_os_replay_cli STATIC
    app/editor/EditorUiOsReplayCli.h
    app/editor/EditorUiOsReplayCli.cpp)
  target_compile_features(editor_ui_os_replay_cli PUBLIC cxx_std_20)
  target_include_directories(editor_ui_os_replay_cli PUBLIC
    "${CMAKE_CURRENT_LIST_DIR}")
  target_link_libraries(editor_ui_os_replay_cli PUBLIC
    editor_ui_os_replay_plan)

  add_executable(editor_ui_os_replay_plan_tests
    tests/editor/editor_ui_os_replay_plan_tests.cpp)
  target_link_libraries(editor_ui_os_replay_plan_tests PRIVATE
    editor_ui_os_replay_plan)
  add_test(NAME scene_editor.ui_os_replay_plan
    COMMAND editor_ui_os_replay_plan_tests)

  add_executable(editor_ui_os_replay_runtime_tests
    tests/editor/editor_ui_os_replay_runtime_tests.cpp)
  target_link_libraries(editor_ui_os_replay_runtime_tests PRIVATE
    editor_ui_os_replay_runtime)
  add_test(NAME scene_editor.ui_os_replay_runtime
    COMMAND editor_ui_os_replay_runtime_tests)

  add_executable(editor_ui_os_replay_cli_tests
    tests/editor/editor_ui_os_replay_cli_tests.cpp)
  target_compile_definitions(editor_ui_os_replay_cli_tests PRIVATE
    MGIF_EDITOR_OS_REPLAY=1)
  target_link_libraries(editor_ui_os_replay_cli_tests PRIVATE
    editor_ui_os_replay_cli)
  add_test(NAME scene_editor.ui_os_replay_cli
    COMMAND editor_ui_os_replay_cli_tests)

  if(WIN32)
    add_test(NAME scene_editor.ui_os_replay_contract
      COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_LIST_DIR}/tests/editor/editor_ui_os_replay_contract_tests.py"
        -q)
  endif()
  set_tests_properties(
    scene_editor.ui_os_replay_plan
    scene_editor.ui_os_replay_runtime
    scene_editor.ui_os_replay_cli
    PROPERTIES LABELS "scene-editor-p8-os-replay")
  if(WIN32)
    set_tests_properties(scene_editor.ui_os_replay_contract PROPERTIES
      LABELS "scene-editor-p8-os-replay")
  endif()
  add_dependencies(scene_editor_tests
    editor_ui_os_replay_plan_tests
    editor_ui_os_replay_runtime_tests
    editor_ui_os_replay_cli_tests)
endif()

if(BUILD_TESTING AND NOT ANDROID)
  add_executable(editor_controller_animation_tests
    tests/editor/editor_controller_animation_tests.cpp
    loader/GltfLoader.cpp
    loader/GltfSource.cpp
    loader/SceneCacheSerializer.cpp
    scene/SceneAssetBuilder.cpp
    scene/SceneAssetSerializer.cpp
  )
  target_compile_features(editor_controller_animation_tests PRIVATE cxx_std_20)
  target_compile_definitions(editor_controller_animation_tests PRIVATE
    MGIF_TEST_SOURCE_DIR="${CMAKE_CURRENT_LIST_DIR}"
  )
  target_link_libraries(editor_controller_animation_tests PRIVATE
    desktop_scene_editor_ui
    scene_change_capture_runtime
    glm
    imgui_demo
    tinygltf
  )
  add_test(NAME scene_editor.editor_controller_animation
    COMMAND editor_controller_animation_tests)
  set_tests_properties(scene_editor.editor_controller_animation PROPERTIES
    LABELS "scene-editor-p3-mutation")
  add_dependencies(scene_editor_tests editor_controller_animation_tests)

  add_executable(editor_controller_transaction_tests
    tests/editor/editor_controller_transaction_tests.cpp
    loader/GltfLoader.cpp
    loader/GltfSource.cpp
    loader/SceneCacheSerializer.cpp
    scene/SceneAssetBuilder.cpp
    scene/SceneAssetSerializer.cpp
  )
  target_compile_features(editor_controller_transaction_tests PRIVATE cxx_std_20)
  target_compile_definitions(editor_controller_transaction_tests PRIVATE
    MGIF_TEST_SOURCE_DIR="${CMAKE_CURRENT_LIST_DIR}"
  )
  target_link_libraries(editor_controller_transaction_tests PRIVATE
    desktop_scene_editor_ui
    scene_change_capture_runtime
    glm
    imgui_demo
    tinygltf
  )
  add_test(NAME scene_editor.editor_controller_transaction
    COMMAND editor_controller_transaction_tests)
  set_tests_properties(scene_editor.editor_controller_transaction PROPERTIES
    LABELS "scene-editor-p5-automation"
    DEPENDS scene_editor.editor_transaction_smoke)
  add_dependencies(scene_editor_tests editor_controller_transaction_tests)
endif()

if(BUILD_TESTING AND NOT ANDROID)
  add_executable(editor_ui_probe_tests
    tests/editor/editor_ui_probe_tests.cpp)
  target_compile_features(editor_ui_probe_tests PRIVATE cxx_std_20)
  target_include_directories(editor_ui_probe_tests PRIVATE
    "${CMAKE_CURRENT_LIST_DIR}"
    "${imgui_SOURCE_DIR}")
  target_link_libraries(editor_ui_probe_tests PRIVATE
    desktop_scene_editor_ui
    imgui_demo glm)
  add_test(NAME scene_editor.ui_probe
    COMMAND editor_ui_probe_tests)
  set_tests_properties(scene_editor.ui_probe PROPERTIES
    LABELS "scene-editor-p8-ui")

  add_executable(editor_ui_semantic_tests
    tests/editor/editor_ui_semantic_tests.cpp)
  target_compile_features(editor_ui_semantic_tests PRIVATE cxx_std_20)
  target_include_directories(editor_ui_semantic_tests PRIVATE
    "${CMAKE_CURRENT_LIST_DIR}"
    "${imgui_SOURCE_DIR}")
  target_link_libraries(editor_ui_semantic_tests PRIVATE
    desktop_scene_editor_ui
    imgui_demo)
  add_test(NAME scene_editor.ui_semantic
    COMMAND editor_ui_semantic_tests)
  set_tests_properties(scene_editor.ui_semantic PROPERTIES
    LABELS "scene-editor-p8-ui")
  add_dependencies(scene_editor_tests
    editor_ui_probe_tests
    editor_ui_semantic_tests)
endif()

if(BUILD_TESTING AND NOT ANDROID)
  add_executable(editor_ui_state_tests
    tests/editor/editor_ui_state_tests.cpp)
  target_compile_features(editor_ui_state_tests PRIVATE cxx_std_20)
  target_include_directories(editor_ui_state_tests PRIVATE
    "${CMAKE_CURRENT_LIST_DIR}")
  target_link_libraries(editor_ui_state_tests PRIVATE editor_test_driver)
  add_test(NAME scene_editor.ui_state
    COMMAND editor_ui_state_tests)
  set_tests_properties(scene_editor.ui_state PROPERTIES
    LABELS "scene-editor-p8-ui")

  add_executable(editor_ui_action_tests
    tests/editor/editor_ui_action_tests.cpp)
  target_compile_features(editor_ui_action_tests PRIVATE cxx_std_20)
  target_include_directories(editor_ui_action_tests PRIVATE
    "${CMAKE_CURRENT_LIST_DIR}")
  target_link_libraries(editor_ui_action_tests PRIVATE editor_test_driver)
  add_test(NAME scene_editor.ui_action
    COMMAND editor_ui_action_tests)
  set_tests_properties(scene_editor.ui_action PROPERTIES
    LABELS "scene-editor-p8-ui")

  add_executable(editor_ui_replay_tests
    tests/editor/editor_ui_replay_tests.cpp
    loader/GltfLoader.cpp
    loader/GltfSource.cpp
    loader/SceneCacheSerializer.cpp
    scene/SceneAssetBuilder.cpp
    scene/SceneAssetSerializer.cpp)
  target_compile_features(editor_ui_replay_tests PRIVATE cxx_std_20)
  target_compile_definitions(editor_ui_replay_tests PRIVATE
    MGIF_TEST_SOURCE_DIR="${CMAKE_CURRENT_LIST_DIR}")
  target_include_directories(editor_ui_replay_tests PRIVATE
    "${CMAKE_CURRENT_LIST_DIR}")
  target_link_libraries(editor_ui_replay_tests PRIVATE
    editor_test_driver
    scene_change_capture_runtime
    glm
    imgui_demo
    tinygltf)
  add_test(NAME scene_editor.ui_replay
    COMMAND editor_ui_replay_tests
      --output
      "${CMAKE_CURRENT_BINARY_DIR}/editor-ui-replay-evidence-$<CONFIG>.json")
  set_tests_properties(scene_editor.ui_replay PROPERTIES
    LABELS "scene-editor-p8-ui")

  add_test(NAME scene_editor.minimal_app_authority_contract
    COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_LIST_DIR}/tests/editor/minimal_app_editor_authority_contract_tests.py"
      -q)
  set_tests_properties(scene_editor.minimal_app_authority_contract PROPERTIES
    LABELS "scene-editor-p8-ui")

  add_dependencies(scene_editor_tests
    editor_ui_state_tests
    editor_ui_action_tests
    editor_ui_replay_tests)
endif()

if(BUILD_TESTING AND NOT ANDROID)
  # P7 overlay tests are attached after the frozen scene-editor test target is
  # declared. This keeps the target census deterministic while still making
  # `scene_editor_tests` build every overlay contract executable.
  add_executable(transform_gizmo_cpu_tests
    tests/editor/transform_gizmo_cpu_tests.cpp)
  target_link_libraries(transform_gizmo_cpu_tests PRIVATE
    editor_gizmo_overlay_runtime)
  add_test(NAME scene_editor.transform_gizmo_cpu
    COMMAND transform_gizmo_cpu_tests)

  add_executable(grid_model_tests
    tests/editor/grid_model_tests.cpp)
  target_link_libraries(grid_model_tests PRIVATE
    editor_gizmo_overlay_runtime)
  add_test(NAME scene_editor.grid_model COMMAND grid_model_tests)

  add_executable(editor_overlay_rhi_tests
    tests/editor/editor_overlay_rhi_tests.cpp)
  target_compile_definitions(editor_overlay_rhi_tests PRIVATE
    MGIF_TEST_SOURCE_DIR="${CMAKE_CURRENT_LIST_DIR}")
  target_link_libraries(editor_overlay_rhi_tests PRIVATE
    editor_overlay_rhi_runtime editor_gizmo_overlay_runtime)
  add_test(NAME scene_editor.overlay_rhi COMMAND editor_overlay_rhi_tests)

  add_executable(editor_input_router_tests
    tests/editor/editor_input_router_tests.cpp)
  target_link_libraries(editor_input_router_tests PRIVATE
    editor_input_router_runtime scene_editor_core)
  add_test(NAME scene_editor.input_router COMMAND editor_input_router_tests)

  set_tests_properties(scene_editor.overlay PROPERTIES
    LABELS "scene-editor-p7-overlay")
  set_tests_properties(
    scene_editor.transform_gizmo_cpu
    scene_editor.grid_model
    scene_editor.overlay_rhi
    PROPERTIES LABELS "scene-editor-p7-overlay")
  set_tests_properties(scene_editor.input_router PROPERTIES
    LABELS "scene-editor-p6-input")
  add_dependencies(scene_editor_tests
    transform_gizmo_cpu_tests
    grid_model_tests
    editor_overlay_rhi_tests
    editor_input_router_tests)
endif()

# Renderer objects compile against the public RHI, without platform or UI libraries.
# demo_core collects them with the selected native backend for application linking.
add_library(demo_core STATIC rhi/RHIFactory.cpp)
add_library(mgif_rendering OBJECT
  rhi/RHITypes.h
  rhi/RHIHandles.h
  rhi/RHIResult.h
  rhi/RHIResidency.h
  rhi/RHIDebugCounters.h
  rhi/RHIDebugValidation.h
  rhi/RHIBindlessTypes.h
  rhi/RHIStageBarrier.h
  rhi/RHIArgumentTable.h
  rhi/RHIEncoder.h
  rhi/RHICommandBuffer.h
  rhi/RHICommandAllocator.h
  rhi/RHISwapchain.h
  rhi/RHIDevice.h
  rhi/RHIFactory.h
  rhi/RHISurface.h
  rhi/RHIQueue.h
  rhi/RHIResourceLifetime.h
  rhi/RHIShaderReflection.h
  rhi/RHIPipeline.h
  render/DebugDraw.cpp
  render/RenderDevice.cpp
  render/RendererPipelines.cpp
  render/FrameHistory.cpp
  render/FrameHistory.h
  render/PersistentRenderTargets.cpp
  render/PersistentRenderTargets.h
  render/ArgumentTableOwner.cpp
  render/ArgumentTableOwner.h
  render/RendererPipelines.h
  render/RenderDevice.h
  render/ImGuiRhiTypes.h
  render/ScreenOverlay.h
  render/RenderTelemetry.h
  render/DebugResourceRegistry.h
  render/RenderTypes.h
  render/AsyncLoadingCoordinator.h  
  render/AsyncLoadingCoordinator.cpp
  render/GPUDrivenRenderer.h
  render/GPUDrivenRenderer.cpp
  render/IRenderer.h
  render/RendererSettings.h
  render/RendererGraph.h
  render/RendererSession.h
  render/RendererFactory.h
  render/LegacyRendererAdapter.h
  render/FrontierRenderer.h
  render/MobileRenderer.h
  render/HMobileRenderer.h
  render/MeshSDFQuality.h
  render/GPUDrivenLightResources.h
  render/GPUDrivenLightResources.cpp
  render/GPUSceneRegistry.h
  render/GPUSceneRegistry.cpp
  render/scene/SceneRegistryValidation.cpp
  render/HiZDepthPyramid.h
  render/HiZDepthPyramid.cpp
  render/MeshletConverter.h
  render/MeshletConverter.cpp
  render/GPUMeshletBuffer.h
  render/GPUMeshletBuffer.cpp
  render/passes/GPUDrivenDepthPyramidPass.h
  render/passes/GPUDrivenDepthPyramidPass.cpp
  render/passes/GPUDrivenCullingPass.h
  render/passes/GPUDrivenCullingPass.cpp
  render/passes/GPUDrivenDepthPrepass.h
  render/passes/GPUDrivenDepthPrepass.cpp
  render/passes/GPUDrivenForwardPass.h
  render/passes/GPUDrivenForwardPass.cpp
  render/passes/GPUDrivenGBufferPass.h
  render/passes/GPUDrivenGBufferPass.cpp
  render/passes/GPUDrivenLightPass.h
  render/passes/GPUDrivenLightPass.cpp
  render/passes/GPUDrivenClusteredLightCullingPass.h
  render/passes/GPUDrivenClusteredLightCullingPass.cpp
  render/passes/GPUDrivenAOPass.h
  render/passes/GPUDrivenAOPass.cpp
  render/passes/GlobalSDFPass.h
  render/passes/GlobalSDFPass.cpp
  render/passes/FlaxDDGIPass.h
  render/passes/FlaxDDGIPass.cpp
  render/passes/DDGIDebugPass.h
  render/passes/DDGIDebugPass.cpp
  render/passes/GlobalSurfaceAtlasPass.h
  render/passes/GlobalSurfaceAtlasPass.cpp
  render/passes/SurfaceAtlasRasterPass.h
  render/passes/SurfaceAtlasRasterPass.cpp
  render/FlaxDDGIResources.h
  render/FlaxDDGIResources.cpp
  render/FlaxGIDebugModel.h
  render/GlobalSurfaceAtlasObject.h
  render/GlobalSurfaceAtlasTilePacker.h
  render/GlobalSurfaceAtlasData.h
  render/passes/GPUDrivenSSRPass.h
  render/passes/GPUDrivenSSRPass.cpp
  render/passes/RTGITracePass.h
  render/passes/RTGITracePass.cpp
  render/passes/SHaRCUpdatePass.h
  render/passes/SHaRCUpdatePass.cpp
  render/passes/SHaRCResolvePass.h
  render/passes/SHaRCResolvePass.cpp
  render/passes/UnifiedPathTracePass.cpp
  render/passes/RTGIDenoisePass.h
  render/passes/RTGIDenoisePass.cpp
  render/passes/SurfaceHistoryCapturePass.h
  render/passes/SurfaceHistoryCapturePass.cpp
  render/passes/GPUDrivenShadowAtlasPass.h
  render/passes/GPUDrivenShadowAtlasPass.cpp
  render/passes/GPUDrivenSkyboxPass.h
  render/passes/GPUDrivenSkyboxPass.cpp
  render/passes/GPUDrivenBloomPrefilterPass.h
  render/passes/GPUDrivenBloomPrefilterPass.cpp
  render/passes/GPUDrivenBloomDownsamplePass.h
  render/passes/GPUDrivenBloomDownsamplePass.cpp
  render/passes/GPUDrivenFinalColorPass.h
  render/passes/GPUDrivenFinalColorPass.cpp
  render/passes/GPUDrivenVelocityPass.h
  render/passes/GPUDrivenVelocityPass.cpp
  render/passes/GPUDrivenTAAResolvePass.h
  render/passes/GPUDrivenTAAResolvePass.cpp
  render/passes/GPUDrivenCSMShadowPass.h
  render/passes/GPUDrivenCSMShadowPass.cpp
  render/passes/GPUDrivenDebugPass.h
  render/passes/GPUDrivenDebugPass.cpp
  render/passes/GPUDrivenPresentPass.h
  render/passes/GPUDrivenPresentPass.cpp
  render/passes/GPUDrivenImguiPass.h
  render/passes/GPUDrivenImguiPass.cpp
  render/passes/GPUDrivenVisibilitySortPass.h
  render/passes/GPUDrivenVisibilitySortPass.cpp
  render/ArgumentTables.h
  render/Pass.h
  render/PassBindings.h
  render/VisibilityFrame.h
  render/TransientAllocator.cpp
  render/TransientAllocator.h
  render/PassExecutor.cpp
  render/RenderScope.h
  render/modules/GeometryModule.h
  render/modules/SurfaceModule.h
  render/modules/ShadowModule.h
  render/modules/LightingModule.h
  render/modules/ScreenSpaceModule.h
  render/modules/RTSceneModule.h
  render/modules/HybridRTModule.h
  render/modules/RadianceCacheModule.h
  render/modules/ReconstructionModule.h
  render/modules/PostProcessModule.h
  render/modules/DebugDrawModule.h
  render/modules/WorldDebugDraw.h
  render/PassExecutor.h
  render/FrameScheduler.h
  render/FrameScheduler.cpp
  render/GPURuntime.h
  render/FrameContext.h
  render/Presentation.h
  render/Presentation.cpp
  render/RenderThread.h
  render/RenderThread.cpp
  render/UploadManager.h
  render/UploadManager.cpp
  render/SceneResources.cpp
  render/SceneResources.h
  render/LightResources.cpp
  render/LightResources.h
  render/IBLResources.cpp
  render/IBLResources.h
  render/DrawStream.h
  render/DrawStreamDecoder.cpp
  render/DrawStreamDecoder.h
  render/DrawStreamRecorder.cpp
  render/DrawStreamRecorder.h
  render/DrawStreamWriter.cpp
  render/DrawStreamWriter.h
  render/BatchUploadContext.cpp
  render/BatchUploadContext.h
  render/MipmapGenerator.cpp
  render/MipmapGenerator.h
  render/UploadUtils.cpp
  render/UploadUtils.h
  common/Common.h
  common/FrameDeferredValue.h
  common/Handles.h
  common/HandlePool.h
  common/ProfilerMarkers.h
  loader/GltfLoader.h
  loader/GltfLoader.cpp
  loader/GltfSource.cpp
  loader/Ktx2Loader.h
  loader/Ktx2Loader.cpp
  loader/SDFLoader.h
  loader/SDFLoader.cpp
  loader/SceneCacheSerializer.h
  loader/SceneCacheSerializer.cpp
  scene/SceneAsset.h
  scene/SceneCamera.h
  scene/SceneAssetView.h
  scene/SceneAssetBuilder.h
  scene/SceneAssetBuilder.cpp
  scene/SceneAssetSerializer.h
  scene/SceneAssetSerializer.cpp
  scene/SceneLoadJob.h
  scene/SceneLoadJobGraph.h
  scene/SceneJobSystem.h
  scene/SceneJobSystem.cpp
  scene/ParallelSceneLoader.h
  scene/ParallelSceneLoader.cpp
  scene/SceneUploadPlan.h
  scene/SceneUploadPlanner.h
  scene/SceneUploadPlanner.cpp
  scene/RuntimeSceneUpdate.cpp
  scene/TransformSystem.h
  scene/TransformSystem.cpp
  render/MeshLodBuilder.h
  render/MeshLodBuilder.cpp
  render/MeshPool.h
  render/MeshPool.cpp
  render/rt/AccelerationStructureManager.h
  render/rt/AccelerationStructureManager.cpp
  render/rt/RadianceCache.cpp
  render/rt/RayScheduler.cpp
  render/rt/SignalReconstruction.cpp
  render/rt/StochasticDirectLightFeature.cpp
  # Hybrid RT feature framework (feature 001-hybrid-rt-gi). Feature implementations are added
  # under render/rt/features/ and the configuration panel under render/rt/ui/ by tasks T030/T052/
  # T054/T056 and T061; the directories exist from T007 so those tasks only add files.
  render/rt/features/RTFeatures.h
  render/rt/ui/RTUi.h
  render/rt/RTFeature.h
  render/rt/RTFeature.cpp
  render/rt/RTTransport.h
  render/rt/HybridRTSettings.h
  render/rt/RTContext.h
  render/rt/RTDiagnostics.h
  render/rt/RTDiagnostics.cpp
  render/rt/RTSignalRegistry.h
  render/rt/RTSignalRegistry.cpp
  render/rt/RTSubstituteCounters.h
  render/rt/RTHybridTelemetry.h
  render/rt/RTHybridTelemetry.cpp
  render/rt/RTPipeline.h
  render/rt/RTPipeline.cpp
  render/rt/intro/IntroStepPresets.h
  render/rt/intro/IntroStepPresets.cpp
  render/rt/intro/IntroHybridPipeline.h
  render/rt/intro/IntroHybridPipeline.cpp
  render/rt/intro/IntroLightPreparer.h
  render/rt/intro/IntroLightPreparer.cpp
  render/rt/intro/IntroGuideBuffers.h
  render/rt/intro/ReferencePathTracer.h
  render/rt/intro/ReferencePathTracer.cpp
  render/rt/intro/ReferenceTarget.h
  render/rt/intro/ReferenceTarget.cpp
  render/rt/intro/ReferenceConstants.h
  render/rt/intro/ReferenceConstants.cpp
  render/rt/intro/DirectLightingRenderer.h
  render/rt/intro/DirectLightingRenderer.cpp
  render/rt/intro/SHaRCRenderer.h
  render/rt/intro/SHaRCRenderer.cpp
  render/scene/MeshRecord.h
  render/scene/MaterialResources.h
  render/scene/MaterialResources.cpp
  render/scene/GPUGeometryMaterialDB.h
  render/scene/GPUGeometryMaterialDB.cpp
  render/scene/TemporalSurfaceHistory.h
  render/scene/TemporalSurfaceHistory.cpp
  render/Camera.h
  render/Camera.cpp
  render/SceneViewResolver.h
  render/SceneViewResolver.cpp
  render/CSMShadowResources.h
  render/CSMShadowResources.cpp
)
add_library(MGIF::rendering ALIAS mgif_rendering)
target_compile_features(mgif_rendering PUBLIC cxx_std_20)
target_link_libraries(demo_core PUBLIC mgif_rendering)


if(DEMO_ENABLE_VULKAN)
  target_sources(demo_core PRIVATE
    rhi/vulkan/VulkanFormatUtils.h
    rhi/vulkan/VulkanResourceConversions.h
    rhi/vulkan/VulkanShaderConversions.h
    rhi/vulkan/VulkanBarrierConversions.h
    rhi/vulkan/VulkanPipelineConversions.h
    rhi/vulkan/VulkanQueueConversions.h
    rhi/vulkan/VulkanSurface.h
    rhi/vulkan/VulkanSurface.cpp
    rhi/vulkan/VulkanDevice.h
    rhi/vulkan/VulkanDevice.cpp
    rhi/vulkan/VulkanCommandBuffer.h
    rhi/vulkan/VulkanCommandBuffer.cpp
    rhi/vulkan/VulkanCommandAllocator.h
    rhi/vulkan/VulkanCommandAllocator.cpp
    rhi/vulkan/VulkanQueue.h
    rhi/vulkan/VulkanQueue.cpp
    rhi/vulkan/VulkanResourceTable.h
    rhi/vulkan/VulkanResourceTable.cpp
    rhi/vulkan/VulkanPipelines.h
    rhi/vulkan/VulkanPipelines.cpp
    rhi/vulkan/VulkanSwapchain.h
    rhi/vulkan/VulkanSwapchain.cpp
  )
endif()

if(NOT ANDROID)
  add_library(mgif_editor_host INTERFACE)
  target_sources(mgif_editor_host INTERFACE "${CMAKE_CURRENT_LIST_DIR}/app/MinimalLatestApp.h")
  target_link_libraries(mgif_editor_host INTERFACE
    desktop_scene_editor_ui scene_editor_core scene_mapping_validation demo_core)
endif()

if(APPLE AND DEMO_ENABLE_METAL4)
  target_sources(demo_core PRIVATE ${DEMO_METAL4_SOURCES})
  demo_configure_metal4_target(demo_core)
endif()

if(WIN32 AND DEMO_ENABLE_D3D12)
  # The D3D12 backend compiles the final-color pass at runtime with DXC. Resolve it whenever D3D12
  # is enabled: it used to be found only for DEMO_USE_DXC_FINAL_COLOR, which left DEMO_DXC_PATH
  # empty and made the backend spawn an empty command, so a fresh build tree could not render.
  # The Vulkan SDK ships dxc beside glslangValidator, the directory the optional path searched.
  if(NOT DEMO_DXC_EXECUTABLE)
    get_filename_component(_DEMO_VULKAN_TOOL_DIR "${Vulkan_GLSLANG_VALIDATOR_EXECUTABLE}" DIRECTORY)
    find_program(DEMO_DXC_EXECUTABLE
      NAMES dxc
      HINTS "${_DEMO_VULKAN_TOOL_DIR}"
      DOC "DXC the D3D12 backend uses for the runtime final-color pass"
    )
    if(NOT DEMO_DXC_EXECUTABLE)
      message(WARNING
        "DXC not found. The D3D12 backend needs it to compile the final-color pass at runtime; "
        "set -DDEMO_DXC_EXECUTABLE=<path>/dxc.exe or install the Vulkan SDK.")
    endif()
  endif()

  target_sources(demo_core PRIVATE
    rhi/d3d12/D3D12Device.h
    rhi/d3d12/D3D12Device.cpp
    rhi/d3d12/D3D12Surface.h
    rhi/d3d12/D3D12Surface.cpp
    rhi/d3d12/D3D12Swapchain.h
    rhi/d3d12/D3D12Swapchain.cpp
    rhi/d3d12/D3D12Pipelines.h
    rhi/d3d12/D3D12Pipelines.cpp
    rhi/d3d12/D3D12PipelineDevice.cpp
    rhi/d3d12/D3D12CommandBuffer.h
    rhi/d3d12/D3D12CommandBuffer.cpp
    rhi/d3d12/D3D12CommandAllocator.h
    rhi/d3d12/D3D12CommandAllocator.cpp
    rhi/d3d12/D3D12Queue.h
    rhi/d3d12/D3D12Queue.cpp
  )
  target_compile_definitions(demo_core PRIVATE
    DEMO_SLANGC_PATH="${Slang_SLANGC_EXECUTABLE}"
    DEMO_DXC_PATH="${DEMO_DXC_EXECUTABLE}"
    DEMO_SHADER_SOURCE_DIR="${CMAKE_CURRENT_LIST_DIR}/shaders"
    DEMO_SHADER_AUTOGEN_DIR="${SHADER_OUTPUT_DIR}"
  )
  # D3D12 Agility SDK: vendored runtime plus its headers. See cmake/D3D12Agility.cmake.
  include("${CMAKE_CURRENT_LIST_DIR}/cmake/D3D12Agility.cmake")
  demo_apply_d3d12_agility(demo_core)

  target_compile_definitions(demo_core PUBLIC DEMO_HAS_D3D12=1)
endif()
if(ANDROID)
  add_library(native_app_glue STATIC
    ${ANDROID_NDK}/sources/android/native_app_glue/android_native_app_glue.c
  )
  target_include_directories(native_app_glue PUBLIC
    ${ANDROID_NDK}/sources/android/native_app_glue
  )
endif()

if(DEMO_ENABLE_VULKAN)
  target_compile_definitions(mgif_rendering PUBLIC VK_NO_PROTOTYPES DEMO_HAS_VULKAN=1)
endif()
if(DEMO_PLATFORM_IOS)
  target_compile_definitions(mgif_rendering PUBLIC DEMO_PLATFORM_IOS=1)
endif()
if(APPLE AND DEMO_ENABLE_METAL4 AND NOT DEMO_ENABLE_VULKAN)
  target_compile_definitions(mgif_rendering PUBLIC DEMO_DEFAULT_RHI_METAL=1)
endif()
if(USE_SLANG)
  target_compile_definitions(mgif_rendering PUBLIC USE_SLANG)
endif()
if(APPLE AND DEMO_ENABLE_METAL4 AND USE_SLANG)
  target_compile_definitions(demo_core PRIVATE DEMO_HAS_EMBEDDED_METAL_SHADERS=1)
  target_compile_definitions(mgif_rendering PRIVATE DEMO_HAS_EMBEDDED_METAL_SHADERS=1)
endif()
if(DEMO_HAS_DXC_FINAL_SPIRV)
  target_compile_definitions(demo_core PRIVATE DEMO_HAS_DXC_FINAL_SPIRV=1)
  target_compile_definitions(mgif_rendering PRIVATE DEMO_HAS_DXC_FINAL_SPIRV=1)
endif()
if(VK_SEMAPHORE_DEBUG)
  target_compile_definitions(mgif_rendering PUBLIC NVVK_SEMAPHORE_DEBUG=1)
endif()

target_include_directories(mgif_rendering
  PUBLIC
    ${CMAKE_CURRENT_LIST_DIR}
    ${CMAKE_CURRENT_BINARY_DIR}
    ${meshoptimizer_SOURCE_DIR}/src
)
if(DEMO_ENABLE_VULKAN)
  target_include_directories(demo_core PUBLIC
    ${volk_SOURCE_DIR}
    ${vulkanmemoryallocator_SOURCE_DIR}/include
  )
endif()

set(VKDEMO_NVTX_INCLUDE_DIR "" CACHE PATH "Optional NVTX3 include directory")
if(NOT VKDEMO_NVTX_INCLUDE_DIR)
  set(VKDEMO_NVTX_CANDIDATES
    "C:/Program Files/NVIDIA Corporation/Nsight Systems 2025.5.1/target-windows-x64/nvtx/include"
    "C:/Program Files/NVIDIA Corporation/Nsight Graphics 2025.5.0/target/Resources/NVTX3/include"
  )
  foreach(VKDEMO_NVTX_CANDIDATE IN LISTS VKDEMO_NVTX_CANDIDATES)
    if(EXISTS "${VKDEMO_NVTX_CANDIDATE}/nvtx3/nvToolsExt.h")
      set(VKDEMO_NVTX_INCLUDE_DIR "${VKDEMO_NVTX_CANDIDATE}" CACHE PATH "Optional NVTX3 include directory" FORCE)
      break()
    endif()
  endforeach()
endif()

if(VKDEMO_NVTX_INCLUDE_DIR AND EXISTS "${VKDEMO_NVTX_INCLUDE_DIR}/nvtx3/nvToolsExt.h")
  message(STATUS "NVTX markers: enabled (${VKDEMO_NVTX_INCLUDE_DIR})")
  target_include_directories(mgif_rendering PUBLIC "${VKDEMO_NVTX_INCLUDE_DIR}")
  target_compile_definitions(mgif_rendering PUBLIC VKDEMO_HAS_NVTX=1)
else()
  message(STATUS "NVTX markers: disabled (set VKDEMO_NVTX_INCLUDE_DIR to enable)")
endif()

if(DEMO_ENABLE_TRACY)
  message(STATUS "Tracy profiler: enabled (connect with the Tracy GUI on the same host)")
  # TRACY_ENABLE is what makes the client headers emit instrumentation, and it has to reach
  # every translation unit that includes ProfilerMarkers.h, hence PUBLIC. The client library
  # must be linked into the executable, not only the static core.
  target_compile_definitions(mgif_rendering PUBLIC TRACY_ENABLE=1 VKDEMO_HAS_TRACY=1)
  # The client defines the allocator hooks the instrumented translation units reference, so
  # every final executable links it directly. A static library cannot carry that resolution.
  target_link_libraries(mgif_rendering PUBLIC TracyClient)
  set(DEMO_TRACY_LINK_TARGETS TracyClient)
endif()

   
target_sources(mgif_rendering PRIVATE
  ${STB_IMAGE_PATH}
  ${GENERATED_SHADER_SLANG_HEADERS}
  ${GENERATED_SHADER_SPV_BINARIES}
  ${GENERATED_SHADER_METAL_HEADERS}
  ${DEMO_METAL_SHADER_CATALOG}
  ${DEMO_METAL_ICB_VARIANT_CATALOG}
  ${GENERATED_SHADER_GLSL_HEADERS}
  ${SHADER_H_FILES}
)
if(TARGET demo_metal_shader_libraries)
  add_dependencies(mgif_rendering demo_metal_shader_libraries)
endif()
if(DEMO_ENABLE_VULKAN)
  target_sources(demo_core PRIVATE
    ${vulkanmemoryallocator_SOURCE_DIR}/include/vk_mem_alloc.h)
endif()

target_link_libraries(demo_core PUBLIC volk)
target_link_libraries(mgif_rendering
  PUBLIC
    mgif_gltf_source
    glm
    tinygltf
    meshoptimizer
)
if(DEMO_ENABLE_VULKAN)
  target_link_libraries(demo_core PUBLIC volk Vulkan::Vulkan)
endif()

if(NOT ANDROID)
  target_compile_definitions(mgif_rendering PUBLIC
    MGIF_ENABLE_SCENE_TRANSACTIONS=1)
  target_link_libraries(mgif_rendering PUBLIC
    scene_change_capture_runtime
    scene_runtime_mapping_runtime
    renderer_scene_transaction)
  target_link_libraries(mgif_rendering PUBLIC editor_overlay_rhi_runtime)
endif()

if(ANDROID)
  target_link_libraries(mgif_rendering PUBLIC scene_runtime_mapping_runtime)
  target_link_libraries(demo_core PUBLIC android log native_app_glue)
else()
  target_link_libraries(demo_core PUBLIC SDL3::SDL3)
endif()

if(WIN32)
  target_link_libraries(demo_core PUBLIC winmm.lib)
  if(DEMO_ENABLE_D3D12)
    target_link_libraries(demo_core PUBLIC d3d12.lib dxgi.lib dxguid.lib)
  endif()
endif()

# Only window hosts that provide a screen overlay need the ImGui implementation.
add_library(mgif_imgui_overlay STATIC
  render/ImGuiRhiRenderer.h
  render/ImguiAxis.h
  render/rt/ui/IntroHybridUI.h
  render/ImGuiRhiRenderer.cpp
  render/ImguiAxis.cpp
  render/passes/ImGuiDebugOverlay.cpp
  render/rt/ui/IntroHybridUI.cpp)
target_link_libraries(mgif_imgui_overlay PUBLIC demo_core imgui_demo)
if(APPLE AND DEMO_ENABLE_METAL4 AND USE_SLANG)
  target_compile_definitions(mgif_imgui_overlay PRIVATE DEMO_HAS_EMBEDDED_METAL_SHADERS=1)
  if(TARGET demo_metal_shader_libraries)
    add_dependencies(mgif_imgui_overlay demo_metal_shader_libraries)
  endif()
endif()
target_include_directories(mgif_imgui_overlay PUBLIC
  "${imgui_SOURCE_DIR}" "${imgui_SOURCE_DIR}/backends")
if(NOT ANDROID)
  target_link_libraries(mgif_editor_host INTERFACE mgif_imgui_overlay)
endif()

# Compile host methods with the same replay flags as each executable.
set(MGIF_APP_HOST_SOURCES
  app/ScriptedAutomation.cpp
  app/AutomationCapture.cpp
  app/CameraNavigation.cpp
  app/DebugPanels.cpp
)

if(ANDROID)
  add_library(DemoAndroid SHARED app/AndroidNativeApp.cpp)
  target_link_libraries(DemoAndroid PRIVATE mgif_imgui_overlay)
elseif(DEMO_PLATFORM_IOS)
  # Unique per-SDK target names keep Xcode schemes unambiguous when the macOS,
  # simulator, and device projects are joined in one MGIP.xcworkspace.
  if(DEMO_METAL_SDK STREQUAL "iphonesimulator")
    set(DEMO_IOS_APP_TARGET DemoIOSSimulator)
  else()
    set(DEMO_IOS_APP_TARGET DemoIOSDevice)
  endif()
  add_executable(${DEMO_IOS_APP_TARGET} MACOSX_BUNDLE
    app/MinimalLatestApp.cpp
    ${MGIF_APP_HOST_SOURCES}
    app/AutomationOptions.cpp
    app/editor/EditorTransactionPath.cpp
  )
  target_link_libraries(${DEMO_IOS_APP_TARGET} PRIVATE mgif_editor_host)
  set_target_properties(${DEMO_IOS_APP_TARGET} PROPERTIES
    MACOSX_BUNDLE_INFO_PLIST "${CMAKE_CURRENT_LIST_DIR}/app/ios/Info.plist.in"
    MACOSX_BUNDLE_BUNDLE_NAME "MGIP Demo"
    MACOSX_BUNDLE_GUI_IDENTIFIER "com.happyelements.mgip.demo"
    MACOSX_BUNDLE_BUNDLE_VERSION "1"
    MACOSX_BUNDLE_SHORT_VERSION_STRING "${PROJECT_VERSION}"
    XCODE_ATTRIBUTE_IPHONEOS_DEPLOYMENT_TARGET "${CMAKE_OSX_DEPLOYMENT_TARGET}"
    XCODE_ATTRIBUTE_PRODUCT_BUNDLE_IDENTIFIER "com.happyelements.mgip.demo"
    XCODE_ATTRIBUTE_TARGETED_DEVICE_FAMILY "1,2"
    XCODE_ATTRIBUTE_ENABLE_USER_SCRIPT_SANDBOXING "NO"
  )

  if(DEMO_METAL_SDK STREQUAL "iphonesimulator")
    set_target_properties(${DEMO_IOS_APP_TARGET} PROPERTIES
      XCODE_ATTRIBUTE_CODE_SIGNING_ALLOWED "YES"
      XCODE_ATTRIBUTE_CODE_SIGNING_REQUIRED "YES"
      XCODE_ATTRIBUTE_AD_HOC_CODE_SIGNING_ALLOWED "YES"
      XCODE_ATTRIBUTE_CODE_SIGN_IDENTITY "-"
    )
  endif()

  add_custom_command(TARGET ${DEMO_IOS_APP_TARGET} POST_BUILD
    COMMAND "${CMAKE_COMMAND}"
      "-DSOURCE_RESOURCES_DIR=${CMAKE_CURRENT_LIST_DIR}/resources"
      "-DBUNDLE_DIR=$<TARGET_BUNDLE_DIR:${DEMO_IOS_APP_TARGET}>"
      -P "${CMAKE_CURRENT_LIST_DIR}/cmake/CopyIOSBundleResources.cmake"
    COMMENT "Copying iOS scene resources into the application bundle"
    VERBATIM
  )
else()
  add_executable(Demo
    app/MinimalLatestApp.cpp
    ${MGIF_APP_HOST_SOURCES}
    app/AutomationOptions.cpp
    app/editor/EditorTransactionPath.cpp
  )
  target_link_libraries(Demo PRIVATE mgif_editor_host)
  add_executable(RenderHarness EXCLUDE_FROM_ALL tools/harness/RenderHarness.cpp)
  target_link_libraries(RenderHarness PRIVATE demo_core)
  if(APPLE AND DEMO_ENABLE_METAL4 AND USE_SLANG)
    # Retired experiments remain available as explicit targets only.
    add_executable(GPUHarness EXCLUDE_FROM_ALL tools/harness/GPUHarness.cpp)
    target_link_libraries(GPUHarness PRIVATE demo_core)
    add_dependencies(GPUHarness demo_metal_shader_libraries)
    target_compile_definitions(RenderHarness PRIVATE MGIF_HARNESS_METAL_BLIT=1)
    add_dependencies(RenderHarness demo_metal_shader_libraries)
  endif()
  if(DEMO_ENABLE_TRACY)
    target_link_libraries(Demo PRIVATE TracyClient)
  endif()
  if(WIN32 AND DEMO_ENABLE_D3D12)
    # D3D12SDKVersion/D3D12SDKPath must be exported by the executable: the loader reads them
    # from the entry point module, and nothing references them, so a static library would drop
    # them. Staging the runtime beside the binary happens here as well.
    target_sources(Demo PRIVATE rhi/d3d12/D3D12AgilitySDK.cpp)
    demo_apply_d3d12_agility(Demo)
    target_sources(RenderHarness PRIVATE rhi/d3d12/D3D12AgilitySDK.cpp)
    demo_apply_d3d12_agility(RenderHarness)
  endif()
endif()
# Keep the registry model runnable on desktop checkouts without the full editor test suite.
if(NOT ANDROID AND DEMO_RUNTIME_REGRESSION_TESTS)
  add_executable(ui_draw_packet_tests tests/render/ui_draw_packet.cpp)
  target_link_libraries(ui_draw_packet_tests PRIVATE mgif_imgui_overlay)
  add_executable(runtime_host_contract_tests tests/render/runtime_host_contract.cpp)
  target_link_libraries(runtime_host_contract_tests PRIVATE demo_core)
  add_executable(runtime_gltf_source_tests tests/render/runtime_gltf_source.cpp)
  target_link_libraries(runtime_gltf_source_tests PRIVATE mgif_gltf_source)
  add_executable(runtime_scene_update_tests tests/render/runtime_scene_update.cpp)
  target_link_libraries(runtime_scene_update_tests PRIVATE demo_core)
  add_executable(renderer_selection_tests tests/render/renderer_selection.cpp)
  target_link_libraries(renderer_selection_tests PRIVATE demo_core)
  add_executable(pass_execution_tests tests/render/pass_execution.cpp)
  target_link_libraries(pass_execution_tests PRIVATE demo_core)
  add_executable(frame_history_tests tests/render/frame_history.cpp)
  target_link_libraries(frame_history_tests PRIVATE demo_core)
  # Standalone regression targets can run without the optional editor suite.
  enable_testing()
  add_test(NAME ui_draw_packet COMMAND ui_draw_packet_tests)
  add_test(NAME runtime_host_contract COMMAND runtime_host_contract_tests)
  add_test(NAME runtime_gltf_source COMMAND runtime_gltf_source_tests
    "${CMAKE_CURRENT_LIST_DIR}/tests/assets/runtime_minimal.gltf")
  add_test(NAME runtime_scene_update COMMAND runtime_scene_update_tests)
  add_test(NAME renderer_selection COMMAND renderer_selection_tests)
  add_test(NAME pass_execution COMMAND pass_execution_tests)
  add_test(NAME frame_history COMMAND frame_history_tests)
  add_executable(sm01_frame_context_tests tests/render/sm01_frame_context.cpp)
  target_link_libraries(sm01_frame_context_tests PRIVATE demo_core)
  add_executable(sm01_headless_compute_tests tests/render/sm01_headless_compute.cpp)
  target_link_libraries(sm01_headless_compute_tests PRIVATE demo_core)
  add_executable(sm01_offscreen_graphics_tests tests/render/sm01_offscreen_graphics.cpp)
  target_link_libraries(sm01_offscreen_graphics_tests PRIVATE demo_core)
  add_executable(sm01_present_failure_tests tests/render/sm01_present_failure.cpp)
  target_link_libraries(sm01_present_failure_tests PRIVATE demo_core)
  add_executable(sm01_presentation_optional_tests tests/render/sm01_presentation_optional.cpp)
  target_link_libraries(sm01_presentation_optional_tests PRIVATE demo_core)
  add_executable(sm01_runtime_ownership_tests tests/render/sm01_runtime_ownership.cpp)
  target_link_libraries(sm01_runtime_ownership_tests PRIVATE demo_core)
  add_executable(sm01_transient_slots_tests tests/render/sm01_transient_slots.cpp)
  target_link_libraries(sm01_transient_slots_tests PRIVATE demo_core)
  add_executable(sm01_upload_retirement_tests tests/render/sm01_upload_retirement.cpp)
  target_link_libraries(sm01_upload_retirement_tests PRIVATE demo_core)
  if(DEMO_ENABLE_VULKAN)
    foreach(case IN ITEMS frame_context headless_compute offscreen_graphics present_failure
                          presentation_optional runtime_ownership transient_slots upload_retirement)
      add_test(NAME sm01_${case} COMMAND sm01_${case}_tests)
      set_tests_properties(sm01_${case} PROPERTIES LABELS "vulkan" TIMEOUT 90)
    endforeach()
  endif()
  add_custom_target(runtime_regression_tests DEPENDS
    ui_draw_packet_tests
    runtime_gltf_source_tests
    runtime_host_contract_tests
    runtime_scene_update_tests
    renderer_selection_tests
    pass_execution_tests
    frame_history_tests
    sm01_frame_context_tests
    sm01_headless_compute_tests
    sm01_offscreen_graphics_tests
    sm01_present_failure_tests
    sm01_presentation_optional_tests
    sm01_runtime_ownership_tests
    sm01_transient_slots_tests
    sm01_upload_retirement_tests
  )
endif()

if(NOT ANDROID AND NOT DEMO_PLATFORM_IOS)
  add_executable(gpu_scene_registry_model_tests tests/gpu_scene_registry_model_tests.cpp)
  target_link_libraries(gpu_scene_registry_model_tests PRIVATE demo_core)
  if(TARGET runtime_regression_tests)
    add_dependencies(runtime_regression_tests gpu_scene_registry_model_tests)
  endif()
  if(BUILD_TESTING OR DEMO_RUNTIME_REGRESSION_TESTS)
    add_test(NAME gpu_scene_registry_model COMMAND gpu_scene_registry_model_tests)
  else()
    set_target_properties(gpu_scene_registry_model_tests PROPERTIES EXCLUDE_FROM_ALL TRUE)
  endif()
endif()
if(BUILD_TESTING AND NOT ANDROID)
  add_executable(editor_ui_live_replay_acceptance
    app/editor/EditorUiLiveReplayMain.cpp
    ${MGIF_APP_HOST_SOURCES}
    app/editor/EditorTransactionPath.cpp)
  target_compile_features(editor_ui_live_replay_acceptance PRIVATE cxx_std_20)
  target_compile_definitions(editor_ui_live_replay_acceptance PRIVATE
    MGIF_EDITOR_LIVE_REPLAY=1
    MGIF_SOURCE_DIR="${CMAKE_CURRENT_LIST_DIR}")
  target_link_libraries(editor_ui_live_replay_acceptance PRIVATE
    mgif_editor_host
    editor_test_driver)
  set_target_properties(editor_ui_live_replay_acceptance PROPERTIES
    OUTPUT_NAME editor_ui_live_replay)
  add_custom_target(editor_ui_live_replay
    DEPENDS editor_ui_live_replay_acceptance)

  if(WIN32)
  add_library(editor_ui_os_replay_host STATIC
    app/editor/EditorUiOsReplayHost.h
    app/editor/EditorUiOsReplayHost.cpp)
  target_compile_features(editor_ui_os_replay_host PUBLIC cxx_std_20)
  target_include_directories(editor_ui_os_replay_host PUBLIC
    "${CMAKE_CURRENT_LIST_DIR}")
  target_link_libraries(editor_ui_os_replay_host PUBLIC
    mgif_editor_host
    editor_ui_os_replay_runtime
    editor_ui_os_replay_cli)

  add_executable(editor_ui_os_replay_acceptance
    app/editor/EditorUiOsReplayMain.cpp
    ${MGIF_APP_HOST_SOURCES}
    app/editor/EditorTransactionPath.cpp)
  target_compile_features(editor_ui_os_replay_acceptance PRIVATE cxx_std_20)
  target_compile_definitions(editor_ui_os_replay_acceptance PRIVATE
    MGIF_EDITOR_OS_REPLAY=1
    MGIF_SOURCE_DIR="${CMAKE_CURRENT_LIST_DIR}")
  target_link_libraries(editor_ui_os_replay_acceptance PRIVATE
    mgif_editor_host
    editor_ui_os_replay_plan
    editor_ui_os_replay_runtime
    editor_ui_os_replay_cli
    editor_ui_os_replay_host)
  set_target_properties(editor_ui_os_replay_acceptance PROPERTIES
    OUTPUT_NAME editor_ui_os_replay)
  add_custom_target(editor_ui_os_replay
    DEPENDS editor_ui_os_replay_acceptance)
  endif()
endif()
if(BUILD_TESTING AND NOT ANDROID)
  add_executable(editor_renderer_integration_tests
    tests/editor/editor_renderer_integration_tests.cpp
  )
  target_link_libraries(editor_renderer_integration_tests PRIVATE mgif_editor_host)
  add_test(NAME scene_editor.renderer_integration
    COMMAND editor_renderer_integration_tests)
  add_dependencies(scene_editor_tests editor_renderer_integration_tests)

  add_executable(flax_gi_debug_model_tests
    tests/flax_gi_debug_model_tests.cpp
  )
  target_include_directories(flax_gi_debug_model_tests PRIVATE "${CMAKE_CURRENT_LIST_DIR}")
  add_test(NAME flax_gi_debug_model COMMAND flax_gi_debug_model_tests)

  add_executable(scene_import_defaults_tests
    tests/scene_import_defaults_tests.cpp
  )
  target_link_libraries(scene_import_defaults_tests PRIVATE demo_core)
  add_test(NAME scene_import_defaults COMMAND scene_import_defaults_tests)

  add_executable(imgui_rhi_contract_tests
    tests/imgui_rhi_contract_tests.cpp
  )
  target_include_directories(imgui_rhi_contract_tests PRIVATE "${CMAKE_CURRENT_LIST_DIR}")
  add_test(NAME imgui_rhi_contract COMMAND imgui_rhi_contract_tests)

  add_executable(mesh_sdf_quality_tests
    tests/mesh_sdf_quality_tests.cpp
  )
  target_link_libraries(mesh_sdf_quality_tests PRIVATE glm)
  target_include_directories(mesh_sdf_quality_tests PRIVATE "${CMAKE_CURRENT_LIST_DIR}")
  add_test(NAME mesh_sdf_quality COMMAND mesh_sdf_quality_tests)

  add_executable(csm_shadow_stability_tests
    tests/csm_shadow_stability_tests.cpp
  )
  target_link_libraries(csm_shadow_stability_tests PRIVATE demo_core)
  add_test(NAME csm_shadow_stability COMMAND csm_shadow_stability_tests)

  add_executable(gpu_visibility_depth_model_tests
    tests/gpu_visibility_depth_model_tests.cpp
  )
  add_test(NAME gpu_visibility_depth_model COMMAND gpu_visibility_depth_model_tests)

  add_executable(rhi_public_contract_tests
    tests/rhi_public_contract_tests.cpp
  )
  target_include_directories(rhi_public_contract_tests PRIVATE "${CMAKE_CURRENT_LIST_DIR}")
  add_test(NAME rhi_public_contract COMMAND rhi_public_contract_tests)

  add_executable(vulkan_conversion_tests
    tests/vulkan_conversion_tests.cpp
  )
  target_link_libraries(vulkan_conversion_tests PRIVATE demo_core)
  add_test(NAME vulkan_conversion COMMAND vulkan_conversion_tests)

  add_executable(vulkan_command_buffer_handle_tests
    tests/rhi/vulkan_command_buffer_handle_tests.cpp
  )
  target_link_libraries(vulkan_command_buffer_handle_tests PRIVATE demo_core)
  add_test(NAME vulkan_command_buffer_handles COMMAND vulkan_command_buffer_handle_tests)

  add_executable(vulkan_allocation_failure_tests
    tests/rhi/vulkan_allocation_failure_tests.cpp
  )
  target_link_libraries(vulkan_allocation_failure_tests PRIVATE demo_core)
  add_test(NAME vulkan_allocation_failures COMMAND vulkan_allocation_failure_tests)

  add_executable(rhi_backend_factory_tests
    tests/rhi_backend_factory_tests.cpp
  )
  target_link_libraries(rhi_backend_factory_tests PRIVATE demo_core)
  add_test(NAME rhi_backend_factory COMMAND rhi_backend_factory_tests)

  add_dependencies(scene_editor_p0_scaffold
    flax_gi_debug_model_tests
    scene_import_defaults_tests
    imgui_rhi_contract_tests
    mesh_sdf_quality_tests
    gpu_scene_registry_model_tests
    csm_shadow_stability_tests
    gpu_visibility_depth_model_tests
    rhi_public_contract_tests
    vulkan_conversion_tests
    vulkan_command_buffer_handle_tests
    vulkan_allocation_failure_tests
    rhi_backend_factory_tests
  )
  add_test(NAME metal4_source_contract
    COMMAND "${CMAKE_COMMAND}"
      "-DSOURCE_ROOT=${CMAKE_CURRENT_LIST_DIR}"
      -P "${CMAKE_CURRENT_LIST_DIR}/tests/metal4_source_contract.cmake")

  if(APPLE AND DEMO_ENABLE_METAL4)
    add_executable(metal4_validation_smoke_tests
      tests/metal4_validation_smoke_tests.cpp
      "${DEMO_METAL4_VALIDATION_SHADER_HEADER}")
    target_link_libraries(metal4_validation_smoke_tests PRIVATE demo_core)
    demo_configure_metal4_target(metal4_validation_smoke_tests)
    add_test(NAME metal4_validation_smoke COMMAND metal4_validation_smoke_tests)
    set_tests_properties(metal4_validation_smoke PROPERTIES SKIP_RETURN_CODE 77)
  endif()

  if(WIN32 AND DEMO_ENABLE_D3D12)
    add_executable(d3d12_device_smoke_tests
      tests/d3d12_device_smoke_tests.cpp
    )
    target_link_libraries(d3d12_device_smoke_tests PRIVATE demo_core)
    add_test(NAME d3d12_device_smoke COMMAND d3d12_device_smoke_tests)
    set_tests_properties(d3d12_device_smoke PROPERTIES SKIP_RETURN_CODE 77)

    add_executable(d3d12_clear_present_tests
      tests/d3d12_clear_present_tests.cpp
    )
    target_link_libraries(d3d12_clear_present_tests PRIVATE demo_core)
    add_test(NAME d3d12_clear_present COMMAND d3d12_clear_present_tests)

    add_dependencies(scene_editor_p0_scaffold
      d3d12_device_smoke_tests
      d3d12_clear_present_tests
    )
  endif()
endif()

if(WIN32 AND NOT ANDROID)
add_executable(texture_converter  
  tools/texture_converter.cpp
)

set(NVTT_ROOT "C:/Program Files/NVIDIA Corporation/NVIDIA Texture Tools" CACHE PATH "Path to the NVIDIA Texture Tools install root")
set(NVTT_INCLUDE_DIR "${NVTT_ROOT}/include")
set(NVTT_LIBRARY "${NVTT_ROOT}/lib/x64-v142/nvtt30205.lib")    
set(NVTT_DLL "${NVTT_ROOT}/nvtt30205.dll")

if(NOT EXISTS "${NVTT_INCLUDE_DIR}/nvtt/nvtt.h")
  message(FATAL_ERROR "NVTT headers were not found under ${NVTT_INCLUDE_DIR}")
endif()

if(NOT EXISTS "${NVTT_LIBRARY}")
  message(FATAL_ERROR "NVTT import library was not found at ${NVTT_LIBRARY}")
endif()
if(NOT EXISTS "${NVTT_DLL}")
  message(FATAL_ERROR "NVTT runtime DLL was not found at ${NVTT_DLL}")
endif()

target_compile_definitions(texture_converter PRIVATE NVTT_SHARED=1)
target_include_directories(texture_converter PRIVATE
  ${CMAKE_CURRENT_BINARY_DIR}
  ${volk_SOURCE_DIR}
  ${NVTT_INCLUDE_DIR}
)
target_link_libraries(texture_converter PRIVATE "${NVTT_LIBRARY}")

add_custom_command(TARGET texture_converter POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
          "${NVTT_DLL}"
          "$<TARGET_FILE_DIR:texture_converter>/nvtt30205.dll"
)
endif()

# --- Offline Mesh SDF baker (DDGI Wave D1-1) ---
# Pure-CPU asset tool: no RHI/Vulkan/NVTT dependency.
# Not a Demo dependency — built separately via the sdf_baker target.
add_executable(sdf_baker
  tools/sdf_baker/main.cpp
  tools/sdf_baker/SDFBaker.cpp
  tools/sdf_baker/SDFBaker.h
)
target_link_libraries(sdf_baker PRIVATE glm tinygltf)

set(COMPRESS_TEXTURES_SCRIPT_TEMPLATE [=[@echo off
setlocal
set "SCRIPT_DIR=%~dp0"
if "%SCRIPT_DIR:~-1%"=="\" set "SCRIPT_DIR=%SCRIPT_DIR:~0,-1%"
set "CONVERTER=%SCRIPT_DIR%\..\texture_converter.exe"
if not exist "%CONVERTER%" (
  echo texture_converter.exe was not found next to the Demo executable.
  exit /b 1
)
"%CONVERTER%" "%SCRIPT_DIR%" "%SCRIPT_DIR%"
]=])
string(CONFIGURE "${COMPRESS_TEXTURES_SCRIPT_TEMPLATE}" COMPRESS_TEXTURES_SCRIPT @ONLY)
set(COMPRESS_RESOURCES_BC7_SCRIPT_SOURCE "${CMAKE_CURRENT_LIST_DIR}/tools/compress_resources_bc7_ktx2.cmd")
set(COMPRESS_RESOURCES_ASTC_SCRIPT_SOURCE "${CMAKE_CURRENT_LIST_DIR}/tools/compress_resources_astc_ktx2.cmd")
set(CONVERT_DDS_BC7_SCRIPT_SOURCE "${CMAKE_CURRENT_LIST_DIR}/tools/convert_dds_to_bc7_ktx2.cmd")

#====================================================================================
# RESOURCE PREP - Copy resources and generate a manual texture conversion script
#====================================================================================
set(DEMO_RESOURCES_SOURCE_DIR "${CMAKE_CURRENT_LIST_DIR}/resources")
# Desktop-only resource prep; the iOS bundle uses CopyIOSBundleResources.cmake.
if(TARGET Demo)
set(DEMO_RESOURCES_OUTPUT_DIR "$<TARGET_FILE_DIR:Demo>/resources")

file(GENERATE
  OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/compress_textures_$<CONFIG>.cmd"
  CONTENT "${COMPRESS_TEXTURES_SCRIPT}"
)

add_custom_target(copy_demo_resources
  COMMAND ${CMAKE_COMMAND} -E make_directory "${DEMO_RESOURCES_OUTPUT_DIR}"
  COMMAND ${CMAKE_COMMAND} -E copy_directory "${DEMO_RESOURCES_SOURCE_DIR}" "${DEMO_RESOURCES_OUTPUT_DIR}"
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
          "${CMAKE_CURRENT_BINARY_DIR}/compress_textures_$<CONFIG>.cmd"
          "${DEMO_RESOURCES_OUTPUT_DIR}/compress_textures.cmd"
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
          "${COMPRESS_RESOURCES_BC7_SCRIPT_SOURCE}"
          "$<TARGET_FILE_DIR:Demo>/compress_resources_bc7_ktx2.cmd"
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
          "${COMPRESS_RESOURCES_ASTC_SCRIPT_SOURCE}"
          "$<TARGET_FILE_DIR:Demo>/compress_resources_astc_ktx2.cmd"
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
          "${CONVERT_DDS_BC7_SCRIPT_SOURCE}"
          "$<TARGET_FILE_DIR:Demo>/convert_dds_to_bc7_ktx2.cmd"
  COMMENT "Copying resources to build directory..."
)

if(WIN32)
  add_dependencies(Demo texture_converter copy_demo_resources)
else()
  add_dependencies(Demo copy_demo_resources)
endif()
endif() # TARGET Demo

# --- RHI Boundary Guard (VER-01) ---
find_package(Python3 REQUIRED COMPONENTS Interpreter)

add_custom_target(check_rhi_boundary
  COMMAND "${Python3_EXECUTABLE}"
          "${CMAKE_CURRENT_LIST_DIR}/tools/check_rhi_boundary.py"
          "--root" "${CMAKE_CURRENT_LIST_DIR}"
          "--baseline" "${CMAKE_CURRENT_LIST_DIR}/.rhi-boundary-baseline.json"
          "--allowlist" "${CMAKE_CURRENT_LIST_DIR}/.rhi-boundary-allow"
  WORKING_DIRECTORY "${CMAKE_CURRENT_LIST_DIR}"
  COMMENT "Running RHI boundary guard..."
  VERBATIM
)

# --- D-11: Promote boundary guard to default build dependency (Phase 7 freeze) ---
# check_rhi_boundary runs on every 'cmake --build ... --target Demo' invocation.
# Disable with -DDEMO_SKIP_BOUNDARY_CHECK=ON for inner-loop speed.
# SEQUENCING: This wiring is safe only after .rhi-boundary-baseline.json is zeroed
#             (Phase 7 Plan 02). Do not enable earlier — wedges builds during Phases 2-6.
option(DEMO_SKIP_BOUNDARY_CHECK "Skip RHI boundary guard during normal builds (for inner-loop speed; not for acceptance gate)" OFF)
if(NOT DEMO_SKIP_BOUNDARY_CHECK)
  if(TARGET Demo)
    add_dependencies(Demo check_rhi_boundary)
  elseif(TARGET DemoIOSSimulator)
    add_dependencies(DemoIOSSimulator check_rhi_boundary)
  elseif(TARGET DemoIOSDevice)
    add_dependencies(DemoIOSDevice check_rhi_boundary)
  endif()
endif()
if(TARGET editor_ui_os_replay_acceptance)
  add_dependencies(editor_ui_os_replay_acceptance
    texture_converter
    copy_demo_resources
    check_rhi_boundary)
endif()

# P6 desktop ownership is appended after every frozen custom-command line so
# the existing dependency-effect identity remains byte-position stable.
if(NOT ANDROID)
  target_sources(desktop_scene_editor_ui PRIVATE
    app/editor/SceneSelection.h
    app/editor/SceneSelection.cpp
    app/editor/MaterialClipboardCodec.h
    app/editor/MaterialClipboardCodec.cpp
    app/editor/ImGuiClipboardAdapter.h
    app/editor/ImGuiClipboardAdapter.cpp)
  add_library(editor_picking_runtime STATIC
    scene/editor/include/mgif/scene_editor/SceneRenderOccurrenceMapping.h
    scene/editor/SceneRenderOccurrenceMapping.cpp
    render/editor/ScenePicking.h
    render/editor/ScenePicking.cpp
    render/passes/EditorPickingPass.h
    render/passes/EditorPickingPass.cpp)
  target_include_directories(editor_picking_runtime PUBLIC
    "${CMAKE_CURRENT_LIST_DIR}"
    "${CMAKE_CURRENT_LIST_DIR}/scene/editor/include")
  target_compile_features(editor_picking_runtime PUBLIC cxx_std_20)
  target_link_libraries(mgif_rendering PUBLIC editor_picking_runtime)
  if(BUILD_TESTING)
    add_executable(editor_selection_picking_integration_tests
      tests/editor/editor_selection_picking_integration_tests.cpp)
    target_compile_definitions(editor_selection_picking_integration_tests PRIVATE
      MGIF_TEST_SOURCE_DIR="${CMAKE_CURRENT_LIST_DIR}")
    target_link_libraries(editor_selection_picking_integration_tests PRIVATE
      mgif_editor_host editor_picking_runtime editor_input_router_runtime)
    add_test(NAME scene_editor.selection_picking_integration
      COMMAND editor_selection_picking_integration_tests)
    add_dependencies(scene_editor_tests
      editor_selection_picking_integration_tests)

    add_executable(editor_gizmo_integration_tests
      tests/editor/editor_gizmo_integration_tests.cpp)
    target_compile_definitions(editor_gizmo_integration_tests PRIVATE
      MGIF_TEST_SOURCE_DIR="${CMAKE_CURRENT_LIST_DIR}")
    target_include_directories(editor_gizmo_integration_tests PRIVATE
      "${CMAKE_CURRENT_LIST_DIR}"
      "${CMAKE_CURRENT_LIST_DIR}/scene/editor/include")
    target_link_libraries(editor_gizmo_integration_tests PRIVATE
      mgif_editor_host
      editor_gizmo_overlay_runtime
      editor_overlay_rhi_runtime
      editor_input_router_runtime)
    add_test(NAME scene_editor.gizmo_integration
      COMMAND editor_gizmo_integration_tests)
    set_tests_properties(scene_editor.gizmo_integration PROPERTIES
      LABELS "scene-editor-p7-overlay")
    add_dependencies(scene_editor_tests editor_gizmo_integration_tests)
  endif()
endif()

# Targets created before the directory-wide MSVC /utf-8 option above never
# received it, because add_compile_options() only reaches targets defined after
# the call. Such a target reads UTF-8 sources through the OEM code page, and on
# a CP936 host one multi-byte comment swallows the following declaration:
# loader/GltfLoader.cpp lost readTinyGltfInt for p2_projection_cpu_tests,
# scene_editor_scene_commands_tests and scene_editor_p3_regression_tests while
# demo_core compiled the same translation unit cleanly. The repair is applied
# here, after every frozen add_custom_target/add_custom_command line anchor, so
# no approved CMake effect changes position.
get_property(MGIF_CHARSET_TARGETS DIRECTORY PROPERTY BUILDSYSTEM_TARGETS)
foreach(MGIF_CHARSET_TARGET IN LISTS MGIF_CHARSET_TARGETS)
  get_target_property(MGIF_CHARSET_ALIAS ${MGIF_CHARSET_TARGET} ALIASED_TARGET)
  get_target_property(MGIF_CHARSET_IMPORTED ${MGIF_CHARSET_TARGET} IMPORTED)
  get_target_property(MGIF_CHARSET_TYPE ${MGIF_CHARSET_TARGET} TYPE)
  get_target_property(MGIF_CHARSET_OPTIONS ${MGIF_CHARSET_TARGET} COMPILE_OPTIONS)
  if(MSVC AND NOT MGIF_CHARSET_ALIAS AND NOT MGIF_CHARSET_IMPORTED
     AND MGIF_CHARSET_TYPE MATCHES "^(STATIC_LIBRARY|SHARED_LIBRARY|OBJECT_LIBRARY|MODULE_LIBRARY|EXECUTABLE)$"
     AND NOT MGIF_CHARSET_OPTIONS MATCHES "/utf-8")
    target_compile_options(${MGIF_CHARSET_TARGET} PRIVATE /utf-8)
  endif()
endforeach()

# Keep production scene-editor implementation libraries visible for dependency
# navigation, but separate them from optional test targets in IDE generators.
foreach(MGIF_SCENE_EDITOR_RUNTIME_TARGET IN ITEMS
    scene_change_contract
    scene_editor_document
    scene_editor_core
    scene_change_capture_runtime
    scene_runtime_mapping_runtime
    scene_editor_interaction_contract
    scene_compactor_runtime
    scene_merger_runtime
    renderer_scene_transaction
    animation_playback_runtime
    editor_overlay_runtime
    editor_gizmo_overlay_runtime
    editor_overlay_rhi_runtime
    editor_input_router_runtime
    editor_picking_runtime
    desktop_scene_editor_ui)
  if(TARGET ${MGIF_SCENE_EDITOR_RUNTIME_TARGET})
    set_target_properties(${MGIF_SCENE_EDITOR_RUNTIME_TARGET} PROPERTIES
      FOLDER "Runtime/Scene Editor")
  endif()
endforeach()
if(TARGET scene_editor_dependency_preflight)
  set_target_properties(scene_editor_dependency_preflight PROPERTIES
    FOLDER "Validation")
endif()

# Resource paths are relative to the runtime directory populated by
# copy_demo_resources (Debug/Release for the Visual Studio generator).
if(TARGET Demo AND WIN32)
  set_target_properties(Demo PROPERTIES
    VS_DEBUGGER_WORKING_DIRECTORY "$<TARGET_FILE_DIR:Demo>")
endif()

# Literal top-level EOF scheduling is part of the forward-coverage contract.
# The bounded drain yields to any calls that were deferred earlier (including
# calls they enqueue) and seals the final target census only after it stabilizes.
# Editor hosts may consume the runtime, never the other way around.
function(mgif_check_runtime_scene_links root)
  set(pending "${root}")
  set(visited)
  set(editor_targets imgui_demo mgif_imgui_overlay mgif_editor_host desktop_scene_editor_ui scene_editor_core
    scene_editor_document scene_mapping_validation editor_gizmo_overlay_runtime
    editor_input_router_runtime editor_overlay_runtime)
  if(root STREQUAL "mgif_rendering")
    list(APPEND editor_targets SDL3::SDL3 SDL3-shared SDL3-static native_app_glue demo_core)
  endif()
  while(pending)
    list(POP_FRONT pending current)
    if(current IN_LIST visited OR NOT TARGET "${current}")
      continue()
    endif()
    list(APPEND visited "${current}")
    if(current IN_LIST editor_targets)
      message(FATAL_ERROR "${root} depends on excluded target ${current}")
    endif()
    foreach(property LINK_LIBRARIES INTERFACE_LINK_LIBRARIES)
      get_target_property(edges "${current}" "${property}")
      foreach(edge IN LISTS edges)
        if(edge MATCHES "^[$]<LINK_ONLY:([^>]+)>$")
          set(edge "${CMAKE_MATCH_1}")
        endif()
        if(TARGET "${edge}")
          get_target_property(real_target "${edge}" NAME)
          list(APPEND pending "${real_target}")
        endif()
      endforeach()
    endforeach()
  endwhile()
endfunction()
cmake_language(DEFER CALL mgif_check_runtime_scene_links mgif_rendering)
cmake_language(DEFER CALL mgif_check_runtime_scene_links demo_core)
cmake_language(DEFER CALL mgif_editor_dependency_tail_drain)
