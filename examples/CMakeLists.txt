add_executable(base_event_loop_example
  event_loop_example.cc
)
set_target_properties(base_event_loop_example PROPERTIES FOLDER "base/examples")
target_link_libraries(base_event_loop_example
  PRIVATE
    base::base
)
if(BASE_BUILD_TESTS)
  add_test(NAME base_mixed_example COMMAND base_event_loop_example 100)
  set_tests_properties(base_mixed_example PROPERTIES TIMEOUT 30)
endif()
