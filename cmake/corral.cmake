include(FetchContent)

# Keep upstream intact and reproducible. Its CMake project enables unrelated
# tests/dependencies by default, so populate the headers without adding it.
FetchContent_Declare(base_corral
  GIT_REPOSITORY https://github.com/hudson-trading/corral.git
  GIT_TAG e9ece78359266efa79fb83a4947cf648f4779fb8
  SOURCE_DIR "${CMAKE_CURRENT_LIST_DIR}/../coroutine/corral"
  SOURCE_SUBDIR _base_headers_only
)
FetchContent_MakeAvailable(base_corral)

set(base_corral_include_dir "${base_corral_SOURCE_DIR}")
if(CMAKE_CXX_COMPILER_ID STREQUAL "MSVC")
  include("${CMAKE_CURRENT_LIST_DIR}/corral_msvc.cmake")
elseif(CMAKE_CXX_COMPILER_ID MATCHES "^(Apple)?Clang$" AND NOT MSVC)
  include("${CMAKE_CURRENT_LIST_DIR}/corral_clang.cmake")
endif()
include("${CMAKE_CURRENT_LIST_DIR}/corral_frame_cache.cmake")

add_library(base_corral_headers INTERFACE)
add_library(base::corral ALIAS base_corral_headers)
target_include_directories(base_corral_headers SYSTEM INTERFACE
  "${base_corral_include_dir}"
)
target_compile_features(base_corral_headers INTERFACE cxx_std_20)
