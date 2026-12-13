add_executable(itch_count itch_count.cpp)
target_link_libraries(itch_count PRIVATE itch::itch)

add_executable(replay_offline replay_offline.cpp)
target_link_libraries(replay_offline PRIVATE book::book book::baseline)

add_executable(itch_trace itch_trace.cpp)
target_link_libraries(itch_trace PRIVATE itch::itch)
