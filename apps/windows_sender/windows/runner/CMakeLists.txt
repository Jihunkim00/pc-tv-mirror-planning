cmake_minimum_required(VERSION 3.14)
project(runner LANGUAGES CXX)

# Define the application target. To change its name, change BINARY_NAME in the
# top-level CMakeLists.txt, not the value here, or `flutter run` will no longer
# work.
#
# Any new source files that you add to the application should be added here.
add_executable(${BINARY_NAME} WIN32
  "flutter_window.cpp"
  "main.cpp"
  "mirror_native_bridge.cpp"
  "native/audio/aac_encoder.cpp"
  "native/audio/audio_endpoint_mute_controller.cpp"
  "native/audio/audio_device_enumerator.cpp"
  "native/audio/system_audio_loopback.cpp"
  "native/audio/wasapi_local_monitor_renderer.cpp"
  "native/capture/display_capture.cpp"
  "native/display/display_enumerator.cpp"
  "native/session/mirror_session.cpp"
  "native/transport/video_transport.cpp"
  "native/video/gpu_nv12_converter.cpp"
  "native/video/h264_encoder.cpp"
  "utils.cpp"
  "win32_window.cpp"
  "${FLUTTER_MANAGED_DIR}/generated_plugin_registrant.cc"
  "Runner.rc"
  "runner.exe.manifest"
)

# Apply the standard set of build settings. This can be removed for applications
# that need different build settings.
apply_standard_settings(${BINARY_NAME})

# Add preprocessor definitions for the build version.
target_compile_definitions(${BINARY_NAME} PRIVATE "FLUTTER_VERSION=\"${FLUTTER_VERSION}\"")
target_compile_definitions(${BINARY_NAME} PRIVATE "FLUTTER_VERSION_MAJOR=${FLUTTER_VERSION_MAJOR}")
target_compile_definitions(${BINARY_NAME} PRIVATE "FLUTTER_VERSION_MINOR=${FLUTTER_VERSION_MINOR}")
target_compile_definitions(${BINARY_NAME} PRIVATE "FLUTTER_VERSION_PATCH=${FLUTTER_VERSION_PATCH}")
target_compile_definitions(${BINARY_NAME} PRIVATE "FLUTTER_VERSION_BUILD=${FLUTTER_VERSION_BUILD}")

# Disable Windows macros that collide with C++ standard library functions.
target_compile_definitions(${BINARY_NAME} PRIVATE "NOMINMAX")

# Add dependency libraries and include directories. Add any application-specific
# dependencies here.
target_link_libraries(${BINARY_NAME} PRIVATE flutter flutter_wrapper_app)
target_link_libraries(${BINARY_NAME} PRIVATE "dwmapi.lib")
target_link_libraries(${BINARY_NAME} PRIVATE "ws2_32.lib")
target_link_libraries(${BINARY_NAME} PRIVATE "d3d11.lib")
target_link_libraries(${BINARY_NAME} PRIVATE "dxgi.lib")
target_link_libraries(${BINARY_NAME} PRIVATE "mf.lib")
target_link_libraries(${BINARY_NAME} PRIVATE "mfplat.lib")
target_link_libraries(${BINARY_NAME} PRIVATE "mfuuid.lib")
target_link_libraries(${BINARY_NAME} PRIVATE "wmcodecdspuuid.lib")
target_link_libraries(${BINARY_NAME} PRIVATE "ole32.lib")
target_link_libraries(${BINARY_NAME} PRIVATE "propsys.lib")
target_link_libraries(${BINARY_NAME} PRIVATE "ksuser.lib")
target_link_libraries(${BINARY_NAME} PRIVATE "windowsapp.lib")
target_include_directories(${BINARY_NAME} PRIVATE "${CMAKE_SOURCE_DIR}")
target_include_directories(${BINARY_NAME} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")

# Run the Flutter tool portions of the build. This must not be removed.
add_executable(cadence_limiter_test EXCLUDE_FROM_ALL
  "native/session/cadence_limiter_test.cpp"
)
add_executable(latest_frame_handoff_test EXCLUDE_FROM_ALL
  "native/capture/latest_frame_handoff_test.cpp"
)
add_executable(endpoint_mute_policy_test EXCLUDE_FROM_ALL
  "native/audio/endpoint_mute_policy_test.cpp"
)
target_include_directories(cadence_limiter_test PRIVATE ".")
target_include_directories(latest_frame_handoff_test PRIVATE ".")
target_include_directories(endpoint_mute_policy_test PRIVATE ".")
target_compile_features(latest_frame_handoff_test PRIVATE cxx_std_17)
target_compile_features(endpoint_mute_policy_test PRIVATE cxx_std_17)
add_dependencies(${BINARY_NAME} flutter_assemble)

add_executable(h264_encoder_test EXCLUDE_FROM_ALL
  "native/video/gpu_nv12_converter.cpp"
  "native/video/h264_encoder.cpp"
  "native/video/h264_encoder_test.cpp"
)
apply_standard_settings(h264_encoder_test)
target_compile_definitions(h264_encoder_test PRIVATE NOMINMAX PCTV_MIRROR_ENCODER_TEST)
target_include_directories(h264_encoder_test PRIVATE ".")
target_link_libraries(h264_encoder_test PRIVATE
  d3d11 dxgi mf mfplat mfuuid wmcodecdspuuid ole32 oleaut32 windowsapp
)
set_target_properties(h264_encoder_test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/native-tests"
)
