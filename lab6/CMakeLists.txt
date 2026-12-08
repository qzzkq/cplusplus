cmake_minimum_required(VERSION 3.16)
project(warehouse LANGUAGES CXX)

find_package(Threads REQUIRED)
add_library(warehouse_model STATIC
    src/warehouse.cpp
    src/receiving.cpp
    src/packing.cpp
)
target_include_directories(warehouse_model PUBLIC src)
target_compile_features(warehouse_model PUBLIC cxx_std_20)
target_link_libraries(warehouse_model PUBLIC Threads::Threads)
set(CMAKE_CXX_EXTENSIONS OFF)
set_target_properties(warehouse_model PROPERTIES CXX_EXTENSIONS OFF)

add_executable(warehouse src/main.cpp src/simulation.cpp)
target_link_libraries(warehouse PRIVATE warehouse_model)

include(CTest)
if(BUILD_TESTING)
    add_test(NAME warehouse.demo
        COMMAND "${CMAKE_COMMAND}" "-DPROGRAM=$<TARGET_FILE:warehouse>"
                -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/demo.cmake")
    add_executable(warehouse_tests tests/warehouse_tests.cpp)
    target_link_libraries(warehouse_tests PRIVATE warehouse_model)
    add_test(NAME warehouse.full_storage COMMAND warehouse_tests full_storage)
    add_test(NAME warehouse.shipping_slot_reuse COMMAND warehouse_tests shipping_slot_reuse)
    add_test(NAME warehouse.shutdown COMMAND warehouse_tests shutdown)
    add_test(NAME warehouse.blocked_tables COMMAND warehouse_tests blocked_tables)
    set_tests_properties(warehouse.demo warehouse.full_storage warehouse.shipping_slot_reuse
        warehouse.shutdown warehouse.blocked_tables PROPERTIES TIMEOUT 25)
endif()
