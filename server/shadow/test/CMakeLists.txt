# Modified by the Console RDP project, 2026.
set(MODULE_NAME "TestShadow")
set(MODULE_PREFIX "TEST_SHADOW")

disable_warnings_for_directory(${CMAKE_CURRENT_BINARY_DIR})

set(${MODULE_PREFIX}_DRIVER ${MODULE_NAME}.c)

set(${MODULE_PREFIX}_TESTS
    TestShadowCaptureCompare.c
    TestShadowCaptureGeometry.c
    TestShadowClipRange.c
    TestShadowCodecOptions.c
    TestShadowInputSync.c
    TestShadowInputKeys.c
    TestShadowPlayback.c
    TestShadowMonitorLayout.c
    TestShadowServerOptions.c
    TestShadowWdsPort.c
    TestShadowBindAddress.c
)

if(WIN32)
  list(APPEND ${MODULE_PREFIX}_TESTS TestShadowClipBacking.c)
endif()

if(WITH_GFX_AZURE)
  list(APPEND ${MODULE_PREFIX}_TESTS TestShadowEncoderHevc.c)
endif()
if(BUILD_TESTING_INTERNAL AND EXPORT_ALL_SYMBOLS)
  list(APPEND ${MODULE_PREFIX}_TESTS TestShadowPerformance.c TestShadowScheduler.c TestShadowPen.c)
endif()
if(BUILD_TESTING_INTERNAL AND EXPORT_ALL_SYMBOLS AND CHANNEL_RDPSND_SERVER AND NOT WIN32)
  list(APPEND ${MODULE_PREFIX}_TESTS TestShadowAudio.c)
endif()

create_test_sourcelist(${MODULE_PREFIX}_SRCS ${${MODULE_PREFIX}_DRIVER} ${${MODULE_PREFIX}_TESTS})

# the bind-address parser is private to the library: its file is built in
add_executable(${MODULE_NAME} ${${MODULE_PREFIX}_SRCS} ../shadow_bind.c)

target_link_libraries(${MODULE_NAME} PRIVATE freerdp-shadow freerdp-server freerdp winpr)

set_target_properties(${MODULE_NAME} PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${TESTING_OUTPUT_DIRECTORY}")

foreach(test ${${MODULE_PREFIX}_TESTS})
  get_filename_component(TestName ${test} NAME_WE)
  add_test(NAME ${TestName} COMMAND ${MODULE_NAME} ${TestName})
endforeach()

set_property(TARGET ${MODULE_NAME} PROPERTY FOLDER "Server/shadow/Test")

if(TARGET TestShadowX11Layout)
  add_dependencies(TestShadow TestShadowX11Layout)
endif()
