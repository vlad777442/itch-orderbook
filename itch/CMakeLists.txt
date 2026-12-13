# Header-only zero-copy ITCH 5.0 parser.
add_library(itch INTERFACE)
add_library(itch::itch ALIAS itch)
target_include_directories(itch INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_features(itch INTERFACE cxx_std_20)
target_link_libraries(itch INTERFACE project_warnings)
