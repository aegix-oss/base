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

add_library(base_socket_examples STATIC
  network/message_framer.cc
  network/tcp_client.cc
  network/tcp_server.cc
  network/udp_client.cc
  network/udp_server.cc
)

foreach(mode callback coroutine)
  if(mode STREQUAL "coroutine" AND NOT BASE_ENABLE_COROUTINES)
    continue()
  endif()
  add_executable(base_dns_${mode}_example dns_example.cc)
  target_link_libraries(base_dns_${mode}_example PRIVATE base::base)
  target_compile_definitions(base_dns_${mode}_example PRIVATE
    BASE_DNS_EXAMPLE_COROUTINE=$<STREQUAL:${mode},coroutine>)
  set_target_properties(base_dns_${mode}_example PROPERTIES FOLDER "base/examples")
  if(BASE_BUILD_TESTS)
    add_test(NAME base_dns_${mode}_example COMMAND base_dns_${mode}_example localhost)
    set_tests_properties(base_dns_${mode}_example PROPERTIES TIMEOUT 30)
  endif()
endforeach()
target_link_libraries(base_socket_examples PUBLIC base::base)
set_target_properties(base_socket_examples PROPERTIES FOLDER "base/examples")

foreach(mode callback coroutine)
  if(mode STREQUAL "coroutine" AND NOT BASE_ENABLE_COROUTINES)
    continue()
  endif()
  add_executable(base_tcp_${mode}_example tcp_example.cc)
  target_link_libraries(base_tcp_${mode}_example PRIVATE base_socket_examples)
  target_compile_definitions(base_tcp_${mode}_example PRIVATE
    BASE_TCP_EXAMPLE_COROUTINE=$<STREQUAL:${mode},coroutine>)
  set_target_properties(base_tcp_${mode}_example PROPERTIES FOLDER "base/examples")
  if(BASE_BUILD_TESTS)
    add_test(NAME base_tcp_${mode}_example COMMAND base_tcp_${mode}_example)
    set_tests_properties(base_tcp_${mode}_example PROPERTIES TIMEOUT 30)
  endif()
endforeach()

add_executable(base_udp_callback_example udp_example.cc)
target_link_libraries(base_udp_callback_example PRIVATE base_socket_examples)
target_compile_definitions(base_udp_callback_example PRIVATE BASE_UDP_EXAMPLE_COROUTINE=0)
set_target_properties(base_udp_callback_example PROPERTIES FOLDER "base/examples")
if(BASE_BUILD_TESTS)
  add_test(NAME base_udp_callback_example COMMAND base_udp_callback_example)
  set_tests_properties(base_udp_callback_example PROPERTIES TIMEOUT 30)
endif()
if(BASE_ENABLE_COROUTINES)
  add_executable(base_udp_coroutine_example udp_example.cc)
  target_link_libraries(base_udp_coroutine_example PRIVATE base_socket_examples)
  target_compile_definitions(base_udp_coroutine_example PRIVATE BASE_UDP_EXAMPLE_COROUTINE=1)
  set_target_properties(base_udp_coroutine_example PROPERTIES FOLDER "base/examples")
  if(BASE_BUILD_TESTS)
    add_test(NAME base_udp_coroutine_example COMMAND base_udp_coroutine_example)
    set_tests_properties(base_udp_coroutine_example PROPERTIES TIMEOUT 30)
  endif()
endif()

foreach(protocol tcp udp)
  foreach(role client server)
    add_executable(base_${protocol}_${role}_example socket_endpoint_main.cc)
    target_link_libraries(base_${protocol}_${role}_example PRIVATE base_socket_examples)
    target_compile_definitions(base_${protocol}_${role}_example PRIVATE
      BASE_SOCKET_EXAMPLE_TCP=$<STREQUAL:${protocol},tcp>
      BASE_SOCKET_EXAMPLE_SERVER=$<STREQUAL:${role},server>)
    set_target_properties(base_${protocol}_${role}_example PROPERTIES FOLDER "base/examples")
  endforeach()
endforeach()

if(BASE_BUILD_TESTS)
  add_executable(base_message_framer_test network/message_framer_test.cc)
  target_link_libraries(base_message_framer_test PRIVATE base_socket_examples)
  set_target_properties(base_message_framer_test PROPERTIES FOLDER "base/tests")
  add_test(NAME base_message_framer COMMAND base_message_framer_test)
endif()
