# MSVC 19.44 stores the coroutine_handle returned by final await_suspend in
# the completed coroutine frame. corral's parent continuation may already
# destroy that frame (notably try_/finally), causing a use-after-free.
# Keep the downloaded revision intact; adjust only a build-directory copy.
# Reproduced without UDP in tests/coroutine_finally_test.cc under MSVC ASan.
set(base_corral_include_dir "${CMAKE_CURRENT_BINARY_DIR}/corral-msvc")
file(COPY "${base_corral_SOURCE_DIR}/corral" DESTINATION "${base_corral_include_dir}"
  PATTERN "Promise.h" EXCLUDE)
set(base_corral_promise "${base_corral_include_dir}/corral/detail/Promise.h")
file(READ "${base_corral_SOURCE_DIR}/corral/detail/Promise.h" base_corral_promise_text)
set(base_corral_final_suspend [=[        template <class Promise>
        Handle await_suspend(CoroutineHandle<Promise> h) noexcept {
            return h.promise().hookFinalSuspend();
        }]=])
set(base_corral_final_suspend_msvc [=[        template <class Promise>
        void await_suspend(CoroutineHandle<Promise> h) noexcept {
            finish(h.promise());
        }

      private:
        // Keep the return-value temporary on the C++ call stack, not in the
        // coroutine frame which the continuation is allowed to destroy.
        __declspec(noinline) static void finish(BasePromise& promise) noexcept {
            auto next = promise.hookFinalSuspend();
            next.resume();
        }]=])
string(FIND "${base_corral_promise_text}" "${base_corral_final_suspend}" base_corral_final_suspend_offset)
if(base_corral_final_suspend_offset EQUAL -1)
  message(FATAL_ERROR "corral final-suspend layout changed; review the MSVC compatibility patch")
endif()
string(REPLACE "${base_corral_final_suspend}" "${base_corral_final_suspend_msvc}"
  base_corral_promise_text "${base_corral_promise_text}")
set(base_corral_existing_promise "")
if(EXISTS "${base_corral_promise}")
  file(READ "${base_corral_promise}" base_corral_existing_promise)
endif()
if(NOT base_corral_existing_promise STREQUAL base_corral_promise_text)
  file(WRITE "${base_corral_promise}" "${base_corral_promise_text}")
endif()
