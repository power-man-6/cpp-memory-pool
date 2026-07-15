add_executable(example_main main.cpp)
target_link_libraries(example_main PRIVATE mempool)
target_include_directories(example_main PRIVATE ${CMAKE_SOURCE_DIR}/include)

# Threads are needed for the thread-safe pool example
find_package(Threads REQUIRED)
target_link_libraries(example_main PRIVATE Threads::Threads)
