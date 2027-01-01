# The media client's local API (127.0.0.1 only): listings, thumbnails and file bytes for mixd and capd.
add_library(dc_mediaclient
    src/byte_source.cpp
    src/http.cpp
    src/json.cpp
    src/media_client.cpp
)
add_library(dc::mediaclient ALIAS dc_mediaclient)
target_include_directories(dc_mediaclient PUBLIC include)
target_link_libraries(dc_mediaclient PUBLIC dc_asio)
if(WIN32)
    target_sources(dc_mediaclient PRIVATE src/mf_byte_stream.cpp)
    target_link_libraries(dc_mediaclient PUBLIC mfplat mfuuid)
endif()
dc_apply_options(dc_mediaclient)

# The stand-in server for the tests.
add_library(dc_mediaclient_fake STATIC src/fake_server.cpp)
add_library(dc::mediaclient_fake ALIAS dc_mediaclient_fake)
target_link_libraries(dc_mediaclient_fake PUBLIC dc::mediaclient)
dc_apply_options(dc_mediaclient_fake)
