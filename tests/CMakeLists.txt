add_executable(dc_tests
    test_clocksync.cpp
    test_codec.cpp
    test_control.cpp
    test_fx.cpp
    test_integration.cpp
    test_lanmedia.cpp
    test_mediaclient.cpp
    test_mixd_player.cpp
    test_meter.cpp
    test_mixd.cpp
    test_mixd_lan.cpp
    test_mixd_io.cpp
    test_param_store.cpp
    test_param_tree.cpp
    test_profile.cpp
    test_recorder_sampler.cpp
    test_routing.cpp
    test_schema.cpp
    test_shm.cpp
    test_tray.cpp
    test_vcam.cpp
    test_video.cpp
)
target_link_libraries(dc_tests PRIVATE dc::protocol dc::control dc::shmaudio dc::clocksync dc::lanmedia dc::mock_engine dc::mixd_core dc::mediaclient_fake dc::tray_core dc_vcam_headers Catch2::Catch2WithMain)
dc_apply_options(dc_tests)
if(TARGET capd_core)
    target_sources(dc_tests PRIVATE test_capd.cpp test_capd_video.cpp test_capd_lan.cpp)
    target_link_libraries(dc_tests PRIVATE capd_core)
endif()

include(Catch)
catch_discover_tests(dc_tests)

if(DC_BUILD_TOOLS)
    add_test(NAME schema_doc_up_to_date
        COMMAND ${CMAKE_COMMAND} -DDC_CLI=$<TARGET_FILE:dc-cli> -DDOC=${PROJECT_SOURCE_DIR}/docs/spec/protocol-params.md
                -P ${PROJECT_SOURCE_DIR}/cmake/CheckSchemaDoc.cmake)
endif()

if(DC_HAVE_QT AND TARGET dc::ui_core)
    add_subdirectory(ui)
endif()
