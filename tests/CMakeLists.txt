foreach(library_variant IN ITEMS shared static)
    add_executable(rtimvDictionaryTest_${library_variant} librtimv/rtimvDictionary_test.cpp)
    target_include_directories(rtimvDictionaryTest_${library_variant} PRIVATE ${CMAKE_SOURCE_DIR}/src/librtimv)
    target_link_libraries(rtimvDictionaryTest_${library_variant} PRIVATE rtimv-${library_variant} ${RTIMV_QT_PACKAGE}::Widgets)
    add_test(NAME rtimvDictionary_${library_variant} COMMAND rtimvDictionaryTest_${library_variant})
    set_tests_properties(rtimvDictionary_${library_variant} PROPERTIES TIMEOUT 10)
endforeach()

add_executable(rtimvCommandTest librtimv/rtimvCommand_test.cpp)
target_include_directories(rtimvCommandTest PRIVATE ${CMAKE_SOURCE_DIR}/src/librtimv ${CMAKE_SOURCE_DIR}/src/common)
target_link_libraries(rtimvCommandTest PRIVATE rtimv-shared ${RTIMV_QT_PACKAGE}::Widgets PkgConfig::MXLIB)
add_test(NAME rtimvCommand COMMAND rtimvCommandTest)
set_tests_properties(rtimvCommand PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen" TIMEOUT 10)

add_executable(rtimvFiltersMtfTest
               common/rtimvFilters_mtf_test.cpp
               ${CMAKE_SOURCE_DIR}/src/common/rtimvFilters.cpp)

target_include_directories(rtimvFiltersMtfTest PRIVATE ${CMAKE_SOURCE_DIR}/src/common)

target_link_libraries(rtimvFiltersMtfTest PRIVATE PkgConfig::MXLIB)

add_test(NAME rtimvFilters_mtf COMMAND rtimvFiltersMtfTest)

add_executable(rtimvBaseGlobalStatsTest common/rtimvBase_globalStats_test.cpp)
target_include_directories(rtimvBaseGlobalStatsTest PRIVATE ${CMAKE_SOURCE_DIR}/src/common)
target_link_libraries(rtimvBaseGlobalStatsTest PRIVATE commonlib rtimv-shared)
add_test(NAME rtimvBase_globalStats COMMAND rtimvBaseGlobalStatsTest)
set_tests_properties(rtimvBase_globalStats PROPERTIES TIMEOUT 30)

add_executable(rtimvFitsDimensionsTest common/rtimvFitsDimensions_test.cpp)
target_include_directories(rtimvFitsDimensionsTest PRIVATE ${CMAKE_SOURCE_DIR}/src/common)
target_link_libraries(rtimvFitsDimensionsTest PRIVATE commonlib rtimv-shared)
add_test(NAME rtimvFitsDimensions COMMAND rtimvFitsDimensionsTest)
set_tests_properties(rtimvFitsDimensions PROPERTIES TIMEOUT 10)

set(globalStatsGuiSources gui/rtimvGlobalStats_gui_test.cpp
                        ${CMAKE_SOURCE_DIR}/src/gui/rtimvMainWindow.cpp
                        ${CMAKE_SOURCE_DIR}/src/gui/rtimvControlPanel.cpp
                        ${CMAKE_SOURCE_DIR}/src/gui/rtimvStats.cpp
                        ${CMAKE_SOURCE_DIR}/src/gui/cubeCtrl.cpp
                        ${CMAKE_SOURCE_DIR}/res/rtimv.qrc)

add_executable(rtimvGlobalStatsGuiTest ${globalStatsGuiSources})
target_compile_definitions(rtimvGlobalStatsGuiTest PRIVATE RTIMV_BASE_INCLUDE="rtimvBase.hpp")
target_include_directories(rtimvGlobalStatsGuiTest PRIVATE ${CMAKE_SOURCE_DIR}/src/common
                                                       ${CMAKE_SOURCE_DIR}/src/librtimv
                                                       ${CMAKE_SOURCE_DIR}/src/gui)
target_link_libraries(rtimvGlobalStatsGuiTest PRIVATE commonlib rtimv-shared)
add_test(NAME rtimvGlobalStats_gui COMMAND rtimvGlobalStatsGuiTest)
set_tests_properties(rtimvGlobalStats_gui PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen" TIMEOUT 30)
add_test(NAME rtimvGlobalStats_startupGui COMMAND rtimvGlobalStatsGuiTest)
set_tests_properties(rtimvGlobalStats_startupGui PROPERTIES
                     ENVIRONMENT "QT_QPA_PLATFORM=offscreen;RTIMV_TEST_GLOBAL_STARTUP=1" TIMEOUT 45)
add_test(NAME rtimvViewportBounds_gui COMMAND rtimvGlobalStatsGuiTest)
set_tests_properties(rtimvViewportBounds_gui PROPERTIES
                     ENVIRONMENT "QT_QPA_PLATFORM=offscreen;RTIMV_TEST_VIEWPORT_BOUNDS=1" TIMEOUT 30)
add_test(NAME rtimvMouseCenter_gui COMMAND rtimvGlobalStatsGuiTest)
set_tests_properties(rtimvMouseCenter_gui PROPERTIES
                     ENVIRONMENT "QT_QPA_PLATFORM=offscreen;RTIMV_TEST_MOUSE_CENTER=1" TIMEOUT 30)
add_test(NAME rtimvColorBox_gui COMMAND rtimvGlobalStatsGuiTest)
set_tests_properties(rtimvColorBox_gui PROPERTIES
                     ENVIRONMENT "QT_QPA_PLATFORM=offscreen;RTIMV_TEST_COLOR_BOX=1" TIMEOUT 30)
add_test(NAME rtimvImageState_gui COMMAND rtimvGlobalStatsGuiTest)
set_tests_properties(rtimvImageState_gui PROPERTIES
                     ENVIRONMENT "QT_QPA_PLATFORM=offscreen;RTIMV_TEST_IMAGE_STATE=1" TIMEOUT 30)

if(NOT (Protobuf_FOUND AND GRPCPP_FOUND))
    return()
endif()

add_executable(rtimvServerJpegTest server/rtimvServerJpeg_test.cpp
                                   ${CMAKE_SOURCE_DIR}/src/server/rtimvJpegEncoder.cpp
                                   ${CMAKE_SOURCE_DIR}/src/server/rtimvServerThread.cpp
                                   ${CMAKE_BINARY_DIR}/proto/rtimv.pb.cc)
add_dependencies(rtimvServerJpegTest rtimvServer)
target_include_directories(rtimvServerJpegTest PRIVATE ${CMAKE_SOURCE_DIR}/src/common
                                                     ${CMAKE_SOURCE_DIR}/src/server
                                                     ${CMAKE_BINARY_DIR}/proto)
target_link_libraries(rtimvServerJpegTest PRIVATE commonlib rtimv-shared protobuf::libprotobuf PkgConfig::GRPCPP)
add_test(NAME rtimvServerJpeg COMMAND rtimvServerJpegTest)
set_tests_properties(rtimvServerJpeg PROPERTIES TIMEOUT 10)

add_library(rtimvClientBaseTestSupport STATIC
            ${CMAKE_SOURCE_DIR}/src/server/rtimvClientBase.cpp
            ${CMAKE_SOURCE_DIR}/src/common/rtimvBaseObject.cpp
            ${CMAKE_SOURCE_DIR}/src/common/rtimvScaleConfig.cpp
            ${CMAKE_SOURCE_DIR}/src/proto/rtimv.proto)

target_compile_options(rtimvClientBaseTestSupport PUBLIC -DRTIMV_BASE=rtimvClientBase -DRTIMV_BASE_INCLUDE="rtimvClientBase.hpp" -DRTIMV_GRPC)

target_include_directories(rtimvClientBaseTestSupport PUBLIC ${CMAKE_SOURCE_DIR}/src/librtimv
                                                            ${CMAKE_SOURCE_DIR}/src/common
                                                            ${CMAKE_SOURCE_DIR}/src/server
                                                            ${CMAKE_CURRENT_BINARY_DIR}/proto
                                                            ${CMAKE_BINARY_DIR}/proto)

make_directory(${CMAKE_CURRENT_BINARY_DIR}/proto)
protobuf_generate(TARGET rtimvClientBaseTestSupport APPEND_PATH PROTOC_OUT_DIR ${CMAKE_CURRENT_BINARY_DIR}/proto PROTOS ${CMAKE_SOURCE_DIR}/src/proto/rtimv.proto)
protobuf_generate(TARGET rtimvClientBaseTestSupport LANGUAGE grpc PLUGIN "protoc-gen-grpc=${GRPC_CPP_PLUGIN_EXECUTABLE}" GENERATE_EXTENSIONS .grpc.pb.h .grpc.pb.cc APPEND_PATH PROTOC_OUT_DIR ${CMAKE_CURRENT_BINARY_DIR}/proto PROTOS ${CMAKE_SOURCE_DIR}/src/proto/rtimv.proto)

if(NOT(MXLIB_HAS_MILK EQUAL -1))
    target_compile_definitions(rtimvClientBaseTestSupport PUBLIC MXLIB_MILK)
endif()

if(NOT(ISIO_HAS_CUDA EQUAL -1))
    target_compile_definitions(rtimvClientBaseTestSupport PUBLIC HAVE_CUDA)
endif()

target_link_libraries(rtimvClientBaseTestSupport PUBLIC rtimv-shared
                                                      protobuf::libprotobuf
                                                      PkgConfig::GRPCPP
                                                      -lgrpc++_reflection
                                                      ${RTIMV_QT_PACKAGE}::Widgets
                                                      PkgConfig::MXLIB)

add_executable(rtimvGlobalStatsClientGuiTest ${globalStatsGuiSources})
target_include_directories(rtimvGlobalStatsClientGuiTest PRIVATE ${CMAKE_SOURCE_DIR}/src/gui)
target_link_libraries(rtimvGlobalStatsClientGuiTest PRIVATE rtimvClientBaseTestSupport)
add_dependencies(rtimvGlobalStatsClientGuiTest rtimvServer)
add_test(NAME rtimvGlobalStats_clientGui COMMAND rtimvGlobalStatsClientGuiTest $<TARGET_FILE:rtimvServer>)
set_tests_properties(rtimvGlobalStats_clientGui PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen" TIMEOUT 45)
add_test(NAME rtimvGlobalStats_clientStartupGui COMMAND rtimvGlobalStatsClientGuiTest $<TARGET_FILE:rtimvServer>)
set_tests_properties(rtimvGlobalStats_clientStartupGui PROPERTIES
                     ENVIRONMENT "QT_QPA_PLATFORM=offscreen;RTIMV_TEST_GLOBAL_STARTUP=1" TIMEOUT 60)
add_test(NAME rtimvViewportBounds_clientGui COMMAND rtimvGlobalStatsClientGuiTest $<TARGET_FILE:rtimvServer>)
set_tests_properties(rtimvViewportBounds_clientGui PROPERTIES
                     ENVIRONMENT "QT_QPA_PLATFORM=offscreen;RTIMV_TEST_VIEWPORT_BOUNDS=1" TIMEOUT 45)
add_test(NAME rtimvMouseCenter_clientGui COMMAND rtimvGlobalStatsClientGuiTest $<TARGET_FILE:rtimvServer>)
set_tests_properties(rtimvMouseCenter_clientGui PROPERTIES
                     ENVIRONMENT "QT_QPA_PLATFORM=offscreen;RTIMV_TEST_MOUSE_CENTER=1" TIMEOUT 45)
add_test(NAME rtimvColorBox_clientGui COMMAND rtimvGlobalStatsClientGuiTest $<TARGET_FILE:rtimvServer>)
set_tests_properties(rtimvColorBox_clientGui PROPERTIES
                     ENVIRONMENT "QT_QPA_PLATFORM=offscreen;RTIMV_TEST_COLOR_BOX=1" TIMEOUT 45)
add_test(NAME rtimvImageState_clientGui COMMAND rtimvGlobalStatsClientGuiTest $<TARGET_FILE:rtimvServer>)
set_tests_properties(rtimvImageState_clientGui PROPERTIES
                     ENVIRONMENT "QT_QPA_PLATFORM=offscreen;RTIMV_TEST_IMAGE_STATE=1" TIMEOUT 45)

add_executable(rtimvClientBaseAsyncRaceTest client/rtimvClientBase_async_race_test.cpp)
add_executable(rtimvClientBaseGlobalStatsTest client/rtimvClientBase_globalStats_test.cpp)
target_link_libraries(rtimvClientBaseGlobalStatsTest PRIVATE rtimvClientBaseTestSupport)
add_test(NAME rtimvClientBase_globalStats COMMAND rtimvClientBaseGlobalStatsTest)
set_tests_properties(rtimvClientBase_globalStats PROPERTIES TIMEOUT 20)

target_link_libraries(rtimvClientBaseAsyncRaceTest PRIVATE rtimvClientBaseTestSupport)

add_test(NAME rtimvClientBase_async_race COMMAND rtimvClientBaseAsyncRaceTest)
set_tests_properties(rtimvClientBase_async_race PROPERTIES TIMEOUT 10)

add_executable(rtimvClientBaseLockOrderTest client/rtimvClientBase_lock_order_test.cpp)
target_link_libraries(rtimvClientBaseLockOrderTest PRIVATE rtimvClientBaseTestSupport)
add_test(NAME rtimvClientBase_lock_order COMMAND rtimvClientBaseLockOrderTest)
set_tests_properties(rtimvClientBase_lock_order PROPERTIES TIMEOUT 10)

add_executable(rtimvClientBaseReconnectTest client/rtimvClientBase_reconnect_test.cpp)
target_link_libraries(rtimvClientBaseReconnectTest PRIVATE rtimvClientBaseTestSupport)
add_test(NAME rtimvClientBase_reconnect COMMAND rtimvClientBaseReconnectTest)
set_tests_properties(rtimvClientBase_reconnect PROPERTIES TIMEOUT 20)
