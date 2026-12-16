 add_executable(profiling_test "")
 	 add_test(NAME profiling_test COMMAND profiling_test)
 	 set_target_properties(profiling_test PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${PROJECT_BINARY_DIR})
 	 
 	 set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -w")
 	 set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -w")
 	 
 	 target_compile_features(profiling_test
 	   PRIVATE
 	     cxx_std_17
 	 )
 	 
 	 target_compile_definitions(profiling_test
 	   PRIVATE
 	     UBSOCKET_UNIT_TEST
 	 )
 	 
 	 add_compile_options(-fno-access-control)
 	 
 	 target_include_directories(profiling_test
 	   PRIVATE
 	     ${UBSOCKET_BASE_DIR}/csrc/profiling
 	     ${UBSOCKET_BASE_DIR}/csrc/profiling/impl

 	 )
 	 
    target_link_libraries(profiling_test
        PRIVATE
            GTest::gtest_main
            mockcpp
            ${CMAKE_DL_LIBS}
    )
 	 
 	 target_sources(profiling_test
   PRIVATE
        ubsocket_profiling_test.cpp
         ${UBSOCKET_BASE_DIR}/csrc/profiling/ubsocket_prof.cpp
         ${UBSOCKET_BASE_DIR}/csrc/profiling/statistics/stat_counters.cpp
         ${UBSOCKET_BASE_DIR}/csrc/profiling/impl/ubsocket_prof_tracer.cpp
         ${UBSOCKET_BASE_DIR}/csrc/profiling/impl/ubsocket_prof_tracepoint_combiner.cpp
         ${UBSOCKET_BASE_DIR}/csrc/profiling/impl/ubsocket_prof_tracepoint_dumper.cpp
         ${UBSOCKET_BASE_DIR}/csrc/profiling/impl/ubsocket_prof_tracer_ext.cpp
         ${UBSOCKET_BASE_DIR}/csrc/profiling/impl/ubsocket_prof_tracepoint_combiner_ext.cpp
         ${UBSOCKET_BASE_DIR}/csrc/profiling/impl/ubsocket_prof_tracepoint_dumper_ext.cpp
         ${UBSOCKET_BASE_DIR}/csrc/common/ubsocket_global_setting.cpp
         ${UBSOCKET_BASE_DIR}/csrc/under_api/urma/dl_urma_api.cpp
  )

add_subdirectory(impl)
add_subdirectory(trace)

add_executable(ubstat_stat_test ubstat_stat_test.cpp)
target_sources(ubstat_stat_test PRIVATE stat_export_worker_test.cpp)
add_test(NAME ubstat_stat_test COMMAND ubstat_stat_test)
set_target_properties(ubstat_stat_test PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${PROJECT_BINARY_DIR})
target_compile_features(ubstat_stat_test PRIVATE cxx_std_17)
target_link_libraries(ubstat_stat_test PRIVATE ubsocket_static GTest::gtest_main pthread ${CMAKE_DL_LIBS})
