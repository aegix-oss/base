include(FetchContent)
find_package(Git REQUIRED)

# Keep upstream intact and reproducible. Its CMake project enables unrelated
# tests/dependencies by default, so populate the headers without adding it.
FetchContent_Declare(base_corral
  GIT_REPOSITORY https://github.com/hudson-trading/corral.git
  GIT_TAG e9ece78359266efa79fb83a4947cf648f4779fb8
  SOURCE_DIR "${CMAKE_CURRENT_LIST_DIR}/../coroutine/corral"
  SOURCE_SUBDIR _base_headers_only
)
FetchContent_MakeAvailable(base_corral)

function(base_prepare_corral_headers source_dir include_dir)
  # Compiler fixes are mutually exclusive. The frame cache builds on either.
  set(patches "")
  if(CMAKE_CXX_COMPILER_ID MATCHES "^(Apple)?Clang$" AND NOT MSVC)
    list(APPEND patches 0001-corral_clang.patch)
  elseif(CMAKE_CXX_COMPILER_ID STREQUAL "MSVC")
    list(APPEND patches 0002-corral_msvc.patch)
  endif()
  list(APPEND patches 0003-corral_frame_cache.patch)

  # Normalize the two patch inputs to LF, including in offline builds.
  # Never apply patches to the checkout or to the published include directory.
  set(work_dir "${CMAKE_CURRENT_BINARY_DIR}/corral-patch-work")
  set(detail_dir "${work_dir}/corral/detail")
  foreach(header IN ITEMS ABI.h Promise.h)
    configure_file("${source_dir}/corral/detail/${header}"
                   "${detail_dir}/${header}" @ONLY NEWLINE_STYLE LF)
  endforeach()

  # Inside a checkout Git can silently skip paths outside its current prefix.
  # Treat the scratch directory as a standalone tree even for in-repo builds.
  set(git_apply "${CMAKE_COMMAND}" -E env --unset=GIT_DIR --unset=GIT_WORK_TREE
      "GIT_CEILING_DIRECTORIES=${CMAKE_CURRENT_BINARY_DIR}"
      "${GIT_EXECUTABLE}" -c core.autocrlf=false apply)
  set(inputs "${detail_dir}/ABI.h" "${detail_dir}/Promise.h")
  foreach(name IN LISTS patches)
    set(patch "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/patches/corral/${name}")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${patch}")
    # An offline checkout may already contain some or all of the fixes.
    execute_process(
      COMMAND ${git_apply} --reverse --check "${patch}"
      WORKING_DIRECTORY "${work_dir}"
      RESULT_VARIABLE reverse_result
      ERROR_QUIET
    )
    if(reverse_result STREQUAL "0")
      message(STATUS "corral: ${name} already applied")
      continue()
    endif()
    execute_process(
      COMMAND ${git_apply} "${patch}"
      WORKING_DIRECTORY "${work_dir}"
      RESULT_VARIABLE result
      ERROR_VARIABLE error
    )
    if(NOT result STREQUAL "0")
      file(REMOVE ${inputs})
      message(FATAL_ERROR "Failed to apply ${name} to corral from ${source_dir}:\n${error}")
    endif()
  endforeach()

  # Publish only after all patches succeed. Keep unchanged header timestamps.
  file(COPY "${source_dir}/corral" DESTINATION "${include_dir}"
       PATTERN "ABI.h" EXCLUDE PATTERN "Promise.h" EXCLUDE)
  execute_process(
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different ${inputs} "${include_dir}/corral/detail"
    RESULT_VARIABLE result
  )
  file(REMOVE ${inputs})
  if(NOT result STREQUAL "0")
    message(FATAL_ERROR "Failed to publish patched corral headers to ${include_dir}")
  endif()
  configure_file("${CMAKE_CURRENT_SOURCE_DIR}/coroutine/frame_cache.h"
                 "${include_dir}/corral/detail/FrameCache.h" COPYONLY)
endfunction()

set(base_corral_include_dir "${CMAKE_CURRENT_BINARY_DIR}/corral-frames")
base_prepare_corral_headers("${base_corral_SOURCE_DIR}" "${base_corral_include_dir}")

add_library(base_corral_headers INTERFACE)
add_library(base::corral ALIAS base_corral_headers)
target_include_directories(base_corral_headers SYSTEM INTERFACE
  "${base_corral_include_dir}"
)
target_compile_features(base_corral_headers INTERFACE cxx_std_20)
