# corral synthesizes coroutine handles from a CoroutineFrame subobject rather
# than a compiler-created frame. This ABI boundary needs an opaque proxy pointer
# with the tested Clang ThinLTO build (Android ARMv7: coroutine_timer_test crashes
# without this barrier, succeeds with it). Obscure only its provenance;
# do not disable cancellation or LTO for the rest of the application. The empty
# asm preserves the pointer and emits no instruction or memory fence. Generate
# a private header overlay, keeping the pinned upstream checkout intact.
# See docs/019-协程取消修复与独立队列评估.md for the controlled reproduction.
set(base_corral_include_dir "${CMAKE_CURRENT_BINARY_DIR}/corral-clang")
file(COPY "${base_corral_SOURCE_DIR}/corral" DESTINATION "${base_corral_include_dir}"
  PATTERN "ABI.h" EXCLUDE)
set(base_corral_abi "${base_corral_SOURCE_DIR}/corral/detail/ABI.h")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${base_corral_abi}")
file(READ "${base_corral_abi}" base_corral_abi_text)
set(base_corral_to_handle "Handle toHandle() & { return Handle::from_address(this); }")
set(base_corral_to_handle_clang [=[Handle toHandle() & {
        auto* frame = this;
        __asm__("" : "+r"(frame));
        return Handle::from_address(frame);
    }]=])
string(FIND "${base_corral_abi_text}" "${base_corral_to_handle}" base_corral_offset)
if(base_corral_offset EQUAL -1)
  message(FATAL_ERROR "corral proxy ABI changed, review the Clang compatibility patch")
endif()
string(REPLACE "${base_corral_to_handle}" "${base_corral_to_handle_clang}"
  base_corral_abi_text "${base_corral_abi_text}")
file(CONFIGURE OUTPUT "${base_corral_include_dir}/corral/detail/ABI.h"
  CONTENT "${base_corral_abi_text}" @ONLY)
