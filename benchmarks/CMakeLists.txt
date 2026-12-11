foreach(name IN ITEMS hash_map callback timer)
  add_executable(base_${name}_benchmark ${name}_benchmark.cc)
  target_link_libraries(base_${name}_benchmark PRIVATE base::base)
endforeach()
