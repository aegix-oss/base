function(add_base_test name source timeout)
  add_executable(${name}_test
    ${source}_test.cc
  )
  target_link_libraries(${name}_test
    PRIVATE
      base::base
  )
  set_target_properties(${name}_test PROPERTIES FOLDER "base/tests")
  add_test(NAME ${name} COMMAND ${name}_test)
  set_tests_properties(${name} PROPERTIES TIMEOUT ${timeout})
endfunction()

foreach(name IN ITEMS
    buffer_pool
    byte_io
    dispatch_completions
    dns_resolver
    flat_hash_map
    flat_hash_map_api
    logging
    move_only_callback
    random
    network_monitor
    status
    event_loop
    event_loop_lifecycle
    execution
    executor
    executor_resume_mode
    executor_stability
    native_queue
    socket
    socket_event_loop
    task_storage
    time_delta
    tcp_socket
    udp_socket
)
  add_base_test(base_${name} ${name} 30)
endforeach()
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  foreach(mode IN ITEMS unavailable late_failure)
    add_executable(base_udp_mmsg_${mode}_test
      udp_socket_test.cc
      udp_mmsg_unavailable.cc
    )
    target_link_libraries(base_udp_mmsg_${mode}_test PRIVATE base::base)
    target_link_options(base_udp_mmsg_${mode}_test PRIVATE
      "-Wl,--wrap=sendmmsg,--wrap=recvmmsg,--wrap=__recvmmsg_time64")
    set_target_properties(base_udp_mmsg_${mode}_test PROPERTIES FOLDER "base/tests")
    add_test(NAME base_udp_mmsg_${mode} COMMAND base_udp_mmsg_${mode}_test)
    set_tests_properties(base_udp_mmsg_${mode} PROPERTIES TIMEOUT 30)
  endforeach()
  target_compile_definitions(base_udp_mmsg_unavailable_test PRIVATE
    BASE_UDP_TEST_MMSG_UNAVAILABLE=1)
  target_compile_definitions(base_udp_mmsg_late_failure_test PRIVATE
    BASE_UDP_TEST_MMSG_LATE_FAILURE=1)
endif()
if(BASE_ENABLE_COROUTINES)
  add_base_test(base_coroutine_resume_policy coroutine_resume_policy 30)
  add_executable(base_coroutine_resume_stress_test coroutine_resume_stress_test.cc)
  target_link_libraries(base_coroutine_resume_stress_test PRIVATE base::base)
  set_target_properties(base_coroutine_resume_stress_test PROPERTIES FOLDER "base/tests")
  foreach(mode IN ITEMS corral_fifo base_chained mixed)
    add_test(NAME base_resume_quick_${mode}
      COMMAND base_coroutine_resume_stress_test
        --mode=${mode} --scenario=quick --seed=314159 --producers=8 --seconds=60)
    set_tests_properties(base_resume_quick_${mode} PROPERTIES TIMEOUT 120 LABELS "stress")
  endforeach()
  add_base_test(base_coroutine coroutine 30)
  add_base_test(base_coroutine_timer coroutine_timer 30)
  add_base_test(base_coroutine_network_monitor coroutine_network_monitor 30)
  add_base_test(base_coroutine_finally coroutine_finally 30)
endif()
add_base_test(base_flat_hash_map_portable flat_hash_map 30)
target_compile_definitions(base_flat_hash_map_portable_test PRIVATE BASE_FLAT_HASH_MAP_PORTABLE=1)
add_base_test(base_flat_hash_map_api_portable flat_hash_map_api 30)
target_compile_definitions(base_flat_hash_map_api_portable_test PRIVATE BASE_FLAT_HASH_MAP_PORTABLE=1)
foreach(mode IN ITEMS fatal status)
  add_test(NAME base_termination_${mode}
    COMMAND ${CMAKE_COMMAND} -DPROGRAM=$<TARGET_FILE:base_logging_test>
      -DMODE=${mode} -P ${CMAKE_CURRENT_SOURCE_DIR}/expect_termination.cmake)
endforeach()
function(add_check_diagnostic_test mode expected_text)
  add_test(NAME base_termination_${mode}
    COMMAND ${CMAKE_COMMAND} -DPROGRAM=$<TARGET_FILE:base_logging_test>
      -DMODE=${mode} "-DEXPECTED_TEXT=${expected_text}"
      -P ${CMAKE_CURRENT_SOURCE_DIR}/expect_termination.cmake)
endfunction()
add_check_diagnostic_test(missing "Check failed: false missing sink")
add_check_diagnostic_test(filtered "Check failed: false")
add_check_diagnostic_test(comparison "++left == ++right (3 vs. 5)")
add_check_diagnostic_test(comparison_format "diagnostic formatting failed")
add_check_diagnostic_test(comparison_unprintable "<unprintable> vs. <unprintable>")
add_check_diagnostic_test(comparison_enum "(1 vs. 2)")
add_check_diagnostic_test(stream "Check failed: false context=42 ff")
add_check_diagnostic_test(comparison_stream "(1 vs. 2) comparison context")
add_check_diagnostic_test(stream_format "diagnostic formatting failed")
add_check_diagnostic_test(stream_argument "Check failed: false before argument")
add_check_diagnostic_test(comparison_missing "(1 vs. 2) missing comparison sink")
foreach(mode IN ITEMS char_pointer signed_char_pointer unsigned_char_pointer
    volatile_char_pointer null_char_pointer nullptr_pointer void_pointer)
  add_check_diagnostic_test(${mode} "pointer addresses")
endforeach()
add_check_diagnostic_test(character "((10) vs. (0))")
add_check_diagnostic_test(string_content "(left vs. right)")
add_base_test(base_task_stability task_stability 60)
add_test(NAME base_clock_sync COMMAND base_event_loop_test sync)
set_tests_properties(base_clock_sync PROPERTIES TIMEOUT 30)

if(WIN32)
  add_base_test(base_iocp_wait iocp_wait 30)
  foreach(name IN ITEMS
      event_loop
      event_loop_lifecycle
      task_stability
      task_storage
      execution
      socket
      socket_event_loop
      wfmo_wait
      tcp_socket
      udp_socket
  )
    add_base_test(base_wfmo_${name} ${name} 60)
    target_compile_definitions(base_wfmo_${name}_test
      PRIVATE
        BASE_TEST_WFMO=1
    )
  endforeach()
  add_test(NAME base_wfmo_clock_sync COMMAND base_wfmo_event_loop_test sync)
  set_tests_properties(base_wfmo_clock_sync PROPERTIES TIMEOUT 30)
elseif(APPLE)
  add_base_test(base_kqueue_wait kqueue_wait 30)
endif()
