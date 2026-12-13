# MoldUDP64 framing, A/B arbiter, fault injector (header-only, no sockets).
add_library(net INTERFACE)
add_library(net::net ALIAS net)
target_include_directories(net INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(net INTERFACE itch::itch book::book)

add_executable(itch_replayer src/replayer.cpp)
target_link_libraries(itch_replayer PRIVATE net::net book::book project_warnings Threads::Threads)
target_include_directories(itch_replayer PRIVATE ${PROJECT_SOURCE_DIR}/tools)

add_executable(itch_receiver src/receiver.cpp)
target_link_libraries(itch_receiver PRIVATE net::net book::book project_warnings)
