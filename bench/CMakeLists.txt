add_executable(bench_book bench_book.cpp)
target_link_libraries(bench_book PRIVATE book::book benchmark::benchmark)
target_include_directories(bench_book PRIVATE ${PROJECT_SOURCE_DIR}/tools)

add_executable(latency_book latency_book.cpp)
target_link_libraries(latency_book PRIVATE book::book)
target_include_directories(latency_book PRIVATE ${PROJECT_SOURCE_DIR}/tools)
