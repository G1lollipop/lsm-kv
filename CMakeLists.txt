cmake_minimum_required(VERSION 3.16)
project(lsm_kv LANGUAGES CXX)

set(CMAKE_CXX_EXTENSIONS OFF)
add_library(lsmkv src/store.cpp src/wal_file.cpp src/sstable.cpp)
target_compile_features(lsmkv PUBLIC cxx_std_20)
target_include_directories(lsmkv PUBLIC include)

add_subdirectory(bench)

include(CTest)
if(BUILD_TESTING)
    target_compile_definitions(lsmkv PRIVATE LSMKV_TEST_HOOKS)
    find_package(Python3 3.8 REQUIRED COMPONENTS Interpreter)
    add_executable(store_probe tests/store_probe.cpp)
    target_link_libraries(store_probe PRIVATE lsmkv)
    add_test(NAME store_recovery
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/recovery.py"
                "$<TARGET_FILE:store_probe>")
    set_tests_properties(store_recovery PROPERTIES TIMEOUT 120)
    add_executable(sstable_test tests/sstable_test.cpp)
    target_link_libraries(sstable_test PRIVATE lsmkv)
    add_test(NAME sstable COMMAND sstable_test)
    add_executable(model_test tests/model_test.cpp)
    target_link_libraries(model_test PRIVATE lsmkv)
    add_test(NAME store_model COMMAND model_test)
endif()
