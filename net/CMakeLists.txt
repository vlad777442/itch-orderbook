# MoldUDP64 framing, A/B arbiter, fault injector (header-only, no sockets).
add_library(net INTERFACE)
add_library(net::net ALIAS net)
target_include_directories(net INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(net INTERFACE itch::itch book::book)
