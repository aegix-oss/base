include(FetchContent)

# Propagate the project's C++ standard to absl to avoid ABI mismatch.
set(ABSL_PROPAGATE_CXX_STD ON  CACHE BOOL "" FORCE)
set(ABSL_ENABLE_INSTALL     OFF CACHE BOOL "" FORCE)
# Disable all tests and benchmarks — prevents absl from downloading GoogleTest.
set(ABSL_BUILD_TESTING      OFF CACHE BOOL "" FORCE)
set(ABSL_BUILD_TEST_HELPERS OFF CACHE BOOL "" FORCE)

# Abseil LTS 20250814.1 (d38452e1ee03523a208362186fd42248ff2609f6).
set(_absl_tag "20250814.1")

FetchContent_Declare(
  abseil-cpp
  GIT_REPOSITORY https://github.com/abseil/abseil-cpp.git
  GIT_TAG        ${_absl_tag}
  GIT_SHALLOW    TRUE
)

FetchContent_MakeAvailable(abseil-cpp)

# ---------------------------------------------------------------------------
# Group every absl target into a VS solution sub-folder ("third_party/absl")
# so they don't clutter the top-level project list.
# Only needed when absl is built from source (FetchContent path).
# ---------------------------------------------------------------------------
if(IS_DIRECTORY "${abseil-cpp_SOURCE_DIR}")
  # Recursively collect all CMake targets created under the absl source tree.
  function(_absl_collect_targets out_var dir)
    get_property(_subdirs DIRECTORY "${dir}" PROPERTY SUBDIRECTORIES)
    set(_result)
    foreach(_sub IN LISTS _subdirs)
      _absl_collect_targets(_sub_result "${_sub}")
      list(APPEND _result ${_sub_result})
    endforeach()
    get_property(_dir_targets DIRECTORY "${dir}" PROPERTY BUILDSYSTEM_TARGETS)
    list(APPEND _result ${_dir_targets})
    set(${out_var} ${_result} PARENT_SCOPE)
  endfunction()

  _absl_collect_targets(_absl_targets "${abseil-cpp_SOURCE_DIR}")
  foreach(_t IN LISTS _absl_targets)
    set_target_properties("${_t}" PROPERTIES FOLDER "${PROJECT_NAME}/third_party/absl")
  endforeach()
endif()
