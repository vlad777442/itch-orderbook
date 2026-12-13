# Optimized order book (header-only): slab + open-addressing ref map + sorted level vectors.
add_library(book INTERFACE)
add_library(book::book ALIAS book)
target_include_directories(book INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(book INTERFACE itch::itch)

# Reference book on std::map / std::list. Tests and verification only, never the hot path.
add_library(book_baseline INTERFACE)
add_library(book::baseline ALIAS book_baseline)
target_include_directories(book_baseline INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/baseline/include)
target_link_libraries(book_baseline INTERFACE book::book)
