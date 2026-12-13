add_executable(itch_tests
  test_endian.cpp
  test_messages.cpp
  test_parser.cpp)
target_link_libraries(itch_tests PRIVATE itch::itch GTest::gtest_main)

add_executable(book_tests
  test_order_map.cpp
  test_book.cpp
  test_book_property.cpp
  test_feed.cpp)
target_link_libraries(book_tests PRIVATE book::book book::baseline GTest::gtest_main)

include(GoogleTest)
gtest_discover_tests(itch_tests DISCOVERY_TIMEOUT 30)
gtest_discover_tests(book_tests DISCOVERY_TIMEOUT 30)

add_executable(net_tests test_net.cpp test_snapshot.cpp)
target_link_libraries(net_tests PRIVATE net::net book::book book::baseline GTest::gtest_main)
gtest_discover_tests(net_tests DISCOVERY_TIMEOUT 30)
