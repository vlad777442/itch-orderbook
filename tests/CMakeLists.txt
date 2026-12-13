add_executable(itch_tests
  test_endian.cpp
  test_messages.cpp
  test_parser.cpp)
target_link_libraries(itch_tests PRIVATE itch::itch GTest::gtest_main)

include(GoogleTest)
gtest_discover_tests(itch_tests DISCOVERY_TIMEOUT 30)
