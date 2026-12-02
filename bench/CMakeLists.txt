add_executable(lsm_bench benchmark.cpp)
target_link_libraries(lsm_bench PRIVATE lsmkv)
