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
  set(headers detail/ABI.h detail/Promise.h)
  # The ready-queue hints helped these Clang targets. On ARM GCC the
  # improvement was small and 1 ms coroutine timers became more expensive.
  if((ANDROID AND CMAKE_ANDROID_ARCH_ABI STREQUAL "armeabi-v7a") OR
     (CMAKE_SYSTEM_NAME STREQUAL "Darwin" AND CMAKE_CXX_COMPILER_ID STREQUAL "AppleClang"
      AND (CMAKE_OSX_ARCHITECTURES STREQUAL "arm64" OR
           (NOT CMAKE_OSX_ARCHITECTURES AND CMAKE_SYSTEM_PROCESSOR STREQUAL "arm64"))))
    list(APPEND patches 0004-corral_executor.patch)
    list(APPEND headers Executor.h detail/Queue.h)
  endif()
  if(ANDROID AND CMAKE_ANDROID_ARCH_ABI STREQUAL "armeabi-v7a")
    list(APPEND patches 0005-corral_android_executor_result.patch)
  endif()
  list(APPEND patches 0006-corral_resume_policy.patch)
  # Keep the value-returning child overload in its own MSVC text subsection.
  # Interleaving it with other coroutine code slowed batch spawn on x64.
  if(CMAKE_CXX_COMPILER_ID STREQUAL "MSVC" AND
     CMAKE_CXX_COMPILER_ARCHITECTURE_ID STREQUAL "x64")
    list(APPEND patches 0009-corral_msvc_child.patch)
  endif()
  # Keep the native Task handoff limited to measured compiler/ABI pairs.
  if((ANDROID AND CMAKE_ANDROID_ARCH_ABI STREQUAL "armeabi-v7a") OR
     (CMAKE_SYSTEM_NAME STREQUAL "Darwin" AND CMAKE_CXX_COMPILER_ID STREQUAL "AppleClang"
      AND (CMAKE_OSX_ARCHITECTURES STREQUAL "arm64" OR
           (NOT CMAKE_OSX_ARCHITECTURES AND CMAKE_SYSTEM_PROCESSOR STREQUAL "arm64"))) OR
     (CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_CXX_COMPILER_ID MATCHES "^(GNU|Clang)$"
      AND ((CMAKE_SYSTEM_PROCESSOR MATCHES "^arm" AND CMAKE_SIZEOF_VOID_P EQUAL 4) OR
           (CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64|AMD64)$"
            AND CMAKE_SIZEOF_VOID_P EQUAL 8))))
    list(APPEND patches 0007-corral_arm_resume.patch)
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_CXX_COMPILER_ID STREQUAL "GNU"
       AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64|AMD64)$")
      list(APPEND patches 0008-corral_gcc_inline_child.patch
                          0010-corral_gcc_value_frame.patch)
    elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_SYSTEM_PROCESSOR MATCHES "^arm")
      # Cache the slot address to avoid repeated TLS initialization checks.
      list(APPEND patches 0010-corral_gcc_value_frame.patch
                          0011-corral_value_frame_tls.patch)
      if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
        list(APPEND patches 0012-corral_arm_gcc_value_frame_classes.patch)
      endif()
    endif()
    list(APPEND headers detail/TaskAwaiter.h)
  endif()
  list(APPEND headers Executor.h)
  list(REMOVE_DUPLICATES headers)

  # Normalize patch inputs to LF, including in offline builds.
  # Never apply patches to the checkout or to the published include directory.
  set(work_dir "${CMAKE_CURRENT_BINARY_DIR}/corral-patch-work")
  set(inputs "")
  set(exclusions "")
  foreach(header IN LISTS headers)
    set(input "${work_dir}/corral/${header}")
    configure_file("${source_dir}/corral/${header}" "${input}"
                   @ONLY NEWLINE_STYLE LF)
    list(APPEND inputs "${input}")
    list(APPEND exclusions PATTERN "corral/${header}" EXCLUDE)
  endforeach()

  # Inside a checkout Git can silently skip paths outside its current prefix.
  # Treat the scratch directory as a standalone tree even for in-repo builds.
  set(git_apply "${CMAKE_COMMAND}" -E env --unset=GIT_DIR --unset=GIT_WORK_TREE
      "GIT_CEILING_DIRECTORIES=${CMAKE_CURRENT_BINARY_DIR}"
      "${GIT_EXECUTABLE}" -c core.autocrlf=false apply)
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
  file(COPY "${source_dir}/corral" DESTINATION "${include_dir}" ${exclusions})
  foreach(header IN LISTS headers)
    execute_process(
      COMMAND "${CMAKE_COMMAND}" -E copy_if_different
              "${work_dir}/corral/${header}" "${include_dir}/corral/${header}"
      RESULT_VARIABLE result
    )
    if(NOT result STREQUAL "0")
      file(REMOVE ${inputs})
      message(FATAL_ERROR "Failed to publish corral header ${header} to ${include_dir}")
    endif()
  endforeach()
  file(REMOVE ${inputs})
  configure_file("${CMAKE_CURRENT_SOURCE_DIR}/coroutine/frame_cache.h"
                 "${include_dir}/corral/detail/FrameCache.h" COPYONLY)
  configure_file("${CMAKE_CURRENT_SOURCE_DIR}/coroutine/resume_policy.h"
                 "${include_dir}/corral/detail/ResumePolicy.h" COPYONLY)
endfunction()

set(base_corral_include_dir "${CMAKE_CURRENT_BINARY_DIR}/corral-frames")
base_prepare_corral_headers("${base_corral_SOURCE_DIR}" "${base_corral_include_dir}")

add_library(base_corral_headers INTERFACE)
add_library(base::corral ALIAS base_corral_headers)
target_include_directories(base_corral_headers SYSTEM INTERFACE
  "${base_corral_include_dir}"
)
target_compile_features(base_corral_headers INTERFACE cxx_std_20)
