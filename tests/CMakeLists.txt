# Simple test harness — no external dependency (no Catch2 or GTest).
# Each test is a standalone executable and registered via add_test.

function(add_mempool_test test_name test_source)
    add_executable(${test_name} ${test_source})
    target_link_libraries(${test_name} PRIVATE mempool)
    target_include_directories(${test_name} PRIVATE ${CMAKE_SOURCE_DIR}/include)
    find_package(Threads REQUIRED)
    target_link_libraries(${test_name} PRIVATE Threads::Threads)
    add_test(NAME ${test_name} COMMAND ${test_name})
endfunction()

add_mempool_test(test_basic test_basic.cpp)
