# Unit tests of libs/hw/sim (GoogleTest, ADR-0010): the frame codec, the address parser and SimLink
# against a local QTcpServer.

add_executable(hwio_hw_sim_tests
    fake_simulator.h
    frame_codec_test.cpp
    main.cpp
    sim_link_test.cpp)
hwio_apply_target_defaults(hwio_hw_sim_tests)
target_link_libraries(hwio_hw_sim_tests PRIVATE hwio::hw_sim GTest::gmock)

gtest_discover_tests(hwio_hw_sim_tests
    DISCOVERY_TIMEOUT 60
    PROPERTIES LABELS "unit")
