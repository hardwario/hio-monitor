# libs/hw/sim - the simulator transport (plan/features/0029-sim-transport.md, ADR-0208, ADR-0210):
# the console socket's frame codec, the HOST:PORT address and SimLink (QTcpSocket). No knowledge of
# device profiles or console lines. Backend library: QtCore + QtNetwork (ADR-0004), static
# (ADR-0022).

hwio_add_backend_library(hwio_hw_sim
    include/hwio/hw/sim/frame_codec.h
    include/hwio/hw/sim/sim_address.h
    include/hwio/hw/sim/sim_link.h
    src/frame_codec.cpp
    src/sim_address.cpp
    src/sim_link.cpp)
add_library(hwio::hw_sim ALIAS hwio_hw_sim)

target_include_directories(hwio_hw_sim PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_link_libraries(hwio_hw_sim PUBLIC hwio::core Qt6::Core Qt6::Network)
set_target_properties(hwio_hw_sim PROPERTIES AUTOMOC ON)

if(HWIO_BUILD_TESTS)
    add_subdirectory(tests)
endif()
