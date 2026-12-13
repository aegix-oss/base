# Recycle only raw coroutine-frame storage. Apply after compiler compatibility
# overlays, preserving both fixes and the pinned upstream source unchanged.
set(base_corral_frame_source "${base_corral_include_dir}/corral/detail/Promise.h")
# Match configure_file's normalized dependency path so Ninja does not receive
# duplicate phony outputs for the same header through a path containing "..".
get_filename_component(base_corral_frame_header
  "${CMAKE_CURRENT_LIST_DIR}/../coroutine/frame_cache.h" ABSOLUTE)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
  "${base_corral_frame_source}" "${base_corral_frame_header}")
file(READ "${base_corral_frame_source}" base_corral_frame_text)
set(base_corral_frame_class
  "class BasePromise : private TaskFrame, public IntrusiveListItem<BasePromise> {")
set(base_corral_frame_include "#include \"ABI.h\"")
foreach(base_corral_anchor IN ITEMS base_corral_frame_class base_corral_frame_include)
  string(FIND "${base_corral_frame_text}" "${${base_corral_anchor}}" base_corral_frame_offset)
  if(base_corral_frame_offset EQUAL -1)
    message(FATAL_ERROR "corral promise layout changed; review the frame allocation overlay")
  endif()
endforeach()
set(base_corral_frame_class_cached [=[class BasePromise : private TaskFrame, public IntrusiveListItem<BasePromise> {
  public:
    static void* operator new(std::size_t size) { return FrameCache::allocate(size); }
    static void operator delete(void* p, std::size_t size) noexcept { FrameCache::deallocate(p, size); }
  private:
]=])
string(REPLACE "${base_corral_frame_include}" "${base_corral_frame_include}\n#include \"FrameCache.h\""
  base_corral_frame_text "${base_corral_frame_text}")
string(REPLACE "${base_corral_frame_class}" "${base_corral_frame_class_cached}"
  base_corral_frame_text "${base_corral_frame_text}")
set(base_corral_frame_dir "${CMAKE_CURRENT_BINARY_DIR}/corral-frames")
file(COPY "${base_corral_include_dir}/corral" DESTINATION "${base_corral_frame_dir}"
  PATTERN "Promise.h" EXCLUDE)
configure_file("${base_corral_frame_header}"
  "${base_corral_frame_dir}/corral/detail/FrameCache.h" COPYONLY)
file(CONFIGURE OUTPUT "${base_corral_frame_dir}/corral/detail/Promise.h"
  CONTENT "${base_corral_frame_text}" @ONLY)
set(base_corral_include_dir "${base_corral_frame_dir}")
